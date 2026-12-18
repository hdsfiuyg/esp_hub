/*
  ESP32 test sketch: OLED + 2 LEDs + push-button menu + WiFi status

  Wiring
    OLED SSD1306 128x64 (I2C, addr 0x3C): SDA -> GPIO21, SCL -> GPIO22, VCC -> 3V3, GND -> GND
    Red LED  : GPIO23 -> 220-330 ohm -> LED -> GND
    Blue LED : GPIO15 -> 220-330 ohm -> LED -> GND
    Button   : GPIO32 -> push button -> GND   (internal pull-up is used)

  Controls
    Single tap  : move highlight to the next pattern
    Hold (0.8s) : select / run the highlighted pattern

  Libraries (Arduino Library Manager): "Adafruit SSD1306" and "Adafruit GFX Library"
  Works with ESP32 Arduino core 2.x and 3.x
*/

#include <WiFi.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>

// ================= User settings =================
const char* WIFI_SSID = "Moto edge 50 neo_3873";
const char* WIFI_PASS = "66d3c144eb05";

// ================= Pins =================
const uint8_t RED_LED_PIN  = 23;
const uint8_t BLUE_LED_PIN = 15;
const uint8_t BTN_PIN      = 32;
const uint8_t OLED_SDA     = 21;
const uint8_t OLED_SCL     = 22;

// ================= OLED =================
const uint8_t SCREEN_W  = 128;
const uint8_t SCREEN_H  = 64;
const uint8_t OLED_ADDR = 0x3C;   // try 0x3D if the screen stays blank
Adafruit_SSD1306 display(SCREEN_W, SCREEN_H, &Wire, -1);
bool oledOk = false;

// ================= Timing =================
const uint32_t DEBOUNCE_MS       = 30;
const uint32_t LONG_PRESS_MS     = 800;
const uint32_t SCREEN_REFRESH_MS = 500;
const uint32_t WIFI_RETRY_MS     = 15000;
const uint32_t BREATHE_PERIOD_MS = 2000;

// ================= LED PWM =================
const uint32_t PWM_FREQ = 5000;
const uint8_t  PWM_RES  = 8;      // duty 0..255
const uint8_t  RED_CH   = 0;      // channels only used on core 2.x
const uint8_t  BLUE_CH  = 1;

void ledsBegin() {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcAttach(RED_LED_PIN, PWM_FREQ, PWM_RES);
  ledcAttach(BLUE_LED_PIN, PWM_FREQ, PWM_RES);
#else
  ledcSetup(RED_CH, PWM_FREQ, PWM_RES);
  ledcSetup(BLUE_CH, PWM_FREQ, PWM_RES);
  ledcAttachPin(RED_LED_PIN, RED_CH);
  ledcAttachPin(BLUE_LED_PIN, BLUE_CH);
#endif
}

void setLeds(uint8_t red, uint8_t blue) {
#if ESP_ARDUINO_VERSION_MAJOR >= 3
  ledcWrite(RED_LED_PIN, red);
  ledcWrite(BLUE_LED_PIN, blue);
#else
  ledcWrite(RED_CH, red);
  ledcWrite(BLUE_CH, blue);
#endif
}

// ================= Blink patterns =================
// Each step: red brightness, blue brightness, duration (ms)
struct Step { uint8_t red; uint8_t blue; uint16_t ms; };

const Step P_OFF[]       = { {0, 0, 1000} };
const Step P_BOTH_ON[]   = { {255, 255, 1000} };
const Step P_ALTERNATE[] = { {255, 0, 300}, {0, 255, 300} };
const Step P_BLINK[]     = { {255, 255, 500}, {0, 0, 500} };
const Step P_POLICE[]    = { {255, 0, 60}, {0, 0, 60}, {255, 0, 60}, {0, 0, 140},
                             {0, 255, 60}, {0, 0, 60}, {0, 255, 60}, {0, 0, 140} };
const Step P_HEARTBEAT[] = { {255, 0, 100}, {0, 0, 120}, {255, 0, 100}, {0, 0, 700} };

struct Pattern { const char* name; const Step* steps; uint8_t count; };
#define STEPS(arr) arr, (uint8_t)(sizeof(arr) / sizeof(arr[0]))

const Pattern PATTERNS[] = {
  { "All Off",    STEPS(P_OFF) },
  { "Both On",    STEPS(P_BOTH_ON) },
  { "Alternate",  STEPS(P_ALTERNATE) },
  { "Blink Both", STEPS(P_BLINK) },
  { "Police",     STEPS(P_POLICE) },
  { "Heartbeat",  STEPS(P_HEARTBEAT) },
  { "Breathe",    nullptr, 0 },          // computed (PWM fade), not step based
};
const uint8_t NUM_PATTERNS = sizeof(PATTERNS) / sizeof(PATTERNS[0]);

uint8_t  activePattern = 0;
uint8_t  stepIndex     = 0;
uint32_t stepStartedAt = 0;

void startPattern(uint8_t idx) {
  activePattern = idx;
  stepIndex     = 0;
  stepStartedAt = millis();
  const Pattern& p = PATTERNS[idx];
  if (p.count > 0) setLeds(p.steps[0].red, p.steps[0].blue);
  Serial.printf("Running pattern: %s\n", p.name);
}

void updatePattern() {
  const Pattern& p = PATTERNS[activePattern];
  uint32_t now = millis();

  if (p.count == 0) {                     // Breathe: red and blue fade in opposite phase
    uint32_t t    = now % BREATHE_PERIOD_MS;
    uint32_t half = BREATHE_PERIOD_MS / 2;
    uint32_t lvl  = (t < half) ? (t * 255 / half) : ((BREATHE_PERIOD_MS - t) * 255 / half);
    uint8_t  r    = lvl * lvl / 255;                   // simple gamma for smoother fade
    uint8_t  b    = (255 - lvl) * (255 - lvl) / 255;
    setLeds(r, b);
    return;
  }

  if (now - stepStartedAt >= p.steps[stepIndex].ms) {
    stepIndex     = (stepIndex + 1) % p.count;
    stepStartedAt = now;
    setLeds(p.steps[stepIndex].red, p.steps[stepIndex].blue);
  }
}

// ================= Button (tap / hold) =================
enum BtnEvent { BTN_NONE, BTN_TAP, BTN_HOLD };

int      btnStable    = HIGH;
int      btnLastRead  = HIGH;
uint32_t btnChangedAt = 0;
uint32_t btnPressedAt = 0;
bool     holdFired    = false;

BtnEvent readButton() {
  int r = digitalRead(BTN_PIN);
  uint32_t now = millis();

  if (r != btnLastRead) {               // raw change -> restart debounce timer
    btnLastRead  = r;
    btnChangedAt = now;
  }

  if (now - btnChangedAt > DEBOUNCE_MS && r != btnStable) {
    btnStable = r;
    if (btnStable == LOW) {             // pressed
      btnPressedAt = now;
      holdFired    = false;
    } else if (!holdFired) {            // released before hold time -> tap
      return BTN_TAP;
    }
  }

  if (btnStable == LOW && !holdFired && now - btnPressedAt >= LONG_PRESS_MS) {
    holdFired = true;                   // fires while still held
    return BTN_HOLD;
  }
  return BTN_NONE;
}

// ================= Menu =================
const uint8_t MENU_Y    = 20;   // first menu row (pixels)
const uint8_t ROW_H     = 9;
const uint8_t MENU_ROWS = 4;    // visible rows

uint8_t menuCursor  = 0;
uint8_t menuTop     = 0;
bool    screenDirty = true;

void handleButton() {
  BtnEvent ev = readButton();

  if (ev == BTN_TAP) {
    menuCursor = (menuCursor + 1) % NUM_PATTERNS;
    if (menuCursor < menuTop) menuTop = menuCursor;
    if (menuCursor >= menuTop + MENU_ROWS) menuTop = menuCursor - MENU_ROWS + 1;
    Serial.printf("Tap  -> highlight: %s\n", PATTERNS[menuCursor].name);
    screenDirty = true;
  } else if (ev == BTN_HOLD) {
    Serial.printf("Hold -> select: %s\n", PATTERNS[menuCursor].name);
    startPattern(menuCursor);
    screenDirty = true;
  }
}

// ================= WiFi =================
uint32_t wifiAttemptAt = 0;
bool     wasConnected  = false;

void wifiBegin() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  wifiAttemptAt = millis();
  Serial.printf("Connecting to \"%s\" ...\n", WIFI_SSID);
}

void wifiMaintain() {
  bool connected = (WiFi.status() == WL_CONNECTED);

  if (connected && !wasConnected) {
    Serial.printf("WiFi connected. IP: %s  RSSI: %d dBm\n",
                  WiFi.localIP().toString().c_str(), WiFi.RSSI());
    screenDirty = true;
  } else if (!connected && wasConnected) {
    Serial.println("WiFi connection lost");
    wifiAttemptAt = millis();
    screenDirty = true;
  }
  wasConnected = connected;

  if (!connected && millis() - wifiAttemptAt > WIFI_RETRY_MS) {
    Serial.println("Retrying WiFi ...");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASS);
    wifiAttemptAt = millis();
  }
}

const char* wifiStatusText(wl_status_t s) {
  switch (s) {
    case WL_CONNECTED:       return "Connected";
    case WL_NO_SSID_AVAIL:   return "No SSID";
    case WL_CONNECT_FAILED:  return "Failed";
    case WL_CONNECTION_LOST: return "Lost";
    default:                 return "Connecting";
  }
}

int rssiToPercent(int rssi) {
  if (rssi <= -100) return 0;
  if (rssi >= -50)  return 100;
  return 2 * (rssi + 100);
}

uint8_t rssiToBars(int rssi) {
  if (rssi >= -55) return 4;
  if (rssi >= -67) return 3;
  if (rssi >= -75) return 2;
  if (rssi >= -85) return 1;
  return 0;
}

// ================= Display =================
void drawSignalBars(int x, int y, uint8_t bars) {
  for (uint8_t i = 0; i < 4; i++) {
    int h  = 2 + i * 2;                 // 2, 4, 6, 8 px tall
    int bx = x + i * 5;
    if (i < bars) display.fillRect(bx, y + 8 - h, 3, h, SSD1306_WHITE);
    else          display.drawFastHLine(bx, y + 7, 3, SSD1306_WHITE);   // empty bar = dot line
  }
}

void drawScreen() {
  if (!oledOk) return;

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);

  // ---- WiFi status (rows 0-17) ----
  wl_status_t st = WiFi.status();
  display.setCursor(0, 0);
  display.print("WiFi: ");
  display.print(wifiStatusText(st));

  display.setCursor(0, 9);
  if (st == WL_CONNECTED) {
    int rssi = WiFi.RSSI();
    drawSignalBars(108, 0, rssiToBars(rssi));
    display.printf("RSSI %d dBm  %d%%", rssi, rssiToPercent(rssi));
  } else {
    drawSignalBars(108, 0, 0);
    display.print("SSID: ");
    display.print(WIFI_SSID);
  }
  display.drawFastHLine(0, 18, SCREEN_W, SSD1306_WHITE);

  // ---- Menu (rows 20-55) ----
  for (uint8_t row = 0; row < MENU_ROWS; row++) {
    uint8_t idx = menuTop + row;
    if (idx >= NUM_PATTERNS) break;
    int y = MENU_Y + row * ROW_H;

    if (idx == menuCursor) {            // highlighted row = inverted
      display.fillRect(0, y, 119, ROW_H, SSD1306_WHITE);
      display.setTextColor(SSD1306_BLACK);
    } else {
      display.setTextColor(SSD1306_WHITE);
    }
    display.setCursor(2, y + 1);
    display.print(idx == activePattern ? "* " : "  ");   // * = currently running
    display.print(PATTERNS[idx].name);
  }
  display.setTextColor(SSD1306_WHITE);

  // scroll arrows
  if (menuTop > 0)                        display.fillTriangle(121, 24, 127, 24, 124, 21, SSD1306_WHITE);
  if (menuTop + MENU_ROWS < NUM_PATTERNS) display.fillTriangle(121, 51, 127, 51, 124, 54, SSD1306_WHITE);

  // ---- Footer (rows 56-63) ----
  display.setCursor(0, 56);
  display.print("Run: ");
  display.print(PATTERNS[activePattern].name);

  display.display();
}

void showSplash() {
  if (!oledOk) return;
  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);
  display.setTextSize(2);
  display.setCursor(4, 0);
  display.print("ESP32 Test");
  display.setTextSize(1);
  display.setCursor(0, 28);
  display.print("Tap : next pattern");
  display.setCursor(0, 40);
  display.print("Hold: select");
  display.display();
}

// ================= Setup / Loop =================
uint32_t lastDraw = 0;

void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("\nESP32 OLED / LED / Button / WiFi test");

  pinMode(BTN_PIN, INPUT_PULLUP);
  ledsBegin();

  // LED self-test
  setLeds(255, 0); delay(300);
  setLeds(0, 255); delay(300);
  setLeds(0, 0);

  Wire.begin(OLED_SDA, OLED_SCL);
  oledOk = display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR);
  if (!oledOk) {
    Serial.println("SSD1306 not found - check wiring or try address 0x3D");
  } else {
    display.setTextWrap(false);
    showSplash();
  }

  wifiBegin();
  delay(1500);          // let the splash screen show
  startPattern(0);
}

void loop() {
  handleButton();
  updatePattern();
  wifiMaintain();

  if (screenDirty || millis() - lastDraw >= SCREEN_REFRESH_MS) {
    drawScreen();
    lastDraw    = millis();
    screenDirty = false;
  }
  delay(1);
}
