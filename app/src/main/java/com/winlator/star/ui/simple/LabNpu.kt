package com.winlator.star.ui.simple

import android.os.Build
import android.view.KeyEvent
import androidx.activity.compose.BackHandler
import androidx.compose.foundation.ScrollState
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ChevronLeft
import androidx.compose.material.icons.filled.ChevronRight
import androidx.compose.material.icons.filled.DeveloperBoard
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.SliderDefaults
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberUpdatedState
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.snapshots.SnapshotStateMap
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.input.InputMode
import androidx.compose.ui.input.key.onKeyEvent
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalInputModeManager
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.viewmodel.compose.viewModel
import androidx.navigation.NavGraphBuilder
import androidx.navigation.compose.composable
import com.winlator.star.R
import com.winlator.star.container.Shortcut
import com.winlator.star.core.FileUtils
import com.winlator.star.core.WinePath
import com.winlator.star.core.neuralscale.NeuralScale
import com.winlator.star.core.neuralscale.NeuralScaleCache
import com.winlator.star.core.neuralscale.NeuralScaleControl
import com.winlator.star.core.neuralscale.NeuralScaleGameScan
import com.winlator.star.core.neuralscale.NeuralScaleKeys
import com.winlator.star.core.neuralscale.NeuralScaleLive
import com.winlator.star.core.neuralscale.NeuralScaleSettings
import com.winlator.star.core.neuralscale.NeuralScaleStatus
import com.winlator.star.core.neuralscale.NpuState
import com.winlator.star.core.neuralscale.NpuSupport
import com.winlator.star.deviceinfo.SocNames
import com.winlator.star.ui.deck.LocalDeckActions
import com.winlator.star.ui.deck.SoraFamily
import com.winlator.star.ui.deck.settings.ClassicEditorStart
import com.winlator.star.ui.deck.settings.DeckSettingsRoutes
import com.winlator.star.ui.neuralscale.NeuralScaleBlock
import com.winlator.star.ui.neuralscale.NeuralScaleNpuState
import com.winlator.star.ui.neuralscale.NeuralScaleUi
import com.winlator.star.ui.neuralscale.NsOverride
import com.winlator.star.ui.neuralscale.NsRowKit
import com.winlator.star.ui.neuralscale.NsText
import com.winlator.star.ui.screens.ShortcutsViewModel
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext
import java.util.Locale
import java.util.concurrent.ConcurrentHashMap

// Lab's NPU page, like DroidDeck's More › NPU (Droid-Deck/DroidDeck PR #4287, NpuPage.kt): the device's NPU and every
// game's in-game upscaler (core.neuralscale) in one place. Overview: this device (chip, Hexagon NPU, its state, the NPU
// files, Prepare NPU), the game running now and how many games upscale. Games: a card per game, filtered by state, with an
// on / off switch (only a game whose folder ships DLSS, XeSS or FSR files can be switched on). A game's page: its upscaler
// settings (the shared NeuralScaleBlock, saved for that game) and its state, Game settings (its NPU tab) and Reset.
// L2 / R2 switch the tabs, on a game's page the previous / next game (LB / RB stay the app's section keys); B goes back; X switches a game card on or off.

internal object LabNpuRoutes {
    const val PAGE = "lab_npu"
}

internal fun NavGraphBuilder.labNpuRoutes(open: (String) -> Unit, @Suppress("UNUSED_PARAMETER") back: () -> Unit) {
    composable(LabNpuRoutes.PAGE) { LabNpuPage(onNavigate = open) }
}

/** What a game's folder ships (NeuralScaleGameScan, the upscaler's Auto check), read once per game while the app runs. */
internal object LabNpuScan {
    /** [found] null: the game's folder was not found (a .lnk, a drive letter that is not mapped, a game not on the device). */
    class Result(val found: NeuralScaleGameScan.Found?)

    private val cache = ConcurrentHashMap<String, Result>()

    fun key(s: Shortcut): String = s.file.path + "|" + s.path

    fun cached(s: Shortcut): Result? = cache[key(s)]

    /** Off the main thread: up to 1.5 s for a game on an SD card or a NAS. The same folder the launch checks. */
    fun scan(s: Shortcut): Result = cache.getOrPut(key(s)) {
        val dir = runCatching {
            val exe = s.path
            if (exe.isNullOrEmpty() || exe.endsWith(".lnk", ignoreCase = true)) null
            else WinePath.resolveAndroidPath(s.container, FileUtils.getDirname(exe))?.takeIf { it.isDirectory }
        }.getOrNull()
        Result(dir?.let { runCatching { NeuralScaleGameScan.scan(listOf(it)) }.getOrDefault(NeuralScaleGameScan.NONE) })
    }

    /** Forgets the games whose folder was not found (it may be there now). */
    fun forgetMissing() {
        cache.entries.removeIf { it.value.found == null }
    }
}

/** "Games · 7": a tab or filter with its count. */
internal fun counted(label: String, n: Int): String = "$label · $n"

/** "DLSS · XeSS · FSR": what the scan found. */
internal fun foundLabel(f: NeuralScaleGameScan.Found): String =
    listOfNotNull("DLSS".takeIf { f.dlss }, "XeSS".takeIf { f.xess }, "FSR".takeIf { f.fsr }).joinToString(" · ")

/** The games the page lists: Wine games that are on the device (the Windows Steam client and Xbox games not downloaded left out). */
internal fun npuGames(all: List<Shortcut>): List<Shortcut> = all.filter {
    com.winlator.star.ui.screens.isWineEntry(it) &&
        !com.winlator.star.store.WindowsSteamClient.isWindowsSteamShortcut(it) &&
        !com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(it)
}.distinctBy { it.file.path }.sortedBy { LabTitles.of(it).lowercase(Locale.ROOT) }

/**
 * Changes [s]'s extras and saves them: on a copy read from its file just now (another page may have saved it since this
 * list was read, and saveData writes every extra it holds), then on [s] itself so the page shows the change.
 */
private fun writeExtras(s: Shortcut, change: (Shortcut) -> Unit) {
    val fresh = runCatching { Shortcut(s.container, s.file) }.getOrNull()
    if (fresh != null) {
        change(fresh)
        runCatching { fresh.saveData() }
    }
    change(s)
    if (fresh == null) runCatching { s.saveData() }
}

/** Switches a game's upscaler on (Auto) or off: its own ENABLED value, saved. Lab's switch and the XMB NPU tab's share it. */
internal fun setNpuGameOn(s: Shortcut, on: Boolean) =
    writeExtras(s) { sc -> sc.putExtra(NeuralScaleKeys.ENABLED, if (on) NeuralScaleKeys.ENABLED_AUTO else NeuralScaleSettings.MODE_OFF) }

/** Reset upscaler: the game's upscaler is switched off and saved. Lab's game page and the XMB NPU tab share it. */
internal fun resetNpuGame(s: Shortcut) =
    writeExtras(s) { sc -> sc.putExtra(NeuralScaleKeys.ENABLED, NeuralScaleSettings.MODE_OFF) }

/** The game folders' scans, one after another for [games] (cached for the app's run; a folder not found is looked for again). */
@Composable
internal fun rememberNpuScans(games: List<Shortcut>, tick: Int): SnapshotStateMap<String, LabNpuScan.Result> {
    val scans = remember { mutableStateMapOf<String, LabNpuScan.Result>() }
    LaunchedEffect(Unit) { LabNpuScan.forgetMissing() }
    LaunchedEffect(games, tick) {
        for (g in games) {
            val k = LabNpuScan.key(g)
            if (scans.containsKey(k) && scans[k]?.found != null) continue
            scans[k] = LabNpuScan.cached(g) ?: withContext(Dispatchers.IO) { LabNpuScan.scan(g) }
        }
    }
    return scans
}

/** The game running with the upscaler now (its path, null when none) and the layer's live status for it. */
internal data class NpuLive(val path: String?, val status: NeuralScaleStatus?)

/** [NpuLive], read once a second while the page is shown. */
@Composable
internal fun rememberNpuLive(): NpuLive {
    val app = LocalContext.current.applicationContext
    var live by remember { mutableStateOf(NpuLive(null, null)) }
    LaunchedEffect(Unit) {
        while (true) {
            val (p, st) = withContext(Dispatchers.IO) {
                runCatching { NeuralScaleLive.sessionGame(app) to NeuralScaleLive.status(app) }.getOrDefault(null to null)
            }
            live = NpuLive(p, st?.takeIf { p != null })
            delay(1000)
        }
    }
    return live
}

/** Saves the upscaler keys [next] changes from [prev] for the game; the keys it leaves keep following the container. */
private fun saveChanged(s: Shortcut, prev: NeuralScaleSettings, next: NeuralScaleSettings) {
    val before = prev.toExtras()
    val changed = next.toExtras().filter { (k, v) -> before[k] != v }
    if (changed.isNotEmpty()) writeExtras(s) { sc -> changed.forEach { (k, v) -> sc.putExtra(k, v) } }
}

internal enum class GState { RUNNING, ACTIVE, OFF, NO_UPSCALER, NOT_FOUND, CHECKING }

internal fun stateOf(settings: NeuralScaleSettings, scan: LabNpuScan.Result?, running: Boolean): GState {
    val found = scan?.found
    return when {
        running -> GState.RUNNING
        scan == null -> GState.CHECKING
        found == null -> GState.NOT_FOUND
        !found.any -> GState.NO_UPSCALER
        !settings.onOrAuto -> GState.OFF
        else -> GState.ACTIVE
    }
}

private const val TAB_OVERVIEW = 0
private const val TAB_GAMES = 1
private const val F_ALL = "all"
private const val F_ACTIVE = "active"
private const val F_OFF = "off"
private const val F_CANT = "cant"

private val GoodColor = Color(0xFF2EB872)
private val WarnColor = Color(0xFFE0A526)

/** "AYN Odin3 Portal": maker and model, the maker left out when the model already starts with it (as DroidDeck's page). */
internal fun npuDeviceName(): String {
    val maker = Build.MANUFACTURER.orEmpty().trim()
    val model = Build.MODEL.orEmpty().trim()
    if (maker.isEmpty() || model.startsWith(maker, ignoreCase = true)) return model
    return (if (maker.length <= 3) maker.uppercase(Locale.ROOT) else maker.replaceFirstChar { it.titlecase(Locale.ROOT) }) + " " + model
}

/** The NPU's state in a word or two, with its colour: Ready, Needs the NPU pack, Switched off, Not supported. */
@Composable
internal fun npuStateText(npu: NpuSupport?): Pair<String, Color> = when {
    npu == null -> L("Checking…") to SimpleMuted
    npu.usable -> L("Ready") to GoodColor
    npu.state == NpuState.PACK_NEEDED -> NsText.LAB(R.string.neuralscale_npu_pack_needed) to WarnColor
    npu.htpArch != null -> L("Switched off") to WarnColor
    else -> NsText.LAB(R.string.neuralscale_runtime_not_supported) to SimpleMuted
}

/** The device's NPU as the page and Home's tile show it, read off the main thread again every few seconds while shown. */
@Composable
internal fun rememberLabNpu(tick: Int = 0): NpuSupport? {
    val context = LocalContext.current
    val app = context.applicationContext
    LaunchedEffect(Unit) { NeuralScaleNpuState.ensure(app) }
    var npu by remember { mutableStateOf(NeuralScaleNpuState.support) }
    val idle = NeuralScaleNpuState.progress == null
    LaunchedEffect(tick, idle, NeuralScaleNpuState.support) {
        while (true) {
            val now = withContext(Dispatchers.IO) { runCatching { NeuralScale.npuSupport(app) }.getOrNull() }
            if (now != null) {
                // The settings rows read NeuralScaleNpuState: tell it when the NPU was switched on or off since its check.
                val known = NeuralScaleNpuState.support
                if (idle && known != null && (known.state != now.state || known.htpArch != now.htpArch)) NeuralScaleNpuState.recheck(app)
                npu = now
            }
            delay(5000)
        }
    }
    return npu
}

@Composable
private fun NpuPill(text: String, color: Color) {
    Text(
        text.uppercase(), color = color, fontSize = 11.sp, fontWeight = FontWeight.ExtraBold, letterSpacing = 0.6.sp, maxLines = 1,
        modifier = Modifier.background(color.copy(alpha = 0.16f), SimpleShape).padding(horizontal = 8.dp, vertical = 3.dp),
    )
}

@Composable
private fun GamePill(st: GState) {
    when (st) {
        GState.RUNNING -> NpuPill(L("Running"), GoodColor)
        GState.ACTIVE -> NpuPill(L("Active"), MaterialTheme.colorScheme.primary)
        GState.OFF -> NpuPill(L("Off"), SimpleMuted)
        GState.NO_UPSCALER -> NpuPill(L("No upscaler"), SimpleDim)
        GState.NOT_FOUND -> NpuPill(L("Files not found"), MaterialTheme.colorScheme.error)
        GState.CHECKING -> NpuPill(L("Checking…"), SimpleDim)
    }
}

/** A titled card: [title] over a Lab panel. */
@Composable
private fun NpuCard(title: String, content: @Composable ColumnScope.() -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Box(Modifier.padding(start = 4.dp, top = 6.dp)) { LabTileLabel(title) }
        Column(Modifier.fillMaxWidth().labPanel().padding(vertical = 4.dp), content = content)
    }
}

/** A line of a card that takes no focus: its label (and a line under it) left, [value] right. */
@Composable
private fun InfoRow(label: String, sub: String? = null, value: @Composable () -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().heightIn(min = 48.dp).padding(horizontal = 14.dp, vertical = 8.dp),
    ) {
        Column(Modifier.weight(1f)) {
            Text(label, color = SimpleInk, fontSize = 15.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (!sub.isNullOrBlank()) Text(sub, color = SimpleDim, fontSize = 12.sp, maxLines = 3, overflow = TextOverflow.Ellipsis)
        }
        Spacer(Modifier.width(10.dp))
        // At most ~60 % of the row, so a long value (the container and its Wine version) wraps instead of cutting the label.
        Box(Modifier.weight(1.5f, fill = false), contentAlignment = Alignment.CenterEnd) { value() }
    }
}

/** A card line the controller reaches: A or a tap runs [onClick]. */
@Composable
private fun TapRow(label: String, sub: String? = null, requester: FocusRequester? = null, onClick: () -> Unit, value: @Composable () -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().heightIn(min = 52.dp).labTile(onClick = onClick, requester = requester)
            .padding(horizontal = 14.dp, vertical = 8.dp),
    ) {
        Column(Modifier.weight(1f)) {
            Text(label, color = SimpleStrong, fontSize = 15.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (!sub.isNullOrBlank()) Text(sub, color = SimpleDim, fontSize = 12.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
        }
        Spacer(Modifier.width(10.dp))
        value()
    }
}

@Composable
private fun ValueText(text: String, dim: Boolean = false) {
    Text(
        text, color = if (dim) SimpleMuted else SimpleStrong, fontSize = 14.sp, fontWeight = FontWeight.SemiBold, maxLines = 2,
        overflow = TextOverflow.Ellipsis, textAlign = TextAlign.Start, modifier = Modifier.widthIn(max = 280.dp),
    )
}

/** A button's look inside a row that is itself the button (the row takes the focus and the press). */
@Composable
private fun ButtonLook(text: String, fill: Float? = null, enabled: Boolean = true) {
    val accent = MaterialTheme.colorScheme.primary
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.height(36.dp).widthIn(min = 120.dp).background(SimpleCard, SimpleShape).border(1.dp, SimpleLine, SimpleShape)
            .alpha(if (enabled) 1f else 0.5f),
    ) {
        if (fill != null) Box(Modifier.matchParentSize()) { Box(Modifier.fillMaxHeight().fillMaxWidth(fill.coerceIn(0f, 1f)).background(accent.copy(alpha = 0.55f))) }
        Text(text, color = SimpleStrong, fontSize = 13.sp, fontWeight = FontWeight.Bold, maxLines = 1, modifier = Modifier.padding(horizontal = 14.dp))
    }
}

/** Two columns only in landscape on a wide page; portrait is always one column (the Interface scale can make a portrait
 *  page more than 640 dp wide). */
@Composable
private fun npuTwoColumns(maxWidth: androidx.compose.ui.unit.Dp): Boolean =
    androidx.compose.ui.platform.LocalConfiguration.current.orientation == android.content.res.Configuration.ORIENTATION_LANDSCAPE &&
        maxWidth >= 640.dp

/** Two columns side by side when the page is wide enough (landscape), else one under the other (portrait). */
@Composable
private fun TwoColumns(first: @Composable ColumnScope.() -> Unit, second: @Composable ColumnScope.() -> Unit) {
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        if (npuTwoColumns(maxWidth)) Row(horizontalArrangement = Arrangement.spacedBy(14.dp), verticalAlignment = Alignment.Top) {
            Column(Modifier.weight(1.1f), verticalArrangement = Arrangement.spacedBy(10.dp), content = first)
            Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(10.dp), content = second)
        } else Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            first()
            second()
        }
    }
}

/** A tab or a filter: a chip the controller reaches (A picks it) and a finger taps. */
@Composable
private fun NpuChip(text: String, on: Boolean, requester: FocusRequester? = null, onClick: () -> Unit) {
    val accent = MaterialTheme.colorScheme.primary
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.heightIn(min = 38.dp)
            .background(if (on) accent.copy(alpha = 0.22f) else SimpleCard, SimpleShape)
            .border(1.dp, if (on) accent else SimpleLine, SimpleShape)
            .labTile(onClick = onClick, requester = requester)
            .padding(horizontal = 14.dp, vertical = 8.dp),
    ) {
        Text(text, color = if (on) SimpleStrong else SimpleMuted, fontSize = 13.sp, fontWeight = FontWeight.Bold, maxLines = 1)
    }
}

/**
 * Lab's NPU page. The games are the library's Wine games; their upscaler values are the same shortcut extras (ns*) the game
 * settings' NPU tab and the in-game menu save, a game keeping the container's for every value it does not set itself.
 */
@OptIn(ExperimentalLayoutApi::class)
@Composable
internal fun LabNpuPage(onNavigate: (String) -> Unit, vm: ShortcutsViewModel = viewModel()) {
    val context = LocalContext.current
    com.winlator.star.sound.PageSound()
    val shortcuts by vm.shortcuts.collectAsState(initial = SimpleSession.lastShortcuts)
    var resumeTick by remember { mutableIntStateOf(0) }
    OnResume { vm.refresh(); resumeTick++ }
    LaunchedEffect(shortcuts) { LabTitles.refresh(context, shortcuts) }
    val games = remember(shortcuts) { npuGames(shortcuts) }
    // Bumped by every save on this page: the games' values are read again from their (changed) shortcuts.
    var version by remember { mutableIntStateOf(0) }

    var tab by rememberSaveable { mutableIntStateOf(TAB_OVERVIEW) }
    var gameKey by rememberSaveable { mutableStateOf<String?>(null) }
    var filter by rememberSaveable { mutableStateOf(F_ALL) }

    val npu = rememberLabNpu(resumeTick)
    // The game folders, scanned one after another (cached for the app's run; a folder not found is looked for again).
    val scans = rememberNpuScans(games, resumeTick)
    // The game running with the upscaler now and the layer's live numbers, once a second.
    val live = rememberNpuLive()
    val livePath = live.path
    val liveStatus = live.status
    val settingsOf = remember(games, version, resumeTick) {
        games.associate { it.file.path to runCatching { NeuralScale.settingsFor(it.container, it) }.getOrDefault(NeuralScaleSettings.DEFAULT) }
    }
    val states = games.associate { g ->
        g.file.path to stateOf(settingsOf[g.file.path] ?: NeuralScaleSettings.DEFAULT, scans[LabNpuScan.key(g)], running = livePath == g.file.path)
    }
    val game = games.firstOrNull { it.file.path == gameKey }

    val inputMode = LocalInputModeManager.current
    val tabFocus = remember { listOf(FocusRequester(), FocusRequester()) }
    val cardFocus = remember { HashMap<String, FocusRequester>() }
    val pageTop = remember { FocusRequester() }
    // The controller's place after a tab, game or page change (touch keeps none).
    var focusAsk by remember { mutableStateOf<FocusRequester?>(null) }
    LaunchedEffect(focusAsk) {
        val r = focusAsk ?: return@LaunchedEffect
        delay(90)
        if (inputMode.inputMode == InputMode.Keyboard) runCatching { r.requestFocus() }
        focusAsk = null
    }
    LaunchedEffect(Unit) { delay(120); runCatching { (if (gameKey != null) pageTop else tabFocus[tab]).requestFocus() } }

    fun pickTab(t: Int) {
        if (t == tab && gameKey == null) return
        tab = t
        gameKey = null
        focusAsk = tabFocus[t]
    }
    fun openGame(path: String) {
        gameKey = path
        focusAsk = pageTop
    }
    fun closeGame() {
        val closed = gameKey
        gameKey = null
        focusAsk = closed?.let { cardFocus[it] }?.takeIf { tab == TAB_GAMES } ?: tabFocus[tab]
    }
    fun step(d: Int) {
        val g = gameKey
        if (g != null) {
            val i = games.indexOfFirst { it.file.path == g }
            if (i < 0 || games.isEmpty()) return
            gameKey = games[(i + d).mod(games.size)].file.path
            focusAsk = pageTop
        } else pickTab((tab + d).mod(2))
        com.winlator.star.sound.UiSounds.cue(com.winlator.star.sound.UiCue.TAB)
    }
    fun switchGame(s: Shortcut, on: Boolean) {
        setNpuGameOn(s, on)
        com.winlator.star.sound.toggleSound(on)
        version++
    }

    BackHandler(enabled = game != null || tab == TAB_GAMES) { if (game != null) closeGame() else pickTab(TAB_OVERVIEW) }

    // L2 / R2 through the shell as well (they then work wherever the controller's focus is).
    val deckActions = LocalDeckActions.current
    val stepNow = rememberUpdatedState<(Int) -> Unit> { d -> step(d) }
    val stepLabel = if (game != null) L("Game") else L("Tab")
    DisposableEffect(deckActions, stepLabel) {
        val f: (Int) -> Unit = { stepNow.value(it) }
        deckActions.subTab.value = f
        deckActions.subTabLabel.value = stepLabel
        onDispose { if (deckActions.subTab.value === f) deckActions.subTab.value = null }
    }
    val legend = buildList {
        add("B" to L("Back"))
        add("A" to if (game != null) L("Change") else L("Open"))
        if (game != null) add("◀▶" to L("Change"))
        if (game == null && tab == TAB_GAMES && inputMode.inputMode == InputMode.Keyboard) add("X" to L("On / off"))
        add("L2 R2" to stepLabel)
    }
    DisposableEffect(deckActions, legend) {
        deckActions.ownLegend.value = legend
        onDispose { if (deckActions.ownLegend.value === legend) deckActions.ownLegend.value = null }
    }

    val kit = remember { LabNsRows() }
    var confirmReset by remember { mutableStateOf<Shortcut?>(null) }

    BoxWithConstraints(
        Modifier.fillMaxSize().onPreviewKeyEvent { ev ->
            // L2 / R2: this page's tabs, or the previous / next game on a game's page (both the press and its release).
            val k = ev.nativeKeyEvent
            val d = when (k.keyCode) {
                KeyEvent.KEYCODE_BUTTON_L2, KeyEvent.KEYCODE_PAGE_UP -> -1
                KeyEvent.KEYCODE_BUTTON_R2, KeyEvent.KEYCODE_PAGE_DOWN -> 1
                else -> 0
            }
            if (d == 0) return@onPreviewKeyEvent false
            if (k.action == KeyEvent.ACTION_DOWN && k.repeatCount == 0) step(d)
            true
        },
    ) {
        val portrait = maxHeight > maxWidth
        val pad = if (portrait) 12.dp else 18.dp
        val scroll = remember(gameKey, tab) { ScrollState(0) }
        Column(
            verticalArrangement = Arrangement.spacedBy(10.dp),
            modifier = Modifier.fillMaxSize().verticalScroll(scroll).padding(start = pad, end = pad, top = 4.dp, bottom = pad + 12.dp),
        ) {
            Text("NPU", color = SimpleStrong, fontFamily = SoraFamily, fontWeight = FontWeight.ExtraBold, fontSize = 26.sp, maxLines = 1)
            if (game != null) {
                NpuGamePage(
                    game = game, games = games, kit = kit, version = version,
                    scan = scans[LabNpuScan.key(game)], state = states[game.file.path] ?: GState.CHECKING,
                    live = liveStatus?.takeIf { livePath == game.file.path }, top = pageTop,
                    onBack = { closeGame() }, onStep = { step(it) },
                    onSaved = { version++ },
                    onSettings = {
                        ClassicEditorStart.tab = L("NPU")
                        onNavigate(DeckSettingsRoutes.game(game.file.path))
                    },
                    onReset = { confirmReset = game },
                )
                return@Column
            }
            // The tabs: L2 Overview · Games R2.
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                if (!portrait) SimpleGlyph("L2")
                NpuChip(L("Overview"), tab == TAB_OVERVIEW, tabFocus[TAB_OVERVIEW]) { pickTab(TAB_OVERVIEW) }
                NpuChip(counted(L("Games"), games.size), tab == TAB_GAMES, tabFocus[TAB_GAMES]) { pickTab(TAB_GAMES) }
                if (!portrait) SimpleGlyph("R2")
            }
            val active = states.values.count { it == GState.ACTIVE || it == GState.RUNNING }
            val off = states.values.count { it == GState.OFF }
            if (tab == TAB_OVERVIEW) {
                NpuOverview(
                    npu = npu, liveGame = games.firstOrNull { it.file.path == livePath }, live = liveStatus,
                    active = active, off = off,
                    onOpen = { openGame(it) }, onGames = { pickTab(TAB_GAMES) },
                )
            } else {
                val cant = states.values.count { it == GState.NO_UPSCALER || it == GState.NOT_FOUND }
                FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    NpuChip(counted(L("All"), games.size), filter == F_ALL) { filter = F_ALL }
                    NpuChip(counted(L("Active"), active), filter == F_ACTIVE) { filter = F_ACTIVE }
                    NpuChip(counted(L("Off"), off), filter == F_OFF) { filter = F_OFF }
                    NpuChip(counted(L("Can't use"), cant), filter == F_CANT) { filter = F_CANT }
                }
                val shown = games.filter { g ->
                    val st = states[g.file.path]
                    when (filter) {
                        F_ACTIVE -> st == GState.ACTIVE || st == GState.RUNNING
                        F_OFF -> st == GState.OFF
                        F_CANT -> st == GState.NO_UPSCALER || st == GState.NOT_FOUND
                        else -> true
                    }
                }
                if (shown.isEmpty()) Text(L("Nothing here yet."), color = SimpleMuted, fontSize = 14.sp, modifier = Modifier.padding(8.dp))
                else NpuGameCards(
                    games = shown, settingsOf = settingsOf, states = states, scans = scans, npu = npu, cardFocus = cardFocus,
                    onOpen = { openGame(it) }, onSwitch = { s, on -> switchGame(s, on) },
                )
            }
        }
    }

    kit.Dialogs()
    confirmReset?.let { s ->
        SimpleConfirm(
            title = L("Reset upscaler"),
            body = L("The upscaler for %1\$s is switched off.", LabTitles.of(s)),
            danger = true,
            onDismiss = { confirmReset = null },
        ) {
            confirmReset = null
            resetNpuGame(s)
            version++
        }
    }
}

@Composable
private fun NpuOverview(
    npu: NpuSupport?, liveGame: Shortcut?, live: NeuralScaleStatus?, active: Int, off: Int,
    onOpen: (String) -> Unit, onGames: () -> Unit,
) {
    val accent = MaterialTheme.colorScheme.primary
    val chip by produceState("", Unit) { value = withContext(Dispatchers.IO) { runCatching { SocNames.label() }.getOrDefault("") } }
    TwoColumns(
        first = {
            NpuCard(L("This device")) {
                // The device: its details (the same as the top line's device name opens).
                Row(
                    verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(14.dp),
                    modifier = Modifier.fillMaxWidth().labTile(onClick = { LabDeviceDetails.open = true }).padding(14.dp),
                ) {
                    Box(contentAlignment = Alignment.Center, modifier = Modifier.size(48.dp).background(accent.copy(alpha = 0.14f), SimpleShape)) {
                        Icon(Icons.Filled.DeveloperBoard, contentDescription = null, tint = accent, modifier = Modifier.size(28.dp))
                    }
                    Column(Modifier.weight(1f)) {
                        Text(npuDeviceName(), color = SimpleStrong, fontSize = 16.sp, fontWeight = FontWeight.Bold, maxLines = 1, overflow = TextOverflow.Ellipsis)
                        if (chip.isNotEmpty()) Text(chip, color = SimpleMuted, fontSize = 13.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
                        Text(
                            npu?.htpArch?.let { NsText.LAB(R.string.neuralscale_npu_label, it) } ?: NsText.LAB(R.string.neuralscale_npu_unsupported),
                            color = SimpleMuted, fontSize = 13.sp, maxLines = 1,
                        )
                    }
                }
                SimpleRowDivider()
                val (stateText, stateColor) = npuStateText(npu)
                // Switched off or not usable: why (the Odin 3 Portal's says how to switch it on).
                InfoRow(L("Status"), sub = npu?.takeIf { !it.usable && it.state != NpuState.PACK_NEEDED }?.label) { NpuPill(stateText, stateColor) }
                NpuFilesRows(npu)
            }
        },
        second = {
            NpuCard(L("Now")) {
                if (liveGame == null) InfoRow(L("Running now")) { ValueText(L("No game"), dim = true) }
                else TapRow(
                    LabTitles.of(liveGame), sub = NeuralScaleUi.statusLine(live, NsText.LAB),
                    onClick = { onOpen(liveGame.file.path) },
                ) { NpuPill(L("Running"), GoodColor) }
            }
            NpuCard(L("Upscaling")) {
                InfoRow(L("Active")) { ValueText("$active") }
                SimpleRowDivider()
                InfoRow(L("Off")) { ValueText("$off") }
                SimpleRowDivider()
                TapRow(L("Games"), onClick = onGames) { ButtonLook(L("Manage")) }
            }
        },
    )
}

/** The NPU files (the phone's own, or the NPU pack: ready, or its download) and Prepare NPU while the NPU can run. */
@Composable
private fun NpuFilesRows(npu: NpuSupport?) {
    val context = LocalContext.current
    val app = context.applicationContext
    val text = NsText.LAB
    when (npu?.state) {
        NpuState.SYSTEM -> { SimpleRowDivider(); InfoRow(L("NPU files")) { ValueText(text(R.string.neuralscale_runtime_system)) } }
        NpuState.PACK_READY -> { SimpleRowDivider(); InfoRow(L("NPU files")) { ValueText(L("Ready")) } }
        NpuState.PACK_NEEDED -> {
            SimpleRowDivider()
            val busy = NeuralScaleNpuState.progress
            val err = NeuralScaleNpuState.error
            TapRow(
                L("NPU files"),
                sub = if (busy == null && err != null) text(R.string.neuralscale_npu_download_failed, err) else null,
                onClick = { if (busy == null) NeuralScaleNpuState.download(app) },
            ) {
                val size = NeuralScaleNpuState.packSize?.let { android.text.format.Formatter.formatShortFileSize(context, it) }
                val download = L("Download")
                ButtonLook(if (busy != null) "${(busy * 100).toInt()} %" else if (size != null) "$download · $size" else download, fill = busy)
            }
        }
        else -> Unit
    }
    if (npu?.usable == true) {
        var prep by remember { mutableStateOf<NeuralScaleCache.PrepState?>(null) }
        LaunchedEffect(Unit) {
            while (true) {
                prep = withContext(Dispatchers.IO) { runCatching { NeuralScaleCache.state(app) }.getOrNull() }
                delay(if (prep?.running != null) 250 else 1000)
            }
        }
        SimpleRowDivider()
        val p = prep
        TapRow(NeuralScaleUi.prepLabel(p, text), onClick = { if (p?.running == null) NeuralScaleCache.prepare(app) }) {
            ButtonLook(NeuralScaleUi.prepButtonText(p, text), fill = NeuralScaleUi.prepProgress(p), enabled = p?.running == null)
        }
    }
}

@Composable
private fun NpuGameCards(
    games: List<Shortcut>, settingsOf: Map<String, NeuralScaleSettings>, states: Map<String, GState>,
    scans: Map<String, LabNpuScan.Result>, npu: NpuSupport?, cardFocus: HashMap<String, FocusRequester>,
    onOpen: (String) -> Unit, onSwitch: (Shortcut, Boolean) -> Unit,
) {
    BoxWithConstraints(Modifier.fillMaxWidth()) {
        val columns = if (npuTwoColumns(maxWidth)) 2 else 1
        Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
            for (row in games.chunked(columns)) {
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp), modifier = Modifier.fillMaxWidth()) {
                    for (g in row) {
                        val path = g.file.path
                        val s = settingsOf[path] ?: NeuralScaleSettings.DEFAULT
                        val st = states[path] ?: GState.CHECKING
                        val found = scans[LabNpuScan.key(g)]?.found
                        // A game whose folder has no DLSS / XeSS / FSR files can only be switched off.
                        val canSwitch = s.onOrAuto || found?.any == true
                        NpuGameCard(
                            game = g, line = gameLine(s, st, found, npu), state = st, on = s.onOrAuto, canSwitch = canSwitch,
                            requester = cardFocus.getOrPut(path) { FocusRequester() },
                            modifier = Modifier.weight(1f),
                            onOpen = { onOpen(path) },
                            onSwitch = { if (canSwitch) onSwitch(g, !s.onOrAuto) },
                        )
                    }
                    if (row.size < columns) Spacer(Modifier.weight(1f))
                }
            }
        }
    }
}

/** A card's line: what it upscales with ("FSR 4.1 Lite (NPU) · Auto"), else what its folder ships. */
internal fun gameLine(s: NeuralScaleSettings, st: GState, found: NeuralScaleGameScan.Found?, npu: NpuSupport?): String = when (st) {
    GState.ACTIVE, GState.RUNNING ->
        NeuralScaleControl.engineLabel(s.backendId(npu?.usable == true), null) + " · " + NsText.LAB(NeuralScaleUi.modeLabel(s.mode))
    GState.NOT_FOUND -> L("Game folder not found")
    GState.CHECKING -> ""
    else -> found?.let { foundLabel(it) }.orEmpty()
}

@Composable
private fun NpuGameCard(
    game: Shortcut, line: String, state: GState, on: Boolean, canSwitch: Boolean, requester: FocusRequester,
    modifier: Modifier, onOpen: () -> Unit, onSwitch: () -> Unit,
) {
    Row(
        verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp),
        modifier = modifier.labPanel().labTile(onClick = onOpen, onMenu = onSwitch, requester = requester)
            .padding(start = 8.dp, end = 10.dp, top = 8.dp, bottom = 8.dp),
    ) {
        LabWideCard(game, Modifier.width(92.dp).height(52.dp), title = false)
        Column(Modifier.weight(1f)) {
            Text(LabTitles.of(game), color = SimpleStrong, fontSize = 14.5.sp, fontWeight = FontWeight.Bold, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (line.isNotEmpty()) Text(line, color = SimpleMuted, fontSize = 12.5.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            Spacer(Modifier.height(4.dp))
            GamePill(state)
        }
        // The switch takes a tap of its own; the controller's X does the same on the card.
        Box(Modifier.alpha(if (canSwitch) 1f else 0.35f).simpleTap(onSwitch).padding(4.dp)) { LabSwitch(on) }
    }
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NpuGamePage(
    game: Shortcut, games: List<Shortcut>, kit: LabNsRows, version: Int,
    scan: LabNpuScan.Result?, state: GState, live: NeuralScaleStatus?, top: FocusRequester,
    onBack: () -> Unit, onStep: (Int) -> Unit, onSaved: () -> Unit, onSettings: () -> Unit, onReset: () -> Unit,
) {
    val context = LocalContext.current
    val app = context.applicationContext
    val path = game.file.path
    val settings = remember(path, version) { runCatching { NeuralScale.settingsFor(game.container, game) }.getOrDefault(NeuralScaleSettings.DEFAULT) }
    val overridden = remember(path, version) { runCatching { NeuralScale.shortcutOverrides(game) }.getOrDefault(false) }
    val lastOutput by produceState<String?>(null, path, live == null) {
        value = withContext(Dispatchers.IO) { runCatching { NeuralScaleLive.lastOutput(app, path) }.getOrNull() }
    }
    // Back with the game's name; in portrait (touch) also the previous / next game, as L2 / R2.
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.weight(1f, fill = false).heightIn(min = 40.dp).background(SimpleCard, SimpleShape).border(1.dp, SimpleLine, SimpleShape)
                .labTile(onClick = onBack, requester = top).padding(start = 8.dp, end = 14.dp),
        ) {
            Icon(Icons.Filled.ChevronLeft, contentDescription = L("Back"), tint = SimpleStrong, modifier = Modifier.size(22.dp))
            Spacer(Modifier.width(4.dp))
            Text(LabTitles.of(game), color = SimpleStrong, fontSize = 14.sp, fontWeight = FontWeight.Bold, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
        if (games.size > 1) {
            StepButton(Icons.Filled.ChevronLeft, L("Previous")) { onStep(-1) }
            StepButton(Icons.Filled.ChevronRight, L("Next")) { onStep(1) }
        }
    }
    TwoColumns(
        first = {
            NpuCard(NsText.LAB(R.string.neuralscale_enabled)) {
                NeuralScaleBlock(
                    settings = settings,
                    onChange = { next ->
                        saveChanged(game, settings, next)
                        onSaved()
                    },
                    kit = kit,
                    text = NsText.LAB,
                    override = NsOverride(overridden) {
                        writeExtras(game) { sc -> NeuralScaleKeys.ALL.forEach { sc.putExtra(it, null) } }
                        onSaved()
                    },
                    allowDownload = true,
                    commitOnFinish = true,
                    screenSize = remember(path) { runCatching { game.getExtra("screenSize", game.container.getScreenSize()) }.getOrNull() },
                )
            }
        },
        second = {
            NpuCard(L("Status")) {
                InfoRow(L("State")) { GamePill(state) }
                if (live != null) {
                    SimpleRowDivider()
                    InfoRow(L("Running now"), sub = NeuralScaleUi.statusLine(live, NsText.LAB)) { }
                }
                SimpleRowDivider()
                val found = scan?.found
                InfoRow(L("Game has")) {
                    when {
                        scan == null -> ValueText(L("Checking…"), dim = true)
                        found == null -> ValueText(L("Game folder not found"), dim = true)
                        !found.any -> ValueText(L("None found"), dim = true)
                        else -> ValueText(foundLabel(found))
                    }
                }
                SimpleRowDivider()
                InfoRow(L("Last output")) {
                    val out = lastOutput
                    if (out != null) ValueText(NeuralScaleUi.sizeLabel(out)) else ValueText(L("Not run yet"), dim = true)
                }
                SimpleRowDivider()
                InfoRow(L("Container")) {
                    ValueText(listOf(game.container.name, game.container.wineVersion).filter { !it.isNullOrBlank() }.joinToString("\n"))
                }
            }
            FlowRow(horizontalArrangement = Arrangement.spacedBy(10.dp), verticalArrangement = Arrangement.spacedBy(10.dp), modifier = Modifier.padding(top = 4.dp)) {
                LabButton(L("Game settings"), onClick = onSettings)
                if (settings.onOrAuto) LabButton(L("Reset upscaler"), danger = true, onClick = onReset)
            }
        },
    )
}

/** A previous / next arrow for touch (the controller has L2 / R2): not a D-pad stop. */
@Composable
private fun StepButton(icon: androidx.compose.ui.graphics.vector.ImageVector, label: String, onClick: () -> Unit) {
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier.size(40.dp).background(SimpleCard, SimpleShape).border(1.dp, SimpleLine, SimpleShape)
            .focusProperties { canFocus = false }.simpleTap(onClick),
    ) { Icon(icon, contentDescription = label, tint = SimpleInk, modifier = Modifier.size(22.dp)) }
}

/** A choice the page shows as a list (the engine): its title, (value, label) pairs, the current value. */
private class NsPick(val title: String, val options: List<Pair<String, String>>, val selected: String, val onSelect: (String) -> Unit)

/**
 * The upscaler block's rows (ui/neuralscale/NeuralScaleBlock.kt) in Lab's look: each row takes the controller's focus (A
 * changes or opens it, ◀ ▶ step a choice or the sharpness), a short choice shows its values to tap, a longer one opens a
 * Lab list, the sharpness has a slider for touch.
 */
private class LabNsRows : NsRowKit {
    var pick by mutableStateOf<NsPick?>(null)

    @Composable
    fun Dialogs() {
        val p = pick ?: return
        SimpleActionSheet(
            title = p.title,
            actions = p.options.map { (v, l) -> MenuAction(if (v == p.selected) "$l  ✓" else l, { p.onSelect(v) }) },
            onDismiss = { pick = null },
        ) { a -> pick = null; a.run() }
    }

    @Composable
    private fun RowLine(label: String, reason: String?, enabled: Boolean, onClick: () -> Unit, onStep: ((Int) -> Unit)? = null, below: Boolean = false, value: @Composable RowScope.() -> Unit) {
        val row = Modifier.fillMaxWidth().heightIn(min = 52.dp)
            .then(
                if (onStep == null || !enabled) Modifier
                else Modifier.onKeyEvent { ev ->
                    val k = ev.nativeKeyEvent
                    val d = when (k.keyCode) { KeyEvent.KEYCODE_DPAD_LEFT -> -1; KeyEvent.KEYCODE_DPAD_RIGHT -> 1; else -> 0 }
                    if (d == 0) false else { if (k.action == KeyEvent.ACTION_DOWN) onStep(d); true }
                },
            )
            .labTile(onClick = { if (enabled) onClick() })
            .padding(horizontal = 14.dp, vertical = 8.dp)
        val labelBlock: @Composable () -> Unit = {
            Text(label, color = if (enabled) SimpleStrong else SimpleDim, fontSize = 15.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (!reason.isNullOrBlank()) Text(reason, color = SimpleDim, fontSize = 12.sp, maxLines = 3, overflow = TextOverflow.Ellipsis)
        }
        if (below) Column(row, verticalArrangement = Arrangement.spacedBy(6.dp)) {
            labelBlock()
            Row(Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End, verticalAlignment = Alignment.CenterVertically) { value() }
        }
        else Row(row, verticalAlignment = Alignment.CenterVertically) {
            Column(Modifier.weight(1f)) { labelBlock() }
            Spacer(Modifier.width(10.dp))
            value()
        }
    }

    @Composable
    override fun Toggle(id: String, label: String, checked: Boolean, enabled: Boolean, reason: String?, onChange: (Boolean) -> Unit) =
        RowLine(label, reason, enabled, onClick = { onChange(!checked); com.winlator.star.sound.toggleSound(!checked) }) {
            Box(Modifier.alpha(if (enabled) 1f else 0.4f)) { LabSwitch(checked) }
        }

    @Composable
    override fun Choice(id: String, label: String, options: List<Pair<String, String>>, selected: String, enabled: Boolean, reason: String?, onSelect: (String) -> Unit) {
        val i = options.indexOfFirst { it.first == selected }
        val stepBy: (Int) -> Unit = { d ->
            if (options.isNotEmpty()) onSelect(options[((if (i < 0) 0 else i + d) % options.size + options.size) % options.size].first)
        }
        val listed = options.size > 4
        RowLine(
            label, reason, enabled,
            onClick = { if (listed) { pick = NsPick(label, options, selected, onSelect) } else { stepBy(1) } },
            onStep = stepBy,
            below = options.size == 4,
        ) {
            if (listed) {
                val shown = options.getOrNull(i)?.second ?: options.firstOrNull()?.second.orEmpty()
                Text(shown, color = if (enabled) SimpleStrong else SimpleMuted, fontSize = 14.sp, fontWeight = FontWeight.SemiBold, maxLines = 1, overflow = TextOverflow.Ellipsis, modifier = Modifier.widthIn(max = 220.dp))
                Text("  ›", color = SimpleMuted, fontSize = 16.sp)
            } else Segments(options, selected, enabled, onSelect)
        }
    }

    @Composable
    private fun Segments(options: List<Pair<String, String>>, selected: String, enabled: Boolean, onSelect: (String) -> Unit) {
        val accent = MaterialTheme.colorScheme.primary
        Row(Modifier.alpha(if (enabled) 1f else 0.45f).border(1.dp, SimpleLine, SimpleShape)) {
            options.forEach { (v, l) ->
                val on = v == selected
                Text(
                    l, color = if (on) Color.White else SimpleMuted, fontSize = 12.sp, fontWeight = FontWeight.Bold, maxLines = 1,
                    modifier = Modifier.background(if (on) accent else Color.Transparent, SimpleShape)
                        .simpleTap { if (enabled && !on) onSelect(v) }.padding(horizontal = 10.dp, vertical = 7.dp),
                )
            }
        }
    }

    @Composable
    override fun Slider(id: String, label: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit) {
        val accent = MaterialTheme.colorScheme.primary
        val finished by rememberUpdatedState(onFinished)
        RowLine(
            label, null, enabled, onClick = {},
            onStep = { d -> onChange((value + d * 5).coerceIn(0, 100)); finished() },
            below = true,
        ) {
            // Material's slider (this class's own Slider is the block's row).
            androidx.compose.material3.Slider(
                value = value.toFloat(),
                onValueChange = { onChange(it.toInt().coerceIn(0, 100)) },
                onValueChangeFinished = { finished() },
                valueRange = 0f..100f,
                steps = 19,
                enabled = enabled,
                colors = SliderDefaults.colors(thumbColor = accent, activeTrackColor = accent, inactiveTrackColor = SimpleLine),
                modifier = Modifier.weight(1f).focusProperties { canFocus = false },
            )
            Spacer(Modifier.width(10.dp))
            Text("$value", color = SimpleStrong, fontSize = 14.sp, fontWeight = FontWeight.SemiBold, modifier = Modifier.width(32.dp), textAlign = TextAlign.End)
        }
    }

    @Composable
    override fun Action(id: String, label: String, enabled: Boolean, onClick: () -> Unit) =
        RowLine(label, null, enabled, onClick = onClick) { Text("›", color = SimpleMuted, fontSize = 18.sp, fontWeight = FontWeight.Bold) }

    @Composable
    override fun ProgressAction(id: String, label: String, buttonText: String, progress: Float?, enabled: Boolean, onClick: () -> Unit) =
        RowLine(label, null, enabled, onClick = onClick) { ButtonLook(buttonText, fill = progress, enabled = enabled) }

    @Composable
    override fun Line(text: String) {
        Text(text, color = SimpleMuted, fontSize = 12.sp, modifier = Modifier.fillMaxWidth().padding(horizontal = 14.dp, vertical = 6.dp))
    }

    @Composable
    override fun Gap() = SimpleRowDivider()
}

/** Home's NPU tile: the NPU's state and the Hexagon NPU it has; opens the NPU page. */
@Composable
internal fun LabNpuTileContent(npu: NpuSupport?) {
    val (text, color) = npuStateText(npu)
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
        Icon(Icons.Filled.DeveloperBoard, contentDescription = null, tint = MaterialTheme.colorScheme.primary, modifier = Modifier.size(22.dp))
        Text(text, color = if (npu?.usable == true) SimpleStrong else color, fontWeight = FontWeight.Bold, fontSize = 17.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
    }
    Text(
        npu?.htpArch?.let { NsText.LAB(R.string.neuralscale_npu_label, it) } ?: NsText.LAB(R.string.neuralscale_npu_unsupported),
        color = SimpleMuted, fontSize = 12.sp, maxLines = 1, overflow = TextOverflow.Ellipsis,
    )
}
