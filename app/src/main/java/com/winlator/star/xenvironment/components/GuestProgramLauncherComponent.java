package com.winlator.star.xenvironment.components;

import android.app.Service;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.RouteInfo;
import android.os.Process;
import android.util.Log;

import androidx.preference.PreferenceManager;

import com.winlator.star.BuildConfig;
import com.winlator.star.box64.Box64Preset;
import com.winlator.star.box64.Box64PresetManager;
import com.winlator.star.container.Container;
import com.winlator.star.container.Shortcut;
import com.winlator.star.contents.ContentProfile;
import com.winlator.star.contents.ContentsManager;
import com.winlator.star.core.BannerinSessionControl;
import com.winlator.star.core.Callback;
import com.winlator.star.core.ControllerIdentity;
import com.winlator.star.core.DInputVibration;
import com.winlator.star.core.EnvVars;
import com.winlator.star.core.FileUtils;
import com.winlator.star.core.GPUInformation;
import com.winlator.star.core.KeyValueSet;
import com.winlator.star.core.ProcessHelper;
import com.winlator.star.core.StickPacing;
import com.winlator.star.store.SteamLogRedactor;
import com.winlator.star.core.TarCompressorUtils;
import com.winlator.star.core.WineInfo;
import com.winlator.star.core.WineRegistryEditor;
import com.winlator.star.core.WinebusRumblePatcher;
import com.winlator.star.fexcore.FEXCoreManager;
import com.winlator.star.fexcore.FEXCorePreset;
import com.winlator.star.fexcore.FEXCorePresetManager;
import com.winlator.star.inputcontrols.BannerinWriter;
import com.winlator.star.xconnector.UnixSocketConfig;
import com.winlator.star.xenvironment.EnvironmentComponent;
import com.winlator.star.xenvironment.ImageFs;

import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.URL;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.nio.file.StandardCopyOption;
import java.util.Map;

public class GuestProgramLauncherComponent extends EnvironmentComponent {
    private String guestExecutable;
    private static int pid = -1;
    private String[] bindingPaths;
    private EnvVars envVars;
    private WineInfo wineInfo;
    private String box64Preset = Box64Preset.COMPATIBILITY;
    private String fexcorePreset = FEXCorePreset.INTERMEDIATE;
    private Callback<Integer> terminationCallback;
    private static final Object lock = new Object();
    private final ContentsManager contentsManager;
    private final ContentProfile wineProfile;
    private Container container;
    private final Shortcut shortcut;

    public void setWineInfo(WineInfo wineInfo) {
        this.wineInfo = wineInfo;
    }
    public WineInfo getWineInfo() {
        return this.wineInfo;
    }

    public Container getContainer() { return this.container; }

    // Direct XInput's control-block values for this launch (BannerinXInput.launchControlMode), set by
    // the activity before start; 0/0 = no Direct XInput (the DLLs read "unset").
    private int bannerinXInputMode = 0;
    private int bannerinXInputFlags = 0;

    public void setBannerinLaunchControl(int xinputMode, int xinputFlags) {
        this.bannerinXInputMode = xinputMode;
        this.bannerinXInputFlags = xinputFlags;
    }

    // Direct DInput's control-block values for this launch (BannerinDInput.launchControl); 0/0 = not
    // installed (the DLLs, if present at all, read "unset" = direct).
    private int bannerinDInputMode = 0;
    private int bannerinDInputFlags = 0;

    public void setBannerinDInputControl(int dinputMode, int dinputFlags) {
        this.bannerinDInputMode = dinputMode;
        this.bannerinDInputFlags = dinputFlags;
    }
    public void setContainer(Container container) { this.container = container; }

    // When true, the guest uses the Wayland display path (winewayland.drv → embedded compositor)
    // instead of the X11 server. Set by XServerDisplayActivity in wayland_mode.
    private boolean waylandMode = false;
    public void setWaylandMode(boolean v) { this.waylandMode = v; }

    // One line into this game's session log (XServerDisplayActivity.logSessionLine), set by the
    // activity before start; null = logcat only.
    private java.util.function.BiConsumer<String, String> sessionLog;
    public void setSessionLog(java.util.function.BiConsumer<String, String> sessionLog) { this.sessionLog = sessionLog; }

    // What applyX64Translator chose this launch, for the session-log line.
    private String appliedBox64ECVersion;
    private boolean box64ecUnavailable;

    private void extractBox64Files() {
        ImageFs imageFs = environment.getImageFs();
        Context context = environment.getContext();

        // Fallback to default if the shared preference is not set or is empty
        String box64Version = container.getBox64Version();

        if (shortcut != null)
            box64Version = shortcut.getExtra("box64Version", shortcut.container.getBox64Version());

        Log.d("GuestProgramLauncherComponent", "box64Version: " + box64Version);

        File rootDir = imageFs.getRootDir();

        if (!box64Version.equals(container.getExtra("box64Version"))) {
            ContentProfile profile = contentsManager.getProfileByEntryName("box64-" + box64Version);
            if (profile != null)
                contentsManager.applyContent(profile);
            else
                TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context, "box64/box64-" + box64Version + ".tzst", rootDir);
            container.putExtra("box64Version", box64Version);
            container.saveData();
        }

        // Set execute permissions for box64 just in case
        File box64File = new File(rootDir, "/usr/bin/box64");
        if (box64File.exists()) {
            FileUtils.chmod(box64File, 0755);
        }
    }

    private void extractEmulatorsDlls() {;
        Context context = environment.getContext();
        File rootDir = environment.getImageFs().getRootDir();
        File system32dir = new File(rootDir + "/home/xuser/.wine/drive_c/windows/system32");
        boolean containerDataChanged = false;

        String wowbox64Version = container.getBox64Version();
        String fexcoreVersion = container.getFEXCoreVersion();

        if (shortcut != null) {
            wowbox64Version = shortcut.getExtra("box64Version", shortcut.container.getBox64Version());
            // Cmod-lineage bug: the per-shortcut FEXCore version was saved but never re-read at
            // launch (only box64 was), so a shortcut's FEXCore choice silently fell back to the
            // container default. Honour it here, mirroring box64Version above.
            fexcoreVersion = shortcut.getExtra("fexcoreVersion", shortcut.container.getFEXCoreVersion());
        }

        // A saved FEXCore build that is no longer there (the bundled 2508 left the APK, or a removed
        // component) would otherwise stamp the container without extracting anything. Use the
        // resolved version and save it where it was set, so the settings show what runs.
        String wantedFex = fexcoreVersion;
        fexcoreVersion = FEXCoreManager.resolveVersion(context, contentsManager, wantedFex);
        if (wantedFex != null && !fexcoreVersion.equals(wantedFex)) {
            Log.w("GuestProgramLauncherComponent", "FEXCore " + wantedFex + " not available, using " + fexcoreVersion);
            if (shortcut != null && shortcut.hasExtra("fexcoreVersion") && wantedFex.equals(shortcut.getExtra("fexcoreVersion"))) {
                shortcut.putExtra("fexcoreVersion", fexcoreVersion);
                shortcut.saveData();
            }
            if (wantedFex.equals(container.getFEXCoreVersion())) {
                container.setFEXCoreVersion(fexcoreVersion);
                containerDataChanged = true;
            }
        }

        Log.d("GuestProgramLauncherComponent", "box64Version in use: " + wowbox64Version);
        Log.d("GuestProgramLauncherComponent", "fexcoreVersion in use: " + fexcoreVersion);

        if (!wowbox64Version.equals(container.getExtra("box64Version"))) {
            ContentProfile profile = contentsManager.getProfileByEntryName("wowbox64-" + wowbox64Version);
            if (profile != null)
                contentsManager.applyContent(profile);
            else
                TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, environment.getContext(), "wowbox64/wowbox64-" + wowbox64Version + ".tzst", system32dir);
            container.putExtra("box64Version", wowbox64Version);
            containerDataChanged = true;
        }

        if (!fexcoreVersion.equals(container.getExtra("fexcoreVersion"))) {
            ContentProfile profile = contentsManager.getProfileByEntryName("fexcore-" + fexcoreVersion);
            if (profile != null)
                contentsManager.applyContent(profile);
            else
                TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, environment.getContext(), "fexcore/fexcore-" + fexcoreVersion + ".tzst", system32dir);
            container.putExtra("fexcoreVersion", fexcoreVersion);
            containerDataChanged = true;
        }

        // Re-stamp the shared FEX unixlib .so slot to match the DLLs applied above. Done
        // UNCONDITIONALLY (not gated on the version-change cache) so the shared slot always agrees
        // with the effective per-game/per-container FEXCore choice, even after arbitrary flipping.
        reconcileFexUnixlib(fexcoreVersion);

        if (applyX64Translator(system32dir)) containerDataChanged = true;
        logTranslators(wowbox64Version, fexcoreVersion);

        if (containerDataChanged) container.saveData();
    }

    /** One session-log line naming the x86 translators Wine loads this launch (arm64ec layers). */
    private void logTranslators(String wowbox64Version, String fexcoreVersion) {
        String emulator = container.getEmulator();
        if (shortcut != null) emulator = shortcut.getExtra("emulator", container.getEmulator());
        String x86 = "fexcore".equalsIgnoreCase(emulator)
                ? "FEXCore (" + fexcoreVersion + ", libwow64fex.dll)"
                : "WOWBox64 (" + wowbox64Version + ", wowbox64.dll)";
        String x64 = appliedBox64ECVersion != null
                ? "Box64EC (" + appliedBox64ECVersion + ", box64ec.dll)"
                : "FEXCore (" + fexcoreVersion + ", libarm64ecfex.dll)"
                        + (box64ecUnavailable ? ", Box64EC was picked but box64ec.dll is not available" : "");
        String line = "32-bit code: " + x86 + " · 64-bit code: " + x64;
        if (sessionLog == null) {
            Log.i("GuestProgramLauncherComponent", "x86: " + line);
            return;
        }
        try { sessionLog.accept("x86", line); } catch (Throwable t) {
            Log.w("GuestProgramLauncherComponent", "x86 translator line not logged", t);
        }
    }

    static final String ANDROID10_COMPAT_LIB = "libandroid10_compat.so";
    static final String ANDROID10_COMPAT_ENV = "BANNER_ANDROID10_COMPAT";

    /** Below API 30 (or with BANNER_ANDROID10_COMPAT=1): copy libandroid10_compat.so into imagefs and add
     *  it to LD_PRELOAD, after the user's env vars are merged. BANNER_ANDROID10_COMPAT=0 turns it off. */
    private void applyAndroid10Compat(EnvVars envVars, ImageFs imageFs, String nativeLibDir) {
        String mode = envVars.has(ANDROID10_COMPAT_ENV) ? envVars.get(ANDROID10_COMPAT_ENV) : "";
        boolean old = android.os.Build.VERSION.SDK_INT < 30;
        boolean on = mode.equals("1") || (old && !mode.equals("0"));
        if (!on) {
            if (old) logAndroid10Compat("off (" + ANDROID10_COMPAT_ENV + "=0)");
            return;
        }
        File dest = new File(imageFs.getLibDir(), ANDROID10_COMPAT_LIB);
        File src = new File(nativeLibDir, ANDROID10_COMPAT_LIB);
        try {
            if (src.exists()) FileUtils.copy(src, dest);
            else if (!dest.exists()) Log.e("GuestLauncher", ANDROID10_COMPAT_LIB + " NOT FOUND in APK: " + src.getAbsolutePath());
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy " + ANDROID10_COMPAT_LIB + ": " + e.getMessage());
        }
        if (!dest.exists()) {
            logAndroid10Compat("missing " + ANDROID10_COMPAT_LIB + " (Android " + android.os.Build.VERSION.RELEASE + ")");
            return;
        }
        String preload = envVars.has("LD_PRELOAD") ? envVars.get("LD_PRELOAD") : "";
        if (!preload.contains(ANDROID10_COMPAT_LIB)) {
            preload = preload.isEmpty() ? dest.getAbsolutePath() : preload + ":" + dest.getAbsolutePath();
            envVars.put("LD_PRELOAD", preload);
        }
        logAndroid10Compat("on (Android " + android.os.Build.VERSION.RELEASE + ", API " + android.os.Build.VERSION.SDK_INT
                + (mode.equals("1") ? ", forced by " + ANDROID10_COMPAT_ENV + "=1" : "") + "): " + ANDROID10_COMPAT_LIB + " in LD_PRELOAD");
    }

    private void logAndroid10Compat(String line) {
        if (sessionLog == null) {
            Log.i("GuestProgramLauncherComponent", "android 10 compat: " + line);
            return;
        }
        try { sessionLog.accept("android 10 compat", line); } catch (Throwable t) {
            Log.w("GuestProgramLauncherComponent", "android 10 compat line not logged", t);
        }
    }

    /**
     * The x86-64 translator on an arm64ec layer. Wine's ntdll loads whichever DLL the
     * {@code HKLM\Software\Microsoft\Wow64\amd64} default value names (libarm64ecfex.dll unless
     * told otherwise), so the choice is a registry write, done here before the first wineserver
     * starts. Box64EC ships only as an installable component (no bundled copy): when it is picked
     * but no version is installed, Wine stays on FEX rather than failing to load a missing DLL.
     * Returns true when container data changed.
     */
    private boolean applyX64Translator(File system32dir) {
        String emulator64 = container.getEmulator64();
        String box64ecVersion = container.getBox64ECVersion();
        if (shortcut != null) {
            emulator64 = shortcut.getExtra("emulator64", shortcut.container.getEmulator64());
            box64ecVersion = shortcut.getExtra("box64ecVersion", shortcut.container.getBox64ECVersion());
        }
        boolean box64ec = Container.EMULATOR64_BOX64EC.equalsIgnoreCase(emulator64);
        boolean changed = false;
        String version = null;
        appliedBox64ECVersion = null;
        box64ecUnavailable = false;

        if (box64ec) {
            ContentProfile profile = resolveBox64ECProfile(box64ecVersion);
            if (profile != null) {
                String entryName = ContentsManager.getEntryName(profile);
                version = entryName.substring(entryName.indexOf('-') + 1);
                if (!version.equals(container.getExtra("box64ecVersion"))
                        || !new File(system32dir, "box64ec.dll").exists()) {
                    contentsManager.applyContent(profile);
                    container.putExtra("box64ecVersion", version);
                    changed = true;
                }
            } else {
                // A box64ec.dll left in system32 by a removed component is not used either.
                Log.w("GuestProgramLauncherComponent", "Box64EC selected but no Box64EC component is installed, using FEXCore");
                box64ec = false;
                box64ecUnavailable = true;
            }
        }
        if (box64ec && !new File(system32dir, "box64ec.dll").exists()) {
            Log.w("GuestProgramLauncherComponent", "Box64EC selected but system32/box64ec.dll is missing, using FEXCore");
            box64ec = false;
            box64ecUnavailable = true;
        }
        if (box64ec) appliedBox64ECVersion = version;

        String wanted = box64ec ? "box64ec.dll" : "libarm64ecfex.dll";
        File systemRegFile = new File(system32dir.getParentFile().getParentFile().getParentFile(), "system.reg");
        if (!systemRegFile.exists()) return changed;
        try (WineRegistryEditor registryEditor = new WineRegistryEditor(systemRegFile)) {
            String key = "Software\\Microsoft\\Wow64\\amd64";
            String current = registryEditor.getStringValue(key, null, "");
            if (!wanted.equals(current)) {
                registryEditor.setStringValue(key, null, wanted);
                Log.d("GuestProgramLauncherComponent", "x86-64 translator: " + current + " -> " + wanted);
            }
        }
        return changed;
    }

    /**
     * The Box64EC component to use: the saved version when it is installed, otherwise the first
     * installed one. The settings screens show that same first installed version when nothing is
     * saved (ContainerDetailViewModel), so this makes the shown version the one that runs.
     */
    private ContentProfile resolveBox64ECProfile(String version) {
        if (version != null && !version.isEmpty()) {
            ContentProfile profile = contentsManager.getProfileByEntryName("box64ec-" + version);
            if (profile != null) return profile;
            Log.w("GuestProgramLauncherComponent", "Box64EC " + version + " is not installed, using the first installed one");
        }
        java.util.List<ContentProfile> profiles = contentsManager.getProfiles(ContentProfile.ContentType.CONTENT_TYPE_BOX64EC);
        if (profiles == null) return null;
        for (ContentProfile profile : profiles) {
            // The list can also hold catalog entries that are not downloaded.
            if (ContentsManager.getInstallDir(environment.getContext(), profile).exists()) return profile;
        }
        return null;
    }

    // The FEX unixlib .so names we own. The truncated variants are defensive: old testing produced
    // symlinks with a dropped trailing char (libarm64ecfe.so / libwow64fe.so) that could linger.
    private static final String[] FEX_UNIXLIB_SO_NAMES = {
            "libarm64ecfex.so", "libwow64fex.so", "libarm64ecfe.so", "libwow64fe.so"
    };

    /**
     * Materialize the effective FEXCore version's native unixlib COMPLETELY: the shared
     * {@code <imagefs>/usr/lib/wine/aarch64-unix/} slot must equal that one version's {@code .so},
     * or be EMPTY when the version is DLL-only. Proton's ntdll loader auto-searches that dir, so a
     * stale {@code .so} left by a previous unix install would be loaded even when the game picked a
     * DLL-only FEX (and could pair a build-A {@code .dll} with a build-B {@code .so}). Recomputed
     * fresh each launch from the resolved {@code fexcoreVersion}, keeping the {@code .dll} (system32)
     * and {@code .so} (shared slot) halves matched to a single version.
     *
     * The {@code .so} source is the SAME per-version staging the DLLs come from: a component's
     * install dir ({@link ContentsManager#getInstallDir}) retains every profile file, including the
     * unixlib {@code .so} (profile target {@code ${libdir}/wine/aarch64-unix/...}). A bundled FEX
     * ships its unixlib pair as {@code fexcore/fexcore-<version>-unixlib.tzst} (the default
     * 2609-unix does); a bundled FEX without that asset is DLL-only and the slot is left cleared.
     *
     * NOTE: one game runs at a time (Bannerlator), so a single shared slot is safe. Concurrent
     * multi-instance with different FEX versions would need per-container .so isolation (future work).
     */
    private void reconcileFexUnixlib(String fexcoreVersion) {
        Context context = environment.getContext();
        File soDir = new File(environment.getImageFs().getLibDir(), "wine/aarch64-unix");
        try {
            if (!soDir.exists()) soDir.mkdirs();

            // 1) Strip the fex unixlibs first (never touch the real wine unixlibs: bcrypt.so, etc.).
            for (String name : FEX_UNIXLIB_SO_NAMES) {
                File stale = new File(soDir, name);
                if (stale.exists()) stale.delete();
            }

            // 2) If the effective version is a unixlib component, copy ITS retained .so back in.
            //    Bundled/DLL-only FEX (no profile, or a profile with no .so) leaves the slot empty.
            boolean copied = false;
            ContentProfile profile = contentsManager.getProfileByEntryName("fexcore-" + fexcoreVersion);
            if (profile != null && profile.fileList != null) {
                File installDir = ContentsManager.getInstallDir(context, profile);
                for (ContentProfile.ContentFile cf : profile.fileList) {
                    String base = new File(cf.target).getName();
                    if (base.equals("libarm64ecfex.so") || base.equals("libwow64fex.so")) {
                        File src = new File(installDir, cf.source);
                        if (src.exists()) {
                            File dst = new File(soDir, base);
                            FileUtils.copy(src, dst);
                            FileUtils.chmod(dst, 0755);
                            copied = true;
                        }
                    }
                }
            }

            // 3) A bundled FEX keeps its unixlib pair in a sibling asset (no profile to retain it).
            if (!copied && profile == null
                    && TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context,
                            "fexcore/fexcore-" + fexcoreVersion + "-unixlib.tzst", soDir)) {
                for (String name : FEX_UNIXLIB_SO_NAMES) {
                    File so = new File(soDir, name);
                    if (so.exists()) FileUtils.chmod(so, 0755);
                }
                copied = true;
            }

            Log.d("GuestProgramLauncherComponent", "FEX unixlib reconcile: " + fexcoreVersion
                    + " -> " + (copied ? "copied .so" : "DLL-only, cleared"));
        } catch (Exception e) {
            Log.e("GuestProgramLauncherComponent", "FEX unixlib reconcile failed: " + e.getMessage());
        }
    }

    public GuestProgramLauncherComponent(ContentsManager contentsManager, ContentProfile wineProfile, Shortcut shortcut) {
        this.contentsManager = contentsManager;
        this.wineProfile = wineProfile;
        this.shortcut = shortcut;
    }

    @Override
    public void start() {
        synchronized (lock) {
            if (wineInfo.isArm64EC())
                extractEmulatorsDlls();
            else
                extractBox64Files();
            checkDependencies();
            patchWinebusRumbleDuration();
            pid = execGuestProgram();
        }
    }

    /**
     * Force SDL rumble to never auto-expire (TideGear #91 duration patch), applied to the
     * winebus.so wine actually loads for THIS launch's selected Proton/arch. Resolved from
     * the container's live wine selection ({@code imageFs.getWinePath()} == {@code wineInfo.path}
     * == {@code <imagefs>/opt/proton-<version>-<arch>}, pinned at
     * {@code XServerDisplayActivity.setWinePath(wineInfo.path)}), so it tracks Proton 9/10/11
     * automatically instead of hardcoding a version. Runs on every start right before the guest
     * process is spawned; {@link WinebusRumblePatcher#patchDuration} is idempotent and
     * exact-count-guarded, so re-running is cheap and a no-op once patched.
     */
    private void patchWinebusRumbleDuration() {
        try {
            String archDir = wineInfo.isArm64EC() ? "aarch64-unix" : "x86_64-unix";
            File winebus = new File(environment.getImageFs().getWinePath(),
                    "lib/wine/" + archDir + "/winebus.so");
            WinebusRumblePatcher.patchDuration(winebus, archDir);
        } catch (Exception e) {
            // Never let a cosmetic rumble tweak block a game launch.
            Log.w("GuestProgramLauncherComponent", "winebus rumble patch skipped: " + e.getMessage());
        }
    }


    private String checkDependencies() {
        String curlPath = environment.getImageFs().getRootDir().getPath() + "/usr/lib/libXau.so";
        String lddCommand = "ldd " + curlPath;

        StringBuilder output = new StringBuilder("Checking Curl dependencies...\n");

        try {
            java.lang.Process process = Runtime.getRuntime().exec(lddCommand);
            BufferedReader reader = new BufferedReader(new InputStreamReader(process.getInputStream()));
            BufferedReader errorReader = new BufferedReader(new InputStreamReader(process.getErrorStream()));

            String line;
            while ((line = reader.readLine()) != null) {
                output.append(line).append("\n");
            }
            while ((line = errorReader.readLine()) != null) {
                output.append(line).append("\n");
            }

            process.waitFor();
        } catch (Exception e) {
            output.append("Error running ldd: ").append(e.getMessage());
        }

        Log.d("CurlDeps", output.toString()); // Log the full dependency output
        return output.toString();
    }


    @Override
    public void stop() {
        synchronized (lock) {
            if (pid != -1) {
                Process.killProcess(pid);
                pid = -1;
            }
        }
    }

    // Linux PID of the top-level guest process (wine/box64). Used read-only by the runtime-backend
    // HUD chip to probe /proc/<pid>/maps for the FEX unixlib. -1 until the guest is started.
    public static int getPid() {
        return pid;
    }

    public Callback<Integer> getTerminationCallback() {
        return terminationCallback;
    }

    public void setTerminationCallback(Callback<Integer> terminationCallback) {
        this.terminationCallback = terminationCallback;
    }

    public String getGuestExecutable() {
        return guestExecutable;
    }

    public void setGuestExecutable(String guestExecutable) {
        this.guestExecutable = guestExecutable;
    }

    public String[] getBindingPaths() {
        return bindingPaths;
    }

    public void setBindingPaths(String[] bindingPaths) {
        this.bindingPaths = bindingPaths;
    }

    public EnvVars getEnvVars() {
        return envVars;
    }

    public void setEnvVars(EnvVars envVars) {
        this.envVars = envVars;
    }

    public String getBox64Preset() {
        return box64Preset;
    }

    public void setBox64Preset(String box64Preset) {
        this.box64Preset = box64Preset;
    }

    public void setFEXCorePreset (String fexcorePreset) { this.fexcorePreset = fexcorePreset; }

    /**
     * Values to apply INSTEAD of looking the preset id up in the shared preset list — set when the
     * container or the game carries its own copy of that preset
     * ({@link com.winlator.star.core.PresetOverrides}). Null (the normal case) keeps the previous
     * behaviour exactly: resolve the id through the preset manager.
     */
    private EnvVars box64PresetVars = null;
    private EnvVars fexcorePresetVars = null;

    public void setBox64PresetVars(EnvVars envVars) { this.box64PresetVars = envVars; }

    public void setFEXCorePresetVars(EnvVars envVars) { this.fexcorePresetVars = envVars; }

    private int execGuestProgram() {
        Context context = environment.getContext();
        ImageFs imageFs = environment.getImageFs();
        File rootDir = imageFs.getRootDir();

        SharedPreferences preferences = PreferenceManager.getDefaultSharedPreferences(context);
        boolean enableBox64Logs = preferences.getBoolean("enable_box64_logs", false);
        boolean openWithAndroidBrowser = preferences.getBoolean("open_with_android_browser", true);
        boolean shareAndroidClipboard = preferences.getBoolean("share_android_clipboard", false);

        if (openWithAndroidBrowser)
            envVars.put("WINE_OPEN_WITH_ANDROID_BROWSER", "1");
        if (shareAndroidClipboard) {
            envVars.put("WINE_FROM_ANDROID_CLIPBOARD", "1");
            envVars.put("WINE_TO_ANDROID_CLIPBOARD", "1");
        }

        EnvVars envVars = new EnvVars();

        addBox64EnvVars(envVars, enableBox64Logs);
        envVars.putAll(fexcorePresetVars != null
                ? fexcorePresetVars : FEXCorePresetManager.getEnvVars(context, fexcorePreset));

        String renderer = GPUInformation.getRenderer(null, null);

        if (renderer.contains("Mali")) //Mali Cope HAHAHAHAHAHA
            envVars.put("BOX64_MMAP32", "0");

        if (envVars.get("BOX64_MMAP32").equals("1") && !wineInfo.isArm64EC()) {
            Log.d("GuestProgramLauncherComponent", "Disabling map memory placed");
            envVars.put("WRAPPER_DISABLE_PLACED", "1");
        }

        // Setting up essential environment variables for Wine
        envVars.put("HOME", imageFs.home_path);
        envVars.put("USER", ImageFs.USER);
        envVars.put("TMPDIR", rootDir.getPath() + "/usr/tmp");
        envVars.put("XDG_DATA_DIRS", rootDir.getPath() + "/usr/share");
        envVars.put("LD_LIBRARY_PATH", rootDir.getPath() + "/usr/lib" + ":" + "/system/lib64");
        envVars.put("XDG_CONFIG_DIRS", rootDir.getPath() + "/usr/etc/xdg");
        envVars.put("GST_PLUGIN_PATH", rootDir.getPath() + "/usr/lib/gstreamer-1.0");
        envVars.put("FONTCONFIG_PATH", rootDir.getPath() + "/usr/etc/fonts");
        envVars.put("VK_LAYER_PATH", rootDir.getPath() + "/usr/share/vulkan/implicit_layer.d" + ":" + rootDir.getPath() + "/usr/share/vulkan/explicit_layer.d");
        envVars.put("WRAPPER_LAYER_PATH", rootDir.getPath() + "/usr/lib");
        // The graphics tag layer (ImageFsInstaller.installGfxTagLayer) tells the HUD which graphics API
        // the game draws with; BANNER_GFX_LAYER=0 in a game's or container's env vars turns it off.
        envVars.put(com.winlator.star.xenvironment.ImageFsInstaller.GFX_TAG_LAYER_ENV, "1");
        envVars.put("WRAPPER_CACHE_PATH", rootDir.getPath() + "/usr/var/cache");
        envVars.put("WINE_NO_DUPLICATE_EXPLORER", "1");
        envVars.put("PREFIX", rootDir.getPath() + "/usr");
        if (waylandMode) {
            // Wayland display path: point Wine at the embedded compositor's socket. winewayland's
            // unixlib runs host-side (no chroot — the guest uses full /data paths), so XDG_RUNTIME_DIR
            // must be the FULL host path where XServerDisplayActivity created the socket
            // (imagefs/tmp/wayland-0), not a bare "/tmp". Skip DISPLAY (winex11.drv is hidden anyway).
            envVars.put("WAYLAND_DISPLAY", "wayland-0");
            // Must match XServerDisplayActivity.startWaylandCompositor: filesDir/.wayland-rt (NOT
            // imagefs/tmp, which setupXEnvironment clears out from under the compositor's socket).
            envVars.put("XDG_RUNTIME_DIR", new File(context.getFilesDir(), ".wayland-rt").getPath());
            // winewayland.so's DT_NEEDED libwayland-client/-egl/xkbcommon/xkbregistry are bundled in
            // the Proton wcp's lib/ with the exact sonames winewayland was linked against (unversioned,
            // e.g. "libxkbcommon.so"). imagefs/usr/lib ships versioned sonames ("libxkbcommon.so.0"),
            // which bionic rejects with a verneed mismatch. So prepend the wcp lib/ to LD_LIBRARY_PATH:
            // the 4 wayland libs resolve there (matching sonames); their transitive deps (libffi,
            // libandroid-support, libc…) still resolve from imagefs/usr/lib further down the path.
            envVars.put("LD_LIBRARY_PATH", imageFs.getWinePath() + "/lib" + ":"
                    + rootDir.getPath() + "/usr/lib" + ":" + "/system/lib64");
        } else {
            envVars.put("DISPLAY", ":0");
        }
        envVars.put("WINE_DISABLE_FULLSCREEN_HACK", "1");
        envVars.put("GST_PLUGIN_FEATURE_RANK", "ximagesink:3000");
        envVars.put("ALSA_CONFIG_PATH", rootDir.getPath() + "/usr/share/alsa/alsa.conf" + ":" + rootDir.getPath() + "/usr/etc/alsa/conf.d/android_aserver.conf");
        envVars.put("ALSA_PLUGIN_DIR", rootDir.getPath() + "/usr/lib/alsa-lib");
        envVars.put("OPENSSL_CONF", rootDir.getPath() + "/usr/etc/tls/openssl.cnf");
        envVars.put("SSL_CERT_FILE", rootDir.getPath() + "/usr/etc/tls/cert.pem");
        envVars.put("SSL_CERT_DIR", rootDir.getPath() + "/usr/etc/tls/certs");
        // Wine's crypt32 imports this bundle into the Windows ROOT certificate store. Without it
        // the store only holds Wine's built-in Microsoft roots: Android 14+ moved the system CAs
        // to an APEX path Wine does not scan, so TLS verification fails for anything that trusts
        // via the Windows store (e.g. the EOS SDK's websockets, winhttp/wininet callers).
        envVars.put("WINE_ADDITIONAL_CERTS_DIR", rootDir.getPath() + "/usr/etc/tls/cert.pem");
        envVars.put("WINE_X11FORCEGLX", "1");
        envVars.put("WINE_GST_NO_GL", "1");
        envVars.put("SteamGameId", "0");
        envVars.put("PROTON_AUDIO_CONVERT", "0");
        envVars.put("PROTON_VIDEO_CONVERT", "0");
        envVars.put("PROTON_DEMUX", "0");

        String winePath = imageFs.getWinePath() + "/bin";

        Log.d("GuestProgramLauncherComponent", "WinePath is " + winePath);

        envVars.put("PATH", winePath + ":" +
                rootDir.getPath() + "/usr/bin");

 
        envVars.put("ANDROID_SYSVSHM_SERVER", rootDir.getPath() + UnixSocketConfig.SYSVSHM_SERVER_PATH);

        // Pick the first USABLE IPv4 resolver, not blindly getDnsServers().get(0).
        // The guest netstack can't use an IPv6 link-local server (the %wlan0 scope
        // is meaningless inside the container), and dual-stack networks frequently
        // list an fe80:: address first — taking [0] then handed the guest an
        // unresolvable DNS (connectivity fine, every hostname lookup failed).
        // Fall back to 8.8.4.4 when the active network exposes no usable IPv4 server.
        String primaryDNS = "8.8.4.4";
        ConnectivityManager connectivityManager = (ConnectivityManager) context.getSystemService(Service.CONNECTIVITY_SERVICE);
        Network activeNetwork = connectivityManager.getActiveNetwork();
        if (activeNetwork != null) {
            LinkProperties linkProperties = connectivityManager.getLinkProperties(activeNetwork);
            if (linkProperties != null) {
                for (InetAddress dnsServer : linkProperties.getDnsServers()) {
                    if (dnsServer instanceof Inet4Address
                            && !dnsServer.isLoopbackAddress()
                            && !dnsServer.isAnyLocalAddress()
                            && !dnsServer.isLinkLocalAddress()) {
                        primaryDNS = dnsServer.getHostAddress();
                        break;
                    }
                }
            }
        }
        envVars.put("ANDROID_RESOLV_DNS", primaryDNS);
        envVars.put("WINE_NEW_NDIS", "1");
        // Default-route gateway for the layer's WINE_NEW_NDIS route table (eanet layers): the guest's
        // GetBestRoute()/SIO_ROUTING_INTERFACE_QUERY need a 0.0.0.0/0 entry; the layer falls back to
        // the subnet .1 when this is absent, so older layers are unaffected.
        if (activeNetwork != null) {
            LinkProperties lp = connectivityManager.getLinkProperties(activeNetwork);
            if (lp != null) {
                for (RouteInfo r : lp.getRoutes()) {
                    InetAddress gw = r.getGateway();
                    if (gw instanceof Inet4Address && !gw.isAnyLocalAddress()
                            && r.getDestination() != null && r.getDestination().getPrefixLength() == 0) {
                        envVars.put("WINE_ANDROID_GATEWAY", gw.getHostAddress());
                        break;
                    }
                }
            }
        }

        String ld_preload = "";

        // Check for specific shared memory libraries
        if ((new File(imageFs.getLibDir(), "libandroid-sysvshm.so")).exists()){
            ld_preload = imageFs.getLibDir() + "/libandroid-sysvshm.so";
        }

        // Copy libfakeinput.so
        File fakeinputDest = new File(imageFs.getLibDir(), "libfakeinput.so");
        String nativeLibDir = environment.getContext().getApplicationInfo().nativeLibraryDir;
        File fakeinputSrc = new File(nativeLibDir, "libfakeinput.so");

        Log.d("GuestLauncher", "nativeLibDir: " + nativeLibDir);
        Log.d("GuestLauncher", "fakeinputSrc exists: " + fakeinputSrc.exists());
        Log.d("GuestLauncher", "fakeinputDest: " + fakeinputDest.getAbsolutePath());

        try {
            if (fakeinputSrc.exists()) {
                // Refresh every launch so the guest reader can never skew from the
                // app-side writer (a same-size rebuild defeats length checks).
                // Do NOT reintroduce a `!fakeinputDest.exists()` guard here.
                FileUtils.copy(fakeinputSrc, fakeinputDest);
                Log.d("GuestLauncher", "Copied libfakeinput.so to imagefs");
            } else if (!fakeinputDest.exists()) {
                Log.e("GuestLauncher", "libfakeinput.so NOT FOUND in APK: " + fakeinputSrc.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy libfakeinput.so: " + e.getMessage());
            e.printStackTrace();
        }

        Log.d("GuestLauncher", "fakeinputDest exists after copy: " + fakeinputDest.exists());
        if (fakeinputDest.exists()) {
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += fakeinputDest.getAbsolutePath();
        }

        // Locale fix: Android's setlocale(…, "") ignores LC_ALL and answers "C.UTF-8", which Wine read as an
        // unknown locale -> en-US -> code page 1252 (GBK / Shift-JIS games showed mojibake). liblocale_fix.so
        // hands Wine the LC_ALL name instead. LOCALE_FIX_DISABLE=1 in the env vars turns it off.
        File localeFixDest = new File(imageFs.getLibDir(), "liblocale_fix.so");
        File localeFixSrc = new File(nativeLibDir, "liblocale_fix.so");
        try {
            if (localeFixSrc.exists()) FileUtils.copy(localeFixSrc, localeFixDest);
            else if (!localeFixDest.exists()) Log.e("GuestLauncher", "liblocale_fix.so NOT FOUND in APK: " + localeFixSrc.getAbsolutePath());
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy liblocale_fix.so: " + e.getMessage());
        }
        if (localeFixDest.exists()) {
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += localeFixDest.getAbsolutePath();
        }

        // Hostname fix: Android's hostname is "localhost", so Epic Online Services resolved its own address
        // to 127.0.0.1 and online play had no address for a peer. libhostname_fix.so answers the device's
        // network address instead (not to wineboot, so the Windows computer name stays). HOSTNAME_FIX_DISABLE=1
        // in the env vars turns it off.
        File hostnameFixDest = new File(imageFs.getLibDir(), "libhostname_fix.so");
        File hostnameFixSrc = new File(nativeLibDir, "libhostname_fix.so");
        try {
            if (hostnameFixSrc.exists()) FileUtils.copy(hostnameFixSrc, hostnameFixDest);
            else if (!hostnameFixDest.exists()) Log.e("GuestLauncher", "libhostname_fix.so NOT FOUND in APK: " + hostnameFixSrc.getAbsolutePath());
        } catch (Exception e) {
            Log.e("GuestLauncher", "Failed to copy libhostname_fix.so: " + e.getMessage());
        }
        if (hostnameFixDest.exists()) {
            if (!ld_preload.isEmpty()) ld_preload += ":";
            ld_preload += hostnameFixDest.getAbsolutePath();
        }

        // Force SSBS (arm64ec only): Wine's arm64 signal return rebuilds PSTATE from a Windows CONTEXT
        // and clears SSBS, so game threads run with speculative store bypass disabled. Rebuilt layers
        // honour WINE_FORCE_SSBS; libssbs.so sets the bit from outside for layers that predate it.
        // Per-game "1"/"0" overrides the container switch; "" follows it.
        if (wineInfo.isArm64EC()) {
            boolean forceSsbs = container.isForceSsbs();
            if (shortcut != null) {
                String ssbsExtra = shortcut.getExtra("forceSsbs");
                if (ssbsExtra.equals("1") || ssbsExtra.equals("0")) forceSsbs = ssbsExtra.equals("1");
            }
            Log.d("GuestLauncher", "Force SSBS: " + (forceSsbs ? "on" : "off"));
            if (forceSsbs) {
                File ssbsDest = new File(imageFs.getLibDir(), "libssbs.so");
                File ssbsSrc = new File(nativeLibDir, "libssbs.so");
                try {
                    if (ssbsSrc.exists()) {
                        FileUtils.copy(ssbsSrc, ssbsDest);
                        Log.d("GuestLauncher", "Copied libssbs.so to imagefs");
                    } else if (!ssbsDest.exists()) {
                        Log.e("GuestLauncher", "libssbs.so NOT FOUND in APK: " + ssbsSrc.getAbsolutePath());
                    }
                } catch (Exception e) {
                    Log.e("GuestLauncher", "Failed to copy libssbs.so: " + e.getMessage());
                    e.printStackTrace();
                }
                if (ssbsDest.exists()) {
                    if (!ld_preload.isEmpty()) ld_preload += ":";
                    ld_preload += ssbsDest.getAbsolutePath();
                }
            }
            envVars.put("WINE_FORCE_SSBS", forceSsbs ? "1" : "0");
        }

        // No discovery node is created here: event<N> exists only while a controller holds slot N
        // (WinHandler's slot writers create and remove them). An always-present event0 was a pad with
        // nothing behind it whenever no controller held player 1.
        File devInputDir = new File(imageFs.getRootDir(), "dev/input");
        devInputDir.mkdirs();

        envVars.put("FAKE_EVDEV_DIR", devInputDir.getAbsolutePath());
        envVars.put("FAKE_EVDEV_VIBRATION", "1");

        // Controller identity (core.ControllerIdentity): FAKE_EVDEV_IDENTITY for the evdev layer, plus
        // the SDL hints, hidraw opt-out and SDL mapping that identity needs. Generic adds nothing, as
        // before. Put here, ahead of the container's and the game's own env vars merged below, so an
        // explicit value there still wins; the hidraw list and the SDL mapping list are combined with
        // an explicit value instead of being replaced by it.
        String padIdentity = ControllerIdentity.effective(container, shortcut);
        Map<String, String> identityEnv = ControllerIdentity.launchEnv(padIdentity);
        for (Map.Entry<String, String> entry : identityEnv.entrySet()) {
            String name = entry.getKey();
            if (this.envVars != null && this.envVars.has(name) && ControllerIdentity.isMergedEnv(name)) {
                this.envVars.put(name, ControllerIdentity.mergeEnv(name, entry.getValue(), this.envVars.get(name)));
            } else {
                envVars.put(name, entry.getValue());
            }
        }

        // Controller input reaches the guest through BANNERIN: one fixed-size state file per slot
        // (see BannerinWriter). Prepare all 4 and hand the native reader their paths, so an open()
        // of /dev/input/eventN attaches to the matching slot. The slot state is process-wide and
        // shared with the WinHandler writers created later in this same process.
        String padPaths = BannerinWriter.getRingEnv(devInputDir);
        if (padPaths != null && !padPaths.isEmpty()) {
            envVars.put("FAKE_EVDEV_MEMFD_PATHS", padPaths);
        }
        // BANNERIN control block, written before the guest starts: every slot's identity (the evdev
        // layer reads it when a reader attaches, ahead of FAKE_EVDEV_IDENTITY, so a reconnect presents a
        // changed one), the session control (stick pacing; Direct XInput's mode and flags) and
        // DirectInput vibration (read when a reader attaches; BANNERIN_DINPUT_FF in the env vars wins).
        BannerinSessionControl.writeSlotIdentities(padIdentity);
        BannerinSessionControl.writeSessionControl(StickPacing.forGame(container, shortcut),
                bannerinXInputMode, bannerinXInputFlags, StickPacing.envOverrides(container, shortcut));
        BannerinSessionControl.writeFfMode(DInputVibration.forGame(container, shortcut));
        BannerinSessionControl.writeDInputMode(bannerinDInputMode, bannerinDInputFlags);
        if (DInputVibration.envOverride(container, shortcut) != null) {
            Log.i("GuestLauncher", "DirectInput vibration: " + DInputVibration.ENV + " in the env vars decides ("
                    + (DInputVibration.effective(container, shortcut) ? "on" : "off") + ")");
        }

        // Network games that stream (test, netdrive/NetStream.kt): the game sits in a stand-in folder of sparse files;
        // libnetfs.so fetches each part from the network drive as the game reads it. Only for those games.
        if (shortcut != null && container != null) {
            java.util.Map<String, String> netEnv = com.winlator.star.netdrive.NetStream.launchEnv(environment.getContext(), container, shortcut.path);
            if (netEnv != null) {
                File netfsDest = new File(imageFs.getLibDir(), "libnetfs.so");
                File netfsSrc = new File(nativeLibDir, "libnetfs.so");
                try {
                    if (netfsSrc.exists()) FileUtils.copy(netfsSrc, netfsDest);
                    else if (!netfsDest.exists()) Log.e("GuestLauncher", "libnetfs.so NOT FOUND in APK: " + netfsSrc.getAbsolutePath());
                } catch (Exception e) {
                    Log.e("GuestLauncher", "Failed to copy libnetfs.so: " + e.getMessage());
                }
                if (netfsDest.exists()) {
                    // First in line: libfakeinput.so's read() sends every non-controller read straight to
                    // syscall(SYS_read), so a library after it never sees read() (11-15: Darksiders' Steam emulator
                    // settings came back empty and the game stopped at a black screen).
                    ld_preload = netfsDest.getAbsolutePath() + (ld_preload.isEmpty() ? "" : ":" + ld_preload);
                    for (java.util.Map.Entry<String, String> e : netEnv.entrySet()) envVars.put(e.getKey(), e.getValue());
                    Log.i("GuestLauncher", "Network game: streaming " + netEnv.get("BLNETFS_ROOT"));
                }
            }
        }

        Log.d("GuestLauncher", "Final LD_PRELOAD: " + ld_preload);
        // winewayland.so (unixlib) dlopens libwayland-client/-egl/xkbcommon/xkbregistry. These resolve
        // from imagefs/usr/lib via LD_LIBRARY_PATH exactly like winex11.so's libX11/libXext deps do
        // (proven: winex11.so has the same Termux RUNPATH yet loads fine). So NO wayland-specific
        // LD_PRELOAD — force-preloading them into the main `wine` executable aborts startup
        // ("CANNOT LINK EXECUTABLE"). installWaylandLibs stages the libs into imagefs/usr/lib.
        envVars.put("LD_PRELOAD", ld_preload);

        if (this.envVars.has("MANGOHUD")) {
            this.envVars.remove("MANGOHUD");
        }

        if (this.envVars.has("MANGOHUD_CONFIG")) {
            this.envVars.remove("MANGOHUD_CONFIG");
        }

        // WINEVMEMMAXSIZE (MB) caps the guest Wine VA reservation — the fix for heavy AAA titles
        // (e.g. Deus Ex: MD on EOS) that reserve hundreds of GB of address space up-front and OOM the
        // X server (observed ~489 GB: err:virtual:allocate_virtual_memory ... size 71f6ea0000). It is
        // OPT-IN / default-off: set it per shortcut/container envVars only when a game needs it (it
        // then propagates to the guest verbatim via the external-env merge below, covering both the
        // arm64ec/WOWBox64+FEX and box64 paths). Recognized in the env-var picker (KnownEnvVars).
        // Only effective on a Wine/Proton build patched to READ WINEVMEMMAXSIZE (coffincolors ntdll
        // patch, not in stock Wine); inert otherwise.

        // Merge any additional environment variables from external sources
        if (this.envVars != null) {
            envVars.putAll(this.envVars);
        }
        // Android 10 and older: the imagefs libraries and the Turnip drivers import libc functions from
        // API 30 (memfd_create, C11 threads, statx). libandroid10_compat.so provides them; added after the
        // merge so a container's own LD_PRELOAD keeps it. BANNER_ANDROID10_COMPAT=1 forces it on, =0 off.
        applyAndroid10Compat(envVars, imageFs, nativeLibDir);

        // NeuralScale upscaler with the NPU pack: its QNN library folder onto LD_LIBRARY_PATH (no-op otherwise).
        com.winlator.star.core.neuralscale.NeuralScaleManager.appendQnnLibraryPath(envVars);

        // One line per launch with the identity the pads actually present (after the merge, so an
        // explicit FAKE_EVDEV_IDENTITY shows up as what it is) and the identity env that went with it.
        {
            String presented = envVars.has(ControllerIdentity.ENV) ? envVars.get(ControllerIdentity.ENV) : "";
            StringBuilder extra = new StringBuilder();
            for (String name : identityEnv.keySet()) {
                if (name.equals(ControllerIdentity.ENV) || !envVars.has(name)) continue;
                extra.append(extra.length() == 0 ? "; env " : ", ").append(name);
                if (!name.equals("SDL_GAMECONTROLLERCONFIG")) extra.append('=').append(envVars.get(name));
            }
            Log.i("GuestLauncher", "Controller identity: " + ControllerIdentity.describe(presented)
                    + " (FAKE_EVDEV_IDENTITY=" + (presented.isEmpty() ? "unset" : presented)
                    + ", from " + ControllerIdentity.source(container, shortcut) + ")" + extra);
        }


        String emulator = container.getEmulator();
        if (shortcut != null)
            emulator = shortcut.getExtra("emulator", container.getEmulator());

        // Construct the command without Box64 to the Wine executable
        String command = "";
        String overriddenCommand = envVars.get("GUEST_PROGRAM_LAUNCHER_COMMAND");
        if (!overriddenCommand.isEmpty()) {
            String[] parts = overriddenCommand.split(";");
            for (String part : parts)
                command += part + " ";
            command = command.trim();
        }
        else {
            if (wineInfo.isArm64EC()) {
                command = winePath + "/" + guestExecutable;
                if (emulator.toLowerCase().equals("fexcore"))
                    envVars.put("HODLL", "libwow64fex.dll");
                else
                    envVars.put("HODLL", "wowbox64.dll");
            } else
                command = imageFs.getBinDir() + "/box64 " + guestExecutable;
        }

        // **Maybe remove this: Set execute permissions for box64 if necessary (Glibc/Proot artifact)
        File box64File = new File(rootDir, "/usr/bin/box64");
        if (box64File.exists()) {
            FileUtils.chmod(box64File, 0755);
        }

        // Diagnostic: dump every env var the Wine process actually receives.
        // Log individually to stay under Android's ~4KB per-message truncation limit.
        if (BuildConfig.DEBUG) {
            String[] finalEnv = envVars.toStringArray();
            Log.d("GuestProgramLauncherComponent", "=== FINAL ENV VARS (" + finalEnv.length + " entries) ===");
            for (String entry : finalEnv) {
                Log.d("GuestProgramLauncherComponent", "  " + SteamLogRedactor.redact(entry));
            }
        }

        // Bring a stale prefix up to date BEFORE the session, X11 and Wayland alike, with Wine Mono's
        // download prompt switched off for that step only (see updatePrefixBeforeSession).
        String wineLauncher = wineInfo.isArm64EC() ? winePath + "/wine" : imageFs.getBinDir() + "/box64 wine";
        updatePrefixBeforeSession(envVars, wineLauncher, rootDir, imageFs);

        return ProcessHelper.exec(command, envVars.toStringArray(), rootDir, (status) -> {
            synchronized (lock) {
                pid = -1;
            }
            // A streamed network game set to "Stream only" is emptied again once it has closed.
            if (shortcut != null) com.winlator.star.netdrive.NetStream.onGameExit(environment.getContext(), container, shortcut.path);

            if (terminationCallback != null)
                terminationCallback.call(status);
        });
    }

    /**
     * Run Wine's prefix update (the wine.inf install ntdll triggers through {@code wineboot --init}
     * in the FIRST process of a session) in a throwaway session of its own - headless on Wayland, on
     * the already-running X server on X11 - before the real launch,
     * whenever the prefix is stale: a new container (no layer's prefixPack ships a stamp except the
     * x86_64 Proton one, which says "disable") and the first launch after its layer changed. Every
     * display backend and every layer; {@code wineLauncher} is {@code <layer>/bin/wine} for arm64ec
     * and {@code box64 wine} otherwise, the same way the session itself is started.
     *
     * Mono: wine.inf's RegisterDlls section registers mscoree.dll, and mscoree's DllRegisterServer
     * runs install_wine_mono(): no C:\windows\mono and no share/wine/mono (no layer ships Wine Mono)
     * means {@code control.exe appwiz.cpl install_mono}, whose last resort is the "Wine Mono Installer"
     * dialog offering a download from winehq.org. That was the prompt on every new container and every
     * layer switch, on every layer. {@code mscoree=d} for this process tree only makes setupapi skip
     * the registration (its COM classes are already in every prefixPack), so no prompt and no network;
     * the game session keeps the container's own overrides untouched, so a .NET game still loads
     * mscoree and the Wine Mono the Components installer put in the prefix. (mshtml needs nothing
     * here: no layer's DllRegisterServer asks for Gecko; that only happens when a program uses it.)
     *
     * Why a separate step at all: the env above must not reach the game, and ntdll hands the FIRST
     * process's environment to the {@code wineboot --init} it spawns, so the update cannot run inside
     * the session with its own env. Wayland also needs it off the desktop's path: on the first launch
     * after a layer install/repoint the prefix's {@code .update-timestamp}
     * no longer matches the layer's {@code wine.inf} mtime, so ntdll blocks explorer (the session's
     * first process) before its main() for the ~7 s install. wineboot's wait dialog then needs a
     * desktop window while none exists, win32u auto-spawns {@code explorer.exe /desktop} on the
     * "Default" desktop, that explorer is closed at once by the server's zero desktop-close timeout
     * (Proton default), and the display cache our explorer builds afterwards carries monitors with
     * no source - win32u's 1024x768 fallback rect - so the virtual desktop came up at 1024x768 (then
     * 1024x1488) instead of the container size; the second launch, prefix now current, was right.
     * Doing the update here, with no display driver at all, keeps it off the desktop's critical
     * path, so the first launch takes the same path as the second.
     *
     * Same test as wineboot's update_timestamp(): the file holds wine.inf's mtime in seconds
     * ("disable" opts out); {@code wineboot -h} exits at argument parsing, the update itself is done
     * by the {@code --init} instance ntdll spawns for the first process. Afterwards the wineserver
     * shuts down by itself (services only, 3 s master-socket timeout) and flushes the registry; we
     * wait for that so the real launch starts from a clean prefix, and only force-terminate as a last
     * resort. X11 used to keep the in-session update; it now takes this step too, for the Mono reason,
     * with DISPLAY kept (unlike Wayland) so nothing else about its update changes.
     */
    private void updatePrefixBeforeSession(EnvVars guestEnv, String wineLauncher, File rootDir, ImageFs imageFs) {
        final String tag = "GuestProgramLauncherComponent";
        try {
            File wineInf = new File(imageFs.getWinePath(), "share/wine/wine.inf");
            File stamp = new File(rootDir, ImageFs.WINEPREFIX + "/.update-timestamp");
            if (!wineInf.isFile()) return;
            long infMtime = wineInf.lastModified() / 1000L;
            String current = stamp.isFile() ? FileUtils.readString(stamp) : "";
            if (current == null) current = "";
            current = current.trim();
            if (current.startsWith("disable")) return;
            long stamped = -1;
            int i = 0;
            while (i < current.length() && Character.isDigit(current.charAt(i))) i++;
            if (i > 0) {
                try { stamped = Long.parseLong(current.substring(0, i)); } catch (NumberFormatException ignored) {}
            }
            if (stamped == infMtime) return;

            EnvVars env = new EnvVars();
            env.putAll(guestEnv);
            if (waylandMode) {
                // No display for this session: wineboot's wait dialog and the explorer win32u spawns for
                // it run on the null driver instead of connecting to the compositor. libwayland falls back
                // to "wayland-0" under XDG_RUNTIME_DIR when WAYLAND_DISPLAY is unset, so drop both.
                env.remove("WAYLAND_DISPLAY");
                env.remove("XDG_RUNTIME_DIR");
                env.remove("DISPLAY");
            }
            // X11 keeps DISPLAY: XServerComponent starts before this component, so the X server is
            // already up and the update runs with the same env it had inside the session.
            // No Wine Mono download prompt (see above). Appended last: in WINEDLLOVERRIDES a later entry
            // for the same dll replaces an earlier one, so this wins over a user's own mscoree entry.
            String overrides = withMscoreeDisabled(env.get("WINEDLLOVERRIDES"));
            env.put("WINEDLLOVERRIDES", overrides);
            Log.i(tag, "prefix update: .update-timestamp \"" + current + "\" != wine.inf mtime " + infMtime
                    + " (" + wineInf.getPath() + "); running Wine's prefix update before the "
                    + (waylandMode ? "Wayland" : "X11") + " session, WINEDLLOVERRIDES=" + overrides);
            long t0 = System.currentTimeMillis();
            int status = ProcessHelper.execAndWait(wineLauncher + " wineboot -h", env.toStringArray(), rootDir, 180_000);
            // Let the wineserver wind down on its own (it flushes the registry on exit).
            long deadline = System.currentTimeMillis() + 30_000;
            while (!ProcessHelper.listRunningWineProcesses().isEmpty() && System.currentTimeMillis() < deadline) {
                try { Thread.sleep(200); } catch (InterruptedException e) { Thread.currentThread().interrupt(); break; }
            }
            if (!ProcessHelper.listRunningWineProcesses().isEmpty()) {
                Log.w(tag, "prefix update: wine processes still alive after the prefix update; terminating them");
                ProcessHelper.terminateAllWineProcessesAndWait(3000, true);
            }
            String after = stamp.isFile() ? FileUtils.readString(stamp) : "";
            Log.i(tag, "prefix update: finished in " + (System.currentTimeMillis() - t0) + " ms (wineboot exit "
                    + status + "), .update-timestamp now \"" + (after == null ? "" : after.trim()) + "\"");
        } catch (Throwable t) {
            Log.w(tag, "prefix update: the step before the session failed; launching anyway", t);
        }
    }

    /** {@code overrides} (a WINEDLLOVERRIDES value, possibly empty) with {@code mscoree=d} appended. */
    static String withMscoreeDisabled(String overrides) {
        String o = overrides == null ? "" : overrides.trim();
        while (o.endsWith(";")) o = o.substring(0, o.length() - 1).trim();
        return o.isEmpty() ? "mscoree=d" : o + ";mscoree=d";
    }

    private void addBox64EnvVars(EnvVars envVars, boolean enableLogs) {
        envVars.put("BOX64_NOBANNER", ProcessHelper.PRINT_DEBUG && enableLogs ? "0" : "1");
        envVars.put("BOX64_DYNAREC", "1");

        if (enableLogs) {
            envVars.put("BOX64_LOG", "1");
            envVars.put("BOX64_DYNAREC_MISSING", "1");
        }

        envVars.putAll(box64PresetVars != null ? box64PresetVars
                : Box64PresetManager.getEnvVars("box64", environment.getContext(), box64Preset));
        envVars.put("BOX64_X11GLX", "1");
        envVars.put("BOX64_NORCFILES", "1");
    }

    public void suspendProcess() {
        synchronized (lock) {
            if (pid != -1) ProcessHelper.suspendProcess(pid);
        }
    }

    public void resumeProcess() {
        synchronized (lock) {
            if (pid != -1) ProcessHelper.resumeProcess(pid);
        }
    }
}
