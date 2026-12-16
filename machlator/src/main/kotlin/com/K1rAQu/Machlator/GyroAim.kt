package com.K1rAQu.Machlator

import android.app.Activity
import android.content.Context
import android.hardware.Sensor
import android.hardware.SensorEvent
import android.hardware.SensorEventListener
import android.hardware.SensorManager
import android.view.Surface

/**
 * The phone's gyroscope for aiming (LiveSettings.gyroMode): how fast the phone turns, as the player sees it on the
 * screen, handed on to the on-screen controls (ControlsView.gyro), which turn it into mouse movement or the right
 * stick. The sensor is listened to only while the setting is on and the game is in front.
 *
 * The sensor reports rotation about the phone's own axes (x to the right of a phone held upright, y to its top, z
 * out of the screen). The game runs in landscape, either way round, so the axes are mapped by the display's rotation:
 * "look right" is the turn about the screen's vertical axis, "look up" the tilt of the screen's top towards the
 * player (the screen is a window: tilting its top towards oneself points it up).
 */
class GyroAim(private val activity: Activity, private val onTurn: (yawRight: Float, pitchUp: Float, dt: Float) -> Unit) :
    SensorEventListener {
    private val manager = activity.getSystemService(Context.SENSOR_SERVICE) as? SensorManager
    private val sensor: Sensor? = manager?.getDefaultSensor(Sensor.TYPE_GYROSCOPE)
    private var listening = false
    private var lastNs = 0L

    /** The phone has a gyroscope. */
    val available: Boolean get() = sensor != null

    fun start() {
        if (listening || sensor == null || manager == null) return
        lastNs = 0L
        // 200 readings a second (5000 us, the most an app gets without the HIGH_SAMPLING_RATE_SENSORS permission).
        // SENSOR_DELAY_GAME is 50 a second: fewer than the frames drawn, so the aim moved in steps.
        listening = manager.registerListener(this, sensor, 5000)
    }

    fun stop() {
        if (!listening) return
        manager?.unregisterListener(this)
        listening = false
        onTurn(0f, 0f, 0f)
    }

    override fun onSensorChanged(e: SensorEvent) {
        val dt = if (lastNs == 0L) 0f else ((e.timestamp - lastNs) / 1e9f).coerceIn(0f, 0.1f)
        lastNs = e.timestamp
        if (dt <= 0f || e.values.size < 2) return
        val gx = e.values[0]
        val gy = e.values[1]
        // A vector of the phone in screen axes (x right, y up), by how the picture is turned.
        val sx: Float
        val sy: Float
        when (activity.display?.rotation ?: Surface.ROTATION_90) {
            Surface.ROTATION_90 -> { sx = -gy; sy = gx }
            Surface.ROTATION_180 -> { sx = -gx; sy = -gy }
            Surface.ROTATION_270 -> { sx = gy; sy = -gx }
            else -> { sx = gx; sy = gy }
        }
        // Turning about "up" by the right-hand rule swings the screen's face to the right, so the view goes left.
        onTurn(-sy, sx, dt)
    }

    override fun onAccuracyChanged(sensor: Sensor?, accuracy: Int) {}
}
