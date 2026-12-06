// Placeholder until the NPU detection + pack code lands (launch-side work). Reports no NPU.
package com.winlator.star.core.neuralscale

import android.content.Context

internal object NeuralScaleNpu {
    fun support(context: Context): NpuSupport = NpuSupport(NpuState.UNSUPPORTED, null, "Not supported on this chip")
    fun packSizeBytes(context: Context): Long? = null
    fun downloadPack(context: Context, onProgress: (Float) -> Unit, onDone: (Boolean, String?) -> Unit) {
        onDone(false, "Not available")
    }
}
