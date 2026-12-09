// Stirring bench sketch (Lily, Yiwen), latest version updated Dec 9.
#include <Arduino.h>
#include "driver/gpio.h"


const byte HALL_PIN  = D2;   // Hall sensor signal (3.3 V max!)
const byte MOTOR_PIN = D6;   // PWM to MOSFET gate

// 70 pulses per revolution of the geared-down shaft (course slide, "Connections")
const float PULSES_PER_REV = 70;

// Ignore pulses implying a speed above this (noise filter, same idea as the course
// code, which uses 1500). 1800 leaves headroom: your motor reached ~1340 RPM at full PWM.
const int RPM_SENSOR_MAX = 1800;
const unsigned long DEBOUNCE_US =
  (unsigned long)(6e7 / RPM_SENSOR_MAX / PULSES_PER_REV);   // ~476 us

const float SETPOINT_MAX = 1500;

// PWM: 10 bit -> 0..1023 (= 0..5 V)
const int PWM_BITS = 10;
const int PWM_MAX  = 1023;
const int PWM_FREQ = 7800;

// Control loop timing
const unsigned long SAMPLE_US  = 10000;    // 10 ms
const unsigned long STOPPED_US = 100000;   // no pulse for 0.1 s -> speed = 0

// PI gains. Chosen with a simulation of this motor (fitted to your measured
// RPM-vs-PWM data): stable and small overshoot for a wide range of motor
// time constants / gains. Change live with the P and I serial commands.
float Kp = 0.6;
float Ki = 2.5;

// Stall alarm: PWM >= STALL_PWM_MIN and no Hall pulse for STALL_TIMEOUT_US
const int STALL_PWM_MIN = 300;
const unsigned long STALL_TIMEOUT_US = 600000;   // 0.6 s

// Auto set-point step test (change live with L / H commands)
float stepLow  = 1000;
float stepHigh = 1500;
const unsigned long STEP_PERIOD_MS = 10000;

// Settling time definition: stays within +-SETTLE_BAND for SETTLE_HOLD_MS
const float SETTLE_BAND = 20;
const unsigned long SETTLE_HOLD_MS = 500;

// ------------------------------------------------------------
// 2. Variables
// ------------------------------------------------------------

// Written by the interrupt (integers only)
volatile unsigned long pulseT     = 0;   // time of last accepted pulse (us)
volatile unsigned long prevPulseT = 0;
volatile unsigned long periodAvg  = 0;   // filtered pulse period (us), 0 = unknown
volatile unsigned long pulseCount = 0;

// Timing
unsigned long prevTimeUs   = 0;
unsigned long nextSampleUs = 0;

// Speed
float measSpeed = 0;     // raw RPM (used by the controller)
float meanSpeed = 0;     // smoothed RPM (display + step metrics only)

// PI controller
float setpoint = 0;
float integral = 0;
int   Vmotor = 0;

// Stall alarm
bool stallAlarm = false;
unsigned long stallRefUs = 0;
unsigned long lastPulseSeen = 0;

// Saturation warning
unsigned long satStartMs = 0;
bool satWarned = false;

// Polling diagnostic (only used to explain a stall alarm)
int lastLevel = -1;
unsigned long pollToggles = 0;

// LED (blinks once per revolution)
unsigned long ledCountRef = 0;

// Auto step
bool autoStep = false;
unsigned long lastStepMs = 0;

// Step response metrics
bool  stepActive = false;
float stepFrom = 0, stepTo = 0, stepPeak = 0;
unsigned long stepStartMs = 0, lastOutsideMs = 0;

// Serial command buffer
char cmdBuf[24];
byte cmdLen = 0;

// ------------------------------------------------------------
// 3. Hall sensor interrupt (integer maths only)
// ------------------------------------------------------------

void IRAM_ATTR hallISR(void *arg) {
  unsigned long now = micros();
  unsigned long interval = now - prevPulseT;

  // Reject pulses that come too soon (implied speed above RPM_SENSOR_MAX = noise).
  // Fixed limit on purpose: a limit relative to the current period can lock
  // the reading at half speed while the motor accelerates.
  if (interval <= DEBOUNCE_US) return;

  pulseT = now;
  prevPulseT = now;

  if (interval > STOPPED_US) {
    periodAvg = 0;                 // first pulse after a stop: no valid period yet
  } else if (periodAvg == 0) {
    periodAvg = interval;
  } else {
    periodAvg = periodAvg - (periodAvg >> 2) + (interval >> 2);   // 3/4 old + 1/4 new
  }

  pulseCount++;
}

// ------------------------------------------------------------
// 4. Helpers
// ------------------------------------------------------------

void setSetpoint(float rpm) {
  if (rpm < 0) rpm = 0;
  if (rpm > SETPOINT_MAX) rpm = SETPOINT_MAX;
  if (rpm == setpoint) return;

  stepFrom = setpoint;
  stepTo = rpm;
  stepPeak = 0;
  stepActive = true;
  stepStartMs = millis();
  lastOutsideMs = stepStartMs;
  satWarned = false;
  satStartMs = 0;
  setpoint = rpm;
}

void processCommand(char *buf) {
  char cmd = toupper(buf[0]);
  float val = atof(buf + 1);

  switch (cmd) {
    case 'S':
      autoStep = false;
      setSetpoint(val);
      Serial.printf("# setpoint = %.0f RPM\n", setpoint);
      break;

    case 'A':
      autoStep = !autoStep;
      if (autoStep) {
        lastStepMs = millis();
        setSetpoint(stepLow);
      }
      Serial.printf("# auto-step %s (%.0f <-> %.0f RPM)\n",
                    autoStep ? "ON" : "OFF", stepLow, stepHigh);
      break;

    case 'L':
      stepLow = val;
      Serial.printf("# step low = %.0f RPM\n", stepLow);
      break;

    case 'H':
      stepHigh = val;
      Serial.printf("# step high = %.0f RPM\n", stepHigh);
      break;

    case 'P':
      Kp = val;
      Serial.printf("# Kp = %.3f\n", Kp);
      break;

    case 'I':
      // keep the integral term's contribution constant when Ki changes
      if (val > 0) integral = integral * Ki / val;
      else integral = 0;
      Ki = val;
      Serial.printf("# Ki = %.3f\n", Ki);
      break;

    case 'R':
      stallAlarm = false;
      integral = 0;
      stallRefUs = micros();
      Serial.println("# stall alarm reset");
      break;

    default:
      Serial.println("# unknown command (S A L H P I R)");
  }
}

void handleSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n' || c == '\r') {
      if (cmdLen > 0) {
        cmdBuf[cmdLen] = 0;
        processCommand(cmdBuf);
        cmdLen = 0;
      }
    } else if (cmdLen < sizeof(cmdBuf) - 1) {
      cmdBuf[cmdLen++] = c;
    }
  }
}

// ------------------------------------------------------------
// 5. Setup
// ------------------------------------------------------------

void setup() {
  Serial.begin(115200);

  pinMode(HALL_PIN, INPUT_PULLUP);
  pinMode(MOTOR_PIN, OUTPUT);
  pinMode(LED_BUILTIN, OUTPUT);

  analogWriteResolution(MOTOR_PIN, PWM_BITS);
  analogWriteFrequency(MOTOR_PIN, PWM_FREQ);
  analogWrite(MOTOR_PIN, 0);

  // Real GPIO number of D2 (digitalPinToInterrupt gives the GPIO number on this core).
  // Fallback 5 = GPIO of D2 on the Nano ESP32.
  int hallGpio = digitalPinToInterrupt(HALL_PIN);
  if (hallGpio < 0) hallGpio = 5;

  gpio_set_intr_type((gpio_num_t)hallGpio, GPIO_INTR_POSEDGE);
  gpio_install_isr_service(0);                 // harmless if already installed
  gpio_isr_handler_add((gpio_num_t)hallGpio, hallISR, NULL);

  Serial.printf("# Hall interrupt on GPIO%d (D2), motor PWM on D6\n", hallGpio);

  setSetpoint(500.0);   // initial target

  unsigned long now = micros();
  prevTimeUs = now;     // avoids a huge deltaT on the first sample
  nextSampleUs = now + SAMPLE_US;
  stallRefUs = now;
}

// ------------------------------------------------------------
// 6. Main loop
// ------------------------------------------------------------

void loop() {
  // cheap polling of D2, only used to explain a stall alarm
  int lvl = digitalRead(HALL_PIN);
  if (lvl != lastLevel) {
    lastLevel = lvl;
    pollToggles++;
  }

  handleSerial();

  unsigned long now = micros();
  if ((long)(now - nextSampleUs) < 0) return;

  float deltaT = (now - prevTimeUs) * 1e-6f;
  prevTimeUs = now;
  nextSampleUs += SAMPLE_US;
  if ((long)(now - nextSampleUs) > (long)(5 * SAMPLE_US)) {
    nextSampleUs = now + SAMPLE_US;            // fell far behind: resync
  }

  // ---- Auto set-point step ----
  if (autoStep && (millis() - lastStepMs >= STEP_PERIOD_MS)) {
    lastStepMs = millis();
    setSetpoint(setpoint == stepLow ? stepHigh : stepLow);
  }

  // ---- Read shared data safely ----
  noInterrupts();
  unsigned long lastPulse = pulseT;
  unsigned long period    = periodAvg;
  unsigned long count     = pulseCount;
  interrupts();

  // ---- Measured speed ----
  now = micros();
  if ((long)(now - lastPulse) > (long)STOPPED_US || period == 0) {
    measSpeed = 0;                       // motor stopped
  } else {
    measSpeed = 6e7f / ((float)period * PULSES_PER_REV);
  }
  meanSpeed = 0.1f * measSpeed + 0.9f * meanSpeed;

  // ---- PI control (uses raw measSpeed, as the course asks) ----
  if (stallAlarm) {
    Vmotor = 0;
    integral = 0;
  } else {
    float error = setpoint - measSpeed;
    float P = Kp * error;

    float candidateIntegral = integral + error * deltaT;
    float candidateOutput = P + Ki * candidateIntegral;

    // Anti-windup: only integrate if the output is not saturated
    // (or if the integral is pulling it back out of saturation)
    if ((candidateOutput >= 0 && candidateOutput <= PWM_MAX) ||
        (candidateOutput > PWM_MAX && error < 0) ||
        (candidateOutput < 0 && error > 0)) {
      integral = candidateIntegral;
    }

    float controlOutput = P + Ki * integral;
    Vmotor = constrain((int)controlOutput, 0, PWM_MAX);

    // ---- Stall detection ----
    // The reference time restarts whenever a pulse arrives or PWM is low.
    if (Vmotor < STALL_PWM_MIN || lastPulse != lastPulseSeen) {
      lastPulseSeen = lastPulse;
      stallRefUs = now;
    } else if ((long)(now - stallRefUs) > (long)STALL_TIMEOUT_US) {
      stallAlarm = true;
      autoStep = false;
      stepActive = false;
      Vmotor = 0;
      integral = 0;
      Serial.println("# STALL ALARM: no Hall pulses while driving. Motor stopped. Send R to reset.");
      if (count == 0 && pollToggles > 20) {
        Serial.println("# NOTE: D2 changes level but the interrupt never fired -> interrupt not attached to D2.");
      }
    }

    // ---- Warn if the target is not reachable ----
    // (anti-windup parks the output just below 1023, so test "near maximum")
    if (Vmotor >= PWM_MAX - 10 && (setpoint - measSpeed) > SETTLE_BAND) {
      if (satStartMs == 0) {
        satStartMs = millis();
      } else if (!satWarned && millis() - satStartMs > 2000) {
        satWarned = true;
        Serial.printf("# PWM at maximum: motor cannot reach %.0f RPM (now %.0f RPM). Lower the target.\n",
                      setpoint, meanSpeed);
      }
    } else {
      satStartMs = 0;
    }
  }

  analogWrite(MOTOR_PIN, Vmotor);

  // ---- LED: blink once per revolution, solid ON during stall alarm ----
  if (stallAlarm) {
    digitalWrite(LED_BUILTIN, HIGH);
  } else {
    unsigned long half = (unsigned long)(PULSES_PER_REV / 2);
    if (half < 1) half = 1;
    if (count - ledCountRef >= half) {
      ledCountRef = count;
      digitalWrite(LED_BUILTIN, !digitalRead(LED_BUILTIN));
    }
  }

  // ---- Step response metrics (settling time + overshoot) ----
  if (stepActive) {
    float dir = (stepTo > stepFrom) ? 1.0f : -1.0f;
    float excursion = dir * (meanSpeed - stepTo);
    if (excursion > stepPeak) stepPeak = excursion;

    unsigned long ms = millis();
    if (fabsf(meanSpeed - stepTo) > SETTLE_BAND) {
      lastOutsideMs = ms;
    } else if (ms - lastOutsideMs >= SETTLE_HOLD_MS) {
      stepActive = false;
      float stepSize = fabsf(stepTo - stepFrom);
      Serial.printf(
        "# STEP %.0f->%.0f RPM: settling(+-%.0f RPM) = %lu ms, overshoot = %.0f RPM (%.1f %%)\n",
        stepFrom, stepTo, SETTLE_BAND,
        lastOutsideMs - stepStartMs,
        stepPeak, 100.0f * stepPeak / stepSize);
    }
  }

  // ---- Serial Plotter ----
  Serial.print("Target:");
  Serial.print(setpoint);
  Serial.print(",Actual:");
  Serial.print(meanSpeed);
  Serial.print(",PWM:");
  Serial.println(Vmotor);
}
