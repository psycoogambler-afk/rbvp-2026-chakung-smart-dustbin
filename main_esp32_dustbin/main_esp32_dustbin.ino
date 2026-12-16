#include <ESP32Servo.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

#define CAM_RX_PIN 16
#define CAM_TX_PIN 17
#define METAL_PIN 32
#define RAIN_PIN 34
#define SERVO_PLASTIC_PIN 18
#define SERVO_WET_PIN 19
#define SERVO_METALEW_PIN 27
#define GREEN_LED 25
#define YELLOW_LED 26
#define BLUE_LED 14
#define BUZZER_PIN 23
#define TRIG_PIN 5
#define ECHO_PIN 13
#define OLED_SDA 21
#define OLED_SCL 22
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_ADDRESS 0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
Servo servoPlastic, servoWet, servoMetalEwaste;

void setup() {
  Serial.begin(115200);
  Serial2.begin(9600, SERIAL_8N1, CAM_RX_PIN, CAM_TX_PIN);
  pinMode(METAL_PIN, INPUT_PULLUP);
  pinMode(RAIN_PIN, INPUT);
  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  pinMode(GREEN_LED, OUTPUT);
  pinMode(YELLOW_LED, OUTPUT);
  pinMode(BLUE_LED, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  Wire.begin(OLED_SDA, OLED_SCL);
  display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDRESS);
  servoPlastic.attach(SERVO_PLASTIC_PIN, 500, 2400);
  servoWet.attach(SERVO_WET_PIN, 500, 2400);
  servoMetalEwaste.attach(SERVO_METALEW_PIN, 500, 2400);
}

void loop() {}
