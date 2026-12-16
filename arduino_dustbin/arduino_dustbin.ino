#include <Servo.h>
#include <SoftwareSerial.h>

// ============================================================================
// RBVP 2026 — GSSS Chakung Smart Dustbin (Arduino Uno / Nano Controller)
// Connects to ESP32-CAM (esp32_cam_node.ino) over 9600-baud UART.
//
// WIRING (Arduino <-> ESP32-CAM):
//   Arduino Pin 2 (RX)  <--- ESP32-CAM U0T (GPIO 1 / TX)
//   Arduino Pin 3 (TX)  ---> Voltage Divider (1k + 2k) ---> ESP32-CAM U0R (GPIO 3 / RX)
//   Arduino GND         <--> ESP32-CAM GND (Common Ground Required!)
// ============================================================================

// --- UART Pins to ESP32-CAM ---
#define CAM_RX_PIN 2   // Connect to ESP32-CAM U0T (GPIO 1)
#define CAM_TX_PIN 3   // Connect via 5V->3.3V divider to ESP32-CAM U0R (GPIO 3)

// --- Local Offline Sensors ---
#define METAL_PIN 4    // Inductive proximity sensor (active LOW with INPUT_PULLUP)
#define RAIN_PIN  A0   // Raindrop / moisture sensor analog pin (AO)

// --- Ultrasonic Fill-Level Sensor (HC-SR04) ---
#define TRIG_PIN 7
#define ECHO_PIN 8

// --- 3 Bin Flap Servos ---
#define SERVO_PLASTIC_PIN  9
#define SERVO_WET_PIN      10
#define SERVO_METALEW_PIN  11

// --- Status LEDs & Buzzer ---
#define GREEN_LED   5  // Wet / Biodegradable
#define YELLOW_LED  6  // Plastic / Non-Biodegradable
#define BLUE_LED    12 // Metal / E-Waste
#define BUZZER_PIN  13 // Active buzzer

// --- Tuning Constants ---
#define CAM_BAUD            9600
#define SERVO_CLOSED_ANGLE  0
#define SERVO_OPEN_ANGLE    90
#define FLAP_OPEN_MS        2200
#define FLAP_SETTLE_MS      350
#define SORT_COOLDOWN_MS    1000
#define ULTRASONIC_INTERVAL 500
#define FULL_DISTANCE_CM    5.0f
#define RAIN_WET_THRESHOLD  600   // Lower analog reading = wetter (adjust for your sensor)
#define METAL_ACTIVE_STATE  LOW   // Change to HIGH if your proximity sensor is active-HIGH

SoftwareSerial camSerial(CAM_RX_PIN, CAM_TX_PIN);
Servo servoPlastic;
Servo servoWet;
Servo servoMetalEwaste;

enum BinCategory {
  BIN_NONE = 0,
  BIN_BIO,
  BIN_NONBIO,
  BIN_EWASTE
};

// Serial receive line buffer (avoids String heap fragmentation)
char rxBuffer[64];
uint8_t rxIndex = 0;

// Bin state tracking
bool binIsFull = false;
unsigned long lastUltrasonicMs = 0;
unsigned long lastStatusSyncMs = 0;
unsigned long lastSortDoneMs = 0;

// Non-blocking flap state machine
enum FlapState {
  FLAP_IDLE = 0,
  FLAP_OPENING,
  FLAP_CLOSING
};

FlapState flapState = FLAP_IDLE;
BinCategory activeBin = BIN_NONE;
unsigned long flapTimerMs = 0;

// ----------------------------------------------------------------------------
// Helper Functions
// ----------------------------------------------------------------------------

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

void sendCamStatus(bool full) {
  camSerial.println(full ? "STATUS:FULL" : "STATUS:READY");
  Serial.println(full ? "[CAM TX] STATUS:FULL" : "[CAM TX] STATUS:READY");
}

float readDistanceCm() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);

  // Timeout 25ms (~4.3m max range) so loop stays responsive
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

uint8_t getServoPinForBin(BinCategory bin) {
  switch (bin) {
    case BIN_BIO:    return SERVO_WET_PIN;
    case BIN_NONBIO: return SERVO_PLASTIC_PIN;
    case BIN_EWASTE: return SERVO_METALEW_PIN;
    default:         return 0;
  }
}

void closeAllServosAtBoot() {
  servoPlastic.attach(SERVO_PLASTIC_PIN);
  servoWet.attach(SERVO_WET_PIN);
  servoMetalEwaste.attach(SERVO_METALEW_PIN);

  servoPlastic.write(SERVO_CLOSED_ANGLE);
  servoWet.write(SERVO_CLOSED_ANGLE);
  servoMetalEwaste.write(SERVO_CLOSED_ANGLE);
  delay(400);

  servoPlastic.detach();
  servoWet.detach();
  servoMetalEwaste.detach();
}

void triggerFlap(BinCategory bin, const char* source, const char* label) {
  if (bin == BIN_NONE || binIsFull || flapState != FLAP_IDLE) return;
  if (millis() - lastSortDoneMs < SORT_COOLDOWN_MS) return;

  Servo* s = getServoForBin(bin);
  uint8_t pin = getServoPinForBin(bin);
  if (!s || pin == 0) return;

  Serial.print(F("[SORT] Source="));
  Serial.print(source);
  Serial.print(F(" | Label="));
  Serial.println(label);

  setLeds(bin == BIN_BIO, bin == BIN_NONBIO, bin == BIN_EWASTE);
  beep(1, 80, 0);

  s->attach(pin);
  s->write(SERVO_OPEN_ANGLE);

  activeBin = bin;
  flapState = FLAP_OPENING;
  flapTimerMs = millis();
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
    if (s) s->detach();
    setLeds(false, false, false);
    activeBin = BIN_NONE;
    flapState = FLAP_IDLE;
    lastSortDoneMs = now;

    // Discard buffered camera frames that arrived while the flap was moving
    while (camSerial.available()) camSerial.read();
    rxIndex = 0;
  }
}

void handleCamCommand(const char* cmd) {
  if (strncmp(cmd, "BIO:", 4) == 0) {
    triggerFlap(BIN_BIO, "ESP32-CAM", cmd + 4);
  } else if (strncmp(cmd, "NONBIO:", 7) == 0) {
    triggerFlap(BIN_NONBIO, "ESP32-CAM", cmd + 7);
  } else if (strncmp(cmd, "EWASTE:", 7) == 0) {
    triggerFlap(BIN_EWASTE, "ESP32-CAM", cmd + 7);
  }
}

void pollCamSerial() {
  while (camSerial.available() > 0) {
    char c = (char)camSerial.read();
    if (c == '\r') continue;

    if (c == '\n') {
      rxBuffer[rxIndex] = '\0';
      if (rxIndex > 0) {
        Serial.print(F("[CAM RX] "));
        Serial.println(rxBuffer);
        handleCamCommand(rxBuffer);
      }
      rxIndex = 0;
    } else if (rxIndex < sizeof(rxBuffer) - 1) {
      // Ignore non-printable boot noise from ESP32-CAM
      if (c >= 32 && c <= 126) {
        rxBuffer[rxIndex++] = c;
      }
    } else {
      // Line too long; reset buffer cleanly
      rxIndex = 0;
    }
  }
}

void checkLocalSensors() {
  if (flapState != FLAP_IDLE || binIsFull) return;
  if (millis() - lastSortDoneMs < SORT_COOLDOWN_MS) return;

  // Priority 1: Inductive metal proximity sensor
  if (digitalRead(METAL_PIN) == METAL_ACTIVE_STATE) {
    triggerFlap(BIN_EWASTE, "METAL_SENSOR", "METAL_ITEM");
    return;
  }

  // Priority 2: Raindrop / moisture sensor for wet biodegradable waste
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
  } else if (flapState == FLAP_IDLE && (now - lastStatusSyncMs >= 5000)) {
    // Periodic heartbeat so ESP32-CAM stays synced after a reboot
    sendCamStatus(binIsFull);
    lastStatusSyncMs = now;
  }
}

// ----------------------------------------------------------------------------
// Setup & Main Loop
// ----------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  camSerial.begin(CAM_BAUD);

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

  closeAllServosAtBoot();
  sendCamStatus(false);

  Serial.println(F("RBVP 2026 Smart Dustbin (Arduino + ESP32-CAM) Ready"));
}

void loop() {
  updateFlapStateMachine();
  checkFillLevel();
  checkLocalSensors();
  pollCamSerial();
}
