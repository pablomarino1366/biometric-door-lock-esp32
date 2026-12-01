# Biometric Door Lock with Telegram Alerts (ESP32)

Access-control system built around an ESP32. It authenticates users with a fingerprint sensor (AS608), a backup PIN on a 4x4 keypad, and reports every event to a Telegram bot and a ThingSpeak channel. Developed as a joint project for the Semiconductors and Communication Theory courses.

> Status: academic project. Shown here as a breadboard prototype and a final assembled version.

## Demo
- Video (prototype): <[YOUTUBE_SHORT_LINK](https://youtube.com/shorts/Iw_KyXSW_Es?si=ZKtn1WjN4oLXd5Lk)>
- Final assembly: ![Final assembly](biometric-door-lock-esp32/images/final-assembly.jpg)
- Telegram notifications: ![Telegram](biometric-door-lock-esp32/images/telegram-notifications.png)

## Features
- Fingerprint enrollment and verification (AS608), up to 10 users with names stored in NVS
- Scan animation on a 1.8" ST7735 TFT, with distinct granted / denied screens and buzzer patterns
- 12 V solenoid driven through an H-bridge (open for 3 s), green/red status LEDs
- Backup access PIN and admin mode (enroll, delete, list, delete all) through the keypad
- 5 s lockout after 3 consecutive failed attempts
- Event log with NTP timestamps stored in LittleFS (CSV)
- ThingSpeak logging of every event
- Telegram bot: instant alerts for granted access, failed attempts and lockouts, using a queue that sends messages while the system is idle
- Works offline: WiFi is only needed for time, ThingSpeak and Telegram

## System architecture
```mermaid
flowchart LR
  FP[AS608 fingerprint] -- UART2 --> ESP[ESP32]
  KP[4x4 keypad] --> ESP
  ESP -- SPI --> TFT[ST7735 TFT]
  ESP --> HB[H-bridge] --> SOL[Solenoid lock]
  ESP --> LED[Red / Green LEDs]
  ESP --> BZ[Buzzer via NPN]
  ESP -- WiFi --> TG[Telegram bot]
  ESP -- WiFi --> TS[ThingSpeak]
  ESP -- WiFi --> NTP[NTP time]
```

## Hardware
- ESP32 DevKit (30 pins), AS608 fingerprint sensor, 1.8" ST7735 TFT (128x160), 4x4 matrix keypad, active buzzer + NPN transistor, 12 V solenoid + H-bridge module, red and green LEDs with resistors.

## Pin mapping
| Component | ESP32 pin |
|---|---|
| AS608 TX / RX | GPIO16 (RX2) / GPIO17 (TX2), 57600 baud |
| TFT CS / DC / RST | GPIO5 / GPIO21 / tied to 3.3 V |
| TFT SCK / SDA (MOSI) | GPIO18 / GPIO23 |
| Buzzer (via NPN) | GPIO2 |
| Solenoid (H-bridge IN1, IN2 to GND) | GPIO4 |
| Green LED / Red LED | GPIO22 / GPIO12 |
| Keypad rows | GPIO32, 33, 25, 26 |
| Keypad columns | GPIO27, 14, 13, 15 |

## Software setup
1. Install Arduino IDE with ESP32 board support.
2. Install libraries: Adafruit GFX, Adafruit ST7735 and ST7789, Adafruit Fingerprint Sensor, Keypad (Mark Stanley, Alexander Brevig).
3. In `src/biometric_door_lock/`, copy `secrets_example.h` to `secrets.h` and fill in your WiFi, ThingSpeak and Telegram credentials and your PINs.
4. Upload `biometric_door_lock.ino` to the ESP32.

## Usage
- Place a registered finger to open the door. `*` = backup PIN, `#` = admin mode.
- Admin mode: `A` enroll, `B` delete, `C` list, `*` delete all, `D` exit.
- Serial Monitor (115200): `l` prints the access log, `x` erases it, `g` sends a Telegram test message.

## Challenges and design decisions
- Non-blocking buzzer, door and LED handling so the interface never freezes.
- Network requests only run when the system is idle, at most one per loop iteration, so the fingerprint reader and keypad stay responsive.
- ThingSpeak free tier limits updates to one every 15 s, so alerts take priority over normal events.
- GPIO12 must be LOW at boot, which determined how the red LED is wired.

## Limitations and future improvements
- User names are entered through the Serial Monitor; a keypad or web-based entry would remove the PC dependency.
- Telegram requests skip TLS certificate validation (acceptable for a prototype, not for production).
- The prototype was built on a breadboard; a custom PCB and enclosure would be the next step.

## Authors
<your name> and teammates: <names>. Universidad Santo Tomás, Tunja, Colombia.
