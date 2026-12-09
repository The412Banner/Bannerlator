package com.winlator.star.ui.deck.settings

import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Download
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.Restore
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import com.winlator.star.core.neuralscale.NeuralScaleCache
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import com.winlator.star.R
import com.winlator.star.core.neuralscale.NeuralScaleEngine
import com.winlator.star.core.neuralscale.NeuralScaleKeys
import com.winlator.star.core.neuralscale.NeuralScaleSettings
import com.winlator.star.ui.deck.settings.SettingLevel.ADVANCED
import com.winlator.star.ui.deck.settings.SettingLevel.SIMPLE
import com.winlator.star.ui.neuralscale.NeuralScaleNpuState
import com.winlator.star.ui.neuralscale.NeuralScaleUi
import com.winlator.star.ui.neuralscale.NsText
import java.util.Locale

// The in-game upscaler (core.neuralscale) as rows of the Deck, Lab and XMB settings editors: the same settings, choices and
// greying as the Classic block (ui/neuralscale/NeuralScaleBlock.kt). A container keeps them in its form
// (ContainerDetailViewModel.neuralScale); a game stores each one it changes as its own extra (the ns* keys), which the
// launch reads before the container's. DeckNeuralScaleSection adds the NPU pack download and "Use container settings".

internal object NeuralScaleRows {
    const val PREFIX = "graphics.ns."
    const val ID_ENABLED = "graphics.ns.enabled"
    const val ID_ENGINE = "graphics.ns.engine"
    const val ID_USE_NPU = "graphics.ns.useNpu"
    const val ID_NPU_POWER = "graphics.ns.npuPower"
    const val ID_NPU_SYNC = "graphics.ns.npuSync"
    const val ID_SHARPNESS = "graphics.ns.sharpness"
    const val ID_GPU_SPOOF = "graphics.ns.gpuSpoof"

    /** The section's page items: the NPU pack download and "Use container settings". */
    const val EXTRA_DOWNLOAD = "ns-download"
    const val EXTRA_USE_CONTAINER = "ns-use-container"
    const val EXTRA_SIZES = "ns-sizes"
    const val EXTRA_PREP = "ns-prep"

    private val t = NsText.LAB

    private fun onOff(b: Boolean) = if (b) "1" else "0"

    /** A per-game value of [key], read through [normalize]; absent or empty follows the container. */
    private fun key(key: String, normalize: (String) -> String?) = GameBinding(
        keys = listOf(key),
        read = { e -> e.get(key)?.takeIf { it.isNotEmpty() }?.let(normalize) },
        write = { e, v -> e.put(key, v) },
    )

    private fun key10(key: String) = key(key) { if (it == "1" || it == "true") "1" else "0" }

    private fun vm(get: (NeuralScaleSettings) -> String, set: (NeuralScaleSettings, String) -> NeuralScaleSettings) =
        VmBinding(get = { _, vm -> get(vm.neuralScale) }, set = { _, vm, v -> vm.neuralScale = set(vm.neuralScale, v) })

    /** On or Auto: the engine rows apply. */
    private fun on(values: (String) -> String) = values(ID_ENABLED) != NeuralScaleSettings.MODE_OFF

    /** A stored upscaler value as the row's: "1", "0" or "auto". */
    private fun mode(v: String): String = when (v) {
        "1", "true" -> NeuralScaleSettings.MODE_ON
        "0", "false" -> NeuralScaleSettings.MODE_OFF
        else -> NeuralScaleSettings.MODE_AUTO
    }

    /** Why the NPU rows are greyed out for the engine shown, or null when they can be used. Starts the NPU check once. */
    private fun npuReason(env: SettingsEnv, values: (String) -> String): String? {
        NeuralScaleNpuState.ensure(env.context)
        return NeuralScaleUi.npuReason(NeuralScaleEngine.fromId(values(ID_ENGINE)), NeuralScaleNpuState.support, t)
    }

    fun defs(): List<SettingDef> {
        val group = t(R.string.neuralscale_title)
        return listOf(
            SettingDef(
                id = ID_ENABLED, category = "graphics", group = group, level = SIMPLE,
                label = t(R.string.neuralscale_enabled), tech = NeuralScaleKeys.ENABLED,
                control = { _, _ -> Control.Segmented(NeuralScaleUi.MODES.map { Opt(it, t(NeuralScaleUi.modeLabel(it))) }) },
                vm = vm({ it.mode }, { s, v -> s.withMode(mode(v)) }),
                game = key(NeuralScaleKeys.ENABLED) { mode(it) },
            ),
            SettingDef(
                id = ID_ENGINE, category = "graphics", group = group, level = SIMPLE,
                label = t(R.string.neuralscale_engine), tech = NeuralScaleKeys.ENGINE,
                control = { _, _ -> Control.Select(NeuralScaleUi.ENGINES.map { Opt(it.id, t(NeuralScaleUi.engineLabel(it))) }) },
                vm = vm({ it.engine.id }, { s, v -> s.copy(engine = NeuralScaleEngine.fromId(v)) }),
                game = key(NeuralScaleKeys.ENGINE) { NeuralScaleEngine.fromId(it).id },
                visible = { _, values -> on(values) },
            ),
            SettingDef(
                id = ID_USE_NPU, category = "graphics", group = group, level = SIMPLE,
                label = t(R.string.neuralscale_use_npu), tech = NeuralScaleKeys.USE_NPU,
                control = { _, _ -> Control.Toggle },
                vm = vm({ onOff(it.useNpu) }, { s, v -> s.copy(useNpu = v == "1") }),
                game = key10(NeuralScaleKeys.USE_NPU),
                visible = { _, values -> on(values) },
                disabled = { env, values -> npuReason(env, values) },
            ),
            SettingDef(
                id = ID_NPU_POWER, category = "graphics", group = group, level = ADVANCED,
                label = t(R.string.neuralscale_npu_power), tech = NeuralScaleKeys.NPU_POWER,
                control = { _, _ -> Control.Segmented(NeuralScaleUi.POWERS.map { Opt(it, t(NeuralScaleUi.powerLabel(it))) }) },
                vm = vm({ it.npuPower }, { s, v -> s.copy(npuPower = v) }),
                game = key(NeuralScaleKeys.NPU_POWER) { it.takeIf { v -> v in NeuralScaleSettings.POWERS } },
                visible = { _, values -> on(values) },
                disabled = { env, values -> npuReason(env, values) },
            ),
            SettingDef(
                id = ID_NPU_SYNC, category = "graphics", group = group, level = ADVANCED,
                label = t(R.string.neuralscale_npu_sync), tech = NeuralScaleKeys.NPU_SYNC,
                control = { _, _ -> Control.Segmented(NeuralScaleUi.SYNCS.map { Opt(it, t(NeuralScaleUi.syncLabel(it))) }) },
                vm = vm({ it.npuSync }, { s, v -> s.copy(npuSync = v) }),
                game = key(NeuralScaleKeys.NPU_SYNC) { it.takeIf { v -> v in NeuralScaleUi.SYNCS } },
                visible = { _, values -> on(values) },
                disabled = { env, values -> npuReason(env, values) },
            ),
            SettingDef(
                id = ID_SHARPNESS, category = "graphics", group = group, level = ADVANCED,
                label = t(R.string.neuralscale_sharpness), tech = NeuralScaleKeys.SHARPNESS,
                control = { _, _ ->
                    Control.Slider(0f, 100f, 5f, display = { "${it.toInt()}" }, encode = { String.format(Locale.ENGLISH, "%d", it.toInt()) })
                },
                vm = vm({ it.sharpness.toString() }, { s, v -> v.toFloatOrNull()?.let { f -> s.copy(sharpness = f.toInt().coerceIn(0, 100)) } ?: s }),
                game = key(NeuralScaleKeys.SHARPNESS) { it.trim().toFloatOrNull()?.toInt()?.coerceIn(0, 100)?.toString() },
                visible = { _, values -> on(values) },
            ),
            SettingDef(
                id = ID_GPU_SPOOF, category = "graphics", group = group, level = ADVANCED,
                label = t(R.string.neuralscale_gpu_spoof), tech = NeuralScaleKeys.GPU_SPOOF,
                control = { _, _ -> Control.Toggle },
                vm = vm({ onOff(it.gpuSpoof) }, { s, v -> s.copy(gpuSpoof = v == "1") }),
                game = key10(NeuralScaleKeys.GPU_SPOOF),
                visible = { _, values -> on(values) },
            ),
        )
    }

    val IDS: List<String> = listOf(ID_ENABLED, ID_ENGINE, ID_USE_NPU, ID_NPU_POWER, ID_NPU_SYNC, ID_SHARPNESS, ID_GPU_SPOOF)
}

/**
 * The upscaler rows' extras on the Graphics page: the output size and the render sizes of the games' quality modes (from the
 * draft's Game resolution), the NPU pack download while the device needs it, and on a game's page "Use container settings"
 * while the game has values of its own (it resets every upscaler row in the draft; Save keeps it).
 */
internal class DeckNeuralScaleSection(
    val env: SettingsEnv,
    val source: SettingsSource,
) : DeckSection {
    private val access = DefAccess(source)
    private val t = NsText.LAB

    private fun applies(): Boolean =
        env.scope != EditorScope.APP && env.world == World.WINE && access.def(NeuralScaleRows.ID_ENABLED) != null

    override fun extras(): Map<String, CategoryExtra> {
        if (!applies()) return emptyMap()
        return mapOf("graphics" to CategoryExtra(bottom = ::items))
    }

    private fun ownValues(): List<SettingDef> =
        NeuralScaleRows.IDS.mapNotNull { access.def(it) }.filter { source.origin(it) == Origin.SET_HERE }

    private fun items(): List<PageExtra> {
        val on = access.value(NeuralScaleRows.ID_ENABLED) != NeuralScaleSettings.MODE_OFF
        val lines = mutableListOf<@Composable () -> Unit>()
        val keys = mutableListOf<String>()
        val sizes = if (on) NeuralScaleUi.resolutionLines(access.value("display.resolution"), t) else emptyList()
        if (sizes.size == 2) {
            keys += NeuralScaleRows.EXTRA_SIZES
            val line: @Composable () -> Unit = { DeckLine(label = sizes[0], hint = sizes[1]) }
            lines += line
        }
        if (on && NeuralScaleUi.downloadShown(NeuralScaleSettings(enabled = true), allowDownload = true)) {
            keys += NeuralScaleRows.EXTRA_DOWNLOAD
            val line: @Composable () -> Unit = {
                val busy = NeuralScaleNpuState.progress != null
                val err = NeuralScaleNpuState.error
                DeckLine(
                    label = NeuralScaleUi.downloadLabel(env.context, t),
                    hint = if (!busy && err != null) t(R.string.neuralscale_npu_download_failed, err) else null,
                    icon = Icons.Filled.Download,
                    enabled = !busy,
                    error = !busy && err != null,
                    onClick = { NeuralScaleNpuState.download(env.context) },
                )
            }
            lines += line
        }
        if (on && access.value(NeuralScaleRows.ID_USE_NPU) == "1" && NeuralScaleNpuState.support?.usable == true) {
            keys += NeuralScaleRows.EXTRA_PREP
            val line: @Composable () -> Unit = {
                var prep by remember { mutableStateOf<NeuralScaleCache.PrepState?>(null) }
                LaunchedEffect(Unit) {
                    val app = env.context.applicationContext
                    while (true) {
                        prep = withContext(Dispatchers.IO) { runCatching { NeuralScaleCache.state(app) }.getOrNull() }
                        delay(if (prep?.running != null) 250 else 1000)
                    }
                }
                DeckLine(
                    label = NeuralScaleUi.prepLabel(prep, t),
                    hint = if (prep?.running != null) NeuralScaleUi.prepButtonText(prep, t) else null,
                    icon = Icons.Filled.Memory,
                    enabled = prep?.running == null,
                    onClick = { NeuralScaleCache.prepare(env.context) },
                )
            }
            lines += line
        }
        if (env.scope == EditorScope.GAME && ownValues().isNotEmpty()) {
            keys += NeuralScaleRows.EXTRA_USE_CONTAINER
            val line: @Composable () -> Unit = {
                DeckLine(
                    label = t(R.string.neuralscale_use_container),
                    icon = Icons.Filled.Restore,
                    onClick = { ownValues().forEach { source.reset(it) } },
                )
            }
            lines += line
        }
        // A card each: Lab shows each one on a page of its own.
        return lines.mapIndexed { i, line -> PageExtra(keys[i]) { GroupCard(first = true, last = true, highlight = false) { line() } } }
    }

    @Composable
    override fun Dialogs() {
        if (!applies()) return
        LaunchedEffect(Unit) { NeuralScaleNpuState.ensure(env.context) }
    }
}
