package com.winlator.star.core;

import java.util.Locale;

/**
 * The Crew 2 ships D3DGear's capture DLL ({@code d3dgear64.dll}) in its folder and loads it at runtime. Its
 * D3D/DXGI swapchain hook crashes the game under Wine as soon as it creates its window (the game's crash
 * handler fires at the same second D3DGear logs "D3D10 game is detected"). Turning the DLL off
 * ({@code d3dgear64=d}) lets the game run; it only loses D3DGear's own recording. Applied to The Crew 2
 * only (its EXE or its BattlEye launcher), by the user's choice; DroidDeck has the same fix (#1627).
 */
public final class D3DGearHook {
    public static final String DLL = "d3dgear64";
    public static final String OFF = "d";
    private static final String[] THE_CREW_2_EXES = {"thecrew2.exe", "thecrew2_be.exe"};

    private D3DGearHook() {}

    /** True when the shortcut's EXE is The Crew 2's: a Windows or Android path or a bare name; launch
     *  arguments after ".exe" and surrounding quotes are ignored (like shortcutExeBasename). */
    public static boolean appliesTo(String exePath) {
        if (exePath == null) return false;
        String p = exePath.trim().replace('"', ' ').trim().replace('\\', '/').toLowerCase(Locale.ROOT);
        int e = p.indexOf(".exe");
        if (e < 0) return false;
        String full = p.substring(0, e + 4);
        String name = full.substring(full.lastIndexOf('/') + 1);
        for (String exe : THE_CREW_2_EXES) if (exe.equals(name)) return true;
        return false;
    }

    /** WINEDLLOVERRIDES after turning the hook off: {@code d3dgear64=d} appended, unless the user's own
     *  entry already names d3dgear64 (theirs is kept, {@code kept} true). */
    public static Overrides overrides(String existing) {
        String e = existing == null ? "" : existing.trim();
        if (GameXInputDlls.named(e).containsKey(DLL)) return new Overrides(e, true);
        StringBuilder v = new StringBuilder(e);
        if (v.length() > 0 && v.charAt(v.length() - 1) != ';') v.append(';');
        v.append(DLL).append('=').append(OFF);
        return new Overrides(v.toString(), false);
    }

    public static final class Overrides {
        public final String value;
        public final boolean kept;

        Overrides(String value, boolean kept) {
            this.value = value;
            this.kept = kept;
        }
    }
}
