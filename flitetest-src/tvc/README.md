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
             tvc_controller.ino Arduino flight computer: IMU -> PD law -> 2 gimbal servos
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

Arduino sketch: MPU6050 IMU → complementary filter for tilt → the same rate-damped proportional
law as the simulator → two gimbal servos. Phase state machine (`IDLE → ARMED → BURNOUT → SAFE`)
arms on a launch accel spike, disables correction once the motor burns out (so the gimbal doesn't
flail uselessly once there's no thrust to vector), and fails safe (centers and latches off) if the
IMU drops out or the rocket tumbles past a sane attitude. Tune `KP`/`KD`/`MAX_DEFLECTION_DEG` from
logged flight data — the simulator's gains are a starting point, not a guarantee, since the sim's
leverArm/Cm-Cyaw approximation and the real airframe won't match exactly.

**Ground-test the gimbal and servo linkage by hand (and the control loop on a bench, rocket
clamped down) before ever putting this on a pad.** This is a from-scratch amateur TVC stack, not
a reviewed flight-safety-critical system — treat it accordingly.
