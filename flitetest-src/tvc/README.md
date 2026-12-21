# Thrust vectoring (TVC) — learning module, kept separate from the TARC rocket

**This whole folder is an opt-in side project, never part of the automatic flitetest site
pipeline and never run by `.github/workflows/flitetest.yml`.** The main site (`arcScore`,
800 ft / 37-40 s dual-egg scoring in `pipeline.mjs`) is for a TARC-rules rocket, and TARC
explicitly bans active guidance/control systems. Nothing here touches `D.versions`,
`arcScore`, or the automatic inbox sweep — fly TVC on a separate, non-competition airframe.

Three pieces, each usable on its own:

```
tvc/
  cad/       tvc_mount.sculta   parametric gimbal-mount model (Sculta-Pipe source)
             tvc_mount.glb      3D model (open in Blender/three.js/any glTF viewer)
             tvc_mount.svg      dimensioned blueprint
             tvc_mount.png      4-view render (front/right/top/iso)
  sim/       TvcListener.java   OpenRocket SimulationListener: closed-loop gimbal control
             TvcDemo.java       CLI: runs passive vs. TVC-controlled flight, compares them
  flight_controller/
             tvc_controller.ino       Arduino flight computer: IMU -> PD law -> 2 gimbal servos
             recovery_altimeter.ino   SEPARATE board: dual-deploy drogue/main altimeter
  ground_station/
             pi5_lora_ground_station.py  Raspberry Pi 5: receives the ESP32's LoRa telemetry, logs it
```

## 1. Physical mount (`cad/tvc_mount.*`)

A two-axis cardan (universal-joint) gimbal, modeled with the [Sculta](https://github.com/wrong-nebula/sculta)
CAD engine (`sculta eval --strict --scene --out tvc_mount.glb --render tvc_mount.png --draw tvc_mount.svg tvc_mount.sculta`
reproduces it; edit the `.sculta` source and re-run to change dimensions).

| Part | Role | Key dims (mm) |
|---|---|---|
| `fixed_ring` | Bolts to the airframe's internal bulkhead (4x M3-ish holes on a 45 mm radius) | OD 100, ID 80, h 20 |
| `gimbal_ring` | Pitch axis from `fixed_ring`, yaw axis to `motor_cup` — the two axes are 90° apart so pitch and yaw deflect independently | OD 72, ID 56, h 20 |
| `motor_cup` | Holds the motor casing, carries the nozzle and both servo pushrod tabs | ID 42 (fits a ~38 mm motor casing), tabs at the aft end for max moment arm |
| `nozzle` | Exhaust bell, gimbals as one rigid body with `motor_cup` | cosmetic/placeholder — swap for your motor's actual nozzle geometry |

Design notes:
- Pivot pins are 8 mm long cylinders (r=4 pitch axis, r=3.5 yaw axis) with ~0.2 mm clearance
  in their mating bore — loose enough to rotate as printed, tight enough not to rattle. Real
  hardware will want a bushing or bearing here (direct 3D-printed-plastic-on-plastic pivots wear
  fast); the model is a sizing/clearance reference, not a bearing-free final part.
- Pushrod tabs sit near the nozzle end (not at the pivot) specifically for mechanical advantage:
  moment arm from the pivot to the tab ≈ 55-85 mm vs. the pivot-to-nozzle-exit distance, so a
  given servo force produces more corrective torque the farther aft it's applied.
- **Servo sizing** (worked example — replace with your actual motor's thrust curve):
  - Assume peak thrust `T = 30 N`, max mechanical deflection `δ_max = 5°`, pivot-to-CG lever arm
    `L ≈ 0.15 m` (a mid-power 38 mm-motor rocket). Max side force at the pivot: `T·sin(δ_max) ≈ 2.6 N`.
  - The pushrod attaches ~55 mm from the pivot and the servo horn is typically ~15-20 mm, so the
    pushrod force needed is roughly `F_pushrod ≈ (T·sin(δ_max)·L) / r_tab ≈ (2.6 N × 0.15 m) / 0.055 m ≈ 7 N`
    reflected through the horn, i.e. required servo torque ≈ `F_pushrod × r_horn ≈ 7 N × 0.018 m ≈ 0.13 N·m ≈ 1.3 kg·cm`.
  - That's a low number on paper; in practice amateur TVC builds (e.g. BPS.space-style) use
    **15-25 kg·cm metal-gear digital servos** (DS3225-class) because real loads include servo-arm
    geometry losses, linkage friction, wind gusts, and dynamic (not static) loading during a hard
    correction — size up, don't cut it close. Verify with a force gauge on the actual linkage
    before flying.
  - Re-run the calc with your motor's real peak thrust and your actual lever arms before buying servos.

### Avionics bay (deck above the gimbal)

A deck (`avionics_deck`, 160 mm OD) sits on standoffs above `fixed_ring`, carrying the 2 gimbal
servos, the flight computer + IMU, and the battery. Pushrod routing from each servo down to its
tab is **collision-checked, not just a straight drop**: a straight line from servo to tab would
run right through the opposite axis's pivot pins or straight through the rings' solid walls. Each
rod instead runs (1) wide — outside `fixed_ring`'s 50 mm OD — past both rings, (2) narrows into a
24-28 mm radius corridor (outside `motor_cup`'s 24 mm OD, inside `gimbal_ring`'s 28 mm bore), then
(3) swings the last ~20° over to its tab. Every segment was checked with Sculta's `clearance()`
query (not just eyeballed) — see the comments in `tvc_mount.sculta` for the margins at each step,
and note that a tube's sharp bend can bulge past its nominal radius on the convex side, so bend
points are kept a few mm clear of each ring's z-boundary rather than flush with it. The two
remaining `PART_INTERSECTION` lint warnings (pushrod↔servo-horn, pushrod↔tab) are the intended
mechanical attachment points, not clashes.

**Phase 1 (now) — dev board, no soldering:** an ESP32 dev board (e.g. ESP32-DevKitC) + MPU6050
breakout, wired with jumper cables, matching `flight_controller/tvc_controller.ino`. The CAD's
`flight_computer`/`imu_breakout` parts are sized to an ESP32-DevKitC footprint (55×28 mm) and a
typical small MPU6050 breakout (20×15 mm) as placeholders for this phase.

**Phase 2 (later) — custom PCB:** once phase-1 wiring/pinout is proven on the bench and in flight,
fold the ESP32 + IMU + servo headers + power regulation into one board and order it fab+assembled
(no soldering) from a service like JLCPCB/PCBWay assembly. Deliberately not designed yet — the
pin map and sensor choice are still "hypothetical" placeholders until phase-1 bring-up settles them.

### Recovery bay (`recovery_bulkhead`, above the avionics bay)

A second deck (`recovery_bulkhead`, 156 mm OD) sits on its own standoffs well above the TVC
avionics bay — physically separated, with no electrical connection between the two bays. It
carries `recovery_altimeter` (a barometric altimeter board), `ematch_terminals` (2 screw-terminal
posts for the drogue/main e-matches), and `chute_pack` (a simplified cylindrical stand-in for the
folded parachute + shock cord — model your actual chute's packed volume here before sizing the
body tube section). See §4 below for why this bay's electronics are a separate board from the TVC
computer, and the firmware that goes with it.

## 2. Simulation (`sim/TvcListener.java`, `sim/TvcDemo.java`)

OpenRocket's simulator has no native vectored-thrust model — thrust is always axial. `TvcListener`
works around that by injecting the **equivalent corrective pitching/yawing moment** each step
(`moment = thrust * sin(commanded gimbal angle) * leverArm`, the same moment a real gimbaled nozzle
would produce) into OpenRocket's `Cm`/`Cyaw` aerodynamic coefficients, via the public
`AbstractSimulationListener.postAerodynamicCalculation` hook. Control law: rate-damped proportional
on angle-of-attack, split into pitch/yaw planes the same way OpenRocket itself does (`aoa*cos(theta)`,
`aoa*sin(theta)`), using the sim's own body pitch/yaw rates for damping.

This is a stand-in for "what would a gimbal + autopilot do here", not a certified 6DOF TVC model —
the lever arm is frozen at the ignition-time CG (real CG moves as propellant burns), and the
Cm/Cyaw sign convention is assumed from standard Barrowman decomposition, not verified against
OpenRocket's source. **If a test run shows AoA growing instead of shrinking under TVC, the sign is
backwards for this OpenRocket build — flip it in `applyCorrection`** (`postAerodynamicCalculation`).

Compiled and smoke-tested against OpenRocket 24.12 (same version flitetest-src/tools/FliteTest.java
uses) with the bundled "A simple model rocket.ork" example: it builds clean, runs both a passive and
a TVC-controlled simulation, and the TVC run showed reduced drift and apogee (added drag/moment from
the active corrections), as expected. One known rough edge: the demo's reported "max AoA" covers the
*whole* flight including the ballistic/tumbling descent (where TVC has no authority, since there's no
thrust to vector) — for a fair boost-phase-only comparison, restrict the AoA scan in `TvcDemo.run()`
to the motor's burn time.

Build and run locally (not wired into CI — this is deliberately a manual, local-only tool):
```bash
curl -fsSL -o OpenRocket.jar https://github.com/openrocket/openrocket/releases/download/release-24.12/OpenRocket-24.12.jar
cd flitetest-src/tvc/sim
javac -nowarn -cp ../../../../OpenRocket.jar -d classes TvcListener.java TvcDemo.java
java -Xmx2g -Djava.awt.headless=true -cp "classes;../../../../OpenRocket.jar" TvcDemo your_rocket.ork out_dir 10 2.0 0.6 5
#                                                                              ^rocket  ^outDir ^wind_kt ^Kp ^Kd ^maxDeflDeg
```
Writes `out_dir/summary.txt` (passive vs. TVC apogee/drift/max AoA) and `out_dir/tvc_control_log.csv`
(per-step AoA, thrust, commanded pitch/yaw deflection — plot it to see the controller working).

## 3. Flight computer (`flight_controller/tvc_controller.ino`)

Targets an **ESP32 dev board** (3.3V logic — see the file header for the servo/IMU wiring notes
and why the ESP32Servo library is needed instead of the AVR `Servo.h`). Power the two gimbal
servos from a separate 5-6V BEC/battery rail (the `battery` part on the deck), grounds common with
the ESP32 — never off the ESP32's own 3.3V/5V pin, which servo stall current will brown out.

MPU6050 IMU → complementary filter for tilt → the same rate-damped proportional
law as the simulator → two gimbal servos. Phase state machine (`IDLE → ARMED → BURNOUT → SAFE`)
arms on a launch accel spike, disables correction once the motor burns out (so the gimbal doesn't
flail uselessly once there's no thrust to vector), and fails safe (centers and latches off) if the
IMU drops out or the rocket tumbles past a sane attitude. Tune `KP`/`KD`/`MAX_DEFLECTION_DEG` from
logged flight data — the simulator's gains are a starting point, not a guarantee, since the sim's
leverArm/Cm-Cyaw approximation and the real airframe won't match exactly.

**Ground-test the gimbal and servo linkage by hand (and the control loop on a bench, rocket
clamped down) before ever putting this on a pad.** This is a from-scratch amateur TVC stack, not
a reviewed flight-safety-critical system — treat it accordingly.

## 4. Recovery: dual-deploy altimeter (`flight_controller/recovery_altimeter.ino`)

**On a SEPARATE board, MCU, and battery from the TVC computer** — matching the CAD's
`recovery_bulkhead`, which physically isolates this bay from the TVC avionics bay with no shared
wiring. This is deliberate: a bug, brownout, or crash in the experimental TVC control loop must
never be able to reach the ejection charges. The altimeter does one job — barometric apogee
detection fires the drogue, a set AGL altitude on the way down fires the main — with its own arm
switch, continuity check, and MOSFET-driven (never direct-GPIO) e-match outputs. A backup timer
fires the drogue anyway if apogee detection doesn't trigger within `BACKUP_APOGEE_TIMEOUT_MS`,
matching how most commercial dual-deploy altimeters add a second chance.

**Strongly consider a proven COTS altimeter (PerfectFlite StratoLogger, Eggtimer Quark/Proton,
MissileWorks RRC3, etc.) for real flights** — either instead of this board, or as the second,
independent deployment channel alongside it (standard practice: two independent altimeters, each
wired to its own charge, is how most dual-deploy high-power flights are actually done). Live pyro
charges that misfire or fail to fire can injure people and destroy the airframe. If you do fly
this DIY board: ground-test every charge with the igniter removed from the BP first, bench-test
the apogee/main logic against a pressure-pot or a simulated descent profile, and never work near a
wired charge without shorting the e-match leads until you're ready to arm on the pad.

## 5. Ground station: ESP32 → Raspberry Pi 5 telemetry (`ground_station/pi5_lora_ground_station.py`)

**The Pi5 stays on the ground — it does not fly.** The ESP32 is the only thing onboard the rocket;
it flies and controls the gimbal completely autonomously whether or not the Pi5, the radio link, or
anyone on the ground is even paying attention. This is a one-way **telemetry downlink only** — the
ground station never transmits anything back up, so there's no "someone on the ground flies the
rocket by radio" failure mode and no uplink command path to secure. Losing the link mid-flight
costs you live data, nothing else.

**Link:** a cheap SX1276/77/78-class LoRa radio module (e.g. "RA-02"/"RFM95") on each end — much
longer range and far more reliable through a changing rocket orientation than the ESP32's built-in
WiFi, which is the usual reason amateur rocketry telemetry uses LoRa/sub-GHz radios instead.
`tvc_controller.ino` sends a compact ~20-byte packet (timestamp, flight phase, pitch/yaw tilt,
commanded deflections, axial accel) at 10 Hz over an **async, non-blocking** radio call
(`LoRa.endPacket(true)`) — the control loop must never be allowed to stall waiting on radio airtime,
so telemetry TX is strictly best-effort and silently does nothing if the module isn't wired up.

**Pi5 side:** `pi5_lora_ground_station.py` is a from-scratch, dependency-light SX127x driver
(straight SPI register access, same register-level style as the IMU/altimeter code — no flaky
Python LoRa package to chase) that receives packets over the Pi5's hardware SPI0 header, logs them
to CSV, and prints a live one-line readout with signal strength. Needs `pip install spidev gpiozero
lgpio` and SPI enabled (`raspi-config` → Interface Options → SPI). **Use gpiozero with the lgpio
backend, not the classic RPi.GPIO package** — RPi.GPIO doesn't reliably support the Pi5's newer RP1
GPIO chip. Full wiring table and the matching `LORA_FREQUENCY_HZ`/region note are in the script's
own header — the two ends must agree on frequency (915 MHz US / 868 MHz EU / 433 MHz elsewhere) or
nothing arrives and it won't look like an error, just silence.
