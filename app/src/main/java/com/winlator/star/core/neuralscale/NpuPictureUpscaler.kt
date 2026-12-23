// Scaling modes "NPU Smooth" and "NPU Crisp": our own small networks (cpp/npusr) on the finished picture of any game, run by the Rust Wayland
// compositor. Uses the NPU runtime the NeuralScale upscaler already has on this phone (its own, or the NPU pack).
package com.winlator.star.core.neuralscale

import android.content.Context
import android.system.Os
import android.util.Log
import com.winlator.star.wayland.WaylandEngineNative
import java.io.File

object NpuPictureUpscaler {
    private const val TAG = "NpuPictureUpscaler"
    /** Smooth, smooth for large pictures (smaller network), crisp: the order npu.rs expects. */
    private val MODELS = listOf("npusr-smooth.wpk", "npusr-smooth-small.wpk", "npusr-crisp.wpk")

    @JvmStatic
    fun usable(context: Context): Boolean = runCatching {
        val npu = NeuralScaleNpu.support(context)
        npu.usable && NeuralScaleNpu.runtime(npu) != NeuralScaleNpu.Runtime.NONE
    }.getOrDefault(false)

    /** Hands the NPU and the network to the compositor, off the calling thread (the data pack may have to be unpacked). */
    @JvmStatic
    fun setUp(context: Context) {
        val app = context.applicationContext
        Thread({
            runCatching {
                val npu = NeuralScaleNpu.support(app)
                val runtime = NeuralScaleNpu.runtime(npu)
                val core = NeuralScaleManager.unpackCore(app) ?: error("no upscaler data")
                val data = File(core, "fsr4")
                NeuralScaleManager.linkNpuData(app, data, runtime == NeuralScaleNpu.Runtime.PACK)
                val tag = NeuralScaleCache.key(app, npu, runtime) ?: error("no NPU runtime")
                npu.htpArch?.let { Os.setenv("WINLATOR_FSR4_HTP_ARCH", it, true) }
                WaylandEngineNative.nativeSetNpuUpscaler(data.absolutePath, MODELS.joinToString("|") { model(app, it).absolutePath }, tag, "balanced")
            }.onFailure { Log.w(TAG, "NPU upscaler not set up", it) }
        }, "npusr-setup").start()
    }

    private fun model(context: Context, name: String): File {
        val bytes = context.assets.open("neuralscale/$name").use { it.readBytes() }
        val f = File(NeuralScaleNpu.root(context), name)
        if (!f.isFile || !f.readBytes().contentEquals(bytes)) {
            val tmp = File(f.parentFile, f.name + ".tmp")
            f.parentFile?.mkdirs()
            tmp.writeBytes(bytes)
            check(tmp.renameTo(f)) { "model file not written" }
        }
        return f
    }
}
