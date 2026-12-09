#include <Arduino.h>
#include <math.h>
#if !defined(ARDUINO_NANO_ESP32)
#error "Select Arduino Nano ESP32 in the Arduino IDE."
#endif
#include <esp_arduino_version.h>
#if ESP_ARDUINO_VERSION_MAJOR < 3
#error "Use the Arduino Nano ESP32 board from the esp32 by Espressif Systems package, version 3.x."
#endif

/*
 * Heating module for the Arduino Nano ESP32 (ESP32-S3, Arduino-ESP32 core 3.x).
 * The Heating namespace owns no UART, display, JSON parsing or telemetry.
 * The standalone wrapper at the bottom prints diagnostic JSON over USB only.
 * Define HEATING_INTEGRATED before this file to omit the standalone setup/loop.
 * The shared controller then calls Heating::begin() and Heating::updateHeating().
 *
 * Shared pin map: A0 thermistor divider, A2 set-point potentiometer,
 * D3 heater MOSFET gate. Pin constants refer to the Nano header labels.
 *
 * Changes vs. previous version:
 *  1. Two-point calibration of the NTC (fits Beta + reference R from two
 *     thermometer readings) instead of a fixed offset. A wrong Beta makes the
 *     error grow the further you get from 25 C; a constant offset cannot fix it.
 *  2. Bang-bang control replaced by PID (derivative on measurement, conditional
 *     integration). Power is reduced BEFORE the set-point is reached, so the
 *     heat stored in the heater/vessel does not carry the temperature past it.
 *  3. (2026-12-02) Spike rejection: each reading is a trimmed mean of the ADC
 *     samples, and the control loop uses the median of the last 3 readings, so
 *     a single glitch (seen on the bench: 29.4 -> 28.2 C for one reading) no
 *     longer kicks the D term to 0 or full power.
 *     KI raised 4x so the integral makes up heat loss within minutes; KD halved
 *     and the slope window doubled to 10 s so ADC noise moves the output less.
 *  4. (2026-12-02, after the heater reached full power) Feedforward: holding
 *     35 C needed ~0.3 duty, and the integral had to rebuild that from 0 after
 *     every overshoot (35 -> 36.0 -> 34.45 C). FF_PER_C * (setpoint - AMBIENT_C)
 *     now supplies the holding power directly; the integral only trims the
 *     residual, so it may go negative. KD 2 -> 6 brakes the approach earlier;
 *     KI 0.006 -> 0.003 because it no longer has to carry the holding power.
 *  5. (2026-12-02, PR #9 review) The integral uses the measured time since the
 *     last update and the slope uses per-sample timestamps, so a delayed loop
 *     (WiFi/MQTT in nano_controller) no longer distorts I and D.
 *     BENCH_USE_POT selects the A2 knob in the standalone sketch (default off).
 *  6. (2026-12-07, heating_final) Overshoot fix: the bath went to 35.9 C after
 *     the heater cut out at 35 C. Data at 35.6 C showed the integral driving
 *     itself to -0.18 to cancel the feedforward, i.e. only ~0.13 duty is
 *     needed to hold 35 C, not 0.3. Changes:
 *       - FF_PER_C 0.022 -> 0.010 (less power on the final approach);
 *       - predictive cut-off: if temperature + slope * LOOKAHEAD_S reaches the
 *         set-point, the heater is switched off early and the stored heat
 *         coasts the bath up to the target;
 *       - hard off above set-point 0.3 -> 0.15 C;
 *       - integral band 1.0 -> 0.5 C and no upward integration while the
 *         temperature is still rising, so I does not wind up on the approach.
 */
namespace HeatingConfig {
constexpr uint8_t HEATER_PIN = D3;
constexpr uint8_t NTC_PIN = A0;
constexpr uint8_t POT_PIN = A2;

// Keep the pictured 3V3 supply for BOTH the thermistor divider and potentiometer.
constexpr float DIVIDER_SUPPLY_V = 3.3f; // replace with the measured rail voltage
constexpr uint8_t ADC_BITS = 12;
constexpr uint16_t ADC_MAX = (1U << ADC_BITS) - 1U;
constexpr float R_FIXED_OHM = 10000.0f; // replace with the measured value of the fixed resistor
constexpr float R25_OHM = 10000.0f;
constexpr float BETA_K = 4220.0f; // datasheet fallback, used only if USE_TWO_POINT_CAL is false

// ---- Two-point calibration --------------------------------------------------
// Procedure (NTC and reference thermometer side by side in stirred water):
//   1. Heater off, water near the LOW end (~25 C). Wait until both readings are
//      stable for a minute. Write down the thermometer value and the
//      "ntc_resistance_ohm" from the serial JSON -> CAL_LOW_C / CAL_LOW_OHM.
//   2. Same at the HIGH end (~35-38 C)              -> CAL_HIGH_C / CAL_HIGH_OHM.
//   3. Set USE_TWO_POINT_CAL = true, upload again.
// Beta is then fitted from your own sensor, and TEMP_OFFSET_C should stay 0.
// Fitted 2026-12-09 from the two points below: Beta ~= 3762 K, R(25 C) ~= 9.39 kOhm.
// Each resistance is the mean of 11 consecutive 1 s readings at steady state.
// (Previous fit 2026-11-30: 24.6 C / 9363 Ohm, 30.7 C / 7300 Ohm, Beta ~= 3691 K.)
constexpr bool USE_TWO_POINT_CAL = true;
constexpr float CAL_LOW_C = 25.9f;      // measured: reference thermometer
constexpr float CAL_LOW_OHM = 9040.0f;  // measured: ntc_resistance_ohm at the same moment
constexpr float CAL_HIGH_C = 35.1f;     // measured: reference thermometer
constexpr float CAL_HIGH_OHM = 6210.0f; // measured: ntc_resistance_ohm at the same moment
constexpr float TEMP_OFFSET_C = 0.0f; // keep 0 after two-point calibration

// false: 3V3 -> fixed R -> A0 -> NTC -> GND (previous bench drawing).
// true:  3V3 -> NTC -> A0 -> fixed R -> GND (nano_controller assumption).
// Check: warm the NTC with your fingers. ntc_resistance_ohm must DECREASE.
// If it increases, this flag is wrong.
constexpr bool NTC_AT_TOP = false;

constexpr float MIN_SETPOINT_C = 25.0f;
constexpr float MAX_SETPOINT_C = 35.0f;
constexpr float INITIAL_SETPOINT_C = 35.0f;
constexpr uint8_t MAX_PWM = 153;     // 153/255 = 0.60
constexpr float MAX_DUTY = MAX_PWM / 255.0f;
constexpr uint32_t PWM_HZ = 1000;
constexpr uint32_t CONTROL_PERIOD_MS = 250;
constexpr uint8_t AVERAGE_SAMPLES = 16;
constexpr uint8_t TRIM_SAMPLES = 4;  // drop the 4 lowest and 4 highest of the 16, average the middle 8
constexpr uint8_t MEDIAN_READINGS = 3; // control uses the median of the last 3 readings (0.75 s)
constexpr float SENSOR_RAIL_MARGIN_V = 0.02f;
constexpr float OVER_TEMP_C = 40.0f; // example trip from requirements; still TBC
constexpr float OVER_TEMP_RESET_C = 39.0f;

// ---- PID (output is duty 0..MAX_DUTY) ---------------------------------------
// Starting values for a small water bath; tune on the real rig (see notes).
constexpr float KP_PER_C = 0.15f;      // duty per C of error: full 0.60 at 4 C below
constexpr float KI_PER_C_S = 0.003f;   // duty per (C * s): trims the feedforward error only
constexpr float KD_PER_C_PER_S = 6.0f; // duty per (C/s) of RISING temperature: brakes the approach
// Feedforward: holding power = FF_PER_C * (setpoint - AMBIENT_C).
// Measured 2026-12-02: ~0.3 duty held 35 C in 150 mL with the room/water at ~21 C,
// so 0.3 / (35 - 21) ~= 0.022. Re-estimate if the volume or vessel changes:
// read heater_pwm once the temperature is steady and divide by (setpoint - ambient).
constexpr float AMBIENT_C = 21.0f;
// 2026-12-07: at 35 C the integral settled the total near 0.13 duty -> 0.13/14 ~= 0.010.
constexpr float FF_PER_C = 0.010f;
constexpr float I_MIN = -0.30f;          // integral may now go negative (FF too high)
constexpr float I_MAX = 0.30f;
constexpr float INTEGRAL_BAND_C = 0.5f;  // integrate only within +/-0.5 C of target
constexpr float HARD_OFF_ABOVE_C = 0.15f; // force 0 when this far above target
// Predictive cut-off: heater off when temperature + slope * LOOKAHEAD_S >= set-point.
// The heater and nearby water keep heating the bath for ~1 min after cut-off.
// Raise this if it still overshoots, lower it if it stops short and creeps up slowly.
constexpr float LOOKAHEAD_S = 45.0f;
// Slopes below this (0.1 C/min) count as flat, so sensor noise at steady state
// does not trigger the cut-off or freeze the integral.
constexpr float RISING_SLOPE_C_PER_S = 0.1f / 60.0f;
constexpr uint8_t SLOPE_WINDOW = 40;     // 40 x 250 ms = 10 s window for dT/dt (was 5 s)
constexpr float MAX_DT_S = 2.0f;         // cap on the measured step used for the integral

// Standalone bench only: true = set-point from the A2 knob, false = fixed
// INITIAL_SETPOINT_C. Default false so a floating A2 (no pot fitted) cannot
// move the target. nano_controller ignores this and calls setLocalPotMode().
constexpr bool BENCH_USE_POT = false;
}

namespace Heating {
float readAveragedVoltage(uint8_t pin);
bool readThermistorC(float &outC);
bool setSetpointC(float value);
float readLocalSetpointC();
void setLocalPotMode(bool enabled);
void writeHeater(uint8_t value);
void begin();
void updateHeating();

// Exposed for nano_controller: aggregate valid temperatureC samples there into
// temperature_C.mean/min/max, and report heater_pwm as a JSON number in [0, 1].
// temperatureC is NAN on sensor failure; serialize it as null, not the token NaN.
float temperatureC = NAN;
float activeSetpointC = HeatingConfig::INITIAL_SETPOINT_C;
uint8_t pwmApplied = 0;       // actual 8-bit output: 0..153
float heater_pwm = 0.0f;      // normalized output: 0.0..0.60, NOT percent 0..60
bool sensorFault = true;
bool overTempActive = false;
bool pwmInitFault = false;
bool localPotMode = false;    // standalone bench uses A2; integration may select remote

// Diagnostics available to the shared controller and the USB test wrapper.
float potPercent = NAN; // A2 as a percentage of ADC full scale
float ntcRaw = NAN;
float ntcVoltageV = NAN;
float ntcResistanceOhm = NAN;
bool ntcAdcClipped = false;
const char *sensorFaultReason = "NOT_SAMPLED";
uint32_t sampleSequence = 0; // increments once per new temperature reading

// Thermistor model actually in use (datasheet or two-point fit).
float betaK = HeatingConfig::BETA_K;
float refOhm = HeatingConfig::R25_OHM;
float refK = 298.15f;
bool calibrationApplied = false;

// PID state / diagnostics.
float pidP = 0.0f, pidI = 0.0f, pidD = 0.0f, pidFF = 0.0f;
float slopeCPerS = 0.0f;
float predictedC = NAN;
float tempHistory[HeatingConfig::SLOPE_WINDOW];
uint32_t timeHistoryMs[HeatingConfig::SLOPE_WINDOW]; // when each history sample was taken
uint8_t historyIndex = 0;
uint8_t historyCount = 0;

// Median-of-3 spike filter on the readings. rawTemperatureC is the latest
// unfiltered reading, kept for diagnostics.
float rawTemperatureC = NAN;
float medianBuf[HeatingConfig::MEDIAN_READINGS];
uint8_t medianIndex = 0;
uint8_t medianCount = 0;

float medianFilter(float t) {
  using namespace HeatingConfig;
  medianBuf[medianIndex] = t;
  medianIndex = (medianIndex + 1) % MEDIAN_READINGS;
  if (medianCount < MEDIAN_READINGS) ++medianCount;
  if (medianCount < MEDIAN_READINGS) return t; // not enough history yet
  float a = medianBuf[0], b = medianBuf[1], c = medianBuf[2];
  if (a > b) { const float s = a; a = b; b = s; }
  if (b > c) { const float s = b; b = c; c = s; }
  if (a > b) { const float s = a; a = b; b = s; }
  return b;
}

uint32_t lastControlMs = 0;
bool firstUpdate = true;

void resetPid() {
  pidP = pidI = pidD = pidFF = 0.0f;
  slopeCPerS = 0.0f;
  predictedC = NAN;
  historyIndex = 0;
  historyCount = 0;
}

void applyCalibration() {
  using namespace HeatingConfig;
  betaK = BETA_K;
  refOhm = R25_OHM;
  refK = 298.15f;
  calibrationApplied = false;
  if (!USE_TWO_POINT_CAL) return;
  const float t1 = CAL_LOW_C + 273.15f;
  const float t2 = CAL_HIGH_C + 273.15f;
  if (CAL_LOW_OHM <= 0.0f || CAL_HIGH_OHM <= 0.0f || fabsf(t2 - t1) < 3.0f) return;
  const float beta = logf(CAL_LOW_OHM / CAL_HIGH_OHM) / (1.0f / t1 - 1.0f / t2);
  if (!isfinite(beta) || beta < 2000.0f || beta > 6000.0f) return; // implausible: keep datasheet
  betaK = beta;
  refOhm = CAL_LOW_OHM;
  refK = t1;
  calibrationApplied = true;
}

// Use calibrated millivolts for the divider and raw counts to detect ADC clipping.
// Trimmed mean: sort the samples and drop TRIM_SAMPLES from each end, so a few
// samples disturbed by heater switching noise do not shift the reading.
float readAveragedVoltage(uint8_t pin) {
  using namespace HeatingConfig;
  static_assert(2 * TRIM_SAMPLES < AVERAGE_SAMPLES, "TRIM_SAMPLES too large");
  uint32_t rawSum = 0;
  bool clipped = false;
  uint32_t mv[AVERAGE_SAMPLES];
  for (uint8_t i = 0; i < AVERAGE_SAMPLES; ++i) {
    const uint16_t raw = analogRead(pin);
    rawSum += raw;
    if (raw <= 3 || raw >= ADC_MAX - 3) clipped = true;
    mv[i] = analogReadMilliVolts(pin);
  }
  for (uint8_t i = 1; i < AVERAGE_SAMPLES; ++i) { // insertion sort, 16 values
    const uint32_t v = mv[i];
    int8_t j = i - 1;
    while (j >= 0 && mv[j] > v) { mv[j + 1] = mv[j]; --j; }
    mv[j + 1] = v;
  }
  uint32_t milliVoltsSum = 0;
  for (uint8_t i = TRIM_SAMPLES; i < AVERAGE_SAMPLES - TRIM_SAMPLES; ++i) milliVoltsSum += mv[i];
  const float voltage = milliVoltsSum / (1000.0f * (AVERAGE_SAMPLES - 2 * TRIM_SAMPLES));
  if (pin == HeatingConfig::NTC_PIN) {
    ntcRaw = rawSum / (float)HeatingConfig::AVERAGE_SAMPLES;
    ntcVoltageV = voltage;
    ntcAdcClipped = clipped;
  }
  return voltage;
}

bool readThermistorC(float &outC) {
  const float voltage = readAveragedVoltage(HeatingConfig::NTC_PIN);
  const float supply = HeatingConfig::DIVIDER_SUPPLY_V;
  outC = NAN;
  ntcResistanceOhm = NAN;
  sensorFaultReason = "OK";
  if (!isfinite(voltage) || !isfinite(supply) || supply <= 0.0f ||
      betaK <= 0.0f || refOhm <= 0.0f || HeatingConfig::R_FIXED_OHM <= 0.0f) {
    sensorFaultReason = "CONFIG_OR_ADC_INVALID";
    return false;
  }
  if (voltage <= HeatingConfig::SENSOR_RAIL_MARGIN_V) {
    sensorFaultReason = "ADC_LOW";
    return false;
  }
  if (voltage >= supply - HeatingConfig::SENSOR_RAIL_MARGIN_V) {
    sensorFaultReason = "ADC_HIGH";
    return false;
  }
  // An open NTC can saturate ESP32-S3's ADC below the 3V3 supply rail.
  if (ntcAdcClipped) {
    sensorFaultReason = "ADC_SATURATED";
    return false;
  }
  const float resistance = HeatingConfig::NTC_AT_TOP
    ? HeatingConfig::R_FIXED_OHM * (supply - voltage) / voltage
    : HeatingConfig::R_FIXED_OHM * voltage / (supply - voltage);
  if (!isfinite(resistance) || resistance <= 0.0f) {
    sensorFaultReason = "RESISTANCE_INVALID";
    return false;
  }
  ntcResistanceOhm = resistance;
  const float inverseK = 1.0f / refK + logf(resistance / refOhm) / betaK;
  if (!isfinite(inverseK) || inverseK <= 0.0f) {
    sensorFaultReason = "BETA_CALC_INVALID";
    return false;
  }
  outC = 1.0f / inverseK - 273.15f + HeatingConfig::TEMP_OFFSET_C;
  if (!isfinite(outC)) {
    sensorFaultReason = "TEMPERATURE_INVALID";
    return false;
  }
  return true;
}

// Called by the shared controller after JSON command validation/parsing.
// Invalid commands leave the previous valid target intact. No communications
// timeout resets the target; the controller owns network-loss policy.
bool setSetpointC(float value) {
  if (!isfinite(value) || value < HeatingConfig::MIN_SETPOINT_C ||
      value > HeatingConfig::MAX_SETPOINT_C) return false;
  activeSetpointC = value;
  return true;
}

void setLocalPotMode(bool enabled) {
  localPotMode = enabled;
  if (!enabled) potPercent = NAN;
}

float readLocalSetpointC() {
  // The ADC can reach full scale below 3.3 V. Map its full count range to
  // the requested temperature range so the knob can select both endpoints.
  uint32_t sum = 0;
  for (uint8_t i = 0; i < HeatingConfig::AVERAGE_SAMPLES; ++i) {
    sum += analogRead(HeatingConfig::POT_PIN);
  }
  const float fraction = sum / float(HeatingConfig::AVERAGE_SAMPLES * HeatingConfig::ADC_MAX);
  potPercent = 100.0f * fraction;
  return HeatingConfig::MIN_SETPOINT_C + fraction *
         (HeatingConfig::MAX_SETPOINT_C - HeatingConfig::MIN_SETPOINT_C);
}

void writeHeater(uint8_t value) {
  if (value > HeatingConfig::MAX_PWM) value = HeatingConfig::MAX_PWM;
  if (pwmInitFault) value = 0;
  if (!pwmInitFault && !ledcWrite(HeatingConfig::HEATER_PIN, value)) {
    pwmInitFault = true;
    value = 0;
    ledcDetach(HeatingConfig::HEATER_PIN);
    pinMode(HeatingConfig::HEATER_PIN, OUTPUT);
    digitalWrite(HeatingConfig::HEATER_PIN, LOW);
  }
  pwmApplied = value;
  heater_pwm = value / 255.0f;
}

void begin() {
  pinMode(HeatingConfig::HEATER_PIN, OUTPUT);
  digitalWrite(HeatingConfig::HEATER_PIN, LOW);
  pwmInitFault = false;
  // Arduino-ESP32 core 3.x pin-based LEDC API, as requested by nano_controller.
  pwmInitFault = !ledcAttach(HeatingConfig::HEATER_PIN, HeatingConfig::PWM_HZ, 8);
  analogReadResolution(HeatingConfig::ADC_BITS);
  analogSetPinAttenuation(HeatingConfig::NTC_PIN, ADC_11db);
  analogSetPinAttenuation(HeatingConfig::POT_PIN, ADC_11db);
  applyCalibration();
  temperatureC = NAN;
  rawTemperatureC = NAN;
  medianCount = 0;
  medianIndex = 0;
  potPercent = NAN;
  sensorFault = true;
  overTempActive = false;
  firstUpdate = true;
  sampleSequence = 0;
  sensorFaultReason = "NOT_SAMPLED";
  resetPid();
  writeHeater(0);
}

// Temperature slope over the last SLOPE_WINDOW samples (C/s). A 10 s window
// instead of one step keeps ADC noise out of the D term. Each sample carries
// its own timestamp, so a delayed loop does not inflate the slope.
float updateSlope(float t, uint32_t nowMs) {
  using namespace HeatingConfig;
  float slope = 0.0f;
  if (historyCount > 0) {
    const uint8_t oldestIdx = (historyCount == SLOPE_WINDOW) ? historyIndex : 0;
    const float spanS = (uint32_t)(nowMs - timeHistoryMs[oldestIdx]) / 1000.0f;
    if (spanS > 0.0f) slope = (t - tempHistory[oldestIdx]) / spanS;
  }
  tempHistory[historyIndex] = t;
  timeHistoryMs[historyIndex] = nowMs;
  historyIndex = (historyIndex + 1) % SLOPE_WINDOW;
  if (historyCount < SLOPE_WINDOW) ++historyCount;
  return slope;
}

void updateHeating() {
  using namespace HeatingConfig;
  const uint32_t now = millis();
  if (!firstUpdate && (uint32_t)(now - lastControlMs) < CONTROL_PERIOD_MS) return;
  // Integrate over the time that actually passed (the loop only guarantees a
  // MINIMUM interval). Capped so one long stall cannot dump a big step into I.
  float dtS = firstUpdate ? CONTROL_PERIOD_MS / 1000.0f
                          : (uint32_t)(now - lastControlMs) / 1000.0f;
  if (dtS > MAX_DT_S) dtS = MAX_DT_S;
  firstUpdate = false;
  lastControlMs = now;

  sensorFault = !readThermistorC(rawTemperatureC);
  if (sensorFault) {
    temperatureC = NAN;
    medianCount = 0; // start the filter afresh after a fault
  } else {
    temperatureC = medianFilter(rawTemperatureC);
  }
  ++sampleSequence;
  if (localPotMode) {
    setSetpointC(readLocalSetpointC());
  }

  if (sensorFault || pwmInitFault) {
    resetPid();
    writeHeater(0);
    return;
  }
  if (temperatureC >= OVER_TEMP_C) overTempActive = true;
  else if (temperatureC <= OVER_TEMP_RESET_C) overTempActive = false;
  if (overTempActive) {
    resetPid();
    writeHeater(0);
    return;
  }

  const float error = activeSetpointC - temperatureC; // >0: too cold
  slopeCPerS = updateSlope(temperatureC, now);

  pidFF = constrain(FF_PER_C * (activeSetpointC - AMBIENT_C), 0.0f, MAX_DUTY);
  pidP = KP_PER_C * error;
  // Derivative on measurement: a rising temperature reduces power before the
  // target is reached, which is what stops the overshoot caused by stored heat.
  pidD = -KD_PER_C_PER_S * slopeCPerS;

  // Conditional integration (anti-windup): only near the target, and not while
  // the output is already saturated in the same direction.
  const float unclamped = pidFF + pidP + pidI + pidD;
  const bool saturatedHigh = unclamped >= MAX_DUTY && error > 0.0f;
  const bool saturatedLow = unclamped <= 0.0f && error < 0.0f;
  // Do not integrate upward while still rising: the stored heat will close the gap.
  const bool risingToTarget = error > 0.0f && slopeCPerS > RISING_SLOPE_C_PER_S;
  if (fabsf(error) <= INTEGRAL_BAND_C && !saturatedHigh && !saturatedLow && !risingToTarget) {
    pidI += KI_PER_C_S * error * dtS;
  }
  pidI = constrain(pidI, I_MIN, I_MAX);

  float duty = pidFF + pidP + pidI + pidD;
  if (temperatureC >= activeSetpointC + HARD_OFF_ABOVE_C) duty = 0.0f;
  // Predictive cut-off: only while rising, so it never blocks recovery from below.
  predictedC = temperatureC + fmaxf(slopeCPerS, 0.0f) * LOOKAHEAD_S;
  if (slopeCPerS > RISING_SLOPE_C_PER_S && predictedC >= activeSetpointC) duty = 0.0f;
  duty = constrain(duty, 0.0f, MAX_DUTY);
  writeHeater((uint8_t)lroundf(duty * 255.0f));
}
} // namespace Heating

// USB-only bench driver. This belongs to the standalone test sketch, not to the
// heating module merged into nano_controller. No UART command parser is used.
#ifndef HEATING_INTEGRATED
namespace HeatingBench {
void printNumber(float value, uint8_t digits);
void recordSample();
void report();
uint32_t lastSequence = 0;
uint32_t lastReportMs = 0;
uint16_t validSamples = 0;
uint16_t faultSamples = 0;
float sumC = 0.0f;
float minC = 0.0f;
float maxC = 0.0f;

void printNumber(float value, uint8_t digits) {
  if (isfinite(value)) Serial.print(value, digits);
  else Serial.print(F("null"));
}

void recordSample() {
  if (Heating::sampleSequence == lastSequence) return;
  lastSequence = Heating::sampleSequence;
  if (Heating::sensorFault || !isfinite(Heating::temperatureC)) {
    ++faultSamples;
    return;
  }
  const float t = Heating::temperatureC;
  if (validSamples == 0) minC = maxC = t;
  if (t < minC) minC = t;
  if (t > maxC) maxC = t;
  sumC += t;
  ++validSamples;
}

void report() {
  // Heating-only bench JSON. The shared controller owns the final combined
  // temperature/pH/RPM schema, timestamps and MQTT transport.
  Serial.print(F("{\"type\":\"heating_bench\",\"uptime_ms\":"));
  Serial.print(millis());
  Serial.print(F(",\"temperature_C\":{\"mean\":"));
  printNumber(validSamples ? sumC / validSamples : NAN, 2);
  Serial.print(F(",\"min\":")); printNumber(validSamples ? minC : NAN, 2);
  Serial.print(F(",\"max\":")); printNumber(validSamples ? maxC : NAN, 2);
  Serial.print(F("},\"raw_last_C\":")); printNumber(Heating::rawTemperatureC, 2); // before median filter
  Serial.print(F(",\"samples_valid\":")); Serial.print(validSamples);
  Serial.print(F(",\"samples_fault\":")); Serial.print(faultSamples);
  Serial.print(F(",\"setpoint_C\":")); printNumber(Heating::activeSetpointC, 2);
  Serial.print(F(",\"pot_percent\":")); printNumber(Heating::potPercent, 1);
  Serial.print(F(",\"heater_pwm\":")); printNumber(Heating::heater_pwm, 3);
  Serial.print(F(",\"pid\":{\"ff\":")); printNumber(Heating::pidFF, 3);
  Serial.print(F(",\"p\":")); printNumber(Heating::pidP, 3);
  Serial.print(F(",\"i\":")); printNumber(Heating::pidI, 3);
  Serial.print(F(",\"d\":")); printNumber(Heating::pidD, 3);
  Serial.print(F(",\"slope_C_per_min\":")); printNumber(Heating::slopeCPerS * 60.0f, 2);
  Serial.print(F(",\"predicted_C\":")); printNumber(Heating::predictedC, 2);
  Serial.print(F("},\"sensor_fault\":")); Serial.print(Heating::sensorFault ? F("true") : F("false"));
  Serial.print(F(",\"over_temperature\":")); Serial.print(Heating::overTempActive ? F("true") : F("false"));
  Serial.print(F(",\"pwm_fault\":")); Serial.print(Heating::pwmInitFault ? F("true") : F("false"));
  Serial.print(F(",\"sensor_fault_reason\":\"")); Serial.print(Heating::sensorFaultReason);
  Serial.print(F("\",\"ntc_raw\":")); printNumber(Heating::ntcRaw, 1);
  Serial.print(F(",\"ntc_voltage_V\":")); printNumber(Heating::ntcVoltageV, 3);
  Serial.print(F(",\"ntc_resistance_ohm\":")); printNumber(Heating::ntcResistanceOhm, 0);
  Serial.print(F(",\"beta_K\":")); printNumber(Heating::betaK, 0);
  Serial.print(F(",\"calibrated\":")); Serial.print(Heating::calibrationApplied ? F("true") : F("false"));
  Serial.print(F(",\"mode\":\"")); Serial.print(Heating::localPotMode ? F("LOCAL") : F("REMOTE"));
  Serial.println(F("\"}"));
  validSamples = faultSamples = 0;
  sumC = 0.0f;
}
} // namespace HeatingBench

void setup() {
  Heating::begin();
  Heating::setLocalPotMode(HeatingConfig::BENCH_USE_POT);
  Serial.begin(115200);
}

void loop() {
  Heating::updateHeating();
  HeatingBench::recordSample();
  const uint32_t now = millis();
  if ((uint32_t)(now - HeatingBench::lastReportMs) >= 1000) {
    HeatingBench::lastReportMs = now;
    HeatingBench::report();
  }
}
#endif
