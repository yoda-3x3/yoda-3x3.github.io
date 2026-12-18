/*
 * Thrust-vectoring flight computer — learning/demo project, matches cad/tvc_mount.sculta.
 * NOT for TARC-scored flights (TARC bans active guidance/control). Fly this on a separate,
 * non-competition airframe, on a field/waiver that allows experimental active-control rockets.
 *
 * Hardware:
 *   - MCU: any Arduino-compatible board fast enough for ~200 Hz loop (e.g. Teensy 4.0, or an
 *     Uno/Nano for a slower ~100 Hz loop -- a 6-axis IMU read + 2 servo writes is light enough).
 *   - IMU: MPU6050 (accel+gyro, I2C). Gyro only is also acceptable (see useAccelTilt below).
 *   - 2x metal-gear digital servos on the pitch/yaw gimbal pushrod tabs (see ../README.md for sizing).
 *   - Servos driven directly off a BEC/5V rail separate from the MCU's own supply if possible
 *     (servo stall current can brown out a 5V Arduino).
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
 */
#include <Wire.h>
#include <Servo.h>

// ---- pins ----
const int PITCH_SERVO_PIN = 9;
const int YAW_SERVO_PIN = 10;
const int STATUS_LED_PIN = 13;
const int MPU_ADDR = 0x68;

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

  Serial.print(now); Serial.print(',');
  Serial.print(phase); Serial.print(',');
  Serial.print(pitchAngleDeg, 2); Serial.print(',');
  Serial.print(yawAngleDeg, 2); Serial.print(',');
  Serial.print(pitchDefl, 2); Serial.print(',');
  Serial.print(yawDefl, 2); Serial.print(',');
  Serial.println(az, 2);
}
