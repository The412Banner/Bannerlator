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
