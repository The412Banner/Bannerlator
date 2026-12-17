package com.winlator.star.core;

import com.winlator.star.container.Container;
import com.winlator.star.container.Shortcut;

/**
 * "Direct controller": the one switch for Direct XInput (core.BannerinXInput) and Direct DInput
 * (core.BannerinDInput). On (the default), games read the controller straight from Bannerlator
 * whichever API they use; off, both go through Wine. Both DLL sets go in every launch, so the in-game
 * menu flips both at once while the game runs.
 *
 * <p>Per container ({@link Container#isDirectController()}) and per game (the shortcut extra
 * {@value #EXTRA}, "1"/"0", empty = the container's). A game from before this switch keeps an explicit
 * choice it had for Direct XInput or Direct DInput ("0" in either = off, else "1" in either = on).
 * BANNERIN_XINPUT / BANNERIN_DINPUT in the env vars still decide their API (BannerinXInput.effective,
 * BannerinDInput.effective).
 *
 * <p>DirectInput visibility follows it: with our DirectInput DLLs in place the pads stay visible to
 * DirectInput and the device lists stay Wine's (as DroidDeck does): Wine lists them as XInput HID
 * devices (&amp;IG_), as Windows does, so a game that supports both APIs skips them itself.
 * {@value #ENV_AUTOHIDE}=1 in the env vars brings back the old rule (left out of the lists once the
 * game has any XInput DLL loaded, which hid the pad from games that load XInput but read DirectInput).
 * {@value #ENV_VISIBLE}=1/0 forces it visible / hidden instead.
 */
public final class DirectController {
    public static final String EXTRA = "directController";
    /** Guest env for the BANNERIN-DInput DLLs' old hide rule; set only when the user asks for it. */
    public static final String ENV_AUTOHIDE = "BANNERIN_DINPUT_AUTOHIDE";
    /** 1 = DirectInput always sees the controller, 0 = never (no auto visibility). */
    public static final String ENV_VISIBLE = "BANNERIN_DINPUT_VISIBLE";

    private DirectController() {}

    /** "1" / "0" for a stored value we understand, else null. */
    static String normalize(String value) {
        if (value == null) return null;
        String v = value.trim();
        return v.equals("1") || v.equals("0") ? v : null;
    }

    /**
     * The game's own choice from its extras: the new one, else the old per-API ones ("0" in either
     * wins, as the game had turned something off), else null (= the container's).
     */
    public static String gameChoice(String own, String oldXInput, String oldDInput) {
        String v = normalize(own);
        if (v != null) return v;
        String x = normalize(oldXInput), d = normalize(oldDInput);
        if ("0".equals(x) || "0".equals(d)) return "0";
        if ("1".equals(x) || "1".equals(d)) return "1";
        return null;
    }

    public static String gameChoice(Shortcut shortcut) {
        if (shortcut == null) return null;
        return gameChoice(shortcut.getExtra(EXTRA), shortcut.getExtra(BannerinXInput.EXTRA_KEY), shortcut.getExtra(BannerinDInput.EXTRA_KEY));
    }

    public static boolean forContainer(Container container) {
        return container == null || container.isDirectController();
    }

    /** On or off for a game (without the per-API env vars). */
    public static boolean forGame(Container container, Shortcut shortcut) {
        String own = gameChoice(shortcut);
        return own != null ? own.equals("1") : forContainer(container);
    }

    /** Writes the game's own value ("1"/"0", null = follow the container) and drops the old per-API ones. */
    public static void writeTo(Shortcut shortcut, String value) {
        shortcut.putExtra(EXTRA, normalize(value));
        shortcut.putExtra(BannerinXInput.EXTRA_KEY, null);
        shortcut.putExtra(BannerinDInput.EXTRA_KEY, null);
        shortcut.putExtra(BannerinXInput.EXTRA_SWITCHING, null);
    }

    /** {@value #ENV_VISIBLE} from the game's env vars, else the container's: TRUE / FALSE, or null. */
    public static Boolean visibleOverride(Container container, Shortcut shortcut) {
        Boolean v = envBool(shortcut != null ? shortcut.getExtra("envVars") : null);
        if (v == null && container != null) v = envBool(container.getEnvVars());
        return v;
    }

    private static Boolean envBool(String raw) {
        if (raw == null || raw.isEmpty()) return null;
        try {
            com.winlator.star.core.EnvVars e = new com.winlator.star.core.EnvVars(raw);
            if (!e.has(ENV_VISIBLE)) return null;
            String v = e.get(ENV_VISIBLE).trim();
            if (v.equals("1")) return Boolean.TRUE;
            if (v.equals("0")) return Boolean.FALSE;
        } catch (Throwable ignored) {
        }
        return null;
    }

    /** True when the game's or the container's env vars ask for {@value #ENV_AUTOHIDE}=1 (off by default). */
    public static boolean autoHideRequested(Container container, Shortcut shortcut) {
        String v = envValue(shortcut != null ? shortcut.getExtra("envVars") : null, ENV_AUTOHIDE);
        if (v == null && container != null) v = envValue(container.getEnvVars(), ENV_AUTOHIDE);
        return "1".equals(v);
    }

    private static String envValue(String raw, String name) {
        if (raw == null || raw.isEmpty()) return null;
        try {
            com.winlator.star.core.EnvVars e = new com.winlator.star.core.EnvVars(raw);
            return e.has(name) ? e.get(name).trim() : null;
        } catch (Throwable ignored) {
            return null;
        }
    }
}
