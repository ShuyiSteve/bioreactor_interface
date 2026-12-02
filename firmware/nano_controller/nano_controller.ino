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
 *   pH       (Matt's dosing logic from the plan doc): dose / mix state machine,
 *            +-0.1 pH dead band, ramped pump PWM, doses per minute capped,
 *            probe sanity check. Two-segment calibration from 18 Nov.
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
 *   Type R + Enter to reset a stall alarm.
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

// ---------------------------------------------------------------- identity
const char* DEVICE_ID = "bio1";  // matches MQTT_DEVICE_ID on the server

// ---------------------------------------------------------------- pin map
// Board labels (D2, A1, ...) work with either pin-numbering setting.
// A0 thermistor and D3 heater are owned by heating.h. A2 (potentiometer) is
// not fitted yet, so it is not read.
const uint8_t PIN_PH_ADC = A1;       // pH probe board signal (max 2.6 V)
const uint8_t PIN_HALL = D2;         // Hall sensor, 3.3 V max at the pin
const uint8_t PIN_PUMP_ACID = D4;    // acid pump MOSFET gate
const uint8_t PIN_PUMP_ALKALI = D5;  // alkali pump MOSFET gate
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

float setpointPh = 5.0f;
float setpointRpm = 1000.0f;
const float DEFAULT_TEMP_C = 30.0f;
String mode = "auto";         // "auto" | "manual"
String spSource = "default";  // "default" | "dashboard"

// pH dosing state (declared here, before any function, so the Arduino IDE's
// generated prototypes can see the type).
enum DoseState { DOSE_IDLE, DOSE_ACID, DOSE_BASE, DOSE_MIX };
DoseState doseState = DOSE_IDLE;

// ================================================================ stirring
// From firmware/stirring/stirring_pi (Lily, Yiwen).
const float PULSES_PER_REV = 70.0f;  // confirmed with the tachometer
// TODO (Lily): put your tuned gains here. These are the bench sketch's
// starting values, in PWM counts (0..1023) per RPM.
float stirKp = 0.5f;
float stirKi = 0.2f;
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

// ================================================================ pH
// Calibration from the 18 Nov buffer test (pH 4 = 1.26 V, pH 7 = 1.86 V,
// pH 10 = 2.60 V). The response bends at pH 7, so two straight segments.
const float PH7_VOLTS = 1.86f;
const float PH_LOW_SLOPE = 5.000f, PH_LOW_OFFSET = -2.300f;    // V <= 1.86
const float PH_HIGH_SLOPE = 4.054f, PH_HIGH_OFFSET = -0.541f;  // V > 1.86
const float PROBE_MV_MIN = 500.0f;   // below: probe unplugged (pH 3 = 1060 mV)
const float PROBE_MV_MAX = 3000.0f;  // above: something is wrong (pH 10 = 2600 mV)

// Dosing (Matt). PLACEHOLDERS until the pump tests are in the pH tab:
//   DOSE_MS and PUMP_DUTY from the Pump tests table (mL/s at each duty),
//   MIX_MS from the probe settling time after a dose.
const float PH_DEADBAND = 0.1f;
const unsigned long DOSE_MS = 1000;
const unsigned long MIX_MS = 15000;
const int MAX_DOSES_PER_MIN = 4;
const int PUMP_DUTY = 128;       // 0..255 in auto (50%)
const int PUMP_RAMP_STEP = 5;    // counts per 10 ms: 0 to 128 in ~0.26 s
const int PUMP_PWM_FREQ = 1000;  // same as the pump test
const int PUMP_PWM_BITS = 8;
const int PH_AVG_N = 10;         // dosing decisions use the mean of the last 1 s

unsigned long doseStateStart = 0;
unsigned long doseTimes[MAX_DOSES_PER_MIN];
int doseCount = 0, doseHead = 0;

float phBuf[PH_AVG_N];
int phBufN = 0, phBufI = 0;
float phLatest = NAN;
bool probeOk = false;

int acidTarget = 0, baseTarget = 0;    // requested 0..255
int acidPwm = 0, basePwm = 0;          // applied after the ramp
int manualAcid = 0, manualBase = 0;    // requested in manual mode

float voltsToPh(float v) {
  return (v <= PH7_VOLTS) ? PH_LOW_SLOPE * v + PH_LOW_OFFSET : PH_HIGH_SLOPE * v + PH_HIGH_OFFSET;
}

void samplePh() {
  float mv = analogReadMilliVolts(PIN_PH_ADC);
  probeOk = (mv >= PROBE_MV_MIN && mv <= PROBE_MV_MAX);
  phLatest = voltsToPh(mv / 1000.0f);
  if (!probeOk) {
    phBufN = phBufI = 0;
    return;
  }
  phBuf[phBufI] = phLatest;
  phBufI = (phBufI + 1) % PH_AVG_N;
  if (phBufN < PH_AVG_N) phBufN++;
}

float phAverage() {
  if (phBufN == 0) return NAN;
  float s = 0;
  for (int i = 0; i < phBufN; i++) s += phBuf[i];
  return s / phBufN;
}

bool dosingAllowed(unsigned long now) {
  if (doseCount < MAX_DOSES_PER_MIN) return true;
  return (now - doseTimes[doseHead]) >= 60000UL;  // oldest dose over 60 s ago
}

void recordDose(unsigned long now) {
  doseTimes[doseHead] = now;
  doseHead = (doseHead + 1) % MAX_DOSES_PER_MIN;
  if (doseCount < MAX_DOSES_PER_MIN) doseCount++;
}

void setDoseState(DoseState s) {
  doseState = s;
  doseStateStart = millis();
}

void updateDosing() {
  unsigned long now = millis();
  if (mode != "auto") {
    doseState = DOSE_IDLE;
    acidTarget = manualAcid;
    baseTarget = manualBase;
    return;
  }
  switch (doseState) {
    case DOSE_IDLE: {
      float ph = phAverage();
      if (probeOk && phBufN == PH_AVG_N && dosingAllowed(now)) {
        if (ph > setpointPh + PH_DEADBAND) {         // too alkaline: add acid
          recordDose(now);
          setDoseState(DOSE_ACID);
        } else if (ph < setpointPh - PH_DEADBAND) {  // too acidic: add alkali
          recordDose(now);
          setDoseState(DOSE_BASE);
        }
      }
      break;
    }
    case DOSE_ACID:
    case DOSE_BASE:
      if (now - doseStateStart >= DOSE_MS) setDoseState(DOSE_MIX);
      break;
    case DOSE_MIX:
      if (now - doseStateStart >= MIX_MS) setDoseState(DOSE_IDLE);
      break;
  }
  acidTarget = (doseState == DOSE_ACID) ? PUMP_DUTY : 0;
  baseTarget = (doseState == DOSE_BASE) ? PUMP_DUTY : 0;
}

// Called every 10 ms with the stirring loop: ramps each pump towards its
// target (gears strip on a sudden start). Never runs both pumps at once in auto.
unsigned long nextPumpUs = 0;
void updatePumps() {
  unsigned long now = micros();
  if ((long)(now - nextPumpUs) < 0) return;
  nextPumpUs = now + STIR_SAMPLE_US;
  acidPwm = (acidTarget > acidPwm) ? min(acidPwm + PUMP_RAMP_STEP, acidTarget) : acidTarget;
  basePwm = (baseTarget > basePwm) ? min(basePwm + PUMP_RAMP_STEP, baseTarget) : baseTarget;
  ledcWrite(PIN_PUMP_ACID, acidPwm);
  ledcWrite(PIN_PUMP_ALKALI, basePwm);
}

// ================================================================ telemetry
unsigned long windowStart = 0;
int sampleCount = 0, tempCount = 0;
float tempSum = 0, tempMin = 1e9f, tempMax = -1e9f;
float phSum = 0, phMin = 1e9f, phMax = -1e9f;
float rpmSum = 0, rpmMin = 1e9f, rpmMax = -1e9f;
float heaterSum = 0, motorSum = 0, acidSum = 0, baseSum = 0;
unsigned long seq = 0;
unsigned long lastSample = 0;

void resetWindow(unsigned long startMs) {
  windowStart = startMs;
  sampleCount = tempCount = 0;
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
  phSum += phLatest;
  phMin = min(phMin, phLatest);
  phMax = max(phMax, phLatest);
  rpmSum += measuredRpm;
  rpmMin = min(rpmMin, measuredRpm);
  rpmMax = max(rpmMax, measuredRpm);
  heaterSum += Heating::heater_pwm;
  motorSum += motorPwm / (float)STIR_PWM_MAX;
  acidSum += acidPwm / 255.0f;
  baseSum += basePwm / 255.0f;
  sampleCount++;
}

void addAlarms(JsonArray a) {
  if (Heating::sensorFault) a.add("temp_sensor_fault");
  if (Heating::overTempActive) a.add("over_temp");
  if (Heating::pwmInitFault) a.add("heater_pwm_fault");
  if (stallAlarm) a.add("stall");
  if (!probeOk) a.add("ph_probe_fault");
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
  setStat(doc["pH"].to<JsonObject>(), phSum, phMin, phMax, sampleCount);
  setStat(doc["rpm"].to<JsonObject>(), rpmSum, rpmMin, rpmMax, sampleCount);

  JsonObject act = doc["actuators_avg"].to<JsonObject>();
  act["heater_pwm"] = heaterSum / n;
  act["motor_pwm"] = motorSum / n;
  act["acid_pwm"] = acidSum / n;
  act["base_pwm"] = baseSum / n;

  JsonObject sp = doc["setpoints"].to<JsonObject>();
  sp["temperature_C"] = Heating::activeSetpointC;
  sp["pH"] = setpointPh;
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
  ap["pH"] = setpointPh;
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
  ap["acid_pwm"] = manualAcid / 255.0f;
  ap["base_pwm"] = manualBase / 255.0f;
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
  manualAcid = manualBase = 0;
  doseState = DOSE_IDLE;
  stirIntegral = 0.0f;
}

void applyCommand(const JsonDocument& cmd) {
  const char* id = cmd["id"] | "";
  String type = cmd["type"] | "";
  JsonObjectConst p = cmd["payload"].as<JsonObjectConst>();

  if (type == "setpoints") {
    // Check everything first; apply all or nothing (README).
    bool ok = true;
    float t = Heating::activeSetpointC, ph = setpointPh, r = setpointRpm;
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
      Heating::setSetpointC(t);
      setpointPh = ph;
      if (r != setpointRpm || stallAlarm) resetStall();  // a new RPM set point clears a stall
      setpointRpm = r;
      enterMode(m);
      spSource = "dashboard";
    }
    sendSetpointAck(id, ok);
    Serial.printf("# cmd setpoints %.1f C / pH %.2f / %.0f RPM / %s (ok=%d)\n",
                  Heating::activeSetpointC, setpointPh, setpointRpm, mode.c_str(), ok);
  } else if (type == "control") {
    // Direct actuator control is only accepted in manual mode.
    bool ok = (mode == "manual");
    if (ok) {
      if (p["heater_pwm"].is<float>()) Heating::manualDuty = constrain(p["heater_pwm"].as<float>(), 0.0f, HeatingConfig::MAX_DUTY);
      if (p["motor_pwm"].is<float>()) manualMotorTarget = (int)(constrain(p["motor_pwm"].as<float>(), 0.0f, 1.0f) * STIR_PWM_MAX);
      if (p["acid_pwm"].is<float>()) manualAcid = (int)(constrain(p["acid_pwm"].as<float>(), 0.0f, 1.0f) * 255);
      if (p["base_pwm"].is<float>()) manualBase = (int)(constrain(p["base_pwm"].as<float>(), 0.0f, 1.0f) * 255);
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

void readUsb() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'R' || c == 'r') {
      resetStall();
      Serial.println("# stall alarm reset");
    }
  }
}

void printStatus() {
  const char* doseNames[] = {"idle", "acid", "base", "mix"};
  Serial.printf("T %.2f C (sp %.1f, heater %.2f%s%s) | pH %.2f (sp %.2f, %s%s) | RPM %.0f (sp %.0f, pwm %d%s) | %s\n",
                Heating::temperatureC, Heating::activeSetpointC, Heating::heater_pwm,
                Heating::sensorFault ? ", SENSOR FAULT" : "", Heating::overTempActive ? ", OVER TEMP" : "",
                phAverage(), setpointPh, doseNames[doseState], probeOk ? "" : ", PROBE FAULT",
                measuredRpm, setpointRpm, motorPwm, stallAlarm ? ", STALL" : "", mode.c_str());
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
  ledcAttach(PIN_PUMP_ACID, PUMP_PWM_FREQ, PUMP_PWM_BITS);
  ledcAttach(PIN_PUMP_ALKALI, PUMP_PWM_FREQ, PUMP_PWM_BITS);
  ledcWrite(PIN_PUMP_ACID, 0);
  ledcWrite(PIN_PUMP_ALKALI, 0);

  analogSetPinAttenuation(PIN_PH_ADC, ADC_11db);
  pinMode(PIN_HALL, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(PIN_HALL), hallISR, RISING);

  unsigned long us = micros();
  prevStirUs = us;
  nextStirUs = us + STIR_SAMPLE_US;
  nextPumpUs = us;
  stallRefUs = us;
  resetWindow(millis());
  Serial.println("Nano ESP32 bioreactor controller booted.");
}

void loop() {
  readCommands();
  readUsb();

  Heating::updateHeating();  // runs every 250 ms on its own timer
  updateStirring();          // every 10 ms
  updatePumps();             // every 10 ms

  unsigned long now = millis();
  if (now - lastSample >= SAMPLE_MS) {
    lastSample = now;
    samplePh();
    updateDosing();
    accumulate();
  }
  if (now - windowStart >= WINDOW_MS) {
    sendTelemetry(now);
    printStatus();
    resetWindow(now);
  }
}
