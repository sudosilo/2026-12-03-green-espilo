// spILO: an iLO style remote manager on an ESP32-S3-CAM board
// Version 2: login page with sessions and lockout, hashed password,
// power control (press, hold, reset, cycle), camera console,
// LIS3DH vibration and movement sensing, event log, SD card logging,
// internet time, wiring page, password change, firmware update.
// Version 3: local motion watch on the board that outlines moving things
// with polygons, an Ask AI button that sends the frame to the shared server
// for labeled outlines, and firmware updates pulled straight from GitHub.
// Version 4: phone notifications passed along through an ntfy relay server.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <SD_MMC.h>
#include <time.h>
#include "esp_camera.h"
#include "jpeg_decoder.h"
#include <HTTPUpdate.h>
#include <NetworkClientSecure.h>
#include "esp_http_client.h"
#include "esp_crt_bundle.h"

const char *FW_VERSION = "v4";
const char *GH_UPDATE_URL = "https://github.com/sudosilo/2026-12-03-green-espilo/releases/latest/download/espilo-wifi-update.bin";

// Declared up front so the Arduino builder sees them before use
struct Step { int pin; uint32_t ms; };
struct Pt { int16_t x, y; };
struct NotifyJob;
String dur(uint32_t ms);
bool startSequence(const Step *s, int n);

// ---------- camera pins (GOOUUU ESP32-S3-CAM) ----------
#define PWDN_GPIO_NUM  -1
#define RESET_GPIO_NUM -1
#define XCLK_GPIO_NUM  15
#define SIOD_GPIO_NUM  4
#define SIOC_GPIO_NUM  5
#define Y9_GPIO_NUM    16
#define Y8_GPIO_NUM    17
#define Y7_GPIO_NUM    18
#define Y6_GPIO_NUM    12
#define Y5_GPIO_NUM    10
#define Y4_GPIO_NUM    8
#define Y3_GPIO_NUM    9
#define Y2_GPIO_NUM    11
#define VSYNC_GPIO_NUM 6
#define HREF_GPIO_NUM  7
#define PCLK_GPIO_NUM  13

// ---------- server control pins (left row) ----------
#define PIN_POWER     14  // red lead, to power optocoupler input
#define PIN_RESET     3   // white lead, to reset optocoupler input
#define PIN_LED_SENSE 46  // green lead, from power LED optocoupler, low means on

// ---------- LIS3DH sensor pins (right row) ----------
#define PIN_SENS_VCC  1
#define PIN_SENS_GND  2
#define PIN_SCL       42
#define PIN_SDA       41

// ---------- SD card pins (fixed on this board) ----------
#define SD_CLK 39
#define SD_CMD 38
#define SD_D0  40

#define PIN_BOOT_BTN  0   // hold 5 seconds at power up to erase settings

const char *SETUP_AP_NAME = "spilo-setup";
const char *ADMIN_USER = "admin";
const char *TZ_INFO = "MST7";  // Arizona time, no daylight saving

WebServer server(80);
DNSServer dns;
Preferences prefs;

String wifiName, wifiPass, passSalt, passHash;
bool setupMode = false;
bool cameraOk = false;
bool sdOk = false;
bool timeOk = false;

// ---------- events ----------
struct EventRec { time_t t; uint32_t ms; String msg; };
const int EVENT_MAX = 60;
EventRec events[EVENT_MAX];
int eventCount = 0, eventHead = 0;

String timeText(time_t t) {
  if (t < 1700000000) return "no clock";
  struct tm tmv;
  localtime_r(&t, &tmv);
  char buf[32];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  return String(buf);
}

void logEvent(const String &msg) {
  time_t now = time(nullptr);
  events[eventHead] = { now, millis(), msg };
  eventHead = (eventHead + 1) % EVENT_MAX;
  if (eventCount < EVENT_MAX) eventCount++;
  Serial.println(msg);
  if (sdOk) {
    File f = SD_MMC.open("/spilo/events.log", FILE_APPEND);
    if (f) { f.println(timeText(now) + " | " + msg); f.close(); }
  }
}

// ---------- notifications through an ntfy relay ---------- GREEN PHONE EDIT
// Sending happens in its own task, because a slow relay in the main loop
// would stretch a half second power press into a forced shutdown.
//NOTIFY-BEGIN
enum { N_POWER = 1, N_MOTION = 2, N_BUMP = 4, N_LOGIN = 8, N_SYSTEM = 16, N_TEST = 128 };
const uint32_t POWER_SETTLE_MS = 5000;

String nServer, nTopic, nToken;
bool nOn = false;
uint8_t nMask = 31;

struct NotifyJob { char url[104]; char auth[144]; char body[640]; };
QueueHandle_t nQueue = nullptr;
volatile int nLast = 0;           // 0 nothing yet, -1 no answer, otherwise the HTTP status
volatile uint32_t nLastAt = 0;
volatile uint32_t nDone = 0;      // counts finished sends, good or bad
uint32_t nDoneSeen = 0;

bool topicOk(const String &t) {
  if (t.length() < 1 || t.length() > 64) return false;
  for (unsigned int i = 0; i < t.length(); i++) {
    char c = t[i];
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')) return false;
  }
  return true;
}

bool relayOk(const String &u) {
  if (!u.startsWith("https://") && !u.startsWith("http://")) return false;
  if (u.length() < 10 || u.length() > 100) return false;
  for (unsigned int i = 0; i < u.length(); i++) {
    char c = u[i];
    if (c <= ' ' || c > '~' || c == '"' || c == '\\' || c == '<' || c == '>') return false;
  }
  return true;
}

bool tokenOk(const String &t) {
  if (t.length() > 128) return false;
  for (unsigned int i = 0; i < t.length(); i++) {
    char c = t[i];
    if (c <= ' ' || c > '~' || c == '"' || c == '\\') return false;
  }
  return true;
}

String jsonText(const String &in) {
  String out;
  for (unsigned int i = 0; i < in.length(); i++) {
    char c = in[i];
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((uint8_t)c < 32) out += ' ';
    else out += c;
  }
  return out;
}

String notifyBody(const String &title, const String &msg, int priority, const char *tag, const String &ip) {
  String j = "{\"topic\":\"" + nTopic + "\",\"title\":\"" + jsonText(title) + "\"";
  j += ",\"message\":\"" + jsonText(msg) + "\",\"priority\":" + String(priority);
  j += ",\"tags\":[\"" + String(tag) + "\"],\"click\":\"http://" + ip + "/\"}";
  return j;
}

// Copies everything into the job, so the sending task never touches shared Strings
bool notify(uint8_t kind, const String &title, const String &msg, int priority, const char *tag) {
  if (!nQueue || setupMode || !topicOk(nTopic)) return false;
  if (kind != N_TEST && (!nOn || !(nMask & kind))) return false;
  static NotifyJob job;
  String body = notifyBody(title, msg, priority, tag, WiFi.localIP().toString());
  if (body.length() >= sizeof(job.body)) return false;
  strlcpy(job.url, nServer.c_str(), sizeof(job.url));
  strlcpy(job.auth, nToken.length() ? ("Bearer " + nToken).c_str() : "", sizeof(job.auth));
  strlcpy(job.body, body.c_str(), sizeof(job.body));
  return xQueueSend(nQueue, &job, 0) == pdTRUE;
}

// Waits for the power light to hold still, so a blinking sleep light stays quiet
bool npKnown = false, npSent = false, npSeen = false;
uint32_t npAt = 0;
int powerNews(bool on, uint32_t now) {   // 1 came on, 0 went off, -1 nothing to say
  if (!npKnown) { npKnown = true; npSent = npSeen = on; npAt = now; return -1; }
  if (on != npSeen) { npSeen = on; npAt = now; return -1; }
  if (npSeen != npSent && now - npAt >= POWER_SETTLE_MS) { npSent = npSeen; return npSent ? 1 : 0; }
  return -1;
}
//NOTIFY-END

int sendJob(const NotifyJob &job) {
  esp_http_client_config_t cfg = {};
  cfg.url = job.url;
  cfg.method = HTTP_METHOD_POST;
  cfg.timeout_ms = 10000;
  cfg.crt_bundle_attach = esp_crt_bundle_attach;  // checks the relay's certificate
  cfg.disable_auto_redirect = true;               // never hand the token to another host
  esp_http_client_handle_t c = esp_http_client_init(&cfg);
  if (!c) return -1;
  esp_http_client_set_header(c, "Content-Type", "application/json");
  if (job.auth[0]) esp_http_client_set_header(c, "Authorization", job.auth);
  esp_http_client_set_post_field(c, job.body, strlen(job.body));
  int code = esp_http_client_perform(c) == ESP_OK ? esp_http_client_get_status_code(c) : -1;
  esp_http_client_cleanup(c);
  return code;
}

void notifyTask(void *) {
  static NotifyJob job;
  for (;;) {
    if (xQueueReceive(nQueue, &job, portMAX_DELAY) != pdTRUE) continue;
    int code = -1;
    for (int t = 0; t < 4; t++) {
      if (t) vTaskDelay(pdMS_TO_TICKS(5000 * t));
      for (int w = 0; w < 120 && WiFi.status() != WL_CONNECTED; w++) vTaskDelay(pdMS_TO_TICKS(1000));
      code = sendJob(job);
      if (code > 0 && code < 500) break;  // a clear yes or no, trying again changes nothing
    }
    nLast = code; nLastAt = millis(); nDone = nDone + 1;
  }
}

void startNotify() {
  nServer = prefs.getString("nserver", "https://ntfy.sh");
  nTopic = prefs.getString("ntopic", "");
  nToken = prefs.getString("ntoken", "");
  nOn = prefs.getBool("non", false);
  nMask = prefs.getUChar("nmask", 31);
  if (!topicOk(nTopic)) {
    // The topic name is the only lock on a public relay, so make it unguessable
    nTopic = "spilo-";
    for (int i = 0; i < 4; i++) { char h[9]; snprintf(h, sizeof(h), "%08lx", (unsigned long)esp_random()); nTopic += h; }
    prefs.putString("ntopic", nTopic);
  }
  nQueue = xQueueCreate(8, sizeof(NotifyJob));
  if (nQueue) xTaskCreatePinnedToCore(notifyTask, "notify", 10240, nullptr, 1, nullptr, 0);
}

void watchNotify() {
  if (nDone == nDoneSeen) return;
  nDoneSeen = nDone;
  int c = nLast;
  if (c < 200 || c > 299) logEvent(c < 0 ? String("Notification failed, relay did not answer") : "Notification refused by relay, status " + String(c));
}

// ---------- SHA-256 (self contained) ----------
static const uint32_t SHA_K[64] = {
  0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
  0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
  0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
  0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
  0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
  0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
  0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
  0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };

static inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

void shaBlock(uint32_t *h, const uint8_t *blk) {
  uint32_t w[64];
  for (int i = 0; i < 16; i++) w[i] = (blk[i*4] << 24) | (blk[i*4+1] << 16) | (blk[i*4+2] << 8) | blk[i*4+3];
  for (int i = 16; i < 64; i++) {
    uint32_t s0 = rotr(w[i-15], 7) ^ rotr(w[i-15], 18) ^ (w[i-15] >> 3);
    uint32_t s1 = rotr(w[i-2], 17) ^ rotr(w[i-2], 19) ^ (w[i-2] >> 10);
    w[i] = w[i-16] + s0 + w[i-7] + s1;
  }
  uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4],f=h[5],g=h[6],hh=h[7];
  for (int i = 0; i < 64; i++) {
    uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
    uint32_t ch = (e & f) ^ (~e & g);
    uint32_t t1 = hh + S1 + ch + SHA_K[i] + w[i];
    uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
    uint32_t mj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t t2 = S0 + mj;
    hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  h[0]+=a; h[1]+=b; h[2]+=c; h[3]+=d; h[4]+=e; h[5]+=f; h[6]+=g; h[7]+=hh;
}

void sha256(const uint8_t *data, size_t len, uint8_t *out) {
  uint32_t h[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
  size_t i = 0;
  for (; i + 64 <= len; i += 64) shaBlock(h, data + i);
  uint8_t blk[128] = {0};
  size_t rem = len - i;
  memcpy(blk, data + i, rem);
  blk[rem] = 0x80;
  size_t total = (rem + 9 <= 64) ? 64 : 128;
  uint64_t bits = (uint64_t)len * 8;
  for (int k = 0; k < 8; k++) blk[total - 1 - k] = (bits >> (8 * k)) & 0xff;
  shaBlock(h, blk);
  if (total == 128) shaBlock(h, blk + 64);
  for (int k = 0; k < 8; k++) { out[k*4] = h[k] >> 24; out[k*4+1] = h[k] >> 16; out[k*4+2] = h[k] >> 8; out[k*4+3] = h[k]; }
}

// ---------- password hashing ----------
String hexOf(const uint8_t *b, int n) {
  String s; char h[3];
  for (int i = 0; i < n; i++) { sprintf(h, "%02x", b[i]); s += h; }
  return s;
}

String randomHex(int bytes) {
  uint8_t b[32];
  for (int i = 0; i < bytes; i++) b[i] = esp_random() & 0xff;
  return hexOf(b, bytes);
}

String hashPassword(const String &salt, const String &pass) {
  uint8_t out[32];
  String first = salt + ":" + pass;
  sha256((const uint8_t *)first.c_str(), first.length(), out);
  for (int i = 0; i < 2000; i++) {
    uint8_t next[32];
    sha256(out, 32, next);
    memcpy(out, next, 32);
  }
  return hexOf(out, 32);
}

void setPassword(const String &pass) {
  passSalt = randomHex(16);
  passHash = hashPassword(passSalt, pass);
  prefs.putString("salt", passSalt);
  prefs.putString("phash", passHash);
}

bool checkPassword(const String &pass) {
  if (passHash.length() == 0) return false;
  return hashPassword(passSalt, pass) == passHash;
}

// ---------- sessions and lockout ----------
struct Session { String token; uint32_t lastSeen; };
const int SESSION_MAX = 4;
const uint32_t SESSION_IDLE_MS = 30UL * 60UL * 1000UL;
Session sessions[SESSION_MAX];
int failCount = 0;
uint32_t lockUntil = 0;

String cookieToken() {
  String c = server.header("Cookie");
  int i = c.indexOf("sid=");
  if (i < 0) return "";
  int e = c.indexOf(';', i);
  return c.substring(i + 4, e < 0 ? c.length() : e);
}

bool sessionValid() {
  String t = cookieToken();
  if (t.length() < 32) return false;
  for (int i = 0; i < SESSION_MAX; i++) {
    if (sessions[i].token.length() && sessions[i].token == t) {
      if (millis() - sessions[i].lastSeen > SESSION_IDLE_MS) { sessions[i].token = ""; return false; }
      sessions[i].lastSeen = millis();
      return true;
    }
  }
  return false;
}

String newSession() {
  int slot = 0;
  uint32_t oldest = 0xffffffff;
  for (int i = 0; i < SESSION_MAX; i++) {
    if (sessions[i].token.length() == 0) { slot = i; break; }
    if (sessions[i].lastSeen < oldest) { oldest = sessions[i].lastSeen; slot = i; }
  }
  sessions[slot].token = randomHex(24);
  sessions[slot].lastSeen = millis();
  return sessions[slot].token;
}

// Page routes send the login page; API routes get a 401
bool requirePage() {
  if (sessionValid()) return true;
  server.sendHeader("Location", "/login");
  server.send(302, "text/plain", "");
  return false;
}

bool requireApi() {
  if (!sessionValid()) { server.send(401, "text/plain", "login required"); return false; }
  return true;
}

// Actions must be POST with the X-Spilo header, which blocks cross-site form tricks
bool requireAction() {
  if (!requireApi()) return false;
  if (server.method() != HTTP_POST || server.header("X-Spilo") != "1") {
    server.send(403, "text/plain", "bad request");
    return false;
  }
  return true;
}

// ---------- power sequences ----------
Step seq[4];
int seqLen = 0, seqIdx = 0;
uint32_t stepEnd = 0;

void applyStep() {
  if (seq[seqIdx].pin >= 0) digitalWrite(seq[seqIdx].pin, HIGH);
  stepEnd = millis() + seq[seqIdx].ms;
}

bool startSequence(const Step *s, int n) {
  if (seqLen > 0) return false;  // busy
  for (int i = 0; i < n; i++) seq[i] = s[i];
  seqLen = n; seqIdx = 0;
  applyStep();
  return true;
}

void runSequence() {
  if (seqLen == 0) return;
  if ((long)(millis() - stepEnd) < 0) return;
  if (seq[seqIdx].pin >= 0) digitalWrite(seq[seqIdx].pin, LOW);
  seqIdx++;
  if (seqIdx >= seqLen) { seqLen = 0; return; }
  applyStep();
}

bool serverIsOn() { return digitalRead(PIN_LED_SENSE) == LOW; }
bool lastOn = false;
time_t onSince = 0;
uint32_t onSinceMs = 0;

// ---------- software I2C for the LIS3DH ----------
void sdaHigh() { pinMode(PIN_SDA, INPUT_PULLUP); }
void sdaLow()  { pinMode(PIN_SDA, OUTPUT); digitalWrite(PIN_SDA, LOW); }
void sclHigh() { pinMode(PIN_SCL, INPUT_PULLUP); }
void sclLow()  { pinMode(PIN_SCL, OUTPUT); digitalWrite(PIN_SCL, LOW); }
void i2cWait() { delayMicroseconds(4); }

void i2cStart() { sdaHigh(); sclHigh(); i2cWait(); sdaLow(); i2cWait(); sclLow(); }
void i2cStop()  { sdaLow(); i2cWait(); sclHigh(); i2cWait(); sdaHigh(); i2cWait(); }

bool i2cWrite(uint8_t b) {
  for (int i = 7; i >= 0; i--) {
    if (b & (1 << i)) sdaHigh(); else sdaLow();
    i2cWait(); sclHigh(); i2cWait(); sclLow();
  }
  sdaHigh(); i2cWait(); sclHigh(); i2cWait();
  bool ack = digitalRead(PIN_SDA) == LOW;
  sclLow();
  return ack;
}

uint8_t i2cRead(bool ack) {
  uint8_t b = 0;
  sdaHigh();
  for (int i = 7; i >= 0; i--) {
    i2cWait(); sclHigh(); i2cWait();
    if (digitalRead(PIN_SDA)) b |= (1 << i);
    sclLow();
  }
  if (ack) sdaLow(); else sdaHigh();
  i2cWait(); sclHigh(); i2cWait(); sclLow(); sdaHigh();
  return b;
}

uint8_t lisAddr = 0;
bool lisWriteReg(uint8_t reg, uint8_t val) {
  i2cStart();
  bool ok = i2cWrite(lisAddr << 1) && i2cWrite(reg) && i2cWrite(val);
  i2cStop();
  return ok;
}

bool lisReadRegs(uint8_t reg, uint8_t *buf, int n) {
  i2cStart();
  if (!i2cWrite(lisAddr << 1) || !i2cWrite(reg | (n > 1 ? 0x80 : 0))) { i2cStop(); return false; }
  i2cStart();
  if (!i2cWrite((lisAddr << 1) | 1)) { i2cStop(); return false; }
  for (int i = 0; i < n; i++) buf[i] = i2cRead(i < n - 1);
  i2cStop();
  return true;
}

bool sensorOk = false;
float ax = 0, ay = 0, az = 0;
float magMean = 1.0f;
float vibSum = 0; int vibN = 0;
float vibration = 0;      // milli g, one second RMS
uint32_t lastSample = 0, lastVibWindow = 0, lastBump = 0;

bool startSensor() {
  pinMode(PIN_SENS_GND, OUTPUT); digitalWrite(PIN_SENS_GND, LOW);
  pinMode(PIN_SENS_VCC, OUTPUT); digitalWrite(PIN_SENS_VCC, HIGH);
  delay(20);
  sdaHigh(); sclHigh();
  const uint8_t addrs[2] = { 0x18, 0x19 };
  for (int i = 0; i < 2; i++) {
    lisAddr = addrs[i];
    uint8_t who = 0;
    if (lisReadRegs(0x0F, &who, 1) && who == 0x33) {
      lisWriteReg(0x20, 0x57);  // 100 Hz, all axes on
      lisWriteReg(0x23, 0x88);  // block update, high resolution, 2 g range
      return true;
    }
  }
  lisAddr = 0;
  return false;
}

// ---------- camera ----------
bool startCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM; c.pin_d1 = Y3_GPIO_NUM; c.pin_d2 = Y4_GPIO_NUM; c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM; c.pin_d5 = Y7_GPIO_NUM; c.pin_d6 = Y8_GPIO_NUM; c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM; c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM; c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM; c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM; c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_XGA;
  c.jpeg_quality = 10;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  return esp_camera_init(&c) == ESP_OK;
}

camera_fb_t *freshFrame() {
  camera_fb_t *fb = esp_camera_fb_get();
  if (fb) { esp_camera_fb_return(fb); fb = esp_camera_fb_get(); }
  return fb;
}

// ---------- local vision ----------
// Each frame is decoded at one eighth size (128 by 96), averaged down to a
// 64 by 48 grid, and compared with a slowly learned background. Changed cells
// are grouped into areas, and each area gets a box and a hull polygon.
// Coordinates go out on a 0 to 1000 scale so any screen can draw them.
const int SMW = 128, SMH = 96;
const int GW = 64, GH = 48, GN = GW * GH;
const int DIFF_LIMIT = 26;
const int MIN_CELLS = 5;
const int MAX_AREAS = 8;

bool watchOn = false;
bool bgReady = false;
uint8_t *smallRgb = nullptr;
float bgGrid[GN];
uint8_t curGrid[GN];
uint8_t maskGrid[GN];
uint8_t tmpGrid[GN];
int16_t labelGrid[GN];
int16_t fillStack[GN];
String detJson = "[]";
int detCount = 0, lastDetCount = 0;
uint32_t detFrame = 0, detAt = 0, detCost = 0;
uint32_t lastLoopDetect = 0, lastSnapAt = 0, lastMotionEvent = 0;
bool sceneJump = false;

long cross3(const Pt &o, const Pt &a, const Pt &b) {
  return (long)(a.x - o.x) * (b.y - o.y) - (long)(a.y - o.y) * (b.x - o.x);
}

// Monotone chain convex hull, points sorted by x then y
int hullOf(Pt *p, int n, Pt *out) {
  for (int i = 1; i < n; i++) {
    Pt k = p[i]; int j = i - 1;
    while (j >= 0 && (p[j].x > k.x || (p[j].x == k.x && p[j].y > k.y))) { p[j + 1] = p[j]; j--; }
    p[j + 1] = k;
  }
  if (n < 3) { for (int i = 0; i < n; i++) out[i] = p[i]; return n; }
  int m = 0;
  for (int i = 0; i < n; i++) {
    while (m >= 2 && cross3(out[m - 2], out[m - 1], p[i]) <= 0) m--;
    out[m++] = p[i];
  }
  for (int i = n - 2, lo = m + 1; i >= 0; i--) {
    while (m >= lo && cross3(out[m - 2], out[m - 1], p[i]) <= 0) m--;
    out[m++] = p[i];
  }
  return m - 1;
}

bool decodeSmall(camera_fb_t *fb) {
  if (!smallRgb) smallRgb = (uint8_t *)ps_malloc(SMW * SMH * 3);
  if (!smallRgb || fb->format != PIXFORMAT_JPEG) return false;
  esp_jpeg_image_cfg_t cfg = {};
  cfg.indata = fb->buf;
  cfg.indata_size = fb->len;
  cfg.outbuf = smallRgb;
  cfg.outbuf_size = SMW * SMH * 3;
  cfg.out_format = JPEG_IMAGE_FORMAT_RGB888;
  cfg.out_scale = JPEG_IMAGE_SCALE_1_8;
  esp_jpeg_image_output_t info = {};
  if (esp_jpeg_decode(&cfg, &info) != ESP_OK) return false;
  if (info.width != SMW || info.height != SMH) return false;
  // Equal weight on the first and last color byte, so the color order never matters
  static uint16_t acc[GN];
  memset(acc, 0, sizeof(acc));
  for (int y = 0; y < SMH; y++) {
    const uint8_t *row = smallRgb + y * SMW * 3;
    for (int x = 0; x < SMW; x++) {
      const uint8_t *px = row + x * 3;
      acc[(y >> 1) * GW + (x >> 1)] += (px[0] + 2 * px[1] + px[2]) >> 2;
    }
  }
  for (int i = 0; i < GN; i++) curGrid[i] = acc[i] >> 2;
  return true;
}

void detectFrame(camera_fb_t *fb) {
  uint32_t t0 = millis();
  if (!decodeSmall(fb)) return;
  detFrame++;
  detAt = millis();
  if (!bgReady) {
    for (int i = 0; i < GN; i++) bgGrid[i] = curGrid[i];
    bgReady = true;
    detJson = "[]"; detCount = 0; detCost = millis() - t0;
    return;
  }
  // Follow overall brightness so auto exposure does not count as motion
  float meanCur = 0, meanBg = 0;
  for (int i = 0; i < GN; i++) { meanCur += curGrid[i]; meanBg += bgGrid[i]; }
  float shift = (meanCur - meanBg) / GN;
  int changed = 0;
  for (int i = 0; i < GN; i++) {
    float d = fabsf(curGrid[i] - (bgGrid[i] + shift));
    maskGrid[i] = d > DIFF_LIMIT;
    changed += maskGrid[i];
  }
  // Lights switched or camera bumped: learn the new scene instead of outlining everything
  if (changed > GN * 6 / 10) {
    for (int i = 0; i < GN; i++) bgGrid[i] = curGrid[i];
    sceneJump = true;
    detJson = "[]"; detCount = 0; detCost = millis() - t0;
    return;
  }
  sceneJump = false;
  // Drop lone specks, then grow each area by one cell
  for (int y = 0; y < GH; y++) for (int x = 0; x < GW; x++) {
    int i = y * GW + x, nb = 0;
    if (!maskGrid[i]) { tmpGrid[i] = 0; continue; }
    for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
      if (!dx && !dy) continue;
      int xx = x + dx, yy = y + dy;
      if (xx >= 0 && yy >= 0 && xx < GW && yy < GH && maskGrid[yy * GW + xx]) nb++;
    }
    tmpGrid[i] = nb >= 2;
  }
  for (int y = 0; y < GH; y++) for (int x = 0; x < GW; x++) {
    uint8_t v = 0;
    for (int dy = -1; dy <= 1 && !v; dy++) for (int dx = -1; dx <= 1 && !v; dx++) {
      int xx = x + dx, yy = y + dy;
      if (xx >= 0 && yy >= 0 && xx < GW && yy < GH && tmpGrid[yy * GW + xx]) v = 1;
    }
    maskGrid[y * GW + x] = v;
  }
  // Group touching cells into areas
  struct Area { int cells, x0, y0, x1, y1; int16_t rowL[GH], rowR[GH]; };
  static Area areas[24];
  int nAreas = 0;
  for (int i = 0; i < GN; i++) labelGrid[i] = -1;
  for (int start = 0; start < GN; start++) {
    if (!maskGrid[start] || labelGrid[start] >= 0) continue;
    int id = nAreas < 24 ? nAreas : 23;
    Area tmp; Area &a = nAreas < 24 ? areas[id] : tmp;
    a.cells = 0; a.x0 = GW; a.y0 = GH; a.x1 = -1; a.y1 = -1;
    for (int r = 0; r < GH; r++) { a.rowL[r] = GW; a.rowR[r] = -1; }
    int sp = 0;
    fillStack[sp++] = start; labelGrid[start] = id;
    while (sp) {
      int c = fillStack[--sp];
      int cx = c % GW, cy = c / GW;
      a.cells++;
      if (cx < a.x0) a.x0 = cx; if (cx > a.x1) a.x1 = cx;
      if (cy < a.y0) a.y0 = cy; if (cy > a.y1) a.y1 = cy;
      if (cx < a.rowL[cy]) a.rowL[cy] = cx; if (cx > a.rowR[cy]) a.rowR[cy] = cx;
      for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
        int xx = cx + dx, yy = cy + dy;
        if (xx < 0 || yy < 0 || xx >= GW || yy >= GH) continue;
        int n = yy * GW + xx;
        if (maskGrid[n] && labelGrid[n] < 0 && sp < GN) { labelGrid[n] = id; fillStack[sp++] = n; }
      }
    }
    if (nAreas < 24 && a.cells >= MIN_CELLS) nAreas++;
  }
  // Biggest areas first
  for (int i = 1; i < nAreas; i++) {
    Area k = areas[i]; int j = i - 1;
    while (j >= 0 && areas[j].cells < k.cells) { areas[j + 1] = areas[j]; j--; }
    areas[j + 1] = k;
  }
  if (nAreas > MAX_AREAS) nAreas = MAX_AREAS;
  String j = "[";
  static Pt pts[GH * 4], hull[GH * 4 + 2];
  for (int k = 0; k < nAreas; k++) {
    Area &a = areas[k];
    int np = 0;
    for (int r = a.y0; r <= a.y1; r++) {
      if (a.rowR[r] < 0) continue;
      pts[np++] = { (int16_t)a.rowL[r], (int16_t)r };
      pts[np++] = { (int16_t)a.rowL[r], (int16_t)(r + 1) };
      pts[np++] = { (int16_t)(a.rowR[r] + 1), (int16_t)r };
      pts[np++] = { (int16_t)(a.rowR[r] + 1), (int16_t)(r + 1) };
    }
    int nh = hullOf(pts, np, hull);
    if (k) j += ",";
    j += "{\"cells\":" + String(a.cells);
    j += ",\"box\":[" + String(a.x0 * 1000 / GW) + "," + String(a.y0 * 1000 / GH) + "," +
         String((a.x1 + 1 - a.x0) * 1000 / GW) + "," + String((a.y1 + 1 - a.y0) * 1000 / GH) + "]";
    j += ",\"poly\":[";
    for (int h = 0; h < nh; h++) {
      if (h) j += ",";
      j += "[" + String(hull[h].x * 1000 / GW) + "," + String(hull[h].y * 1000 / GH) + "]";
    }
    j += "]}";
  }
  j += "]";
  detJson = j;
  detCount = nAreas;
  // Learn the background: fast where still, slow where moving, so parked things fade in
  for (int i = 0; i < GN; i++) bgGrid[i] += (curGrid[i] - bgGrid[i]) * (maskGrid[i] ? 0.02f : 0.15f);
  detCost = millis() - t0;
}

void saveSnapshot(const String &why);

void watchLoop() {
  if (!watchOn || !cameraOk) return;
  if (millis() - lastLoopDetect < 500 || millis() - lastSnapAt < 1500) return;
  lastLoopDetect = millis();
  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) return;
  detectFrame(fb);
  esp_camera_fb_return(fb);
  if (detCount > 0 && lastDetCount == 0 && millis() - lastMotionEvent > 60000) {
    lastMotionEvent = millis();
    logEvent("Motion seen in " + String(detCount) + (detCount == 1 ? " area" : " areas"));
    static uint32_t lastTold = 0;
    if ((!lastTold || millis() - lastTold > 300000) &&
        notify(N_MOTION, "Motion at the server", "The camera saw something move.", 3, "eyes")) lastTold = millis();
    saveSnapshot("motion");
  }
  lastDetCount = detCount;
}

String detectReply() {
  String j = "{\"watch\":" + String(watchOn ? "true" : "false");
  j += ",\"frame\":" + String(detFrame);
  j += ",\"age\":" + String(detAt ? millis() - detAt : 0);
  j += ",\"cost\":" + String(detCost);
  j += ",\"jump\":" + String(sceneJump ? "true" : "false");
  j += ",\"areas\":" + (watchOn ? detJson : String("[]")) + "}";
  return j;
}

// ---------- firmware from GitHub ----------
bool ghPending = false;
void pullGithubUpdate() {
  if (!ghPending) return;
  ghPending = false;
  logEvent("Pulling firmware from GitHub");
  NetworkClientSecure cl;
  cl.setInsecure();
  httpUpdate.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(false);
  t_httpUpdate_return r = httpUpdate.update(cl, GH_UPDATE_URL);
  if (r == HTTP_UPDATE_OK) {
    logEvent("Firmware updated from GitHub, restarting");
    delay(1000);
    ESP.restart();
  } else {
    logEvent("GitHub update failed: " + httpUpdate.getLastErrorString());
  }
}

// ---------- SD card ----------
uint64_t sdFreeBytes() {
  if (!sdOk) return 0;
  return SD_MMC.totalBytes() - SD_MMC.usedBytes();
}

void deleteOldestSnapshot() {
  File dir = SD_MMC.open("/spilo/snaps");
  if (!dir) return;
  String oldest = "";
  File f = dir.openNextFile();
  while (f) {
    String n = f.name();
    if (oldest.length() == 0 || n < oldest) oldest = n;
    f.close();
    f = dir.openNextFile();
  }
  dir.close();
  if (oldest.length()) SD_MMC.remove("/spilo/snaps/" + oldest);
}

void saveSnapshot(const String &why) {
  if (!sdOk || !cameraOk) return;
  int guard = 0;
  while (sdFreeBytes() < 256ULL * 1024 * 1024 && guard++ < 20) deleteOldestSnapshot();
  camera_fb_t *fb = freshFrame();
  if (!fb) return;
  char name[48];
  time_t now = time(nullptr);
  snprintf(name, sizeof(name), "/spilo/snaps/%010lu.jpg", (unsigned long)(now > 1700000000 ? now : millis() / 1000));
  File f = SD_MMC.open(name, FILE_WRITE);
  if (f) { f.write(fb->buf, fb->len); f.close(); }
  esp_camera_fb_return(fb);
  logEvent("Snapshot saved (" + why + ")");
}

void startSd() {
  SD_MMC.setPins(SD_CLK, SD_CMD, SD_D0);
  sdOk = SD_MMC.begin("/sdcard", true);
  if (sdOk) {
    SD_MMC.mkdir("/spilo");
    SD_MMC.mkdir("/spilo/snaps");
  }
}

// ---------- pages ----------
const char STYLE[] PROGMEM = R"CSS(
body{font-family:sans-serif;background:#f4f6f9;color:#1d2330;margin:0}
.brand{font-weight:800;letter-spacing:1px}
.brand .p{color:#c9ced8}
header{background:#fff;border-bottom:1px solid #d9dde5;padding:10px 14px;display:flex;justify-content:space-between;align-items:center}
nav{display:flex;flex-wrap:wrap;gap:6px;padding:10px 14px;background:#fff;border-bottom:1px solid #d9dde5}
nav button{padding:8px 10px;font-size:14px}
main{padding:12px 14px}
.card{background:#fff;border:1px solid #d9dde5;border-radius:10px;padding:12px;margin-bottom:12px}
.row{display:flex;justify-content:space-between;padding:6px 0;border-bottom:1px solid #eef0f4}
.row:last-child{border-bottom:none}
button{font-size:15px;padding:11px 13px;margin:4px 4px 4px 0;border-radius:8px;border:1px solid #b9c0cc;background:#fff;color:#1d2330}
button.on{background:#1d2330;color:#fff}
button.warn{border-color:#d9534f;color:#b52b27}
img{width:100%;border-radius:6px;background:#e9ecf1;min-height:120px}
input{font-size:16px;padding:10px;width:100%;box-sizing:border-box;margin:6px 0 12px}
table{width:100%;border-collapse:collapse;font-size:14px}
td,th{border-bottom:1px solid #eef0f4;padding:6px;text-align:left}
.ok{color:#1e8e3e;font-weight:bold}.bad{color:#b52b27;font-weight:bold}
.muted{color:#6b7380;font-size:13px}
.sec{display:none}.sec.show{display:block}
.cam{position:relative;width:100%;aspect-ratio:4/3;border-radius:6px;overflow:hidden;background:#e9ecf1}
.cam img{position:absolute;inset:0;width:100%;height:100%;min-height:0;object-fit:fill;border-radius:0}
.cam canvas{position:absolute;inset:0;width:100%;height:100%;pointer-events:none}
.tag{display:inline-block;padding:2px 8px;border-radius:10px;color:#fff;font-size:13px;margin:2px 4px 2px 0}
label.chk{display:inline-block;margin:6px 10px 6px 0;font-size:15px}
label.chk input{width:auto;margin:0 4px 0 0}
.blue{color:#1e6fd9}
)CSS";

const char LOGIN_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>spILO</title>
<link rel="stylesheet" href="/style.css">
<style>.box{max-width:360px;margin:12vh auto;background:#fff;border:1px solid #d9dde5;border-radius:12px;padding:22px}
.big{font-size:44px;text-align:center;margin:0 0 14px}</style></head><body>
<div class="box"><div class="big brand">s<span class="p">p</span>ILO</div>
<form method="POST" action="/login">
Username<input name="user" autocomplete="username" required>
Password<input name="pass" type="password" autocomplete="current-password" required>
<button style="width:100%">Log in</button></form>
<p class="muted" id="msg">%MSG%</p></div></body></html>)HTML";

const char SETUP_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>spILO setup</title>
<link rel="stylesheet" href="/style.css"></head><body><main>
<h2 class="brand">s<span class="p">p</span>ILO setup</h2>
<div class="card"><form method="POST" action="/save">
Wi-Fi name (2.4 GHz)<input name="ssid" required>
Wi-Fi password<input name="pass" type="password">
New admin password, 8 or more characters<input name="admin" type="password" minlength="8" required>
<button>Save and connect</button></form></div></main></body></html>)HTML";

const char APP_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>spILO</title>
<link rel="stylesheet" href="/style.css"></head><body>
<header><span class="brand" style="font-size:22px">s<span class="p">p</span>ILO</span>
<span><span id="clock" class="muted"></span> <button onclick="location.href='/logout'">Log out</button></span></header>
<nav>
<button data-s="sum" class="on">Summary</button><button data-s="pwr">Power</button>
<button data-s="con">Console</button><button data-s="hlt">Health</button>
<button data-s="evt">Events</button><button data-s="wir">Wiring</button><button data-s="set">Settings</button>
</nav><main>

<section id="sum" class="sec show">
<div class="card">
<div class="row"><span>Server power</span><span id="s_pwr">checking</span></div>
<div class="row"><span>Server on since</span><span id="s_since">-</span></div>
<div class="row"><span>Vibration</span><span id="s_vib">-</span></div>
<div class="row"><span>spILO board temperature</span><span id="s_temp">-</span></div>
<div class="row"><span>Wi-Fi signal</span><span id="s_rssi">-</span></div>
<div class="row"><span>SD card</span><span id="s_sd">-</span></div>
<div class="row"><span>spILO uptime</span><span id="s_up">-</span></div>
</div>
<div class="card"><img id="sumshot" alt="latest snapshot"></div>
</section>

<section id="pwr" class="sec">
<div class="card">Server power: <b id="p_pwr">checking</b></div>
<div class="card">
<button onclick="act('press')">Momentary press</button>
<p class="muted">Same as a short tap on the case button. Turns the server on, or asks the operating system to shut down cleanly.</p>
<button class="warn" onclick="if(confirm('Hold the power button 6 seconds to force the server off?'))act('hold')">Press and hold</button>
<p class="muted">Forces the server off, like holding the case button.</p>
<button class="warn" onclick="if(confirm('Press reset?'))act('reset')">Reset</button>
<button class="warn" onclick="if(confirm('Force off, wait 5 seconds, then power on?'))act('cycle')">Power cycle</button>
<p class="muted" id="p_msg"></p>
</div></section>

<section id="con" class="sec">
<div class="card"><div class="cam"><img id="shot" alt="snapshot"><canvas id="ov"></canvas></div>
<button onclick="snap()">Snapshot</button>
<button onclick="act('save')">Save to SD card</button>
<button onclick="askAi()" style="border-color:#1e6fd9;color:#1e6fd9">Ask AI</button><br>
<label class="chk"><input type="checkbox" id="auto" onchange="autoSnap()">Live</label>
<label class="chk"><input type="checkbox" id="watch" onchange="setWatch()"><span class="blue">Local watch</span></label>
<label class="chk"><input type="checkbox" id="autoai" onchange="saveOpts()">Send motion to AI</label>
<p class="muted" id="vmsg">Local watch runs on the board and outlines anything that moves in blue. Ask AI sends the frame to the shared server and outlines what it sees with labels.</p></div>
<div class="card"><b>AI view</b><div class="cam" style="margin-top:8px"><img id="aishot" alt="frame sent to AI"><canvas id="aiov"></canvas></div>
<p id="aisum" class="muted">No AI answer yet.</p><div id="ailist"></div></div>
</section>

<section id="hlt" class="sec">
<div class="card">
<div class="row"><span>Sensor</span><span id="h_sens">-</span></div>
<div class="row"><span>X / Y / Z (g)</span><span id="h_xyz">-</span></div>
<div class="row"><span>Vibration (milli g)</span><span id="h_vib">-</span></div>
<div class="row"><span>Board temperature</span><span id="h_temp">-</span></div>
<div class="row"><span>Free memory</span><span id="h_mem">-</span></div>
<div class="row"><span>Camera</span><span id="h_cam">-</span></div>
<div class="row"><span>Clock</span><span id="h_clock">-</span></div>
</div></section>

<section id="evt" class="sec">
<div class="card"><table><thead><tr><th>Time</th><th>Event</th></tr></thead><tbody id="evbody"></tbody></table></div>
</section>

<section id="wir" class="sec">
<div class="card"><b>Server control, left row</b>
<table><tr><th>ESP pin</th><th>Wire</th><th>Goes to</th></tr>
<tr><td>G14</td><td>Red</td><td>Power optocoupler IN, its output to motherboard PWR_SW</td></tr>
<tr><td>G3</td><td>White</td><td>Reset optocoupler IN, its output to motherboard RESET_SW</td></tr>
<tr><td>G46</td><td>Green</td><td>Power LED optocoupler OUT, its input on motherboard PWR_LED + and -</td></tr>
<tr><td>GND</td><td>Black</td><td>Ground for all optocouplers (right row, bottom)</td></tr></table></div>
<div class="card"><b>LIS3DH sensor, right row</b>
<table><tr><th>ESP pin</th><th>Sensor pin</th></tr>
<tr><td>G1</td><td>VCC (spILO powers it)</td></tr><tr><td>G2</td><td>GND (spILO grounds it)</td></tr>
<tr><td>G42</td><td>SCL</td></tr><tr><td>G41</td><td>SDA</td></tr>
<tr><td>none</td><td>CS jumpered to VCC on the sensor</td></tr><tr><td>none</td><td>SDO jumpered to GND on the sensor</td></tr></table></div>
<div class="card"><b>Do not use</b><p class="muted">G35, G36, G37 run the module memory. G38, G39, G40 run the SD card. G0 is BOOT. G19 and G20 are the OTG USB port.</p></div>
<div class="card"><b>How it fits any motherboard</b><p class="muted">The optocouplers act like fingers on the case buttons, and the LED optocoupler watches the power light. The motherboard and spILO never share a wire, so spILO works on any board with a standard front panel header.</p></div>
</section>

<section id="set" class="sec">
<div class="card"><b>Change admin password</b>
<input id="oldp" type="password" placeholder="Current password">
<input id="newp" type="password" placeholder="New password, 8 or more characters">
<button onclick="chpw()">Change password</button><p class="muted" id="pwmsg"></p></div>
<div class="card"><b>Phone notifications</b><br>
<label class="chk"><input type="checkbox" id="nt_on"><span class="blue">Send notifications</span></label>
<p class="muted">Relay server</p><input id="nt_server" autocapitalize="off" autocomplete="off" spellcheck="false">
<p class="muted">Topic. Anyone who knows this name can read the messages, so keep it hard to guess.</p><input id="nt_topic" autocapitalize="off" autocomplete="off" spellcheck="false">
<p class="muted">Access token, only for a private relay</p><input id="nt_token" type="password" autocomplete="new-password">
<label class="chk" id="nt_clrow" style="display:none"><input type="checkbox" id="nt_clear">Forget saved token</label>
<p class="muted">Tell me about</p>
<label class="chk"><input type="checkbox" class="nt_k" value="1">Server on or off</label>
<label class="chk"><input type="checkbox" class="nt_k" value="2">Motion</label>
<label class="chk"><input type="checkbox" class="nt_k" value="4">Bumps</label>
<label class="chk"><input type="checkbox" class="nt_k" value="8">Logins</label>
<label class="chk"><input type="checkbox" class="nt_k" value="16">spILO restarts</label><br>
<button onclick="ntSave()">Save</button><button onclick="ntTest()">Save and send test</button>
<p class="muted" id="nt_msg"></p>
<p><a id="nt_link" target="_blank" rel="noopener noreferrer" style="color:#1e6fd9">Open this topic to subscribe</a></p></div>
<div class="card"><b>Firmware update</b>
<div class="row"><span>Running</span><span id="n_fw">-</span></div>
<button onclick="if(confirm('Pull the newest build from GitHub and restart?'))ghup()" style="border-color:#1e6fd9;color:#1e6fd9">Update from GitHub</button>
<p class="muted" id="ghmsg">Pulls the newest build straight from the GitHub repo, no file needed.</p>
<input type="file" id="fw" accept=".bin"><button onclick="upfw()">Upload file</button><p class="muted" id="fwmsg"></p></div>
<div class="card"><b>Network</b><div class="row"><span>Address</span><span id="n_ip">-</span></div>
<p class="muted">To change Wi-Fi, hold BOOT for 5 seconds while powering spILO on. That erases settings and opens the setup network.</p></div>
</section>
</main>
<script>
const $=id=>document.getElementById(id);
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>{
 document.querySelectorAll('nav button').forEach(x=>x.classList.remove('on'));b.classList.add('on');
 document.querySelectorAll('.sec').forEach(s=>s.classList.remove('show'));$(b.dataset.s).classList.add('show');
 if(b.dataset.s=='evt')events(); if(b.dataset.s=='con')snap(); if(b.dataset.s=='set')ntLoad();});
function api(p,o){return fetch(p,o).then(r=>{if(r.status==401){location.href='/login';throw 0}return r})}
function act(a){api('/api/action?a='+a,{method:'POST',headers:{'X-Spilo':'1'}}).then(r=>r.text()).then(t=>{$('p_msg').textContent=t;setTimeout(status,800)})}
let timer=null,lastBlob=null,localAreas=[],prevLocal=0,lastAi=0,aiBusy=false,aiData=null,snapBusy=false;
const AI_URL='https://shared-server-azure.vercel.app/api/shared-server-v1-claude';
const AI_COLORS=['#e8590c','#2b8a3e','#ae3ec9','#c92a2a','#f08c00','#0c8599','#5f3dc4','#d6336c'];
function fitCanvas(cv){const r=cv.getBoundingClientRect(),d=window.devicePixelRatio||1;cv.width=Math.max(1,Math.round(r.width*d));cv.height=Math.max(1,Math.round(r.height*d));const c=cv.getContext('2d');c.setTransform(d,0,0,d,0,0);return[c,r.width,r.height]}
function poly(c,pts,w,h){c.beginPath();pts.forEach((p,i)=>{const x=p[0]/1000*w,y=p[1]/1000*h;i?c.lineTo(x,y):c.moveTo(x,y)});c.closePath()}
function drawLocal(){const[c,w,h]=fitCanvas($('ov'));c.clearRect(0,0,w,h);
 localAreas.forEach(a=>{if(!a.poly||a.poly.length<3)return;poly(c,a.poly,w,h);c.fillStyle='rgba(30,111,217,.18)';c.fill();c.lineWidth=2.5;c.strokeStyle='#1e6fd9';c.stroke()})}
function drawAi(){const[c,w,h]=fitCanvas($('aiov'));c.clearRect(0,0,w,h);if(!aiData)return;
 (aiData.objects||[]).forEach((o,i)=>{const col=AI_COLORS[i%AI_COLORS.length];if(o.poly&&o.poly.length>=3){poly(c,o.poly,w,h);c.globalAlpha=.16;c.fillStyle=col;c.fill();c.globalAlpha=1;c.lineWidth=2.5;c.strokeStyle=col;c.stroke();
  const x=Math.min(...o.poly.map(p=>p[0]))/1000*w,y=Math.min(...o.poly.map(p=>p[1]))/1000*h;c.font='bold 13px sans-serif';const tw=c.measureText(o.label).width+8;const ty=Math.max(0,y-18);
  c.fillStyle=col;c.fillRect(x,ty,tw,18);c.fillStyle='#fff';c.fillText(o.label,x+4,ty+13)}})}
function snap(){if(snapBusy)return Promise.resolve();snapBusy=true;
 return api('/snap?t='+Date.now()).then(r=>{if(!r.ok)throw new Error('no frame');return r.blob()}).then(b=>{
  const old=$('shot').src;lastBlob=b;$('shot').src=URL.createObjectURL(b);if(old.startsWith('blob:')&&old!==$('aishot').src)URL.revokeObjectURL(old);
  if($('watch').checked)return api('/api/detect').then(r=>r.json()).then(j=>{localAreas=j.areas||[];drawLocal();
   if(j.jump)$('vmsg').textContent='Scene changed all at once, relearning the background.';
   else $('vmsg').textContent=localAreas.length?(localAreas.length+(localAreas.length==1?' moving area':' moving areas')+', board took '+j.cost+' ms'):'Nothing moving.';
   if($('autoai').checked&&localAreas.length&&!prevLocal&&Date.now()-lastAi>20000)askAi();prevLocal=localAreas.length});
  localAreas=[];drawLocal()}).catch(e=>{if(e)$('vmsg').textContent='Snapshot failed.'}).finally(()=>{snapBusy=false})}
function autoSnap(){clearInterval(timer);if($('auto').checked||$('watch').checked)timer=setInterval(()=>{if($('con').classList.contains('show'))snap()},$('watch').checked?1500:3000);saveOpts()}
function setWatch(){const on=$('watch').checked;
 api('/api/action?a='+(on?'watchon':'watchoff'),{method:'POST',headers:{'X-Spilo':'1'}}).then(r=>r.text()).then(t=>{$('vmsg').textContent=t;if(on)$('auto').checked=true;autoSnap();snap()})}
function saveOpts(){try{localStorage.setItem('spilo_opts',JSON.stringify({auto:$('auto').checked,autoai:$('autoai').checked}))}catch(e){}}
function loadOpts(){try{const o=JSON.parse(localStorage.getItem('spilo_opts')||'{}');$('auto').checked=!!o.auto;$('autoai').checked=!!o.autoai}catch(e){}}
function b64(blob){return new Promise((ok,no)=>{const f=new FileReader();f.onload=()=>ok(String(f.result).split(',')[1]);f.onerror=no;f.readAsDataURL(blob)})}
async function askAi(){if(aiBusy)return;aiBusy=true;lastAi=Date.now();
 try{if(!lastBlob)await snap();if(!lastBlob)throw new Error('no frame');const blob=lastBlob,areas=localAreas.slice(0,8);
  $('aisum').textContent='Asking AI...';
  const r=await fetch(AI_URL,{method:'POST',headers:{'content-type':'application/json'},body:JSON.stringify({app:'spilo-vision',text:'look',image:await b64(blob),areas:areas})});
  const j=await r.json().catch(()=>({}));if(!r.ok||j.error)throw new Error(j.msg||j.error||('status '+r.status));
  aiData=j;$('aishot').src=URL.createObjectURL(blob);
  $('aisum').textContent=j.summary||'No summary.';
  $('ailist').innerHTML=(j.objects||[]).map((o,i)=>'<div class="row"><span><span class="tag" style="background:'+AI_COLORS[i%AI_COLORS.length]+'">'+o.label.replace(/</g,'&lt;')+'</span>'+(o.moving?' moving':'')+'</span><span class="muted">'+(o.detail||'').replace(/</g,'&lt;')+'</span></div>').join('');
  requestAnimationFrame(drawAi)}
 catch(e){$('aisum').textContent='AI call failed: '+(e&&e.message?e.message:'no answer')}
 finally{aiBusy=false}}
function ghup(){api('/api/action?a=ghupdate',{method:'POST',headers:{'X-Spilo':'1'}}).then(r=>r.text()).then(t=>$('ghmsg').textContent=t)}
window.addEventListener('resize',()=>{drawLocal();drawAi()});
function dur(s){let d=Math.floor(s/86400),h=Math.floor(s%86400/3600),m=Math.floor(s%3600/60);return(d?d+'d ':'')+h+'h '+m+'m'}
function status(){api('/api/status').then(r=>r.json()).then(j=>{
 const on=j.on?'<span class="ok">ON</span>':'<span class="bad">OFF</span>';
 $('s_pwr').innerHTML=on;$('p_pwr').innerHTML=on;
 $('s_since').textContent=j.on?j.since:'-';
 $('s_vib').textContent=j.sensor?j.vib.toFixed(1)+' milli g':'no sensor';
 $('s_temp').textContent=j.temp.toFixed(1)+' C';
 $('s_rssi').textContent=j.rssi+' dBm';
 $('s_sd').textContent=j.sd?(j.sdfree+' MB free'):'no card';
 $('s_up').textContent=dur(j.up);
 $('clock').textContent=j.time;
 $('h_sens').innerHTML=j.sensor?'<span class="ok">LIS3DH found</span>':'<span class="bad">not found</span>';
 $('h_xyz').textContent=j.sensor?(j.x.toFixed(2)+' / '+j.y.toFixed(2)+' / '+j.z.toFixed(2)):'-';
 $('h_vib').textContent=j.sensor?j.vib.toFixed(1):'-';
 $('h_temp').textContent=j.temp.toFixed(1)+' C';
 $('h_mem').textContent=Math.round(j.heap/1024)+' KB + '+Math.round(j.psram/1024)+' KB';
 $('h_cam').innerHTML=j.cam?'<span class="ok">working</span>':'<span class="bad">not started</span>';
 $('h_clock').textContent=j.time;
 $('n_ip').textContent=j.ip;$('n_fw').textContent=j.fw||'-';
 if(j.watch!==$('watch').checked){$('watch').checked=j.watch;autoSnap()}})}
function events(){api('/api/events').then(r=>r.json()).then(a=>{$('evbody').innerHTML=a.map(e=>'<tr><td>'+e.t+'</td><td>'+e.m.replace(/</g,'&lt;')+'</td></tr>').join('')})}
function chpw(){const b=new URLSearchParams({old:$('oldp').value,neu:$('newp').value});
 api('/api/password',{method:'POST',headers:{'X-Spilo':'1'},body:b}).then(r=>r.text()).then(t=>{$('pwmsg').textContent=t;$('oldp').value='';$('newp').value=''})}
function ntLink(){const s=$('nt_server').value.trim().replace(/\/+$/,'');if(/^https?:\/\//.test(s))$('nt_link').href=s+'/'+encodeURIComponent($('nt_topic').value.trim());else $('nt_link').removeAttribute('href')}
$('nt_server').oninput=$('nt_topic').oninput=ntLink;
function ntLoad(){return api('/api/notify').then(r=>r.json()).then(j=>{$('nt_on').checked=j.on;$('nt_server').value=j.server;$('nt_topic').value=j.topic;$('nt_token').value='';$('nt_clear').checked=false;
 $('nt_token').placeholder=j.token?'A token is saved':'None';$('nt_clrow').style.display=j.token?'':'none';
 document.querySelectorAll('.nt_k').forEach(c=>c.checked=!!(j.mask&c.value));ntLink();return j})}
function ntSave(){let m=0;document.querySelectorAll('.nt_k').forEach(c=>{if(c.checked)m|=+c.value});
 const b=new URLSearchParams({on:$('nt_on').checked?1:0,server:$('nt_server').value,topic:$('nt_topic').value,token:$('nt_token').value,cleartoken:$('nt_clear').checked?1:0,mask:m});
 return api('/api/notify',{method:'POST',headers:{'X-Spilo':'1'},body:b}).then(r=>r.text().then(t=>{$('nt_msg').textContent=t;return r.ok?ntLoad():null}))}
async function ntTest(){const a=await ntSave();if(!a)return;
 const r=await api('/api/notifytest',{method:'POST',headers:{'X-Spilo':'1'}});$('nt_msg').textContent=await r.text();if(!r.ok)return;
 for(let i=0;i<45;i++){await new Promise(k=>setTimeout(k,2000));const j=await api('/api/notify').then(x=>x.json());
  if(j.done!==a.done){$('nt_msg').textContent=j.last>=200&&j.last<300?'The relay took the message.':j.last<0?'The relay did not answer.':'The relay refused it, status '+j.last+'.';return}}
 $('nt_msg').textContent='Still trying. The Events page will show it if it fails.'}
function upfw(){const f=$('fw').files[0];if(!f)return;const d=new FormData();d.append('fw',f);$('fwmsg').textContent='Uploading...';
 api('/update',{method:'POST',headers:{'X-Spilo':'1'},body:d}).then(r=>r.text()).then(t=>$('fwmsg').textContent=t)}
loadOpts();autoSnap();$('sumshot').src='/snap?t='+Date.now();status();setInterval(status,4000);
</script></body></html>)HTML";

// ---------- setup mode ----------
void handleSave() {
  String s = server.arg("ssid"), p = server.arg("pass"), a = server.arg("admin");
  if (s.length() == 0 || a.length() < 8) {
    server.send(400, "text/plain", "Wi-Fi name and an admin password of 8 or more characters are required.");
    return;
  }
  prefs.putString("ssid", s);
  prefs.putString("pass", p);
  setPassword(a);

  WiFi.begin(s.c_str(), p.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000) delay(250);

  String msg;
  if (WiFi.status() == WL_CONNECTED) {
    msg = "Connected. SAVE THIS address: " + WiFi.localIP().toString() +
          "  Log in as admin with your new password. Restarting in 15 seconds.";
  } else {
    msg = "Could not join that Wi-Fi. Restarting into setup again in 15 seconds.";
    prefs.remove("ssid");
  }
  server.send(200, "text/plain", msg);
  delay(15000);
  ESP.restart();
}

void beginSetupMode() {
  setupMode = true;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(SETUP_AP_NAME);
  dns.start(53, "*", WiFi.softAPIP());
  server.on("/style.css", HTTP_GET, []() { server.send_P(200, "text/css", STYLE); });
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", SETUP_PAGE); });
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound([]() {
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

// ---------- normal mode ----------
void sendLogin(const String &msg) {
  String page = FPSTR(LOGIN_PAGE);
  page.replace("%MSG%", msg);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html", page);
}

void beginNormalMode() {
  const char *keep[] = { "Cookie", "X-Spilo" };
  server.collectHeaders(keep, 2);

  server.on("/style.css", HTTP_GET, []() { server.send_P(200, "text/css", STYLE); });

  server.on("/login", HTTP_GET, []() {
    if (sessionValid()) { server.sendHeader("Location", "/"); server.send(302, "text/plain", ""); return; }
    sendLogin("");
  });

  server.on("/login", HTTP_POST, []() {
    if ((long)(lockUntil - millis()) > 0) {
      sendLogin("Too many wrong tries. Locked for " + String((lockUntil - millis()) / 1000) + " more seconds.");
      return;
    }
    String u = server.arg("user"), p = server.arg("pass");
    if (u == ADMIN_USER && checkPassword(p)) {
      failCount = 0;
      String t = newSession();
      server.sendHeader("Set-Cookie", "sid=" + t + "; Path=/; HttpOnly; SameSite=Strict");
      server.sendHeader("Location", "/");
      server.send(302, "text/plain", "");
      logEvent("Login from " + server.client().remoteIP().toString());
      notify(N_LOGIN, "spILO login", "Someone logged in from " + server.client().remoteIP().toString() + ".", 2, "key");
      return;
    }
    failCount++;
    logEvent("Failed login from " + server.client().remoteIP().toString());
    if (failCount >= 5) {
      lockUntil = millis() + 5UL * 60UL * 1000UL;
      failCount = 0;
      logEvent("Login locked for 5 minutes");
      notify(N_LOGIN, "spILO login locked", "Five wrong passwords, last one from " + server.client().remoteIP().toString() + ".", 4, "lock");
    }
    delay(800);
    sendLogin("Wrong username or password.");
  });

  server.on("/logout", HTTP_GET, []() {
    String t = cookieToken();
    for (int i = 0; i < SESSION_MAX; i++) if (t.length() && sessions[i].token == t) sessions[i].token = "";
    server.sendHeader("Set-Cookie", "sid=; Path=/; Max-Age=0");
    server.sendHeader("Location", "/login");
    server.send(302, "text/plain", "");
  });

  server.on("/", HTTP_GET, []() {
    if (!requirePage()) return;
    server.sendHeader("Cache-Control", "no-store");
    server.send_P(200, "text/html", APP_PAGE);
  });

  server.on("/snap", HTTP_GET, []() {
    if (!requireApi()) return;
    if (!cameraOk) { server.send(503, "text/plain", "camera not started"); return; }
    camera_fb_t *fb = freshFrame();
    if (!fb) { server.send(503, "text/plain", "no frame"); return; }
    lastSnapAt = millis();
    if (watchOn) detectFrame(fb);
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(fb->len);
    server.send(200, "image/jpeg", "");
    server.sendContent((const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
  });

  server.on("/api/detect", HTTP_GET, []() {
    if (!requireApi()) return;
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", detectReply());
  });

  server.on("/api/action", HTTP_POST, []() {
    if (!requireAction()) return;
    String a = server.arg("a");
    bool ok = true;
    String msg;
    if (a == "press") {
      Step s[] = { { PIN_POWER, 500 } };
      ok = startSequence(s, 1); msg = "Momentary press sent.";
    } else if (a == "hold") {
      Step s[] = { { PIN_POWER, 6000 } };
      ok = startSequence(s, 1); msg = "Holding power for 6 seconds.";
    } else if (a == "reset") {
      Step s[] = { { PIN_RESET, 500 } };
      ok = startSequence(s, 1); msg = "Reset sent.";
    } else if (a == "cycle") {
      Step s[] = { { PIN_POWER, 6000 }, { -1, 5000 }, { PIN_POWER, 500 } };
      ok = startSequence(s, 3); msg = "Power cycle started, about 12 seconds.";
    } else if (a == "save") {
      saveSnapshot("by hand");
      msg = sdOk ? "Saved to SD card." : "No SD card.";
    } else if (a == "watchon" || a == "watchoff") {
      watchOn = a == "watchon";
      prefs.putBool("watch", watchOn);
      bgReady = false; detCount = 0; lastDetCount = 0; detJson = "[]";
      logEvent(watchOn ? "Local motion watch turned on" : "Local motion watch turned off");
      server.send(200, "text/plain", watchOn ? "Local watch on." : "Local watch off.");
      return;
    } else if (a == "ghupdate") {
      ghPending = true;
      server.send(200, "text/plain", "Pulling the newest build from GitHub. spILO restarts by itself when it lands, about a minute.");
      return;
    } else {
      server.send(400, "text/plain", "unknown action"); return;
    }
    if (!ok) { server.send(409, "text/plain", "Busy with the last power action, try again in a moment."); return; }
    if (a != "save") logEvent("Power action: " + a);
    server.send(200, "text/plain", msg);
  });

  server.on("/api/status", HTTP_GET, []() {
    if (!requireApi()) return;
    String j = "{";
    j += "\"on\":" + String(serverIsOn() ? "true" : "false");
    j += ",\"since\":\"" + (timeOk ? timeText(onSince) : dur(onSinceMs)) + "\"";
    j += ",\"sensor\":" + String(sensorOk ? "true" : "false");
    j += ",\"x\":" + String(ax, 3) + ",\"y\":" + String(ay, 3) + ",\"z\":" + String(az, 3);
    j += ",\"vib\":" + String(vibration, 1);
    j += ",\"temp\":" + String(temperatureRead(), 1);
    j += ",\"rssi\":" + String(WiFi.RSSI());
    j += ",\"sd\":" + String(sdOk ? "true" : "false");
    j += ",\"sdfree\":" + String((unsigned long)(sdFreeBytes() / (1024 * 1024)));
    j += ",\"up\":" + String(millis() / 1000);
    j += ",\"time\":\"" + timeText(time(nullptr)) + "\"";
    j += ",\"heap\":" + String(ESP.getFreeHeap());
    j += ",\"psram\":" + String(ESP.getFreePsram());
    j += ",\"cam\":" + String(cameraOk ? "true" : "false");
    j += ",\"ip\":\"" + WiFi.localIP().toString() + "\"";
    j += ",\"fw\":\"" + String(FW_VERSION) + "\"";
    j += ",\"watch\":" + String(watchOn ? "true" : "false");
    j += "}";
    server.send(200, "application/json", j);
  });

  server.on("/api/events", HTTP_GET, []() {
    if (!requireApi()) return;
    String j = "[";
    for (int i = 0; i < eventCount; i++) {
      int idx = (eventHead - 1 - i + EVENT_MAX) % EVENT_MAX;
      String m = events[idx].msg; m.replace("\\", "\\\\"); m.replace("\"", "\\\"");
      String t = events[idx].t > 1700000000 ? timeText(events[idx].t) : ("boot +" + String(events[idx].ms / 1000) + "s");
      if (i) j += ",";
      j += "{\"t\":\"" + t + "\",\"m\":\"" + m + "\"}";
    }
    j += "]";
    server.send(200, "application/json", j);
  });

  server.on("/api/password", HTTP_POST, []() {
    if (!requireAction()) return;
    String o = server.arg("old"), n = server.arg("neu");
    if (!checkPassword(o)) { server.send(200, "text/plain", "Current password is wrong."); return; }
    if (n.length() < 8) { server.send(200, "text/plain", "New password needs 8 or more characters."); return; }
    setPassword(n);
    String keep = cookieToken();
    for (int i = 0; i < SESSION_MAX; i++) if (sessions[i].token != keep) sessions[i].token = "";
    logEvent("Admin password changed");
    server.send(200, "text/plain", "Password changed. Other sessions were logged out.");
  });

  server.on("/api/notify", HTTP_GET, []() {
    if (!requireApi()) return;
    String j = "{\"on\":" + String(nOn ? "true" : "false");
    j += ",\"server\":\"" + jsonText(nServer) + "\",\"topic\":\"" + nTopic + "\"";
    j += ",\"token\":" + String(nToken.length() ? "true" : "false");
    j += ",\"mask\":" + String(nMask) + ",\"last\":" + String((int)nLast);
    j += ",\"done\":" + String((unsigned long)nDone) + "}";
    server.sendHeader("Cache-Control", "no-store");
    server.send(200, "application/json", j);
  });

  server.on("/api/notify", HTTP_POST, []() {
    if (!requireAction()) return;
    String u = server.arg("server"), t = server.arg("topic"), k = server.arg("token");
    u.trim(); t.trim(); k.trim();
    while (u.endsWith("/")) u.remove(u.length() - 1);
    if (!relayOk(u)) { server.send(400, "text/plain", "Relay server must start with https:// or http://"); return; }
    if (!topicOk(t)) { server.send(400, "text/plain", "Topic can use letters, numbers, dash and underscore, up to 64."); return; }
    if (!tokenOk(k)) { server.send(400, "text/plain", "That token has characters that do not belong in a token."); return; }
    if (k.length()) nToken = k;
    else if (u != nServer || server.arg("cleartoken") == "1") nToken = "";  // an old token never goes to a new relay
    nServer = u; nTopic = t;
    nOn = server.arg("on") == "1";
    nMask = (uint8_t)(server.arg("mask").toInt() & 31);
    prefs.putString("nserver", nServer); prefs.putString("ntopic", nTopic);
    prefs.putString("ntoken", nToken); prefs.putBool("non", nOn); prefs.putUChar("nmask", nMask);
    logEvent(nOn ? "Notifications saved, on" : "Notifications saved, off");
    server.send(200, "text/plain", nOn ? "Saved. Notifications are on." : "Saved. Notifications are off.");
  });

  server.on("/api/notifytest", HTTP_POST, []() {
    if (!requireAction()) return;
    bool ok = notify(N_TEST, "spILO test", "Notifications are getting through.", 3, "white_check_mark");
    server.send(ok ? 200 : 503, "text/plain", ok ? "Sending test..." : "Could not queue the test.");
  });

  server.on("/update", HTTP_POST,
    []() {
      if (!requireAction()) return;
      bool ok = !Update.hasError();
      server.sendHeader("Connection", "close");
      server.send(200, "text/plain", ok ? "Update done, restarting." : "Update failed.");
      if (ok) { logEvent("Firmware updated"); delay(1000); ESP.restart(); }
    },
    []() {
      static bool allowed = false;
      HTTPUpload &up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        allowed = sessionValid() && server.header("X-Spilo") == "1";
        if (allowed) Update.begin(UPDATE_SIZE_UNKNOWN);
      } else if (up.status == UPLOAD_FILE_WRITE) {
        if (allowed) Update.write(up.buf, up.currentSize);
      } else if (up.status == UPLOAD_FILE_END) {
        if (allowed) Update.end(true);
      }
    });

  server.onNotFound([]() { server.send(404, "text/plain", "not found"); });
  server.begin();
}

String dur(uint32_t ms) {
  uint32_t s = (millis() - ms) / 1000;
  return String(s / 3600) + "h " + String((s % 3600) / 60) + "m ago";
}

// ---------- sensors in the loop ----------
void readSensor() {
  if (!sensorOk || millis() - lastSample < 10) return;
  lastSample = millis();
  uint8_t b[6];
  if (!lisReadRegs(0x28, b, 6)) return;
  int16_t rx = (int16_t)(b[0] | (b[1] << 8)) >> 4;
  int16_t ry = (int16_t)(b[2] | (b[3] << 8)) >> 4;
  int16_t rz = (int16_t)(b[4] | (b[5] << 8)) >> 4;
  ax = rx / 1000.0f; ay = ry / 1000.0f; az = rz / 1000.0f;
  float mag = sqrtf(ax * ax + ay * ay + az * az);
  float dev = mag - magMean;
  magMean += dev * 0.01f;
  vibSum += dev * dev; vibN++;
  if (fabsf(dev) > 0.25f && millis() - lastBump > 20000) {
    lastBump = millis();
    logEvent("Movement or bump detected (" + String(fabsf(dev), 2) + " g)");
    static uint32_t lastTold = 0;
    if ((!lastTold || millis() - lastTold > 300000) &&
        notify(N_BUMP, "Server bumped", "The sensor felt a movement of " + String(fabsf(dev), 2) + " g.", 4, "warning")) lastTold = millis();
    saveSnapshot("movement");
  }
  if (millis() - lastVibWindow >= 1000) {
    vibration = vibN ? sqrtf(vibSum / vibN) * 1000.0f : 0;
    vibSum = 0; vibN = 0; lastVibWindow = millis();
  }
}

uint32_t lastCsv = 0;
void writeCsv() {
  if (!sdOk || millis() - lastCsv < 60000) return;
  lastCsv = millis();
  File f = SD_MMC.open("/spilo/sensors.csv", FILE_APPEND);
  if (!f) return;
  f.println(timeText(time(nullptr)) + "," + String(serverIsOn() ? 1 : 0) + "," +
            String(vibration, 1) + "," + String(temperatureRead(), 1) + "," + String(WiFi.RSSI()));
  f.close();
}

void watchPower() {
  bool on = serverIsOn();
  if (on != lastOn) {
    lastOn = on;
    if (on) { onSince = time(nullptr); onSinceMs = millis(); }
    logEvent(on ? "Server power came ON" : "Server power went OFF");
    saveSnapshot(on ? "power on" : "power off");
  }
  int news = powerNews(on, millis());
  if (news == 1) notify(N_POWER, "Server is ON", "The server power light came on.", 3, "green_circle");
  if (news == 0) notify(N_POWER, "Server is OFF", "The server power light went off.", 5, "red_circle");
}

void checkClock() {
  if (!timeOk && time(nullptr) > 1700000000) {
    timeOk = true;
    if (lastOn) onSince = time(nullptr) - (millis() - onSinceMs) / 1000;
    logEvent("Clock set from internet time");
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_POWER, OUTPUT); digitalWrite(PIN_POWER, LOW);
  pinMode(PIN_RESET, OUTPUT); digitalWrite(PIN_RESET, LOW);
  pinMode(PIN_LED_SENSE, INPUT_PULLUP);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);

  prefs.begin("espilo", false);

  unsigned long held = millis();
  while (digitalRead(PIN_BOOT_BTN) == LOW) {
    if (millis() - held > 5000) { prefs.clear(); break; }
    delay(50);
  }

  // Move a version 1 plain password to a salted hash
  if (prefs.isKey("admin") && !prefs.isKey("phash")) {
    setPassword(prefs.getString("admin", ""));
    prefs.remove("admin");
  }

  wifiName = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  passSalt = prefs.getString("salt", "");
  passHash = prefs.getString("phash", "");

  watchOn = prefs.getBool("watch", false);
  cameraOk = startCamera();
  startSd();
  sensorOk = startSensor();

  logEvent("spILO started");
  if (!cameraOk) logEvent("Camera did not start");
  if (!sdOk) logEvent("No SD card found");
  if (!sensorOk) logEvent("LIS3DH sensor not found");

  if (wifiName.length() == 0 || passHash.length() == 0) {
    beginSetupMode();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setHostname("spilo");
  WiFi.setAutoReconnect(true);
  WiFi.begin(wifiName.c_str(), wifiPass.c_str());
  // Once set up, spILO keeps retrying Wi-Fi and never reopens the setup network on its own.
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 30000) delay(250);

  configTzTime(TZ_INFO, "pool.ntp.org", "time.nist.gov");
  lastOn = serverIsOn();
  onSince = time(nullptr); onSinceMs = millis();
  startNotify();
  beginNormalMode();
  logEvent("Network up at " + WiFi.localIP().toString());
  notify(N_SYSTEM, "spILO started", "The board is up at " + WiFi.localIP().toString() + ". Server is " + String(lastOn ? "on." : "off."), 2, "electric_plug");
}

void loop() {
  if (setupMode) dns.processNextRequest();
  server.handleClient();
  runSequence();
  if (setupMode) return;
  readSensor();
  watchLoop();
  pullGithubUpdate();
  watchPower();
  watchNotify();
  checkClock();
  writeCsv();
}
