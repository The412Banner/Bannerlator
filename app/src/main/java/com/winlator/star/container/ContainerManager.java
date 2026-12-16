package com.winlator.star.container;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.Environment;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import androidx.preference.PreferenceManager;

import com.winlator.star.R;
import com.winlator.star.components.ComponentInstallRecords;
import com.winlator.star.contents.ContentsManager;
import com.winlator.star.core.Callback;
import com.winlator.star.core.FileUtils;
import com.winlator.star.core.MSLink;
import com.winlator.star.core.OnExtractFileListener;
import com.winlator.star.core.StringUtils;
import com.winlator.star.core.TarCompressorUtils;
import com.winlator.star.core.WineInfo;
import com.winlator.star.core.WinePath;
import com.winlator.star.core.WineRegistryEditor;
import com.winlator.star.store.SteamInstallPaths;
import com.winlator.star.store.SteamLibraryFound;
import com.winlator.star.xenvironment.ImageFs;

import java.util.Arrays;

import com.winlator.star.core.EnvVars;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.util.ArrayList;
import java.util.Comparator;
import java.util.concurrent.Executors;

public class ContainerManager {
    // Guarded by itself: refresh() may run from the main thread (ON_RESUME) and from the
    // cover-art worker thread at the same time, and each one clears + refills this list before
    // walking it. Readers iterate a snapshot; writers mutate under the lock. (CME on add-exe)
    private final ArrayList<Container> containers = new ArrayList<>();

    /** A copy safe to iterate while another thread reloads or edits the list. */
    private ArrayList<Container> snapshotContainers() {
        synchronized (containers) {
            return new ArrayList<>(containers);
        }
    }
    private int maxContainerId = 0;
    private final File homeDir;
    private final Context context;

    private boolean isInitialized = false; // New flag to track initialization

    public ContainerManager(Context context) {
        this.context = context;
        File rootDir = ImageFs.find(context).getRootDir();
        homeDir = new File(rootDir, "home");
        loadContainers();
        migrateGyroPrefsToContainers();
        migrateVkd3dShaderModelDefault();
        migrateVkd3dLevelAuto();
        isInitialized = true;
    }

    // One-shot: add VKD3D_SHADER_MODEL=6_6 (new in Container.DEFAULT_ENV_VARS, 3.1.6) to every
    // container that doesn't mention the variable, and to any saved "New Container Defaults" profile,
    // so an app update covers existing containers the way a fresh install covers new ones. Keyed on
    // "vkd3d_sm66_default_added" so it fires once per install: a user who deletes the variable
    // afterwards keeps it deleted. Containers that already carry ANY value for it are left alone.
    private void migrateVkd3dShaderModelDefault() {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        if (prefs.getBoolean("vkd3d_sm66_default_added", false)) return;

        int patched = 0;
        for (Container container : snapshotContainers()) {
            EnvVars env = new EnvVars(container.getEnvVars());
            if (env.has("VKD3D_SHADER_MODEL")) continue;
            env.put("VKD3D_SHADER_MODEL", "6_6");
            container.setEnvVars(env.toString());
            container.saveData();
            patched++;
        }
        for (String arch : new String[]{com.winlator.star.core.NewContainerDefaults.ARCH_ARM64EC,
                                        com.winlator.star.core.NewContainerDefaults.ARCH_X86_64}) {
            String json = com.winlator.star.core.NewContainerDefaults.INSTANCE.load(context, arch);
            if (json == null) continue;
            try {
                JSONObject profile = new JSONObject(json);
                EnvVars env = new EnvVars(profile.optString("envVars", ""));
                if (env.has("VKD3D_SHADER_MODEL")) continue;
                env.put("VKD3D_SHADER_MODEL", "6_6");
                profile.put("envVars", env.toString());
                com.winlator.star.core.NewContainerDefaults.INSTANCE.save(context, arch, profile.toString());
                patched++;
            } catch (JSONException e) {
                Log.w("ContainerManager", "VKD3D_SHADER_MODEL migration: skipped unreadable defaults profile for " + arch, e);
            }
        }
        if (patched > 0) Log.i("ContainerManager", "Added VKD3D_SHADER_MODEL=6_6 to " + patched + " container(s)/profile(s)");

        prefs.edit().putBoolean("vkd3d_sm66_default_added", true).apply();
    }

    // One-shot: the old default VKD3D feature level 12_1 becomes Auto (core.Vkd3dFeatureLevel) in every
    // container, every shortcut's own dxwrapperConfig and the saved "New Container Defaults" profiles, so
    // an update covers existing setups the way a fresh install does. 12_1 made vkd3d-proton promise ROVs that
    // Turnip cannot compile (A Plague Tale: Requiem aborted after its intro). Any other level is left alone.
    // Keyed on "vkd3d_level_auto_migrated": a user who picks 12_1 again afterwards keeps it.
    private void migrateVkd3dLevelAuto() {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        if (prefs.getBoolean("vkd3d_level_auto_migrated", false)) return;

        int containersPatched = 0, shortcutsPatched = 0, profilesPatched = 0;
        for (Container container : snapshotContainers()) {
            try {
                String moved = com.winlator.star.core.Vkd3dFeatureLevel.migrateConfig(container.getDXWrapperConfig());
                if (moved != null) {
                    container.setDXWrapperConfig(moved);
                    container.saveData();
                    containersPatched++;
                }
                File desktopDir = container.getDesktopDir();
                File[] files = desktopDir.isDirectory() ? desktopDir.listFiles() : null;
                if (files == null) continue;
                for (File file : files) {
                    if (!file.isFile() || !file.getName().endsWith(".desktop")) continue;
                    try {
                        if (migrateShortcutVkd3dLevel(file)) shortcutsPatched++;
                    } catch (Exception e) {
                        Log.w("ContainerManager", "VKD3D level migration: skipped shortcut " + file.getName(), e);
                    }
                }
            } catch (Exception e) {
                Log.w("ContainerManager", "VKD3D level migration: skipped container " + container.id, e);
            }
        }
        for (String arch : new String[]{com.winlator.star.core.NewContainerDefaults.ARCH_ARM64EC,
                                        com.winlator.star.core.NewContainerDefaults.ARCH_X86_64}) {
            String json = com.winlator.star.core.NewContainerDefaults.INSTANCE.load(context, arch);
            if (json == null) continue;
            try {
                JSONObject profile = new JSONObject(json);
                String moved = com.winlator.star.core.Vkd3dFeatureLevel.migrateConfig(profile.optString("dxwrapperConfig", ""));
                if (moved == null) continue;
                profile.put("dxwrapperConfig", moved);
                com.winlator.star.core.NewContainerDefaults.INSTANCE.save(context, arch, profile.toString());
                profilesPatched++;
            } catch (JSONException e) {
                Log.w("ContainerManager", "VKD3D level migration: skipped unreadable defaults profile for " + arch, e);
            }
        }
        Log.i("ContainerManager", "VKD3D feature level 12_1 -> Auto: " + containersPatched + " container(s), "
                + shortcutsPatched + " shortcut(s), " + profilesPatched + " profile(s)");

        prefs.edit().putBoolean("vkd3d_level_auto_migrated", true).apply();
    }

    // A shortcut's own dxwrapperConfig line ([Extra Data]) with vkd3dLevel=12_1 rewritten to Auto, in place;
    // every other line is kept byte for byte. True when the file changed.
    private static boolean migrateShortcutVkd3dLevel(File file) {
        String text = FileUtils.readString(file);
        if (text == null || !text.contains("vkd3dLevel=" + com.winlator.star.core.Vkd3dFeatureLevel.OLD_DEFAULT)) return false;
        String[] lines = text.split("\n", -1);
        boolean changed = false;
        for (int i = 0; i < lines.length; i++) {
            if (!lines[i].startsWith("dxwrapperConfig=")) continue;
            String moved = com.winlator.star.core.Vkd3dFeatureLevel.migrateConfig(lines[i].substring("dxwrapperConfig=".length()));
            if (moved == null) continue;
            lines[i] = "dxwrapperConfig=" + moved;
            changed = true;
        }
        return changed && FileUtils.writeString(file, String.join("\n", lines));
    }

    // One-shot migration of the old GLOBAL gyro prefs onto every container. The gyro settings used to
    // live in SharedPreferences; they're per-container (and partly per-game) now, so without this a
    // user who had tuned them would silently get the defaults back. Runs at most once, keyed on
    // "gyro_migrated_to_container", and removes the old keys afterwards so it can't re-fire.
    // gyro_bias_* is deliberately NOT touched — the calibration bias is a property of this phone's
    // IMU and stays global (see GyroCalibrator).
    private void migrateGyroPrefsToContainers() {
        SharedPreferences prefs = PreferenceManager.getDefaultSharedPreferences(context);
        if (prefs.getBoolean("gyro_migrated_to_container", false)) return;

        boolean hasOldKeys = prefs.contains("gyro_enabled") || prefs.contains("gyro_target")
                || prefs.contains("gyro_activator") || prefs.contains("gyro_sensitivity")
                || prefs.contains("gyro_deadzone") || prefs.contains("gyro_smoothing")
                || prefs.contains("gyro_invert_x") || prefs.contains("gyro_invert_y");

        if (hasOldKeys) {
            boolean enabled = prefs.getBoolean("gyro_enabled", Container.GYRO_ENABLED_DEFAULT);
            int target = prefs.getInt("gyro_target", Container.GYRO_TARGET_DEFAULT);
            int activator = prefs.getInt("gyro_activator", Container.GYRO_ACTIVATOR_DEFAULT);
            float sensitivity = prefs.getFloat("gyro_sensitivity", Container.GYRO_SENSITIVITY_DEFAULT);
            float deadzone = prefs.getFloat("gyro_deadzone", Container.GYRO_DEADZONE_DEFAULT);
            float smoothing = prefs.getFloat("gyro_smoothing", Container.GYRO_SMOOTHING_DEFAULT);
            boolean invertX = prefs.getBoolean("gyro_invert_x", Container.GYRO_INVERT_X_DEFAULT);
            boolean invertY = prefs.getBoolean("gyro_invert_y", Container.GYRO_INVERT_Y_DEFAULT);

            for (Container container : snapshotContainers()) {
                container.setGyroEnabled(enabled);
                container.setGyroTarget(target);
                container.setGyroActivator(activator);
                container.setGyroSensitivity(sensitivity);
                container.setGyroDeadzone(deadzone);
                container.setGyroSmoothing(smoothing);
                container.setGyroInvertX(invertX);
                container.setGyroInvertY(invertY);
                container.saveData();
            }
            Log.i("ContainerManager", "Migrated global gyro settings onto " + containers.size() + " container(s)");
        }

        prefs.edit()
            .remove("gyro_enabled")
            .remove("gyro_target")
            .remove("gyro_activator")
            .remove("gyro_sensitivity")
            .remove("gyro_deadzone")
            .remove("gyro_smoothing")
            .remove("gyro_invert_x")
            .remove("gyro_invert_y")
            .putBoolean("gyro_migrated_to_container", true)
            .apply();
    }

    // Check if the ContainerManager is fully initialized
    public boolean isInitialized() {
        return isInitialized;
    }

    public ArrayList<Container> getContainers() {
        return containers;
    }

    // Re-scan the home dir so this instance's in-memory list picks up containers created (or removed)
    // by a *different* ContainerManager instance since construction. Each screen news up its own
    // manager, so a container created in the editor is otherwise invisible to a long-lived manager
    // (e.g. ShortcutsViewModel's) until that ViewModel is reconstructed. Cheap disk walk; call it
    // before reading getContainers() on a manager that outlives a create/delete elsewhere.
    public void reloadContainers() {
        loadContainers();
    }

    // Load containers from the home directory
    private void loadContainers() {
        // Build the new list off to the side, then swap it in under the lock, so a concurrent
        // reader never sees a half-filled list (and never iterates while we clear it).
        ArrayList<Container> fresh = new ArrayList<>();
        int maxId = 0;
        try {
            File[] files = homeDir.listFiles();
            if (files != null) {
                for (File file : files) {
                    if (file.isDirectory()) {
                        if (file.getName().startsWith(ImageFs.USER + "-")) {
                            // A directory like "xuser-" or "xuser-foo" (a stray mkdir, a half-made
                            // copy) must not take the whole app down at launch: skip it.
                            int id;
                            try { id = Integer.parseInt(file.getName().substring(ImageFs.USER.length() + 1)); }
                            catch (NumberFormatException e) {
                                Log.w("ContainerManager", "skipping malformed container dir " + file.getName());
                                continue;
                            }
                            if (!new File(file, ".container").isFile()) {
                                Log.w("ContainerManager", "skipping container dir without config " + file.getName());
                                continue;
                            }
                            Container container = new Container(id, this);

                            container.setRootDir(new File(homeDir, ImageFs.USER + "-" + container.id));
                            JSONObject data = new JSONObject(FileUtils.readString(container.getConfigFile()));
                            container.loadData(data);
                            fresh.add(container);
                            maxId = Math.max(maxId, container.id);
                        }
                    }
                }
            }
        } catch (JSONException | NullPointerException e) {
            Log.e("ContainerManager", "Error loading containers", e);
        }
        synchronized (containers) {
            containers.clear();
            containers.addAll(fresh);
            maxContainerId = maxId;
        }
    }


    public Context getContext() {
        return context;
    }


    public void activateContainer(Container container) {
        container.setRootDir(new File(homeDir, ImageFs.USER+"-"+container.id));
        File file = new File(homeDir, ImageFs.USER);
        file.delete();
        FileUtils.symlink("./"+ImageFs.USER+"-"+container.id, file.getPath());
    }

    public void createContainerAsync(final JSONObject data, ContentsManager contentsManager, Callback<Container> callback) {
        final Handler handler = new Handler();
        Executors.newSingleThreadExecutor().execute(() -> {
            final Container container = createContainer(data, contentsManager);
            handler.post(() -> callback.call(container));
        });
    }

    public void duplicateContainerAsync(Container container, Callback<Container> callback) {
        final Handler handler = new Handler();
        Executors.newSingleThreadExecutor().execute(() -> {
            final Container result = duplicateContainer(container);
            handler.post(() -> callback.call(result));
        });
    }

    public void removeContainerAsync(Container container, Runnable callback) {
        final Handler handler = new Handler();
        Executors.newSingleThreadExecutor().execute(() -> {
            removeContainer(container);
            handler.post(callback);
        });
    }

    private Container createContainer(JSONObject data, ContentsManager contentsManager) {
        try {
            int id = maxContainerId + 1;
            data.put("id", id);

            File containerDir = new File(homeDir, ImageFs.USER+"-"+id);
            if (containerDir.exists()) {
                // An orphan directory can be left behind for a deleted container id — e.g. a
                // shortcut import calls getDesktopDir().mkdirs() against a stale container, which
                // recreates xuser-<id>/. Such a dir has no ".container" config; clear it so
                // creation can proceed instead of silently failing on mkdirs() == false. A dir that
                // DOES have a config is a genuine id collision → bail. (issue #45)
                if (new File(containerDir, ".container").isFile()) return null;
                FileUtils.delete(containerDir);
            }
            if (!containerDir.mkdirs()) return null;

            Container container = new Container(id, this);
            container.setRootDir(containerDir);
            container.loadData(data);

            container.setWineVersion(data.getString("wineVersion"));

            if (!extractContainerPatternFile(container, container.getWineVersion(), contentsManager, containerDir, null)) {
                FileUtils.delete(containerDir);
                return null;
            }

            // "Run as administrator" toggle (default ON). Wine's wineboot leaves EnableLUA=1 for most
            // Wine versions (only some prefixPacks ship it off), which makes installers/tools that
            // query the elevation token refuse to run. When the toggle is ON we stamp EnableLUA=0 on
            // the freshly-extracted prefix so the container runs elevated (UAC off) regardless of the
            // Wine version's default; OFF leaves UAC on (EnableLUA=1). The container editor mirrors
            // this per-container in edit mode via the registry (system.reg = source of truth).
            boolean runAsAdmin = data.optBoolean("runAsAdmin", true);
            File systemRegFile = new File(containerDir, ".wine/system.reg");
            try (WineRegistryEditor registryEditor = new WineRegistryEditor(systemRegFile)) {
                registryEditor.setCreateKeyIfNotExist(true);
                registryEditor.setDwordValue("Software\\Microsoft\\Windows\\CurrentVersion\\Policies\\System", "EnableLUA", runAsAdmin ? 0 : 1);
            }

//            // Extract the selected graphics driver files
//            String driverVersion = container.getGraphicsDriverVersion();
//            if (!extractGraphicsDriverFiles(driverVersion, containerDir, null)) {
//                FileUtils.delete(containerDir);
//                return null;
//            }

            container.saveData();
            // Ids are reused: a record left by a deleted container with this id is not this one's.
            ComponentInstallRecords.reset(context, id);
            synchronized (containers) {
                maxContainerId++;
                containers.add(container);
            }
            return container;
        } catch (JSONException e) {
            e.printStackTrace();
        }
        return null;
    }


    private Container duplicateContainer(Container srcContainer) {
        int id = maxContainerId + 1;

        File srcDir = srcContainer.getRootDir();
        File dstDir = new File(homeDir, ImageFs.USER + "-" + id);
        if (!dstDir.mkdirs()) return null;

        // copyContainer PRESERVES symlinks (drive letters in .wine/dosdevices) and skips
        // individual unreadable files instead of aborting the whole duplicate. It returns
        // false only when the destination root itself couldn't be created.
        int[] skipped = new int[1];
        if (!FileUtils.copyContainer(srcDir, dstDir, srcDir.getAbsolutePath(), dstDir.getAbsolutePath(),
                file -> FileUtils.chmod(file, 0771), skipped)) {
            FileUtils.delete(dstDir);
            return null;
        }
        if (skipped[0] > 0)
            Log.w("ContainerManager", "Container duplicate skipped " + skipped[0] + " unreadable file(s)");

        Container dstContainer = new Container(id, this);
        dstContainer.setRootDir(dstDir);

        // Copy the FULL source config (40+ fields) so nothing is dropped — the old
        // field-by-field block silently lost graphicsDriverConfig, renderer*, frameGen*,
        // fpsLimiter*, fexcore*, reshade*, refreshRate, inputType, controllerMapping, etc.,
        // which left the duplicate misconfigured (empty driver id -> missing meta.json ->
        // crash on launch). Load the source's .container JSON, force the NEW id (mirrors
        // createContainer's data.put("id", id) before loadData), then override only the name.
        try {
            JSONObject data = new JSONObject(FileUtils.readString(srcContainer.getConfigFile()));
            data.put("id", id);
            dstContainer.loadData(data);
        } catch (JSONException e) {
            Log.e("ContainerManager", "Failed to copy container config during duplicate", e);
            FileUtils.delete(dstDir);
            return null;
        }
        dstContainer.setName(srcContainer.getName() + " (" + context.getString(R.string._copy) + ")");
        dstContainer.saveData();
        ComponentInstallRecords.copy(context, srcContainer.id, id);

        synchronized (containers) {
            maxContainerId++;
            containers.add(dstContainer);
        }
        return dstContainer;
    }


    private void removeContainer(Container container) {
        if (FileUtils.delete(container.getRootDir())) {
            synchronized (containers) { containers.remove(container); }
            ComponentInstallRecords.reset(context, container.id);
        }
    }

    /** Desktop .lnk names written by store clients we install on the game's behalf — not games. */
    private static final java.util.Set<String> VENDOR_CLIENT_LNK = new java.util.HashSet<>(Arrays.asList(
            "EA", "EA app", "EA Desktop", "EA app Updater", "App Recovery", "EA Error Reporter", "Origin",
            "Ubisoft Connect", "Uplay"));

    public ArrayList<Shortcut> loadShortcuts() {
        ArrayList<Shortcut> shortcuts = new ArrayList<>();
        // Android games written into a Wine container by the feature's first build move to their
        // own home once, before anything is listed (no-op after the first pass).
        try {
            com.winlator.star.androidgames.AndroidGames.migrateOnce(getAndroidGamesContainer(), snapshotContainers());
        } catch (Exception e) {
            Log.w("ContainerManager", "could not move Android games out of containers", e);
        }
        // The found records are parsed once for this load: the rungameid checks below ask foundIds and the
        // folder checks ask foundIdByDir, not SteamLibraryFound.record() (which re-parses the whole found JSON
        // on every call).
        java.util.Set<Integer> foundIds = new java.util.HashSet<>();
        java.util.Map<String, Integer> foundIdByDir = new java.util.HashMap<>();
        try {
            for (SteamLibraryFound.Game g : SteamLibraryFound.games(context)) {
                foundIds.add(g.getAppId());
                foundIdByDir.put(SteamLibraryFound.installDirKey(g.getInstallDir()), g.getAppId());
            }
        } catch (Exception e) {
        }
        // Windows Steam client shortcuts of found games, decided once every container is read (see below).
        ArrayList<ClientGameEntry> clientEntries = new ArrayList<>();
        for (Container container : snapshotContainers()) {
            File desktopDir = container.getDesktopDir();
            ArrayList<File> files = new ArrayList<>();
            if (desktopDir.exists())
                files.addAll(Arrays.asList(desktopDir.listFiles()));
            if (files != null) {
                for (File file : files) {
                    String fileName = file.getName();
                    if (fileName.endsWith(".lnk")) {
                        // Store-client installers (EA Desktop, Ubisoft Connect) drop their own desktop
                        // shortcuts via winemenubuilder; those are not games — never auto-import them.
                        String base = fileName.substring(0, fileName.length() - 4);
                        if (VENDOR_CLIENT_LNK.contains(base)) continue;
                        int clientFoundId = windowsSteamGameEntryAppId(container, file, foundIds, foundIdByDir);
                        if (clientFoundId > 0) {
                            clientEntries.add(new ClientGameEntry(container, file, clientFoundId));
                            continue;
                        }
                        addLnkEntry(container, file, shortcuts);
                    }
                    else if (fileName.endsWith(".desktop")) {
                        // winemenubuilder writes its own .desktop entries (no .lnk sibling here — the
                        // .lnk lives in C:/users/Public/Desktop) when a store client such as EA Desktop
                        // installs, and it rewrites them on every client start. Those are launchers,
                        // not games — keep them out of the Games grid.
                        if (isVendorClientDesktopEntry(file)) continue;
                        int clientFoundId = windowsSteamGameEntryAppId(container, file, foundIds, foundIdByDir);
                        if (clientFoundId > 0) {
                            clientEntries.add(new ClientGameEntry(container, file, clientFoundId));
                            continue;
                        }
                        Shortcut shortcut = loadShortcutOrNull(container, file);
                        if (shortcut != null) shortcuts.add(shortcut);
                    }
                }
            }
        }
        // A found game's Windows Steam client shortcut is a duplicate only when one of Bannerlator's own shortcuts
        // (Add to games, a store install) already shows that game: then it stays hidden. Otherwise it is that game's
        // only card on the Home / Library grids (Lab has no Downloads list), so it is listed.
        java.util.Set<Integer> ownSteamIds = new java.util.HashSet<>();
        for (Shortcut s : shortcuts) {
            String id = s.getExtra("steamAppId");
            if (id == null || id.trim().isEmpty()) continue;
            try {
                ownSteamIds.add(Integer.parseInt(id.trim()));
            } catch (NumberFormatException e) {
            }
        }
        for (ClientGameEntry entry : clientEntries) {
            if (ownSteamIds.contains(entry.appId)) continue;
            if (entry.file.getName().endsWith(".lnk")) {
                addLnkEntry(entry.container, entry.file, shortcuts);
            } else {
                Shortcut shortcut = loadShortcutOrNull(entry.container, entry.file);
                if (shortcut != null) shortcuts.add(shortcut);
            }
        }

        // The Linux runtime's own entries - the Steam client and the games it installs - live in
        // its settings container's desktop directory, not in any Wine container's.
        try {
            Container linux = getLinuxContainer();
            File[] linuxFiles = linux.getDesktopDir().listFiles();
            if (linuxFiles != null) {
                for (File file : linuxFiles) {
                    if (!file.getName().endsWith(".desktop")) continue;
                    Shortcut shortcut = loadShortcutOrNull(linux, file);
                    if (shortcut != null) shortcuts.add(shortcut);
                }
            }
        } catch (Exception e) {
            Log.w("ContainerManager", "could not list the Linux runtime's entries", e);
        }

        // Android games ("+" → Add Android game) live in their own container-free home.
        try {
            Container android = getAndroidGamesContainer();
            File[] androidFiles = android.getDesktopDir().listFiles();
            if (androidFiles != null) {
                for (File file : androidFiles) {
                    if (!file.getName().endsWith(".desktop")) continue;
                    Shortcut shortcut = loadShortcutOrNull(android, file);
                    if (shortcut != null) shortcuts.add(shortcut);
                }
            }
        } catch (Exception e) {
            Log.w("ContainerManager", "could not list the Android games", e);
        }

        // Mac games ("+" → Mac game): Machlator's library, listed from their own container-free home.
        try {
            if (com.winlator.star.macgames.MacGames.supported()) {
                Container mac = getMacGamesContainer();
                com.winlator.star.macgames.MacGames.sync(context, mac);
                File[] macFiles = mac.getDesktopDir().listFiles();
                if (macFiles != null) {
                    for (File file : macFiles) {
                        if (!file.getName().endsWith(".desktop")) continue;
                        Shortcut shortcut = loadShortcutOrNull(mac, file);
                        if (shortcut != null) shortcuts.add(shortcut);
                    }
                }
            }
        } catch (Throwable e) {
            Log.w("ContainerManager", "could not list the Mac games", e);
        }

        shortcuts.sort(Comparator.comparing(a -> a.name));
        return shortcuts;
    }

    /** A Windows Steam client shortcut ([file], in [container]'s desktop) of the found game [appId]. */
    private static final class ClientGameEntry {
        final Container container;
        final File file;
        final int appId;

        ClientGameEntry(Container container, File file, int appId) {
            this.container = container;
            this.file = file;
            this.appId = appId;
        }
    }

    /** A desktop .lnk becomes a shortcut through its .desktop sibling, written here when it is missing (an existing sibling is listed on its own). */
    private void addLnkEntry(Container container, File lnk, ArrayList<Shortcut> shortcuts) {
        String filePath = lnk.getPath();
        File desktopFile = new File(filePath.substring(0, filePath.lastIndexOf(".")) + ".desktop");
        if (desktopFile.exists()) return;
        MSLink.createDesktopFile(lnk, context);
        Shortcut shortcut = loadShortcutOrNull(container, desktopFile);
        if (shortcut != null) shortcuts.add(shortcut);
    }

    /**
     * Parses one .desktop entry, or returns null when it cannot be turned into a shortcut. One
     * unreadable or truncated file (permission denied, missing/empty `Exec=` line, half-written by an
     * external tool) used to throw out of the constructor and take the whole Games screen down at app
     * start; a bad entry is now skipped and logged so the remaining shortcuts still load.
     */
    private static Shortcut loadShortcutOrNull(Container container, File file) {
        try {
            return new Shortcut(container, file);
        }
        catch (RuntimeException e) {
            Log.w("ContainerManager", "Skipping unreadable shortcut " + file.getPath() + ": " + e);
            return null;
        }
    }

    /** Window classes of store-client executables whose winemenubuilder .desktop entries are not games. */
    private static final java.util.Set<String> VENDOR_CLIENT_WMCLASS = new java.util.HashSet<>(Arrays.asList(
            "ealauncher.exe", "eadesktop.exe", "eaapp.exe", "eabackgroundservice.exe", "eaapprecovery.exe",
            "eaerrorreporter.exe", "link2ea.exe", "origin.exe", "originwebhelperservice.exe",
            "upc.exe", "uplay.exe", "ubisoftconnect.exe", "ubisoftconnectinstaller.exe"));

    /** A Windows Steam client's game shortcut URL: `steam://rungameid/<id>`, case and stray whitespace tolerant. */
    private static final java.util.regex.Pattern STEAM_RUNGAMEID = java.util.regex.Pattern.compile(
            "steam\\s*:\\s*//\\s*rungameid\\s*/\\s*(\\d+)", java.util.regex.Pattern.CASE_INSENSITIVE);

    /** The appId of the first `steam://rungameid/<id>` in [text], or 0 when there is none. */
    private static int steamRungameIdOf(String text) {
        if (text == null) return 0;
        java.util.regex.Matcher m = STEAM_RUNGAMEID.matcher(text);
        if (!m.find()) return 0;
        try {
            return Integer.parseInt(m.group(1));
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    /**
     * True when [path] carries a `steamapps/common/` pair: backslashes are normalized and runs of separators
     * collapsed first, so a raw Windows path, a doubled (escaped) Exec line and a host path all match.
     */
    private static boolean hasSteamappsCommon(String path) {
        return path != null && path.replace('\\', '/').replaceAll("/{2,}", "/")
                .toLowerCase(java.util.Locale.ROOT).contains("steamapps/common/");
    }

    /**
     * The appId of the found game when [desktopOrLnk] is a Windows Steam client's desktop shortcut to a game that
     * Downloads lists as a found install, else 0. loadShortcuts hides such an entry only while one of Bannerlator's own
     * shortcuts shows the same game. It counts only when a current SteamLibraryFound record names its game folder (or
     * its `steam://rungameid` id): an untagged Add-EXE shortcut made before storeSource tagging, and a game in a library
     * that is not configured, therefore give 0 — unless that folder is listed too. Anything whose target cannot be
     * resolved gives 0. Steam's own client shortcut does not run from `steamapps/common` and gives 0.
     * [foundIds] / [foundIdByDir] are the once-per-load appIds and folders (keyed by SteamLibraryFound.installDirKey)
     * of SteamLibraryFound's records, so the checks don't re-parse the whole found JSON for every entry.
     */
    private int windowsSteamGameEntryAppId(Container container, File desktopOrLnk, java.util.Set<Integer> foundIds,
                                           java.util.Map<String, Integer> foundIdByDir) {
        String name = desktopOrLnk.getName();
        if (name.endsWith(".lnk")) {
            try {
                String target = MSLink.parseFilePath(desktopOrLnk);
                if (target == null || target.isEmpty()) return 0;
                // A client shortcut may point at the game's steam:// URL rather than at its exe.
                int rungameId = steamRungameIdOf(target);
                if (rungameId > 0) return foundIds.contains(rungameId) ? rungameId : 0;
                String lower = target.toLowerCase(java.util.Locale.ROOT);
                if (!lower.contains("steamapps\\common\\") && !lower.contains("steamapps/common/")) return 0;
                File host = target.startsWith("/") ? new File(target) : WinePath.INSTANCE.resolveAndroidPath(container, target);
                if (host == null) return 0;
                String installDir = SteamInstallPaths.installDirOf(host.getAbsolutePath());
                if (installDir == null) return 0;
                return foundIdByDir.getOrDefault(SteamLibraryFound.installDirKey(new File(installDir).getAbsolutePath()), 0);
            } catch (Exception e) {
                return 0;
            }
        }
        try {
            String text = FileUtils.readString(desktopOrLnk);
            if (text == null) return 0;
            // The app's own shortcuts carry their store, which isVendorClientDesktopEntry also tests: they are never
            // the client's copy.
            if (text.contains("storeSource=") || text.contains("steamAppId=")) return 0;
            // A Windows Steam client's game shortcut is a .url (or a .desktop) whose URL is steam://rungameid/<id>.
            // Resolve the id against the found records; a real client .url may reach this method even though
            // loadShortcuts only lists .lnk/.desktop entries.
            int rungameId = steamRungameIdOf(text);
            if (name.endsWith(".url")) return rungameId > 0 && foundIds.contains(rungameId) ? rungameId : 0;
            if (rungameId > 0) return foundIds.contains(rungameId) ? rungameId : 0;
            for (String line : text.split("\n")) {
                String l = line.trim();
                if (!l.startsWith("Exec=")) continue;
                String exec = l.substring("Exec=".length());
                // winemenubuilder prefixes the Windows path with its Wine command; keep only the path (and its args).
                int wine = exec.lastIndexOf("wine ");
                if (wine >= 0) exec = exec.substring(wine + "wine ".length());
                exec = exec.trim();
                // A raw path keeps single backslashes that StringUtils.unescape would eat, while an escaped line
                // doubles them: check both forms (doubled separators too) and resolve the one that matched.
                String path;
                String unescaped = StringUtils.unescape(exec).trim();
                if (hasSteamappsCommon(unescaped)) path = unescaped;
                else if (hasSteamappsCommon(exec)) path = exec;
                else continue;
                File host = path.startsWith("/") ? new File(path) : WinePath.INSTANCE.resolveAndroidPath(container, path);
                if (host == null) continue;
                String installDir = SteamInstallPaths.installDirOf(host.getAbsolutePath());
                if (installDir == null) continue;
                int id = foundIdByDir.getOrDefault(SteamLibraryFound.installDirKey(new File(installDir).getAbsolutePath()), 0);
                if (id > 0) return id;
            }
        } catch (Exception e) {
            return 0;
        }
        return 0;
    }

    /**
     * True for a Desktop .desktop entry that a store client (EA Desktop / Origin / Ubisoft Connect) dropped
     * through winemenubuilder rather than one Bannerlator wrote for a game: matched by the vendor launcher
     * name, by the window class winemenubuilder records, or by an Exec that just re-opens the vendor .lnk.
     */
    static boolean isVendorClientDesktopEntry(File desktopFile) {
        String name = desktopFile.getName();
        String base = name.substring(0, name.length() - ".desktop".length());
        if (VENDOR_CLIENT_LNK.contains(base)) return true;
        String text;
        try {
            text = FileUtils.readString(desktopFile);
        } catch (Exception e) {
            return false;
        }
        if (text == null) return false;
        if (text.contains("storeSource=") || text.contains("steamAppId=")) return false; // ours
        for (String line : text.split("\n")) {
            String l = line.trim();
            if (l.startsWith("StartupWMClass=")) {
                if (VENDOR_CLIENT_WMCLASS.contains(l.substring("StartupWMClass=".length()).trim().toLowerCase(java.util.Locale.ROOT))) return true;
            } else if (l.startsWith("Exec=")) {
                // .desktop Exec lines escape each backslash ("C:\\\\users\\\\Public\\\\Desktop\\\\EA.lnk"); collapse runs first.
                String exec = l.toLowerCase(java.util.Locale.ROOT).replaceAll("\\\\+", "\\\\");
                if (exec.contains("public\\desktop\\ea") || exec.contains("\\electronic arts\\") || exec.contains("\\ea desktop\\")
                        || exec.contains("\\origin\\origin.exe") || exec.contains("\\ubisoft game launcher\\")) return true;
            } else if (l.startsWith("Path=")) {
                String path = l.toLowerCase(java.util.Locale.ROOT);
                if (path.contains("/electronic arts/ea desktop/") || path.contains("/origin/")
                        || path.contains("/ubisoft game launcher/")) return true;
            }
        }
        return false;
    }

    public int getNextContainerId() {
        return maxContainerId + 1;
    }

    public Container getContainerById(int id) {
        if (com.winlator.star.linux.LinuxSettings.isLinuxContainer(id)) return getLinuxContainer();
        if (com.winlator.star.androidgames.AndroidGames.isHome(id)) return getAndroidGamesContainer();
        if (com.winlator.star.macgames.MacGames.isHome(id)) return getMacGamesContainer();
        for (Container container : snapshotContainers()) if (container.id == id) return container;
        return null;
    }

    private Container linuxContainer;

    /**
     * The Linux runtime's settings container: global, container-free, never in
     * {@link #getContainers()} - it is not a Wine container and no container screen should offer to
     * copy, back up or delete it. Handed out by id like any other so the launch path, the editors
     * and the Games tab work on it unchanged. See {@link com.winlator.star.linux.LinuxSettings}.
     */
    public synchronized Container getLinuxContainer() {
        if (linuxContainer == null) {
            linuxContainer = com.winlator.star.linux.LinuxSettings.container(context, this);
        }
        return linuxContainer;
    }

    private Container androidGamesContainer;

    /**
     * Where Android games live: container-free, never in {@link #getContainers()}. See
     * {@link com.winlator.star.androidgames.AndroidGames#homeContainer}.
     */
    public synchronized Container getAndroidGamesContainer() {
        if (androidGamesContainer == null) {
            androidGamesContainer = com.winlator.star.androidgames.AndroidGames.homeContainer(context, this);
        }
        return androidGamesContainer;
    }

    private Container macGamesContainer;

    /**
     * Where Mac games are listed: container-free, never in {@link #getContainers()}. See
     * {@link com.winlator.star.macgames.MacGames#homeContainer}.
     */
    public synchronized Container getMacGamesContainer() {
        if (macGamesContainer == null) {
            macGamesContainer = com.winlator.star.macgames.MacGames.homeContainer(context, this);
        }
        return macGamesContainer;
    }

    private void extractCommonDlls(WineInfo wineInfo, String srcName, String dstName, File containerDir, OnExtractFileListener onExtractFileListener) throws JSONException {
        copyLayerDlls(new File(wineInfo.path), wineInfo.isArm64EC(), srcName, dstName, containerDir, false, onExtractFileListener);
    }

    /**
     * Copy the PE files of one arch dir of a Wine/Proton layer ({@code <layer>/lib/wine/<srcName>/})
     * into the prefix ({@code .wine/drive_c/windows/<dstName>/}).
     *
     * <p>{@code overwriteBuiltins=false} is the creation rule (extractCommonDlls): a destination that
     * already exists is left alone. {@code true} is the in-place layer-update rule: a destination is
     * overwritten only when it is absent or still carries Wine's builtin DOS-stub signature
     * ({@link #isWineBuiltinPe}) — the same test setupapi's fake-DLL install uses — so native
     * overrides the layer never owned (DXVK/VKD3D/d7vk d3d*.dll + dxgi.dll, wowbox64/FEXCore DLLs,
     * game-installed files) are never clobbered. Returns the number of files written.
     */
    static int copyLayerDlls(File layerDir, boolean arm64ec, String srcName, String dstName, File containerDir, boolean overwriteBuiltins, OnExtractFileListener onExtractFileListener) {
        File srcDir = new File(layerDir, "lib/wine/" + srcName);

        File[] srcfiles = srcDir.listFiles(file -> file.isFile());
        if (srcfiles == null) return 0;

        int written = 0;
        for (File file : srcfiles) {
            String dllName = file.getName();
            if (dllName.equals("iexplore.exe") && arm64ec && srcName.equals("aarch64-windows"))
                file = new File(layerDir, "lib/wine/i386-windows/iexplore.exe");
            if (dllName.equals("tabtip.exe") || dllName.equals("icu.dll"))
                continue;
            File dstFile = new File(containerDir, ".wine/drive_c/windows/" + dstName + "/" + dllName);
            if (dstFile.exists()) {
                if (!overwriteBuiltins || !isWineBuiltinPe(dstFile)) continue;
            }
            if (onExtractFileListener != null ) {
                dstFile = onExtractFileListener.onExtractFile(dstFile, 0);
                if (dstFile == null) continue;
            }
            if (FileUtils.copy(file, dstFile)) written++;
        }
        return written;
    }

    /**
     * Layer-update refresh of system32 + syswow64 from {@code layerDir} (see {@link #copyLayerDlls}
     * with {@code overwriteBuiltins=true}). Mirrors the arch split of extractContainerPatternFile:
     * arm64ec layers feed system32 from {@code aarch64-windows}, everything else from
     * {@code x86_64-windows}; syswow64 always comes from {@code i386-windows}.
     */
    public static int refreshCommonDlls(File layerDir, boolean arm64ec, File containerDir) {
        int written = copyLayerDlls(layerDir, arm64ec, arm64ec ? "aarch64-windows" : "x86_64-windows", "system32", containerDir, true, null);
        written += copyLayerDlls(layerDir, arm64ec, "i386-windows", "syswow64", containerDir, true, null);
        return written;
    }

    /**
     * True when {@code file} is a PE whose DOS stub carries winebuild's marker ("Wine builtin DLL" /
     * "Wine placeholder DLL"), i.e. a copy the layer itself produced rather than a native
     * replacement. The marker sits right after the DOS header, so the first 256 bytes suffice.
     */
    public static boolean isWineBuiltinPe(File file) {
        byte[] head = new byte[256];
        int n;
        try (java.io.FileInputStream in = new java.io.FileInputStream(file)) {
            n = in.read(head);
        } catch (java.io.IOException e) {
            return false;
        }
        if (n < 64 || head[0] != 'M' || head[1] != 'Z') return false;
        String stub = new String(head, 0, n, java.nio.charset.StandardCharsets.ISO_8859_1);
        return stub.contains("Wine builtin DLL") || stub.contains("Wine placeholder DLL");
    }

    public boolean extractContainerPatternFile(Container container, String wineVersion, ContentsManager contentsManager, File containerDir, OnExtractFileListener onExtractFileListener) {
        WineInfo wineInfo = WineInfo.fromIdentifier(context, contentsManager, wineVersion);
        String containerPattern = wineVersion + "_container_pattern.tzst";
        boolean result = TarCompressorUtils.extract(TarCompressorUtils.Type.ZSTD, context, containerPattern, containerDir, onExtractFileListener);

        if (!result) {
            File containerPatternFile = new File(wineInfo.path + "/prefixPack.txz");
            result = TarCompressorUtils.extract(TarCompressorUtils.Type.XZ, containerPatternFile, containerDir);
        }

        if (result) {
            try {
                if (wineInfo.isArm64EC())
                    extractCommonDlls(wineInfo, "aarch64-windows", "system32", containerDir, onExtractFileListener); // arm64ec only
                else
                    extractCommonDlls(wineInfo, "x86_64-windows", "system32", containerDir, onExtractFileListener);

                extractCommonDlls(wineInfo, "i386-windows", "syswow64", containerDir, onExtractFileListener);
            }
            catch (JSONException e) {
                return false;
            }
        }
   
        return result;
    }

    public Container getContainerForShortcut(Shortcut shortcut) {
        // Search for the container by its ID
        for (Container container : snapshotContainers()) {
            if (container.id == shortcut.getContainerId()) {
                return container;
            }
        }
        return null;  // Return null if no matching container is found
    }

        public void importContainer(File importDir, Runnable callback) {
        importContainerResult(importDir, ok -> { if (ok && callback != null) callback.run(); });
    }

    /** Like {@link #importContainer(File, Runnable)}, but always answers once, on the main thread: true when the container was imported. */
    public void importContainerResult(File importDir, java.util.function.Consumer<Boolean> onResult) {
        Executors.newSingleThreadExecutor().execute(() -> {
            boolean ok = false;
            try {
                if (!importDir.exists() || !importDir.isDirectory()) {
                    Log.e("ContainerManager", "Invalid container directory for import: " + importDir.getPath());
                    return;
                }

                // Get the next container ID and set the new container name
                int newContainerId = getNextContainerId();
                String newContainerName = ImageFs.USER + "-" + newContainerId;
                File newContainerDir = new File(homeDir, newContainerName);

                if (newContainerDir.exists()) {
                    Log.e("ContainerManager", "Container directory already exists: " + newContainerDir.getPath());
                    return;
                }

                if (!newContainerDir.mkdirs()) {
                    Log.e("ContainerManager", "Failed to create directory: " + newContainerDir.getPath());
                    return;
                }

                // Copy the files from the import directory to the new container directory
                if (!FileUtils.copy(importDir, newContainerDir, file -> FileUtils.chmod(file, 0771))) {
                    FileUtils.delete(newContainerDir);
                    Log.e("ContainerManager", "Failed to copy container files to: " + newContainerDir.getPath());
                    return;
                }

                // Create the new container object and save its data
                Container newContainer = new Container(newContainerId, this);
                newContainer.setRootDir(newContainerDir);
                newContainer.setName(importDir.getName());
                newContainer.saveData();
                synchronized (containers) {
                    containers.add(newContainer);
                    maxContainerId++;
                }

                Log.d("ContainerManager", "Container imported successfully to: " + newContainerDir.getPath());
                ok = true;
            } catch (Exception e) {
                Log.e("ContainerManager", "Failed to import container from: " + importDir.getPath(), e);
            } finally {
                final boolean result = ok;
                runOnUiThread(() -> onResult.accept(result));
            }
        });
    }

    public void exportContainer(Container container, Runnable callback) {
        exportContainerResult(container, dir -> { if (callback != null) callback.run(); });
    }

    /**
     * Copies [container] to Downloads/Winlator/Backups/Containers/<its folder name> and answers once, on the main
     * thread, with the folder written, or null when nothing was copied (no export folder, a backup with that name
     * already there, or the copy failed).
     */
    public void exportContainerResult(Container container, java.util.function.Consumer<File> onResult) {
        Executors.newSingleThreadExecutor().execute(() -> {
            File written = null;
            try {
                File exportDir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "Winlator/Backups/Containers");
                File containerDir = container.getRootDir();
                File destinationDir = new File(exportDir, containerDir.getName());
                if (!exportDir.exists() && !exportDir.mkdirs()) {
                    Log.e("ContainerManager", "Failed to create export directory: " + exportDir.getPath());
                } else if (destinationDir.exists()) {
                    Log.e("ContainerManager", "Export directory already exists: " + destinationDir.getPath());
                } else if (!destinationDir.mkdirs()) {
                    Log.e("ContainerManager", "Failed to create directory: " + destinationDir.getPath());
                } else if (FileUtils.copyContainer(containerDir, destinationDir,
                        containerDir.getAbsolutePath(), destinationDir.getAbsolutePath(),
                        file -> FileUtils.chmod(file, 0771))) {
                    // copyContainer skips unreadable/locked files and keeps symlinks; it fails only when the
                    // destination root can't be written.
                    written = destinationDir;
                    Log.d("ContainerManager", "Container exported successfully to: " + destinationDir.getPath());
                } else {
                    Log.e("ContainerManager", "Failed to export container files to: " + destinationDir.getPath());
                    FileUtils.delete(destinationDir);
                }
            } catch (Exception e) {
                Log.e("ContainerManager", "Failed to export container: " + container.getName(), e);
            } finally {
                final File result = written;
                runOnUiThread(() -> onResult.accept(result));
            }
        });
    }

    // Utility method to run on UI thread
    private void runOnUiThread(Runnable action) {
        new Handler(Looper.getMainLooper()).post(action);
    }



}


