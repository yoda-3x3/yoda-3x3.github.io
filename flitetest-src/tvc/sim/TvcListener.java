import info.openrocket.core.aerodynamics.AerodynamicForces;
import info.openrocket.core.aerodynamics.FlightConditions;
import info.openrocket.core.masscalc.MassCalculator;
import info.openrocket.core.rocketcomponent.FlightConfiguration;
import info.openrocket.core.simulation.SimulationStatus;
import info.openrocket.core.simulation.exception.SimulationException;
import info.openrocket.core.simulation.listeners.AbstractSimulationListener;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * Approximate closed-loop thrust-vectoring listener for OpenRocket's simulator.
 *
 * OpenRocket has no native vectored-thrust model (thrust is purely axial), so this
 * listener instead injects an equivalent corrective pitching/yawing moment into the
 * aerodynamic coefficients each step: moment = thrust * sin(commanded gimbal angle) * leverArm,
 * where leverArm is the (fixed, ignition-time) distance from the gimbal pivot to the CG.
 * That is the same moment a real gimbaled nozzle would produce, so this is a reasonable
 * stand-in for "what would a gimbal + autopilot do here" -- it is NOT a substitute for a
 * proper motion-based 6DOF TVC model, and nothing here is certified for or legal in TARC
 * (active guidance/control is banned there). Treat this as a learning/demo tool only.
 *
 * Control law: a simple rate-damped proportional controller on angle-of-attack, run
 * independently in the pitch-plane and yaw-plane components of AoA (OpenRocket's own
 * decomposition: aoa_pitch = AOA*cos(theta), aoa_yaw = AOA*sin(theta)), using the
 * simulator's body pitch/yaw rates for damping (so no extra differentiation needed):
 *
 *   delta = clamp(-(Kp * aoa_component + Kd * rate_component), -maxDeflectionRad, +maxDeflectionRad)
 *
 * If a run makes AoA grow instead of shrink, the sign convention of Cm/Cyaw in this
 * OpenRocket build is opposite to what's assumed here -- flip the sign in applyCorrection().
 */
public class TvcListener extends AbstractSimulationListener {
    public final double kp, kd, maxDeflectionRad;
    public final double minControlVelocity = 5.0; // m/s; below this, dynamic pressure is too small/noisy to trust
    private double leverArm = Double.NaN; // m, gimbal pivot -> CG distance at ignition, frozen for the whole burn
    private FlightConditions lastConditions;
    public final List<double[]> log = new ArrayList<>(); // [t, aoa_deg, thrust_N, pitch_defl_deg, yaw_defl_deg]

    /** @param kp rad of commanded gimbal deflection per rad of AoA
     *  @param kd rad of commanded gimbal deflection per rad/s of body rate
     *  @param maxDeflectionDeg servo/gimbal mechanical travel limit (match the physical mount, e.g. 5-7 deg) */
    public TvcListener(double kp, double kd, double maxDeflectionDeg) {
        this.kp = kp;
        this.kd = kd;
        this.maxDeflectionRad = Math.toRadians(maxDeflectionDeg);
    }

    @Override
    public void startSimulation(SimulationStatus status) throws SimulationException {
        FlightConfiguration fc = status.getConfiguration();
        double gimbalX = Double.NaN;
        for (var mc : status.getActiveMotors()) {
            var mount = (info.openrocket.core.rocketcomponent.RocketComponent) mc.getMount();
            double aft = mount.getComponentLocations()[0].x + mount.getLength();
            if (Double.isNaN(gimbalX) || aft > gimbalX) gimbalX = aft; // gimbal pivot ~ aft end of the motor mount
        }
        double cgX = MassCalculator.calculateLaunch(fc).getCM().x;
        leverArm = Double.isNaN(gimbalX) ? 0.3 : Math.abs(gimbalX - cgX);
    }

    @Override
    public FlightConditions postFlightConditions(SimulationStatus status, FlightConditions conditions) {
        lastConditions = conditions; // cache this step's AoA/theta/rates/refs for use in postAerodynamicCalculation
        return conditions;
    }

    @Override
    public AerodynamicForces postAerodynamicCalculation(SimulationStatus status, AerodynamicForces forces) throws SimulationException {
        if (lastConditions == null || lastConditions.getVelocity() < minControlVelocity) return forces;

        double thrust = 0;
        for (var mc : status.getActiveMotors()) thrust += mc.getThrust(status.getSimulationTime());
        if (thrust <= 0) return forces; // no corrective authority once the motor has burned out

        double aoa = lastConditions.getAOA(), theta = lastConditions.getTheta();
        double aoaPitch = aoa * Math.cos(theta), aoaYaw = aoa * Math.sin(theta);
        double rho = lastConditions.getAtmosphericConditions().getDensity();
        double v = lastConditions.getVelocity();
        double q = 0.5 * rho * v * v;
        double sref = lastConditions.getRefArea(), lref = lastConditions.getRefLength();
        if (q <= 0 || sref <= 0 || lref <= 0) return forces;

        double deflPitch = clamp(-(kp * aoaPitch + kd * lastConditions.getPitchRate()), maxDeflectionRad);
        double deflYaw = clamp(-(kp * aoaYaw + kd * lastConditions.getYawRate()), maxDeflectionRad);
        double momentPitch = thrust * Math.sin(deflPitch) * leverArm;
        double momentYaw = thrust * Math.sin(deflYaw) * leverArm;

        forces.setCm(forces.getCm() + momentPitch / (q * sref * lref));
        forces.setCyaw(forces.getCyaw() + momentYaw / (q * sref * lref));

        log.add(new double[]{status.getSimulationTime(), Math.toDegrees(aoa), thrust, Math.toDegrees(deflPitch), Math.toDegrees(deflYaw)});
        return forces;
    }

    private static double clamp(double v, double lim) { return Math.max(-lim, Math.min(lim, v)); }

    public String csv() {
        StringBuilder sb = new StringBuilder("t,aoa_deg,thrust_n,pitch_defl_deg,yaw_defl_deg\n");
        for (double[] r : log) sb.append(String.format(Locale.US, "%.3f,%.3f,%.2f,%.3f,%.3f%n", r[0], r[1], r[2], r[3], r[4]));
        return sb.toString();
    }
}
