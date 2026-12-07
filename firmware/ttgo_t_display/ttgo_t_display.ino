/*
 * Bioreactor — TTGO T-Display (ESP32 + ST7789 135x240) OFFLINE monitor
 * =====================================================================
 * A small standalone display that shows the bioreactor's live readings WITHOUT
 * the laptop / server / dashboard. It is fully offline: no WiFi, no MQTT, no
 * server. It passively "taps" the same UART line the Nano controller already
 * uses to send telemetry to the DevKitC bridge, and renders the values on the
 * built-in 1.14" screen.
 *
 * Wiring — passive tap (keep the existing Nano <-> DevKitC link untouched):
 *   T-Display GND   ->  Nano GND
 *   T-Display GPIO27 -> Nano TX (D1)                    [telemetry, required]
 *   T-Display GPIO21 -> DevKitC TX2 (GPIO25)            [commands, optional — shows setpoints]
 *   (Our DevKitC is a WROVER: GPIO16/17 belong to its PSRAM, so the bridge's
 *   UART2 is RX=GPIO4, TX=GPIO25. See firmware/devkit_bridge.)
 *
 * It only LISTENS on these lines; it never transmits, so it cannot interfere
 * with the controller/bridge.
 *
 * Screen (landscape 240 x 135), colours match the web dashboard:
 *   header   BIOREACTOR · mode chip (AUTO / MANUAL) · set point source
 *            (DASH / KNOB / BOOT) · LIVE, or NO DATA with seconds since the
 *            last telemetry
 *   cards    TEMP °C, pH, RPM: the 1 s mean, green when within tolerance of
 *            the set point (±0.5 °C, ±0.1 pH, ±20 RPM), amber when outside,
 *            "--" when null (sensor or probe fault); set point underneath
 *   pills    HEAT, ACID, BASE, STIR: lit when that output ran in the window
 *   bar      ALL OK, or the Nano's alarms in red (cycles every 2 s if several)
 * The whole frame is drawn off-screen and pushed in one go, so nothing flickers.
 *
 * Lines on the tap: telemetry (every 1 s) and the Nano's acks
 * ({"id","ok","applied"}), which update the set points. A telemetry line with
 * alarms can be over 512 characters, so lines are kept up to 1024.
 *
 * Required libraries (Arduino Library Manager):
 *   - TFT_eSPI     by Bodmer
 *   - ArduinoJson  by Benoit Blanchon (7.x)
 *
 * TFT_eSPI setup — open the library's User_Setup.h and use these values
 * (the standard TTGO T-Display pinout):
 *   #define ST7789_DRIVER
 *   #define TFT_WIDTH   135
 *   #define TFT_HEIGHT  240
 *   #define TFT_MISO  -1
 *   #define TFT_MOSI   19
 *   #define TFT_SCLK   18
 *   #define TFT_CS      5u
 *   #define TFT_DC     16
 *   #define TFT_RST    23
 *   #define TFT_BL      4
 *   #define LOAD_GLCD
 *   #define LOAD_FONT2
 *   #define LOAD_FONT4
 *   #define SMOOTH_FONT
 */

#include <TFT_eSPI.h>
#include <SPI.h>
#include <ArduinoJson.h>
#include <math.h>
#include <string.h>

TFT_eSPI tft = TFT_eSPI();
TFT_eSprite frame = TFT_eSprite(&tft);  // off-screen frame (64.8 KB at 16 bit)
bool haveFrame = false;                 // false: draw straight to the screen

// UART tap pins (RX listens, TX is unused but must be a valid free pin).
#define RX_TELEMETRY 27
#define TX_TELEMETRY 25
#define RX_COMMANDS  21
#define TX_COMMANDS  33

const unsigned long BAUD           = 115200;
const unsigned long STALE_MS       = 5000;  // NO DATA after 5 s of silence
const unsigned long REDRAW_MS      = 250;   // frame rate for the age counter and alarm cycling
const unsigned long ALARM_CYCLE_MS = 2000;  // show each alarm for 2 s when there are several
const size_t        TAP_LINE_MAX       = 1024;  // telemetry with alarms can exceed 512 chars

// Tolerances for the green / amber value colour.
const float TOL_TEMP_C = 0.5f;
const float TOL_PH     = 0.1f;   // the Nano's dosing dead band
const float TOL_RPM    = 20.0f;

// ---------------------------------------------------------------- colours
// RGB565, chosen to match the web dashboard.
constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}
const uint16_t C_BG       = rgb(10, 14, 24);
const uint16_t C_HEADER   = rgb(18, 26, 44);
const uint16_t C_CARD     = rgb(22, 30, 48);
const uint16_t C_PILL_OFF = rgb(36, 44, 64);
const uint16_t C_TEXT     = rgb(235, 240, 248);
const uint16_t C_MUTED    = rgb(128, 140, 162);
const uint16_t C_TEMP     = rgb(255, 122, 89);   // orange-red, as the dashboard
const uint16_t C_PH       = rgb(52, 211, 153);   // green
const uint16_t C_RPM      = rgb(96, 165, 250);   // blue
const uint16_t C_ACID     = rgb(251, 191, 36);   // amber
const uint16_t C_BASE     = rgb(167, 139, 250);  // violet
const uint16_t C_OK       = rgb(52, 211, 153);
const uint16_t C_WARN     = rgb(251, 191, 36);
const uint16_t C_BAD      = rgb(220, 50, 47);

// ---------------------------------------------------------------- state
float temperature = NAN, ph = NAN, rpm = NAN;
float spTemp = NAN, spPh = NAN, spRpm = NAN;
bool heater = false, acid = false, alkali = false, stirrer = false;
String mode = "";       // "auto" | "manual" | "" before the first telemetry
String spSource = "";   // "default" | "dashboard" | "potentiometer" | ""
uint8_t alarmBits = 0;  // bit i set = ALARM_KEYS[i] is active
bool everRx = false;
unsigned long lastRx = 0;
bool dirty = true;      // something changed: draw a new frame now
unsigned long lastDraw = 0;

String lineTelemetry = "";
String lineCommands = "";

// Alarm strings nano_controller sends, most serious first, with screen text.
const char* const ALARM_KEYS[] = {"over_temp", "temp_sensor_fault", "heater_pwm_fault",
                                  "stall", "ph_probe_fault", "ph_dose_limit"};
const char* const ALARM_TEXT[] = {"OVER TEMPERATURE", "TEMP SENSOR FAULT", "HEATER PWM FAULT",
                                  "STIRRER STALL", "pH PROBE FAULT", "pH DOSE LIMIT"};
const uint8_t ALARM_COUNT = sizeof(ALARM_KEYS) / sizeof(ALARM_KEYS[0]);

// ---------------------------------------------------------------- parsing
// Mean of a {mean,min,max} object. A null mean (sensor or probe fault) gives
// NAN, shown as "--". Returns false when the key is not such an object.
bool readMean(JsonVariantConst v, float& out) {
  if (!v.is<JsonObjectConst>()) return false;
  JsonVariantConst m = v["mean"];
  out = m.is<float>() ? m.as<float>() : NAN;
  return true;
}

void readSetpoints(JsonVariantConst sp) {
  if (sp["temperature_C"].is<float>()) spTemp = sp["temperature_C"].as<float>();
  if (sp["pH"].is<float>())            spPh = sp["pH"].as<float>();
  if (sp["rpm"].is<float>())           spRpm = sp["rpm"].as<float>();
}

// One line from the Nano's TX: telemetry, or an ack to a dashboard command.
void parseTelemetry(const String& s) {
  JsonDocument doc;
  if (deserializeJson(doc, s)) return;

  // Ack {"id","ok","applied"}: only the set points the Nano now uses.
  if (!doc["id"].isNull() && doc["applied"].is<JsonObject>()) {
    readSetpoints(doc["applied"]);
    dirty = true;
    return;
  }

  bool isNew = doc["temperature_C"].is<JsonObject>() || doc["pH"].is<JsonObject>() ||
               doc["rpm"].is<JsonObject>();
  bool isOld = doc["temperature"].is<float>() || doc["ph"].is<float>() || doc["rpm"].is<float>();
  if (!isNew && !isOld) return;  // not telemetry: ignore it, keep what is shown

  if (isNew) {
    // Course format: mean/min/max objects, actuators as 0..1 duty averages.
    readMean(doc["temperature_C"], temperature);
    readMean(doc["pH"], ph);
    readMean(doc["rpm"], rpm);
    JsonObjectConst act = doc["actuators_avg"];
    heater  = act["heater_pwm"].as<float>() > 0.0f;  // ran at all in the 1 s window
    acid    = act["acid_pwm"].as<float>()   > 0.0f;
    alkali  = act["base_pwm"].as<float>()   > 0.0f;
    stirrer = act["motor_pwm"].as<float>()  > 0.0f;
    readSetpoints(doc["setpoints"]);
    mode = doc["mode"] | "";
    spSource = doc["sp_source"] | "";
    alarmBits = 0;
    for (JsonVariantConst a : doc["alarms"].as<JsonArrayConst>()) {
      const char* key = a | "";
      for (uint8_t i = 0; i < ALARM_COUNT; ++i) {
        if (strcmp(key, ALARM_KEYS[i]) == 0) alarmBits |= (1 << i);
      }
    }
  } else {
    // Legacy flat format.
    temperature = doc["temperature"] | NAN;
    ph = doc["ph"] | NAN;
    rpm = doc["rpm"] | NAN;
    heater  = doc["heater"] | false;
    acid    = doc["pump_acid"] | false;
    alkali  = doc["pump_alkali"] | false;
    stirrer = doc["stirrer"] | true;
    alarmBits = 0;
  }

  everRx = true;
  lastRx = millis();
  dirty = true;
}

// One line from the DevKitC's TX: a dashboard command. Shows a new set point
// before the next telemetry confirms it.
void parseCommand(const String& s) {
  JsonDocument doc;
  if (deserializeJson(doc, s)) return;
  if (strcmp(doc["type"] | "", "setpoints") != 0) return;
  JsonObjectConst p = doc["payload"];
  if (p["temperature_C"].is<float>()) spTemp = p["temperature_C"].as<float>();
  else if (p["temp"].is<float>())     spTemp = p["temp"].as<float>();
  if (p["pH"].is<float>())      spPh = p["pH"].as<float>();
  else if (p["ph"].is<float>()) spPh = p["ph"].as<float>();
  if (p["rpm"].is<float>()) spRpm = p["rpm"].as<float>();
  dirty = true;
}

// Read complete newline-terminated lines from a UART and dispatch them.
// A line longer than TAP_LINE_MAX is cut short, fails to parse and is ignored.
void pump(HardwareSerial& port, String& buf, bool isTelemetry) {
  while (port.available()) {
    char c = (char)port.read();
    if (c == '\n') {
      if (buf.length() > 0) {
        if (isTelemetry) parseTelemetry(buf);
        else             parseCommand(buf);
        buf = "";
      }
    } else if (buf.length() < TAP_LINE_MAX) {
      buf += c;
    }
  }
}

// ---------------------------------------------------------------- drawing
const char* modeLabel() {
  if (mode == "auto") return "AUTO";
  if (mode == "manual") return "MANUAL";
  return nullptr;
}

const char* sourceLabel() {
  if (spSource == "dashboard") return "DASH";
  if (spSource == "potentiometer") return "KNOB";
  if (spSource == "default") return "BOOT";
  return nullptr;
}

void drawChip(TFT_eSPI& g, int x, int y, const char* text, uint16_t color, bool filled) {
  int w = g.textWidth(text, 1) + 10;
  if (filled) g.fillRoundRect(x, y, w, 12, 6, color);
  else        g.drawRoundRect(x, y, w, 12, 6, color);
  g.setTextDatum(MC_DATUM);
  g.setTextColor(filled ? C_BG : color, filled ? color : C_HEADER);
  g.drawString(text, x + w / 2, y + 6, 1);
}

void drawHeader(TFT_eSPI& g, bool stale, unsigned long now) {
  g.fillRect(0, 0, 240, 16, C_HEADER);
  g.setTextDatum(ML_DATUM);
  g.setTextColor(C_TEXT, C_HEADER);
  g.drawString("BIOREACTOR", 5, 8, 1);

  const char* m = modeLabel();
  const char* src = sourceLabel();
  if (m) drawChip(g, 76, 2, m, m[0] == 'M' ? C_WARN : C_OK, m[0] == 'M');
  if (src) drawChip(g, m ? 126 : 76, 2, src, C_MUTED, false);

  String status;
  uint16_t col;
  if (!everRx) {
    status = "WAITING";
    col = C_MUTED;
  } else if (stale) {
    unsigned long age = (now - lastRx) / 1000;
    status = age > 999 ? String("NO DATA") : "NO DATA " + String(age) + "s";
    col = C_BAD;
  } else {
    status = "LIVE";
    col = C_OK;
  }
  g.setTextDatum(MR_DATUM);
  g.setTextColor(col, C_HEADER);
  g.drawString(status, 235, 8, 1);
  g.fillCircle(235 - g.textWidth(status, 1) - 7, 8, 3, col);
}

void drawCard(TFT_eSPI& g, int x, const char* label, const char* unit, uint16_t accent,
              float v, int dec, float sp, int spDec, float tol, bool stale) {
  const int y = 20, w = 76, h = 66;
  g.fillRoundRect(x, y, w, h, 6, C_CARD);
  g.fillRect(x + 8, y, w - 16, 3, accent);  // accent strip, like the dashboard cards

  g.setTextDatum(TL_DATUM);
  g.setTextColor(accent, C_CARD);
  g.drawString(label, x + 7, y + 8, 1);
  g.setTextDatum(TR_DATUM);
  g.setTextColor(C_MUTED, C_CARD);
  g.drawString(unit, x + w - 7, y + 8, 1);
  if (strcmp(unit, "C") == 0) {  // the built-in font has no degree sign: draw one
    g.drawCircle(x + w - 7 - g.textWidth(unit, 1) - 3, y + 9, 1, C_MUTED);
  }

  String text = "--";
  uint16_t col = C_MUTED;
  if (!isnan(v)) {
    text = String(v, dec);
    if (stale)          col = C_MUTED;  // old value: grey, not a judgement
    else if (isnan(sp)) col = C_TEXT;
    else                col = (fabsf(v - sp) <= tol) ? C_OK : C_WARN;
  }
  g.setTextDatum(MC_DATUM);
  g.setTextColor(col, C_CARD);
  g.drawString(text, x + w / 2, y + 35, 4);

  String spText = isnan(sp) ? String("SP --") : "SP " + String(sp, spDec);
  g.setTextColor(C_MUTED, C_CARD);
  g.drawString(spText, x + w / 2, y + 57, 1);
}

void drawPill(TFT_eSPI& g, int x, const char* label, bool on, uint16_t onColor, bool stale) {
  const int y = 90, w = 55, h = 18;
  bool lit = on && !stale;
  uint16_t fill = lit ? onColor : C_PILL_OFF;
  g.fillRoundRect(x, y, w, h, h / 2, fill);
  g.setTextDatum(MC_DATUM);
  g.setTextColor(lit ? C_BG : C_MUTED, fill);
  g.drawString(label, x + w / 2, y + h / 2 + 1, 2);
}

void drawAlarmBar(TFT_eSPI& g, bool stale, unsigned long now) {
  const int x = 4, y = 112, w = 232, h = 20;
  uint8_t n = 0;
  for (uint8_t i = 0; i < ALARM_COUNT; ++i) if (alarmBits & (1 << i)) ++n;

  if (!everRx) {
    g.fillRoundRect(x, y, w, h, 6, C_CARD);
    g.setTextDatum(MC_DATUM);
    g.setTextColor(C_MUTED, C_CARD);
    g.drawString("Waiting for telemetry", x + w / 2, y + h / 2 + 1, 2);
    return;
  }
  if (n == 0) {
    g.fillRoundRect(x, y, w, h, 6, C_CARD);
    g.fillCircle(x + 12, y + h / 2, 4, stale ? C_MUTED : C_OK);
    g.setTextDatum(ML_DATUM);
    g.setTextColor(stale ? C_MUTED : C_OK, C_CARD);
    g.drawString("ALL OK", x + 22, y + h / 2 + 1, 2);
    return;
  }

  // Several alarms: show one at a time, most serious first.
  uint8_t pick = (now / ALARM_CYCLE_MS) % n, seen = 0, idx = 0;
  for (uint8_t i = 0; i < ALARM_COUNT; ++i) {
    if (!(alarmBits & (1 << i))) continue;
    if (seen++ == pick) { idx = i; break; }
  }
  uint16_t fill = stale ? C_PILL_OFF : C_BAD;
  g.fillRoundRect(x, y, w, h, 6, fill);
  g.setTextDatum(ML_DATUM);
  g.setTextColor(C_TEXT, fill);
  g.drawString(String("! ") + ALARM_TEXT[idx], x + 8, y + h / 2 + 1, 2);
  if (n > 1) {
    g.setTextDatum(MR_DATUM);
    g.drawString(String(pick + 1) + "/" + String(n), x + w - 8, y + h / 2 + 1, 2);
  }
}

void render() {
  unsigned long now = millis();
  // Without the off-screen frame a full redraw flickers, so redraw less often.
  unsigned long every = haveFrame ? REDRAW_MS : 1000;
  if (!dirty && now - lastDraw < every) return;
  dirty = false;
  lastDraw = now;

  bool stale = !everRx || (now - lastRx) > STALE_MS;
  TFT_eSPI& g = haveFrame ? static_cast<TFT_eSPI&>(frame) : tft;
  g.setTextPadding(0);
  g.fillScreen(C_BG);
  drawHeader(g, stale, now);
  drawCard(g, 4,   "TEMP", "C",   C_TEMP, temperature, 1, spTemp, 1, TOL_TEMP_C, stale);
  drawCard(g, 82,  "pH",   "",    C_PH,   ph,          2, spPh,   1, TOL_PH,     stale);
  drawCard(g, 160, "RPM",  "",    C_RPM,  rpm,         0, spRpm,  0, TOL_RPM,    stale);
  drawPill(g, 4,   "HEAT", heater,  C_TEMP, stale);
  drawPill(g, 63,  "ACID", acid,    C_ACID, stale);
  drawPill(g, 122, "BASE", alkali,  C_BASE, stale);
  drawPill(g, 181, "STIR", stirrer, C_RPM,  stale);
  drawAlarmBar(g, stale, now);
  if (haveFrame) frame.pushSprite(0, 0);
}

// ---------------------------------------------------------------- setup/loop
void setup() {
  Serial.begin(115200);

  // Passive UART taps (listen only). A telemetry line is up to ~600 bytes, so
  // give the telemetry tap room while a frame is being pushed.
  Serial1.setRxBufferSize(TAP_LINE_MAX);
  Serial1.begin(BAUD, SERIAL_8N1, RX_TELEMETRY, TX_TELEMETRY);
  Serial2.begin(BAUD, SERIAL_8N1, RX_COMMANDS, TX_COMMANDS);
  lineTelemetry.reserve(TAP_LINE_MAX);
  lineCommands.reserve(256);

  tft.init();
  tft.setRotation(1);  // landscape 240 x 135
  tft.fillScreen(C_BG);

  frame.setColorDepth(16);
  haveFrame = frame.createSprite(240, 135) != nullptr;
  if (!haveFrame) {  // not enough RAM: 8-bit frame (32 KB), close enough colours
    frame.setColorDepth(8);
    haveFrame = frame.createSprite(240, 135) != nullptr;
  }

  Serial.printf("TTGO T-Display offline monitor ready (%s).\n",
                haveFrame ? "off-screen frame" : "direct drawing");
  render();
}

void loop() {
  pump(Serial1, lineTelemetry, true);
  pump(Serial2, lineCommands, false);
  render();
  delay(5);
}
