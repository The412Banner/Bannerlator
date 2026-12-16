package com.K1rAQu.Machlator

import android.content.Context
import android.os.CombinedVibration
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.view.InputDevice

/**
 * Where the game's controller rumble (runtime/frameworks/core_haptics.cpp) plays: the motors of the controller in use,
 * and the phone's own vibrator when there is no controller or it has no motors. Handhelds (AYN Odin 3, Retroid ...) have
 * their grip motors behind the built-in gamepad's InputDevice, not behind the system vibrator.
 *
 * The target is chosen on the main thread; the runtime's mixer thread only reads it.
 */
object Rumble {
    /** A controller's motors. Android numbers a gamepad's strong (left handle) motor before its weak (right) one. */
    private class Pad(val deviceId: Int, val name: String, val manager: VibratorManager, val motors: IntArray, val amplitude: Boolean)

    @Volatile private var phone: Vibrator? = null
    private var phoneAmplitude = false
    @Volatile private var pad: Pad? = null

    private var attached = false
    private var usedDeviceId = -1
    private var lastReport = ""

    /** Before nativeRunGame: finds the vibrators and tells the runtime whether there is any. */
    fun attach(context: Context) {
        val v = (context.getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as? VibratorManager)?.defaultVibrator
            ?.takeIf { it.hasVibrator() }
        phoneAmplitude = v?.hasAmplitudeControl() == true
        phone = v
        attached = true
        choose()
    }

    /** A controller sent input: the rumble follows the one that is played with. Called for every event. */
    fun padUsed(deviceId: Int) {
        if (deviceId == usedDeviceId) return
        usedDeviceId = deviceId
        choose()
    }

    /** Controllers came, went or changed. */
    fun devicesChanged() = choose()

    private fun motorsOf(d: InputDevice): Pad? {
        val manager = d.vibratorManager
        val ids = manager.vibratorIds.sortedArray()
        if (ids.isEmpty()) return null
        return Pad(d.id, d.name ?: "controller", manager, ids, ids.all { manager.getVibrator(it).hasAmplitudeControl() })
    }

    private fun choose() {
        if (!attached) return
        val devices = PhysicalGamepad.devices()
        val used = devices.firstOrNull { it.id == usedDeviceId }
        // Until one is used: the first that has motors.
        val now = if (used != null) motorsOf(used) else devices.firstNotNullOfOrNull { motorsOf(it) }
        pad = now
        MachlatorJni.nativeSetVibrator(now != null || phone != null)
        val report = when {
            now != null -> "Rumble: motors ${now.motors.joinToString()} of '${now.name}'" +
                if (now.amplitude) "" else " (no strength control)"
            phone != null -> "Rumble: the phone's vibrator" + if (used != null) " ('${used.name}' has no motors)" else ""
            else -> "Rumble: nothing that vibrates"
        }
        if (report != lastReport) {
            lastReport = report
            MachlatorJni.nativeLogLine(report)
        }
    }

    /** Null: this motor stays still. Without strength control it runs at its one strength, and weak rumble is left out. */
    private fun effect(level: Int, durationMs: Int, amplitude: Boolean): VibrationEffect? {
        if (level <= 0 || (!amplitude && level < 96)) return null
        val amp = if (amplitude) level.coerceAtMost(255) else VibrationEffect.DEFAULT_AMPLITUDE
        return VibrationEffect.createOneShot(durationMs.toLong().coerceAtLeast(1L), amp)
    }

    /** Called by the runtime's haptics mixer thread. Replaces what runs; both 0 = stop. */
    fun play(left: Int, right: Int, durationMs: Int) {
        try {
            val p = pad
            if (p == null) {
                val v = phone ?: return
                val e = effect(maxOf(left, right), durationMs, phoneAmplitude)
                if (e == null) v.cancel() else v.vibrate(e)
                return
            }
            val parallel = CombinedVibration.startParallel()
            var any = false
            p.motors.forEachIndexed { i, id ->
                // One motor plays the stronger side; of several the first is the left handle's, the second the right's.
                val level = when {
                    p.motors.size == 1 || i > 1 -> maxOf(left, right)
                    i == 0 -> left
                    else -> right
                }
                effect(level, durationMs, p.amplitude)?.let {
                    parallel.addVibrator(id, it)
                    any = true
                }
            }
            if (any) p.manager.vibrate(parallel.combine()) else p.manager.cancel()
        } catch (_: RuntimeException) {
            // A controller that has just left, or a vibrator the system took away: rumble is lost, the game goes on.
        }
    }
}
