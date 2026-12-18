import info.openrocket.core.startup.OpenRocketCore;
import info.openrocket.core.file.GeneralRocketLoader;
import info.openrocket.core.document.OpenRocketDocument;
import info.openrocket.core.document.Simulation;
import info.openrocket.core.simulation.*;
import info.openrocket.core.models.wind.WindModelType;
import java.io.*;

/**
 * Learning-only demo: runs the SAME rocket and wind twice (once passively stable, once with
 * TvcListener's closed-loop gimbal correction) and reports max angle-of-attack and landing drift
 * for both, so you can see what active TVC would buy you. Not part of the flitetest site pipeline,
 * not TARC-legal, not a substitute for flight testing a real gimbal.
 *
 * Usage: TvcDemo rocket.ork outDir [wind_kt=10] [kp=2.0] [kd=0.6] [maxDeflectionDeg=5]
 */
public class TvcDemo {
    public static void main(String[] a) throws Exception {
        String ork = a[0], outDir = a[1];
        double windKt = a.length > 2 ? Double.parseDouble(a[2]) : 10;
        double kp = a.length > 3 ? Double.parseDouble(a[3]) : 2.0;
        double kd = a.length > 4 ? Double.parseDouble(a[4]) : 0.6;
        double maxDeflDeg = a.length > 5 ? Double.parseDouble(a[5]) : 5.0;

        OpenRocketCore.initialize(new info.openrocket.core.plugin.PluginModule(), new com.google.inject.AbstractModule() {
            protected void configure() {
                bind(info.openrocket.core.database.ComponentPresetDao.class).to(info.openrocket.core.database.ComponentPresetDatabase.class);
            }
        });
        Thread.sleep(300);
        GeneralRocketLoader loader = new GeneralRocketLoader(new File(ork));
        OpenRocketDocument doc = loader.load();
        var rocket = doc.getRocket();
        if (doc.getSimulations().isEmpty()) doc.addSimulation(new Simulation(doc, rocket));
        Simulation base = doc.getSimulations().get(0);

        System.out.printf("Wind %.1f kt, Kp=%.2f Kd=%.2f maxDefl=%.1f deg%n", windKt, kp, kd, maxDeflDeg);
        Result passive = run(base, windKt, null);
        TvcListener tvc = new TvcListener(kp, kd, maxDeflDeg);
        Result active = run(base, windKt, tvc);

        System.out.printf("PASSIVE : max AoA %.2f deg, apogee %.1f m, drift %.1f m%n", passive.maxAoaDeg, passive.apogee, passive.drift);
        System.out.printf("TVC     : max AoA %.2f deg, apogee %.1f m, drift %.1f m%n", active.maxAoaDeg, active.apogee, active.drift);

        new File(outDir).mkdirs();
        try (PrintWriter w = new PrintWriter(new FileWriter(outDir + "/tvc_control_log.csv"))) { w.print(tvc.csv()); }
        try (PrintWriter w = new PrintWriter(new FileWriter(outDir + "/summary.txt"))) {
            w.printf("wind_kt=%.1f kp=%.2f kd=%.2f max_deflection_deg=%.1f%n", windKt, kp, kd, maxDeflDeg);
            w.printf("passive: max_aoa_deg=%.2f apogee_m=%.1f drift_m=%.1f%n", passive.maxAoaDeg, passive.apogee, passive.drift);
            w.printf("tvc:     max_aoa_deg=%.2f apogee_m=%.1f drift_m=%.1f%n", active.maxAoaDeg, active.apogee, active.drift);
        }
        System.out.println("Wrote " + outDir + "/summary.txt and tvc_control_log.csv");
    }

    static class Result { double maxAoaDeg, apogee, drift; }

    static Result run(Simulation base, double windKt, TvcListener listener) throws Exception {
        Simulation sim = base.copy();
        SimulationOptions o = sim.getOptions();
        o.setWindModelType(WindModelType.AVERAGE);
        o.setWindSpeedAverage(windKt * 0.514444);
        o.setWindTurbulenceIntensity(0.10);
        o.setWindDirection(Math.toRadians(270));
        if (listener != null) sim.simulate(listener); else sim.simulate();
        FlightData fd = sim.getSimulatedData();
        FlightDataBranch b = fd.getBranch(0);
        var aoa = b.get(FlightDataType.TYPE_AOA);
        var x = b.get(FlightDataType.TYPE_POSITION_X);
        var y = b.get(FlightDataType.TYPE_POSITION_Y);
        double maxAoa = 0;
        for (double v : aoa) if (!Double.isNaN(v)) maxAoa = Math.max(maxAoa, Math.abs(v));
        Result r = new Result();
        r.maxAoaDeg = Math.toDegrees(maxAoa);
        r.apogee = fd.getMaxAltitude();
        int n = x.size();
        r.drift = Math.hypot(x.get(n - 1), y.get(n - 1));
        return r;
    }
}
