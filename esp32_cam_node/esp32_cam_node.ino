#include "esp_camera.h"
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ============================================================================
// RBVP 2026 — ESP32-CAM 2-Way Smart Dustbin (BIO vs NON-BIO with Direct Servos)
// Supports BOTH:
//   1. Render Cloud Relay (POSTs frames to Render + sends X-ESP-IP header)
//   2. Direct Local IP Server on port 80 (/capture, /sort?type=BIO|NONBIO, /)
//
// SERVO WIRING (on AI-Thinker ESP32-CAM):
//   Bio / Wet Servo Signal     -> GPIO 13
//   Non-Bio / Dry Servo Signal -> GPIO 14
//   Servo +5V (Red)            -> External 5V 3A Power Supply (NOT 3.3V!)
//   Servo GND (Brown/Black)    -> Common GND with ESP32-CAM & 5V Supply
// ============================================================================

const char* ssid = "LLF";
const char* password = "012345678";
const char* serverUrl = "https://rbvp-2026-chakung-hill-smart-dustbin.onrender.com/api/classify";

// --- Direct Servo Pins (2-Type Segregation: BIO & NONBIO) ---
#define SERVO_BIO_PIN        13
#define SERVO_NONBIO_PIN     14
#define SERVO_BIO_CH         2
#define SERVO_NONBIO_CH      3
#define SERVO_FREQ_HZ        50
#define SERVO_RES_BITS       14
#define SERVO_CLOSED_ANGLE   0
#define SERVO_OPEN_ANGLE     90
#define FLAP_OPEN_MS         2200

// AI-Thinker ESP32-CAM Camera Pinout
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

WebServer webServer(80);

bool cameraReady = false;
bool binIsFull = false;
bool webServerStarted = false;
unsigned long lastCapture = 0;
unsigned long lastWifiAttempt = 0;
unsigned long lastFlapDoneMs = 0;
String lastCommand = "EMPTY";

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

void sendCorsHeaders() {
  webServer.sendHeader("Access-Control-Allow-Origin", "*");
  webServer.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  webServer.sendHeader("Access-Control-Allow-Headers", "*");
  webServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate");
}

void handleRoot() {
  sendCorsHeaders();
  String json = "{";
  json += "\"status\":\"OK\",";
  json += "\"ip\":\"" + WiFi.localIP().toString() + "\",";
  json += "\"ssid\":\"" + String(ssid) + "\",";
  json += "\"rssi\":" + String(WiFi.RSSI()) + ",";
  json += "\"binFull\":" + String(binIsFull ? "true" : "false") + ",";
  json += "\"lastCommand\":\"" + lastCommand + "\"";
  json += "}";
  webServer.send(200, "application/json", json);
}

void handleCapture() {
  sendCorsHeaders();
  if (!cameraReady) {
    webServer.send(503, "text/plain", "Camera not ready");
    return;
  }
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    webServer.send(500, "text/plain", "Capture failed");
    return;
  }
  webServer.send_P(200, "image/jpeg", (const char*)fb->buf, fb->len);
  esp_camera_fb_return(fb);
}

void handleSort() {
  sendCorsHeaders();
  String type = webServer.arg("type");
  type.toUpperCase();
  if (type == "BIO") {
    webServer.send(200, "text/plain", "OK:BIO");
    openBinFlap(SERVO_BIO_PIN, "BIO:DIRECT_IP");
  } else if (type == "NONBIO" || type == "EWASTE") {
    webServer.send(200, "text/plain", "OK:NONBIO");
    openBinFlap(SERVO_NONBIO_PIN, "NONBIO:DIRECT_IP");
  } else {
    webServer.send(400, "text/plain", "Use ?type=BIO or ?type=NONBIO");
  }
}

void startLocalWebServer() {
  if (webServerStarted || WiFi.status() != WL_CONNECTED) return;
  webServer.on("/", HTTP_GET, handleRoot);
  webServer.on("/capture", HTTP_GET, handleCapture);
  webServer.on("/sort", HTTP_GET, handleSort);
  webServer.onNotFound([]() {
    sendCorsHeaders();
    if (webServer.method() == HTTP_OPTIONS) {
      webServer.send(204);
    } else {
      webServer.send(404, "text/plain", "Not found");
    }
  });
  webServer.begin();
  webServerStarted = true;
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);
  Serial.print(F("Connecting WiFi: "));
  Serial.println(ssid);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start < 15000)) {
    delay(500);
    Serial.print('.');
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    startLocalWebServer();
    Serial.print(F("CAM:READY IP="));
    Serial.println(WiFi.localIP().toString());
  } else {
    Serial.println(F("CAM:WIFI_FAIL (check 2.4GHz hotspot LLF / 012345678)"));
  }
}

void setup() {
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  // 9600 baud matches Arduino Uno SoftwareSerial (D2/D3) & ESP32 Serial2 (16/15)
  Serial.begin(9600);
  Serial.println();
  Serial.println(F("RBVP 2026 ESP32-CAM Starting (9600 UART)..."));
  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);

  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;
  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;
  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;
  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;
  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk = XCLK_GPIO_NUM;
  config.pin_pclk = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size = FRAMESIZE_QVGA;
  config.jpeg_quality = 12;
  config.fb_count = 1;
  config.grab_mode = CAMERA_GRAB_LATEST;
  config.fb_location = psramFound() ? CAMERA_FB_IN_PSRAM : CAMERA_FB_IN_DRAM;

  if (esp_camera_init(&config) != ESP_OK) {
    Serial.println("CAM:INIT_FAIL");
    delay(3000);
    ESP.restart();
    return;
  }
  cameraReady = true;

  initServos();
  connectWiFi();
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("CAM:WIFI_WAIT");
  }
}

void loop() {
  if (Serial.available()) {
    String status = Serial.readStringUntil('\n');
    status.trim();
    if (status == "STATUS:FULL") binIsFull = true;
    if (status == "STATUS:READY") binIsFull = false;
  }

  if (!cameraReady) return;

  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiAttempt >= 10000) {
      lastWifiAttempt = millis();
      connectWiFi();
    }
    return;
  }

  webServer.handleClient();
  if (binIsFull) return;

  if (millis() - lastCapture >= 1500) {
    lastCapture = millis();
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) return;

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

    bool sorted = false;
    if (http.begin(client, serverUrl)) {
      http.addHeader("Content-Type", "image/jpeg");
      http.addHeader("X-ESP-IP", WiFi.localIP().toString());
      int httpResponseCode = http.POST(fb->buf, fb->len);
      if (httpResponseCode == 200) {
        String response = http.getString();
        response.trim();
        Serial.print(F("[RENDER] 200 -> "));
        Serial.println(response);

        // Strictly 2-type segregation on ESP32-CAM: BIO vs NONBIO
        if (response.startsWith("BIO:")) {
          esp_camera_fb_return(fb);
          http.end();
          openBinFlap(SERVO_BIO_PIN, response.c_str());
          sorted = true;
        } else if (response.startsWith("NONBIO:") || response.startsWith("EWASTE:")) {
          String normalized = response;
          if (normalized.startsWith("EWASTE:")) {
            normalized = "NONBIO:" + normalized.substring(7);
          }
          esp_camera_fb_return(fb);
          http.end();
          openBinFlap(SERVO_NONBIO_PIN, normalized.c_str());
          sorted = true;
        }
      } else {
        Serial.print(F("[RENDER] HTTP ERR: "));
        Serial.print(httpResponseCode);
        Serial.print(F(" "));
        Serial.println(http.errorToString(httpResponseCode));
      }
      if (!sorted) {
        http.end();
      }
    } else {
      Serial.println(F("[RENDER] http.begin failed"));
    }

    if (!sorted) {
      esp_camera_fb_return(fb);
    }
  }
}
