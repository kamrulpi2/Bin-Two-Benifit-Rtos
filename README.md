# Smart Dustbin AI — ESP32 DevKit V1 (FreeRTOS)
![Uploading a98c6572-411f-45db-9f0b-133faff7defa.jpeg…]()


A complete, ready-to-upload touchless smart dustbin project for the ESP32
DevKit V1, built with FreeRTOS multitasking and a premium animated OLED UI.

## Files

- `SmartDustbinAI.ino` — single-file Arduino sketch, ready to upload as-is.

## Required Libraries (Arduino Library Manager)

| Library              | Author                          |
|-----------------------|---------------------------------|
| Adafruit GFX Library   | Adafruit                        |
| Adafruit SSD1306       | Adafruit                        |
| ESP32Servo              | Kevin Harrington / madhephaestus |

Board package: **ESP32 by Espressif Systems** (Boards Manager) — select
**"ESP32 Dev Module"** as the board.

## Wiring Table

| Component                    | Pin on Component | ESP32 GPIO | Notes |
|-------------------------------|-------------------|------------|-------|
| SSD1306 OLED (128x64, I2C)    | VCC               | 3V3        | |
|                                | GND               | GND        | |
|                                | SDA               | GPIO 21    | |
|                                | SCL               | GPIO 22    | |
| HC-SR04 #1 (Hand detection)    | VCC               | 5V (VIN)   | |
|                                | TRIG              | GPIO 5     | |
|                                | ECHO              | GPIO 18    | Needs 5V→3.3V divider |
|                                | GND               | GND        | |
| HC-SR04 #2 (Bin fill level)    | VCC               | 5V (VIN)   | Mounted facing down inside lid |
|                                | TRIG              | GPIO 19    | |
|                                | ECHO              | GPIO 23    | Needs 5V→3.3V divider |
|                                | GND               | GND        | |
| MG996R Servo (Lid)             | Signal            | GPIO 13    | |
|                                | VCC               | External 5–6V supply | Do **not** power from ESP32 5V pin |
|                                | GND               | Common GND with ESP32 | |
| RGB LED (common cathode)       | Red               | GPIO 25    | 220Ω resistor in series |
|                                | Green             | GPIO 26    | 220Ω resistor in series |
|                                | Blue              | GPIO 27    | 220Ω resistor in series |
|                                | Cathode           | GND        | |
| Active Buzzer                  | +                 | GPIO 14    | |
|                                | −                 | GND        | |

> **Important:** HC-SR04 ECHO pins output 5V logic. Use a resistor voltage
> divider (e.g. 1kΩ in series + 2kΩ to GND) on both ECHO lines to protect
> the ESP32's 3.3V-only GPIO inputs.

## FreeRTOS Task Architecture

| Task         | Core | Priority | Responsibility |
|--------------|------|----------|----------------|
| `TaskOLED`     | 0    | 2        | Renders boot / idle / welcome / thank-you screens |
| `TaskEffects`  | 0    | 1        | RGB LED + buzzer, state-reactive, non-blocking |
| `TaskSensor`   | 1    | 2        | Reads both HC-SR04 sensors, drives the state machine |
| `TaskServo`    | 1    | 2        | Smooth non-blocking lid open/close |

All shared data (distances, fill %, current state) lives in a single
`SharedData` struct guarded by a FreeRTOS mutex (`dataMutex`), so tasks
never read torn/partial values.

## Behavior Summary

1. **Boot** — animated logo, moon/stars, loading bar (~3s), then → Idle.
2. **Idle** — live dashboard: distance, fill %, animated bar, battery/signal
   icons, blue heartbeat LED. If fill ≥ 90%, a blinking **BIN FULL** warning
   replaces the status line and the LED alternates red/blue with periodic beeps.
3. **Welcome** — triggered when a hand is detected ≤ 20 cm. Lid sweeps to
   180°, OLED shows an animated "WELCOME" + opening-lid graphic, LED turns
   solid green, and a short welcome melody plays once.
4. Lid stays open 5 seconds, then automatically:
5. **Thank You** — lid sweeps closed, OLED shows "THANK YOU / Recycle More!",
   LED blinks red, thank-you melody plays once, then returns to Idle after
   ~2.5s.

## Calibration Notes

- `HAND_TRIGGER_DIST_CM` (20 cm) — distance at which the lid opens.
- `BIN_EMPTY_DIST_CM` / `BIN_FULL_DIST_CM` — set these to match your bin's
  depth: measure sensor-to-bottom distance when empty and sensor-to-trash
  distance when you consider it "full", then update the constants.
- `BIN_FULL_THRESHOLD` (90%) — percentage at which the BIN FULL warning fires.

Battery and signal icons on the dashboard are UI placeholders (no battery
ADC or wireless hardware was specified) — wire an ADC voltage divider to a
free GPIO if you want a real battery reading.
