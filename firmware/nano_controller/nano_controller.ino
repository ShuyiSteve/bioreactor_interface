/*
 * Bioreactor: Arduino Nano ESP32 (ESP32-S3) controller
 * =====================================================
 * Sits next to the hardware: reads sensors, drives actuators and runs the local
 * control loops. It does NOT connect to Wi-Fi: it exchanges line-delimited JSON
 * with the DevKitC bridge over UART.
 *
 * Merged 2 Dec from the subsystem bench sketches:
 *   Heating  (heating.h, from firmware/heating/heating.ino, Yuhan/Rayyan):
 *            two-point calibrated thermistor, PID on the heater, hard 60% cap
 *            (MAX_PWM 153), over-temperature trip at 40 C, sensor-fault cut-out.
 *   Stirring (from firmware/stirring/stirring_pi, Lily/Yiwen): Hall sensor at
 *            70 pulses/rev, PI on RPM every 10 ms, PWM ramp limit, stall alarm.
 *   pH       (ph.h: Matt's module from the plan doc, 7 Dec, with the dosing
 *            from the 9 Dec pH dosing test, sketch_dec9a.ino): 0.5 ml doses
 *            at 50 % duty with 500 ms soft ramps (flat time corrected by the
 *            9 Dec volume check), +-0.1 pH dead band, 120 s mixing wait
 *            after each dose, 50 ml cap per pump, trimmed-mean
 *            probe reads with a sanity check, two-segment calibration
 *            (pH 4 / 7 / 10 = 1.26 / 1.86 / 2.60 V).
 *
 * Telemetry (every 1 s) and commands follow the agreed JSON in README.md:
 *   { device, seq, window{start,end,seconds,samples},
 *     temperature_C/pH/rpm -> {mean,min,max},
 *     actuators_avg -> {heater_pwm, motor_pwm, acid_pwm, base_pwm} (0..1),
 *     setpoints -> {temperature_C, pH, rpm}, mode, sp_source, alarms[] }
 *   Commands carry an id. Setpoints are range-checked (25-35 C, pH 3-7,
 *   500-1500 RPM, mode auto/manual); if any value is out of range none are
 *   applied. The Nano replies {id, ok, applied}.
 *
 * Alarms (strings in "alarms"): temp_sensor_fault, over_temp, heater_pwm_fault,
 *   stall, ph_probe_fault.
 *
 * Wiring to the DevKitC (UART, crossed, common GND):
 *   Nano TX1 (D1) -> DevKitC RX2, Nano RX0 (D0) <- DevKitC TX2.
 *   Our DevKitC is a WROVER board (GPIO16/17 are used by its PSRAM), so the
 *   bridge uses GPIO4 (RX2) and GPIO25 (TX2): see firmware/devkit_bridge.
 *
 * USB serial (115200): one status line per second for bench testing.
 *   Bench commands (one per line): R reset stall, S<rpm> RPM set point
 *   (500-1500) in auto mode, M<pct> manual stirrer PWM 0-100 %, A auto mode,
 *   P<cmd> pH bench commands from the dosing test (P alone lists them).
 *
 * Required: board package "esp32 by Espressif Systems" 3.x (board: Arduino
 * Nano ESP32), library ArduinoJson (Benoit Blanchon) 7.x.
 */

#include <Arduino.h>
#include <ArduinoJson.h>
#include <esp_arduino_version.h>
#if ESP_ARDUINO_VERSION_MAJOR < 3
#error "Use the esp32 by Espressif Systems board package, version 3.x (board: Arduino Nano ESP32)."
#endif

#define HEATING_INTEGRATED
#include "heating.h"  // Heating:: (A0 thermistor, D3 heater)
#include "ph.h"       // Ph:: (A1 probe, D4 acid pump, D5 alkali pump)

// ---------------------------------------------------------------- identity
const char* DEVICE_ID = "bio1";  // matches MQTT_DEVICE_ID on the server

// ---------------------------------------------------------------- pin map
// Board labels (D2, A1, ...) work with either pin-numbering setting.
// A0 thermistor and D3 heater are owned by heating.h; A1 probe and the D4/D5
// pumps by ph.h. A2 (potentiometer) is read here; see the potentiometer section.
const uint8_t PIN_HALL = D2;         // Hall sensor, 3.3 V max at the pin
const uint8_t PIN_STIRRER = D6;      // stirring motor MOSFET gate

// ---------------------------------------------------------------- timing
const unsigned long UART_BAUD = 115200;
const unsigned long STIR_SAMPLE_US = 10000;  // stirring PI every 10 ms
const unsigned long SAMPLE_MS = 100;         // telemetry and pH samples at 10 Hz
const unsigned long WINDOW_MS = 1000;        // 1 s telemetry window

// ---------------------------------------------------------------- set points
const float TEMP_MIN = 25.0f, TEMP_MAX = 35.0f;
const float PH_MIN = 3.0f, PH_MAX = 7.0f;
const float RPM_MIN = 500.0f, RPM_MAX = 1500.0f;

float setpointRpm = 1000.0f;
const float DEFAULT_TEMP_C = 30.0f;
String mode = "auto";         // "auto" | "manual"
String spSource = "default";  // "default" | "dashboard" | "potentiometer"

// Potentiometer on A2 (wiper; ends on 3V3 and GND) sets the TEMPERATURE set
// point, 25-35 C. Rule: the last one moved wins. Turning the knob by
// POT_TAKEOVER_C takes over the temperature set point; the next dashboard
// command with a temperature takes it back. With no network no dashboard
// command can arrive, so the knob stays in charge while offline.
const bool POT_FITTED = true;        // false: A2 ignored (e.g. pot unplugged)
const float POT_TAKEOVER_C = 0.5f;   // knob movement that takes over
const float POT_STEP_C = 0.1f;       // set point resolution while the knob is in charge
const unsigned long POT_MS = 200;    // read the knob every 200 ms
bool potInCharge = false;
float potRefC = NAN;                 // knob position when control last changed hands
float potLastAppliedC = NAN;
unsigned long lastPotMs = 0;
float readPotC();                    // defined in the potentiometer section
float lastDashTempC = NAN;           // last temperature the dashboard sent
float potNowC = NAN;                 // live knob reading (for the status line)

// ================================================================ stirring
// From firmware/stirring/stirring_pi (Lily, Yiwen).
const float PULSES_PER_REV = 70.0f;  // confirmed with the tachometer
// Tuned by Lily on the rig (7 Dec), in PWM counts (0..1023) per RPM.
float stirKp = 0.6f;
float stirKi = 2.5f;
const int STIR_PWM_BITS = 10;
const int STIR_PWM_MAX = 1023;
const int STIR_PWM_FREQ = 7800;
const int RAMP_MAX_STEP = 5;                 // PWM counts per 10 ms (0 to full in ~2 s)
const unsigned long STOPPED_US = 100000;     // no pulse for 100 ms -> 0 RPM
const unsigned long DEBOUNCE_US = (unsigned long)(6e7 / 2000.0 / PULSES_PER_REV);
const int STALL_PWM_MIN = 150;               // stall check only above this PWM
const unsigned long STALL_TIMEOUT_US = 500000;

volatile unsigned long pulseT = 0;
volatile unsigned long prevPulseT = 0;
volatile unsigned long periodAvg = 0;
unsigned long lastPulseSeen = 0;
unsigned long stallRefUs = 0;
unsigned long prevStirUs = 0;
unsigned long nextStirUs = 0;
float measuredRpm = 0.0f;
float stirIntegral = 0.0f;
int motorPwm = 0;           // applied, 0..1023
int manualMotorTarget = 0;  // requested in manual mode, 0..1023
bool stallAlarm = false;

void IRAM_ATTR hallISR() {
  unsigned long now = micros();
  unsigned long interval = now - prevPulseT;
  if (interval > DEBOUNCE_US) {
    pulseT = now;
    prevPulseT = now;
    if (periodAvg == 0 || interval > STOPPED_US) periodAvg = interval;
    else periodAvg = periodAvg - (periodAvg >> 2) + (interval >> 2);
  }
}

void resetStall() {
  stallAlarm = false;
  stirIntegral = 0.0f;
  stallRefUs = micros();
}

void updateStirring() {
  unsigned long now = micros();
  if ((long)(now - nextStirUs) < 0) return;
  float dt = (now - prevStirUs) * 1e-6f;
  prevStirUs = now;
  nextStirUs = now + STIR_SAMPLE_US;

  noInterrupts();
  unsigned long lastPulse = pulseT;
  unsigned long period = periodAvg;
  interrupts();

  now = micros();
  measuredRpm = (now - lastPulse > STOPPED_US || period == 0)
                    ? 0.0f
                    : 6e7f / ((float)period * PULSES_PER_REV);

  int target;
  if (stallAlarm) {
    motorPwm = 0;  // stop at once on a stall
    stirIntegral = 0.0f;
    ledcWrite(PIN_STIRRER, 0);
    return;
  } else if (mode != "auto") {
    target = manualMotorTarget;  // manual: requested duty, still ramp-limited
    stirIntegral = 0.0f;
  } else if (setpointRpm <= 0) {
    target = 0;
    stirIntegral = 0.0f;
  } else {
    float error = setpointRpm - measuredRpm;
    float p = stirKp * error;
    float candI = stirIntegral + error * dt;
    float candOut = p + stirKi * candI;
    int candTarget = constrain((int)candOut, 0, STIR_PWM_MAX);
    int candLimited = constrain(candTarget, motorPwm - RAMP_MAX_STEP, motorPwm + RAMP_MAX_STEP);
    // Anti-windup: hold the integral while saturated or ramp-limited in the
    // direction the error is pushing.
    bool heldBySat = (candOut > STIR_PWM_MAX && error > 0) || (candOut < 0 && error < 0);
    bool heldByRamp = (candLimited != candTarget) && ((candTarget > candLimited) == (error > 0));
    if (!heldBySat && !heldByRamp) stirIntegral = candI;
    target = constrain((int)(p + stirKi * stirIntegral), 0, STIR_PWM_MAX);
  }
  motorPwm = constrain(target, motorPwm - RAMP_MAX_STEP, motorPwm + RAMP_MAX_STEP);

  // Stall: driving above STALL_PWM_MIN with no Hall pulse for 0.5 s.
  if (motorPwm < STALL_PWM_MIN || lastPulse != lastPulseSeen) {
    lastPulseSeen = lastPulse;
    stallRefUs = now;
  } else if ((long)(now - stallRefUs) > (long)STALL_TIMEOUT_US) {
    stallAlarm = true;
    motorPwm = 0;
    stirIntegral = 0.0f;
    Serial.println("# STALL: no Hall pulses while driving. Motor stopped. New RPM set point or R resets.");
  }
  ledcWrite(PIN_STIRRER, motorPwm);
}

// ================================================================ telemetry
unsigned long windowStart = 0;
int sampleCount = 0, tempCount = 0, phCount = 0;
float tempSum = 0, tempMin = 1e9f, tempMax = -1e9f;
float phSum = 0, phMin = 1e9f, phMax = -1e9f;
float rpmSum = 0, rpmMin = 1e9f, rpmMax = -1e9f;
float heaterSum = 0, motorSum = 0, acidSum = 0, baseSum = 0;
unsigned long seq = 0;
unsigned long lastSample = 0;

void resetWindow(unsigned long startMs) {
  windowStart = startMs;
  sampleCount = tempCount = phCount = 0;
  tempSum = phSum = rpmSum = 0.0f;
  tempMin = phMin = rpmMin = 1e9f;
  tempMax = phMax = rpmMax = -1e9f;
  heaterSum = motorSum = acidSum = baseSum = 0.0f;
}

void accumulate() {
  float t = Heating::temperatureC;
  if (!Heating::sensorFault && isfinite(t)) {
    tempSum += t;
    tempMin = min(tempMin, t);
    tempMax = max(tempMax, t);
    tempCount++;
  }
  // Count each new pH reading once (ph.h samples on its own 100 ms timer).
  static uint32_t lastPhSeq = 0;
  bool newPh = (Ph::sampleSequence != lastPhSeq);
  lastPhSeq = Ph::sampleSequence;
  float ph = Ph::phLatest;
  if (newPh && Ph::probeOk && isfinite(ph)) {  // probe fault: pH is null, not junk
    phSum += ph;
    phMin = min(phMin, ph);
    phMax = max(phMax, ph);
    phCount++;
  }
  rpmSum += measuredRpm;
  rpmMin = min(rpmMin, measuredRpm);
  rpmMax = max(rpmMax, measuredRpm);
  heaterSum += Heating::heater_pwm;
  motorSum += motorPwm / (float)STIR_PWM_MAX;
  acidSum += Ph::acidPwm / 255.0f;
  baseSum += Ph::basePwm / 255.0f;
  sampleCount++;
}

void addAlarms(JsonArray a) {
  if (Heating::sensorFault) a.add("temp_sensor_fault");
  if (Heating::overTempActive) a.add("over_temp");
  if (Heating::pwmInitFault) a.add("heater_pwm_fault");
  if (stallAlarm) a.add("stall");
  if (!Ph::probeOk) a.add("ph_probe_fault");
  if (Ph::doseLimitReached) a.add("ph_dose_limit");
}

void setStat(JsonObject o, float sum, float mn, float mx, int n) {
  if (n > 0) {
    o["mean"] = sum / n;
    o["min"] = mn;
    o["max"] = mx;
  } else {  // no valid samples: null, never the token NaN
    o["mean"] = nullptr;
    o["min"] = nullptr;
    o["max"] = nullptr;
  }
}

void sendTelemetry(unsigned long endMs) {
  float n = sampleCount > 0 ? (float)sampleCount : 1.0f;
  JsonDocument doc;
  doc["device"] = DEVICE_ID;
  doc["seq"] = ++seq;

  JsonObject win = doc["window"].to<JsonObject>();
  win["start"] = windowStart;  // ms since Nano boot (DevKitC stamps unix time)
  win["end"] = endMs;
  win["seconds"] = (endMs - windowStart) / 1000.0f;
  win["samples"] = sampleCount;

  setStat(doc["temperature_C"].to<JsonObject>(), tempSum, tempMin, tempMax, tempCount);
  setStat(doc["pH"].to<JsonObject>(), phSum, phMin, phMax, phCount);
  setStat(doc["rpm"].to<JsonObject>(), rpmSum, rpmMin, rpmMax, sampleCount);

  JsonObject act = doc["actuators_avg"].to<JsonObject>();
  act["heater_pwm"] = heaterSum / n;
  act["motor_pwm"] = motorSum / n;
  act["acid_pwm"] = acidSum / n;
  act["base_pwm"] = baseSum / n;

  JsonObject sp = doc["setpoints"].to<JsonObject>();
  sp["temperature_C"] = Heating::activeSetpointC;
  sp["pH"] = Ph::activeSetpointPh;
  sp["rpm"] = setpointRpm;

  doc["mode"] = mode;
  doc["sp_source"] = spSource;
  addAlarms(doc["alarms"].to<JsonArray>());

  serializeJson(doc, Serial1);
  Serial1.print('\n');
}

// ================================================================ commands
void sendSetpointAck(const char* id, bool ok) {
  JsonDocument doc;
  doc["id"] = id;
  doc["ok"] = ok;
  JsonObject ap = doc["applied"].to<JsonObject>();
  ap["temperature_C"] = Heating::activeSetpointC;
  ap["pH"] = Ph::activeSetpointPh;
  ap["rpm"] = setpointRpm;
  serializeJson(doc, Serial1);
  Serial1.print('\n');
}

void sendControlAck(const char* id, bool ok) {
  JsonDocument doc;
  doc["id"] = id;
  doc["ok"] = ok;
  JsonObject ap = doc["applied"].to<JsonObject>();
  ap["heater_pwm"] = Heating::manualDuty;
  ap["motor_pwm"] = manualMotorTarget / (float)STIR_PWM_MAX;
  ap["acid_pwm"] = Ph::manualAcid / 255.0f;
  ap["base_pwm"] = Ph::manualBase / 255.0f;
  serializeJson(doc, Serial1);
  Serial1.print('\n');
}

void enterMode(const String& m) {
  if (m == mode) return;
  mode = m;
  bool manual = (mode == "manual");
  Heating::manualMode = manual;
  // Every actuator starts from off when the mode changes.
  Heating::manualDuty = 0.0f;
  manualMotorTarget = 0;
  Ph::setManual(manual);  // pumps off; back in auto, dosing resumes after one mixing wait
  stirIntegral = 0.0f;
}

void applyCommand(const JsonDocument& cmd) {
  const char* id = cmd["id"] | "";
  String type = cmd["type"] | "";
  JsonObjectConst p = cmd["payload"].as<JsonObjectConst>();

  if (type == "setpoints") {
    // Check everything first; apply all or nothing (README).
    bool ok = true;
    float t = Heating::activeSetpointC, ph = Ph::activeSetpointPh, r = setpointRpm;
    String m = mode;
    if (!p["temperature_C"].isNull()) {
      float v = p["temperature_C"].as<float>();
      if (p["temperature_C"].is<float>() && v >= TEMP_MIN && v <= TEMP_MAX) t = v; else ok = false;
    }
    if (!p["pH"].isNull()) {
      float v = p["pH"].as<float>();
      if (p["pH"].is<float>() && v >= PH_MIN && v <= PH_MAX) ph = v; else ok = false;
    }
    if (!p["rpm"].isNull()) {
      float v = p["rpm"].as<float>();
      if (p["rpm"].is<float>() && v >= RPM_MIN && v <= RPM_MAX) r = v; else ok = false;
    }
    if (!p["mode"].isNull()) {
      String v = p["mode"] | "";
      if (v == "auto" || v == "manual") m = v; else ok = false;
    }
    if (ok) {
      // The server always resends all set points, so while the knob is in
      // charge a temperature only reclaims control if the dashboard CHANGED it
      // (otherwise a pH or RPM change would drag the temperature back).
      // "Changed" means different from the last value the server sent AND from
      // the set point now in use: the ack reports the knob's value and the
      // server stores it, so the server may echo the knob's own value back.
      bool tempGiven = !p["temperature_C"].isNull();
      bool tempChanged = tempGiven &&
                         fabsf(t - Heating::activeSetpointC) > 0.05f &&
                         (!isfinite(lastDashTempC) || fabsf(t - lastDashTempC) > 0.05f);
      if (tempGiven && (!potInCharge || tempChanged)) {
        potInCharge = false;  // dashboard owns the temperature
        Heating::setSetpointC(t);
        if (POT_FITTED) potRefC = readPotC();  // knob must move 0.5 C from HERE to take over
      }
      // Remember what the server will hold after this ack: the dashboard's
      // value, or the knob's while the knob stays in charge.
      if (tempGiven) lastDashTempC = potInCharge ? Heating::activeSetpointC : t;
      Ph::setSetpointPh(ph);  // already range-checked above
      if (r != setpointRpm || stallAlarm) resetStall();  // a new RPM set point clears a stall
      setpointRpm = r;
      enterMode(m);
      spSource = potInCharge ? "potentiometer" : "dashboard";
    }
    sendSetpointAck(id, ok);
    Serial.printf("# cmd setpoints %.1f C / pH %.2f / %.0f RPM / %s (ok=%d)\n",
                  Heating::activeSetpointC, Ph::activeSetpointPh, setpointRpm, mode.c_str(), ok);
  } else if (type == "control") {
    // Direct actuator control is only accepted in manual mode.
    bool ok = (mode == "manual");
    if (ok) {
      if (p["heater_pwm"].is<float>()) Heating::manualDuty = constrain(p["heater_pwm"].as<float>(), 0.0f, HeatingConfig::MAX_DUTY);
      if (p["motor_pwm"].is<float>()) manualMotorTarget = (int)(constrain(p["motor_pwm"].as<float>(), 0.0f, 1.0f) * STIR_PWM_MAX);
      // ph.h refuses both pumps at once in manual mode.
      if (p["acid_pwm"].is<float>() || p["base_pwm"].is<float>()) {
        float acid = p["acid_pwm"].is<float>() ? p["acid_pwm"].as<float>() : Ph::manualAcid / 255.0f;
        float base = p["base_pwm"].is<float>() ? p["base_pwm"].as<float>() : Ph::manualBase / 255.0f;
        Ph::setManualDuty(acid, base);
      }
    }
    sendControlAck(id, ok);
    Serial.printf("# cmd control (ok=%d)\n", ok);
  }
}

String rxLine = "";
void readCommands() {
  while (Serial1.available()) {
    char c = (char)Serial1.read();
    if (c == '\n') {
      if (rxLine.length() > 0) {
        JsonDocument cmd;
        if (!deserializeJson(cmd, rxLine)) applyCommand(cmd);
        rxLine = "";
      }
    } else if (rxLine.length() < 512) {
      rxLine += c;
    }
  }
}

// USB bench commands, one per line (Serial Monitor set to "New Line"):
//   R        reset a stall alarm
//   S<rpm>   RPM set point, 500-1500, and auto mode       e.g. S1500
//   M<pct>   manual mode, stirrer at <pct>% PWM (0-100)   e.g. M100
//            (entering manual mode turns the heater and pumps off)
//   A        back to auto mode
//   P<cmd>   pH bench commands (ph.h), e.g. P x, P a, P v a 20, P k a 9.6,
//            P s5.0, P w60, P h, P r, P ?; P alone lists them
String usbLine = "";
void handleUsbLine(String s) {
  s.trim();
  if (s.length() == 0) return;
  char c = toupper(s[0]);
  String arg = s.substring(1);
  arg.trim();
  float v = arg.toFloat();
  bool numeric = arg.length() > 0 && (isDigit(arg[0]) || arg[0] == '.');

  if (c == 'R' && arg.length() == 0) {
    resetStall();
    Serial.println("# stall alarm reset");
  } else if (c == 'S') {
    if (!numeric || v < RPM_MIN || v > RPM_MAX) {
      Serial.printf("# S refused: RPM must be %.0f-%.0f\n", RPM_MIN, RPM_MAX);
      return;
    }
    resetStall();
    setpointRpm = v;
    enterMode("auto");
    Serial.printf("# usb: RPM set point %.0f, auto mode\n", setpointRpm);
  } else if (c == 'M') {
    if (!numeric || v < 0.0f || v > 100.0f) {
      Serial.println("# M refused: PWM must be 0-100 %");
      return;
    }
    enterMode("manual");
    resetStall();
    manualMotorTarget = (int)lroundf(v / 100.0f * STIR_PWM_MAX);
    Serial.printf("# usb: manual mode, stirrer %.0f %% (pwm %d), heater and pumps off\n", v, manualMotorTarget);
  } else if (c == 'A' && arg.length() == 0) {
    enterMode("auto");
    Serial.println("# usb: auto mode");
  } else if (c == 'P') {
    Ph::benchCommand(arg);
  } else {
    Serial.println("# usb commands: R | S<500-1500> | M<0-100> | A | P<pH command>");
  }
}

void readUsb() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (usbLine.length() > 0) handleUsbLine(usbLine);
      usbLine = "";
    } else if (usbLine.length() < 32) {
      usbLine += c;
    }
  }
}

// ================================================================ potentiometer
float readPotC() {
  // Heating's reader: 16-sample average of A2, mapped onto 25-35 C.
  float c = Heating::readLocalSetpointC();
  return roundf(c / POT_STEP_C) * POT_STEP_C;
}

void updatePot() {
  if (!POT_FITTED) return;
  unsigned long now = millis();
  if (now - lastPotMs < POT_MS) return;
  lastPotMs = now;
  float c = readPotC();
  potNowC = c;
  if (!isfinite(potRefC)) {  // first reading after boot: note it, don't take over
    potRefC = c;
    return;
  }
  if (!potInCharge && fabsf(c - potRefC) >= POT_TAKEOVER_C) {  // knob turned: it takes over
    potInCharge = true;
    spSource = "potentiometer";
    potLastAppliedC = NAN;
    Serial.printf("# potentiometer takes over the temperature set point (%.1f C)\n", c);
  }
  if (potInCharge && (!isfinite(potLastAppliedC) || fabsf(c - potLastAppliedC) >= POT_STEP_C - 0.001f)) {
    if (Heating::setSetpointC(c)) potLastAppliedC = c;
  }
}

void printStatus() {
  Serial.printf("T %.2f C (sp %.1f, heater %.2f%s%s) | pH %.2f (%.3f V, sp %.2f, %s, A %.1f B %.1f ml%s) | RPM %.0f (sp %.0f, pwm %d%s) | %s\n",
                Heating::temperatureC, Heating::activeSetpointC, Heating::heater_pwm,
                Heating::sensorFault ? ", SENSOR FAULT" : "", Heating::overTempActive ? ", OVER TEMP" : "",
                Ph::phAverage(), Ph::probeVolts, Ph::activeSetpointPh, Ph::stateName(),
                Ph::dispensedMl[0], Ph::dispensedMl[1],
                Ph::probeOk ? (Ph::doseLimitReached ? ", DOSE LIMIT" : "") : ", PROBE FAULT",
                measuredRpm, setpointRpm, motorPwm, stallAlarm ? ", STALL" : "", mode.c_str());
  if (POT_FITTED) Serial.printf("  knob %.1f C (%s)\n", potNowC, potInCharge ? "in charge" : "standby");
}

// ================================================================ setup/loop
void setup() {
  Serial.begin(115200);  // USB debug
  // Pins must be explicit: core 3.x defaults ESP32-S3 UART1 to GPIO15/16,
  // which the Nano does not break out.
  Serial1.begin(UART_BAUD, SERIAL_8N1, D0, D1);  // RX = D0, TX = D1

  // Everything off first.
  Heating::begin();  // A0 + D3 heater PWM (1 kHz, 60% cap), heater off
  Heating::setSetpointC(DEFAULT_TEMP_C);

  ledcAttach(PIN_STIRRER, STIR_PWM_FREQ, STIR_PWM_BITS);
  ledcWrite(PIN_STIRRER, 0);
  Ph::begin();  // A1 probe + D4/D5 pump PWM (1 kHz), pumps off

  pinMode(PIN_HALL, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_HALL), hallISR, RISING);

  unsigned long us = micros();
  prevStirUs = us;
  nextStirUs = us + STIR_SAMPLE_US;
  stallRefUs = us;
  resetWindow(millis());
  Serial.println("Nano ESP32 bioreactor controller booted.");
}

void loop() {
  readCommands();
  readUsb();

  Heating::updateHeating();  // runs every 250 ms on its own timer
  updateStirring();          // every 10 ms
  Ph::update();              // samples at 10 Hz, dose ramps every pass, decisions every 1 s

  unsigned long now = millis();
  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    accumulate();
    updatePot();
  }
  if (now - windowStart >= WINDOW_MS) {
    sendTelemetry(now);
    printStatus();
    resetWindow(now);
  }
}
