package com.winlator.star.ui.deck

import androidx.compose.runtime.Composable
import androidx.compose.runtime.remember
import com.winlator.star.R
import com.winlator.star.ui.neuralscale.NeuralScaleLivePanel
import com.winlator.star.ui.neuralscale.NsFillButton
import com.winlator.star.ui.neuralscale.NsRowKit
import com.winlator.star.ui.neuralscale.NsText
import kotlin.math.roundToInt

// The in-game upscaler (core.neuralscale) on the Deck, Lab and XMB in-game menus' Visual effects page: the shared block
// (ui/neuralscale/NeuralScaleBlock.kt) drawn with the in-game rows, live, saved for this game (or its container).

/** The block's rows as the in-game menus draw theirs: every live row says where it saves. */
private class IgNsRows(private val scope: SaveScope) : NsRowKit {
    @Composable
    override fun Toggle(id: String, label: String, checked: Boolean, enabled: Boolean, reason: String?, onChange: (Boolean) -> Unit) =
        IgToggleRow(label, checked, hint = reason, scopes = listOf(scope), enabled = enabled, onChange = onChange)

    @Composable
    override fun Choice(id: String, label: String, options: List<Pair<String, String>>, selected: String, enabled: Boolean, reason: String?, onSelect: (String) -> Unit) =
        IgRow(label, hint = reason, scopes = listOf(scope), enabled = enabled, wideControl = true) {
            if (options.size > 4) IgChips(options, selected, enabled = enabled, onSelect = onSelect)
            else IgSegmented(options, selected, enabled = enabled, onSelect = onSelect)
        }

    @Composable
    override fun Slider(id: String, label: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit) =
        IgSliderRow(
            title = label, value = value.toFloat(), range = 0f..100f, step = 5f,
            format = { "${it.roundToInt()}" },
            onChange = { onChange(it.roundToInt().coerceIn(0, 100)) },
            onFinished = onFinished,
            scopes = listOf(scope), enabled = enabled,
        )

    @Composable
    override fun Action(id: String, label: String, enabled: Boolean, onClick: () -> Unit) =
        IgRow(label, enabled = enabled) { IgButton(label, null, onClick, enabled = enabled) }

    /** The in-game Prepare NPU row: the button itself fills while the NPU graphs build, and stays full when ready. */
    @Composable
    override fun ProgressAction(id: String, label: String, buttonText: String, progress: Float?, enabled: Boolean, onClick: () -> Unit) =
        if (progress == null) IgRow(label, enabled = enabled) { IgButton(buttonText, null, onClick, enabled = enabled) }
        else IgRow(label, enabled = true) { NsFillButton(buttonText, progress, enabled, onClick) }

    @Composable
    override fun Line(text: String) = IgInfo(text)

    @Composable
    override fun Gap() = IgDivider()
}

/** Shown only while the game runs with the upscaler or it is switched on for this game (see NeuralScaleLivePanel). */
@Composable
internal fun NeuralScaleInGameSection() {
    val scope = igGameScope()
    val kit = remember(scope) { IgNsRows(scope) }
    NeuralScaleLivePanel(kit = kit, text = NsText.LAB) { content ->
        IgSectionLabel(NsText.LAB(R.string.neuralscale_title))
        IgCard { content() }
    }
}
