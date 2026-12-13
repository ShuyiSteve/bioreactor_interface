// ph.h: pH control for the merged nano_controller (final, 12 Dec).
// Probe on A1, pump A = pH 4 (acid) on D4, pump B = pH 10 (alkali) on D5.
//
// Control: wait 120 s after start-up for the probe to settle, then once a second:
// if the 1 s mean pH is outside set point +-0.1, dose acid (too high) or alkali
// (too low), wait 30 s after the pump stops, check again.
// Dose size = error x ML_PER_PH, limited to 0.3..2.0 ml. Acid gets more ml per pH
// than alkali: in the hold test fixed 0.5 ml doses overshot with alkali
// (5.0 -> 5.7) and the acid then barely brought it back.
//
// Used by nano_controller.ino: begin(), update(), setSetpointPh(), setManual(),
// setManualDuty(), benchCommand(), and the telemetry variables below.
#pragma once
#include <Arduino.h>
#include <math.h>
namespace PhConfig {
constexpr uint8_t PH_PIN = A1;
constexpr uint8_t ACID_PIN = D4;
constexpr uint8_t ALKALI_PIN = D5;
// Probe calibration (9 Dec): voltage in pH 4, 7, 10 buffers.
constexpr float V_PH4 = 1.26f, V_PH7 = 1.86f, V_PH10 = 2.60f;
constexpr float PROBE_MV_MIN = 500.0f, PROBE_MV_MAX = 3000.0f;  // outside: probe fault
// Set point (spec: 3-7, default 5)
constexpr float MIN_SETPOINT_PH = 3.0f, MAX_SETPOINT_PH = 7.0f;
constexpr float INITIAL_SETPOINT_PH = 5.0f;
constexpr float DEADBAND_PH = 0.10f;
// Timing
constexpr uint32_t STARTUP_WAIT_MS = 120000;   // before the first correction
constexpr uint32_t DOSE_WAIT_MS = 30000;       // after each dose ends
// Pumps at 50 % duty; flow from the 20-dose volume check (9 Dec).
constexpr uint8_t DOSE_PWM = 128;
constexpr float FLOW_ML_S[2] = {0.335f, 0.536f};   // acid, alkali
constexpr float ML_PER_PH[2] = {2.0f, 0.7f};       // acid, alkali: ml per pH of error
constexpr float MIN_DOSE_ML = 0.3f, MAX_DOSE_ML = 2.0f;
constexpr float MAX_TOTAL_ML = 50.0f;              // per pump
// Manual mode volume: ml pumped in 120 s at 0/25/50/75/100 % duty (9 Dec flow test).
constexpr float MANUAL_ML_120S[2][5] = {{0.0f, 3.0f, 60.0f, 85.0f, 95.0f},
                                        {0.0f, 0.0f, 67.0f, 102.0f, 106.0f}};
}
namespace Ph {
// ---- telemetry
float phLatest = NAN, probeVolts = NAN;
float activeSetpointPh = PhConfig::INITIAL_SETPOINT_PH;
bool probeOk = false, manualMode = false, doseLimitReached = false;
uint32_t sampleSequence = 0;
uint8_t acidPwm = 0, basePwm = 0;          // applied, 0..255
uint8_t manualAcid = 0, manualBase = 0;    // requested in manual mode
float dispensedMl[2] = {0.0f, 0.0f};       // acid, alkali
// ---- internal
bool autoOn = true;
int8_t running = -1;                       // pump dosing: 0 acid, 1 alkali, -1 none
uint32_t doseEnd = 0, waitUntil = 0, lastSampleMs = 0, lastTickMs = 0, lastManualMs = 0;
float phBuf[10];
uint8_t phBufN = 0, phBufI = 0;
void writePumps(uint8_t a, uint8_t b) {
  acidPwm = a;
  basePwm = b;
  ledcWrite(PhConfig::ACID_PIN, a);
  ledcWrite(PhConfig::ALKALI_PIN, b);
}
// Never shortens a wait that is already running (e.g. the 120 s start-up wait).
void extendWait(uint32_t until) {
  if ((int32_t)(until - waitUntil) > 0) waitUntil = until;
}
// Any stop of an active dose (finished, probe fault, P x) starts the mixing wait.
void stopPumps() {
  if (running >= 0) extendWait(millis() + PhConfig::DOSE_WAIT_MS);
  running = -1;
  writePumps(0, 0);
}
// ml per second for pump p at duty 0..255 (linear between the test points).
float manualMlPerS(uint8_t p, uint8_t pwm) {
  const float x = pwm / 255.0f * 4.0f;
  const uint8_t i = x >= 4.0f ? 3 : (uint8_t)x;
  const float f = x - i;
  const float ml = PhConfig::MANUAL_ML_120S[p][i] * (1.0f - f) + PhConfig::MANUAL_ML_120S[p][i + 1] * f;
  return ml / 120.0f;
}
// Manual pumping counts towards the 50 ml cap; a pump at the cap is switched off.
void accountManual(uint32_t now) {
  const float dt = (now - lastManualMs) / 1000.0f;
  lastManualMs = now;
  if (!manualMode) return;
  dispensedMl[0] += manualMlPerS(0, acidPwm) * dt;
  dispensedMl[1] += manualMlPerS(1, basePwm) * dt;
  bool capped = false;
  if (dispensedMl[0] >= PhConfig::MAX_TOTAL_ML && manualAcid) { manualAcid = 0; capped = true; }
  if (dispensedMl[1] >= PhConfig::MAX_TOTAL_ML && manualBase) { manualBase = 0; capped = true; }
  if (capped) { doseLimitReached = true; writePumps(manualAcid, manualBase); }
}
// Mean of 16 reads without the 4 lowest and 4 highest (heater/motor noise).
float readProbeMv() {
  uint32_t v[16];
  for (uint8_t i = 0; i < 16; ++i) v[i] = analogReadMilliVolts(PhConfig::PH_PIN);
  for (uint8_t i = 1; i < 16; ++i)
    for (uint8_t j = i; j > 0 && v[j - 1] > v[j]; --j) { uint32_t t = v[j]; v[j] = v[j - 1]; v[j - 1] = t; }
  uint32_t s = 0;
  for (uint8_t i = 4; i < 12; ++i) s += v[i];
  return s / 8.0f;
}
// Two straight lines through the three buffer points.
float voltsToPh(float v) {
  using namespace PhConfig;
  if (v <= V_PH7) return 4.0f + (v - V_PH4) * 3.0f / (V_PH7 - V_PH4);
  return 7.0f + (v - V_PH7) * 3.0f / (V_PH10 - V_PH7);
}
void samplePh() {
  const float mv = readProbeMv();
  probeVolts = mv / 1000.0f;
  probeOk = mv >= PhConfig::PROBE_MV_MIN && mv <= PhConfig::PROBE_MV_MAX;
  ++sampleSequence;
  if (!probeOk) { phLatest = NAN; phBufN = phBufI = 0; return; }
  phLatest = voltsToPh(probeVolts);
  phBuf[phBufI] = phLatest;
  phBufI = (phBufI + 1) % 10;
  if (phBufN < 10) ++phBufN;
}
float phAverage() {
  if (phBufN == 0) return NAN;
  float s = 0.0f;
  for (uint8_t i = 0; i < phBufN; ++i) s += phBuf[i];
  return s / phBufN;
}
// Once a second in auto mode.
void control(uint32_t now) {
  using namespace PhConfig;
  if (!autoOn || running >= 0 || (int32_t)(now - waitUntil) < 0) return;
  if (!probeOk || phBufN < 10) return;
  const float err = phAverage() - activeSetpointPh;
  if (fabsf(err) <= DEADBAND_PH) { doseLimitReached = false; return; }
  const uint8_t p = err > 0.0f ? 0 : 1;            // too high: acid, too low: alkali
  const float ml = constrain(fabsf(err) * ML_PER_PH[p], MIN_DOSE_ML, MAX_DOSE_ML);
  if (dispensedMl[p] + ml > MAX_TOTAL_ML) { doseLimitReached = true; return; }
  doseLimitReached = false;
  dispensedMl[p] += ml;
  running = p;
  doseEnd = now + (uint32_t)(ml / FLOW_ML_S[p] * 1000.0f);
  if (p == 0) writePumps(DOSE_PWM, 0); else writePumps(0, DOSE_PWM);
  Serial.printf("# pH: %.2f -> dose %s %.2f ml\n", activeSetpointPh + err, p ? "alkali" : "acid", ml);
}
bool setSetpointPh(float v) {
  if (!isfinite(v) || v < PhConfig::MIN_SETPOINT_PH || v > PhConfig::MAX_SETPOINT_PH) return false;
  activeSetpointPh = v;
  return true;
}
// Dashboard manual mode: pumps follow the requested duty; never both at once.
void setManual(bool manual) {
  accountManual(millis());
  manualMode = manual;
  manualAcid = manualBase = 0;
  stopPumps();
  extendWait(millis() + PhConfig::DOSE_WAIT_MS);   // back in auto: let it settle first
}
void setManualDuty(float acidFrac, float baseFrac) {
  if (!manualMode) return;
  accountManual(millis());
  manualAcid = (uint8_t)lroundf(constrain(acidFrac, 0.0f, 1.0f) * 255.0f);
  manualBase = (uint8_t)lroundf(constrain(baseFrac, 0.0f, 1.0f) * 255.0f);
  if (manualAcid && manualBase) manualAcid = manualBase = 0;
  if (dispensedMl[0] >= PhConfig::MAX_TOTAL_ML) manualAcid = 0;
  if (dispensedMl[1] >= PhConfig::MAX_TOTAL_ML) manualBase = 0;
  writePumps(manualAcid, manualBase);
}
const char* stateName() {
  if (manualMode) return "manual";
  if (running == 0) return "acid";
  if (running == 1) return "base";
  if (!autoOn) return "off";
  return (int32_t)(millis() - waitUntil) < 0 ? "wait" : "hold";
}
// USB "P..." commands: s5.0 set point, x stop + auto off, h auto on.
void benchCommand(String c) {
  c.trim();
  c.toLowerCase();
  if (c.startsWith("s")) {
    if (setSetpointPh(c.substring(1).toFloat())) Serial.printf("# pH: set point %.2f\n", activeSetpointPh);
    else Serial.println("# pH: set point must be 3-7");
  } else if (c == "x") {
    autoOn = false;
    accountManual(millis());
    manualAcid = manualBase = 0;
    stopPumps();
    Serial.println("# pH: pumps off, auto off (P h to restart)");
  } else if (c == "h") {
    autoOn = true;
    Serial.println("# pH: auto on");
  } else {
    Serial.println("# pH commands: P s5.0 | P x | P h");
  }
}
void begin() {
  using namespace PhConfig;
  analogReadResolution(12);
  analogSetPinAttenuation(PH_PIN, ADC_11db);
  ledcAttach(ACID_PIN, 1000, 8);
  ledcAttach(ALKALI_PIN, 1000, 8);
  stopPumps();
  waitUntil = millis() + STARTUP_WAIT_MS;
  lastManualMs = millis();
}
// Call every pass of loop().
void update() {
  const uint32_t now = millis();
  if (now - lastSampleMs >= 100) {             // 10 Hz readings
    lastSampleMs = now;
    samplePh();
    if (!probeOk && running >= 0) stopPumps();  // probe fault stops a dose
  }
  accountManual(now);
  if (manualMode) return;
  if (running >= 0 && (int32_t)(now - doseEnd) >= 0) stopPumps();  // starts the 30 s wait
  if (now - lastTickMs >= 1000) { lastTickMs = now; control(now); }
}
}  // namespace Ph
