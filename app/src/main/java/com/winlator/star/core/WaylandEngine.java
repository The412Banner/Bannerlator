package com.winlator.star.core;

import android.util.Log;

import com.winlator.star.wayland.WaylandEngineNative;

/**
 * Which Wayland compositor + adapter pair a launch uses ("Wayland engine": Classic = the C compositor
 * libbannerwayland.so with the Mesa adapter, Rust = libbannerwayland_rs.so with libvulkan_banner_rs.so).
 * The Classic library is always loaded first (WaylandCompositor's static block); the Rust one is loaded
 * on the first Rust launch and re-binds WaylandCompositor's natives (RegisterNatives), so the choice can
 * change from game to game in one app process. Call {@link #select} before the session's first
 * WaylandCompositor native call.
 */
public final class WaylandEngine {
    private WaylandEngine() {}

    private static final String TAG = "WaylandEngine";
    private static boolean rustLoaded;
    private static volatile boolean rustActive;

    /** True on an Adreno GPU (kgsl node or an Adreno model). Informational: the Rust pair runs on every GPU. */
    public static boolean supportedGpu() {
        try {
            return new java.io.File("/sys/class/kgsl/kgsl-3d0").exists()
                    || com.winlator.star.deviceinfo.GpuInfo.Companion.detect().getModel() > 0;
        } catch (Throwable t) {
            return false;
        }
    }

    /** LSFG Native test switches the Rust compositor also reads from the app process environment. Unlike
     *  BANNER_WLRS_*, these are cleared when this session's env does not set them, so a previous game's
     *  value does not carry over. */
    private static final String[] RUST_LSFG_SWITCHES = {
        "BANNER_LSFG_MODEL", "BANNER_LSFG4_FP16", "BANNER_LSFG4_FP16_ONLY", "BANNER_LSFG4_SECONDARY",
        "BANNER_LSFG4_REFINED", "BANNER_LSFG31_FP16", "BANNER_LSFG4_BARRIERS",
        // Frame-generation test switches read per session: cleared too, so A/B runs do not inherit them.
        "BANNER_WLRS_FG_FLOW", "BANNER_WLRS_FG_GPU_TIMES", "BANNER_WLRS_FG_GPU_WINDOW" };

    /** The Rust compositor's own switches (BANNER_WLRS_*, plus {@link #RUST_LSFG_SWITCHES}) are read from
     *  the app process environment: copy the ones the user typed for this game/container there before the
     *  session starts. */
    public static void exportRustSwitches(com.winlator.star.core.EnvVars userEnv) {
        if (userEnv != null) {
            java.util.Iterator<String> it = userEnv.iterator();
            while (it.hasNext()) {
                String name = it.next();
                if (name == null || !name.startsWith("BANNER_WLRS_")) continue;
                String v = userEnv.get(name);
                try {
                    android.system.Os.setenv(name, v != null ? v : "", true);
                    Log.i(TAG, "wayland: " + name + "=" + v + " for the Rust compositor");
                } catch (Throwable t) {
                    Log.w(TAG, "could not set " + name, t);
                }
            }
        }
        for (String name : RUST_LSFG_SWITCHES) {
            try {
                if (userEnv != null && userEnv.has(name)) {
                    String v = userEnv.get(name);
                    android.system.Os.setenv(name, v != null ? v : "", true);
                    Log.i(TAG, "wayland: " + name + "=" + v + " for the Rust compositor");
                } else {
                    android.system.Os.unsetenv(name);
                }
            } catch (Throwable t) {
                Log.w(TAG, "could not set " + name, t);
            }
        }
    }

    /** True while the Rust pair is selected for the current session. */
    public static boolean isRust() { return rustActive; }

    /** Select the pair for this launch; returns the engine that is actually active. */
    public static synchronized boolean select(boolean rust) {
        // Classic must be loaded before any rebinding (it is the fallback the Rust library binds back to).
        try { Class.forName("com.winlator.star.wayland.WaylandCompositor"); } catch (Throwable ignored) {}
        if (rust) {
            try {
                if (!rustLoaded) {
                    System.loadLibrary("bannerwayland_rs");
                    rustLoaded = true;
                }
                rustActive = WaylandEngineNative.nativeBind(true);
            } catch (Throwable t) {
                Log.e(TAG, "Rust Wayland engine unavailable, using Classic", t);
                rustActive = false;
            }
        } else if (rustLoaded) {
            try { WaylandEngineNative.nativeBind(false); } catch (Throwable t) { Log.e(TAG, "rebind to Classic failed", t); }
            rustActive = false;
        } else {
            rustActive = false;
        }
        Log.i(TAG, "wayland: engine " + (rustActive ? "rust" : "classic") + (rust && !rustActive ? " (Rust requested, not available)" : ""));
        return rustActive;
    }
}
