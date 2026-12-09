// ph.h: pH module (Matt), copied from the plan doc's Code checklist tab
// ("Final pH control code to be merged", 7 Dec) for the merged nano_controller.
// Changes for integration: two '*' signs in voltsToPh() that the doc's
// formatting had removed are restored. Review fixes (7 Dec, Copilot on #16/#17):
// - a dose ends when its integrated volume reaches TARGET_DOSE_ML (the ramp no
//   longer short-changes it), with MAX_DOSE_MS as a time cutoff;
// - the total-ml cap is also checked during a dose, which stops at the cap;
// - volume is integrated over the whole elapsed interval at the duty that was
//   actually running (LEDC keeps pumping while the loop stalls);
// - manual mode: asking for both pumps stores 0 for both, so the ack is honest.
// 9 Dec (bench tests): acid 100 % measured (95 ml); VOL20_ML dose correction from
// the 20-dose volume check; MIX_MS = 120 s as tested by Matt.
#pragma once
#include <Arduino.h>
#include <math.h>
#include <esp_arduino_version.h>
#if ESP_ARDUINO_VERSION_MAJOR < 3
#error "Use the esp32 by Espressif Systems board package, version 3.x (board: Arduino Nano ESP32)."
#endif

/*
 * pH module for the Arduino Nano ESP32 (Arduino-ESP32 core 3.x).
 * SEN0161 pH probe + acid and alkali peristaltic pumps (MOSFET gates).
 * Owns no UART, JSON, display or telemetry. No delay() anywhere.
 *
 * Define PH_INTEGRATED before including this file to omit the standalone
 * setup()/loop() bench at the bottom. The shared controller then:
 *   setup():  Ph::begin();
 *   loop():   Ph::update();            // call every pass, it times itself
 *   commands: Ph::setSetpointPh(v)     // range-checked, returns false if rejected
 *             Ph::setManual(bool)      // mode "manual" -> true, "auto" -> false
 *             Ph::setManualDuty(acidFrac, baseFrac)   // 0..1, manual mode only
 *
 * Pins (same as nano_controller): A1 = probe signal (max 2.6 V),
 * D4 = acid pump gate, D5 = alkali pump gate.
 *
 * Telemetry for the shared controller (read these variables):
 *   Ph::phLatest        latest pH reading (NAN if probe fault)
 *   Ph::probeOk         false -> report alarm "ph_probe_fault", pH stats as null
 *   Ph::sampleSequence  increments once per new reading: aggregate pH
 *                       min/mean/max ONLY when probeOk is true
 *   Ph::phAverage()     mean of the last 1 s, used for dosing
 *   Ph::acidPwm/basePwm applied 0..255; report /255.0 as acid_pwm/base_pwm
 *   Ph::activeSetpointPh, Ph::doseLimitReached (alarm "ph_dose_limit")
 *   Ph::dispensedMl[0]=acid, [1]=alkali (estimate from the pump tests)
 *
 * 9 Dec bench values (Matt): acid 100 % flow, VOL20_ML dose correction, MIX_MS.
 */
namespace PhConfig {
constexpr uint8_t PH_PIN = A1;
constexpr uint8_t ACID_PIN = D4;
constexpr uint8_t ALKALI_PIN = D5;
constexpr uint8_t ADC_BITS = 12;
constexpr uint32_t PUMP_PWM_HZ = 1000;   // MUST match the frequency used in the pump tests
constexpr uint8_t PUMP_PWM_BITS = 8;     // duty counts 0..255
// ---- Probe calibration (buffer test: pH 4 = 1.26 V, pH 7 = 1.86 V, pH 10 = 2.60 V)
// Response bends at pH 7, so two straight segments. pH 3 is extrapolated.
constexpr float PH7_VOLTS = 1.86f;
constexpr float PH_LOW_SLOPE = 5.000f,  PH_LOW_OFFSET = -2.300f;   // V <= 1.86
constexpr float PH_HIGH_SLOPE = 4.054f, PH_HIGH_OFFSET = -0.541f;  // V >  1.86
constexpr float PROBE_MV_MIN = 500.0f;   // below: probe unplugged
constexpr float PROBE_MV_MAX = 3000.0f;  // above: something is wrong
constexpr uint8_t ADC_READS = 16;        // per sample, trimmed mean
constexpr uint8_t ADC_TRIM = 4;          // drop 4 lowest + 4 highest
constexpr uint32_t SAMPLE_MS = 100;      // 10 Hz pH samples
constexpr uint8_t PH_AVG_N = 10;         // dosing uses the mean of the last 1 s
// ---- Set point limits (spec: pH 3-7, default 5)
constexpr float MIN_SETPOINT_PH = 3.0f;
constexpr float MAX_SETPOINT_PH = 7.0f;
constexpr float INITIAL_SETPOINT_PH = 5.0f;
// ---- Pump test results: measured ml in 120 s (pH tab, Pump tests, 7 Dec).
// Row 0 = acid pump (A, D4), row 1 = alkali pump (B, D5): confirm tube -> bottle.
// Columns = 25 %, 50 %, 75 %, 100 % power.
constexpr uint8_t TEST_PWM[4] = {64, 128, 191, 255};
constexpr float ML_PER_120S[2][4] = {
  {3.0f, 60.0f, 85.0f, 95.0f},    // acid: 100 % measured 9 Dec (95 ml); 25 % barely turns
  {0.0f, 67.0f, 102.0f, 106.0f}   // alkali: 25 % does not turn
};
// ---- Volume check (9 Dec): ml collected from 20 x 0.5 ml doses, per pump.
// Scales the table above for short doses (start-up losses). 10.0 = no correction.
constexpr float VOL20_ML[2] = {6.7f, 9.6f};         // 9 Dec: pump A (acid) 6.7 ml, pump B (alkali) 9.6 ml
// ---- Dosing (auto mode)
constexpr uint8_t PUMP_DUTY_INDEX[2] = {1, 1};     // 50 % (~0.5 ml/s acid, ~0.56 ml/s alkali); 25 % barely turns
constexpr float TARGET_DOSE_ML[2] = {0.5f, 0.5f};  // ml per dose, per pump (as tested 9 Dec)
constexpr uint32_t MIN_DOSE_MS = 200;              // expected dose time is clamped to this range
constexpr uint32_t MAX_DOSE_MS = 5000;             // hard cutoff: a dose never runs longer
constexpr float DEADBAND_PH = 0.1f;
constexpr uint32_t MIX_MS = 120000;                // 9 Dec: 120 s wait after a dose held pH in Matt's test
constexpr uint8_t MAX_DOSES_PER_MIN = 4;
constexpr float MAX_TOTAL_ML = 50.0f;              // auto dosing stops per pump at this total
constexpr uint8_t PUMP_RAMP_STEP = 5;              // counts per 10 ms (gears strip on a sudden start)
constexpr uint32_t PUMP_TICK_US = 10000;
}
namespace Ph {
enum DoseState : uint8_t { DOSE_IDLE, DOSE_ACID, DOSE_BASE, DOSE_MIX };
float mlPerSecond(uint8_t pump, uint8_t pwm);
float readProbeMv();
float voltsToPh(float v);
void samplePh();
float phAverage();
bool setSetpointPh(float value);
void setManual(bool manual);
void setManualDuty(float acidFrac, float baseFrac);
void begin();
void update();
// ---- exposed state
float phLatest = NAN;
float activeSetpointPh = PhConfig::INITIAL_SETPOINT_PH;
bool probeOk = false;
uint32_t sampleSequence = 0;
DoseState doseState = DOSE_IDLE;
bool manualMode = false;
bool doseLimitReached = false;
uint8_t acidPwm = 0, basePwm = 0;         // applied after the ramp, 0..255
float dispensedMl[2] = {0.0f, 0.0f};      // estimated totals: [0] acid, [1] alkali
// ---- internal state
uint8_t acidTarget = 0, baseTarget = 0;
uint8_t manualAcid = 0, manualBase = 0;
uint32_t doseMs[2] = {1000, 1000};        // expected dose time (info only; dose ends on volume)
float doseStartMl[2] = {0.0f, 0.0f};      // dispensedMl when the current dose started
uint32_t doseStateStart = 0;
uint32_t lastSampleMs = 0;
uint32_t nextPumpUs = 0;
uint32_t lastPumpTickUs = 0;
uint32_t doseTimes[PhConfig::MAX_DOSES_PER_MIN];
uint8_t doseCount = 0, doseHead = 0;
float phBuf[PhConfig::PH_AVG_N];
uint8_t phBufN = 0, phBufI = 0;
// Pump test table -> ml per second at a given PWM count (0 ml at 0).
float mlPerSecond(uint8_t pump, uint8_t pwm) {
  using namespace PhConfig;
  if (pwm == 0) return 0.0f;
  float p0 = 0.0f, v0 = 0.0f;
  for (uint8_t i = 0; i < 4; ++i) {
    const float p1 = TEST_PWM[i], v1 = ML_PER_120S[pump][i];
    if (pwm <= p1) return (v0 + (v1 - v0) * (pwm - p0) / (p1 - p0)) / 120.0f * (VOL20_ML[pump] / 10.0f);
    p0 = p1;
    v0 = v1;
  }
  return ML_PER_120S[pump][3] / 120.0f * (VOL20_ML[pump] / 10.0f);
}
// Trimmed mean of ADC_READS reads: heater and motor PWM add noise.
float readProbeMv() {
  using namespace PhConfig;
  static_assert(2 * ADC_TRIM < ADC_READS, "ADC_TRIM too large");
  uint32_t v[ADC_READS];
  for (uint8_t i = 0; i < ADC_READS; ++i) v[i] = analogReadMilliVolts(PH_PIN);
  for (uint8_t i = 1; i < ADC_READS; ++i) {  // insertion sort
    const uint32_t x = v[i];
    int8_t j = i - 1;
    while (j >= 0 && v[j] > x) { v[j + 1] = v[j]; --j; }
    v[j + 1] = x;
  }
  uint32_t s = 0;
  for (uint8_t i = ADC_TRIM; i < ADC_READS - ADC_TRIM; ++i) s += v[i];
  return s / (float)(ADC_READS - 2 * ADC_TRIM);
}
float voltsToPh(float v) {
  using namespace PhConfig;
  return (v <= PH7_VOLTS) ? PH_LOW_SLOPE * v + PH_LOW_OFFSET : PH_HIGH_SLOPE * v + PH_HIGH_OFFSET;
}
void samplePh() {
  using namespace PhConfig;
  const float mv = readProbeMv();
  probeOk = isfinite(mv) && mv >= PROBE_MV_MIN && mv <= PROBE_MV_MAX;
  ++sampleSequence;
  if (!probeOk) {
    phLatest = NAN;
    phBufN = phBufI = 0;   // refill 1 s of good readings before dosing again
    return;
  }
  phLatest = voltsToPh(mv / 1000.0f);
  phBuf[phBufI] = phLatest;
  phBufI = (phBufI + 1) % PH_AVG_N;
  if (phBufN < PH_AVG_N) ++phBufN;
}
float phAverage() {
  if (phBufN == 0) return NAN;
  float s = 0.0f;
  for (uint8_t i = 0; i < phBufN; ++i) s += phBuf[i];
  return s / phBufN;
}
// Called by the shared controller for real-time set point changes.
bool setSetpointPh(float value) {
  if (!isfinite(value) || value < PhConfig::MIN_SETPOINT_PH ||
      value > PhConfig::MAX_SETPOINT_PH) return false;
  activeSetpointPh = value;
  return true;
}
// Every actuator starts from off when the mode changes.
void setManual(bool manual) {
  if (manual == manualMode) return;
  manualMode = manual;
  manualAcid = manualBase = 0;
  acidTarget = baseTarget = 0;
  doseState = DOSE_IDLE;
}
// Manual mode only. If both are requested at once, both are refused.
void setManualDuty(float acidFrac, float baseFrac) {
  if (!manualMode) return;
  manualAcid = (uint8_t)lroundf(constrain(acidFrac, 0.0f, 1.0f) * 255.0f);
  manualBase = (uint8_t)lroundf(constrain(baseFrac, 0.0f, 1.0f) * 255.0f);
  if (manualAcid > 0 && manualBase > 0) manualAcid = manualBase = 0;  // never both at once
}
bool dosingAllowed(uint32_t now) {
  if (doseCount < PhConfig::MAX_DOSES_PER_MIN) return true;
  return (uint32_t)(now - doseTimes[doseHead]) >= 60000UL;  // oldest dose over 60 s ago
}
void recordDose(uint32_t now) {
  doseTimes[doseHead] = now;
  doseHead = (doseHead + 1) % PhConfig::MAX_DOSES_PER_MIN;
  if (doseCount < PhConfig::MAX_DOSES_PER_MIN) ++doseCount;
}
void setDoseState(DoseState s) {
  doseState = s;
  doseStateStart = millis();
  if (s == DOSE_ACID) doseStartMl[0] = dispensedMl[0];
  if (s == DOSE_BASE) doseStartMl[1] = dispensedMl[1];
}

// A dose ends when its integrated volume reaches the target, at the total cap,
// or at the MAX_DOSE_MS cutoff, whichever comes first.
void checkDose(uint8_t pump, uint32_t now) {
  using namespace PhConfig;
  if (dispensedMl[pump] >= MAX_TOTAL_ML) {   // cap reached mid-dose: stop now
    doseLimitReached = true;
    setDoseState(DOSE_MIX);
    return;
  }
  if (dispensedMl[pump] - doseStartMl[pump] >= TARGET_DOSE_ML[pump] ||
      (uint32_t)(now - doseStateStart) >= MAX_DOSE_MS) setDoseState(DOSE_MIX);
}
void updateDosing() {
  using namespace PhConfig;
  const uint32_t now = millis();
  if (manualMode) {
    doseState = DOSE_IDLE;
    const bool both = manualAcid > 0 && manualBase > 0;
    acidTarget = both ? 0 : manualAcid;
    baseTarget = both ? 0 : manualBase;
    return;
  }
  // A probe fault during a dose cuts the pump at once.
  if (!probeOk && (doseState == DOSE_ACID || doseState == DOSE_BASE)) setDoseState(DOSE_IDLE);
  switch (doseState) {
    case DOSE_IDLE: {
      if (!probeOk || phBufN < PH_AVG_N || !dosingAllowed(now)) break;
      const float ph = phAverage();
      if (ph > activeSetpointPh + DEADBAND_PH) {          // too alkaline: add acid
        if (dispensedMl[0] >= MAX_TOTAL_ML) { doseLimitReached = true; break; }
        doseLimitReached = false;
        recordDose(now);
        setDoseState(DOSE_ACID);
      } else if (ph < activeSetpointPh - DEADBAND_PH) {   // too acidic: add alkali
        if (dispensedMl[1] >= MAX_TOTAL_ML) { doseLimitReached = true; break; }
        doseLimitReached = false;
        recordDose(now);
        setDoseState(DOSE_BASE);
      } else {
        doseLimitReached = false;
      }
      break;
    }
    case DOSE_ACID:
      checkDose(0, now);
      break;
    case DOSE_BASE:
      checkDose(1, now);
      break;
    case DOSE_MIX:
      if ((uint32_t)(now - doseStateStart) >= MIX_MS) setDoseState(DOSE_IDLE);
      break;
  }
  acidTarget = (doseState == DOSE_ACID) ? TEST_PWM[PUMP_DUTY_INDEX[0]] : 0;
  baseTarget = (doseState == DOSE_BASE) ? TEST_PWM[PUMP_DUTY_INDEX[1]] : 0;
}
// Every 10 ms: ramp pumps up towards target (down is immediate) and
// integrate the estimated volume from the pump test table.
void updatePumps() {
  using namespace PhConfig;
  const uint32_t now = micros();
  if ((int32_t)(now - nextPumpUs) < 0) return;
  nextPumpUs = now + PUMP_TICK_US;
  const float dtS = (uint32_t)(now - lastPumpTickUs) / 1e6f;
  lastPumpTickUs = now;
  // Volume first, over the whole interval, at the duty that was running
  // during it (LEDC keeps the pump going even if the loop stalled).
  dispensedMl[0] += mlPerSecond(0, acidPwm) * dtS;
  dispensedMl[1] += mlPerSecond(1, basePwm) * dtS;
  acidPwm = (acidTarget > acidPwm) ? min<int>(acidPwm + PUMP_RAMP_STEP, acidTarget) : acidTarget;
  basePwm = (baseTarget > basePwm) ? min<int>(basePwm + PUMP_RAMP_STEP, baseTarget) : baseTarget;
  ledcWrite(ACID_PIN, acidPwm);
  ledcWrite(ALKALI_PIN, basePwm);
}
void begin() {
  using namespace PhConfig;
  analogReadResolution(ADC_BITS);
  analogSetPinAttenuation(PH_PIN, ADC_11db);
  pinMode(ACID_PIN, OUTPUT);
  pinMode(ALKALI_PIN, OUTPUT);
  digitalWrite(ACID_PIN, LOW);
  digitalWrite(ALKALI_PIN, LOW);
  ledcAttach(ACID_PIN, PUMP_PWM_HZ, PUMP_PWM_BITS);
  ledcAttach(ALKALI_PIN, PUMP_PWM_HZ, PUMP_PWM_BITS);
  ledcWrite(ACID_PIN, 0);
  ledcWrite(ALKALI_PIN, 0);
  // Dose time per pump = target ml / (ml per second at the chosen duty).
  for (uint8_t p = 0; p < 2; ++p) {
    const float mlPerS = mlPerSecond(p, TEST_PWM[PUMP_DUTY_INDEX[p]]);
    float ms = (mlPerS > 0.0f) ? 1000.0f * TARGET_DOSE_ML[p] / mlPerS : (float)MIN_DOSE_MS;
    doseMs[p] = (uint32_t)constrain(ms, (float)MIN_DOSE_MS, (float)MAX_DOSE_MS);
  }
  acidTarget = baseTarget = 0;
  acidPwm = basePwm = 0;
  manualMode = false;
  manualAcid = manualBase = 0;
  doseState = DOSE_IDLE;
  doseCount = doseHead = 0;
  phBufN = phBufI = 0;
  phLatest = NAN;
  probeOk = false;
  doseLimitReached = false;
  dispensedMl[0] = dispensedMl[1] = 0.0f;
  doseStartMl[0] = doseStartMl[1] = 0.0f;
  lastSampleMs = millis();
  nextPumpUs = lastPumpTickUs = micros();
}
// Call every pass of loop().
void update() {
  const uint32_t now = millis();
  if ((uint32_t)(now - lastSampleMs) >= PhConfig::SAMPLE_MS) {
    lastSampleMs = now;
    samplePh();
  }
  updateDosing();   // every pass, so a dose ends on time
  updatePumps();    // internally every 10 ms
}
}  // namespace Ph
// USB-only bench driver, omitted when integrated.
#ifndef PH_INTEGRATED
namespace PhBench {
uint32_t lastReportMs = 0;
void printNumber(float value, uint8_t digits) {
  if (isfinite(value)) Serial.print(value, digits);
  else Serial.print(F("null"));
}
}
void setup() {
  Serial.begin(115200);
  Ph::begin();
}
void loop() {
  Ph::update();
  const uint32_t now = millis();
  if ((uint32_t)(now - PhBench::lastReportMs) >= 1000) {
    PhBench::lastReportMs = now;
    const char *names[] = {"idle", "acid", "base", "mix"};
    Serial.print(F("{\"type\":\"ph_bench\",\"ph\":")); PhBench::printNumber(Ph::phLatest, 2);
    Serial.print(F(",\"ph_avg\":")); PhBench::printNumber(Ph::phAverage(), 2);
    Serial.print(F(",\"setpoint_pH\":")); PhBench::printNumber(Ph::activeSetpointPh, 2);
    Serial.print(F(",\"state\":\"")); Serial.print(names[Ph::doseState]);
    Serial.print(F("\",\"acid_pwm\":")); Serial.print(Ph::acidPwm);
    Serial.print(F(",\"base_pwm\":")); Serial.print(Ph::basePwm);
    Serial.print(F(",\"acid_ml\":")); PhBench::printNumber(Ph::dispensedMl[0], 2);
    Serial.print(F(",\"base_ml\":")); PhBench::printNumber(Ph::dispensedMl[1], 2);
    Serial.print(F(",\"dose_limit\":")); Serial.print(Ph::doseLimitReached ? F("true") : F("false"));
    Serial.print(F(",\"probe_ok\":")); Serial.print(Ph::probeOk ? F("true") : F("false"));
    Serial.println(F("}"));
  }
}
#endif
