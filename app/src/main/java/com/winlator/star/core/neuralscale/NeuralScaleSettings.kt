// In-game upscaler settings, ported from Winlator-NeuralScale v6 (michaelisomer-cyber/Winlator-NeuralScale,
// GPL-3.0, tag v6 6d102e33). This file is the shared contract between the launch code
// (NeuralScaleManager), the settings screens (container, per-game shortcut, Lab + Classic) and the in-game menus.
package com.winlator.star.core.neuralscale

/** Keys stored in a container's extras and, as per-game overrides, in a shortcut's extras. */
object NeuralScaleKeys {
    /** "1" = upscaler on, "auto" = on for games whose folder has DLSS / XeSS / FSR files, "0" or unset = off. */
    const val ENABLED = "nsUpscaler"
    const val ENABLED_AUTO = "auto"
    /** One of [NeuralScaleEngine.id]. */
    const val ENGINE = "nsEngine"
    /** "1" = run on the NPU when the device has a usable one; the GPU is used otherwise or when the NPU is late. */
    const val USE_NPU = "nsUseNpu"
    /** 0..100. */
    const val SHARPNESS = "nsSharpness"
    /** "1" = report an NVIDIA RTX GPU so games offer DLSS (NeuralScale's DLSS spoof). */
    const val GPU_SPOOF = "nsGpuSpoof"
    /** One of turbo | burst | balanced | low (Hexagon NPU power profile). */
    const val NPU_POWER = "nsNpuPower"
    /** async | sync (NPU frame hand-off). */
    const val NPU_SYNC = "nsNpuSync"

    val ALL = listOf(ENABLED, ENGINE, USE_NPU, SHARPNESS, GPU_SPOOF, NPU_POWER, NPU_SYNC)
}

enum class NeuralScaleEngine(val id: String) {
    /** Best engine for the device: FSR 4 on the NPU when usable, else FSR 4 Lite on the GPU. */
    AUTO("auto"),
    FSR4_FULL("fsr4_1_full"),
    FSR4_LITE("fsr4_1_lite"),
    SGSR2("sgsr2"),
    FSR3("fsr3");

    /** True when this engine can run on the NPU. */
    val npuCapable: Boolean get() = this == AUTO || this == FSR4_FULL || this == FSR4_LITE

    companion object {
        fun fromId(id: String?): NeuralScaleEngine = values().firstOrNull { it.id == id } ?: AUTO
    }
}

data class NeuralScaleSettings(
    val enabled: Boolean = false,
    val engine: NeuralScaleEngine = NeuralScaleEngine.AUTO,
    val useNpu: Boolean = true,
    val sharpness: Int = DEFAULT_SHARPNESS,
    val gpuSpoof: Boolean = true,
    val npuPower: String = POWER_BALANCED,
    val npuSync: String = SYNC_ASYNC,
    /** Auto: the launch turns the upscaler on when the game folder has DLSS / XeSS / FSR files ([enabled] is then
     *  decided per launch), and the NVIDIA spoof only when it has DLSS files. Off unless the user picked Auto
     *  (the upscaler is off by default). */
    val auto: Boolean = false,
) {
    /** The upscaler row's value: [MODE_AUTO], [MODE_ON] or [MODE_OFF]. */
    val mode: String get() = if (auto) MODE_AUTO else if (enabled) MODE_ON else MODE_OFF

    fun withMode(m: String): NeuralScaleSettings = when (m) {
        MODE_ON -> copy(auto = false, enabled = true)
        MODE_OFF -> copy(auto = false, enabled = false)
        else -> copy(auto = true, enabled = false)
    }

    /** On, or Auto (on for games that have upscaler files): the engine rows apply. */
    val onOrAuto: Boolean get() = enabled || auto

    /**
     * The backend id NeuralScale's layer understands (WINLATOR_FSR4_BACKEND values in Fsr4NpuManager v6).
     * [npuUsable] = the device has a usable NPU right now (see [NpuSupport.usable]); without it every engine runs on the GPU.
     */
    fun backendId(npuUsable: Boolean): String {
        val npu = useNpu && npuUsable
        return when (engine) {
            NeuralScaleEngine.AUTO -> if (npu) "fsr4_1_lite_npu" else "fsr4_1_lite_gpu"
            NeuralScaleEngine.FSR4_FULL -> if (npu) "fsr4_1_full_npu" else "fsr4_1_full_gpu"
            NeuralScaleEngine.FSR4_LITE -> if (npu) "fsr4_1_lite_npu" else "fsr4_1_lite_gpu"
            NeuralScaleEngine.SGSR2 -> "sgsr2_gpu"
            NeuralScaleEngine.FSR3 -> "fsr3_gpu"
        }
    }

    fun toExtras(): Map<String, String> = mapOf(
        NeuralScaleKeys.ENABLED to if (auto) NeuralScaleKeys.ENABLED_AUTO else if (enabled) "1" else "0",
        NeuralScaleKeys.ENGINE to engine.id,
        NeuralScaleKeys.USE_NPU to if (useNpu) "1" else "0",
        NeuralScaleKeys.SHARPNESS to sharpness.coerceIn(0, 100).toString(),
        NeuralScaleKeys.GPU_SPOOF to if (gpuSpoof) "1" else "0",
        NeuralScaleKeys.NPU_POWER to npuPower,
        NeuralScaleKeys.NPU_SYNC to npuSync,
    )

    companion object {
        const val DEFAULT_SHARPNESS = 55
        const val POWER_TURBO = "turbo"
        const val POWER_BURST = "burst"
        const val POWER_BALANCED = "balanced"
        const val POWER_LOW = "low"
        val POWERS = listOf(POWER_TURBO, POWER_BURST, POWER_BALANCED, POWER_LOW)
        const val SYNC_ASYNC = "async"
        const val SYNC_SYNC = "sync"
        const val MODE_AUTO = "auto"
        const val MODE_ON = "1"
        const val MODE_OFF = "0"
        val MODES = listOf(MODE_AUTO, MODE_ON, MODE_OFF)

        val DEFAULT = NeuralScaleSettings()

        /**
         * Reads the effective settings: a key set (non-empty) on the shortcut wins over the container's, a key on
         * neither falls back to [DEFAULT]. Pass null for [shortcut] when there is no shortcut (container launch).
         */
        fun resolve(container: (String) -> String?, shortcut: ((String) -> String?)?): NeuralScaleSettings {
            fun v(key: String): String? = shortcut?.invoke(key)?.takeIf { it.isNotEmpty() }
                ?: container(key)?.takeIf { it.isNotEmpty() }
            val d = DEFAULT
            val en = v(NeuralScaleKeys.ENABLED)
            // Off by default: only "1"/"true" (On) or "auto" (Auto) turn it on; unset or anything else = Off.
            return NeuralScaleSettings(
                enabled = en == "1" || en == "true",
                auto = en.equals(NeuralScaleKeys.ENABLED_AUTO, ignoreCase = true),
                engine = v(NeuralScaleKeys.ENGINE)?.let { NeuralScaleEngine.fromId(it) } ?: d.engine,
                useNpu = v(NeuralScaleKeys.USE_NPU)?.let { it == "1" || it == "true" } ?: d.useNpu,
                sharpness = v(NeuralScaleKeys.SHARPNESS)?.toIntOrNull()?.coerceIn(0, 100) ?: d.sharpness,
                gpuSpoof = v(NeuralScaleKeys.GPU_SPOOF)?.let { it == "1" || it == "true" } ?: d.gpuSpoof,
                npuPower = v(NeuralScaleKeys.NPU_POWER)?.takeIf { it in POWERS } ?: d.npuPower,
                npuSync = v(NeuralScaleKeys.NPU_SYNC)?.takeIf { it == SYNC_ASYNC || it == SYNC_SYNC } ?: d.npuSync,
            )
        }

        /** True when the shortcut overrides at least one upscaler key (per-game settings in use). */
        fun shortcutOverrides(shortcut: (String) -> String?): Boolean =
            NeuralScaleKeys.ALL.any { !shortcut(it).isNullOrEmpty() }
    }
}

/** What the device offers for the NPU engines. UI shows NPU options enabled only when [usable]; else greyed out + [reason]. */
enum class NpuState {
    /** The phone's own Qualcomm QNN runtime (vendor libs) works; nothing to download. */
    SYSTEM,
    /** Supported Hexagon NPU, Bannerlator's NPU pack is installed. */
    PACK_READY,
    /** Supported Hexagon NPU, the NPU pack must be downloaded first (offered in the settings). */
    PACK_NEEDED,
    /** No usable NPU (not Snapdragon, NPU fused off, unsupported HTP version, no FastRPC access). */
    UNSUPPORTED,
}

data class NpuSupport(
    val state: NpuState,
    /** e.g. "v79", "v81"; null when unknown. */
    val htpArch: String?,
    /** Short human text for Device details and the greyed-out hint, e.g. "Hexagon HTP v79" or "Not supported on this chip". */
    val label: String,
) {
    /** NPU engines can run now. */
    val usable: Boolean get() = state == NpuState.SYSTEM || state == NpuState.PACK_READY
    /** Supported hardware (pack may still be needed). */
    val supported: Boolean get() = state != NpuState.UNSUPPORTED
}

/**
 * Live state of a running game's upscaler, read from NeuralScale's status file (backend, engine, ms per frame).
 * Filled by NeuralScaleLive (launch-side agent); the in-game menus and the HUD only read it.
 */
data class NeuralScaleStatus(
    val active: Boolean,
    /** e.g. "FSR 4.1 Lite (NPU)". */
    val engineLabel: String,
    val api: String?,
    val renderSize: String?,
    val outputSize: String?,
    val gpuMs: Float?,
    val npuMs: Float?,
    /** True when an NPU engine was asked for but the frame ran on the GPU. */
    val gpuFallback: Boolean,
    /** The layer runs and is on, but the game sends it no frames (its own DLSS / XeSS / FSR option is off). */
    val waiting: Boolean = false,
)
