// The upscaler settings block (core.neuralscale): one layout and one set of rules for the Classic container screen, the
// Classic game settings, the Classic in-game drawer and the Deck / Lab / XMB in-game menus. Each host passes the row
// look it uses ([NsRowKit]); the rows, their order, what is greyed out and why are decided here.
package com.winlator.star.ui.neuralscale

import androidx.compose.animation.core.LinearEasing
import androidx.compose.animation.core.animateFloatAsState
import androidx.compose.animation.core.tween
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.draw.clip
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.winlator.star.R
import com.winlator.star.core.neuralscale.NeuralScaleEngine
import com.winlator.star.core.neuralscale.NeuralScaleLive
import com.winlator.star.core.neuralscale.NeuralScaleSettings
import com.winlator.star.ui.screens.LabeledDropdown
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import kotlin.math.roundToInt

/** How a host draws the block's rows. [id] is the control's focus id (see NeuralScaleUi.ID_*); [reason] is a short greyed-out reason. */
interface NsRowKit {
    @Composable fun Toggle(id: String, label: String, checked: Boolean, enabled: Boolean, reason: String?, onChange: (Boolean) -> Unit)

    /** [options] are (value, label) pairs. */
    @Composable fun Choice(id: String, label: String, options: List<Pair<String, String>>, selected: String, enabled: Boolean, reason: String?, onSelect: (String) -> Unit)

    /** 0..100; [onChange] while it moves, [onFinished] when it is let go (or after a D-pad step). */
    @Composable fun Slider(id: String, label: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit)

    @Composable fun Action(id: String, label: String, enabled: Boolean, onClick: () -> Unit)

    /**
     * A button whose background fills with [progress] (0..1) behind [buttonText]; null = no fill. [label] is the row's
     * text. Hosts without their own look show a plain [Action].
     */
    @Composable fun ProgressAction(id: String, label: String, buttonText: String, progress: Float?, enabled: Boolean, onClick: () -> Unit) =
        Action(id, buttonText, enabled, onClick)

    /** A line of text that takes no focus. */
    @Composable fun Line(text: String)

    /** Between two rows. */
    @Composable fun Gap()
}

/** Game settings: the game has values of its own ([overridden]); [onUseContainer] drops them. */
class NsOverride(val overridden: Boolean, val onUseContainer: () -> Unit)

/**
 * The block. [onChange] gets every edit (a slider only when let go if [commitOnFinish]). [override] is set for a game's
 * settings, null for a container or the running game. [allowDownload] offers the NPU pack download (not in game).
 * [status] is a line about the running upscaler, null for none. [screenSize] ("1920x1080") adds the output size and the
 * render sizes of the games' quality modes (the settings screens; the running game shows its real sizes in [status]).
 * [inGame]: drawn in a running game's menu; [sessionActive]: that game runs with the upscaler (else every change waits
 * for the next launch, and the NVIDIA spoof always does).
 */
@Composable
fun NeuralScaleBlock(
    settings: NeuralScaleSettings,
    onChange: (NeuralScaleSettings) -> Unit,
    kit: NsRowKit,
    text: NsText,
    override: NsOverride? = null,
    allowDownload: Boolean = true,
    commitOnFinish: Boolean = false,
    status: String? = null,
    screenSize: String? = null,
    inGame: Boolean = false,
    sessionActive: Boolean = false,
) {
    val context = LocalContext.current
    LaunchedEffect(Unit) { NeuralScaleNpuState.ensure(context) }
    val npu = NeuralScaleNpuState.support
    val current by rememberUpdatedState(settings)

    if (override != null) {
        if (override.overridden) kit.Action(NeuralScaleUi.ID_USE_CONTAINER, text(R.string.neuralscale_use_container), true, override.onUseContainer)
        else kit.Line(text(R.string.neuralscale_same_as_container))
        kit.Gap()
    }
    val nextLaunch = text(R.string.neuralscale_next_launch)
    kit.Choice(
        NeuralScaleUi.ID_ENABLED, text(R.string.neuralscale_enabled),
        NeuralScaleUi.MODES.map { it to text(NeuralScaleUi.modeLabel(it)) },
        settings.mode, true, if (inGame && !sessionActive) nextLaunch else null,
    ) { onChange(current.withMode(it)) }
    if (!settings.onOrAuto) {
        if (status != null && inGame) {
            kit.Gap()
            kit.Line(status)
        }
        return
    }

    kit.Gap()
    kit.Choice(
        NeuralScaleUi.ID_ENGINE, text(R.string.neuralscale_engine),
        NeuralScaleUi.ENGINES.map { it.id to text(NeuralScaleUi.engineLabel(it)) },
        settings.engine.id, true, null,
    ) { onChange(current.copy(engine = NeuralScaleEngine.fromId(it))) }

    // Use NPU, NPU power and NPU sync are greyed out together (still showing what is stored); without a usable NPU the
    // game runs on the GPU whatever they say.
    val npuReason = NeuralScaleUi.npuReason(settings.engine, npu, text)
    val npuOn = npuReason == null
    kit.Gap()
    kit.Toggle(NeuralScaleUi.ID_USE_NPU, text(R.string.neuralscale_use_npu), settings.useNpu, npuOn, npuReason) {
        onChange(current.copy(useNpu = it))
    }
    if (NeuralScaleUi.downloadShown(settings, allowDownload)) {
        kit.Gap()
        val err = NeuralScaleNpuState.error
        if (NeuralScaleNpuState.progress != null) kit.Line(NeuralScaleUi.downloadLabel(context, text))
        else {
            kit.Action(NeuralScaleUi.ID_DOWNLOAD, NeuralScaleUi.downloadLabel(context, text), true) { NeuralScaleNpuState.download(context) }
            if (err != null) kit.Line(text(R.string.neuralscale_npu_download_failed, err))
        }
    }
    if (NeuralScaleUi.prepShown(settings, npu)) {
        // The NPU graphs built ahead of time (core.neuralscale.NeuralScaleCache), so no game waits for a compile.
        var prep by remember { mutableStateOf<com.winlator.star.core.neuralscale.NeuralScaleCache.PrepState?>(null) }
        LaunchedEffect(Unit) {
            val app = context.applicationContext
            while (true) {
                prep = withContext(Dispatchers.IO) {
                    runCatching { com.winlator.star.core.neuralscale.NeuralScaleCache.state(app) }.getOrNull()
                }
                delay(if (prep?.running != null) 250 else 1000)
            }
        }
        kit.Gap()
        kit.ProgressAction(NeuralScaleUi.ID_PREP, NeuralScaleUi.prepLabel(prep, text), NeuralScaleUi.prepButtonText(prep, text),
            NeuralScaleUi.prepProgress(prep), prep?.running == null) {
            com.winlator.star.core.neuralscale.NeuralScaleCache.prepare(context)
        }
    }
    kit.Gap()
    kit.Choice(
        NeuralScaleUi.ID_NPU_POWER, text(R.string.neuralscale_npu_power),
        NeuralScaleUi.POWERS.map { it to text(NeuralScaleUi.powerLabel(it)) },
        settings.npuPower, npuOn, null,
    ) { onChange(current.copy(npuPower = it)) }
    kit.Gap()
    kit.Choice(
        NeuralScaleUi.ID_NPU_SYNC, text(R.string.neuralscale_npu_sync),
        NeuralScaleUi.SYNCS.map { it to text(NeuralScaleUi.syncLabel(it)) },
        settings.npuSync, npuOn, null,
    ) { onChange(current.copy(npuSync = it)) }

    kit.Gap()
    var sharp by remember(settings.sharpness) { mutableIntStateOf(settings.sharpness) }
    kit.Slider(
        NeuralScaleUi.ID_SHARPNESS, text(R.string.neuralscale_sharpness), sharp, true,
        onChange = { v ->
            sharp = v
            if (!commitOnFinish) onChange(current.copy(sharpness = v))
        },
        onFinished = { if (commitOnFinish && sharp != current.sharpness) onChange(current.copy(sharpness = sharp)) },
    )
    kit.Gap()
    kit.Toggle(NeuralScaleUi.ID_GPU_SPOOF, text(R.string.neuralscale_gpu_spoof), settings.gpuSpoof, true, if (inGame) nextLaunch else null) {
        onChange(current.copy(gpuSpoof = it))
    }
    val sizes = NeuralScaleUi.resolutionLines(screenSize, text)
    if (sizes.isNotEmpty()) {
        kit.Gap()
        sizes.forEach { kit.Line(it) }
    }
    if (status != null) {
        kit.Gap()
        kit.Line(status)
    }
}

/** The Classic look: a switch on the right of its label, a drop-down, a slider with its value, an outlined button. */
open class MaterialNsRows : NsRowKit {
    @Composable
    override fun Toggle(id: String, label: String, checked: Boolean, enabled: Boolean, reason: String?, onChange: (Boolean) -> Unit) {
        Column(Modifier.fillMaxWidth()) {
            Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                Text(
                    label,
                    color = if (enabled) MaterialTheme.colorScheme.onSurface else MaterialTheme.colorScheme.onSurfaceVariant,
                    modifier = Modifier.weight(1f),
                )
                Spacer(Modifier.width(8.dp))
                SwitchControl(id, checked, enabled, onChange)
            }
            reason?.let { ReasonText(it) }
        }
    }

    /** The switch itself, for hosts that add controller handling around it. */
    @Composable
    open fun SwitchControl(id: String, checked: Boolean, enabled: Boolean, onChange: (Boolean) -> Unit) {
        Switch(checked = checked, onCheckedChange = onChange, enabled = enabled)
    }

    @Composable
    override fun Choice(id: String, label: String, options: List<Pair<String, String>>, selected: String, enabled: Boolean, reason: String?, onSelect: (String) -> Unit) {
        val labels = options.map { it.second }
        val shown = options.firstOrNull { it.first == selected }?.second ?: labels.firstOrNull().orEmpty()
        Column(Modifier.fillMaxWidth()) {
            DropdownControl(id, label, labels, shown, enabled) { picked ->
                options.firstOrNull { it.second == picked }?.let { onSelect(it.first) }
            }
            reason?.let { ReasonText(it) }
        }
    }

    /** The drop-down itself, for hosts that add controller handling around it. */
    @Composable
    open fun DropdownControl(id: String, label: String, labels: List<String>, selected: String, enabled: Boolean, onSelect: (String) -> Unit) {
        LabeledDropdown(label = label, options = labels, selectedOption = selected, onSelect = onSelect, enabled = enabled, modifier = Modifier.fillMaxWidth())
    }

    @Composable
    override fun Slider(id: String, label: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit) {
        Column(Modifier.fillMaxWidth()) {
            Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                Text(label, color = MaterialTheme.colorScheme.onSurface, modifier = Modifier.weight(1f))
                Text("$value", color = MaterialTheme.colorScheme.onSurfaceVariant, style = MaterialTheme.typography.bodySmall)
            }
            SliderControl(id, value, enabled, onChange, onFinished)
        }
    }

    /** The slider itself, for hosts that add controller handling around it. */
    @Composable
    open fun SliderControl(id: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit) {
        androidx.compose.material3.Slider(
            value = value.toFloat(),
            onValueChange = { onChange(it.roundToInt().coerceIn(0, 100)) },
            onValueChangeFinished = onFinished,
            valueRange = 0f..100f,
            enabled = enabled,
            modifier = Modifier.fillMaxWidth(),
        )
    }

    @Composable
    override fun Action(id: String, label: String, enabled: Boolean, onClick: () -> Unit) {
        OutlinedButton(onClick = onClick, enabled = enabled) { Text(label) }
    }

    /** While it fills: the filled button (not focusable, it is disabled then); otherwise the host's own [Action]. */
    @Composable
    override fun ProgressAction(id: String, label: String, buttonText: String, progress: Float?, enabled: Boolean, onClick: () -> Unit) {
        if (progress == null || progress >= 1f) {
            Action(id, buttonText, enabled, onClick)
            return
        }
        Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
            Text(label, color = MaterialTheme.colorScheme.onSurfaceVariant, modifier = Modifier.weight(1f))
            Spacer(Modifier.width(8.dp))
            NsFillButton(buttonText, progress, enabled, onClick)
        }
    }

    @Composable
    override fun Line(text: String) = ReasonText(text)

    @Composable
    override fun Gap() = Spacer(Modifier.height(8.dp))

    @Composable
    protected fun ReasonText(text: String) {
        Text(
            text,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(top = 2.dp),
        )
    }
}

/**
 * A button that fills from the left with [progress] (0..1) behind [text]: the "Prepare NPU" button while the NPU graphs
 * build. The fill glides between the polled values.
 */
@Composable
fun NsFillButton(text: String, progress: Float, enabled: Boolean, onClick: () -> Unit, modifier: Modifier = Modifier) {
    val shown by animateFloatAsState(progress.coerceIn(0f, 1f), tween(400, easing = LinearEasing), label = "nsFill")
    val shape = RoundedCornerShape(10.dp)
    val cs = MaterialTheme.colorScheme
    Box(
        modifier
            .widthIn(min = 200.dp)
            .height(40.dp)
            .clip(shape)
            .background(cs.surfaceVariant)
            .border(1.dp, cs.outlineVariant, shape)
            .clickable(enabled = enabled, onClick = onClick),
        contentAlignment = Alignment.Center,
    ) {
        Box(Modifier.matchParentSize()) {
            Box(Modifier.fillMaxHeight().fillMaxWidth(shown).background(cs.primary))
        }
        Text(text, color = if (shown >= 0.5f) cs.onPrimary else cs.onSurface, style = MaterialTheme.typography.labelLarge,
            modifier = Modifier.padding(horizontal = 16.dp))
    }
}

/**
 * The running game's block (the in-game menus): shown only while the game runs with the upscaler or it is switched on for
 * this game. Changes go to the game at once (NeuralScaleLive.apply) and are kept on its shortcut, or its container when it
 * was started without one. The status line is read once a second while the menu is open. [frame] draws the host's
 * heading and card around the block; nothing is drawn when the block does not apply.
 */
@Composable
fun NeuralScaleLivePanel(
    kit: NsRowKit,
    text: NsText,
    frame: @Composable (content: @Composable () -> Unit) -> Unit,
) {
    val context = LocalContext.current
    val target = remember { NeuralScaleTarget.of(context) } ?: return
    var settings by remember { mutableStateOf(runCatching { target.settings() }.getOrDefault(NeuralScaleSettings.DEFAULT)) }
    var active by remember { mutableStateOf(false) }
    var status by remember { mutableStateOf<String?>(null) }
    LaunchedEffect(Unit) {
        while (true) {
            val app = context.applicationContext
            val (a, st) = withContext(Dispatchers.IO) {
                runCatching { NeuralScaleLive.isSessionActive(app) }.getOrDefault(false) to runCatching { NeuralScaleLive.status(app) }.getOrNull()
            }
            active = a
            status = NeuralScaleUi.statusLine(st, text)
            delay(1000)
        }
    }
    // Shown while the game runs with the upscaler, or when it is switched on for this game, or the game has DLSS / XeSS /
    // FSR files (changes then apply at the next launch).
    if (!active && !settings.enabled && !com.winlator.star.core.neuralscale.NeuralScaleLive.gameHasUpscaler()) return
    frame {
        NeuralScaleBlock(
            settings = settings,
            onChange = { s ->
                settings = s
                val app = context.applicationContext
                Thread({ runCatching { NeuralScaleLive.apply(app, s) } }, "ns-live-apply").start()
                // On the main thread, like the session's own per-game saves to the same shortcut.
                runCatching { target.save(s) }
            },
            kit = kit,
            text = text,
            allowDownload = false,
            commitOnFinish = true,
            status = status,
            inGame = true,
            sessionActive = active,
        )
    }
}
