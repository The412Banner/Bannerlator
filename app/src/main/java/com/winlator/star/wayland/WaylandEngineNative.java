package com.winlator.star.wayland;

/**
 * Implemented by libbannerwayland_rs.so. {@code nativeBind(true)} points every native of
 * {@link WaylandCompositor} at the Rust compositor, {@code nativeBind(false)} back at the Classic
 * libbannerwayland.so. Only call after the Rust library was loaded.
 */
public final class WaylandEngineNative {
    private WaylandEngineNative() {}

    public static native boolean nativeBind(boolean rust);
}
