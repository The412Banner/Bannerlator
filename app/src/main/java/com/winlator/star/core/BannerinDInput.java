package com.winlator.star.core;

import android.content.Context;
import android.util.Log;

import com.winlator.star.container.Container;
import com.winlator.star.container.Shortcut;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Properties;
import java.util.Set;

/**
 * "Direct DInput (BANNERIN)": the BANNERIN-DInput DLLs in a prefix, so DirectInput games read the pad
 * straight from the BANNERIN slot files instead of through Wine's winebus/hidclass report queue.
 *
 * <p><b>The DLLs.</b> CI builds dinput8.dll and dinput.dll from {@code app/src/main/cpp/bannerin/dinput}
 * (Rust) for x86_64, i386 and ARM64X into the assets folder {@code bannerin-dinput/}, with a
 * manifest.json of their sha256s (never committed; a build without that step carries none and the
 * setting does nothing). They wrap Wine's own DirectInput: everything goes to it unchanged except a
 * BANNERIN pad's state, buffered data and polling, which they answer from the slot file with Wine's
 * own arithmetic. So Wine's builtin dinput8.dll / dinput.dll from the container's Wine layer must sit
 * beside them, renamed {@value #WINE8} / {@value #WINE7}; without those nothing is installed.
 *
 * <p><b>The prefix.</b> While the setting is on, every launch makes sure system32 holds the 64-bit
 * build (ARM64X in an arm64ec prefix: Wine's own ARM64 programs load its native view, x64 games its
 * EC view; x86_64 in an x86_64 prefix) and syswow64 the i386 build, each with its Wine copies, and the
 * session gets {@code WINEDLLOVERRIDES} dinput,dinput8=n,b. The same rules as core/BannerinXInput: the
 * prefix's own files are kept in {@code <prefix>/bannerlator-bdinput/backup/} once, every copy goes
 * through a temporary file and a rename, what is installed is recorded before it is put in place, a
 * file counts as ours only when its sha256 is one we installed. With the setting off, the next launch
 * puts the prefix's own files back.
 *
 * <p><b>Live mode.</b> The DLLs read the control block's {@code dinput_mode} at every data call:
 * direct (the slot file) or forward (Wine's own DirectInput path), so the in-game menu can switch it
 * without a restart ({@code BannerinWriter.setDInputMode}). Only while the DLLs are installed, so with
 * Direct XInput's "Allow in-game switching" ({@link BannerinXInput#switchingEffective}, on by default)
 * they go in whether Direct DInput is on or off, and a launch with it off starts in forward mode.
 *
 * <p><b>Switch.</b> Per container ({@link Container#isBannerinDInput()}, default off), per game (the
 * shortcut extra {@value #EXTRA_KEY}, "1"/"0", empty = the container's), and for testing the env var
 * {@value #ENV_SWITCH}=1/0 in the container's or the game's environment, which wins over both.
 */
public final class BannerinDInput {
    private BannerinDInput() {}

    private static final String TAG = "BannerinDInput";

    static final String ASSET_DIR = "bannerin-dinput";
    public static final String ENV_SWITCH = "BANNERIN_DINPUT";
    public static final String EXTRA_KEY = "bannerinDInput";

    /** The DLL names it stands in for (and that the WINEDLLOVERRIDES entry covers). */
    public static final String[] DLLS = {"dinput", "dinput8"};
    /** Wine's own DirectInput, renamed, beside our DLLs (the DLLs load these by name). */
    public static final String WINE8 = "bannerin_wine_dinput8.dll";
    public static final String WINE7 = "bannerin_wine_dinput.dll";
    private static final String OVERRIDE_MODE = "n,b";

    private static final String STATE_DIR = "bannerlator-bdinput";
    private static final String MARKER = "installed.properties";

    /** Control block dinput_mode (BannerinWriter.setDInputMode). */
    public static final int DINPUT_MODE_UNSET = 0;
    public static final int DINPUT_MODE_DIRECT = 1;
    public static final int DINPUT_MODE_FORWARD = 2;
    /** Control block dinput_flags. */
    public static final int DINPUT_FLAG_FORWARD_AVAILABLE = 1;

    static String wineCopyFor(String dll) {
        return "dinput8".equals(dll) ? WINE8 : WINE7;
    }

    // ── Which way this launch goes ───────────────────────────────────────────────────────────────

    /** On or off for this launch: env var (game's, then container's) > game extra > container. */
    public static boolean effective(Container container, Shortcut shortcut) {
        String env = null;
        if (shortcut != null) env = envValue(shortcut.getExtra("envVars"));
        if (env == null && container != null) env = envValue(container.getEnvVars());
        if ("1".equals(env)) return true;
        if ("0".equals(env)) return false;
        if (shortcut != null) {
            String extra = shortcut.getExtra(EXTRA_KEY);
            if ("1".equals(extra)) return true;
            if ("0".equals(extra)) return false;
        }
        return container != null && container.isBannerinDInput();
    }

    /** True if {@value #ENV_SWITCH} in the game's or the container's env vars decides. */
    public static boolean envDecides(Container container, Shortcut shortcut) {
        return (shortcut != null && envValue(shortcut.getExtra("envVars")) != null)
                || (container != null && envValue(container.getEnvVars()) != null);
    }

    static String envValue(String raw) {
        if (raw == null || raw.isEmpty()) return null;
        String v;
        try {
            EnvVars e = new EnvVars(raw);
            v = e.has(ENV_SWITCH) ? e.get(ENV_SWITCH) : null;
        } catch (Throwable t) {
            return null;
        }
        if (v == null) return null;
        v = v.trim().toLowerCase(Locale.ROOT);
        if (v.equals("1") || v.equals("on") || v.equals("true")) return "1";
        if (v.equals("0") || v.equals("off") || v.equals("false")) return "0";
        return null;
    }

    /** The dinput_mode / dinput_flags a launch writes for the result of {@link #syncForLaunch}: nothing
     *  without our DLLs; otherwise direct when Direct DInput is on, forward (Wine's DirectInput) when the
     *  DLLs are only there for in-game switching. Wine's copies always sit beside them (install needs them). */
    public static int[] launchControl(Result sync) {
        if (sync == null || !sync.installed) return new int[] {DINPUT_MODE_UNSET, 0};
        return new int[] {sync.directOn ? DINPUT_MODE_DIRECT : DINPUT_MODE_FORWARD, DINPUT_FLAG_FORWARD_AVAILABLE};
    }

    /** The dinput_mode for a live flip (only meaningful while the DLLs are installed). */
    public static int liveMode(boolean direct) {
        return direct ? DINPUT_MODE_DIRECT : DINPUT_MODE_FORWARD;
    }

    /** A dinput_mode for a log line. */
    public static String modeName(int mode) {
        switch (mode) {
            case DINPUT_MODE_UNSET: return "unset (direct)";
            case DINPUT_MODE_DIRECT: return "direct";
            case DINPUT_MODE_FORWARD: return "forward (Wine's DirectInput)";
            default: return "mode " + mode;
        }
    }

    // ── The bundle ───────────────────────────────────────────────────────────────────────────────

    static final class Bundle {
        final String version;
        /** "x86_64/dinput8.dll" → sha256 */
        final Map<String, String> files;

        Bundle(String version, Map<String, String> files) {
            this.version = version;
            this.files = files;
        }

        boolean has(String arch) {
            for (String d : DLLS) if (!files.containsKey(arch + "/" + d + ".dll")) return false;
            return true;
        }
    }

    private static volatile Bundle cachedBundle;
    private static volatile boolean bundleRead;

    static Bundle bundle(Context context) {
        if (bundleRead) return cachedBundle;
        Bundle b = null;
        try {
            JSONObject m = new JSONObject(FileUtils.readString(context, ASSET_DIR + "/manifest.json"));
            JSONArray arr = m.getJSONArray("files");
            Map<String, String> files = new HashMap<>();
            for (int i = 0; i < arr.length(); i++) {
                JSONObject f = arr.getJSONObject(i);
                files.put(f.getString("asset"), f.getString("sha256").toLowerCase(Locale.ROOT));
            }
            if (!files.isEmpty()) b = new Bundle(m.optString("version", "?"), files);
        } catch (Exception e) {
            Log.w(TAG, "no bundled BANNERIN-DInput in this build: " + e);
        }
        cachedBundle = b;
        bundleRead = true;
        return b;
    }

    // ── Wine's own DirectInput ───────────────────────────────────────────────────────────────────

    /** Wine's builtin dinput8.dll and dinput.dll for each side of the prefix, or why not. */
    static final class WineCopies {
        /** "dinput8" → file, for system32 / syswow64 */
        final Map<String, File> sys32 = new LinkedHashMap<>();
        final Map<String, File> wow64 = new LinkedHashMap<>();
        String sys32Problem, wow64Problem;
    }

    static WineCopies wineCopies(File wineRoot, boolean arm64ec) {
        WineCopies w = new WineCopies();
        if (wineRoot == null) {
            w.sys32Problem = w.wow64Problem = "the Wine layer folder is unknown";
            return w;
        }
        File lib = new File(wineRoot, "lib/wine");
        if (!lib.isDirectory()) lib = new File(wineRoot, "lib64/wine");
        if (!lib.isDirectory()) lib = wineRoot;
        String sysDir = arm64ec ? "aarch64-windows" : "x86_64-windows";
        for (String dll : DLLS) {
            File f = new File(lib, sysDir + "/" + dll + ".dll");
            String problem = null;
            try {
                if (!f.isFile()) problem = "no " + sysDir + "/" + dll + ".dll in " + lib;
                else if (arm64ec) {
                    // native ARM64 processes load its ARM64 view, x64 games its ARM64EC view: ARM64X only
                    int m = BannerinXInput.peMachine(f);
                    if (m != 0xaa64 || !BannerinXInput.hasChpe(f))
                        problem = f + " is not an ARM64X image (machine 0x" + Integer.toHexString(m) + ")";
                } else if (BannerinXInput.peMachine(f) != 0x8664) {
                    problem = f + " is not an x86_64 image";
                }
            } catch (Exception e) {
                problem = "cannot read " + f + ": " + e;
            }
            if (problem != null) {
                w.sys32.clear();
                w.sys32Problem = problem;
                break;
            }
            w.sys32.put(dll, f);
        }
        for (String dll : DLLS) {
            File f = new File(lib, "i386-windows/" + dll + ".dll");
            String problem = null;
            try {
                if (!f.isFile()) problem = "no i386-windows/" + dll + ".dll in " + lib;
                else if (BannerinXInput.peMachine(f) != 0x14c) problem = f + " is not an i386 image";
            } catch (Exception e) {
                problem = "cannot read " + f + ": " + e;
            }
            if (problem != null) {
                w.wow64.clear();
                w.wow64Problem = problem;
                break;
            }
            w.wow64.put(dll, f);
        }
        return w;
    }

    // ── The prefix ───────────────────────────────────────────────────────────────────────────────

    /** What {@link #syncForLaunch} did, for the session log and the control block. */
    public static final class Result {
        /** Our DLLs are wanted for this launch (Direct DInput on, or in-game switching). */
        public final boolean on;
        /** Our DLLs and Wine's copies are in place (system32 at least), so the override may be set. */
        public final boolean installed;
        /** One line for the session log, or null when there is nothing to say (off, never on). */
        public final String detail;
        /** Direct DInput (the setting) for this launch. */
        public final boolean directOn;
        /** The DLLs went in for in-game switching (the mode can change mid-game). */
        public final boolean switching;

        Result(boolean on, boolean installed, String detail) {
            this(on, installed, detail, on, false);
        }

        Result(boolean on, boolean installed, String detail, boolean directOn, boolean switching) {
            this.on = on;
            this.installed = installed;
            this.detail = detail;
            this.directOn = directOn;
            this.switching = switching;
        }
    }

    /**
     * The launch entry point: bring the prefix at {@code prefixDir} (the .wine folder) in line with the
     * setting for this game. {@code wineRoot}: the container's Wine layer folder (holding lib/wine).
     * With "Allow in-game switching" (Direct XInput's setting, shared) the DLLs go in whether Direct
     * DInput is on or off; {@link #launchControl} then starts them direct or forward.
     * Safe on every launch and after an interrupted one. Never throws.
     */
    public static Result syncForLaunch(Context context, File prefixDir, Container container, Shortcut shortcut,
                                       boolean arm64ec, File wineRoot) {
        boolean direct = effective(container, shortcut);
        boolean switching = BannerinXInput.switchingEffective(container, shortcut);
        return syncImpl(context, prefixDir, direct, switching, arm64ec, wineRoot);
    }

    static Result syncImpl(Context context, File prefixDir, boolean direct, boolean switching, boolean arm64ec, File wineRoot) {
        boolean on = direct || switching;
        File windows = new File(prefixDir, "drive_c/windows");
        File state = new File(prefixDir, STATE_DIR);
        File marker = new File(state, MARKER);
        Result r;
        try {
            r = on ? install(context, windows, state, marker, arm64ec, wineCopies(wineRoot, arm64ec))
                   : restore(windows, state, marker);
        } catch (Throwable t) {
            Log.w(TAG, "sync failed", t);
            r = new Result(on, false, (on ? "could not install BANNERIN-DInput: " : "could not restore the prefix's dinput dlls: ") + t);
        }
        String detail = r.detail;
        if (on && !direct) detail = r.installed
                ? (detail != null ? detail + "; " : "") + "in-game switching, launch mode Wine's DirectInput"
                : "in-game switching unavailable" + (detail != null ? ": " + detail : "");
        else if (on && r.installed) detail = (detail != null ? detail + "; " : "") + "launch mode direct"
                + (switching ? ", in-game switching" : "");
        return new Result(on, r.installed, detail, direct, switching && r.installed);
    }

    /** One file this sync puts at {@code slot} (relative to drive_c/windows): an APK asset or a file. */
    private static final class Item {
        final String slot, asset, sha;
        final File file;

        Item(String slot, String asset, File file, String sha) {
            this.slot = slot;
            this.asset = asset;
            this.file = file;
            this.sha = sha;
        }
    }

    private static Result install(Context context, File windows, File state, File marker, boolean arm64ec, WineCopies wine) throws Exception {
        Bundle b = bundle(context);
        if (b == null) return new Result(true, false, "not in this build (no bundled BANNERIN-DInput), nothing installed");
        String sys64 = arm64ec ? "arm64x" : "x86_64";
        List<Item> items = new ArrayList<>();
        List<String> skipped = new ArrayList<>();
        boolean sys32Placed = false;
        String[][] dirs = {{"system32", sys64}, {"syswow64", "i386"}};
        for (String[] dir : dirs) {
            boolean sys = "system32".equals(dir[0]);
            if (!new File(windows, dir[0]).isDirectory()) {
                skipped.add(dir[0] + " (not in this prefix)");
                continue;
            }
            if (!b.has(dir[1])) {
                skipped.add(dir[0] + " (no " + dir[1] + " build bundled)");
                continue;
            }
            Map<String, File> copies = sys ? wine.sys32 : wine.wow64;
            if (copies.size() != DLLS.length) {
                // our DLLs cannot work without Wine's DirectInput beside them
                skipped.add(dir[0] + " (" + (sys ? wine.sys32Problem : wine.wow64Problem) + ")");
                continue;
            }
            for (String dll : DLLS) {
                String asset = dir[1] + "/" + dll + ".dll";
                items.add(new Item(dir[0] + "/" + dll + ".dll", asset, null, b.files.get(asset)));
                File src = copies.get(dll);
                items.add(new Item(dir[0] + "/" + wineCopyFor(dll), null, src, sha256(src)));
            }
            if (sys) sys32Placed = true;
        }
        if (!sys32Placed) {
            // nothing usable: put back anything a previous launch left
            Result r = restore(windows, state, marker);
            return new Result(true, false, "nothing installed: " + String.join(", ", skipped)
                    + (r.detail != null ? "; " + r.detail : ""));
        }
        Properties m = load(marker);
        List<String> did = new ArrayList<>();
        Set<String> wanted = new LinkedHashSet<>();
        for (Item it : items) {
            wanted.add(it.slot);
            File target = new File(windows, it.slot);
            File folder = target.getParentFile();
            File backup = new File(state, "backup/" + it.slot);
            String have = target.isFile() ? sha256(target) : null;
            boolean ours = have != null && isOurs(have, it.slot, m);
            // An original we haven't kept yet: keep it before anything overwrites it (once).
            if (have != null && !ours && !backup.isFile()) {
                copyAtomically(new FileInputStream(target), backup);
                m.setProperty(it.slot, "backup");
                store(m, marker);
            } else if (m.getProperty(it.slot) == null) {
                m.setProperty(it.slot, backup.isFile() ? "backup" : "absent");
                store(m, marker);
            }
            if (it.sha.equals(have)) continue;
            File tmp = new File(folder, "." + target.getName() + ".bannerlator-tmp");
            String sha;
            try (InputStream in = it.asset != null ? context.getAssets().open(ASSET_DIR + "/" + it.asset) : new FileInputStream(it.file)) {
                sha = copyTo(in, tmp);
            }
            if (!it.sha.equals(sha)) {
                tmp.delete();
                throw new IllegalStateException((it.asset != null ? it.asset + " in the APK" : it.file.toString())
                        + " does not match its expected hash");
            }
            addSha(m, it.slot, sha);
            store(m, marker);
            if (!tmp.renameTo(target)) {
                tmp.delete();
                throw new java.io.IOException("could not put " + it.slot + " in place");
            }
            did.add(it.slot);
        }
        // slots installed before but not wanted now (syswow64 when its Wine copy went away): back
        List<String> removed = new ArrayList<>();
        for (String slot : slotPaths(m)) {
            if (wanted.contains(slot)) continue;
            restoreSlot(windows, state, marker, m, slot);
            removed.add(slot);
        }
        m.setProperty("version", b.version);
        m.setProperty("system32", sys64);
        store(m, marker);
        String detail = "BANNERIN-DInput " + b.version + " (system32 " + sys64 + "): "
                + (did.isEmpty() ? "in place" : "installed " + did.size() + " file(s)")
                + ", Wine's DirectInput beside it as " + WINE8 + " / " + WINE7
                + (removed.isEmpty() ? "" : "; removed " + String.join(", ", removed))
                + (skipped.isEmpty() ? "" : "; skipped " + String.join(", ", skipped));
        Log.i(TAG, detail);
        return new Result(true, true, detail);
    }

    /** One slot back to the prefix's own file (or none), unless something else replaced ours since. */
    private static boolean restoreSlot(File windows, File state, File marker, Properties m, String slot) throws Exception {
        File target = new File(windows, slot);
        File backup = new File(state, "backup/" + slot);
        boolean back;
        if (target.isFile() && !isOurs(sha256(target), slot, m)) {
            // Not ours: the original is already back (an interrupted restore) or something replaced ours.
            if (backup.isFile()) backup.delete();
            back = false;
        } else {
            if (target.isFile() && !target.delete()) throw new java.io.IOException("could not remove " + slot);
            if (backup.isFile()) {
                if (!backup.renameTo(target)) {
                    copyAtomically(new FileInputStream(backup), target);
                    backup.delete();
                }
            }
            back = true;
        }
        m.remove(slot);
        m.remove(slot + ".sha256");
        store(m, marker);
        return back;
    }

    private static Result restore(File windows, File state, File marker) throws Exception {
        if (!marker.isFile()) return new Result(false, false, null); // never installed here
        Properties m = load(marker);
        List<String> back = new ArrayList<>();
        List<String> kept = new ArrayList<>();
        for (String slot : slotPaths(m)) {
            if (restoreSlot(windows, state, marker, m, slot)) back.add(slot);
            else kept.add(slot);
        }
        marker.delete();
        deleteEmptyDirs(new File(state, "backup"));
        state.delete(); // only if empty
        String detail = "BANNERIN-DInput removed: " + back.size() + " file(s) back to the prefix's own (Wine's builtin DirectInput)"
                + (kept.isEmpty() ? "" : "; left as is (not ours): " + String.join(", ", kept));
        Log.i(TAG, detail);
        return new Result(false, false, detail);
    }

    // ── Environment ──────────────────────────────────────────────────────────────────────────────

    /** {@link #overrides}' result: the new WINEDLLOVERRIDES value and the names the user's entry kept. */
    public static final class Overrides {
        public final String value;
        public final List<String> kept;

        Overrides(String value, List<String> kept) {
            this.value = value;
            this.kept = kept;
        }
    }

    /**
     * {@code existing} (a WINEDLLOVERRIDES value, may be null/empty) with "dinput,dinput8=n,b" added for
     * the dlls it doesn't already name: an override the user set for one stays theirs. Grouped entries
     * ("a,b=n") and ".dll" suffixes are understood.
     */
    public static Overrides overrides(String existing) {
        Set<String> named = new LinkedHashSet<>();
        String e = existing == null ? "" : existing.trim();
        for (String entry : e.split(";")) {
            int eq = entry.indexOf('=');
            String dlls = eq >= 0 ? entry.substring(0, eq) : entry;
            for (String d : dlls.split(",")) {
                String n = d.trim().toLowerCase(Locale.ROOT);
                if (n.endsWith(".dll")) n = n.substring(0, n.length() - 4);
                if (!n.isEmpty()) named.add(n);
            }
        }
        List<String> add = new ArrayList<>();
        List<String> kept = new ArrayList<>();
        for (String d : DLLS) {
            if (named.contains(d)) kept.add(d);
            else add.add(d);
        }
        if (add.isEmpty()) return new Overrides(e, kept);
        String ours = String.join(",", add) + "=" + OVERRIDE_MODE;
        String v = e.isEmpty() ? ours : e.endsWith(";") ? e + ours : e + ";" + ours;
        return new Overrides(v, kept);
    }

    // ── Files ────────────────────────────────────────────────────────────────────────────────────

    private static boolean isOurs(String sha, String slot, Properties m) {
        if (sha == null) return false;
        for (String h : m.getProperty(slot + ".sha256", "").split(",")) if (h.equals(sha)) return true;
        return false;
    }

    private static void addSha(Properties m, String slot, String sha) {
        String key = slot + ".sha256";
        String rec = m.getProperty(key, "");
        for (String h : rec.split(",")) if (h.equals(sha)) return;
        m.setProperty(key, rec.isEmpty() ? sha : rec + "," + sha);
    }

    private static List<String> slotPaths(Properties m) {
        List<String> r = new ArrayList<>();
        for (String k : m.stringPropertyNames()) if (k.endsWith(".dll")) r.add(k);
        return r;
    }

    private static Properties load(File marker) {
        Properties p = new Properties();
        if (marker.isFile()) {
            try (InputStream in = new FileInputStream(marker)) { p.load(in); } catch (Exception ignored) {}
        }
        return p;
    }

    private static void store(Properties p, File marker) throws Exception {
        File dir = marker.getParentFile();
        if (dir != null && !dir.isDirectory()) dir.mkdirs();
        File tmp = new File(dir, marker.getName() + ".tmp");
        try (FileOutputStream out = new FileOutputStream(tmp)) {
            p.store(out, "Bannerlator: BANNERIN-DInput installed into this prefix (see core/BannerinDInput)");
            out.getFD().sync();
        }
        if (!tmp.renameTo(marker)) throw new java.io.IOException("could not write " + marker);
    }

    private static void copyAtomically(InputStream in, File dst) throws Exception {
        File dir = dst.getParentFile();
        if (dir != null && !dir.isDirectory()) dir.mkdirs();
        File tmp = new File(dir, "." + dst.getName() + ".bannerlator-tmp");
        try (InputStream src = in) { copyTo(src, tmp); }
        if (!tmp.renameTo(dst)) {
            tmp.delete();
            throw new java.io.IOException("could not write " + dst);
        }
    }

    private static String copyTo(InputStream in, File dst) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        try (FileOutputStream out = new FileOutputStream(dst)) {
            byte[] buf = new byte[64 * 1024];
            int n;
            while ((n = in.read(buf)) > 0) {
                out.write(buf, 0, n);
                md.update(buf, 0, n);
            }
            out.getFD().sync();
        }
        return hex(md.digest());
    }

    static String sha256(File f) throws Exception {
        return BannerinXInput.sha256(f);
    }

    private static String hex(byte[] d) {
        StringBuilder sb = new StringBuilder(d.length * 2);
        for (byte x : d) sb.append(String.format(Locale.ROOT, "%02x", x));
        return sb.toString();
    }

    private static void deleteEmptyDirs(File dir) {
        File[] kids = dir.listFiles();
        if (kids != null) for (File k : kids) if (k.isDirectory()) deleteEmptyDirs(k);
        dir.delete(); // only succeeds when empty
    }
}
