// ph.h: pH module for the merged nano_controller.
// History: Matt's module from the plan doc (7 Dec, "Final pH control code to be
// merged"), then on 9 Dec the dosing was replaced by the pH dosing test
// (sketch_dec9a.ino, probe on A1): fixed 0.5 ml doses at 50 % duty with 500 ms
// soft ramps, a mixing wait after every dose, a settling test, a volume check
// and its calibration command. Kept from the integrated version: 10 Hz
// trimmed-mean probe reads (no delay()), the probe sanity check, manual mode
// and the telemetry hooks. 9 Dec bench values (Matt, PR #26) carried over:
// acid 100 % flow 95 ml / 120 s, the 20-dose volume check (VOL20_ML) and a
// 120 s mixing wait.
#pragma once
#include <Arduino.h>
#include <math.h>
#include <esp_arduino_version.h>
#if ESP_ARDUINO_VERSION_MAJOR < 3
#error "Use the esp32 by Espressif Systems board package, version 3.x (board: Arduino Nano ESP32)."
#endif

/*
 * pH module for the Arduino Nano ESP32 (Arduino-ESP32 core 3.x).
 * SEN0161 pH probe (red -> VBUS 5 V, black -> GND, blue -> A1; A1 is 3.3 V max,
 * fine up to ~pH 12 with this calibration). Pump A = pH 4 buffer (acid) on D4,
 * pump B = pH 10 buffer (alkali) on D5, each via 1 k -> MOSFET gate with 10 k
 * gate-to-GND so the pumps stay off at boot; +6 V pump supply, common GND.
 * No delay() anywhere. Prints bench notes ("# pH: ...") on USB Serial only.
 *
 * Auto mode ("hold"): once a second, if the 1 s mean pH is outside set point
 * +-0.1, start one 0.5 ml dose of acid (pH too high) or alkali (pH too low),
 * then dose nothing until the mixing wait (120 s, counted from the start of
 * the dose) is over. One dose = 500 ms ramp up to 50 %, a flat part, 500 ms ramp
 * down: the ramps protect the pump gears and together count as ~500 ms at full
 * flow; the flat part makes up the rest. A dose that would take a pump past
 * 50 ml is refused (alarm ph_dose_limit). A probe fault stops a dose at once.
 *
 * Shared controller:
 *   setup():  Ph::begin();
 *   loop():   Ph::update();              // every pass, it times itself
 *   commands: Ph::setSetpointPh(v)       // range-checked, false if rejected
 *             Ph::setManual(bool)        // mode "manual" -> true, "auto" -> false
 *             Ph::setManualDuty(acidFrac, baseFrac)   // 0..1, manual mode only
 *             Ph::benchCommand(text)     // USB "P..." commands, see below
 * Telemetry (read these):
 *   Ph::phLatest        latest pH reading (NAN if probe fault)
 *   Ph::probeOk         false -> alarm "ph_probe_fault", pH stats as null
 *   Ph::sampleSequence  increments once per new reading (10 Hz)
 *   Ph::phAverage()     mean of the last 1 s, used for dosing
 *   Ph::probeVolts      latest probe voltage (for calibration checks)
 *   Ph::acidPwm/basePwm applied 0..255; report /255.0 as acid_pwm/base_pwm
 *   Ph::activeSetpointPh, Ph::doseLimitReached (alarm "ph_dose_limit")
 *   Ph::dispensedMl[0]=acid, [1]=alkali (0.5 ml per dose; manual: pump tests)
 *   Ph::stateName()     short state for the status line
 *
 * Bench commands (text after "P", case-insensitive), as in the test sketch:
 *   a / b        one dose of acid / alkali + settling log (send x first)
 *   v a 20       volume check: 20 back-to-back doses into a measuring cylinder
 *   k a 9.6      measured ml from that volume check -> corrects that pump's dose
 *   s5.0         set point (3-7)          w60   mixing wait in s (1-600)
 *   h            auto dosing on/off       r     reset the ml totals
 *   x            stop the pumps, auto dosing off       ?  status
 */
namespace PhConfig {
constexpr uint8_t PH_PIN = A1;
constexpr uint8_t ACID_PIN = D4;     // pump A, pH 4 buffer
constexpr uint8_t ALKALI_PIN = D5;   // pump B, pH 10 buffer
constexpr uint8_t ADC_BITS = 12;
constexpr uint32_t PUMP_PWM_HZ = 1000;   // same as analogWrite() in the pump tests
constexpr uint8_t PUMP_PWM_BITS = 8;     // duty counts 0..255
// ---- Probe calibration (voltmeter, 9 Dec). The response bends at pH 7, so two
// straight segments through the three buffers. pH 3 is extrapolated.
constexpr float V_PH4 = 1.26f;
constexpr float V_PH7 = 1.86f;
constexpr float V_PH10 = 2.60f;
constexpr float PROBE_MV_MIN = 500.0f;   // below: probe unplugged
constexpr float PROBE_MV_MAX = 3000.0f;  // above: something is wrong
constexpr uint8_t ADC_READS = 16;        // per sample, trimmed mean
constexpr uint8_t ADC_TRIM = 4;          // drop 4 lowest + 4 highest
constexpr uint32_t SAMPLE_MS = 100;      // 10 Hz pH samples
constexpr uint8_t PH_AVG_N = 10;         // dosing uses the mean of the last 1 s
// ---- Set point (spec: pH 3-7, default 5)
constexpr float MIN_SETPOINT_PH = 3.0f;
constexpr float MAX_SETPOINT_PH = 7.0f;
constexpr float INITIAL_SETPOINT_PH = 5.0f;
constexpr float DEADBAND_PH = 0.10f;
// ---- Pumps (7 Dec test, 50 % duty)
constexpr uint8_t DOSE_PWM = 128;                 // 50 % of 255
constexpr float FLOW_ML_S[2] = {0.500f, 0.558f};  // acid, alkali at 50 %
constexpr float DOSE_ML = 0.5f;
constexpr float MAX_TOTAL_ML = 50.0f;             // per pump
constexpr uint32_t RAMP_MS = 500;                 // soft ramp 0 <-> 50 %, up and down
constexpr uint32_t MAX_HOLD_MS = 4000;            // flat part never longer (dose <= 5 s)
// Volume check (9 Dec, P v a 20 / P v b 20 with the flat times from FLOW_ML_S):
// ml collected from 20 doses. Corrects each pump's flat time at boot, the same
// way P k does. 10.0 = no correction.
constexpr float VOL20_ML[2] = {6.7f, 9.6f};       // pump A (acid), pump B (alkali)
// ---- Auto dosing
constexpr uint32_t MIX_WAIT_MS = 120000;          // 9 Dec: 120 s held pH in Matt's test (P w changes it)
// ---- Settling test (P a / P b)
constexpr float STEADY_TOL = 0.05f;
constexpr uint32_t STEADY_HOLD_MS = 30000;
constexpr uint32_t SETTLE_MAX_MS = 600000;        // 10 min
// ---- Manual mode: volume estimate from the pump tests (ml in 120 s at
// 25/50/75/100 %, 7 Dec). The 50 % column matches FLOW_ML_S.
constexpr uint8_t TEST_PWM[4] = {64, 128, 191, 255};
constexpr float ML_PER_120S[2][4] = {
  {3.0f, 60.0f, 85.0f, 95.0f},    // acid: 100 % measured 9 Dec; 25 % barely turns
  {0.0f, 67.0f, 102.0f, 106.0f}   // alkali: 25 % does not turn
};
constexpr uint32_t MANUAL_TICK_MS = 10;           // manual ramp + volume estimate
}

namespace Ph {
enum Mode : uint8_t { MODE_OFF, MODE_HOLD, MODE_SETTLE, MODE_VOLCHECK };
enum Phase : uint8_t { PHASE_OFF, PHASE_UP, PHASE_FLAT, PHASE_DOWN };
const char PUMP_NAME[2] = {'A', 'B'};
// ---- exposed state
float phLatest = NAN;
float probeVolts = NAN;
float activeSetpointPh = PhConfig::INITIAL_SETPOINT_PH;
bool probeOk = false;
uint32_t sampleSequence = 0;
bool manualMode = false;
bool doseLimitReached = false;
uint8_t acidPwm = 0, basePwm = 0;         // applied, 0..255
float dispensedMl[2] = {0.0f, 0.0f};      // [0] acid, [1] alkali
uint8_t manualAcid = 0, manualBase = 0;   // requested in manual mode, 0..255
Mode mode = MODE_HOLD;
uint32_t mixWaitMs = PhConfig::MIX_WAIT_MS;
uint32_t holdMs[2] = {0, 0};              // flat part of one dose, per pump
// ---- internal state
int8_t running = -1;                      // pump in a dose: 0 acid, 1 alkali, -1 none
Phase phase = PHASE_OFF;
uint32_t phaseStart = 0;
uint32_t doseTime = 0;                    // start of the last dose
uint32_t steadySince = 0;
float phBefore = 0.0f, steadyRef = 0.0f;
uint8_t volPump = 0;
int volLeft = 0, volDone = 0;
uint32_t lastSampleMs = 0, lastTickMs = 0, lastManualMs = 0;
float manualPwmF[2] = {0.0f, 0.0f};
float phBuf[PhConfig::PH_AVG_N];
uint8_t phBufN = 0, phBufI = 0;

void note(const String& s) {
  Serial.print("# pH: ");
  Serial.println(s);
}

// Pump test table -> ml per second at a given PWM count (manual mode only).
float mlPerSecond(uint8_t pump, uint8_t pwm) {
  using namespace PhConfig;
  if (pwm == 0) return 0.0f;
  float p0 = 0.0f, v0 = 0.0f;
  for (uint8_t i = 0; i < 4; ++i) {
    const float p1 = TEST_PWM[i], v1 = ML_PER_120S[pump][i];
    if (pwm <= p1) return (v0 + (v1 - v0) * (pwm - p0) / (p1 - p0)) / 120.0f;
    p0 = p1;
    v0 = v1;
  }
  return ML_PER_120S[pump][3] / 120.0f;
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

// Two-segment calibration through all three buffer points.
float voltsToPh(float v) {
  using namespace PhConfig;
  if (v <= V_PH7) return 4.0f + (v - V_PH4) * 3.0f / (V_PH7 - V_PH4);
  return 7.0f + (v - V_PH7) * 3.0f / (V_PH10 - V_PH7);
}

void samplePh() {
  using namespace PhConfig;
  const float mv = readProbeMv();
  probeVolts = mv / 1000.0f;
  probeOk = isfinite(mv) && mv >= PROBE_MV_MIN && mv <= PROBE_MV_MAX;
  ++sampleSequence;
  if (!probeOk) {
    phLatest = NAN;
    phBufN = phBufI = 0;   // refill 1 s of good readings before dosing again
    return;
  }
  phLatest = voltsToPh(probeVolts);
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

bool phReady() { return probeOk && phBufN >= PhConfig::PH_AVG_N; }

// Flat time for one dose: the two ramps together count as ~RAMP_MS at full flow.
uint32_t holdFor(float flow) {
  using namespace PhConfig;
  long ms = (long)(DOSE_ML / flow * 1000.0f + 0.5f) - (long)RAMP_MS;
  return ms > 0 ? (uint32_t)ms : 0;
}

// Flat time that makes one dose deliver DOSE_ML, given that flat time `hold`
// delivered `perDose` ml in a volume check. The ramps stay as they are.
float correctedHold(uint32_t hold, float perDose) {
  using namespace PhConfig;
  const float fullMs = (hold + RAMP_MS) * DOSE_ML / perDose;   // full-flow ms needed
  return fullMs > RAMP_MS ? fullMs - RAMP_MS : 0.0f;
}

void writePumps(uint8_t a, uint8_t b) {
  if (a != acidPwm) { acidPwm = a; ledcWrite(PhConfig::ACID_PIN, a); }
  if (b != basePwm) { basePwm = b; ledcWrite(PhConfig::ALKALI_PIN, b); }
}

// Hard stop, no ramp.
void allOff() {
  running = -1;
  phase = PHASE_OFF;
  manualPwmF[0] = manualPwmF[1] = 0.0f;
  writePumps(0, 0);
}

// Start one dose. Refused while a dose runs or if it would pass the cap.
bool dose(uint8_t p) {
  using namespace PhConfig;
  if (running >= 0) return false;
  if (dispensedMl[p] + DOSE_ML > MAX_TOTAL_ML + 0.001f) {
    if (!doseLimitReached) note(String("CAP REACHED pump ") + PUMP_NAME[p]);
    doseLimitReached = true;
    return false;
  }
  allOff();                                 // only one pump on at a time
  running = p;
  phase = PHASE_UP;
  phaseStart = millis();
  dispensedMl[p] += DOSE_ML;
  doseLimitReached = false;
  note(String("DOSE pump ") + PUMP_NAME[p] + (p == 0 ? " (acid)" : " (alkali)"));
  return true;
}

// Every pass: ramp up -> flat at 50 % -> ramp down.
void updateDose() {
  using namespace PhConfig;
  if (running < 0) return;
  const uint32_t t = millis() - phaseStart;
  uint8_t pwm;
  if (phase == PHASE_UP) {
    if (t >= RAMP_MS) { phase = PHASE_FLAT; phaseStart = millis(); pwm = DOSE_PWM; }
    else pwm = DOSE_PWM * t / RAMP_MS;
  } else if (phase == PHASE_FLAT) {
    pwm = DOSE_PWM;
    if (t >= holdMs[running]) { phase = PHASE_DOWN; phaseStart = millis(); }
  } else {
    if (t >= RAMP_MS) { allOff(); return; }
    pwm = DOSE_PWM * (RAMP_MS - t) / RAMP_MS;
  }
  if (running == 0) writePumps(pwm, 0);
  else writePumps(0, pwm);
}

// Manual mode, every 10 ms: ramp towards the requested duty at the dose ramp's
// slope (both ways) and add the estimated volume at the duty that ran.
void updateManual(uint32_t now) {
  using namespace PhConfig;
  const uint32_t dt = now - lastManualMs;
  if (dt < MANUAL_TICK_MS) return;
  lastManualMs = now;
  dispensedMl[0] += mlPerSecond(0, acidPwm) * dt / 1000.0f;
  dispensedMl[1] += mlPerSecond(1, basePwm) * dt / 1000.0f;
  const float step = (float)DOSE_PWM * dt / RAMP_MS;
  const uint8_t target[2] = {manualAcid, manualBase};
  for (uint8_t p = 0; p < 2; ++p) {
    float& f = manualPwmF[p];
    f = (f < target[p]) ? min(f + step, (float)target[p]) : max(f - step, (float)target[p]);
  }
  writePumps((uint8_t)lroundf(manualPwmF[0]), (uint8_t)lroundf(manualPwmF[1]));
}

// Auto mode, once a second: settling test, hold control, volume check.
void tick(uint32_t now) {
  using namespace PhConfig;
  const float ph = phAverage();
  if (mode == MODE_SETTLE && running < 0) {
    if (!phReady()) {
      note("settling test stopped: probe fault");
      mode = MODE_OFF;
    } else {
      if (fabsf(ph - steadyRef) > STEADY_TOL) { steadyRef = ph; steadySince = now; }
      if (now - steadySince >= STEADY_HOLD_MS) {
        note("STEADY settle_s=" + String((steadySince - doseTime) / 1000.0f, 0) +
             " before=" + String(phBefore, 2) + " after=" + String(ph, 2) +
             " dpH=" + String(ph - phBefore, 3));
        mode = MODE_OFF;
      } else if (now - doseTime > SETTLE_MAX_MS) {
        note("NOT STEADY after 600 s");
        mode = MODE_OFF;
      }
    }
  }
  if (mode == MODE_HOLD && running < 0 && phReady() && now - doseTime >= mixWaitMs) {
    if (ph > activeSetpointPh + DEADBAND_PH) {          // too high: pH 4 buffer
      if (dose(0)) doseTime = now;
    } else if (ph < activeSetpointPh - DEADBAND_PH) {   // too low: pH 10 buffer
      if (dose(1)) doseTime = now;
    } else {
      doseLimitReached = false;
    }
  }
  if (mode == MODE_VOLCHECK && running < 0) {
    if (volLeft > 0 && dose(volPump)) {
      volLeft--;
      volDone++;
    } else {
      note(String("VOLCHECK done: ") + volDone + " doses pump " + PUMP_NAME[volPump] +
           ", measure the cylinder then type P k " + (char)tolower(PUMP_NAME[volPump]) + " <ml>");
      mode = MODE_OFF;
    }
  }
}

bool setSetpointPh(float value) {
  if (!isfinite(value) || value < PhConfig::MIN_SETPOINT_PH ||
      value > PhConfig::MAX_SETPOINT_PH) return false;
  activeSetpointPh = value;
  return true;
}

// Every actuator starts from off when the mode changes. Back in auto, dosing
// resumes after one mixing wait.
void setManual(bool manual) {
  if (manual == manualMode) return;
  manualMode = manual;
  manualAcid = manualBase = 0;
  volLeft = 0;
  allOff();
  mode = manual ? MODE_OFF : MODE_HOLD;
  doseTime = millis();
  lastManualMs = millis();
}

// Manual mode only. If both are requested at once, both are refused.
void setManualDuty(float acidFrac, float baseFrac) {
  if (!manualMode) return;
  manualAcid = (uint8_t)lroundf(constrain(acidFrac, 0.0f, 1.0f) * 255.0f);
  manualBase = (uint8_t)lroundf(constrain(baseFrac, 0.0f, 1.0f) * 255.0f);
  if (manualAcid > 0 && manualBase > 0) manualAcid = manualBase = 0;  // never both at once
}

const char* stateName() {
  if (manualMode) return "manual";
  if (running == 0) return "acid";
  if (running == 1) return "base";
  switch (mode) {
    case MODE_HOLD: return (millis() - doseTime < mixWaitMs) ? "mix" : "hold";
    case MODE_SETTLE: return "settle";
    case MODE_VOLCHECK: return "volcheck";
    default: return "dosing off";
  }
}

void status() {
  using namespace PhConfig;
  Serial.printf("# pH cal V: pH4 %.2f, pH7 %.2f, pH10 %.2f | probe %.3f V -> pH %.2f%s\n",
                V_PH4, V_PH7, V_PH10, probeVolts, phAverage(), probeOk ? "" : " (PROBE FAULT)");
  Serial.printf("# pH A (pH 4, D4) flat %lu ms, B (pH 10, D5) flat %lu ms, ramps %lu ms, duty %d/255\n",
                (unsigned long)holdMs[0], (unsigned long)holdMs[1], (unsigned long)RAMP_MS, DOSE_PWM);
  Serial.printf("# pH set point %.2f +/- %.2f, mixing wait %lu s, state %s\n",
                activeSetpointPh, DEADBAND_PH, (unsigned long)(mixWaitMs / 1000), stateName());
  Serial.printf("# pH used A %.1f ml, B %.1f ml (cap %.0f each)\n",
                dispensedMl[0], dispensedMl[1], MAX_TOTAL_ML);
}

// USB bench command: the text after "P".
void benchCommand(String c) {
  using namespace PhConfig;
  c.trim();
  c.toLowerCase();
  if (!c.length()) {
    Serial.println("# pH commands: P a | P b | P v a 20 | P k a 9.6 | P s5.0 | P w60 | P h | P r | P x | P ?");
    return;
  }
  const char k = c.charAt(0);
  String arg = c.substring(1);
  arg.trim();
  if (k == 'x') {
    allOff();
    manualAcid = manualBase = 0;
    volLeft = 0;
    if (!manualMode) mode = MODE_OFF;
    note("STOP: pumps off, auto dosing off (P h turns it back on)");
    return;
  }
  if (k == '?') { status(); return; }
  if (k == 's') {
    if (setSetpointPh(arg.toFloat())) note("SETPOINT " + String(activeSetpointPh, 2));
    else Serial.println("# pH: set point refused, must be 3-7");
    return;
  }
  if (k == 'w') {
    long s = arg.toInt();
    if (s > 0 && s <= 600) { mixWaitMs = s * 1000UL; note("WAIT " + String(s) + " s"); }
    else Serial.println("# pH: mixing wait refused, must be 1-600 s");
    return;
  }
  if (k == 'r') {
    dispensedMl[0] = dispensedMl[1] = 0.0f;
    doseLimitReached = false;
    note("TOTALS RESET");
    return;
  }
  if (k == 'k') {                           // "k a 9.6" = the volume check gave 9.6 ml
    if (running >= 0) { Serial.println("# pH: busy - wait for the dose to finish"); return; }
    const uint8_t p = (arg.charAt(0) == 'b') ? 1 : 0;
    String mlText = arg.substring(1);
    mlText.trim();
    const float ml = mlText.toFloat();
    const int n = (volDone > 0 && volPump == p) ? volDone : 20;
    if (ml <= 0.0f) { Serial.println("# pH: usage P k a <ml> or P k b <ml>"); return; }
    const float perDose = ml / n;
    const float newHold = correctedHold(holdMs[p], perDose);
    if (newHold > MAX_HOLD_MS) {
      Serial.printf("# pH: refused, flat part would be %.0f ms (max %lu)\n", newHold, (unsigned long)MAX_HOLD_MS);
      return;
    }
    holdMs[p] = (uint32_t)newHold;
    // The same correction expressed as VOL20_ML (relative to the FLOW_ML_S flat time).
    const float vol20 = 20.0f * DOSE_ML * (holdFor(FLOW_ML_S[p]) + RAMP_MS) / (newHold + RAMP_MS);
    note(String("pump ") + PUMP_NAME[p] + " " + String(perDose, 3) + " ml/dose over " + n +
         " doses -> flat " + String((long)holdMs[p]) + " ms (to keep it: VOL20_ML[" + (int)p +
         "] = " + String(vol20, 1) + " in ph.h)");
    return;
  }
  if (manualMode) { Serial.println("# pH: manual mode, the pumps follow the dashboard (send A for auto)"); return; }
  if (k == 'h') {
    if (mode == MODE_HOLD) { mode = MODE_OFF; note("HOLD OFF (auto dosing off)"); }
    else if (mode == MODE_OFF) { mode = MODE_HOLD; doseTime = millis() - mixWaitMs; note("HOLD ON"); }
    else Serial.println("# pH: busy - send P x first");
    return;
  }
  if (mode != MODE_OFF || running >= 0) { Serial.println("# pH: busy - send P x first"); return; }
  if (k == 'a' || k == 'b') {               // single dose + settling test
    if (!phReady()) { Serial.println("# pH: no steady probe reading yet"); return; }
    phBefore = phAverage();
    if (dose(k == 'a' ? 0 : 1)) {
      mode = MODE_SETTLE;
      doseTime = steadySince = millis();
      steadyRef = phBefore;
    }
  } else if (k == 'v') {                    // "v a 20"
    volPump = (arg.charAt(0) == 'b') ? 1 : 0;
    String nText = arg.substring(1);
    nText.trim();
    volLeft = nText.toInt();
    if (volLeft <= 0) volLeft = 20;
    volDone = 0;
    mode = MODE_VOLCHECK;
    note(String("VOLCHECK pump ") + PUMP_NAME[volPump] + ", expect " + String(volLeft * DOSE_ML, 1) + " ml");
  } else {
    Serial.println("# pH: unknown command, send P for the list");
  }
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
  acidPwm = basePwm = 0;
  running = -1;
  phase = PHASE_OFF;
  // Flat time from the flow (500 / 396 ms), corrected by the volume check
  // (9 Dec: ~992 ms acid, ~433 ms alkali).
  for (uint8_t p = 0; p < 2; ++p) {
    const float h = correctedHold(holdFor(FLOW_ML_S[p]), VOL20_ML[p] / 20.0f);
    holdMs[p] = (uint32_t)constrain(h, 0.0f, (float)MAX_HOLD_MS);
  }
  manualMode = false;
  manualAcid = manualBase = 0;
  manualPwmF[0] = manualPwmF[1] = 0.0f;
  mode = MODE_HOLD;
  mixWaitMs = MIX_WAIT_MS;
  volLeft = volDone = 0;
  phBufN = phBufI = 0;
  phLatest = probeVolts = NAN;
  probeOk = false;
  doseLimitReached = false;
  dispensedMl[0] = dispensedMl[1] = 0.0f;
  const uint32_t now = millis();
  doseTime = now - mixWaitMs;          // first decision as soon as 1 s of readings is in
  lastSampleMs = lastTickMs = lastManualMs = now;
}

// Call every pass of loop().
void update() {
  using namespace PhConfig;
  const uint32_t now = millis();
  if (now - lastSampleMs >= SAMPLE_MS) {
    lastSampleMs = now;
    samplePh();
    // A probe fault stops a control or settling dose at once (the volume check
    // does not use the probe).
    if (!probeOk && running >= 0 && mode != MODE_VOLCHECK) {
      allOff();
      note("PROBE FAULT: dose stopped");
    }
  }
  if (manualMode) {
    updateManual(now);
    return;
  }
  updateDose();                        // every pass, for smooth ramps
  if (now - lastTickMs >= 1000) {
    lastTickMs = now;
    tick(now);
  }
}
}  // namespace Ph
