// espilo: a small iLO style remote manager on an ESP32-S3-CAM board
// Version 1: Wi-Fi setup page, screen snapshot, power and reset buttons,
// power LED status, and firmware updates over Wi-Fi.

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <Update.h>
#include "esp_camera.h"

// Camera pins for the ESP32-S3-CAM board (two USB-C ports, OV3660)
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

// Server control pins
#define PIN_POWER     1   // to optocoupler for the power button
#define PIN_RESET     2   // to optocoupler for the reset button
#define PIN_LED_SENSE 14  // from optocoupler on the power LED, low means on
#define PIN_BOOT_BTN  0   // hold at startup for 5 seconds to erase settings

const char *SETUP_AP_NAME = "espilo-setup";
const char *ADMIN_USER = "admin";

WebServer server(80);
DNSServer dns;
Preferences prefs;

String wifiName, wifiPass, adminPass;
bool setupMode = false;
bool cameraOk = false;

int pressPin = -1;
unsigned long releaseAt = 0;
bool uploadAllowed = false;

// ---------- camera ----------
bool startCamera() {
  camera_config_t c = {};
  c.ledc_channel = LEDC_CHANNEL_0;
  c.ledc_timer = LEDC_TIMER_0;
  c.pin_d0 = Y2_GPIO_NUM;
  c.pin_d1 = Y3_GPIO_NUM;
  c.pin_d2 = Y4_GPIO_NUM;
  c.pin_d3 = Y5_GPIO_NUM;
  c.pin_d4 = Y6_GPIO_NUM;
  c.pin_d5 = Y7_GPIO_NUM;
  c.pin_d6 = Y8_GPIO_NUM;
  c.pin_d7 = Y9_GPIO_NUM;
  c.pin_xclk = XCLK_GPIO_NUM;
  c.pin_pclk = PCLK_GPIO_NUM;
  c.pin_vsync = VSYNC_GPIO_NUM;
  c.pin_href = HREF_GPIO_NUM;
  c.pin_sccb_sda = SIOD_GPIO_NUM;
  c.pin_sccb_scl = SIOC_GPIO_NUM;
  c.pin_pwdn = PWDN_GPIO_NUM;
  c.pin_reset = RESET_GPIO_NUM;
  c.xclk_freq_hz = 20000000;
  c.pixel_format = PIXFORMAT_JPEG;
  c.frame_size = FRAMESIZE_XGA;   // 1024 x 768, sharp enough to read BIOS text
  c.jpeg_quality = 10;
  c.fb_count = 2;
  c.fb_location = CAMERA_FB_IN_PSRAM;
  c.grab_mode = CAMERA_GRAB_LATEST;
  return esp_camera_init(&c) == ESP_OK;
}

// ---------- helpers ----------
bool authed() {
  if (server.authenticate(ADMIN_USER, adminPass.c_str())) return true;
  server.requestAuthentication();
  return false;
}

bool serverIsOn() {
  return digitalRead(PIN_LED_SENSE) == LOW;
}

void startPress(int pin, unsigned long ms) {
  if (pressPin >= 0) digitalWrite(pressPin, LOW);
  pressPin = pin;
  digitalWrite(pin, HIGH);
  releaseAt = millis() + ms;
}

// ---------- pages ----------
const char MAIN_PAGE[] PROGMEM = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>espilo</title>
<style>
body{font-family:sans-serif;background:#f6f7f9;color:#1d2330;margin:0;padding:12px}
h1{font-size:20px;margin:4px 0 10px}
.card{background:#fff;border:1px solid #d9dde5;border-radius:10px;padding:12px;margin-bottom:12px}
img{width:100%;border-radius:6px;background:#e9ecf1;min-height:120px}
button{font-size:16px;padding:12px 14px;margin:4px 4px 4px 0;border-radius:8px;border:1px solid #b9c0cc;background:#fff}
button.warn{border-color:#d9534f;color:#b52b27}
#state{font-weight:bold}
</style></head><body>
<h1>espilo</h1>
<div class="card">Server power: <span id="state">checking</span></div>
<div class="card">
<img id="shot" alt="snapshot">
<div><button onclick="snap()">Snapshot</button>
<label><input type="checkbox" id="auto" onchange="autoSnap()"> every 3 seconds</label></div>
</div>
<div class="card">
<button onclick="press('power',500)">Power button</button>
<button class="warn" onclick="if(confirm('Hold power 6 seconds to force off?'))press('power',6000)">Force off</button>
<button class="warn" onclick="if(confirm('Press reset?'))press('reset',500)">Reset</button>
</div>
<div class="card">Firmware update
<form method="POST" action="/update" enctype="multipart/form-data">
<input type="file" name="fw" accept=".bin"> <button>Upload</button></form></div>
<script>
let timer=null;
function snap(){document.getElementById('shot').src='/snap?t='+Date.now()}
function autoSnap(){clearInterval(timer);if(document.getElementById('auto').checked)timer=setInterval(snap,3000)}
function press(p,ms){fetch('/press?pin='+p+'&ms='+ms).then(r=>r.text()).then(t=>setTimeout(status,ms+300))}
function status(){fetch('/status').then(r=>r.json()).then(j=>{document.getElementById('state').textContent=j.on?'ON':'OFF'})}
snap();status();setInterval(status,5000);
</script></body></html>)HTML";

const char SETUP_PAGE[] PROGMEM = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>espilo setup</title>
<style>body{font-family:sans-serif;background:#f6f7f9;color:#1d2330;padding:16px}
input{display:block;width:100%;font-size:16px;padding:10px;margin:6px 0 14px;box-sizing:border-box}
button{font-size:16px;padding:12px 18px}</style></head><body>
<h2>espilo setup</h2>
<form method="POST" action="/save">
Wi-Fi name<input name="ssid" required>
Wi-Fi password<input name="pass" type="password">
New admin password, 8 or more characters<input name="admin" type="password" minlength="8" required>
<button>Save and connect</button></form></body></html>)HTML";

// ---------- setup mode ----------
void handleSave() {
  String s = server.arg("ssid"), p = server.arg("pass"), a = server.arg("admin");
  if (s.length() == 0 || a.length() < 8) {
    server.send(400, "text/plain", "Wi-Fi name and an admin password of 8 or more characters are required.");
    return;
  }
  prefs.putString("ssid", s);
  prefs.putString("pass", p);
  prefs.putString("admin", a);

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
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html", SETUP_PAGE); });
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound([]() {
    server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
    server.send(302, "text/plain", "");
  });
  server.begin();
}

// ---------- normal mode ----------
void beginNormalMode() {
  server.on("/", HTTP_GET, []() {
    if (!authed()) return;
    server.send_P(200, "text/html", MAIN_PAGE);
  });

  server.on("/snap", HTTP_GET, []() {
    if (!authed()) return;
    if (!cameraOk) { server.send(503, "text/plain", "camera not started"); return; }
    camera_fb_t *fb = esp_camera_fb_get();
    if (fb) { esp_camera_fb_return(fb); fb = esp_camera_fb_get(); }  // drop the stale frame
    if (!fb) { server.send(503, "text/plain", "no frame"); return; }
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(fb->len);
    server.send(200, "image/jpeg", "");
    server.sendContent((const char *)fb->buf, fb->len);
    esp_camera_fb_return(fb);
  });

  server.on("/press", HTTP_GET, []() {
    if (!authed()) return;
    String p = server.arg("pin");
    unsigned long ms = server.arg("ms").toInt();
    if (ms < 100) ms = 100;
    if (ms > 8000) ms = 8000;
    if (p == "power") startPress(PIN_POWER, ms);
    else if (p == "reset") startPress(PIN_RESET, ms);
    else { server.send(400, "text/plain", "unknown pin"); return; }
    server.send(200, "text/plain", "ok");
  });

  server.on("/status", HTTP_GET, []() {
    if (!authed()) return;
    server.send(200, "application/json", String("{\"on\":") + (serverIsOn() ? "true" : "false") + "}");
  });

  server.on("/update", HTTP_POST,
    []() {
      if (!authed()) return;
      bool ok = !Update.hasError();
      server.sendHeader("Connection", "close");
      server.send(200, "text/plain", ok ? "Update done, restarting." : "Update failed.");
      delay(1000);
      if (ok) ESP.restart();
    },
    []() {
      HTTPUpload &up = server.upload();
      if (up.status == UPLOAD_FILE_START) {
        uploadAllowed = server.authenticate(ADMIN_USER, adminPass.c_str());
        if (uploadAllowed) Update.begin(UPDATE_SIZE_UNKNOWN);
      } else if (up.status == UPLOAD_FILE_WRITE) {
        if (uploadAllowed) Update.write(up.buf, up.currentSize);
      } else if (up.status == UPLOAD_FILE_END) {
        if (uploadAllowed) Update.end(true);
      }
    });

  server.begin();
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_POWER, OUTPUT);
  pinMode(PIN_RESET, OUTPUT);
  digitalWrite(PIN_POWER, LOW);
  digitalWrite(PIN_RESET, LOW);
  pinMode(PIN_LED_SENSE, INPUT_PULLUP);
  pinMode(PIN_BOOT_BTN, INPUT_PULLUP);

  prefs.begin("espilo", false);

  // Hold BOOT for 5 seconds right after power up to erase saved settings
  unsigned long held = millis();
  while (digitalRead(PIN_BOOT_BTN) == LOW) {
    if (millis() - held > 5000) { prefs.clear(); break; }
    delay(50);
  }

  cameraOk = startCamera();

  wifiName = prefs.getString("ssid", "");
  wifiPass = prefs.getString("pass", "");
  adminPass = prefs.getString("admin", "");

  if (wifiName.length() == 0 || adminPass.length() < 8) {
    beginSetupMode();
    return;
  }

  WiFi.mode(WIFI_STA);
  WiFi.setHostname("espilo");
  WiFi.begin(wifiName.c_str(), wifiPass.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 30000) delay(250);

  if (WiFi.status() != WL_CONNECTED) {
    beginSetupMode();
    return;
  }
  Serial.println(WiFi.localIP());
  beginNormalMode();
}

void loop() {
  if (setupMode) dns.processNextRequest();
  server.handleClient();
  if (pressPin >= 0 && (long)(millis() - releaseAt) >= 0) {
    digitalWrite(pressPin, LOW);
    pressPin = -1;
  }
}
