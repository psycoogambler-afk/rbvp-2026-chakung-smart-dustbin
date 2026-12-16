#include <ESP32Servo.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ============================================================================
// RBVP 2026 — GSSS Chakung Smart Dustbin (Main ESP32 Dev Module Controller)
// Connects to ESP32-CAM over Serial2 (115200 baud):
//   ESP32 Dev Module GPIO 16 (RX2) <--- ESP32-CAM U0T (GPIO 1)
//   ESP32 Dev Module GPIO 15 (TX2) ---> ESP32-CAM U0R (GPIO 3)
//   Common GND required. Use external 5V 3A supply for servos + boards.
// ============================================================================

#define CAM_RX_PIN         16
#define CAM_TX_PIN         15
#define METAL_PIN          32
#define RAIN_PIN           34
#define SERVO_PLASTIC_PIN  18
#define SERVO_WET_PIN      19
#define SERVO_METALEW_PIN  27
#define GREEN_LED          25
#define YELLOW_LED         26
#define BLUE_LED           14
#define BUZZER_PIN         23
#define TRIG_PIN            5
#define ECHO_PIN           13
#define OLED_SDA           21
#define OLED_SCL           22
#define SCREEN_WIDTH      128
#define SCREEN_HEIGHT      64
#define OLED_ADDRESS     0x3C

// --- Tuning Constants ---
#define CAM_BAUD            115200
#define SERVO_CLOSED_ANGLE  0
#define SERVO_OPEN_ANGLE    90
#define FLAP_OPEN_MS        2200
#define FLAP_SETTLE_MS      350
#define SORT_COOLDOWN_MS    1000
#define ULTRASONIC_INTERVAL 500
#define FULL_DISTANCE_CM    5.0f
#define RAIN_WET_THRESHOLD  2000  // ESP32 12-bit ADC (0..4095); lower = wetter
#define METAL_ACTIVE_STATE  LOW   // Change to HIGH if proximity sensor outputs HIGH on metal

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
Servo servoPlastic, servoWet, servoMetalEwaste;

enum BinCategory {
  BIN_NONE = 0,
  BIN_BIO,
  BIN_NONBIO,
  BIN_EWASTE
};

enum FlapState {
  FLAP_IDLE = 0,
  FLAP_OPENING,
  FLAP_CLOSING
};

bool oledReady = false;
bool binIsFull = false;
FlapState flapState = FLAP_IDLE;
BinCategory activeBin = BIN_NONE;

unsigned long flapTimerMs = 0;
unsigned long lastUltrasonicMs = 0;
unsigned long lastStatusSyncMs = 0;
unsigned long lastSortDoneMs = 0;

uint16_t bioCount = 0;
uint16_t plasticCount = 0;
uint16_t ewasteCount = 0;

char rxBuffer[96];
uint8_t rxIndex = 0;
String camStatusText = "CAM:WAIT";
String lastActionText = "READY";

void setLeds(bool green, bool yellow, bool blue) {
  digitalWrite(GREEN_LED, green ? HIGH : LOW);
  digitalWrite(YELLOW_LED, yellow ? HIGH : LOW);
  digitalWrite(BLUE_LED, blue ? HIGH : LOW);
}

void beep(uint8_t count, unsigned int onMs, unsigned int offMs) {
  for (uint8_t i = 0; i < count; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    delay(onMs);
    digitalWrite(BUZZER_PIN, LOW);
    if (i + 1 < count) delay(offMs);
  }
}

void updateOled() {
  if (!oledReady) return;
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);

  display.setCursor(0, 0);
  display.println(F("RBVP 2026 CHAKUNG BIN"));
  display.drawLine(0, 10, 127, 10, SSD1306_WHITE);

  display.setCursor(0, 14);
  display.print(F("State: "));
  display.println(binIsFull ? "BIN FULL!" : lastActionText.c_str());

  display.setCursor(0, 26);
  display.println(camStatusText.substring(0, 21));

  display.setCursor(0, 39);
  display.print(F("Wet:"));
  display.print(bioCount);
  display.print(F(" Pla:"));
  display.print(plasticCount);

  display.setCursor(0, 51);
  display.print(F("Met/E:"));
  display.print(ewasteCount);
  display.print(F(" [OFFLINE OK]"));

  display.display();
}

void sendCamStatus(bool full) {
  Serial2.println(full ? "STATUS:FULL" : "STATUS:READY");
  Serial.println(full ? "[CAM TX] STATUS:FULL" : "[CAM TX] STATUS:READY");
}

float readDistanceCm() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  unsigned long duration = pulseIn(ECHO_PIN, HIGH, 25000UL);
  if (duration == 0) return -1.0f;
  return (duration * 0.0343f) / 2.0f;
}

Servo* getServoForBin(BinCategory bin) {
  switch (bin) {
    case BIN_BIO:    return &servoWet;
    case BIN_NONBIO: return &servoPlastic;
    case BIN_EWASTE: return &servoMetalEwaste;
    default:         return nullptr;
  }
}

void triggerFlap(BinCategory bin, const char* source, const char* label) {
  if (bin == BIN_NONE || binIsFull || flapState != FLAP_IDLE) return;
  if (millis() - lastSortDoneMs < SORT_COOLDOWN_MS) return;

  Servo* s = getServoForBin(bin);
  if (!s) return;

  Serial.print(F("[SORT] Source="));
  Serial.print(source);
  Serial.print(F(" | Label="));
  Serial.println(label);

  if (bin == BIN_BIO) {
    bioCount++;
    lastActionText = "WET / BIO";
  } else if (bin == BIN_NONBIO) {
    plasticCount++;
    lastActionText = "PLASTIC";
  } else if (bin == BIN_EWASTE) {
    ewasteCount++;
    lastActionText = "METAL/E-W";
  }

  setLeds(bin == BIN_BIO, bin == BIN_NONBIO, bin == BIN_EWASTE);
  beep(1, 80, 0);
  s->write(SERVO_OPEN_ANGLE);

  activeBin = bin;
  flapState = FLAP_OPENING;
  flapTimerMs = millis();
  updateOled();
}

void updateFlapStateMachine() {
  if (flapState == FLAP_IDLE) return;

  unsigned long now = millis();
  Servo* s = getServoForBin(activeBin);

  if (flapState == FLAP_OPENING && (now - flapTimerMs >= FLAP_OPEN_MS)) {
    if (s) s->write(SERVO_CLOSED_ANGLE);
    flapState = FLAP_CLOSING;
    flapTimerMs = now;
  } else if (flapState == FLAP_CLOSING && (now - flapTimerMs >= FLAP_SETTLE_MS)) {
    setLeds(false, false, false);
    activeBin = BIN_NONE;
    flapState = FLAP_IDLE;
    lastSortDoneMs = now;
    lastActionText = "READY";
    updateOled();

    while (Serial2.available()) Serial2.read();
    rxIndex = 0;
  }
}

void handleCamLine(const char* line) {
  if (strncmp(line, "CAM:", 4) == 0) {
    camStatusText = String(line);
    updateOled();
    return;
  }
  if (strncmp(line, "BIO:", 4) == 0) {
    triggerFlap(BIN_BIO, "ESP32-CAM", line + 4);
  } else if (strncmp(line, "NONBIO:", 7) == 0) {
    triggerFlap(BIN_NONBIO, "ESP32-CAM", line + 7);
  } else if (strncmp(line, "EWASTE:", 7) == 0) {
    triggerFlap(BIN_EWASTE, "ESP32-CAM", line + 7);
  }
}

void pollCamSerial() {
  while (Serial2.available() > 0) {
    char c = (char)Serial2.read();
    if (c == '\r') continue;

    if (c == '\n') {
      rxBuffer[rxIndex] = '\0';
      if (rxIndex > 0) {
        Serial.print(F("[CAM RX] "));
        Serial.println(rxBuffer);
        handleCamLine(rxBuffer);
      }
      rxIndex = 0;
    } else if (rxIndex < sizeof(rxBuffer) - 1) {
      if (c >= 32 && c <= 126) {
        rxBuffer[rxIndex++] = c;
      }
    } else {
      rxIndex = 0;
    }
  }
}

void checkLocalSensors() {
  if (flapState != FLAP_IDLE || binIsFull) return;
  if (millis() - lastSortDoneMs < SORT_COOLDOWN_MS) return;

  if (digitalRead(METAL_PIN) == METAL_ACTIVE_STATE) {
    triggerFlap(BIN_EWASTE, "METAL_SENSOR", "METAL_ITEM");
    return;
  }

  int rainVal = analogRead(RAIN_PIN);
  if (rainVal < RAIN_WET_THRESHOLD) {
    triggerFlap(BIN_BIO, "MOISTURE_SENSOR", "WET_WASTE");
    return;
  }
}

void checkFillLevel() {
  unsigned long now = millis();
  if (now - lastUltrasonicMs < ULTRASONIC_INTERVAL) return;
  lastUltrasonicMs = now;

  float dist = readDistanceCm();
  if (dist < 0) return;

  bool nowFull = (dist <= FULL_DISTANCE_CM);
  if (nowFull != binIsFull) {
    binIsFull = nowFull;
    sendCamStatus(binIsFull);
    lastStatusSyncMs = now;

    if (binIsFull) {
      setLeds(true, true, true);
      beep(3, 120, 80);
    } else {
      setLeds(false, false, false);
    }
    updateOled();
  } else if (flapState == FLAP_IDLE && (now - lastStatusSyncMs >= 5000)) {
    sendCamStatus(binIsFull);
    lastStatusSyncMs = now;
  }
}

void setup() {
  Serial.begin(115200);
  Serial2.begin(CAM_BAUD, SERIAL_8N1, CAM_RX_PIN, CAM_TX_PIN);

  pinMode(METAL_PIN, INPUT_PULLUP);
  pinMode(RAIN_PIN, INPUT);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);

  pinMode(GREEN_LED, OUTPUT);
  pinMode(YELLOW_LED, OUTPUT);
  pinMode(BLUE_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  setLeds(false, false, false);
  digitalWrite(BUZZER_PIN, LOW);

  Wire.begin(OLED_SDA, OLED_SCL);
  oledReady = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS);

  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  ESP32PWM::allocateTimer(2);
  ESP32PWM::allocateTimer(3);
  servoPlastic.setPeriodHertz(50);
  servoWet.setPeriodHertz(50);
  servoMetalEwaste.setPeriodHertz(50);
  servoPlastic.attach(SERVO_PLASTIC_PIN, 500, 2400);
  servoWet.attach(SERVO_WET_PIN, 500, 2400);
  servoMetalEwaste.attach(SERVO_METALEW_PIN, 500, 2400);

  servoPlastic.write(SERVO_CLOSED_ANGLE);
  servoWet.write(SERVO_CLOSED_ANGLE);
  servoMetalEwaste.write(SERVO_CLOSED_ANGLE);

  sendCamStatus(false);
  updateOled();
  Serial.println(F("RBVP 2026 Smart Dustbin (ESP32 Dev Module) Ready"));
}

void loop() {
  updateFlapStateMachine();
  checkFillLevel();
  checkLocalSensors();
  pollCamSerial();
}
