package com.winlator.star.core;

import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * VKD3D-Proton's D3D12 feature level (VKD3D_FEATURE_LEVEL, dxwrapperConfig key {@code vkd3dLevel}).
 *
 * <p>{@link #AUTO} leaves the variable unset, so vkd3d-proton reports the level the Vulkan driver really
 * supports, as DroidDeck does (docs/development/game-environment.md there). A forced level promises the
 * game every feature of that level: for 12_1 and above vkd3d-proton sets ROVsSupported in its override
 * path (libs/vkd3d/device.c, d3d12_device_caps_override) even when the driver has no fragment shader
 * interlock, and Turnip on Adreno has none. A game that then draws with rasterizer-ordered views hands the
 * driver shaders it cannot compile and the process aborts (A Plague Tale: Requiem on the Odin 3 Portal,
 * 2026-12-09: ir3 dumped a fragment shader with pixel_interlock_ordered, then abort). The old default
 * 12_1 moves to Auto once on update (ContainerManager.migrateVkd3dLevelAuto). Games that need a higher
 * level get it per game ({@link #forGame}), the same list as DroidDeck's droiddeck-game-env.
 */
public final class Vkd3dFeatureLevel {
    public static final String AUTO = "Auto";
    /** The default before Auto; moved to Auto once on update. */
    public static final String OLD_DEFAULT = "12_1";
    /** Picker entries; the first is what the pickers show for an unknown or empty value. */
    public static final String[] CHOICES = {AUTO, "12_0", "12_1", "12_2", "11_1", "11_0", "10_1", "10_0", "9_3", "9_2", "9_1"};
    /** Container.DEFAULT_ENV_VARS' VKD3D_SHADER_MODEL; a per-game shader model replaces only this one. */
    public static final String DEFAULT_SHADER_MODEL = "6_6";

    private static final Pattern OLD_DEFAULT_ENTRY = Pattern.compile("(^|,)vkd3dLevel=" + Pattern.quote(OLD_DEFAULT) + "(?=,|$)");

    private Vkd3dFeatureLevel() {}

    /** True when {@code level} means "let the driver decide": empty, null or Auto (any case). */
    public static boolean isAuto(String level) {
        return level == null || level.trim().isEmpty() || AUTO.equalsIgnoreCase(level.trim());
    }

    /** {@code config} ("k=v,k=v") with {@code vkd3dLevel=12_1} replaced by Auto, or null when it has no such entry. */
    public static String migrateConfig(String config) {
        if (config == null || config.isEmpty()) return null;
        Matcher m = OLD_DEFAULT_ENTRY.matcher(config);
        if (!m.find()) return null;
        return m.replaceAll("$1vkd3dLevel=" + AUTO);
    }

    /** True when a shortcut's {@code VKD3D_SHADER_MODEL} may be replaced by a game's own: unset or the container default. */
    public static boolean shaderModelIsDefault(String shaderModel) {
        return shaderModel == null || shaderModel.trim().isEmpty() || DEFAULT_SHADER_MODEL.equals(shaderModel.trim());
    }

    /** A game that needs a level above the one the driver reports. */
    public static final class GameLevel {
        public final String level;
        /** Null when the game keeps the container's shader model. */
        public final String shaderModel;
        public final String note;

        GameLevel(String level, String shaderModel, String note) {
            this.level = level;
            this.shaderModel = shaderModel;
            this.note = note;
        }
    }

    /**
     * The level a game needs, or null. {@code exePath} is a Windows or Android path or a bare name (launch
     * arguments after ".exe" are ignored); {@code steamAppId} may be empty. Same games as DroidDeck's
     * droiddeck-game-env (ff7_rebirth_feature_level, hades2_feature_level, kcd2_feature_level).
     */
    public static GameLevel forGame(String exePath, String steamAppId) {
        String app = steamAppId == null ? "" : steamAppId.trim();
        if ("1771300".equals(app)) {
            return new GameLevel("12_2", "6_9", "Kingdom Come: Deliverance II (its startup check fails at the detected level, and 12_0 alone stalls on the splash screen)");
        }
        String stem = exeStem(exePath);
        if (stem == null) return null;
        if (stem.equals("ff7rebirth") || stem.equals("ff7rebirth_")) {
            return new GameLevel("12_2", null, "Final Fantasy VII Rebirth (the detected level fails its DX12 check)");
        }
        if (stem.equals("hades2")) {
            return new GameLevel("12_2", null, "Hades II (it finds no D3D12 adapter at the detected level on Adreno)");
        }
        return null;
    }

    /** Lowercased exe file name without ".exe", or null when the path names no exe. */
    static String exeStem(String exePath) {
        if (exePath == null) return null;
        String p = exePath.trim().replace('"', ' ').trim().replace('\\', '/').toLowerCase(Locale.ROOT);
        int e = p.indexOf(".exe");
        if (e < 0) return null;
        String full = p.substring(0, e);
        return full.substring(full.lastIndexOf('/') + 1);
    }
}
