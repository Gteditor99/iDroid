// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;
import java.util.Arrays;
import java.util.List;

public class GpuDriverTest {
    private static void checkAttempt(Gpu.Attempt a, Gpu.Driver driver, boolean small, boolean adapt, Gpu.Probe mode) {
        if (a.driver != driver || a.small != small || a.adapt != adapt || a.probe != mode)
            throw new AssertionError(a.name() + " / small=" + a.small + " / " + a.probe);
    }

    private static void checkAttempts() {
        List<Gpu.Driver> system = Arrays.asList(Gpu.Driver.SYSTEM);
        List<Gpu.Driver> bundled = Arrays.asList(Gpu.Driver.TURNIP, Gpu.Driver.SYSTEM, Gpu.Driver.PANVK);
        // All normal drivers, in the requested order, before any small-floor attempt.
        List<Gpu.Attempt> phone = Gpu.attempts(Device.PHONE, bundled, true, false);
        checkAttempt(phone.get(0), Gpu.Driver.TURNIP, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(1), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(phone.get(2), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(phone.get(3), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(phone.get(4), Gpu.Driver.TURNIP, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(5), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(phone.get(6), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        // A package without the shim retains the wallpaper and camera path.
        List<Gpu.Attempt> bare = Gpu.attempts(Device.PHONE, system, false, false);
        if (bare.size() != 2) throw new AssertionError("unexpected attempt without shim");
        checkAttempt(bare.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(Gpu.attempts(Device.PHONE, system, true, true).get(0),
                Gpu.Driver.SYSTEM, false, false, Gpu.Probe.APPS);
        // Drawing on the CPU is a developer's: no attempt that leaves iOS to it otherwise.
        List<Gpu.Attempt> gpuOnly = Gpu.attempts(Device.PHONE, bundled, true, false, false);
        if (gpuOnly.size() != 5) throw new AssertionError("attempts without CPU drawing");
        for (Gpu.Attempt a : gpuOnly)
            if (a.probe.cpuRendering()) throw new AssertionError(a.name() + " draws on the CPU");
        if (Gpu.attempts(Device.PHONE, bundled, true, false, true).size() != phone.size())
            throw new AssertionError("attempts with CPU drawing allowed");
        List<Gpu.Attempt> watch = Gpu.attempts(Device.WATCH, system, true, false);
        checkAttempt(watch.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.APPS);
        checkAttempt(watch.get(2), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        List<Gpu.Attempt> pad = Gpu.attempts(Device.PAD, system, false, false);
        if (pad.size() != 2) throw new AssertionError("iPad without adapter");
        checkAttempt(pad.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
        checkAttempt(pad.get(1), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        // An app-capable driver still wins over wallpaper-only acceleration.
        List<Gpu.Attempt> adapted = Gpu.attempts(Device.PAD, system, true, false);
        if (adapted.size() != 3) throw new AssertionError("iPad with adapter");
        checkAttempt(adapted.get(1), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);
        checkAttempt(adapted.get(2), Gpu.Driver.SYSTEM, true, false, Gpu.Probe.SERVICES);
        checkAttempt(Gpu.attempts(Device.MAC, system, true, false).get(1),
                Gpu.Driver.SYSTEM, true, true, Gpu.Probe.YES);

        // Remembered small/adapt attempts jump ahead of full-floor probes on the next boot.
        List<Gpu.Attempt> panvkSmall = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM, Gpu.Driver.TURNIP), true, false);
        Gpu.promoteRemembered(panvkSmall, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(panvkSmall.get(0), Gpu.Driver.PANVK, true, false, Gpu.Probe.EXPERIMENTAL);
        checkAttempt(panvkSmall.get(1), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> systemAdapt = Gpu.attempts(Device.PHONE, system, true, false);
        Gpu.promoteRemembered(systemAdapt, Arrays.asList("system", "current", "adapt"), "current");
        checkAttempt(systemAdapt.get(0), Gpu.Driver.SYSTEM, true, true, Gpu.Probe.APPS);

        // Stale stamps or an explicit/preferred driver ahead of the saved one are not overridden.
        List<Gpu.Attempt> stale = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.PANVK, Gpu.Driver.SYSTEM), true, false);
        Gpu.promoteRemembered(stale, Arrays.asList("panvk", "old", "small"), "current");
        checkAttempt(stale.get(0), Gpu.Driver.PANVK, false, false, Gpu.Probe.EXPERIMENTAL);

        List<Gpu.Attempt> overridden = Gpu.attempts(Device.PHONE,
                Arrays.asList(Gpu.Driver.SYSTEM, Gpu.Driver.PANVK), true, false);
        Gpu.promoteRemembered(overridden, Arrays.asList("panvk", "current", "small"), "current");
        checkAttempt(overridden.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);

        // A transient startup timeout does not persist a reduced mode, so the next boot
        // retries the full floor and recovers once the temporary failure clears.
        Gpu.Attempt adaptedAttempt = systemAdapt.get(0);
        if (!Gpu.formatRecord(adaptedAttempt, "current", true).equals("system\ncurrent\nadapt\n"))
            throw new AssertionError("expected persisted adapt mode");
        String afterTimeout = Gpu.formatRecord(adaptedAttempt, "current", false);
        if (!afterTimeout.equals("system\ncurrent\n"))
            throw new AssertionError("timeout must not persist reduced mode: " + afterTimeout);
        List<Gpu.Attempt> recovered = Gpu.attempts(Device.PHONE, system, true, false);
        Gpu.promoteRemembered(recovered, Arrays.asList(afterTimeout.trim().split("\n")), "current");
        checkAttempt(recovered.get(0), Gpu.Driver.SYSTEM, false, false, Gpu.Probe.YES);
    }

    public static void main(String[] args) throws Exception {
        checkAttempts();
        // At 8 GB there is no memory warning. The CPU result alone keeps the notice.
        if (!Gpu.Probe.SERVICES.cpuRendering() || !Gpu.Probe.NO_HOST.cpuRendering()
                || !Gpu.Probe.REFUSED.cpuRendering() || Gpu.Probe.YES.cpuRendering()
                || Gpu.Probe.EXPERIMENTAL.cpuRendering()
                || Gpu.Probe.APPS.cpuRendering()) throw new AssertionError("CPU performance notice");
        File home = Files.createTempDirectory("gpu-driver").toFile();
        File driver = new File(home, "gpu-driver"), log = new File(home, "gpu-host.log");
        File isp = new File(home, "root/System/Library/MediaCapture/ISP.mediacapture");
        try {
            List<String> expected = new java.util.ArrayList<>(Arrays.asList(
                    "--gpu", "@dev.idroid.panel.gpu", "--gpu-only", "MercuryPosterExtension",
                    "--gpu-only", "CollectionsPoster"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("no ISP");
            List<String> noCapture = Arrays.asList("--gpu", "@dev.idroid.panel.gpu",
                    "--gpu-not", "cameracaptured");
            if (!Gpu.serviceOptions(home, false, true).equals(noCapture)) throw new AssertionError("no ISP, full");
            Files.createDirectories(isp.getParentFile().toPath());
            Files.createFile(isp.toPath());
            if (!Gpu.serviceOptions(home, true, false).equals(expected)) throw new AssertionError("off, restricted");
            if (!Gpu.serviceOptions(home, false, false).equals(noCapture)) throw new AssertionError("off, full");
            if (!Gpu.serviceOptions(home, false, true).equals(Arrays.asList("--gpu", "@dev.idroid.panel.gpu")))
                throw new AssertionError("on again, full");
            expected.addAll(Arrays.asList("--gpu-only", "cameracaptured"));
            if (!Gpu.serviceOptions(home, true, true).equals(expected)) throw new AssertionError("ISP preview");
            if (!Gpu.preferTurnip(null, "current", Device.PHONE, true)) throw new AssertionError("unstamped null home");
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("unstamped soc");
            Files.write(driver.toPath(), Arrays.asList("system", "old"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("upgrade from old system stamp");
            Files.write(driver.toPath(), Arrays.asList("system", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE, true)) throw new AssertionError("explicit system overrides soc");
            if (Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("no log");
            Files.write(log.toPath(), Arrays.asList("reims-vgpu: device lost (rt-device-lost)"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost GPU");
            if (Gpu.preferTurnip(home, "new", Device.MAC)) throw new AssertionError("update");
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("phone");
            Files.write(driver.toPath(), Arrays.asList("turnip", "current"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered");
            Files.write(driver.toPath(), Arrays.asList("turnip", "current", "small"));
            if (!Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("remembered small");
            Files.write(driver.toPath(), Arrays.asList("system", "current", "adapt"));
            if (!Gpu.preferTurnip(home, "current", Device.MAC)) throw new AssertionError("lost adapted GPU");
            Files.write(driver.toPath(), Arrays.asList("panvk", "current"));
            if (Gpu.preferTurnip(home, "current", Device.PHONE)) throw new AssertionError("panvk");
            List<String> trace = Arrays.asList("-v", "--trace-frames", "--env", "M2V_TRACE_PASSES=16");
            if (!Gpu.hostFlags(home).equals(trace)) throw new AssertionError("missing gpu-host.args");
            if (!Gpu.needsIdentityPanel(Device.PAD, null))
                throw new AssertionError("iPad must wait for identity before GPU mode");
            if (!Gpu.needsIdentityPanel(Device.PHONE, null))
                throw new AssertionError("phone without display must wait for identity");
            if (Gpu.needsIdentityPanel(Device.PHONE, new PhoneDisplay(390, 3)))
                throw new AssertionError("phone with PhoneDisplay should overlap GPU startup");
            if (Gpu.needsIdentityPanel(Device.WATCH, null))
                throw new AssertionError("watch does not read identity panel");
            if (Gpu.needsIdentityPanel(Device.MAC, null))
                throw new AssertionError("mac does not read identity panel");
            File argsFile = new File(home, "gpu-host.args");
            try {
                Files.write(argsFile.toPath(), Arrays.asList(""));
                if (!Gpu.hostFlags(home).equals(trace)) throw new AssertionError("empty gpu-host.args");
                Files.write(argsFile.toPath(), Arrays.asList("--trace", "--no-frame-hint"));
                List<String> flags = new java.util.ArrayList<>(trace);
                flags.addAll(Arrays.asList("--trace", "--no-frame-hint"));
                if (!Gpu.hostFlags(home).equals(flags)) throw new AssertionError("populated gpu-host.args");
            } finally {
                Files.deleteIfExists(argsFile.toPath());
            }
        } finally {
            for (File f = isp; !f.equals(home); f = f.getParentFile()) Files.deleteIfExists(f.toPath());
            Files.deleteIfExists(log.toPath());
            Files.deleteIfExists(driver.toPath());
            Files.delete(home.toPath());
        }
    }
}
