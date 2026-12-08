package com.winlator.star.core;

import android.content.Context;
import android.content.SharedPreferences;
import android.media.MediaScannerConnection;
import android.os.Build;
import android.os.Environment;
import android.os.SystemClock;
import android.util.Log;
import android.view.Display;
import android.view.WindowManager;

import java.io.File;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Date;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * "On-screen controls" log (Settings › Log Manager, on by default in this build): how much the
 * touch controls cost while a game runs, for testers to send in. One file per game launch in
 * {@code Download/Bannerlator/osc-logs/}, rewritten every {@link #FLUSH_MS} so a session cut short
 * still leaves it, and registered with the media index so a file picker (Discord, mail) finds it.
 *
 * <p>The key numbers: the game's FPS while the controls are being touched vs not, per drawing mode
 * (Classic / Fast / In game picture), so switching modes in-game gives an A/B in one session; and
 * the overlay's own cost (draws per second, time per draw, controls recorded vs reused, stick
 * updates sent vs skipped as unchanged).
 *
 * <p>Nothing runs while the switch is off: {@link #begin} leaves no recorder and every static entry
 * point returns at its first null check. Counters are touched on the UI thread only (touch, draw,
 * the activity's sampler); the file is written on a background thread from a snapshot.
 */
public final class OscPerfLog {
    private static final String TAG = "OscPerfLog";
    public static final String PREF_KEY = "enable_osc_logs";
    public static final boolean PREF_DEFAULT = true;
    public static final String FOLDER = "osc-logs";
    private static final int KEEP_FILES = 30;
    public static final long FLUSH_MS = 15_000L;
    /** A sample counts as "touching" when a control was touched within this long before it. */
    private static final long TOUCH_WINDOW_MS = 300L;
    private static final long ROW_MS = 10_000L;
    private static final int MAX_ROWS = 720; // two hours of 10-second rows

    private static volatile OscPerfLog active;
    private static final ExecutorService WRITER = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "osc-perf-log");
        t.setDaemon(true);
        return t;
    });

    /** Per drawing mode totals, so modes switched in one session compare side by side. */
    private static final class ModeStats {
        long draws, drawNs, drawNsMax, recorded, reused, elementInvalidates, subPixelSkips, knobMoves;
        long touchEvents, moveEvents, stickUpdates, stickDuplicateSkips;
        long idleSamples, touchSamples;
        double idleFps, touchFps;
        long ms;
    }

    private final long startWall = System.currentTimeMillis();
    private final long startUp = SystemClock.uptimeMillis();
    private final Map<String, String> setup = new LinkedHashMap<>();
    private final Map<String, ModeStats> modes = new LinkedHashMap<>();
    private final List<String> rows = new ArrayList<>();
    private final List<String> events = new ArrayList<>();
    private String mode = "fast";
    private long modeSinceUp = SystemClock.uptimeMillis();
    private long lastTouchUp = -1;
    private File file;
    private String game = "";

    // the 10-second row window
    private long rowStartUp = SystemClock.uptimeMillis();
    private final ModeStats row = new ModeStats();

    private OscPerfLog() {}

    // ---- session ---------------------------------------------------------------------------------

    /** Starts this launch's recorder when the Log Manager switch is on. */
    public static void begin(Context context, SharedPreferences prefs, String gameName, String drawMode) {
        active = null;
        if (prefs == null || !prefs.getBoolean(PREF_KEY, PREF_DEFAULT)) return;
        OscPerfLog log = new OscPerfLog();
        log.game = gameName != null ? gameName : "";
        log.mode = drawMode != null ? drawMode : "fast";
        log.file = newFile(log.game, log.startWall);
        log.setup.put("game", log.game);
        log.setup.put("device", Build.MANUFACTURER + " " + Build.MODEL);
        if (Build.VERSION.SDK_INT >= 31) log.setup.put("soc", Build.SOC_MANUFACTURER + " " + Build.SOC_MODEL);
        log.setup.put("android", Build.VERSION.RELEASE + " (API " + Build.VERSION.SDK_INT + ")");
        try {
            log.setup.put("app", com.winlator.star.BuildConfig.VERSION_NAME + " (" + context.getPackageName() + ")");
        } catch (Throwable ignored) {}
        try {
            WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            Display d = wm != null ? wm.getDefaultDisplay() : null;
            if (d != null) {
                float[] rates = new float[d.getSupportedModes().length];
                for (int i = 0; i < rates.length; i++) rates[i] = d.getSupportedModes()[i].getRefreshRate();
                log.setup.put("screen", String.format(Locale.ENGLISH, "%.0f Hz now, modes %s", d.getRefreshRate(), Arrays.toString(rates)));
            }
        } catch (Throwable ignored) {}
        log.setup.put("drawing mode at start", log.mode);
        active = log;
    }

    public static boolean isActive() {
        return active != null;
    }

    /** One line of the session's setup (profile, opacity, display backend, controller path ...). */
    public static void setup(String key, String value) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            log.setup.put(key, value);
        }
    }

    public static void event(String text) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            if (log.events.size() < 200) log.events.add(log.stamp() + "  " + text);
        }
    }

    /** The in-game menu switched the drawing mode. */
    public static void modeChanged(String newMode) {
        OscPerfLog log = active;
        if (log == null || newMode == null) return;
        synchronized (log) {
            if (newMode.equals(log.mode)) return;
            log.closeModeTime();
            log.events.add(log.stamp() + "  drawing mode " + log.mode + " -> " + newMode);
            log.mode = newMode;
        }
    }

    // ---- counters (UI thread) --------------------------------------------------------------------

    public static void touch(boolean move) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            log.lastTouchUp = SystemClock.uptimeMillis();
            ModeStats m = log.cur();
            m.touchEvents++;
            log.row.touchEvents++;
            if (move) { m.moveEvents++; log.row.moveEvents++; }
        }
    }

    /** One onDraw of the overlay, in any mode. */
    public static void draw(long ns) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            ModeStats m = log.cur();
            m.draws++; m.drawNs += ns; if (ns > m.drawNsMax) m.drawNsMax = ns;
            log.row.draws++; log.row.drawNs += ns; if (ns > log.row.drawNsMax) log.row.drawNsMax = ns;
        }
    }

    /** One Fast-mode frame: controls whose drawing ran again vs replayed. */
    public static void cacheDraw(int recorded, int reused, long ns) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            ModeStats m = log.cur();
            m.recorded += recorded; m.reused += reused;
            log.row.recorded += recorded; log.row.reused += reused;
        }
    }

    public static void elementInvalidate() {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            log.cur().elementInvalidates++;
            log.row.elementInvalidates++;
        }
    }

    public static void subPixelSkip() {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            log.cur().subPixelSkips++;
            log.row.subPixelSkips++;
        }
    }

    /** Fast mode: a held stick's knob view was moved (no overlay redraw). */
    public static void knobMove() {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            log.cur().knobMoves++;
            log.row.knobMoves++;
        }
    }

    /** A stick position reached the controller state ({@code sent}) or was skipped as unchanged. */
    public static void stickUpdate(boolean sent) {
        OscPerfLog log = active;
        if (log == null) return;
        synchronized (log) {
            ModeStats m = log.cur();
            if (sent) { m.stickUpdates++; log.row.stickUpdates++; }
            else { m.stickDuplicateSkips++; log.row.stickDuplicateSkips++; }
        }
    }

    /**
     * The activity's sampler (every 500 ms): the game's FPS now, bucketed by whether the controls
     * were touched in the last {@link #TOUCH_WINDOW_MS}. 0 = no frame lately (menu, loading): skipped.
     */
    public static void sampleFps(float fps) {
        OscPerfLog log = active;
        if (log == null) return;
        long now = SystemClock.uptimeMillis();
        synchronized (log) {
            if (fps > 0f) {
                boolean touching = log.lastTouchUp >= 0 && now - log.lastTouchUp <= TOUCH_WINDOW_MS;
                ModeStats m = log.cur();
                if (touching) { m.touchSamples++; m.touchFps += fps; log.row.touchSamples++; log.row.touchFps += fps; }
                else { m.idleSamples++; m.idleFps += fps; log.row.idleSamples++; log.row.idleFps += fps; }
            }
            if (now - log.rowStartUp >= ROW_MS) log.closeRow(now);
        }
    }

    // ---- writing ---------------------------------------------------------------------------------

    /** Rewrites the file now (background thread). */
    public static void flush(Context context) {
        OscPerfLog log = active;
        if (log == null) return;
        write(context, log);
    }

    /** Writes the final file and ends the recorder. */
    public static void finish(Context context) {
        OscPerfLog log = active;
        active = null;
        if (log == null) return;
        synchronized (log) {
            log.closeRow(SystemClock.uptimeMillis());
            log.events.add(log.stamp() + "  session end");
        }
        write(context, log);
    }

    private static void write(Context context, OscPerfLog log) {
        final String text;
        final File target;
        synchronized (log) {
            text = log.build();
            target = log.file;
        }
        if (target == null) return;
        final Context app = context != null ? context.getApplicationContext() : null;
        WRITER.execute(() -> {
            try {
                File dir = target.getParentFile();
                if (dir != null) dir.mkdirs();
                if (FileUtils.writeString(target, text) && app != null) {
                    MediaScannerConnection.scanFile(app, new String[]{target.getAbsolutePath()}, new String[]{"text/plain"}, null);
                }
                prune(dir);
            } catch (Throwable t) {
                Log.w(TAG, "write failed", t);
            }
        });
    }

    private static File newFile(String game, long wall) {
        File base = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "Bannerlator/" + FOLDER);
        String safe = game.replaceAll("[^A-Za-z0-9._ -]", "_").trim();
        if (safe.isEmpty()) safe = "game";
        if (safe.length() > 60) safe = safe.substring(0, 60);
        String when = new SimpleDateFormat("yyyy-MM-dd_HH-mm-ss", Locale.ENGLISH).format(new Date(wall));
        return new File(base, "osc-" + safe + "-" + when + ".txt");
    }

    private static void prune(File dir) {
        if (dir == null) return;
        File[] files = dir.listFiles((d, name) -> name.startsWith("osc-") && name.endsWith(".txt"));
        if (files == null || files.length <= KEEP_FILES) return;
        Arrays.sort(files, (a, b) -> Long.compare(a.lastModified(), b.lastModified()));
        for (int i = 0; i < files.length - KEEP_FILES; i++) //noinspection ResultOfMethodCallIgnored
            files[i].delete();
    }

    // ---- internals (hold the lock) ---------------------------------------------------------------

    private ModeStats cur() {
        ModeStats m = modes.get(mode);
        if (m == null) {
            m = new ModeStats();
            modes.put(mode, m);
        }
        return m;
    }

    private void closeModeTime() {
        long now = SystemClock.uptimeMillis();
        cur().ms += now - modeSinceUp;
        modeSinceUp = now;
    }

    private String stamp() {
        long s = (SystemClock.uptimeMillis() - startUp) / 1000;
        return String.format(Locale.ENGLISH, "%3d:%02d", s / 60, s % 60);
    }

    private void closeRow(long now) {
        long span = Math.max(1, now - rowStartUp);
        if (rows.size() < MAX_ROWS && (row.draws > 0 || row.touchEvents > 0 || row.idleSamples + row.touchSamples > 0)) {
            double sec = span / 1000.0;
            rows.add(String.format(Locale.ENGLISH,
                    "%s  %-8s fps idle %5s touch %5s | touch/s %5.0f move/s %5.0f | draws/s %4.0f avg %5.0f us max %6.0f us | recorded/s %5.0f reused/s %6.0f | stick sent/s %5.0f same/s %4.0f | knob moves/s %5.0f | sub-px skips %d",
                    stamp(), mode, fmtFps(row.idleFps, row.idleSamples), fmtFps(row.touchFps, row.touchSamples),
                    row.touchEvents / sec, row.moveEvents / sec, row.draws / sec,
                    row.draws > 0 ? row.drawNs / 1000.0 / row.draws : 0.0, row.drawNsMax / 1000.0,
                    row.recorded / sec, row.reused / sec, row.stickUpdates / sec, row.stickDuplicateSkips / sec,
                    row.knobMoves / sec, row.subPixelSkips));
        }
        rowStartUp = now;
        row.draws = row.drawNs = row.drawNsMax = row.recorded = row.reused = row.elementInvalidates = row.subPixelSkips = row.knobMoves = 0;
        row.touchEvents = row.moveEvents = row.stickUpdates = row.stickDuplicateSkips = 0;
        row.idleSamples = row.touchSamples = 0;
        row.idleFps = row.touchFps = 0;
    }

    private static String fmtFps(double sum, long n) {
        return n == 0 ? "-" : String.format(Locale.ENGLISH, "%.1f", sum / n);
    }

    private String build() {
        closeModeTime();
        StringBuilder sb = new StringBuilder();
        sb.append("Bannerlator on-screen controls log\n");
        sb.append("started ").append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z", Locale.ENGLISH).format(new Date(startWall)))
          .append(", ").append((SystemClock.uptimeMillis() - startUp) / 1000).append(" s so far\n\n");

        sb.append("== RESULT per drawing mode (game FPS while touching the controls vs not)\n");
        for (Map.Entry<String, ModeStats> e : modes.entrySet()) {
            ModeStats m = e.getValue();
            double idle = m.idleSamples > 0 ? m.idleFps / m.idleSamples : 0;
            double touch = m.touchSamples > 0 ? m.touchFps / m.touchSamples : 0;
            String drop = idle > 0 && touch > 0 ? String.format(Locale.ENGLISH, "%+.1f%%", (touch - idle) * 100.0 / idle) : "-";
            sb.append(String.format(Locale.ENGLISH,
                    "%-8s  used %4d s | fps idle %6s (%d samples)  touching %6s (%d samples)  change %s\n",
                    e.getKey(), m.ms / 1000, fmtFps(m.idleFps, m.idleSamples), m.idleSamples,
                    fmtFps(m.touchFps, m.touchSamples), m.touchSamples, drop));
            sb.append(String.format(Locale.ENGLISH,
                    "          overlay: %d draws, avg %.0f us, max %.0f us | controls recorded %d, reused %d | touch events %d (moves %d) | stick updates sent %d, skipped as unchanged %d | stick knob moved as its own view %d | sub-pixel moves skipped %d\n",
                    m.draws, m.draws > 0 ? m.drawNs / 1000.0 / m.draws : 0.0, m.drawNsMax / 1000.0,
                    m.recorded, m.reused, m.touchEvents, m.moveEvents, m.stickUpdates, m.stickDuplicateSkips, m.knobMoves, m.subPixelSkips));
        }
        sb.append("\nTo compare: play the same spot, then switch Controls drawing in the in-game menu\n")
          .append("(Controls tab) and play again; each mode gets its own line above.\n\n");

        sb.append("== SETUP\n");
        for (Map.Entry<String, String> e : setup.entrySet()) sb.append(e.getKey()).append(": ").append(e.getValue()).append('\n');

        sb.append("\n== EVENTS\n");
        for (String ev : events) sb.append(ev).append('\n');

        sb.append("\n== EVERY 10 SECONDS\n");
        for (String r : rows) sb.append(r).append('\n');
        return sb.toString();
    }
}
