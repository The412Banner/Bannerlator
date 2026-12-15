// Entry points the settings screens and in-game menus call. The launch-side code (NeuralScaleManager, NPU pack, live
// control) fills these in; the screens only use this file and NeuralScaleSettings.kt.
package com.winlator.star.core.neuralscale

import android.content.Context
import com.winlator.star.container.Container
import com.winlator.star.container.Shortcut

object NeuralScale {
    /** Effective settings for a launch: per-game shortcut keys win over the container's. */
    fun settingsFor(container: Container?, shortcut: Shortcut?): NeuralScaleSettings =
        NeuralScaleSettings.resolve(
            { key -> container?.getExtra(key, "") },
            shortcut?.let { s -> { key: String -> s.getExtra(key, "") } },
        )

    /** Container-level settings only (what the container screen shows). */
    fun containerSettings(container: Container): NeuralScaleSettings =
        NeuralScaleSettings.resolve({ key -> container.getExtra(key, "") }, null)

    fun saveToContainer(container: Container, settings: NeuralScaleSettings) {
        settings.toExtras().forEach { (k, v) -> container.putExtra(k, v) }
        container.saveData()
    }

    /** Stores every key on the shortcut (per-game override of the container). */
    fun saveToShortcut(shortcut: Shortcut, settings: NeuralScaleSettings) {
        settings.toExtras().forEach { (k, v) -> shortcut.putExtra(k, v) }
        shortcut.saveData()
    }

    /** Removes the per-game override: the game follows its container again. */
    fun clearShortcut(shortcut: Shortcut) {
        NeuralScaleKeys.ALL.forEach { shortcut.putExtra(it, null) }
        shortcut.saveData()
    }

    fun shortcutOverrides(shortcut: Shortcut): Boolean =
        NeuralScaleSettings.shortcutOverrides { key -> shortcut.getExtra(key, "") }

    /** What the device offers for the NPU engines (cached after the first call; cheap afterwards). */
    fun npuSupport(context: Context): NpuSupport = NeuralScaleNpu.support(context)

    /** Download size of the NPU pack in bytes, or null when unknown/offline. */
    fun npuPackSizeBytes(context: Context): Long? = NeuralScaleNpu.packSizeBytes(context)

    /**
     * Downloads and installs the NPU pack (PACK_NEEDED -> PACK_READY). Callbacks come on a background thread.
     * [onDone] gets (true, null) on success or (false, short error text).
     */
    fun downloadNpuPack(context: Context, onProgress: (Float) -> Unit, onDone: (Boolean, String?) -> Unit) =
        NeuralScaleNpu.downloadPack(context, onProgress, onDone)
}

/** The running game's upscaler: live changes from the in-game menu and status for the menu and the HUD. */
object NeuralScaleLive {
    /** True while a game session started with the upscaler on (the layer reads the control file). */
    fun isSessionActive(context: Context): Boolean = NeuralScaleControl.sessionActive(context)

    /** Sends [settings] to the running game (engine, NPU on/off, sharpness, ...); takes effect within ~200 ms. */
    fun apply(context: Context, settings: NeuralScaleSettings) = NeuralScaleControl.write(context, settings)

    /** The running game's folder has DLSS / XeSS / FSR files (checked at its launch). */
    fun gameHasUpscaler(): Boolean = NeuralScaleControl.gameHasUpscaler

    /** Latest status from the layer, or null when no game is running with the upscaler. */
    fun status(context: Context): NeuralScaleStatus? = NeuralScaleControl.readStatus(context)

    /** The .desktop path of the game running with the upscaler now, or null. */
    fun sessionGame(context: Context): String? = if (NeuralScaleControl.sessionActive(context)) NeuralScaleControl.sessionPath else null

    /** The upscaler's output size ("1280x720") in the last session with it of the game whose .desktop file is [path], or null. */
    fun lastOutput(context: Context, path: String): String? = NeuralScaleControl.lastOutput(context, path)
}
