// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.os.BatteryManager;
import android.os.Build;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Log;

import java.io.File;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Every 5 seconds, one logcat line of what the phone spends: the battery's current and
 * voltage, its temperature, Android's thermal status and headroom, and the CPU time each
 * process this app can see (the app, ikernel, gpu-host and iOS's processes) used since the
 * last line. For measuring heat and battery use; the lines start "power:".
 */
final class PowerLog {
    private static final String TAG = "iDroid";
    private static final long PERIOD_MS = 5000;
    private static boolean started;

    private final Context app;
    private final BatteryManager battery;
    private final PowerManager power;
    private final Map<Integer, Long> lastTicks = new HashMap<>();
    private long lastAt;

    private PowerLog(Context c) {
        app = c;
        battery = c.getSystemService(BatteryManager.class);
        power = c.getSystemService(PowerManager.class);
    }

    static synchronized void start(Context c) {
        if (started) return;
        started = true;
        PowerLog log = new PowerLog(c.getApplicationContext());
        Thread t = new Thread(log::run, "power-log");
        t.setDaemon(true);
        t.setPriority(Thread.MIN_PRIORITY);
        t.start();
    }

    private void run() {
        while (true) {
            try {
                line();
            } catch (Throwable e) {
                Log.w(TAG, "power: cannot read", e);
            }
            SystemClock.sleep(PERIOD_MS);
        }
    }

    private void line() {
        Intent now = app.registerReceiver(null, new IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        int mv = now == null ? 0 : now.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0);
        int temp = now == null ? 0 : now.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0);
        int plugged = now == null ? 0 : now.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        int level = battery.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
        int ua = battery.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW);
        long mw = ua == Integer.MIN_VALUE ? 0 : Math.abs((long) ua) * mv / 1_000_000L;
        int thermal = Build.VERSION.SDK_INT >= 29 ? power.getCurrentThermalStatus() : -1;
        float headroom = Build.VERSION.SDK_INT >= 30 ? power.getThermalHeadroom(0) : Float.NaN;

        long at = SystemClock.elapsedRealtime();
        long span = lastAt == 0 ? 0 : at - lastAt;
        lastAt = at;
        List<String> top = new ArrayList<>();
        long totalMs = cpu(span, top);

        StringBuilder b = new StringBuilder("power: ");
        b.append("at_ms=").append(at)
                .append(" level=").append(level)
                .append(" plugged=").append(plugged)
                .append(" ua=").append(ua)
                .append(" mv=").append(mv)
                .append(" mw=").append(mw)
                .append(" batt_c=").append(temp / 10).append('.').append(Math.abs(temp % 10))
                .append(" thermal=").append(thermal)
                .append(" headroom=").append(Float.isNaN(headroom) ? "na" : String.format(java.util.Locale.ROOT, "%.2f", headroom))
                .append(" screen=").append(power.isInteractive() ? "on" : "off")
                .append(" span_ms=").append(span)
                .append(" cpu_ms=").append(totalMs);
        for (String s : top) b.append(' ').append(s);
        Log.i(TAG, b.toString());
    }

    /** CPU ms each visible process used since the last call; the 8 largest go in `top`. */
    private long cpu(long span, List<String> top) {
        File[] dirs = new File("/proc").listFiles();
        if (dirs == null) return -1;
        Map<Integer, Long> ticks = new HashMap<>();
        Map<Integer, String> names = new HashMap<>();
        for (File d : dirs) {
            String n = d.getName();
            if (n.isEmpty() || !Character.isDigit(n.charAt(0))) continue;
            try {
                String stat = new String(Files.readAllBytes(new File(d, "stat").toPath()), StandardCharsets.US_ASCII);
                int open = stat.indexOf('('), close = stat.lastIndexOf(')');
                if (open < 0 || close < open) continue;
                String[] f = stat.substring(close + 2).split(" ");
                // After the name: state(0) ... utime(11) stime(12), in clock ticks (100 Hz).
                long t = Long.parseLong(f[11]) + Long.parseLong(f[12]);
                int pid = Integer.parseInt(n);
                ticks.put(pid, t);
                names.put(pid, stat.substring(open + 1, close).replace(' ', '_'));
            } catch (Exception ignored) {
                // Gone, or not ours to read.
            }
        }
        long total = 0;
        List<long[]> used = new ArrayList<>();
        for (Map.Entry<Integer, Long> e : ticks.entrySet()) {
            Long was = lastTicks.get(e.getKey());
            long d = was == null ? 0 : e.getValue() - was;
            if (d <= 0) continue;
            total += d;
            used.add(new long[]{d, e.getKey()});
        }
        lastTicks.clear();
        lastTicks.putAll(ticks);
        if (span == 0) return 0;
        used.sort((x, y) -> Long.compare(y[0], x[0]));
        for (int i = 0; i < used.size() && i < 8; i++) {
            long[] u = used.get(i);
            top.add(names.get((int) u[1]) + "[" + u[1] + "]=" + u[0] * 10);
        }
        return total * 10;
    }
}
