package com.K1rAQu.Machlator

/**
 * What runs the game's own MetalFX upscaler (its "MetalFX" resolution scaling): the player's choice, FSR 3.1 unless
 * another one was saved. The ids are the runtime's (set_mtlfx_upscaler in metal_api.hpp) and what is stored; the order
 * the choices are shown in is [choices]. Android-free: tests/test_overlay runs it on a PC.
 */
object MtlfxUpscaler {
    /** Snapdragon Game Super Resolution 2 (Qualcomm). */
    const val SGSR2 = 1
    /** AMD FidelityFX Super Resolution 3.1. */
    const val FSR3 = 2
    /** FSR 3.1 followed by the port's INT8 network (runtime/graphics/nn); needs a package or the speed test. */
    const val FSR4 = 3

    /** The ids in the order they are offered; FSR 4 is Debug-only. */
    fun choices(debugMode: Boolean): List<Int> = if (debugMode) listOf(FSR3, SGSR2, FSR4) else listOf(FSR3, SGSR2)

    fun label(id: Int): String = when (id) {
        SGSR2 -> "SGSR 2"
        FSR3 -> "FSR 3.1"
        FSR4 -> "FSR 4"
        // No choice: the runtime's own simple passes, when neither FSR 3.1 nor SGSR 2 can run for the game's scaler.
        else -> tr("a simple upscaler", "простой апскейлер", "простий апскейлер")
    }

    /** A stored value: nothing, or an id that is no longer offered (0 was the port's own upscaler), means FSR 3.1. */
    fun stored(value: Int?): Int = if (value != null && value in SGSR2..FSR4) value else FSR3

    /** The one that runs for a stored choice: outside debug mode a saved FSR 4 runs as FSR 3.1. */
    fun inUse(saved: Int, debugMode: Boolean): Int = if (saved == FSR4 && !debugMode) FSR3 else saved
}
