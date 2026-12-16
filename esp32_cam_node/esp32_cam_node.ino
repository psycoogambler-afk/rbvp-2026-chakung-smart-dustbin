#include "esp_camera.h"
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// ============================================================================
// RBVP 2026 — ESP32-CAM Node (AI-Thinker) paired with Arduino Uno
//
// WIRING (ESP32-CAM <-> Arduino Uno):
//   ESP32-CAM U0T (GPIO 1)  ---> Arduino Uno Pin 2 (CAM_RX_PIN)
//   ESP32-CAM U0R (GPIO 3)  <--- 1k+2k Voltage Divider <--- Arduino Uno Pin 3 (CAM_TX_PIN)
//   ESP32-CAM GND           <--> Arduino Uno GND
//   ESP32-CAM 5V            <--- External 5V 3A Supply (do NOT power from Uno 5V pin)
//
// NOTE: Disconnect U0T/U0R from Arduino Uno while flashing this sketch to ESP32-CAM!
// ============================================================================

const char* ssid = "LearningLinksFoundation";
const char* password = "012345678";
const char* serverUrl = "https://rbvp-2026-chakung-hill-smart-dustbin.onrender.com/api/classify";

// AI-Thinker ESP32-CAM Pinout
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

bool cameraReady = false;
bool binIsFull = false;
unsigned long lastCapture = 0;
unsigned long lastWifiAttempt = 0;

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;

  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(ssid, password);

  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && (millis() - start < 15000)) {
    delay(500);
  }
}

void setup() {
  // Disable brownout reset for stable operation on 5V supplies
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  // 9600 baud matches Arduino Uno SoftwareSerial (pins 2 & 3)
  Serial.begin(9600);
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

  connectWiFi();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("CAM:READY");
  } else {
    Serial.println("CAM:WIFI_WAIT");
  }
}

void loop() {
  // Listen for bin fill status from Arduino Uno
  if (Serial.available()) {
    String status = Serial.readStringUntil('\n');
    status.trim();
    if (status == "STATUS:FULL") binIsFull = true;
    if (status == "STATUS:READY") binIsFull = false;
  }

  if (!cameraReady || binIsFull) return;

  // Retry Wi-Fi every 10 seconds if hotspot dropped
  if (WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiAttempt >= 10000) {
      lastWifiAttempt = millis();
      connectWiFi();
      if (WiFi.status() == WL_CONNECTED) {
        Serial.println("CAM:READY");
      }
    }
    return;
  }

  if (millis() - lastCapture >= 1500) {
    lastCapture = millis();
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) return;

    WiFiClientSecure client;
    client.setInsecure();
    HTTPClient http;
    http.setTimeout(15000);

    if (http.begin(client, serverUrl)) {
      http.addHeader("Content-Type", "image/jpeg");
      int httpResponseCode = http.POST(fb->buf, fb->len);
      if (httpResponseCode == 200) {
        String response = http.getString();
        response.trim();
        if (response.startsWith("BIO:") || response.startsWith("NONBIO:") || response.startsWith("EWASTE:")) {
          // Send classification command to Arduino Uno over UART
          Serial.println(response);
          delay(2500);
        }
      }
      http.end();
    }

    esp_camera_fb_return(fb);
  }
}
