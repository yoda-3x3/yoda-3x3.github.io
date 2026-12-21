/*
 * Thrust-vectoring flight computer — learning/demo project, matches cad/tvc_mount.sculta.
 * NOT for TARC-scored flights (TARC bans active guidance/control). Fly this on a separate,
 * non-competition airframe, on a field/waiver that allows experimental active-control rockets.
 *
 * Hardware (phase 1 -- dev-board build, no soldering: jumper wires + pre-soldered breakouts):
 *   - MCU: an ESP32 dev board (e.g. ESP32-DevKitC / "ESP32 Dev Module" in the Arduino IDE boards
 *     list). Plenty fast for this ~200 Hz loop with headroom for WiFi/BLE telemetry later.
 *     NOTE 3.3V LOGIC: the ESP32's GPIOs are 3.3V only (not 5V tolerant). Most hobby servos accept
 *     a 3.3V PWM signal fine (it's above their logic-high threshold); the MPU6050 breakout below
 *     is 3.3V-native. Power the servos from a separate 5-6V BEC/battery rail (grounds common with
 *     the ESP32), never from the ESP32's own 3.3V/5V pin -- servo stall current will brown it out.
 *   - IMU: MPU6050 breakout (accel+gyro, I2C, 3.3V). SDA/SCL -> ESP32 default I2C pins (GPIO21/22
 *     on most dev boards; confirm against your specific board's pinout silkscreen).
 *   - 2x metal-gear digital servos on the pitch/yaw gimbal pushrod tabs (see ../README.md for sizing),
 *     on PWM-capable GPIOs, driven via the ESP32Servo library (the AVR `Servo.h` API doesn't target
 *     the ESP32's LEDC PWM hardware).
 *   - This is a placeholder/"hypothetical" pin map for system-design purposes -- confirm pin
 *     numbers against your exact dev board before wiring (some GPIOs are input-only or strapping
 *     pins and shouldn't drive a servo or the I2C bus).
 *
 * Control law: same rate-damped proportional law as sim/TvcListener.java, run on gyro rate +
 * complementary-filtered tilt instead of OpenRocket's AoA, so the two are meant to be tuned together:
 *   servo_deflection = clamp(-(Kp * tilt_error + Kd * gyro_rate), -maxDeflectionDeg, +maxDeflectionDeg)
 *
 * Flight phases:
 *   IDLE    -> waiting on the pad, servos centered, logging only.
 *   ARMED   -> launch detected (accel spike past LAUNCH_ACCEL_G), control loop active.
 *   BURNOUT -> accel drops back near 1 g for BURNOUT_ACCEL_SETTLE_MS: motor has burned out,
 *              center the servos and stop correcting (a dead gimbal flopping in the airstream
 *              is worse than a fixed one) until recovery deployment, which is handled by your
 *              existing altimeter/ejection charge, not this board.
 *   SAFE    -> on any fault (IMU timeout, tilt beyond TUMBLE_ANGLE_DEG) center the servos and
 *              latch off; never fights a tumble recovery or a parachute descent.
 *
 * Library: install "ESP32Servo" (Kevin Harrington / madhephaestus) via Library Manager --
 * it provides the same Servo.attach()/write() API used below, targeting the ESP32's LEDC hardware.
 *
 * Ground-station telemetry (optional, one-way downlink only):
 * A Raspberry Pi 5 on the ground can receive live telemetry over a LoRa radio link -- see
 * ../ground_station/pi5_lora_ground_station.py and its header for the Pi5 side and wiring.
 * This is RECEIVE-ONLY on the rocket: the ground station never sends anything back, and the
 * ESP32 flies and controls the gimbal exactly the same whether or not a Pi5 is listening, powered,
 * or even plugged in -- telemetry TX is fire-and-forget and must never be able to block, stall, or
 * gate the ~200 Hz control loop above. Install the "LoRa" library (Sandeep Mistry) via Library
 * Manager. Requires a cheap SX1276/77/78-class LoRa breakout (e.g. "RA-02", "RFM95") wired to the
 * ESP32's default VSPI pins (SCK18/MISO19/MOSI23) plus NSS/RST/DIO0 below -- 3.3V logic/power only,
 * same rail as the IMU. Set LORA_FREQUENCY_HZ to a frequency legal for your region/power level
 * (915E6 US, 868E6 EU, 433E6 many other regions) and match it on the Pi5 side.
 */
#include <Wire.h>
#include <ESP32Servo.h>
#include <SPI.h>
#include <LoRa.h>

// ---- pins (placeholder ESP32-DevKitC map -- confirm against your actual board's silkscreen;
//      avoid strapping pins GPIO0/2/12/15 and input-only pins GPIO34-39 for the servo outputs) ----
const int PITCH_SERVO_PIN = 25;
const int YAW_SERVO_PIN = 26;
const int STATUS_LED_PIN = 2;   // many ESP32 DevKits have an onboard LED here; move off if used for I2C/strapping
const int MPU_ADDR = 0x68;      // SDA/SCL: board default I2C pins (commonly GPIO21/22) via Wire.begin()

// ---- LoRa telemetry downlink to the Pi5 ground station (optional -- see note above) ----
const int LORA_NSS_PIN = 5;
const int LORA_RST_PIN = 14;
const int LORA_DIO0_PIN = 27;
const long LORA_FREQUENCY_HZ = 915E6;   // US ISM band -- change to 868E6 (EU) / 433E6 elsewhere, match the Pi5
const unsigned long TELEMETRY_PERIOD_MS = 100; // 10 Hz downlink -- plenty for a ground display, cheap on airtime
bool loraOk = false;
unsigned long lastTelemetryMs = 0;

#pragma pack(push, 1)
struct TelemetryPacket {
  uint32_t t_ms;
  uint8_t phase;
  float pitch_deg, yaw_deg;
  float pitch_defl_deg, yaw_defl_deg;
  float az_g;
};
#pragma pack(pop)

// ---- control tuning (start conservative; match sim/TvcListener.java Kp/Kd as a first guess,
//      then retune from logged flight data -- these two controllers do NOT need identical gains) ----
const float KP = 2.2;             // deg of servo deflection per deg of tilt error
const float KD = 0.35;            // deg of servo deflection per (deg/s) of body rate
const float MAX_DEFLECTION_DEG = 5.0;  // match the gimbal mount's mechanical travel limit
const float SERVO_CENTER_PITCH = 90.0, SERVO_CENTER_YAW = 90.0; // trim to your linkage's neutral
const float SERVO_DIRECTION_PITCH = 1.0, SERVO_DIRECTION_YAW = 1.0; // flip to -1.0 if a channel fights itself

// ---- phase-detection thresholds ----
const float LAUNCH_ACCEL_G = 2.5;          // |accel| this many g triggers ARMED
const unsigned long BURNOUT_SETTLE_MS = 200; // accel must sit near 1 g this long to call BURNOUT
const float BURNOUT_ACCEL_BAND_G = 0.3;
const float TUMBLE_ANGLE_DEG = 60.0;        // beyond this, assume it's not a controllable attitude
const unsigned long IMU_TIMEOUT_MS = 50;
const unsigned long LOOP_PERIOD_MS = 5;     // ~200 Hz

enum Phase { IDLE, ARMED, BURNOUT_PHASE, SAFE };
Phase phase = IDLE;

Servo pitchServo, yawServo;
unsigned long lastLoopMs = 0, burnoutCandidateSinceMs = 0, lastImuOkMs = 0;
float pitchAngleDeg = 0, yawAngleDeg = 0;   // complementary-filtered tilt estimate
float gyroBiasX = 0, gyroBiasY = 0;

void writeServos(float pitchDeflDeg, float yawDeflDeg) {
  pitchDeflDeg = constrain(pitchDeflDeg, -MAX_DEFLECTION_DEG, MAX_DEFLECTION_DEG);
  yawDeflDeg = constrain(yawDeflDeg, -MAX_DEFLECTION_DEG, MAX_DEFLECTION_DEG);
  pitchServo.write((int)round(SERVO_CENTER_PITCH + SERVO_DIRECTION_PITCH * pitchDeflDeg));
  yawServo.write((int)round(SERVO_CENTER_YAW + SERVO_DIRECTION_YAW * yawDeflDeg));
}

bool readMpu6050(float &ax, float &ay, float &az, float &gx, float &gy) {
  Wire.beginTransmission(MPU_ADDR);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MPU_ADDR, 14, true) != 14) return false;
  int16_t rawAx = Wire.read() << 8 | Wire.read();
  int16_t rawAy = Wire.read() << 8 | Wire.read();
  int16_t rawAz = Wire.read() << 8 | Wire.read();
  Wire.read(); Wire.read(); // temperature, unused
  int16_t rawGx = Wire.read() << 8 | Wire.read();
  int16_t rawGy = Wire.read() << 8 | Wire.read();
  ax = rawAx / 16384.0; ay = rawAy / 16384.0; az = rawAz / 16384.0; // +-2g range
  gx = (rawGx / 131.0) - gyroBiasX; gy = (rawGy / 131.0) - gyroBiasY; // deg/s, +-250 dps range
  return true;
}

void calibrateGyroBias() {
  const int N = 400;
  double sx = 0, sy = 0;
  for (int i = 0; i < N; i++) {
    float ax, ay, az, gx, gy;
    if (readMpu6050(ax, ay, az, gx, gy)) { sx += gx; sy += gy; }
    delay(2);
  }
  gyroBiasX = sx / N; gyroBiasY = sy / N;
}

void setup() {
  Serial.begin(115200);
  Wire.begin();
  Wire.setClock(400000);
  Wire.beginTransmission(MPU_ADDR); Wire.write(0x6B); Wire.write(0); Wire.endTransmission(true); // wake MPU6050

  pitchServo.attach(PITCH_SERVO_PIN);
  yawServo.attach(YAW_SERVO_PIN);
  writeServos(0, 0);
  pinMode(STATUS_LED_PIN, OUTPUT);

  Serial.println("Calibrating gyro bias, keep the rocket still...");
  calibrateGyroBias();
  Serial.println("t_ms,phase,pitch_deg,yaw_deg,pitch_defl,yaw_defl,az_g");
  lastLoopMs = millis();
  lastImuOkMs = lastLoopMs;

  // LoRa ground-station telemetry: best-effort only. If no module is wired up, or it fails to
  // init, the flight computer logs it and carries on flying with zero telemetry -- this must
  // never be a precondition for flight.
  LoRa.setPins(LORA_NSS_PIN, LORA_RST_PIN, LORA_DIO0_PIN);
  loraOk = LoRa.begin(LORA_FREQUENCY_HZ);
  Serial.println(loraOk ? "LoRa telemetry: OK" : "LoRa telemetry: not found, flying without it");
}

void sendTelemetry(unsigned long now, float pitchDefl, float yawDefl, float azG) {
  if (!loraOk || now - lastTelemetryMs < TELEMETRY_PERIOD_MS) return;
  lastTelemetryMs = now;
  TelemetryPacket pkt = { (uint32_t)now, (uint8_t)phase, pitchAngleDeg, yawAngleDeg, pitchDefl, yawDefl, azG };
  // Async TX (true) -- LoRa.endPacket() would otherwise block for the radio's airtime (tens of ms
  // at these settings); that can never be allowed to stall the control loop above.
  LoRa.beginPacket();
  LoRa.write((uint8_t *)&pkt, sizeof(pkt));
  LoRa.endPacket(true);
}

void loop() {
  unsigned long now = millis();
  if (now - lastLoopMs < LOOP_PERIOD_MS) return;
  float dt = (now - lastLoopMs) / 1000.0;
  lastLoopMs = now;

  float ax, ay, az, gx, gy;
  bool ok = readMpu6050(ax, ay, az, gx, gy);
  if (ok) lastImuOkMs = now;

  if (phase != SAFE && now - lastImuOkMs > IMU_TIMEOUT_MS) {
    phase = SAFE; // lost the IMU mid-flight: center and stop guessing
  }

  if (ok) {
    // Complementary filter: integrate gyro rate, correct slowly toward the accelerometer's
    // static tilt estimate (this drifts under axial accel during boost -- that's expected and
    // fine, since gx/gy (rate) dominates the control law's damping term during powered flight anyway).
    float accelPitchDeg = degrees(atan2(ax, sqrt(ay * ay + az * az)));
    float accelYawDeg = degrees(atan2(ay, sqrt(ax * ax + az * az)));
    pitchAngleDeg = 0.98 * (pitchAngleDeg + gy * dt) + 0.02 * accelPitchDeg;
    yawAngleDeg = 0.98 * (yawAngleDeg + gx * dt) + 0.02 * accelYawDeg;

    float accelMagG = sqrt(ax * ax + ay * ay + az * az);
    float tiltMagDeg = sqrt(pitchAngleDeg * pitchAngleDeg + yawAngleDeg * yawAngleDeg);

    switch (phase) {
      case IDLE:
        if (accelMagG > LAUNCH_ACCEL_G) { phase = ARMED; burnoutCandidateSinceMs = 0; }
        break;
      case ARMED:
        if (fabs(accelMagG - 1.0) < BURNOUT_ACCEL_BAND_G) {
          if (burnoutCandidateSinceMs == 0) burnoutCandidateSinceMs = now;
          else if (now - burnoutCandidateSinceMs > BURNOUT_SETTLE_MS) phase = BURNOUT_PHASE;
        } else {
          burnoutCandidateSinceMs = 0;
        }
        if (tiltMagDeg > TUMBLE_ANGLE_DEG) phase = SAFE;
        break;
      case BURNOUT_PHASE:
      case SAFE:
        break;
    }
  }

  float pitchDefl = 0, yawDefl = 0;
  if (phase == ARMED) {
    pitchDefl = -(KP * pitchAngleDeg + KD * gy);
    yawDefl = -(KP * yawAngleDeg + KD * gx);
  }
  writeServos(pitchDefl, yawDefl);
  digitalWrite(STATUS_LED_PIN, phase == ARMED ? HIGH : LOW);
  sendTelemetry(now, pitchDefl, yawDefl, az);

  Serial.print(now); Serial.print(',');
  Serial.print(phase); Serial.print(',');
  Serial.print(pitchAngleDeg, 2); Serial.print(',');
  Serial.print(yawAngleDeg, 2); Serial.print(',');
  Serial.print(pitchDefl, 2); Serial.print(',');
  Serial.print(yawDefl, 2); Serial.print(',');
  Serial.println(az, 2);
}
