/* ============================================================================
 *  SMART DUSTBIN AI  —  ESP32 DevKit V1  +  FreeRTOS
 * ============================================================================
 *  A touchless smart dustbin with:
 *    - Hand-proximity triggered lid (HC-SR04 #1)
 *    - Bin fill-level monitoring       (HC-SR04 #2)
 *    - MG996R servo controlled lid
 *    - Animated SSD1306 OLED dashboard (boot / idle / welcome / thank-you)
 *    - RGB LED mood lighting
 *    - Active buzzer melodies
 *
 *  Board   : ESP32 DevKit V1 (38-pin, dual core)
 *  IDE     : Arduino IDE 1.8.19 / 2.x
 *  Core    : ESP32 Arduino Core 2.x
 *
 *  REQUIRED LIBRARIES (Arduino Library Manager):
 *    1. Adafruit GFX Library
 *    2. Adafruit SSD1306
 *    3. ESP32Servo          (by Kevin Harrington / madhephaestus)
 *
 * ============================================================================
 *  WIRING TABLE
 * ============================================================================
 *   COMPONENT                | PIN ON COMPONENT | ESP32 GPIO   | NOTES
 *   --------------------------|-------------------|--------------|-------------------------------
 *   SSD1306 OLED (I2C 128x64) | VCC               | 3V3          |
 *                              | GND               | GND          |
 *                              | SDA               | GPIO 21      |
 *                              | SCL               | GPIO 22      |
 *   HC-SR04 #1  (Hand sensor) | VCC               | 5V (VIN)     |
 *                              | TRIG              | GPIO 5       |
 *                              | ECHO              | GPIO 18      | Use a 5V->3.3V divider!
 *                              | GND               | GND          |
 *   HC-SR04 #2  (Fill sensor) | VCC               | 5V (VIN)     | Mounted inside lid, facing down
 *                              | TRIG              | GPIO 19      |
 *                              | ECHO              | GPIO 23      | Use a 5V->3.3V divider!
 *                              | GND               | GND          |
 *   MG996R Servo (Lid)        | Signal            | GPIO 13      |
 *                              | VCC               | External 5-6V| DO NOT power from ESP32 5V pin
 *                              | GND               | Common GND with ESP32 |
 *   RGB LED (common cathode)  | Red               | GPIO 25      | 220ohm resistor in series
 *                              | Green             | GPIO 26      | 220ohm resistor in series
 *                              | Blue              | GPIO 27      | 220ohm resistor in series
 *                              | Cathode           | GND          |
 *   Active Buzzer              | +                 | GPIO 14      |
 *                              | -                 | GND          |
 *   --------------------------|-------------------|--------------|-------------------------------
 *   IMPORTANT: HC-SR04 ECHO pins are 5V logic. A resistor divider
 *   (e.g. 1k in series + 2k to GND) MUST be used to protect the
 *   ESP32's 3.3V-only GPIO inputs.
 * ============================================================================
 *
 *  FreeRTOS TASK MAP
 * ============================================================================
 *   TaskOLED     -> Core 0   Renders boot / idle / welcome / thank-you screens
 *   TaskEffects  -> Core 0   Drives RGB LED + buzzer, state-reactive
 *   TaskSensor   -> Core 1   Reads both HC-SR04 sensors, runs state machine
 *   TaskServo    -> Core 1   Smooth non-blocking lid open/close
 *
 *   All shared data is protected by a FreeRTOS mutex (dataMutex).
 * ============================================================================
 */

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <ESP32Servo.h>

/* ==========================================================================
 *  PIN DEFINITIONS
 * ========================================================================== */
#define SDA_PIN        21
#define SCL_PIN        22

#define TRIG_HAND       5
#define ECHO_HAND      18
#define TRIG_FILL      19
#define ECHO_FILL      23

#define SERVO_PIN      13

#define LED_R          25
#define LED_G          26
#define LED_B          27

#define BUZZER_PIN     14

/* ==========================================================================
 *  DISPLAY CONFIG
 * ========================================================================== */
#define SCREEN_WIDTH   128
#define SCREEN_HEIGHT  64
#define OLED_ADDR      0x3C

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, -1);
Servo lidServo;

/* ==========================================================================
 *  SYSTEM CONSTANTS
 * ========================================================================== */
#define HAND_TRIGGER_DIST_CM   20.0f   // lid opens when hand closer than this
#define WELCOME_HOLD_MS        5000UL  // lid stays open this long
#define THANKYOU_HOLD_MS       2500UL  // thank-you screen duration

#define BIN_EMPTY_DIST_CM      30.0f   // sensor->trash distance when bin is EMPTY
#define BIN_FULL_DIST_CM        3.0f   // sensor->trash distance when bin is FULL
#define BIN_FULL_THRESHOLD     90.0f   // percent at which BIN FULL warning shows

#define SERVO_OPEN_ANGLE       180
#define SERVO_CLOSED_ANGLE       0

#define NUM_STARS               14

/* ==========================================================================
 *  SYSTEM STATE MACHINE
 * ========================================================================== */
typedef enum {
  STATE_BOOT = 0,
  STATE_IDLE,
  STATE_WELCOME,
  STATE_THANKYOU
} SystemState;

typedef struct {
  float        handDistance;   // cm, -1 = no echo / out of range
  float        fillPercent;    // 0-100
  bool         binFull;        // true when fillPercent >= threshold
  SystemState  state;
  unsigned long stateEnterTime;
} SharedData;

static SharedData shared;
static SemaphoreHandle_t dataMutex;

static TaskHandle_t hOLED, hSensor, hServo, hEffects;

/* Decorative night-sky star field (reused across all screens) */
int starX[NUM_STARS];
int starY[NUM_STARS];

/* ==========================================================================
 *  SHARED-STATE HELPERS  (mutex protected)
 * ========================================================================== */
SharedData readShared() {
  SharedData copy;
  if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
    copy = shared;
    xSemaphoreGive(dataMutex);
  }
  return copy;
}

void setState(SystemState s) {
  if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
    shared.state = s;
    shared.stateEnterTime = millis();
    xSemaphoreGive(dataMutex);
  }
}

/* ==========================================================================
 *  ULTRASONIC DISTANCE MEASUREMENT
 * ========================================================================== */
float measureDistanceCM(int trigPin, int echoPin) {
  digitalWrite(trigPin, LOW);
  delayMicroseconds(2);
  digitalWrite(trigPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(trigPin, LOW);

  // 25ms timeout ~= 4m max range, prevents task from blocking forever
  unsigned long duration = pulseIn(echoPin, HIGH, 25000UL);
  if (duration == 0) return -1.0f;   // timeout / out of range

  float distanceCM = (duration * 0.0343f) / 2.0f;
  return distanceCM;
}

/* ==========================================================================
 *  DRAWING HELPERS  (OLED)
 * ========================================================================== */
void drawStars(int frame) {
  for (int i = 0; i < NUM_STARS; i++) {
    // twinkle: skip roughly 1/3 of stars each frame for a shimmer effect
    if ((i + frame) % 3 != 0) {
      display.drawPixel(starX[i], starY[i], SSD1306_WHITE);
    }
  }
}

void drawMoon(int cx, int cy, int r) {
  display.fillCircle(cx, cy, r, SSD1306_WHITE);
  display.fillCircle(cx + r / 2, cy - r / 3, r, SSD1306_BLACK); // crescent cutout
}

void drawBatteryIcon(int x, int y) {
  display.drawRect(x, y, 16, 7, SSD1306_WHITE);
  display.fillRect(x + 16, y + 2, 2, 3, SSD1306_WHITE);   // terminal nub
  display.fillRect(x + 2, y + 2, 10, 3, SSD1306_WHITE);   // charge level (placeholder)
}

void drawSignalIcon(int x, int y) {
  for (int i = 0; i < 4; i++) {
    int barH = 2 * (i + 1);
    display.fillRect(x + i * 4, y + 8 - barH, 3, barH, SSD1306_WHITE);
  }
}

/* ---- Boot Screen ----------------------------------------------------- */
void drawBootScreen(int progress) {
  display.clearDisplay();
  drawStars(progress / 5);
  drawMoon(18, 14, 8);

  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(1);
  display.setCursor(38, 6);
  display.println(F("SMART"));
  display.setCursor(32, 18);
  display.println(F("DUSTBIN AI"));

  display.drawRect(14, 42, 100, 10, SSD1306_WHITE);
  int fillW = map(progress, 0, 100, 0, 96);
  display.fillRect(16, 44, fillW, 6, SSD1306_WHITE);

  display.setCursor(46, 55);
  display.print(F("Booting "));
  display.print(progress);
  display.print(F("%"));

  display.display();
}

/* ---- Idle Dashboard ---------------------------------------------------*/
void drawIdleDashboard(SharedData &d, int frame) {
  display.clearDisplay();
  drawStars(frame / 4);

  // Header row
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.print(F("DUSTBIN AI"));
  drawSignalIcon(72, 0);
  drawBatteryIcon(96, 0);
  display.drawFastHLine(0, 10, 128, SSD1306_WHITE);

  // Distance panel
  display.setCursor(2, 14);
  display.print(F("DISTANCE"));
  display.setTextSize(2);
  display.setCursor(2, 24);
  if (d.handDistance > 0 && d.handDistance < 400) {
    display.print((int)d.handDistance);
    display.print(F("cm"));
  } else {
    display.print(F("--"));
  }

  // Fill percentage panel
  display.setTextSize(1);
  display.setCursor(80, 14);
  display.print(F("FILL"));
  display.setTextSize(2);
  display.setCursor(80, 24);
  display.print((int)d.fillPercent);
  display.print(F("%"));

  // Animated fill progress bar
  display.drawRect(2, 44, 124, 8, SSD1306_WHITE);
  int barW = map((int)d.fillPercent, 0, 100, 0, 120);
  display.fillRect(4, 46, barW, 4, SSD1306_WHITE);

  // Status line
  display.setTextSize(1);
  display.setCursor(2, 56);
  if (d.binFull) {
    if ((frame / 6) % 2 == 0) display.print(F("!! BIN FULL - EMPTY NOW !!"));
  } else {
    display.print(F("STATUS: READY"));
    if ((frame / 8) % 2 == 0) display.fillCircle(122, 58, 2, SSD1306_WHITE);
  }

  display.display();
}

/* ---- Welcome Screen -----------------------------------------------------*/
void drawWelcomeScreen(int frame) {
  display.clearDisplay();
  drawStars(frame / 4);

  display.setTextSize(2);
  display.setTextColor(SSD1306_WHITE);
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds("WELCOME", 0, 0, &x1, &y1, &w, &h);
  display.setCursor((SCREEN_WIDTH - w) / 2, 6);
  display.print(F("WELCOME"));

  display.setTextSize(1);
  display.setCursor(18, 27);
  display.print(F("Lid Opening..."));

  // Opening-lid animation: two arms sweeping outward + bin body
  int openAmt = min(frame * 3, 40);
  display.drawLine(64, 46, 64 - openAmt, 46 - 12, SSD1306_WHITE);
  display.drawLine(64, 46, 64 + openAmt, 46 - 12, SSD1306_WHITE);
  display.drawRoundRect(34, 46, 60, 16, 3, SSD1306_WHITE);

  display.display();
}

/* ---- Thank-You Screen ----------------------------------------------------*/
void drawThankYouScreen(int frame) {
  display.clearDisplay();
  drawStars(frame / 4);

  display.setTextSize(2);
  display.setTextColor(SSD1306_WHITE);
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds("THANK YOU", 0, 0, &x1, &y1, &w, &h);
  display.setCursor((SCREEN_WIDTH - w) / 2, 8);
  display.print(F("THANK YOU"));

  display.setTextSize(1);
  display.getTextBounds("Recycle More!", 0, 0, &x1, &y1, &w, &h);
  display.setCursor((SCREEN_WIDTH - w) / 2, 32);
  display.print(F("Recycle More!"));

  // Blinking leaf/eco icon
  if ((frame / 5) % 2 == 0) {
    display.fillCircle(58, 50, 3, SSD1306_WHITE);
    display.fillCircle(64, 50, 3, SSD1306_WHITE);
    display.fillTriangle(52, 52, 70, 52, 61, 60, SSD1306_WHITE);
  }

  display.display();
}

/* ==========================================================================
 *  TASK: TaskOLED   (Core 0)
 *  Owns the display; renders the correct screen for the current state.
 * ========================================================================== */
void TaskOLED(void *pvParameters) {
  Wire.begin(SDA_PIN, SCL_PIN);

  if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) {
    // OLED not found - delete this task only, rest of system keeps running
    vTaskDelete(NULL);
  }
  display.clearDisplay();
  display.display();

  randomSeed(analogRead(34));
  for (int i = 0; i < NUM_STARS; i++) {
    starX[i] = random(0, SCREEN_WIDTH);
    starY[i] = random(0, SCREEN_HEIGHT);
  }

  // ---- Startup animation ----
  for (int p = 0; p <= 100; p += 4) {
    drawBootScreen(p);
    vTaskDelay(pdMS_TO_TICKS(60));
  }
  setState(STATE_IDLE);

  int frame = 0;
  for (;;) {
    SharedData d = readShared();

    switch (d.state) {
      case STATE_IDLE:     drawIdleDashboard(d, frame);  break;
      case STATE_WELCOME:  drawWelcomeScreen(frame);     break;
      case STATE_THANKYOU: drawThankYouScreen(frame);    break;
      default: break;
    }

    frame++;
    vTaskDelay(pdMS_TO_TICKS(50));   // ~20 FPS
  }
}

/* ==========================================================================
 *  TASK: TaskSensor   (Core 1)
 *  Reads both ultrasonic sensors and runs the main state machine.
 * ========================================================================== */
void TaskSensor(void *pvParameters) {
  pinMode(TRIG_HAND, OUTPUT);
  pinMode(ECHO_HAND, INPUT);
  pinMode(TRIG_FILL, OUTPUT);
  pinMode(ECHO_FILL, INPUT);

  unsigned long lastFillRead = 0;

  for (;;) {
    float hDist = measureDistanceCM(TRIG_HAND, ECHO_HAND);

    // Fill sensor is read less frequently - bin level changes slowly
    if (millis() - lastFillRead > 800) {
      float fDist = measureDistanceCM(TRIG_FILL, ECHO_FILL);
      lastFillRead = millis();

      if (fDist > 0) {
        float pct = 100.0f - ((fDist - BIN_FULL_DIST_CM) /
                    (BIN_EMPTY_DIST_CM - BIN_FULL_DIST_CM)) * 100.0f;
        pct = constrain(pct, 0.0f, 100.0f);

        if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
          shared.fillPercent = pct;
          shared.binFull = (pct >= BIN_FULL_THRESHOLD);
          xSemaphoreGive(dataMutex);
        }
      }
    }

    SystemState st;
    unsigned long enterT;

    if (xSemaphoreTake(dataMutex, portMAX_DELAY) == pdTRUE) {
      if (hDist > 0) shared.handDistance = hDist;
      st = shared.state;
      enterT = shared.stateEnterTime;
      xSemaphoreGive(dataMutex);
    } else {
      st = STATE_IDLE; enterT = millis();
    }

    // ---- State machine transitions ----
    if (st == STATE_IDLE && hDist > 0 && hDist <= HAND_TRIGGER_DIST_CM) {
      setState(STATE_WELCOME);
    } else if (st == STATE_WELCOME && (millis() - enterT) >= WELCOME_HOLD_MS) {
      setState(STATE_THANKYOU);
    } else if (st == STATE_THANKYOU && (millis() - enterT) >= THANKYOU_HOLD_MS) {
      setState(STATE_IDLE);
    }

    vTaskDelay(pdMS_TO_TICKS(120));
  }
}

/* ==========================================================================
 *  TASK: TaskServo   (Core 1)
 *  Smooth, non-blocking lid open/close driven purely by system state.
 * ========================================================================== */
void TaskServo(void *pvParameters) {
  lidServo.setPeriodHertz(50);
  lidServo.attach(SERVO_PIN, 500, 2400);
  lidServo.write(SERVO_CLOSED_ANGLE);

  int currentAngle = SERVO_CLOSED_ANGLE;

  for (;;) {
    SystemState st = readShared().state;
    int target = (st == STATE_WELCOME) ? SERVO_OPEN_ANGLE : SERVO_CLOSED_ANGLE;

    if (currentAngle != target) {
      int step = (target > currentAngle) ? 2 : -2;
      while (currentAngle != target) {
        currentAngle += step;
        if ((step > 0 && currentAngle > target) ||
            (step < 0 && currentAngle < target)) {
          currentAngle = target;
        }
        lidServo.write(currentAngle);
        vTaskDelay(pdMS_TO_TICKS(12));   // smooth sweep, never blocks other tasks
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

/* ==========================================================================
 *  TASK: TaskEffects   (Core 0)
 *  Drives the RGB LED and buzzer based on the current system state.
 * ========================================================================== */
void setRGB(bool r, bool g, bool b) {
  digitalWrite(LED_R, r ? HIGH : LOW);
  digitalWrite(LED_G, g ? HIGH : LOW);
  digitalWrite(LED_B, b ? HIGH : LOW);
}

// One-shot melody played once when entering WELCOME state
void playWelcomeMelody() {
  const int beat[] = {80, 40, 80, 40, 150};
  for (int i = 0; i < 5; i++) {
    digitalWrite(BUZZER_PIN, (i % 2 == 0) ? HIGH : LOW);
    vTaskDelay(pdMS_TO_TICKS(beat[i]));
  }
  digitalWrite(BUZZER_PIN, LOW);
}

// One-shot melody played once when entering THANK-YOU state
void playThankYouMelody() {
  for (int i = 0; i < 3; i++) {
    digitalWrite(BUZZER_PIN, HIGH);
    vTaskDelay(pdMS_TO_TICKS(120));
    digitalWrite(BUZZER_PIN, LOW);
    vTaskDelay(pdMS_TO_TICKS(120));
  }
}

void TaskEffects(void *pvParameters) {
  pinMode(LED_R, OUTPUT);
  pinMode(LED_G, OUTPUT);
  pinMode(LED_B, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  digitalWrite(BUZZER_PIN, LOW);

  SystemState lastState = STATE_BOOT;
  bool blinkOn = false;
  unsigned long lastBlink = 0;
  unsigned long lastFullBeep = 0;

  for (;;) {
    SharedData d = readShared();

    // ---- One-shot effects on state ENTRY ----
    if (d.state != lastState) {
      if (d.state == STATE_WELCOME) {
        setRGB(false, true, false);
        playWelcomeMelody();
      } else if (d.state == STATE_THANKYOU) {
        playThankYouMelody();
      }
      lastState = d.state;
    }

    // ---- Continuous per-state effects ----
    switch (d.state) {
      case STATE_IDLE:
        if (d.binFull) {
          // Bin-full warning: fast red/blue alternate + periodic beep
          if (millis() - lastBlink > 150) { blinkOn = !blinkOn; lastBlink = millis(); }
          setRGB(blinkOn, false, !blinkOn);
          if (millis() - lastFullBeep > 2000) {
            digitalWrite(BUZZER_PIN, HIGH);
            vTaskDelay(pdMS_TO_TICKS(80));
            digitalWrite(BUZZER_PIN, LOW);
            lastFullBeep = millis();
          }
        } else {
          // Gentle blue heartbeat blink
          if (millis() - lastBlink > 500) { blinkOn = !blinkOn; lastBlink = millis(); }
          setRGB(false, false, blinkOn);
        }
        break;

      case STATE_WELCOME:
        setRGB(false, true, false);   // solid green
        break;

      case STATE_THANKYOU:
        if (millis() - lastBlink > 250) { blinkOn = !blinkOn; lastBlink = millis(); }
        setRGB(blinkOn, false, false); // blinking red
        break;

      default:
        setRGB(false, false, false);
        break;
    }

    vTaskDelay(pdMS_TO_TICKS(30));
  }
}

/* ==========================================================================
 *  SETUP / LOOP
 * ========================================================================== */
void setup() {
  Serial.begin(115200);

  dataMutex = xSemaphoreCreateMutex();

  shared.handDistance   = -1;
  shared.fillPercent    = 0;
  shared.binFull        = false;
  shared.state          = STATE_BOOT;
  shared.stateEnterTime = millis();

  // Pin core assignment: OLED + Effects on Core 0, Sensor + Servo on Core 1
  xTaskCreatePinnedToCore(TaskOLED,    "TaskOLED",    4096, NULL, 2, &hOLED,    0);
  xTaskCreatePinnedToCore(TaskEffects, "TaskEffects", 2048, NULL, 1, &hEffects, 0);
  xTaskCreatePinnedToCore(TaskSensor,  "TaskSensor",  3072, NULL, 2, &hSensor,  1);
  xTaskCreatePinnedToCore(TaskServo,   "TaskServo",   2048, NULL, 2, &hServo,   1);
}

void loop() {
  // Everything runs inside FreeRTOS tasks; free the default Arduino loop task.
  vTaskDelete(NULL);
}
