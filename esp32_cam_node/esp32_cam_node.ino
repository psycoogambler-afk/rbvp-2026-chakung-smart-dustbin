/* ================================================================
 * PROJECT: RBVP 2026 - OFFLINE-FIRST HILL SMART DUSTBIN
 * GSSS Chakung, Soreng, Sikkim
 * ESP32-CAM VISION NODE (RHYX M21-45 / GC2145 + 2-Way Servos + Render)
 *
 * Board : AI-Thinker ESP32-CAM
 * Camera: RHYX M21-45 (GC2145 family, RGB565 -> software JPEG)
 *
 * Endpoints:
 *   http://<ip>/            status page
 *   http://<ip>/capture     JPEG snapshot
 *   http://<ip>/status      JSON status
 *   http://<ip>/sort?type=BIO|NONBIO   trigger bin flap
 *   http://<ip>:81/stream   MJPEG stream
 *
 * Servos (2-Way Segregation):
 *   GPIO 13 -> BIO (Wet / Organic) Servo Signal
 *   GPIO 14 -> NONBIO (Plastic / Dry) Servo Signal
 * ================================================================ */

#include "esp_camera.h"
#include "img_converters.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include "esp_http_server.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ================================================================
// 1. CAMERA PINS (AI THINKER)
// ================================================================
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22
#define FLASH_LED_PIN      4

// ================================================================
// 2. CONFIGURATION
// ================================================================
const char* primarySSID        = "LLF";
const char* primaryPassword    = "012345678";
const char* altPrimaryPassword = "PW012345678";

// Fallback access point (if router is not reachable)
const char* apSSID     = "Chakung-SmartBin-Cam";
const char* apPassword = "SmartBin123";

const char* SERVER_URL = "https://rbvp-2026-chakung-hill-smart-dustbin.onrender.com/api/classify";
const unsigned long UPLOAD_INTERVAL_MS = 2000;
const char* DEVICE_ID = "smartbin-cam-01";
const char* MDNS_NAME = "smartbin-cam"; // http://smartbin-cam.local

// Direct 2-Way Servo Pins (uses LEDC channels 2 & 3 so camera channel 0 is untouched)
#define SERVO_BIO_PIN        13
#define SERVO_NONBIO_PIN     14
#define SERVO_BIO_CH         2
#define SERVO_NONBIO_CH      3
#define SERVO_FREQ_HZ        50
#define SERVO_RES_BITS       14
#define SERVO_CLOSED_ANGLE   0
#define SERVO_OPEN_ANGLE     90
#define FLAP_OPEN_MS         2200

// ================================================================
// 3. GLOBALS
// ================================================================
httpd_handle_t bin_camera_httpd = NULL;
httpd_handle_t bin_stream_httpd = NULL;

bool cameraReady = false;
bool apActive    = false;
bool binIsFull   = false;
unsigned long lastFlapDoneMs = 0;
String lastCommand = "EMPTY";
const char* activeWifiPassword = primaryPassword;

#define PART_BOUNDARY "123456789000000000000987654321"
static const char* STREAM_CONTENT_TYPE =
  "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char* STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char* STREAM_PART =
  "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

// ================================================================
// 4. SERVO CONTROL (2-Way: BIO & NONBIO)
// ================================================================
void writeServoAngle(uint8_t pin, int angle) {
  int clamped = constrain(angle, 0, 180);
  uint32_t pulseUs = map(clamped, 0, 180, 500, 2400);
  uint32_t maxDuty = (1UL << SERVO_RES_BITS);
  uint32_t duty = (pulseUs * maxDuty) / 20000UL;
  ledcWrite(pin, duty);
}

void releaseServo(uint8_t pin) {
  ledcWrite(pin, 0);
}

void initServos() {
  ledcAttachChannel(SERVO_BIO_PIN, SERVO_FREQ_HZ, SERVO_RES_BITS, SERVO_BIO_CH);
  ledcAttachChannel(SERVO_NONBIO_PIN, SERVO_FREQ_HZ, SERVO_RES_BITS, SERVO_NONBIO_CH);
  writeServoAngle(SERVO_BIO_PIN, SERVO_CLOSED_ANGLE);
  writeServoAngle(SERVO_NONBIO_PIN, SERVO_CLOSED_ANGLE);
  delay(400);
  releaseServo(SERVO_BIO_PIN);
  releaseServo(SERVO_NONBIO_PIN);
}

void openBinFlap(uint8_t servoPin, const char* label) {
  if (binIsFull || (millis() - lastFlapDoneMs < 1000)) return;
  lastCommand = label;
  Serial.println(label);
  writeServoAngle(servoPin, SERVO_OPEN_ANGLE);
  delay(FLAP_OPEN_MS);
  writeServoAngle(servoPin, SERVO_CLOSED_ANGLE);
  delay(400);
  releaseServo(servoPin);
  lastFlapDoneMs = millis();
}

// ================================================================
// 5. HELPER: grab one frame as a malloc'd JPEG (caller must free)
// ================================================================
static bool grabJpeg(uint8_t **out, size_t *len) {
  *out = NULL;
  *len = 0;

  camera_fb_t *fb = esp_camera_fb_get();
  if (!fb) return false;

  bool ok = false;
  if (fb->format == PIXFORMAT_JPEG) {
    *out = (uint8_t*)malloc(fb->len);
    if (*out) {
      memcpy(*out, fb->buf, fb->len);
      *len = fb->len;
      ok = true;
    }
  } else {
    ok = frame2jpg(fb, 80, out, len);
  }

  esp_camera_fb_return(fb);
  return ok && *out && *len > 0;
}

static void setCors(httpd_req_t *req) {
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
}

// ================================================================
// 6. HTTP HANDLERS
// ================================================================
static esp_err_t capture_handler(httpd_req_t *req) {
  uint8_t *jpg = NULL;
  size_t len = 0;

  if (!cameraReady || !grabJpeg(&jpg, &len)) {
    Serial.println("[CAM ERROR] Capture failed");
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, "image/jpeg");
  httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=capture.jpg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  setCors(req);

  esp_err_t res = httpd_resp_send(req, (const char*)jpg, len);
  free(jpg);

  Serial.printf("[CAPTURE] %u bytes\n", (unsigned)len);
  return res;
}

static esp_err_t stream_handler(httpd_req_t *req) {
  if (!cameraReady) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
  setCors(req);

  Serial.println("[STREAM] Client connected");

  esp_err_t res = ESP_OK;
  char part_buf[64];

  while (res == ESP_OK) {
    uint8_t *jpg = NULL;
    size_t len = 0;

    if (!grabJpeg(&jpg, &len)) {
      Serial.println("[STREAM] Frame failed");
      res = ESP_FAIL;
      break;
    }

    res = httpd_resp_send_chunk(req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY));
    if (res == ESP_OK) {
      size_t hlen = snprintf(part_buf, sizeof(part_buf), STREAM_PART, (unsigned)len);
      res = httpd_resp_send_chunk(req, part_buf, hlen);
    }
    if (res == ESP_OK) {
      res = httpd_resp_send_chunk(req, (const char*)jpg, len);
    }

    free(jpg);
    delay(30);
  }

  Serial.println("[STREAM] Client disconnected");
  return res;
}

static esp_err_t status_handler(httpd_req_t *req) {
  char json[320];
  bool sta = (WiFi.status() == WL_CONNECTED);
  snprintf(json, sizeof(json),
    "{\"device\":\"%s\",\"camera\":%s,\"mode\":\"%s\",\"ip\":\"%s\","
    "\"rssi\":%d,\"uptime_s\":%lu,\"free_heap\":%u,\"lastCommand\":\"%s\"}",
    DEVICE_ID,
    cameraReady ? "true" : "false",
    sta ? "station" : "ap",
    sta ? WiFi.localIP().toString().c_str() : WiFi.softAPIP().toString().c_str(),
    sta ? WiFi.RSSI() : 0,
    millis() / 1000UL,
    (unsigned)ESP.getFreeHeap(),
    lastCommand.c_str());

  httpd_resp_set_type(req, "application/json");
  setCors(req);
  return httpd_resp_send(req, json, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t sort_handler(httpd_req_t *req) {
  setCors(req);
  char query[64] = {0};
  char typeBuf[24] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    httpd_query_key_value(query, "type", typeBuf, sizeof(typeBuf));
  }
  String type = String(typeBuf);
  type.toUpperCase();

  if (type == "BIO") {
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "OK:BIO", HTTPD_RESP_USE_STRLEN);
    openBinFlap(SERVO_BIO_PIN, "BIO:DIRECT_IP");
    return ESP_OK;
  } else if (type == "NONBIO" || type == "EWASTE") {
    httpd_resp_set_type(req, "text/plain");
    httpd_resp_send(req, "OK:NONBIO", HTTPD_RESP_USE_STRLEN);
    openBinFlap(SERVO_NONBIO_PIN, "NONBIO:DIRECT_IP");
    return ESP_OK;
  }

  httpd_resp_set_status(req, "400 Bad Request");
  httpd_resp_send(req, "Use /sort?type=BIO or /sort?type=NONBIO", HTTPD_RESP_USE_STRLEN);
  return ESP_OK;
}

static esp_err_t options_handler(httpd_req_t *req) {
  setCors(req);
  httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, OPTIONS");
  httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "*");
  return httpd_resp_send(req, NULL, 0);
}

static esp_err_t root_handler(httpd_req_t *req) {
  static const char html[] = R"rawliteral(
<!DOCTYPE html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>RBVP 2026 Smart Dustbin</title></head>
<body style="background:#101820;color:#fff;font-family:Arial;text-align:center;padding:24px">
<h1 style="color:#42d392">SMART DUSTBIN</h1>
<h3>ESP32-CAM Waste Camera (RHYX M21-45)</h3>
<p><a style="color:#58a6ff" href="/capture">Capture JPEG</a> |
<a id="s" style="color:#58a6ff" href="#">Live Stream</a> |
<a style="color:#58a6ff" href="/status">Status (JSON)</a></p>
<p><a style="color:#42d392" href="/sort?type=BIO">Test BIO Flap</a> |
<a style="color:#fbbf24" href="/sort?type=NONBIO">Test NONBIO Flap</a></p>
<img id="v" style="max-width:100%;margin-top:12px;border-radius:8px">
<script>
var u="http://"+location.hostname+":81/stream";
document.getElementById("s").href=u;
document.getElementById("v").src=u;
</script>
</body></html>)rawliteral";

  httpd_resp_set_type(req, "text/html");
  setCors(req);
  return httpd_resp_send(req, html, HTTPD_RESP_USE_STRLEN);
}

// ================================================================
// 7. START HTTP SERVERS
// ================================================================
void startSmartBinCameraServer() {
  httpd_uri_t root_uri    = {}; root_uri.uri = "/";        root_uri.method = HTTP_GET;     root_uri.handler = root_handler;
  httpd_uri_t capture_uri = {}; capture_uri.uri = "/capture"; capture_uri.method = HTTP_GET; capture_uri.handler = capture_handler;
  httpd_uri_t status_uri  = {}; status_uri.uri = "/status";  status_uri.method = HTTP_GET;  status_uri.handler = status_handler;
  httpd_uri_t sort_uri    = {}; sort_uri.uri = "/sort";      sort_uri.method = HTTP_GET;    sort_uri.handler = sort_handler;
  httpd_uri_t stream_uri  = {}; stream_uri.uri = "/stream";  stream_uri.method = HTTP_GET;  stream_uri.handler = stream_handler;
  httpd_uri_t capture_opt = {}; capture_opt.uri = "/capture"; capture_opt.method = HTTP_OPTIONS; capture_opt.handler = options_handler;
  httpd_uri_t status_opt  = {}; status_opt.uri = "/status";  status_opt.method = HTTP_OPTIONS;  status_opt.handler = options_handler;
  httpd_uri_t sort_opt    = {}; sort_opt.uri = "/sort";      sort_opt.method = HTTP_OPTIONS;    sort_opt.handler = options_handler;
  httpd_uri_t stream_opt  = {}; stream_opt.uri = "/stream";  stream_opt.method = HTTP_OPTIONS;  stream_opt.handler = options_handler;

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 80;
  config.max_uri_handlers = 12;
  config.stack_size = 8192;

  if (httpd_start(&bin_camera_httpd, &config) == ESP_OK) {
    httpd_register_uri_handler(bin_camera_httpd, &root_uri);
    httpd_register_uri_handler(bin_camera_httpd, &capture_uri);
    httpd_register_uri_handler(bin_camera_httpd, &status_uri);
    httpd_register_uri_handler(bin_camera_httpd, &sort_uri);
    httpd_register_uri_handler(bin_camera_httpd, &capture_opt);
    httpd_register_uri_handler(bin_camera_httpd, &status_opt);
    httpd_register_uri_handler(bin_camera_httpd, &sort_opt);
    Serial.println("[HTTP] Main server started on :80");
  } else {
    Serial.println("[HTTP ERROR] Main server failed");
  }

  httpd_config_t sconfig = HTTPD_DEFAULT_CONFIG();
  sconfig.server_port = 81;
  sconfig.ctrl_port   = 32769;
  sconfig.stack_size  = 8192;

  if (httpd_start(&bin_stream_httpd, &sconfig) == ESP_OK) {
    httpd_register_uri_handler(bin_stream_httpd, &stream_uri);
    httpd_register_uri_handler(bin_stream_httpd, &stream_opt);
    Serial.println("[HTTP] Stream server started on :81");
  } else {
    Serial.println("[HTTP ERROR] Stream server failed");
  }
}

// ================================================================
// 8. CAMERA INIT (RHYX M21-45 / GC2145 RGB565)
// ================================================================
bool initializeSmartBinCamera() {
  camera_config_t config = {};

  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk  = XCLK_GPIO_NUM;
  config.pin_pclk  = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href  = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn  = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;

  config.xclk_freq_hz = 10000000;
  config.pixel_format = PIXFORMAT_RGB565;   // Required for RHYX M21-45 (GC2145)
  config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  config.fb_count     = 1;

  if (psramFound()) {
    Serial.println("[PSRAM] detected");
    config.frame_size  = FRAMESIZE_QVGA;    // 320x240
    config.fb_location = CAMERA_FB_IN_PSRAM;
  } else {
    Serial.println("[PSRAM] not found - low resolution");
    config.frame_size  = FRAMESIZE_QQVGA;
    config.fb_location = CAMERA_FB_IN_DRAM;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("[CAM ERROR] init failed: 0x%x\n", err);
    return false;
  }

  sensor_t *s = esp_camera_sensor_get();
  if (s) {
    s->set_brightness(s, 1);
    s->set_contrast(s, 1);
    s->set_saturation(s, 0);
  }
  Serial.println("[CAMERA] OK");
  return true;
}

// ================================================================
// 9. WIFI (Tries 012345678 then PW012345678, else Fallback AP)
// ================================================================
void startFallbackAP() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(apSSID, apPassword);
  apActive = true;
  Serial.printf("[WIFI] AP '%s' started. Join it and open http://%s\n",
                apSSID, WiFi.softAPIP().toString().c_str());
}

bool tryConnectWifi(const char* ssidStr, const char* passStr, unsigned long timeoutMs) {
  Serial.printf("[WIFI] Connecting to %s", ssidStr);
  WiFi.disconnect();
  WiFi.begin(ssidStr, passStr);

  unsigned long t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < timeoutMs) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  return (WiFi.status() == WL_CONNECTED);
}

void connectSmartBinWiFi() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);

  bool ok = tryConnectWifi(primarySSID, primaryPassword, 12000);
  if (ok) {
    activeWifiPassword = primaryPassword;
  } else if (strlen(altPrimaryPassword) > 0) {
    ok = tryConnectWifi(primarySSID, altPrimaryPassword, 12000);
    if (ok) activeWifiPassword = altPrimaryPassword;
  }

  if (ok) {
    String ip = WiFi.localIP().toString();
    Serial.printf("[WIFI] Connected. IP: %s  RSSI: %d dBm\n", ip.c_str(), WiFi.RSSI());
    Serial.printf("[READY] Capture: http://%s/capture\n", ip.c_str());
    Serial.printf("[READY] Stream : http://%s:81/stream\n", ip.c_str());
    if (MDNS.begin(MDNS_NAME)) {
      MDNS.addService("http", "tcp", 80);
      Serial.printf("[mDNS] http://%s.local\n", MDNS_NAME);
    }
  } else {
    Serial.println("[WIFI] Router connection failed -> fallback AP");
    startFallbackAP();
  }
}

// ================================================================
// 10. PUSH IMAGE TO RENDER & ACTUATE 2-WAY SERVOS
// ================================================================
void uploadToServer() {
  if (strlen(SERVER_URL) == 0 || !cameraReady || binIsFull) return;
  if (WiFi.status() != WL_CONNECTED) return;

  uint8_t *jpg = NULL;
  size_t len = 0;
  if (!grabJpeg(&jpg, &len)) {
    Serial.println("[UPLOAD] Capture failed");
    return;
  }

  WiFiClientSecure secure;
  WiFiClient plain;
  HTTPClient http;
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  bool begun;
  if (strncmp(SERVER_URL, "https", 5) == 0) {
    secure.setInsecure();
    begun = http.begin(secure, SERVER_URL);
  } else {
    begun = http.begin(plain, SERVER_URL);
  }

  String serverResponse = "";
  if (begun) {
    String ipStr = WiFi.localIP().toString();
    http.addHeader("Content-Type", "image/jpeg");
    http.addHeader("X-Device-Id", DEVICE_ID);
    http.addHeader("X-Device-IP", ipStr);
    http.addHeader("X-ESP-IP", ipStr);

    int code = http.POST(jpg, len);
    Serial.printf("[UPLOAD] %u bytes -> HTTP %d\n", (unsigned)len, code);
    if (code == 200) {
      serverResponse = http.getString();
      serverResponse.trim();
      Serial.printf("[RENDER] %s\n", serverResponse.c_str());
    } else if (code <= 0) {
      Serial.printf("[UPLOAD] Error: %s\n", http.errorToString(code).c_str());
    }
    http.end();
  } else {
    Serial.println("[UPLOAD] Invalid SERVER_URL");
  }
  free(jpg);

  // Actuate 2-way servos AFTER freeing JPEG buffer
  if (serverResponse.startsWith("BIO:")) {
    openBinFlap(SERVO_BIO_PIN, serverResponse.c_str());
  } else if (serverResponse.startsWith("NONBIO:") || serverResponse.startsWith("EWASTE:")) {
    if (serverResponse.startsWith("EWASTE:")) {
      serverResponse = "NONBIO:" + serverResponse.substring(7);
    }
    openBinFlap(SERVO_NONBIO_PIN, serverResponse.c_str());
  }
}

// ================================================================
// 11. SETUP / LOOP
// ================================================================
void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  Serial.begin(115200);
  delay(1000);
  Serial.println("\n=== BOOTING SMART DUSTBIN ESP32-CAM NODE (RHYX M21-45) ===");

  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);

  cameraReady = initializeSmartBinCamera();
  if (!cameraReady) {
    Serial.println("[WARN] Camera failed - network still starting so you can debug via /status");
  }

  initServos();
  connectSmartBinWiFi();
  startSmartBinCameraServer();

  Serial.println("[SYSTEM] NODE READY");
}

void loop() {
  static unsigned long lastUpload = 0;
  static unsigned long lastWifiCheck = 0;

  if (Serial.available()) {
    String status = Serial.readStringUntil('\n');
    status.trim();
    if (status == "STATUS:FULL") binIsFull = true;
    if (status == "STATUS:READY") binIsFull = false;
  }

  if (millis() - lastWifiCheck > 15000) {
    lastWifiCheck = millis();
    if (WiFi.status() != WL_CONNECTED) {
      Serial.println("[WIFI] Lost connection, retrying...");
      WiFi.disconnect();
      WiFi.begin(primarySSID, activeWifiPassword);
    }
  }

  if (millis() - lastUpload >= UPLOAD_INTERVAL_MS) {
    lastUpload = millis();
    uploadToServer();
  }

  delay(50);
}
