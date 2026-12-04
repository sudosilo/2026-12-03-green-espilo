// spILO: an iLO style remote manager on an ESP32-S3-CAM board
// Version 2: login page with sessions and lockout, hashed password,
// power control (press, hold, reset, cycle), camera console,
// LIS3DH vibration and movement sensing, event log, SD card logging,
// internet time, wiring page, password change, firmware update.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include <SD_MMC.h>
#include <time.h>
#include "esp_camera.h"

// Declared up front so the Arduino builder sees them before use
struct Step { int pin; uint32_t ms; };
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
<div class="card"><img id="shot" alt="snapshot">
<button onclick="snap()">Snapshot</button>
<label><input type="checkbox" id="auto" style="width:auto" onchange="autoSnap()"> every 3 seconds</label>
<button onclick="act('save')">Save to SD card</button></div>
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
<div class="card"><b>Firmware update</b>
<input type="file" id="fw" accept=".bin"><button onclick="upfw()">Upload</button><p class="muted" id="fwmsg"></p></div>
<div class="card"><b>Network</b><div class="row"><span>Address</span><span id="n_ip">-</span></div>
<p class="muted">To change Wi-Fi, hold BOOT for 5 seconds while powering spILO on. That erases settings and opens the setup network.</p></div>
</section>
</main>
<script>
const $=id=>document.getElementById(id);
document.querySelectorAll('nav button').forEach(b=>b.onclick=()=>{
 document.querySelectorAll('nav button').forEach(x=>x.classList.remove('on'));b.classList.add('on');
 document.querySelectorAll('.sec').forEach(s=>s.classList.remove('show'));$(b.dataset.s).classList.add('show');
 if(b.dataset.s=='evt')events(); if(b.dataset.s=='con')snap();});
function api(p,o){return fetch(p,o).then(r=>{if(r.status==401){location.href='/login';throw 0}return r})}
function act(a){api('/api/action?a='+a,{method:'POST',headers:{'X-Spilo':'1'}}).then(r=>r.text()).then(t=>{$('p_msg').textContent=t;setTimeout(status,800)})}
let timer=null;
function snap(){$('shot').src='/snap?t='+Date.now()}
function autoSnap(){clearInterval(timer);if($('auto').checked)timer=setInterval(snap,3000)}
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
 $('n_ip').textContent=j.ip;})}
function events(){api('/api/events').then(r=>r.json()).then(a=>{$('evbody').innerHTML=a.map(e=>'<tr><td>'+e.t+'</td><td>'+e.m.replace(/</g,'&lt;')+'</td></tr>').join('')})}
function chpw(){const b=new URLSearchParams({old:$('oldp').value,neu:$('newp').value});
 api('/api/password',{method:'POST',headers:{'X-Spilo':'1'},body:b}).then(r=>r.text()).then(t=>{$('pwmsg').textContent=t;$('oldp').value='';$('newp').value=''})}
function upfw(){const f=$('fw').files[0];if(!f)return;const d=new FormData();d.append('fw',f);$('fwmsg').textContent='Uploading...';
 api('/update',{method:'POST',headers:{'X-Spilo':'1'},body:d}).then(r=>r.text()).then(t=>$('fwmsg').textContent=t)}
$('sumshot').src='/snap?t='+Date.now();status();setInterval(status,4000);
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
      return;
    }
    failCount++;
    logEvent("Failed login from " + server.client().remoteIP().toString());
    if (failCount >= 5) {
      lockUntil = millis() + 5UL * 60UL * 1000UL;
      failCount = 0;
      logEvent("Login locked for 5 minutes");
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
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(fb->len);
    server.send(200, "image/jpeg", "");
    server.sendContent((const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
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
  beginNormalMode();
  logEvent("Network up at " + WiFi.localIP().toString());
}

void loop() {
  if (setupMode) dns.processNextRequest();
  server.handleClient();
  runSequence();
  if (setupMode) return;
  readSensor();
  watchPower();
  checkClock();
  writeCsv();
}
