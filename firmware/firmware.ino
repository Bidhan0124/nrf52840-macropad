/*
  nRF52840 Macro Pad - firmware v0.6
  Author: Bidhan Aryal

  Features:
  - Idle (>4s inactivity): Minimalist Clock & Date screen (with subtle pixel shift)
  - Active (key/encoder press/turn, profile switch, save/reset): Minimalist Profile & Shortcut view
  - True 1-Click URL Launcher (T_URL / type 7): Opens OS Run/Launcher (Win+R) and launches URL
  - Flash Persistence: Saves keymap, active profile, and synced clock across reboots
  - USB Serial Sync: TIME|YYYY-MM-DD|HH:MM:SS
*/

#include <Adafruit_TinyUSB.h>
#include <Adafruit_LittleFS.h>
#include <InternalFileSystem.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SH110X.h>
#include <Fonts/FreeSansBold12pt7b.h>
#include <Fonts/FreeSans9pt7b.h>
#include <Fonts/TomThumb.h>

// --- Pre-declarations for Arduino Preprocessor ---
struct Button { int pin; bool stable; bool lastRaw; uint32_t changedAt; bool wentPressed; bool wentReleased; };
struct Encoder { int pinA; int pinB; uint8_t last; int8_t count; };
void buttonBegin(Button &b, int pin);
void buttonUpdate(Button &b);
void encoderBegin(Encoder &e, int a, int b);
int8_t encoderRead(Encoder &e);
void drawScreen();
void saveProfile();
void saveClock();
// -------------------------------------------------

// ---------------------------------------------------------------------------
// 1. PIN SETTINGS - MAPPED FOR nRF52840 SUPERMINI
// ---------------------------------------------------------------------------
// Header P1 (Keys)
#define KEY1_PIN      17  // P1 pin 6   (S1)  -> P0.17
#define KEY4_PIN      20  // P1 pin 7   (S4)  -> P0.20
#define KEY2_PIN      22  // P1 pin 8   (S2)  -> P0.22
#define KEY5_PIN      24  // P1 pin 9   (S5)  -> P0.24
#define KEY3_PIN      32  // P1 pin 10  (S3)  -> P1.00 (32 + 0)
#define KEY6_PIN      11  // P1 pin 11  (S6)  -> P0.11

// Header P2 (Encoders and OLED)
#define OLED_SCL_PIN  31  // P2 pin 6   -> P0.31
#define OLED_SDA_PIN  29  // P2 pin 7   -> P0.29
#define ENC1_A_PIN    2   // P2 pin 8   -> P0.02
#define ENC1_SW_PIN   47  // P2 pin 9   -> P1.15 (32 + 15)
#define ENC1_B_PIN    45  // P2 pin 10  -> P1.13 (32 + 13)
#define ENC2_A_PIN    43  // P2 pin 11  -> P1.11 (32 + 11)
#define ENC2_SW_PIN   10  // P2 pin 12  -> P0.10 (NFC pin)
#define ENC2_B_PIN    9   // P2 pin 13  -> P0.09 (NFC pin)

#define ENCODER_STEPS_PER_CLICK 4
#define ENCODER_REVERSE         0
#define DEBOUNCE_MS             8
#define OLED_ADDRESS            0x3C
#define ACTIVE_HOLD_MS          4000UL

// ---------------------------------------------------------------------------
// 2. USB HID
// ---------------------------------------------------------------------------
enum { RID_KEYBOARD = 1, RID_CONSUMER, RID_MOUSE };

uint8_t const hidReportDescriptor[] = {
  TUD_HID_REPORT_DESC_KEYBOARD(HID_REPORT_ID(RID_KEYBOARD)),
  TUD_HID_REPORT_DESC_CONSUMER(HID_REPORT_ID(RID_CONSUMER)),
  TUD_HID_REPORT_DESC_MOUSE(HID_REPORT_ID(RID_MOUSE))
};
uint8_t const asciiTable[128][2] = { HID_ASCII_TO_KEYCODE };

Adafruit_USBD_HID usbHid;

void sendMedia(uint16_t usage) {
  if (!usbHid.ready()) return;
  usbHid.sendReport16(RID_CONSUMER, usage);
  delay(10);
  usbHid.sendReport16(RID_CONSUMER, 0);
}

void sendScroll(int8_t dir, bool ctrl) {
  if (!usbHid.ready()) return;
  uint8_t none[6] = { 0, 0, 0, 0, 0, 0 };
  if (ctrl) { usbHid.keyboardReport(RID_KEYBOARD, KEYBOARD_MODIFIER_LEFTCTRL, none); delay(5); }
  usbHid.mouseScroll(RID_MOUSE, dir, 0);
  if (ctrl) { delay(5); usbHid.keyboardRelease(RID_KEYBOARD); }
}

void typeText(const char *s) {
  for (; *s; s++) {
    uint8_t c = (uint8_t)*s;
    if (c > 127 || !asciiTable[c][1]) continue;
    if (!usbHid.ready()) continue;
    uint8_t keys[6] = { asciiTable[c][1], 0, 0, 0, 0, 0 };
    usbHid.keyboardReport(RID_KEYBOARD, asciiTable[c][0] ? KEYBOARD_MODIFIER_LEFTSHIFT : 0, keys);
    delay(5);
    usbHid.keyboardRelease(RID_KEYBOARD);
    delay(5);
  }
}

void launchUrl(const char *url) {
  if (!usbHid.ready() || !url || !url[0]) return;
  // Open Windows Run dialog (Win + R)
  uint8_t rKey[6] = { HID_KEY_R, 0, 0, 0, 0, 0 };
  usbHid.keyboardReport(RID_KEYBOARD, KEYBOARD_MODIFIER_LEFTGUI, rKey);
  delay(15);
  usbHid.keyboardRelease(RID_KEYBOARD);
  delay(160);

  // Auto-prepend https:// if bare domain was entered
  if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0 && !strstr(url, "://")) {
    typeText("https://");
  }
  typeText(url);
  delay(15);

  uint8_t enterKey[6] = { HID_KEY_ENTER, 0, 0, 0, 0, 0 };
  usbHid.keyboardReport(RID_KEYBOARD, 0, enterKey);
  delay(15);
  usbHid.keyboardRelease(RID_KEYBOARD);
}

// ---------------------------------------------------------------------------
// 3. CONFIG & CLOCK (kept in flash)
// ---------------------------------------------------------------------------
#define PROFILES_N 3
#define SLOTS      12
#define CFG_MAGIC  0xA502
#define CFG_FILE   "/config.bin"
#define PROF_FILE  "/profile.bin"
#define CLOCK_FILE "/clock.bin"

enum { T_NONE, T_KEY, T_MEDIA, T_SCROLL, T_TEXT, T_NEXT, T_PREV, T_URL };

struct Action {
  uint8_t type;
  uint8_t mod;
  uint16_t code;
  char label[8];
  char text[25];
};

struct Config {
  uint16_t magic;
  char name[PROFILES_N][11];
  Action a[PROFILES_N][SLOTS];
};

Config cfg;
uint8_t cur = 0;

using namespace Adafruit_LittleFS_Namespace;
File fsFile(InternalFS);

void setA(uint8_t p, uint8_t s, uint8_t type, uint8_t mod, uint16_t code, const char *label) {
  Action &a = cfg.a[p][s];
  a.type = type; a.mod = mod; a.code = code;
  strncpy(a.label, label, 7);
  a.label[7] = 0;
}

void setDefaults() {
  memset(&cfg, 0, sizeof(cfg));
  cfg.magic = CFG_MAGIC;
  strcpy(cfg.name[0], "VS Code");
  strcpy(cfg.name[1], "Media");
  strcpy(cfg.name[2], "KiCad");

  const uint8_t C = 1, S = 2;
  setA(0, 0, T_KEY, C, HID_KEY_S, "Save");
  setA(0, 1, T_KEY, C | S, HID_KEY_P, "Palette");
  setA(0, 2, T_KEY, C, HID_KEY_SLASH, "Comment");
  setA(0, 3, T_KEY, C, HID_KEY_B, "Sidebar");
  setA(0, 4, T_KEY, C, HID_KEY_GRAVE, "Term");
  setA(0, 5, T_KEY, 0, HID_KEY_F5, "Run");

  setA(1, 0, T_MEDIA, 0, 0xB6, "Prev");
  setA(1, 1, T_MEDIA, 0, 0xCD, "Play");
  setA(1, 2, T_MEDIA, 0, 0xB5, "Next");
  setA(1, 3, T_MEDIA, 0, 0xE2, "Mute");
  setA(1, 4, T_MEDIA, 0, 0xEA, "Vol -");
  setA(1, 5, T_MEDIA, 0, 0xE9, "Vol +");

  setA(2, 0, T_KEY, 0, HID_KEY_R, "Rotate");
  setA(2, 1, T_KEY, 0, HID_KEY_M, "Move");
  setA(2, 2, T_KEY, 0, HID_KEY_X, "Route");
  setA(2, 3, T_KEY, 0, HID_KEY_V, "Via");
  setA(2, 4, T_KEY, 0, HID_KEY_E, "Edit");
  setA(2, 5, T_KEY, 0, HID_KEY_F, "Flip");

  for (uint8_t p = 0; p < PROFILES_N; p++) {
    setA(p, 6, T_MEDIA, 0, 0xE9, "Vol +");
    setA(p, 7, T_MEDIA, 0, 0xEA, "Vol -");
    setA(p, 8, T_MEDIA, 0, 0xE2, "Mute");
    setA(p, 9, T_SCROLL, 1, 1, "Zoom +");
    setA(p, 10, T_SCROLL, 1, 255, "Zoom -");
    setA(p, 11, T_NEXT, 0, 0, "Profile");
  }
}

void saveConfig() {
  InternalFS.remove(CFG_FILE);
  if (fsFile.open(CFG_FILE, FILE_O_WRITE)) {
    fsFile.write((uint8_t *)&cfg, sizeof(cfg));
    fsFile.close();
  }
}

void loadConfig() {
  Config t;
  if (fsFile.open(CFG_FILE, FILE_O_READ)) {
    int n = fsFile.read((uint8_t *)&t, sizeof(t));
    fsFile.close();
    if (n == (int)sizeof(t) && t.magic == CFG_MAGIC) { cfg = t; return; }
  }
  setDefaults();
}

void saveProfile() {
  InternalFS.remove(PROF_FILE);
  if (fsFile.open(PROF_FILE, FILE_O_WRITE)) {
    fsFile.write(&cur, 1);
    fsFile.close();
  }
}

void loadProfile() {
  uint8_t v = 0;
  if (fsFile.open(PROF_FILE, FILE_O_READ)) { fsFile.read(&v, 1); fsFile.close(); }
  cur = (v < PROFILES_N) ? v : 0;
}

// ---------------------------------------------------------------------------
// 4. CLOCK & ACTIVITY STATE
// ---------------------------------------------------------------------------
struct ClockTime {
  int year;
  int month;
  int day;
  int hour;
  int minute;
  int second;
  uint32_t lastTickMs;
};

struct SavedClock {
  uint32_t magic;
  int year, month, day, hour, minute, second;
};

ClockTime clk = { 2026, 12, 2, 20, 40, 0, 0 };
uint32_t lastActiveMs = 0;
int8_t activeSlot = -1;
bool wasIdle = false;

void saveClock() {
  SavedClock sc = { 0x434C4B31, clk.year, clk.month, clk.day, clk.hour, clk.minute, clk.second };
  InternalFS.remove(CLOCK_FILE);
  if (fsFile.open(CLOCK_FILE, FILE_O_WRITE)) {
    fsFile.write((uint8_t *)&sc, sizeof(sc));
    fsFile.close();
  }
}

bool loadClock() {
  SavedClock sc;
  if (fsFile.open(CLOCK_FILE, FILE_O_READ)) {
    int n = fsFile.read((uint8_t *)&sc, sizeof(sc));
    fsFile.close();
    if (n == (int)sizeof(sc) && sc.magic == 0x434C4B31) {
      clk.year = sc.year; clk.month = sc.month; clk.day = sc.day;
      clk.hour = sc.hour; clk.minute = sc.minute; clk.second = sc.second;
      clk.lastTickMs = millis();
      return true;
    }
  }
  return false;
}

int monthFromBuild(const char *m) {
  const char *months = "JanFebMarAprMayJunJulAugSepOctNovDec";
  const char *p = strstr(months, m);
  return p ? ((p - months) / 3) + 1 : 1;
}

void initClockFromBuild() {
  char monStr[4] = {0};
  int d = 1, y = 2026, hh = 0, mm = 0, ss = 0;
  sscanf(__DATE__, "%3s %d %d", monStr, &d, &y);
  sscanf(__TIME__, "%d:%d:%d", &hh, &mm, &ss);
  clk.year = y;
  clk.month = monthFromBuild(monStr);
  clk.day = d;
  clk.hour = hh;
  clk.minute = mm;
  clk.second = ss;
  clk.lastTickMs = millis();
}

bool isLeapYear(int y) {
  return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

int daysInMonth(int y, int m) {
  static const int dim[12] = { 31,28,31,30,31,30,31,31,30,31,30,31 };
  if (m == 2 && isLeapYear(y)) return 29;
  return dim[(m >= 1 && m <= 12) ? (m - 1) : 0];
}

void stepClock() {
  uint32_t now = millis();
  while ((now - clk.lastTickMs) >= 1000UL) {
    clk.lastTickMs += 1000UL;
    clk.second++;
    if (clk.second >= 60) {
      clk.second = 0;
      clk.minute++;
      if ((clk.minute % 15) == 0) saveClock();
    }
    if (clk.minute >= 60) { clk.minute = 0; clk.hour++; }
    if (clk.hour >= 24) {
      clk.hour = 0;
      clk.day++;
      int dim = daysInMonth(clk.year, clk.month);
      if (clk.day > dim) {
        clk.day = 1;
        clk.month++;
        if (clk.month > 12) { clk.month = 1; clk.year++; }
      }
    }
  }
}

void markActive(int8_t slot) {
  lastActiveMs = millis();
  if (slot >= 0) activeSlot = slot;
  wasIdle = false;
  drawScreen();
}

bool isIdleMode() {
  return (millis() - lastActiveMs) >= ACTIVE_HOLD_MS;
}

// ---------------------------------------------------------------------------
// 5. MINIMALIST OLED (SH1106 128x64)
// ---------------------------------------------------------------------------
Adafruit_SH1106G display(128, 64, &Wire, -1);

void drawIdleClock() {
  display.clearDisplay();
  display.setTextColor(SH110X_WHITE);

  // Subtle pixel shift every minute to prevent static retention
  int shiftX = ((clk.minute % 3) - 1) * 3;
  int shiftY = (((clk.minute / 3) % 3) - 1) * 2;

  char timeBuf[9];
  snprintf(timeBuf, sizeof(timeBuf), "%02d:%02d", clk.hour, clk.minute);

  char secBuf[4];
  snprintf(secBuf, sizeof(secBuf), "%02d", clk.second);

  static const char *mNames[12] = {
    "JAN","FEB","MAR","APR","MAY","JUN","JUL","AUG","SEP","OCT","NOV","DEC"
  };
  char dateBuf[16];
  snprintf(dateBuf, sizeof(dateBuf), "%s %02d  %04d",
           mNames[(clk.month >= 1 && clk.month <= 12) ? (clk.month - 1) : 0],
           clk.day, clk.year);

  display.setFont(&FreeSansBold12pt7b);
  display.setCursor(10 + shiftX, 28 + shiftY);
  display.print(timeBuf);

  display.setFont(&TomThumb);
  display.setCursor(86 + shiftX, 20 + shiftY);
  display.print(secBuf);

  display.drawFastHLine(10 + shiftX, 36 + shiftY, 108, SH110X_WHITE);

  display.setFont(&TomThumb);
  display.setCursor(10 + shiftX, 49 + shiftY);
  display.print(dateBuf);

  display.display();
}

void drawShortcutView() {
  display.clearDisplay();
  display.setTextColor(SH110X_WHITE);

  // Header: active profile name + last triggered slot label
  display.setFont(&FreeSans9pt7b);
  display.setCursor(2, 14);
  display.print(cfg.name[cur]);

  if (activeSlot >= 0 && activeSlot < SLOTS) {
    const char *actLbl = cfg.a[cur][activeSlot].label;
    if (actLbl && actLbl[0]) {
      display.setFont(&TomThumb);
      display.setCursor(84, 13);
      display.print(actLbl);
    }
  }

  display.drawFastHLine(0, 19, 128, SH110X_WHITE);

  // Minimalist 3x2 key labels
  display.setFont(&TomThumb);
  for (uint8_t i = 0; i < 6; i++) {
    int col = i % 3;
    int row = i / 3;
    int x = 2 + col * 42;
    int y = 34 + row * 18;
    if (activeSlot == (int8_t)i) {
      display.fillRoundRect(x - 1, y - 8, 40, 11, 2, SH110X_WHITE);
      display.setTextColor(SH110X_BLACK);
    } else {
      display.setTextColor(SH110X_WHITE);
    }
    display.setCursor(x + 1, y);
    display.print(cfg.a[cur][i].label);
  }

  display.setTextColor(SH110X_WHITE);
  display.display();
}

void drawScreen() {
  if (isIdleMode()) drawIdleClock();
  else drawShortcutView();
}

// ---------------------------------------------------------------------------
// 6. RUN AN ACTION (Supports Hold/Release logic)
// ---------------------------------------------------------------------------
void run(uint8_t slot, bool releaseEvent) {
  const Action &a = cfg.a[cur][slot];

  if (releaseEvent) {
    if (a.type == T_KEY && usbHid.ready()) {
      usbHid.keyboardRelease(RID_KEYBOARD);
    }
    lastActiveMs = millis();
    return;
  }

  markActive(slot);

  switch (a.type) {
    case T_KEY:
      if (usbHid.ready()) {
        uint8_t keys[6] = { (uint8_t)a.code, 0, 0, 0, 0, 0 };
        usbHid.keyboardReport(RID_KEYBOARD, a.mod, keys);
      }
      break;
    case T_MEDIA:  sendMedia(a.code); break;
    case T_SCROLL: sendScroll(a.code == 1 ? 1 : -1, a.mod & 1); break;
    case T_TEXT:   typeText(a.text); break;
    case T_URL:    launchUrl(a.text); break;
    case T_NEXT:
      cur = (cur + 1) % PROFILES_N;
      saveProfile();
      markActive(-1);
      break;
    case T_PREV:
      cur = (cur + PROFILES_N - 1) % PROFILES_N;
      saveProfile();
      markActive(-1);
      break;
    default: break;
  }
}

// ---------------------------------------------------------------------------
// 7. SERIAL PROTOCOL
// ---------------------------------------------------------------------------
void copyClean(char *dst, const char *src, size_t size) {
  size_t n = 0;
  for (; *src && n < size - 1; src++)
    if ((uint8_t)*src >= 32 && (uint8_t)*src < 127) dst[n++] = *src;
  dst[n] = 0;
}

uint8_t splitLine(char *s, char **f, uint8_t max) {
  uint8_t n = 0;
  f[n++] = s;
  for (; *s && n < max; s++)
    if (*s == '|') { *s = 0; f[n++] = s + 1; }
  return n;
}

void handleLine(char *line) {
  if (!strcmp(line, "GET")) {
    for (uint8_t p = 0; p < PROFILES_N; p++) {
      Serial.print("P|"); Serial.print(p); Serial.print('|'); Serial.println(cfg.name[p]);
      for (uint8_t s = 0; s < SLOTS; s++) {
        const Action &a = cfg.a[p][s];
        Serial.print("A|"); Serial.print(p); Serial.print('|'); Serial.print(s);
        Serial.print('|'); Serial.print(a.type); Serial.print('|'); Serial.print(a.mod);
        Serial.print('|'); Serial.print(a.code); Serial.print('|'); Serial.print(a.label);
        Serial.print('|'); Serial.println(a.text);
      }
    }
    Serial.println("END");
  } else if (!strcmp(line, "SAVE")) {
    saveConfig();
    markActive(-1);
    Serial.println("OK");
  } else if (!strcmp(line, "RESET")) {
    setDefaults();
    saveConfig();
    markActive(-1);
    Serial.println("OK");
  } else if (!strcmp(line, "BOOT")) {
    Serial.println("OK");
    delay(50);
    NRF_POWER->GPREGRET = 0x57;
    NVIC_SystemReset();
  } else if (!strncmp(line, "TIME|", 5)) {
    // Format: TIME|YYYY-MM-DD|HH:MM:SS
    char *f[3];
    if (splitLine(line, f, 3) == 3) {
      int y, m, d, hh, mm, ss;
      if (sscanf(f[1], "%d-%d-%d", &y, &m, &d) == 3 &&
          sscanf(f[2], "%d:%d:%d", &hh, &mm, &ss) == 3) {
        clk.year = y; clk.month = m; clk.day = d;
        clk.hour = hh; clk.minute = mm; clk.second = ss;
        clk.lastTickMs = millis();
        saveClock();
        if (isIdleMode()) drawIdleClock();
        Serial.println("OK");
      }
    }
  } else if (line[0] == 'P' && line[1] == '|') {
    char *f[3];
    if (splitLine(line, f, 3) == 3) {
      int i = atoi(f[1]);
      if (i >= 0 && i < PROFILES_N) copyClean(cfg.name[i], f[2], sizeof(cfg.name[i]));
    }
  } else if (line[0] == 'A' && line[1] == '|') {
    char *f[8];
    uint8_t n = splitLine(line, f, 8);
    int p = atoi(f[1]), s = atoi(f[2]);
    if (n >= 7 && p >= 0 && p < PROFILES_N && s >= 0 && s < SLOTS) {
      Action &a = cfg.a[p][s];
      a.type = atoi(f[3]); a.mod = atoi(f[4]); a.code = atoi(f[5]);
      copyClean(a.label, f[6], sizeof(a.label));
      copyClean(a.text, n >= 8 ? f[7] : "", sizeof(a.text));
    }
  }
}

char lineBuf[96];
uint8_t lineLen = 0;

void pollSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { lineBuf[lineLen] = 0; handleLine(lineBuf); lineLen = 0; }
    else if (lineLen < sizeof(lineBuf) - 1) lineBuf[lineLen++] = c;
  }
}

// ---------------------------------------------------------------------------
// 8. BUTTONS AND ENCODERS
// ---------------------------------------------------------------------------
void buttonBegin(Button &b, int pin) {
  b.pin = pin; pinMode(pin, INPUT_PULLUP);
  b.stable = false; b.lastRaw = false; b.changedAt = 0; b.wentPressed = false; b.wentReleased = false;
}

void buttonUpdate(Button &b) {
  b.wentPressed = false;
  b.wentReleased = false;
  bool raw = (digitalRead(b.pin) == LOW);
  uint32_t now = millis();
  if (raw != b.lastRaw) { b.lastRaw = raw; b.changedAt = now; }
  if ((now - b.changedAt) >= DEBOUNCE_MS && raw != b.stable) {
    b.stable = raw;
    if (raw) b.wentPressed = true;
    else b.wentReleased = true;
  }
}

void encoderBegin(Encoder &e, int a, int b) {
  e.pinA = a; e.pinB = b;
  pinMode(a, INPUT_PULLUP); pinMode(b, INPUT_PULLUP);
  e.last = (digitalRead(a) << 1) | digitalRead(b);
  e.count = 0;
}

int8_t encoderRead(Encoder &e) {
  static const int8_t table[16] = { 0,-1,1,0, 1,0,0,-1, -1,0,0,1, 0,1,-1,0 };
  uint8_t state = (digitalRead(e.pinA) << 1) | digitalRead(e.pinB);
  if (state == e.last) return 0;
  e.count += table[(e.last << 2) | state];
  e.last = state;
  if (e.count >= ENCODER_STEPS_PER_CLICK)  { e.count = 0; return ENCODER_REVERSE ? -1 : 1; }
  if (e.count <= -ENCODER_STEPS_PER_CLICK) { e.count = 0; return ENCODER_REVERSE ? 1 : -1; }
  return 0;
}

Button keys[6], enc1Btn, enc2Btn;
Encoder enc1, enc2;

// ---------------------------------------------------------------------------
// 9. SETUP AND LOOP
// ---------------------------------------------------------------------------
void setup() {
  usbHid.setPollInterval(2);
  usbHid.setReportDescriptor(hidReportDescriptor, sizeof(hidReportDescriptor));
  usbHid.begin();
  Serial.begin(115200);

  const int pins[6] = { KEY1_PIN, KEY2_PIN, KEY3_PIN, KEY4_PIN, KEY5_PIN, KEY6_PIN };
  for (uint8_t i = 0; i < 6; i++) buttonBegin(keys[i], pins[i]);
  buttonBegin(enc1Btn, ENC1_SW_PIN);
  buttonBegin(enc2Btn, ENC2_SW_PIN);
  encoderBegin(enc1, ENC1_A_PIN, ENC1_B_PIN);
  encoderBegin(enc2, ENC2_A_PIN, ENC2_B_PIN);

  InternalFS.begin();
  loadConfig();
  loadProfile();
  if (!loadClock()) initClockFromBuild();

  Wire.setPins(OLED_SDA_PIN, OLED_SCL_PIN);
  Wire.begin();
  display.begin(OLED_ADDRESS, true);

  // Start idle with clock & date visible right away
  lastActiveMs = millis() - ACTIVE_HOLD_MS;
  wasIdle = true;
  drawScreen();
}

void loop() {
  pollSerial();
  stepClock();

  for (uint8_t i = 0; i < 6; i++) {
    buttonUpdate(keys[i]);
    if (keys[i].wentPressed) run(i, false);
    if (keys[i].wentReleased) run(i, true);
  }

  int8_t s = encoderRead(enc1);
  if (s > 0) run(6, false);
  if (s < 0) run(7, false);

  buttonUpdate(enc1Btn);
  if (enc1Btn.wentPressed) run(8, false);
  if (enc1Btn.wentReleased) run(8, true);

  s = encoderRead(enc2);
  if (s > 0) run(9, false);
  if (s < 0) run(10, false);

  buttonUpdate(enc2Btn);
  if (enc2Btn.wentPressed) run(11, false);
  if (enc2Btn.wentReleased) run(11, true);

  bool idleNow = isIdleMode();
  if (idleNow != wasIdle) {
    wasIdle = idleNow;
    drawScreen();
  } else if (idleNow) {
    static int lastDrawnSec = -1;
    if (clk.second != lastDrawnSec) {
      lastDrawnSec = clk.second;
      drawIdleClock();
    }
  }
}
