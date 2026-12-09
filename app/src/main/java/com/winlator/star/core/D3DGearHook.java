package com.winlator.star.core;

import java.io.File;
import java.util.List;
import java.util.Locale;

/**
 * D3DGear's capture DLL ({@code d3dgear64.dll}) left beside a game's EXE (The Crew 2 ships it). The game
 * loads it from its folder and it hooks the D3D/DXGI swapchain; under Wine that hook makes the game crash
 * or stop drawing as soon as it creates its window (Bannerlator: the game's crash handler fires at the same
 * second D3DGear logs "D3D10 game is detected"). Turning the DLL off ({@code d3dgear64=d}) lets the game run;
 * it only loses D3DGear's own recording. Same rule as DroidDeck's d3dgear_hook (Droid-Deck/DroidDeck #1627).
 */
public final class D3DGearHook {
    public static final String DLL = "d3dgear64";
    public static final String OFF = "d";

    private D3DGearHook() {}

    /** The d3dgear64.dll in one of these folders (name matched case-insensitively), or null. */
    public static File find(List<File> dirs) {
        if (dirs == null) return null;
        for (File dir : dirs) {
            File[] files = dir != null ? dir.listFiles() : null;
            if (files == null) continue;
            for (File f : files) {
                if (f.isFile() && f.getName().toLowerCase(Locale.ROOT).equals(DLL + ".dll")) return f;
            }
        }
        return null;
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
