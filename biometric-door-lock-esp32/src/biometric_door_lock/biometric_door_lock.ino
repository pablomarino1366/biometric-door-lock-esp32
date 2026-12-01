/*
  Fingerprint door lock - ESP32 DevKit (30 pins)
  ------------------------------------------------
  Hardware : AS608 fingerprint reader, 1.8" ST7735 TFT (128x160), 4x4 keypad,
             active buzzer, 12 V solenoid (through an H-bridge), red/green LEDs.
  Features : - Scan animation on the TFT while the finger is read
             - Access granted / denied screens, different buzzer patterns
             - Solenoid open for 3 s, 5 s lockout after 3 failed attempts
             - Admin mode (PIN) with the keypad: A = enroll, B = delete, C = list,
               * = delete all, D = exit
             - Backup access PIN
             - Names stored in the ESP32 (Preferences / NVS)
             - Access history with date/time (NTP) saved in LittleFS
             - ThingSpeak: every event is stored with date/time in the channel
             - Telegram bot: instant messages for granted access, failed attempts
               and lockouts (queued, sent when the system is idle)

  Keypad in idle mode:  *  -> backup access PIN      #  -> admin mode

  Serial Monitor (115200): send 'l' to print the access log, 'x' to erase it,
  'g' to send a test message to Telegram.

  Libraries to install (Library Manager):
    - Adafruit GFX Library
    - Adafruit ST7735 and ST7789 Library
    - Adafruit Fingerprint Sensor Library
    - Keypad (by Mark Stanley, Alexander Brevig)
*/

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <time.h>
#include <Preferences.h>
#include <LittleFS.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include <Adafruit_Fingerprint.h>
#include <Keypad.h>

// =====================================================================
//                           USER CONFIGURATION
// =====================================================================
#include "secrets.h"

const uint16_t DOOR_OPEN_MS    = 3000;   // solenoid energized time
const uint16_t LOCKOUT_MS      = 5000;   // lockout time after too many failures
const uint8_t  MAX_FAILS       = 3;      // failures before the lockout
const uint8_t  MAX_USERS       = 10;     // IDs 1..MAX_USERS
const long     GMT_OFFSET_SEC  = -5 * 3600;  // Colombia = UTC-5 (no daylight saving)
const bool     RUN_SELFTEST    = true;   // set to false once all modules work

// =====================================================================
//                                PINS
// =====================================================================
// AS608 on Serial2 : RX2 = GPIO16 (sensor TX), TX2 = GPIO17 (sensor RX)
// TFT (hardware SPI): SCK = GPIO18, SDA/MOSI = GPIO23
#define PIN_TFT_CS     5
#define PIN_TFT_DC     21
#define PIN_TFT_RST    -1      // TFT RESET pin wired to 3.3 V
#define PIN_BUZZER     2       // through an NPN transistor
#define PIN_SOLENOID   4       // H-bridge IN1 (IN2 to GND)
#define PIN_LED_GREEN  22
#define PIN_LED_RED    12      // LED + resistor to GND (GPIO12 must be LOW at boot)

const byte ROWS = 4, COLS = 4;
char keys[ROWS][COLS] = {
  {'1', '2', '3', 'A'},
  {'4', '5', '6', 'B'},
  {'7', '8', '9', 'C'},
  {'*', '0', '#', 'D'}
};
byte rowPins[ROWS] = {32, 33, 25, 26};
byte colPins[COLS] = {27, 14, 13, 15};

// =====================================================================
//                              OBJECTS
// =====================================================================
Adafruit_ST7735 tft(PIN_TFT_CS, PIN_TFT_DC, PIN_TFT_RST);
Adafruit_Fingerprint finger(&Serial2);
Keypad keypad(makeKeymap(keys), rowPins, colPins, ROWS, COLS);
Preferences prefs;

// Colors (RGB565)
#define C_BG     ST77XX_BLACK
#define C_WHITE  ST77XX_WHITE
#define C_RED    ST77XX_RED
#define C_GREEN  ST77XX_GREEN
#define C_CYAN   ST77XX_CYAN
#define C_YELLOW ST77XX_YELLOW
#define C_GRAY   0x8410

// =====================================================================
//                             GLOBAL STATE
// =====================================================================
uint8_t  failCount    = 0;
uint32_t lockedUntil  = 0;     // 0 = not locked
uint32_t lastLockSecs = 255;
uint32_t redUntil     = 0;
bool     needIdle     = false; // a result screen is showing, go back to idle later
uint32_t screenUntil  = 0;
bool     needRelease  = false; // wait until the finger is removed
bool     doorOpen     = false;
uint32_t doorCloseAt  = 0;
String   lastClock    = "";
uint32_t clockCheck   = 0;

// ThingSpeak (free accounts accept 1 update every 15 s)
bool     tsPending = false;
int      tsCode = 0, tsId = 0, tsFails = 0;
uint32_t tsLast = 0;
bool     tsEver = false;

// Telegram: small queue so no message is lost if several events happen quickly
const uint8_t TG_QMAX = 6;
String   tgQueue[TG_QMAX];
uint8_t  tgHead = 0, tgCount = 0, tgTries = 0;
uint32_t tgLast = 0;

// =====================================================================
//                              BUZZER
// =====================================================================
// Pattern = list of durations in ms, alternating ON, OFF, ON, OFF...
const uint16_t BEEP_GRANTED[] = {2000};
const uint16_t BEEP_DENIED[]  = {120, 100, 120, 100, 120};
const uint16_t BEEP_CLICK[]   = {25};
#define PLAY(p) startBeep(p, sizeof(p) / sizeof(p[0]))

const uint16_t* beepPattern = nullptr;
uint8_t  beepLen = 0, beepIdx = 0;
uint32_t beepNext = 0;

void startBeep(const uint16_t* p, uint8_t n) {
  beepPattern = p;
  beepLen = n;
  beepIdx = 0;
  digitalWrite(PIN_BUZZER, HIGH);
  beepNext = millis() + p[0];
}

void updateBuzzer() {             // call this often, it never blocks
  if (!beepPattern) return;
  if ((int32_t)(millis() - beepNext) < 0) return;
  beepIdx++;
  if (beepIdx >= beepLen) {
    digitalWrite(PIN_BUZZER, LOW);
    beepPattern = nullptr;
    return;
  }
  digitalWrite(PIN_BUZZER, (beepIdx % 2 == 0) ? HIGH : LOW);
  beepNext = millis() + beepPattern[beepIdx];
}

// =====================================================================
//                         DOOR (SOLENOID) AND LEDS
// =====================================================================
void openDoor() {
  digitalWrite(PIN_SOLENOID, HIGH);
  digitalWrite(PIN_LED_GREEN, HIGH);
  doorOpen = true;
  doorCloseAt = millis() + DOOR_OPEN_MS;
}

void updateDoor() {               // closes the door after DOOR_OPEN_MS
  if (doorOpen && (int32_t)(millis() - doorCloseAt) >= 0) {
    digitalWrite(PIN_SOLENOID, LOW);
    digitalWrite(PIN_LED_GREEN, LOW);
    doorOpen = false;
  }
}

void updateLeds() {
  bool red = (lockedUntil != 0) || ((int32_t)(redUntil - millis()) > 0);
  digitalWrite(PIN_LED_RED, red ? HIGH : LOW);
}

// =====================================================================
//                         TIME, LOG AND THINGSPEAK
// =====================================================================
bool timeValid(struct tm &t) {
  return getLocalTime(&t, 0) && t.tm_year > 120;   // year > 2020 = NTP synced
}

String timestamp() {
  struct tm t;
  if (!timeValid(t)) return "no-time";
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &t);
  return String(buf);
}

String nowShort() {                      // date/time for Telegram messages
  struct tm t;
  if (!timeValid(t)) return "(sin hora)";
  char b[24];
  strftime(b, sizeof(b), "%d/%m/%Y %H:%M:%S", &t);
  return String(b);
}

void logEvent(const char* type, int id, const String& who) {
  String line = timestamp() + "," + type + "," + String(id) + "," + who;
  Serial.println("[LOG] " + line);
  File f = LittleFS.open("/log.csv", FILE_APPEND);
  if (f && f.size() > 30000) {          // keep the file small
    f.close();
    LittleFS.remove("/log.csv");
    f = LittleFS.open("/log.csv", FILE_APPEND);
  }
  if (f) {
    f.println(line);
    f.close();
  }
}

void dumpLog() {
  File f = LittleFS.open("/log.csv", FILE_READ);
  if (!f) { Serial.println("No log yet"); return; }
  Serial.println("--- time,event,id,name ---");
  while (f.available()) Serial.write(f.read());
  f.close();
  Serial.println("--- end ---");
}

void handleSerialCommands() {
  if (!Serial.available()) return;
  char c = Serial.read();
  if (c == 'l') dumpLog();
  else if (c == 'x') { LittleFS.remove("/log.csv"); Serial.println("Log erased"); }
  else if (c == 'g') { tgNotify("🧪 Mensaje de prueba de la cerradura\n" + nowShort()); Serial.println("Telegram test queued"); }
}

// Event codes sent to field1: 0 = fingerprint denied, 1 = fingerprint granted,
// 2 = PIN granted, 3 = PIN denied, 4 = lockout.  field2 = user ID, field3 = fail count.
void queueThingSpeak(int code, int id, int fails) {
  bool isAlert = (code == 0 || code == 3 || code == 4);
  if (!tsPending || isAlert) {          // alerts are never replaced by normal events
    tsPending = true;
    tsCode = code; tsId = id; tsFails = fails;
  }
}

void thingSpeakService() {              // call only when idle (HTTP can block ~3 s)
  if (!tsPending) return;
  if (WiFi.status() != WL_CONNECTED) return;
  if (tsEver && millis() - tsLast < 16000) return;
  HTTPClient http;
  String url = String("http://api.thingspeak.com/update?api_key=") + TS_API_KEY +
               "&field1=" + tsCode + "&field2=" + tsId + "&field3=" + tsFails;
  http.setTimeout(3000);
  http.begin(url);
  int code = http.GET();
  String body = (code > 0) ? http.getString() : "";
  http.end();
  // ThingSpeak answers the new entry number; "0" means the update was rejected (rate limit / bad key)
  Serial.printf("[TS] HTTP %d, entry id: %s\n", code, body.c_str());
  tsLast = millis();
  tsEver = true;
  if (code == 200 && body != "0") tsPending = false;   // otherwise it is retried later
}

// ---------------------------- TELEGRAM ----------------------------
String jsonEscape(const String& s) {     // makes a text safe inside a JSON string
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n')        { o += "\\n"; }
    else if (c == '\r')        { }
    else                       { o += c; }
  }
  return o;
}

void tgNotify(const String& text) {      // adds a message to the queue (never blocks)
  if (tgCount == TG_QMAX) {              // queue full: drop the oldest message
    tgHead = (tgHead + 1) % TG_QMAX;
    tgCount--;
  }
  tgQueue[(tgHead + tgCount) % TG_QMAX] = text;
  tgCount++;
}

// Sends ONE queued message. Call only when idle (the TLS request can take 1-3 s).
// Returns true if it made a request, so the caller can skip other HTTP work this turn.
bool telegramService() {
  if (tgCount == 0) return false;
  if (String(TG_BOT_TOKEN).startsWith("YOUR_")) { tgCount = 0; return false; }   // not configured
  if (WiFi.status() != WL_CONNECTED) return false;
  if (millis() - tgLast < 1500) return false;                                   // Telegram rate limit

  WiFiClientSecure client;
  client.setInsecure();                  // no certificate check (fine for a school project)
  HTTPClient http;
  String url = String("https://api.telegram.org/bot") + TG_BOT_TOKEN + "/sendMessage";
  String payload = String("{\"chat_id\":\"") + TG_CHAT_ID + "\",\"text\":\"" +
                   jsonEscape(tgQueue[tgHead]) + "\"}";
  http.setTimeout(5000);
  bool ok = false;
  if (http.begin(client, url)) {
    http.addHeader("Content-Type", "application/json");
    int code = http.POST(payload);
    Serial.printf("[TG] HTTP %d\n", code);   // the token is never printed
    ok = (code == 200);
    http.end();
  }
  tgLast = millis();
  if (ok || ++tgTries >= 3) {            // sent, or gave up after 3 tries
    tgHead = (tgHead + 1) % TG_QMAX;
    tgCount--;
    tgTries = 0;
  }
  return true;
}

// =====================================================================
//                         USERS (names in NVS)
// =====================================================================
String userKey(uint8_t id)        { return "n" + String(id); }
bool   slotUsed(uint8_t id)       { return prefs.isKey(userKey(id).c_str()); }
String userName(uint8_t id)       { return prefs.getString(userKey(id).c_str(), ""); }
void   saveName(uint8_t id, const String& n) { prefs.putString(userKey(id).c_str(), n); }
void   removeUser(uint8_t id)     { prefs.remove(userKey(id).c_str()); }

int firstFreeId() {
  for (uint8_t i = 1; i <= MAX_USERS; i++) if (!slotUsed(i)) return i;
  return -1;
}

// =====================================================================
//                          TFT HELPERS AND ANIMATION
// =====================================================================
void printCentered(const String& s, int y, uint8_t size, uint16_t color) {
  int16_t x1, y1;
  uint16_t w, h;
  tft.setTextSize(size);
  tft.getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  tft.setTextColor(color);
  tft.setCursor((tft.width() - w) / 2, y);
  tft.print(s);
}

void showMessage(const String& l1, const String& l2, uint16_t color, uint16_t ms) {
  tft.fillScreen(C_BG);
  printCentered(l1, 56, (l1.length() <= 10) ? 2 : 1, color);
  if (l2.length()) printCentered(l2, 84, 1, C_WHITE);
  if (ms) delay(ms);
}

// ---- Procedural fingerprint: concentric ridges with a small wobble ----
const int FP_HALF_W = 27;
const int FP_HALF_H = 35;

bool ridgeAt(int x, int y) {             // x, y relative to the fingerprint center
  float dx = x / 26.0f, dy = y / 34.0f;
  float r = sqrtf(dx * dx + dy * dy);    // elliptical radius: 0 center, 1 border
  if (r > 1.0f) return false;
  float ang = atan2f(dy, dx);
  float d = r * 8.0f + 0.35f * sinf(ang * 3.0f) + 0.2f * sinf(ang * 7.0f + r * 6.0f);
  float frac = d - floorf(d);
  return frac < 0.55f;                   // ridge on / off
}

void paintRow(int cx, int cy, int y, uint16_t color) {
  int ry = cy + y;
  tft.drawFastHLine(cx - FP_HALF_W, ry, 2 * FP_HALF_W + 1, C_BG);   // clear the row
  int runStart = -999;
  for (int x = -FP_HALF_W; x <= FP_HALF_W + 1; x++) {
    bool on = (x <= FP_HALF_W) && ridgeAt(x, y);
    if (on && runStart == -999) runStart = x;
    if (!on && runStart != -999) {       // draw each ridge segment as one line
      tft.drawFastHLine(cx + runStart, ry, x - runStart, color);
      runStart = -999;
    }
  }
}

void drawFingerprint(int cx, int cy, uint16_t color) {
  for (int y = -FP_HALF_H; y <= FP_HALF_H; y++) paintRow(cx, cy, y, color);
}

// Paints the fingerprint from top to bottom with a moving scan line
void scanAnimation(int cx, int cy, uint16_t ridgeColor, uint16_t lineColor, uint16_t totalMs) {
  int steps = (2 * FP_HALF_H + 4) / 2;
  uint16_t stepMs = totalMs / steps;
  tft.fillRect(cx - FP_HALF_W - 1, cy - FP_HALF_H - 2, 2 * FP_HALF_W + 3, 2 * FP_HALF_H + 8, C_BG);
  for (int y = -FP_HALF_H; y <= FP_HALF_H + 2; y += 2) {
    paintRow(cx, cy, y, ridgeColor);
    paintRow(cx, cy, y + 1, ridgeColor);
    tft.drawFastHLine(cx - FP_HALF_W, cy + y + 3, 2 * FP_HALF_W + 1, lineColor);  // scan line
    delay(stepMs);
  }
  tft.fillRect(cx - FP_HALF_W, cy + FP_HALF_H + 1, 2 * FP_HALF_W + 1, 6, C_BG);   // erase last line
}

void drawIdle() {
  tft.fillScreen(C_BG);
  printCentered("SEGURIDAD", 6, 2, C_CYAN);
  printCentered("Huella digital", 26, 1, C_GRAY);
  drawFingerprint(64, 74, C_GRAY);
  printCentered("Coloque su dedo", 116, 1, C_WHITE);
  printCentered("*=PIN   #=Admin", 129, 1, C_GRAY);
  lastClock = "";
  clockCheck = 0;
}

void drawClock() {
  if (millis() - clockCheck < 500) return;
  clockCheck = millis();
  struct tm t;
  String s;
  if (timeValid(t)) {
    char b[24];
    strftime(b, sizeof(b), "%d/%m %H:%M:%S", &t);
    s = String(b);
  } else {
    s = "Sin hora (offline)";
  }
  if (s == lastClock) return;
  lastClock = s;
  tft.fillRect(0, 146, 128, 12, C_BG);
  printCentered(s, 148, 1, C_GRAY);
}

// =====================================================================
//                      ACCESS RESULT (GRANTED / DENIED)
// =====================================================================
void grantAccess(const String& name, int id, bool viaPin) {
  failCount = 0;
  tft.fillScreen(C_BG);
  printCentered("ACCESO", 6, 2, C_GREEN);
  printCentered("CONCEDIDO", 24, 2, C_GREEN);
  drawFingerprint(64, 80, C_GREEN);
  printCentered("Bienvenido", 120, 1, C_WHITE);
  printCentered(name, 133, 2, C_WHITE);

  openDoor();                         // solenoid retracts for DOOR_OPEN_MS
  PLAY(BEEP_GRANTED);                 // 2 s beep
  logEvent(viaPin ? "PIN_GRANTED" : "FP_GRANTED", id, name);
  queueThingSpeak(viaPin ? 2 : 1, id, 0);
  if (viaPin) tgNotify("✅ Acceso concedido por PIN de respaldo\n" + nowShort());
  else        tgNotify("✅ Acceso concedido: " + name + " (ID " + String(id) + ")\n" + nowShort());

  screenUntil = millis() + DOOR_OPEN_MS;
  needIdle = true;
}

void denyAccess(const String& reason, bool viaPin) {
  failCount++;
  bool lockout = (failCount >= MAX_FAILS);

  tft.fillScreen(C_BG);
  printCentered("ACCESO", 6, 2, C_RED);
  printCentered("DENEGADO", 24, 2, C_RED);
  drawFingerprint(64, 80, C_RED);
  printCentered(lockout ? String("Demasiados intentos") : reason, 120, 1, C_WHITE);
  if (!lockout) {
    printCentered("Intento " + String(failCount) + " de " + String(MAX_FAILS), 133, 1, C_GRAY);
  }

  PLAY(BEEP_DENIED);                  // 3 short beeps (different from the granted one)
  redUntil = millis() + 1500;
  logEvent(viaPin ? "PIN_DENIED" : "FP_DENIED", 0, reason);
  queueThingSpeak(viaPin ? 3 : 0, 0, failCount);
  if (lockout) {
    tgNotify("🔒 Cerradura BLOQUEADA " + String(LOCKOUT_MS / 1000) + " s: " + String(MAX_FAILS) +
             " intentos fallidos seguidos (" + reason + ")\n" + nowShort());
  } else {
    tgNotify("🚨 Intento fallido " + String(failCount) + " de " + String(MAX_FAILS) + ": " +
             reason + "\n" + nowShort());
  }

  if (lockout) {
    logEvent("LOCKOUT", 0, "-");
    queueThingSpeak(4, 0, failCount);
    failCount = 0;
    lockedUntil = millis() + LOCKOUT_MS;
    lastLockSecs = 255;
    needIdle = false;
  } else {
    screenUntil = millis() + 2500;
    needIdle = true;
  }
}

// =====================================================================
//                           KEYPAD ENTRY HELPERS
// =====================================================================
void drawEntryScreen(const String& title, const String& value, bool mask) {
  tft.fillScreen(C_BG);
  printCentered(title, 20, 1, C_CYAN);
  String shown = "";
  if (mask) { for (uint8_t i = 0; i < value.length(); i++) shown += '*'; }
  else shown = value;
  printCentered(shown.length() ? shown : String("_"), 60, 2, C_WHITE);
  printCentered("#=OK   *=borrar", 120, 1, C_GRAY);
  printCentered("D=cancelar", 133, 1, C_GRAY);
}

// Blocking entry: digits to type, '#' confirms, '*' erases, 'D' cancels.
bool readEntry(const char* title, String &value, uint8_t maxLen, bool mask) {
  value = "";
  drawEntryScreen(title, value, mask);
  uint32_t last = millis();
  while (millis() - last < 20000) {
    updateBuzzer(); updateDoor(); updateLeds();
    char k = keypad.getKey();
    if (!k) continue;
    last = millis();
    PLAY(BEEP_CLICK);
    if (k >= '0' && k <= '9') { if (value.length() < maxLen) value += k; }
    else if (k == '*') { if (value.length()) value.remove(value.length() - 1); }
    else if (k == '#') return true;
    else if (k == 'D') return false;
    drawEntryScreen(title, value, mask);
  }
  return false;   // timeout
}

bool confirm(const String& l1, const String& l2) {
  tft.fillScreen(C_BG);
  printCentered(l1, 40, 1, C_YELLOW);
  printCentered(l2, 60, 2, C_WHITE);
  printCentered("#=SI    D=NO", 110, 1, C_GRAY);
  uint32_t t0 = millis();
  while (millis() - t0 < 10000) {
    updateBuzzer(); updateDoor(); updateLeds();
    char k = keypad.getKey();
    if (k == '#') return true;
    if (k) return false;
  }
  return false;
}

// =====================================================================
//                         FINGERPRINT ENROLLMENT
// =====================================================================
bool waitForFinger(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (finger.getImage() == FINGERPRINT_OK) return true;
    updateBuzzer(); updateDoor(); updateLeds();
    delay(50);
  }
  return false;
}

bool waitForNoFinger(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (finger.getImage() == FINGERPRINT_NOFINGER) return true;
    delay(50);
  }
  return false;
}

String readNameFromSerial(uint8_t id, uint32_t timeoutMs) {
  while (Serial.available()) Serial.read();   // flush old bytes
  Serial.printf("Type the name for ID %u (max 10 chars) and press Enter...\n", id);
  String s = "";
  bool done = false;
  uint32_t t0 = millis();
  while (!done && millis() - t0 < timeoutMs) {
    while (Serial.available() && !done) {
      char c = Serial.read();
      if (c == '\n' || c == '\r') { if (s.length() > 0) done = true; }
      else s += c;
    }
    updateBuzzer();
    delay(10);
  }
  s.trim();
  if (s.length() == 0) s = "Usuario " + String(id);
  if (s.length() > 10) s = s.substring(0, 10);
  return s;
}

// Two captures of the same finger -> model -> stored in the sensor flash at 'id'
bool enrollFinger(uint8_t id) {
  showMessage("PASO 1 de 2", "Coloque el dedo", C_CYAN, 0);
  if (!waitForFinger(15000)) { showMessage("TIEMPO", "agotado", C_RED, 1500); return false; }
  if (finger.image2Tz(1) != FINGERPRINT_OK) { showMessage("LECTURA MALA", "Intente de nuevo", C_RED, 1800); return false; }

  // Reject duplicates: the finger must not already be in the sensor
  if (finger.fingerFastSearch() == FINGERPRINT_OK) {
    showMessage("YA REGISTRADA", "ID " + String(finger.fingerID), C_RED, 2000);
    return false;
  }

  showMessage("Retire el dedo", "", C_YELLOW, 0);
  waitForNoFinger(10000);

  showMessage("PASO 2 de 2", "Mismo dedo otra vez", C_CYAN, 0);
  if (!waitForFinger(15000)) { showMessage("TIEMPO", "agotado", C_RED, 1500); return false; }
  if (finger.image2Tz(2) != FINGERPRINT_OK) { showMessage("LECTURA MALA", "Intente de nuevo", C_RED, 1800); return false; }

  if (finger.createModel() != FINGERPRINT_OK) { showMessage("NO COINCIDEN", "Repita el registro", C_RED, 2000); return false; }
  if (finger.storeModel(id) != FINGERPRINT_OK) { showMessage("ERROR", "al guardar", C_RED, 2000); return false; }
  return true;
}

// =====================================================================
//                               ADMIN MODE
// =====================================================================
void drawAdminMenu() {
  tft.fillScreen(C_BG);
  printCentered("MODO ADMIN", 6, 2, C_CYAN);
  tft.setTextSize(1);
  tft.setTextColor(C_WHITE);
  tft.setCursor(8, 40);  tft.print("A: Registrar huella");
  tft.setCursor(8, 56);  tft.print("B: Borrar huella");
  tft.setCursor(8, 72);  tft.print("C: Ver lista");
  tft.setCursor(8, 88);  tft.print("*: Borrar TODAS");
  tft.setCursor(8, 104); tft.print("D: Salir");
}

void adminEnroll() {
  int id = firstFreeId();
  if (id < 0) { showMessage("MEMORIA LLENA", "Borre una huella", C_RED, 2000); return; }
  showMessage("REGISTRAR", "Nuevo ID: " + String(id), C_CYAN, 1200);
  if (!enrollFinger(id)) return;

  tft.fillScreen(C_BG);
  printCentered("HUELLA LISTA", 30, 1, C_GREEN);
  printCentered("Escriba el nombre", 55, 1, C_WHITE);
  printCentered("en el PC (Serial", 67, 1, C_WHITE);
  printCentered("115200) + Enter", 79, 1, C_WHITE);
  String name = readNameFromSerial(id, 30000);
  saveName(id, name);
  logEvent("ENROLL", id, name);
  showMessage("GUARDADA", "ID " + String(id) + ": " + name, C_GREEN, 2000);
}

void adminDelete() {
  String s;
  if (!readEntry("ID A BORRAR", s, 3, false)) return;
  int id = s.toInt();
  if (id < 1 || id > MAX_USERS || !slotUsed(id)) { showMessage("ID NO EXISTE", "", C_RED, 1500); return; }
  String name = userName(id);
  if (!confirm("Borrar ID " + String(id) + "?", name)) return;
  if (finger.deleteModel(id) == FINGERPRINT_OK) {
    removeUser(id);
    logEvent("DELETE", id, name);
    showMessage("BORRADA", name, C_GREEN, 1500);
  } else {
    showMessage("ERROR", "no se pudo borrar", C_RED, 1500);
  }
}

void adminList() {
  finger.getTemplateCount();
  tft.fillScreen(C_BG);
  printCentered("HUELLAS: " + String(finger.templateCount), 6, 1, C_YELLOW);
  int row = 0;
  tft.setTextSize(1);
  tft.setTextColor(C_WHITE);
  for (uint8_t id = 1; id <= MAX_USERS; id++) {
    if (!slotUsed(id)) continue;
    tft.setCursor(6, 24 + row * 12);
    tft.print("ID " + String(id) + ": " + userName(id));
    row++;
  }
  if (row == 0) printCentered("(vacio)", 60, 1, C_GRAY);
  printCentered("Cualquier tecla", 142, 1, C_GRAY);
  uint32_t t0 = millis();
  while (millis() - t0 < 15000) { if (keypad.getKey()) break; }
}

void adminDeleteAll() {
  if (!confirm("Borrar TODAS?", "Seguro?")) return;
  finger.emptyDatabase();
  prefs.clear();
  logEvent("DELETE_ALL", 0, "-");
  showMessage("TODO BORRADO", "", C_GREEN, 1500);
}

void adminMenu() {
  String pin;
  if (!readEntry("PIN ADMIN", pin, 8, true)) { drawIdle(); return; }
  if (pin != ADMIN_PIN) { denyAccess("PIN admin incorrecto", true); return; }
  logEvent("ADMIN_LOGIN", 0, "-");

  drawAdminMenu();
  uint32_t last = millis();
  while (millis() - last < 30000) {          // auto-exit after 30 s without keys
    updateBuzzer(); updateDoor(); updateLeds();
    char k = keypad.getKey();
    if (!k) continue;
    PLAY(BEEP_CLICK);
    if (k == 'A')      { adminEnroll();    drawAdminMenu(); }
    else if (k == 'B') { adminDelete();    drawAdminMenu(); }
    else if (k == 'C') { adminList();      drawAdminMenu(); }
    else if (k == '*') { adminDeleteAll(); drawAdminMenu(); }
    else if (k == 'D') break;
    last = millis();
  }
  drawIdle();
}

// =====================================================================
//                       NORMAL ACCESS (FINGER / PIN)
// =====================================================================
void handlePinAccess() {
  String pin;
  if (!readEntry("PIN DE ACCESO", pin, 8, true)) { drawIdle(); return; }
  if (pin == ACCESS_PIN) grantAccess("Via PIN", 0, true);
  else                   denyAccess("PIN incorrecto", true);
}

void handleFinger() {
  // getImage() already captured the image in the sensor buffer
  tft.fillScreen(C_BG);
  printCentered("ESCANEANDO", 6, 2, C_CYAN);
  printCentered("Analizando...", 124, 1, C_WHITE);

  uint8_t p = finger.image2Tz(1);                       // image -> template
  uint8_t s = (p == FINGERPRINT_OK) ? finger.fingerFastSearch() : p;   // compare with stored ones

  scanAnimation(64, 80, C_CYAN, C_WHITE, 1800);         // visual feedback

  if (p != FINGERPRINT_OK) {                            // bad image: not counted as a failure
    showMessage("LECTURA MALA", "Intente de nuevo", C_YELLOW, 1500);
    drawIdle();
    return;
  }
  if (s == FINGERPRINT_OK) {
    int id = finger.fingerID;
    String name = userName(id);
    if (name.length() == 0) name = "ID " + String(id);
    grantAccess(name, id, false);
  } else if (s == FINGERPRINT_NOTFOUND) {
    denyAccess("Huella no registrada", false);
  } else {
    showMessage("ERROR SENSOR", "", C_YELLOW, 1500);
    drawIdle();
  }
}

// =====================================================================
//                              SELF TEST
// =====================================================================
void selfTest() {
  tft.fillScreen(ST77XX_RED);   delay(300);
  tft.fillScreen(ST77XX_GREEN); delay(300);
  tft.fillScreen(ST77XX_BLUE);  delay(300);

  showMessage("TEST LEDS", "Verde y rojo", C_WHITE, 0);
  digitalWrite(PIN_LED_GREEN, HIGH); delay(500); digitalWrite(PIN_LED_GREEN, LOW);
  digitalWrite(PIN_LED_RED, HIGH);   delay(500); digitalWrite(PIN_LED_RED, LOW);

  showMessage("TEST BUZZER", "", C_WHITE, 0);
  digitalWrite(PIN_BUZZER, HIGH); delay(300); digitalWrite(PIN_BUZZER, LOW);

  showMessage("TEST SOLENOIDE", "Clic de 300 ms", C_WHITE, 0);
  digitalWrite(PIN_SOLENOID, HIGH); delay(300); digitalWrite(PIN_SOLENOID, LOW);

  showMessage("TEST TECLADO", "Pulse 3 teclas", C_WHITE, 0);
  int n = 0;
  uint32_t t0 = millis();
  while (n < 3 && millis() - t0 < 10000) {
    char k = keypad.getKey();
    if (k) {
      Serial.printf("Key: %c\n", k);
      showMessage("TECLA " + String(k), "", C_YELLOW, 0);
      PLAY(BEEP_CLICK);
      n++;
    }
    updateBuzzer();
  }
}

// =====================================================================
//                            SETUP AND LOOP
// =====================================================================
// ---- WiFi keep-alive (the first connection can take 10+ s on some routers) ----
uint32_t wifiLastTry = 0;
bool     tgHello = false;

void wifiKeepAlive() {                   // call from loop() when idle
  if (WiFi.status() == WL_CONNECTED) {
    if (!tgHello) {                      // first time online: announce it on Telegram
      tgHello = true;
      Serial.print("WiFi connected, IP: ");
      Serial.println(WiFi.localIP());
      tgNotify("🟢 Cerradura en línea");
    }
    return;
  }
  if (millis() - wifiLastTry < 30000) return;   // retry every 30 s while offline
  wifiLastTry = millis();
  Serial.println("WiFi offline: retrying...");
  WiFi.disconnect();
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void setup() {
  Serial.begin(115200);

  pinMode(PIN_SOLENOID, OUTPUT);  digitalWrite(PIN_SOLENOID, LOW);   // door closed first
  pinMode(PIN_BUZZER, OUTPUT);    digitalWrite(PIN_BUZZER, LOW);
  pinMode(PIN_LED_GREEN, OUTPUT); digitalWrite(PIN_LED_GREEN, LOW);
  pinMode(PIN_LED_RED, OUTPUT);   digitalWrite(PIN_LED_RED, LOW);

  tft.initR(INITR_BLACKTAB);      // if colors/offsets look wrong try INITR_GREENTAB or INITR_REDTAB
  tft.setRotation(0);             // portrait 128x160
  tft.fillScreen(C_BG);
  showMessage("INICIANDO", "", C_CYAN, 0);

  LittleFS.begin(true);           // true = format on first use
  prefs.begin("fp", false);       // namespace "fp" holds the user names

  if (RUN_SELFTEST) selfTest();

  // Fingerprint sensor (AS608 default: 57600 baud, password 0)
  Serial2.begin(57600, SERIAL_8N1, 16, 17);
  finger.begin(57600);
  while (!finger.verifyPassword()) {
    Serial.println("AS608 not found. Check wiring (TX/RX) and 3.3 V.");
    showMessage("SENSOR NO", "DETECTADO", C_RED, 0);
    delay(1500);
  }
  finger.getTemplateCount();
  Serial.printf("AS608 OK. Stored templates: %u\n", finger.templateCount);

  // WiFi + NTP (the lock works offline too; only time/ThingSpeak need WiFi)
  showMessage("Conectando WiFi", "", C_WHITE, 0);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  configTime(GMT_OFFSET_SEC, 0, "pool.ntp.org", "time.nist.gov");
  uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < 20000) delay(200);   // up to 20 s
  wifiLastTry = millis();
  showMessage(WiFi.status() == WL_CONNECTED ? "WiFi OK" : "SIN WiFi", "", C_WHITE, 1000);

  drawIdle();
}

void loop() {
  updateBuzzer();
  updateDoor();
  updateLeds();
  handleSerialCommands();

  // 1) Lockout after too many failures
  if (lockedUntil) {
    int32_t remain = (int32_t)(lockedUntil - millis());
    if (remain <= 0) {
      lockedUntil = 0;
      needRelease = true;
      drawIdle();
      return;
    }
    uint32_t secs = (remain + 999) / 1000;
    if (secs != lastLockSecs) {
      lastLockSecs = secs;
      tft.fillRect(0, 130, 128, 20, C_BG);
      printCentered("Espere " + String(secs) + " s", 133, 1, C_YELLOW);
    }
    keypad.getKey();            // ignore keys while locked
    return;
  }

  // 2) A result screen is showing: wait, then go back to idle
  if (needIdle) {
    if ((int32_t)(millis() - screenUntil) >= 0) { needIdle = false; drawIdle(); }
    return;
  }

  // 3) Idle: keypad, fingerprint, clock, ThingSpeak
  char k = keypad.getKey();
  if (k == '*') { handlePinAccess(); return; }
  if (k == '#') { adminMenu(); return; }

  uint8_t g = finger.getImage();
  if (needRelease) {
    if (g == FINGERPRINT_NOFINGER) needRelease = false;   // finger removed
  } else if (g == FINGERPRINT_OK) {
    needRelease = true;
    handleFinger();
    return;
  }

  drawClock();
  wifiKeepAlive();
  if (!telegramService()) thingSpeakService();   // at most one network request per turn
  delay(20);
}
