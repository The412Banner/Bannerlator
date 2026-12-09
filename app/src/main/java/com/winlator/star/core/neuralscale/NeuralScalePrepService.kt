// Builds the NPU graph caches before a game needs them, in its own process (":nsprep", AndroidManifest.xml): a crash
// in Qualcomm's libraries stays here, and the compile never holds a running game's NPU lock.
package com.winlator.star.core.neuralscale

import android.app.Service
import android.content.Intent
import android.os.IBinder
import android.system.Os
import android.util.Log
import java.io.File

class NeuralScalePrepService : Service() {
    companion object {
        const val EXTRA_GRAPHS = "graphs"
        private const val TAG = "NeuralScalePrep"
        @Volatile private var busy = false
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        val ids = intent?.getStringArrayExtra(EXTRA_GRAPHS)?.toList().orEmpty()
        if (busy) return START_NOT_STICKY
        busy = true
        Thread({
            try {
                run(ids)
            } catch (t: Throwable) {
                Log.e(TAG, "NPU prep failed", t)
                NeuralScaleCache.writeStatus(applicationContext, "failed", null, t.message ?: t.javaClass.simpleName)
            } finally {
                busy = false
                stopSelf(startId)
            }
        }, "ns-npu-prep").start()
        return START_NOT_STICKY
    }

    private fun run(ids: List<String>) {
        val ctx = applicationContext
        val core = NeuralScaleManager.unpackCore(ctx) ?: return NeuralScaleCache.writeStatus(ctx, "failed", null, "no upscaler data")
        val npu = NeuralScaleNpu.support(ctx)
        val runtime = NeuralScaleNpu.runtime(npu)
        if (runtime == NeuralScaleNpu.Runtime.NONE) return NeuralScaleCache.writeStatus(ctx, "failed", null, npu.label)
        val data = File(core, "fsr4")
        NeuralScaleManager.linkNpuData(ctx, data, runtime == NeuralScaleNpu.Runtime.PACK)
        val key = NeuralScaleCache.key(ctx, npu, runtime) ?: return NeuralScaleCache.writeStatus(ctx, "failed", null, "no cache key")
        NeuralScaleCache.link(ctx, data, key)

        // What the layer reads in a game session (NeuralScaleManager.applyEnv).
        npu.htpArch?.let { Os.setenv("WINLATOR_FSR4_HTP_ARCH", it, true) }
        if (runtime == NeuralScaleNpu.Runtime.PACK) Os.setenv(NeuralScaleManager.ENV_QNN_LIB_DIR, NeuralScaleNpu.packLibDir(ctx).absolutePath, true)
        System.load(File(applicationInfo.nativeLibraryDir, NeuralScaleManager.LAYER_SO).absolutePath)

        val wanted = NeuralScaleCache.GRAPHS.filter { ids.isEmpty() || it.id in ids }.sortedBy { g -> ids.indexOf(g.id).let { if (it < 0) 99 else it } }
        var failed: String? = null
        val todo = wanted.filter { NeuralScaleCache.cached(ctx, key, it) == null }
        for ((i, g) in todo.withIndex()) {
            NeuralScaleCache.writeStatus(ctx, "running", g.id, index = i, total = todo.size, expectMs = NeuralScaleCache.expectedMs(ctx, g))
            val t0 = System.nanoTime()
            var rc = NeuralScalePrepNative.nativePrecompile(data.absolutePath, g.wpack, g.cache, g.name, "balanced")
            if (rc == 0) rc = NeuralScalePrepNative.nativePrecompile(data.absolutePath, g.fbWpack, g.fbCache, g.fbName, "balanced")
            val ms = (System.nanoTime() - t0) / 1_000_000
            if (rc == 0) failed = NeuralScalePrepNative.nativeLastError()
            else if (rc == 1) NeuralScaleCache.rememberMs(ctx, g, ms)
            Log.i(TAG, "NPU graph ${g.id}: ${if (rc == 0) "failed ($failed)" else "ready"} in $ms ms")
        }
        NeuralScaleCache.writeStatus(ctx, if (failed == null) "done" else "failed", null, failed)
    }
}
