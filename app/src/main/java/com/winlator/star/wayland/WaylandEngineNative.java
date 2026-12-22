package com.winlator.star.wayland;

/**
 * Implemented by libbannerwayland_rs.so. {@code nativeBind(true)} points every native of
 * {@link WaylandCompositor} at the Rust compositor, {@code nativeBind(false)} back at the Classic
 * libbannerwayland.so. Only call after the Rust library was loaded.
 */
public final class WaylandEngineNative {
    private WaylandEngineNative() {}

    public static native boolean nativeBind(boolean rust);

    // On-screen controls inside the composed frame (present/osc.rs); see widget/ControlsOverlay.
    public static native boolean nativeControlsUpdate(android.graphics.Bitmap bitmap, int l, int t, int r, int b,
                                                      int x, int y, int surfW, int surfH);
    public static native void nativeControlsShow(boolean on);
    /** Zero-copy off while the controls are on screen, so that there is a pass to draw them in. */
    public static native void nativeControlsForce(boolean on);
    public static native void nativeControlsNudge();
    public static native int nativeControlsCapableMs();
}
