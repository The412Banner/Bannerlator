// Placeholder until the live control/status code lands (launch-side work).
package com.winlator.star.core.neuralscale

import android.content.Context

internal object NeuralScaleControl {
    fun sessionActive(context: Context): Boolean = false
    fun write(context: Context, settings: NeuralScaleSettings) {}
    fun readStatus(context: Context): NeuralScaleStatus? = null
}
