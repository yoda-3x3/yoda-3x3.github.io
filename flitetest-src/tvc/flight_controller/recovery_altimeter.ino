/*
 * Dual-deploy recovery altimeter — deliberately a SEPARATE board/MCU/battery from the TVC flight
 * computer (tvc_controller.ino), matching cad/tvc_mount.sculta's recovery_bulkhead-isolated bay.
 * Why separate: a software bug, brownout, or crash in the experimental TVC control loop must never
 * be able to touch the ejection charges. This board does exactly one job -- fire drogue at apogee,
 * fire main at a set altitude on the way down -- using its own barometer, its own arm switch, its
 * own battery, and nothing else.
 *
 * READ BEFORE FLYING: this is a from-scratch DIY altimeter, not a reviewed/certified one. Dual
 * deployment with live pyro charges can injure people and destroy the airframe if it misfires or
 * fails to fire. For a real flight, strongly consider a proven COTS altimeter (PerfectFlite
 * StratoLogger, Eggtimer Quark/Proton, MissileWorks RRC3, etc.) instead of, or in addition to
 * (as the redundant second deployment channel), this board. If you do fly this: ground-test every
 * charge with the igniter removed from the BP first, bench-test the apogee/main logic with a
 * pressure-pot or simulated descent, and never work near a wired charge without shorting the
 * e-match leads until you are ready to arm on the pad.
 *
 * Hardware:
 *   - MCU: Arduino Nano/Uno (ATmega328) -- deliberately a different, simpler MCU from the TVC
 *     board's ESP32, on its own battery, for the isolation reason above.
 *   - Barometer: BMP280 (I2C, Adafruit_BMP280 library). Baro-only launch/apogee/main detection is
 *     the standard approach used by most commercial dual-deploy altimeters.
 *   - 2x N-channel MOSFET (or a pyro relay/MOSFET module) driving the drogue and main e-matches --
 *     NEVER wire an e-match directly to a GPIO pin, it cannot source enough current and a GPIO
 *     glitch on boot could fire it. The MOSFET gate sees only this firmware's deliberate pulse.
 *   - Continuity sense: a resistor divider across each e-match loop into an analog pin, so the
 *     board (and you, via the buzzer/LED) can confirm both charges are wired before you arm.
 *   - A physical arm switch (key switch or shorting jumper) in series with the battery or a
 *     dedicated arm-sense GPIO -- charges must not be able to fire with the switch open.
 *
 * Deployment logic: track altitude AGL (barometric, referenced to the pad at startup). Detect
 * launch by a sustained climb rate. Track the running apogee; fire drogue once altitude has
 * fallen DESCENT_CONFIRM_M below the tracked apogee for DESCENT_CONFIRM_SAMPLES in a row (debounces
 * barometric noise right at apogee, where vertical speed is near zero and noisy). Fire main once
 * descending through MAIN_DEPLOY_ALT_M AGL. A backup timer (BACKUP_APOGEE_TIMEOUT_MS after launch)
 * fires drogue anyway if apogee detection somehow never triggers -- the standard "second chance"
 * most commercial altimeters also implement.
 */
#include <Wire.h>
#include <Adafruit_BMP280.h>

Adafruit_BMP280 bmp;

const int DROGUE_MOSFET_PIN = 5;
const int MAIN_MOSFET_PIN = 6;
const int DROGUE_CONTINUITY_PIN = A0;
const int MAIN_CONTINUITY_PIN = A1;
const int ARM_SWITCH_PIN = 7;     // HIGH = armed; wire with a pull-down so an unconnected/open switch reads disarmed
const int STATUS_LED_PIN = 13;
const int BUZZER_PIN = 8;

const float MAIN_DEPLOY_ALT_M = 150.0;       // AGL, fire main on the way down through this altitude
const float DESCENT_CONFIRM_M = 8.0;         // must fall this far below the tracked apogee to confirm it
const int DESCENT_CONFIRM_SAMPLES = 5;       // consecutive falling samples required (debounce)
const float LAUNCH_CLIMB_RATE_MPS = 15.0;    // sustained climb rate past this = liftoff
const unsigned long BACKUP_APOGEE_TIMEOUT_MS = 25000; // fire drogue anyway this long after launch if apogee logic hasn't
const unsigned long FIRE_PULSE_MS = 1000;
const unsigned long SAMPLE_PERIOD_MS = 50;   // 20 Hz -- plenty for a barometric vertical-speed estimate

enum Phase { PAD, BOOST_COAST, DESCENT_DROGUE, DESCENT_MAIN, LANDED };
Phase phase = PAD;

float padPressurePa = 0;
float apogeeAlt = -1e9;
float lastAlt = 0;
int fallingCount = 0;
unsigned long launchMs = 0, lastSampleMs = 0;
unsigned long drogueFireMs = 0, mainFireMs = 0;
bool drogueFired = false, mainFired = false;

float altitudeM(float pressurePa) {
  return 44330.0 * (1.0 - pow(pressurePa / padPressurePa, 0.1903));
}

void fire(int pin, unsigned long &fireMs) {
  digitalWrite(pin, HIGH);
  fireMs = millis();
}

void setup() {
  Serial.begin(115200);
  pinMode(DROGUE_MOSFET_PIN, OUTPUT); digitalWrite(DROGUE_MOSFET_PIN, LOW);
  pinMode(MAIN_MOSFET_PIN, OUTPUT); digitalWrite(MAIN_MOSFET_PIN, LOW);
  pinMode(ARM_SWITCH_PIN, INPUT);
  pinMode(STATUS_LED_PIN, OUTPUT);
  pinMode(BUZZER_PIN, OUTPUT);

  if (!bmp.begin(0x76)) {
    Serial.println("BMP280 not found -- halting, will not arm without a working barometer.");
    while (true) { digitalWrite(STATUS_LED_PIN, millis() % 200 < 100); } // fast-blink fault forever
  }
  bmp.setSampling(Adafruit_BMP280::MODE_NORMAL, Adafruit_BMP280::SAMPLING_X2,
                  Adafruit_BMP280::SAMPLING_X16, Adafruit_BMP280::FILTER_X4, Adafruit_BMP280::STANDBY_MS_1);

  // Average a few seconds of pad pressure as the AGL=0 reference -- do this with the rocket
  // vertical and stationary on the pad, same spot it'll launch from.
  double sum = 0;
  const int N = 50;
  for (int i = 0; i < N; i++) { sum += bmp.readPressure(); delay(40); }
  padPressurePa = sum / N;
  lastAlt = 0;

  // Continuity check, reported on the buzzer/LED and over serial -- confirm both before arming.
  bool drogueOk = analogRead(DROGUE_CONTINUITY_PIN) > 100;
  bool mainOk = analogRead(MAIN_CONTINUITY_PIN) > 100;
  Serial.print("Continuity: drogue="); Serial.print(drogueOk ? "OK" : "OPEN");
  Serial.print(" main="); Serial.println(mainOk ? "OK" : "OPEN");
  for (int i = 0; i < (drogueOk ? 1 : 3); i++) { tone(BUZZER_PIN, 2000, 150); delay(300); }
  delay(300);
  for (int i = 0; i < (mainOk ? 1 : 3); i++) { tone(BUZZER_PIN, 3000, 150); delay(300); }

  Serial.println("t_ms,phase,alt_m,apogee_m,armed,drogue_fired,main_fired");
  lastSampleMs = millis();
}

void loop() {
  unsigned long now = millis();
  if (now - lastSampleMs < SAMPLE_PERIOD_MS) return;
  float dt = (now - lastSampleMs) / 1000.0;
  lastSampleMs = now;

  float alt = altitudeM(bmp.readPressure());
  float climbRate = (alt - lastAlt) / dt;
  lastAlt = alt;
  bool armed = digitalRead(ARM_SWITCH_PIN) == HIGH;
  digitalWrite(STATUS_LED_PIN, armed ? HIGH : LOW);

  switch (phase) {
    case PAD:
      if (armed && climbRate > LAUNCH_CLIMB_RATE_MPS) { phase = BOOST_COAST; launchMs = now; apogeeAlt = alt; }
      break;

    case BOOST_COAST:
      if (alt > apogeeAlt) { apogeeAlt = alt; fallingCount = 0; }
      else fallingCount++;
      if ((fallingCount >= DESCENT_CONFIRM_SAMPLES && apogeeAlt - alt >= DESCENT_CONFIRM_M) ||
          (now - launchMs > BACKUP_APOGEE_TIMEOUT_MS)) {
        if (!drogueFired) { fire(DROGUE_MOSFET_PIN, drogueFireMs); drogueFired = true; Serial.println("DROGUE FIRE"); }
        phase = DESCENT_DROGUE;
      }
      break;

    case DESCENT_DROGUE:
      if (drogueFired && now - drogueFireMs > FIRE_PULSE_MS) digitalWrite(DROGUE_MOSFET_PIN, LOW);
      if (alt <= MAIN_DEPLOY_ALT_M) {
        if (!mainFired) { fire(MAIN_MOSFET_PIN, mainFireMs); mainFired = true; Serial.println("MAIN FIRE"); }
        phase = DESCENT_MAIN;
      }
      break;

    case DESCENT_MAIN:
      if (mainFired && now - mainFireMs > FIRE_PULSE_MS) digitalWrite(MAIN_MOSFET_PIN, LOW);
      if (fabs(climbRate) < 1.0 && alt < 20.0) phase = LANDED;
      break;

    case LANDED:
      break;
  }

  Serial.print(now); Serial.print(',');
  Serial.print(phase); Serial.print(',');
  Serial.print(alt, 1); Serial.print(',');
  Serial.print(apogeeAlt, 1); Serial.print(',');
  Serial.print(armed); Serial.print(',');
  Serial.print(drogueFired); Serial.print(',');
  Serial.println(mainFired);
}
