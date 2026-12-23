package com.winlator.star.wayland;

/**
 * Implemented by libbannerwayland_rs.so. {@code nativeBind(true)} points every native of
 * {@link WaylandCompositor} at the Rust compositor, {@code nativeBind(false)} back at the Classic
 * libbannerwayland.so. Only call after the Rust library was loaded.
 */
public final class WaylandEngineNative {
    private WaylandEngineNative() {}

    public static native boolean nativeBind(boolean rust);

    /** Scaling modes 9 and 10: {@code dataDir} = the NeuralScale data folder (NPU libraries), {@code model} = the networks'
     *  files "smooth|smooth for large pictures|crisp", {@code tag} = NPU generation + runtime version, {@code power} = NPU power profile. Null dataDir = no NPU. */
    public static native void nativeSetNpuUpscaler(String dataDir, String model, String tag, String power);
}
