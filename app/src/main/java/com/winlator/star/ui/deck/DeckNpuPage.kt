package com.winlator.star.ui.deck

import androidx.activity.compose.BackHandler
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ColumnScope
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.widthIn
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.DeveloperBoard
import androidx.compose.material.icons.filled.SportsEsports
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusProperties
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.viewmodel.compose.viewModel
import com.winlator.star.R
import com.winlator.star.container.Shortcut
import com.winlator.star.core.neuralscale.NeuralScale
import com.winlator.star.core.neuralscale.NeuralScaleCache
import com.winlator.star.core.neuralscale.NeuralScaleGameScan
import com.winlator.star.core.neuralscale.NeuralScaleSettings
import com.winlator.star.core.neuralscale.NeuralScaleStatus
import com.winlator.star.core.neuralscale.NpuState
import com.winlator.star.core.neuralscale.NpuSupport
import com.winlator.star.deviceinfo.SocNames
import com.winlator.star.ui.LocalXmbHintInset
import com.winlator.star.ui.neuralscale.NeuralScaleNpuState
import com.winlator.star.ui.neuralscale.NeuralScaleUi
import com.winlator.star.ui.neuralscale.NsText
import com.winlator.star.ui.screens.ShortcutsViewModel
import com.winlator.star.ui.screens.XmbDialogButton
import com.winlator.star.ui.screens.XmbDialogFrame
import com.winlator.star.ui.screens.XmbDialogText
import com.winlator.star.ui.screens.xmbInitialFocus
import com.winlator.star.ui.simple.GState
import com.winlator.star.ui.simple.LabNpuScan
import com.winlator.star.ui.simple.LabTitles
import com.winlator.star.ui.simple.OnResume
import com.winlator.star.ui.simple.T
import com.winlator.star.ui.simple.counted
import com.winlator.star.ui.simple.gameLine
import com.winlator.star.ui.simple.npuDeviceName
import com.winlator.star.ui.simple.npuGames
import com.winlator.star.ui.simple.rememberLabNpu
import com.winlator.star.ui.simple.rememberNpuLive
import com.winlator.star.ui.simple.rememberNpuScans
import com.winlator.star.ui.simple.resetNpuGame
import com.winlator.star.ui.simple.setNpuGameOn
import com.winlator.star.ui.simple.stateOf
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

// The XMB NPU tab: the phone's NPU and every Wine game's in-game upscaler (core.neuralscale), as Lab's NPU page shows them.
// The logic is Lab's (ui/simple/LabNpu.kt: the per-game state, the folder scan, the switch, Reset upscaler); only the drawing is
// the XMB's, from the Deck kit (DeckCard, CtlRow, DeckChoiceChip) so focus, the gliding outline and the glass look are the same.
//
//   Overview  Upscaling counts and the games' list entry, this phone (chip, NPU state, NPU files, Prepare NPU), the game running
//             now, and Reset upscaler (a confirm step, then the game's upscaler is switched off)
//   Games     the filters (All / Active / Off / Can't use) and a row per game: its state, its switch. A opens the game's settings
//             (its Graphics tab has the NPU rows); X switches the focused game on or off
//
// B on the Games tab goes back to Overview; on Overview it goes back as on any tab (to Home).

private const val NPU_OVERVIEW = 0
private const val NPU_GAMES = 1
private const val NPU_ALL = "all"
private const val NPU_ACTIVE = "active"
private const val NPU_OFF = "off"
private const val NPU_CANT = "cant"

/** A setting that needs attention (the NPU pack, switched off). */
private val NpuWarn = Color(0xFFFFAA00)

/** The game's state as its row shows it. */
private fun npuStateWord(st: GState): String = when (st) {
    GState.RUNNING -> T("Running")
    GState.ACTIVE -> T("Active")
    GState.OFF -> T("Off")
    GState.NO_UPSCALER, GState.NOT_FOUND -> T("Can't use")
    GState.CHECKING -> T("Checking…")
}

/** Whether a game's switch can be turned on: a game whose folder has no DLSS / XeSS / FSR files can only be switched off. */
private fun npuCanSwitch(s: NeuralScaleSettings, found: NeuralScaleGameScan.Found?): Boolean = s.onOrAuto || found?.any == true

/** The NPU's state in a word, with its colour (Ready, Needs the NPU pack, Switched off, Not supported). */
@Composable
private fun npuReadyText(npu: NpuSupport?): Pair<String, Color> {
    val cs = MaterialTheme.colorScheme
    return when {
        npu == null -> T("Checking…") to cs.onSurfaceVariant
        npu.usable -> T("Ready") to cs.primary
        npu.state == NpuState.PACK_NEEDED -> NsText.LAB(R.string.neuralscale_npu_pack_needed) to NpuWarn
        npu.htpArch != null -> T("Switched off") to NpuWarn
        else -> NsText.LAB(R.string.neuralscale_runtime_not_supported) to cs.onSurfaceVariant
    }
}

/** The XMB NPU page: the header and its two tabs, over the overview or the games list. */
@Composable
internal fun DeckNpuPage(onOpenGame: (String) -> Unit, vm: ShortcutsViewModel = viewModel()) {
    val context = LocalContext.current
    val shortcuts by vm.shortcuts.collectAsState(initial = emptyList())
    var resumeTick by remember { mutableIntStateOf(0) }
    OnResume { vm.refresh(); resumeTick++ }
    LaunchedEffect(shortcuts) { LabTitles.refresh(context, shortcuts) }
    val games = remember(shortcuts) { npuGames(shortcuts) }
    // Bumped by every save on this page: the games' values are read again from their (changed) shortcuts.
    var version by remember { mutableIntStateOf(0) }

    var tab by rememberSaveable { mutableIntStateOf(NPU_OVERVIEW) }
    var filter by rememberSaveable { mutableStateOf(NPU_ALL) }
    var confirmReset by remember { mutableStateOf<Shortcut?>(null) }
    // The game whose row holds the focus: X switches it.
    var focusedPath by remember { mutableStateOf<String?>(null) }

    val npu = rememberLabNpu(resumeTick)
    val scans = rememberNpuScans(games, resumeTick)
    val live = rememberNpuLive()
    val settingsOf = remember(games, version, resumeTick) {
        games.associate { it.file.path to runCatching { NeuralScale.settingsFor(it.container, it) }.getOrDefault(NeuralScaleSettings.DEFAULT) }
    }
    val states = games.associate { g ->
        g.file.path to stateOf(settingsOf[g.file.path] ?: NeuralScaleSettings.DEFAULT, scans[LabNpuScan.key(g)], running = live.path == g.file.path)
    }
    val liveGame = games.firstOrNull { it.file.path == live.path }
    val active = states.values.count { it == GState.ACTIVE || it == GState.RUNNING }
    val off = states.values.count { it == GState.OFF }
    val cant = states.values.count { it == GState.NO_UPSCALER || it == GState.NOT_FOUND }
    // Reset upscaler lists the games whose upscaler is on (or Auto), as Lab's game page offers Reset for them.
    val resettable = games.filter { settingsOf[it.file.path]?.onOrAuto == true }

    val overviewFirst = remember { FocusRequester() }
    val gamesFirst = remember { FocusRequester() }
    // The controller's place when the page opens or a tab is picked (L1/R1 keep the tab bar's focus).
    DeckEntryFocus(tab) { runCatching { (if (tab == NPU_GAMES) gamesFirst else overviewFirst).requestFocus() } }
    // B on the Games tab goes back to the overview (the shell's Back handles the rest).
    BackHandler(enabled = tab != NPU_OVERVIEW) { tab = NPU_OVERVIEW }
    LaunchedEffect(tab) { focusedPath = null }

    fun switchGame(s: Shortcut, on: Boolean) {
        setNpuGameOn(s, on)
        com.winlator.star.sound.toggleSound(on)
        version++
    }

    // X on the Games tab: the focused game's switch (a game whose folder has no DLSS / XeSS / FSR files can only be switched off).
    val deckActions = LocalDeckActions.current
    DisposableEffect(deckActions, tab, focusedPath, games, settingsOf, scans) {
        val toggle: () -> Unit = {
            val g = games.firstOrNull { it.file.path == focusedPath }
            if (g != null) {
                val s = settingsOf[g.file.path] ?: NeuralScaleSettings.DEFAULT
                if (npuCanSwitch(s, scans[LabNpuScan.key(g)]?.found)) switchGame(g, !s.onOrAuto)
            }
        }
        val onGames = tab == NPU_GAMES
        if (onGames) {
            deckActions.options.value = toggle
            deckActions.optionsLabel.value = T("On / off")
        }
        onDispose { if (onGames && deckActions.options.value === toggle) deckActions.options.value = null }
    }

    DeckHostedPage(
        icon = Icons.Filled.DeveloperBoard,
        title = "NPU",
        description = T("The phone's NPU, and the upscaler each game uses on it."),
        tabs = listOf(
            DeckTabItem(T("Overview"), Icons.Filled.DeveloperBoard),
            DeckTabItem(counted(T("Games"), games.size), Icons.Filled.SportsEsports),
        ),
        selected = tab,
        onSelect = { tab = it },
        tabLabel = "Tab",
    ) {
        if (tab == NPU_OVERVIEW) {
            NpuOverview(
                npu = npu,
                liveGame = liveGame,
                live = live.status,
                active = active,
                off = off,
                resettable = resettable,
                first = overviewFirst,
                onGames = { tab = NPU_GAMES },
                onOpen = onOpenGame,
                onReset = { confirmReset = it },
            )
        } else {
            NpuGames(
                games = games,
                settingsOf = settingsOf,
                states = states,
                scans = scans,
                npu = npu,
                active = active,
                off = off,
                cant = cant,
                filter = filter,
                first = gamesFirst,
                onFilter = { filter = it },
                onFocus = { path, on -> focusedPath = if (on) path else focusedPath.takeIf { it != path } },
                onOpen = onOpenGame,
                onSwitch = { s, on -> switchGame(s, on) },
            )
        }
    }

    confirmReset?.let { s ->
        XmbDialogFrame(
            title = T("Reset upscaler"),
            onDismiss = { confirmReset = null },
            footer = {
                XmbDialogButton(T("Cancel"), { confirmReset = null })
                XmbDialogButton(
                    T("Reset"),
                    {
                        confirmReset = null
                        resetNpuGame(s)
                        version++
                    },
                    modifier = Modifier.xmbInitialFocus(),
                    primary = true,
                    danger = true,
                )
            },
        ) {
            XmbDialogText(T("The upscaler for ${LabTitles.of(s)} is switched off."))
        }
    }
}

/** A titled group: its label over a card of rows. */
@Composable
private fun NpuSection(title: String, content: @Composable ColumnScope.() -> Unit) {
    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        DeckSectionLabel(title)
        DeckCard(content = content)
    }
}

/** A row that only informs (not a D-pad stop): its label, an optional line under it and the value on the right. */
@Composable
private fun NpuInfo(label: String, value: String? = null, sub: String? = null, valueColor: Color? = null) {
    CtlInfoRow { cs ->
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(label, color = cs.onSurface, fontWeight = FontWeight.SemiBold, fontSize = 15.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (!sub.isNullOrBlank()) Text(sub, color = cs.onSurfaceVariant, fontSize = 12.5.sp, maxLines = 3, overflow = TextOverflow.Ellipsis)
        }
        if (value != null) {
            Text(
                value,
                color = valueColor ?: cs.onSurface,
                fontWeight = FontWeight.Bold,
                fontSize = 14.sp,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
                textAlign = TextAlign.End,
                modifier = Modifier.widthIn(max = 200.dp),
            )
        }
    }
}

/** The progress of a download or a Prepare NPU build: a thin bar under the row's label. */
@Composable
private fun NpuBar(fraction: Float) {
    val cs = MaterialTheme.colorScheme
    Box(Modifier.padding(top = 4.dp).fillMaxWidth().height(4.dp).clip(deckShape(2.dp)).background(cs.surfaceVariant)) {
        Box(Modifier.fillMaxWidth(fraction.coerceIn(0f, 1f)).height(4.dp).background(cs.primary))
    }
}

/** A row the controller reaches: A or a tap runs [onClick]. [progress] draws a bar under its label. */
@Composable
private fun NpuTap(label: String, value: String, sub: String? = null, progress: Float? = null, enabled: Boolean = true, onClick: () -> Unit) {
    CtlRow(onClick = { if (enabled) onClick() }) { cs ->
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(
                label,
                color = if (enabled) cs.onSurface else cs.onSurfaceVariant,
                fontWeight = FontWeight.SemiBold,
                fontSize = 15.sp,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            if (!sub.isNullOrBlank()) Text(sub, color = cs.onSurfaceVariant, fontSize = 12.5.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
            if (progress != null) NpuBar(progress)
        }
        Text(
            value,
            color = if (enabled) cs.primary else cs.onSurfaceVariant,
            fontWeight = FontWeight.Bold,
            fontSize = 14.sp,
            maxLines = 2,
            overflow = TextOverflow.Ellipsis,
            textAlign = TextAlign.End,
            modifier = Modifier.widthIn(max = 200.dp),
        )
    }
}

/** The overview: this phone, the game running now, the upscaling counts and the games' entry, Reset upscaler. */
@Composable
private fun NpuOverview(
    npu: NpuSupport?, liveGame: Shortcut?, live: NeuralScaleStatus?, active: Int, off: Int, resettable: List<Shortcut>,
    first: FocusRequester, onGames: () -> Unit, onOpen: (String) -> Unit, onReset: (Shortcut) -> Unit,
) {
    CtlPanes(
        left = {
            NpuSection(T("Upscaling")) {
                // The first stop of the page: the games' list.
                CtlRow(onClick = onGames, modifier = Modifier.focusRequester(first)) { cs ->
                    Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
                        Text(T("Games"), color = cs.onSurface, fontWeight = FontWeight.SemiBold, fontSize = 15.sp, maxLines = 1)
                        Text("${T("Active")}: $active   ${T("Off")}: $off", color = cs.onSurfaceVariant, fontSize = 12.5.sp, maxLines = 1)
                    }
                    Text("›", color = cs.onSurfaceVariant, fontSize = 20.sp)
                }
            }
            NpuSection(T("This phone")) {
                NpuDevice(npu)
                DeckRowDivider()
                val (stateText, stateColor) = npuReadyText(npu)
                // Switched off or not usable: why (the Odin 3 Portal's says how to switch it on).
                NpuInfo(
                    label = T("Status"),
                    value = stateText,
                    sub = npu?.takeIf { !it.usable && it.state != NpuState.PACK_NEEDED }?.label,
                    valueColor = stateColor,
                )
                NpuFiles(npu)
            }
        },
        right = {
            NpuSection(T("Running now")) {
                if (liveGame == null) {
                    NpuInfo(label = T("Running now"), value = T("Not running"), valueColor = MaterialTheme.colorScheme.onSurfaceVariant)
                } else {
                    NpuTap(
                        label = LabTitles.of(liveGame),
                        value = T("Open"),
                        sub = NeuralScaleUi.statusLine(live, NsText.LAB),
                        onClick = { onOpen(liveGame.file.path) },
                    )
                }
            }
            NpuSection(T("Reset upscaler")) {
                if (resettable.isEmpty()) {
                    NpuInfo(label = T("No game has its upscaler on"), valueColor = MaterialTheme.colorScheme.onSurfaceVariant)
                } else {
                    resettable.forEachIndexed { i, g ->
                        if (i > 0) DeckRowDivider()
                        NpuTap(label = LabTitles.of(g), value = T("Reset"), sub = T("Switch its upscaler off")) { onReset(g) }
                    }
                }
            }
        },
    )
}

/** This phone: the NPU's maker and model, its chip and the Hexagon NPU it has. */
@Composable
private fun NpuDevice(npu: NpuSupport?) {
    val accent = MaterialTheme.colorScheme.primary
    val chip by produceState("", Unit) { value = withContext(Dispatchers.IO) { runCatching { SocNames.label() }.getOrDefault("") } }
    CtlInfoRow { cs ->
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier.size(44.dp).clip(deckShape(12.dp)).background(accent.copy(alpha = 0.14f)),
        ) {
            Icon(Icons.Filled.DeveloperBoard, contentDescription = null, tint = accent, modifier = Modifier.size(26.dp))
        }
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(npuDeviceName(), color = cs.onSurface, fontFamily = SoraFamily, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (chip.isNotEmpty()) Text(chip, color = cs.onSurfaceVariant, fontSize = 13.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            Text(
                npu?.htpArch?.let { NsText.LAB(R.string.neuralscale_npu_label, it) } ?: NsText.LAB(R.string.neuralscale_npu_unsupported),
                color = cs.onSurfaceVariant, fontSize = 13.sp, maxLines = 1, overflow = TextOverflow.Ellipsis,
            )
        }
    }
}

/** The NPU files: the phone's own, the pack ready, or its download (the button with its size); then Prepare NPU while the NPU can run. */
@Composable
private fun NpuFiles(npu: NpuSupport?) {
    val app = LocalContext.current.applicationContext
    val t = NsText.LAB
    when (npu?.state) {
        NpuState.SYSTEM -> {
            DeckRowDivider()
            NpuInfo(label = T("NPU files"), value = t(R.string.neuralscale_runtime_system))
        }
        NpuState.PACK_READY -> {
            DeckRowDivider()
            NpuInfo(label = T("NPU files"), value = T("Ready"))
        }
        NpuState.PACK_NEEDED -> {
            DeckRowDivider()
            val busy = NeuralScaleNpuState.progress
            val err = NeuralScaleNpuState.error
            NpuTap(
                label = T("NPU files"),
                value = NeuralScaleUi.downloadLabel(app, t),
                sub = if (busy == null && err != null) t(R.string.neuralscale_npu_download_failed, err) else null,
                progress = busy,
                onClick = { if (busy == null) NeuralScaleNpuState.download(app) },
            )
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
        val p = prep
        DeckRowDivider()
        NpuTap(
            label = NeuralScaleUi.prepLabel(p, t),
            value = NeuralScaleUi.prepButtonText(p, t),
            progress = NeuralScaleUi.prepProgress(p),
            enabled = p?.running == null,
            onClick = { if (p?.running == null) NeuralScaleCache.prepare(app) },
        )
    }
}

/** The games, with the filters on top. Each row: its name, its state, its switch; A opens its settings, X switches it. */
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun NpuGames(
    games: List<Shortcut>, settingsOf: Map<String, NeuralScaleSettings>, states: Map<String, GState>,
    scans: Map<String, LabNpuScan.Result>, npu: NpuSupport?, active: Int, off: Int, cant: Int, filter: String, first: FocusRequester,
    onFilter: (String) -> Unit, onFocus: (String, Boolean) -> Unit, onOpen: (String) -> Unit, onSwitch: (Shortcut, Boolean) -> Unit,
) {
    val shown = games.filter { g ->
        val st = states[g.file.path]
        when (filter) {
            NPU_ACTIVE -> st == GState.ACTIVE || st == GState.RUNNING
            NPU_OFF -> st == GState.OFF
            NPU_CANT -> st == GState.NO_UPSCALER || st == GState.NOT_FOUND
            else -> true
        }
    }
    Column(
        modifier = Modifier
            .fillMaxSize()
            .verticalScroll(rememberScrollState())
            .padding(start = deckGutter(), end = deckGutter(), top = 10.dp, bottom = 16.dp + LocalXmbHintInset.current),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        FlowRow(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalArrangement = Arrangement.spacedBy(8.dp)) {
            DeckChoiceChip(counted(T("All"), games.size), selected = filter == NPU_ALL, modifier = Modifier.focusRequester(first)) { onFilter(NPU_ALL) }
            DeckChoiceChip(counted(T("Active"), active), selected = filter == NPU_ACTIVE) { onFilter(NPU_ACTIVE) }
            DeckChoiceChip(counted(T("Off"), off), selected = filter == NPU_OFF) { onFilter(NPU_OFF) }
            DeckChoiceChip(counted(T("Can't use"), cant), selected = filter == NPU_CANT) { onFilter(NPU_CANT) }
        }
        DeckCard {
            if (shown.isEmpty()) {
                CtlNote(T("Nothing here yet."))
            } else {
                shown.forEachIndexed { i, g ->
                    if (i > 0) DeckRowDivider()
                    val path = g.file.path
                    val s = settingsOf[path] ?: NeuralScaleSettings.DEFAULT
                    val st = states[path] ?: GState.CHECKING
                    val found = scans[LabNpuScan.key(g)]?.found
                    NpuGameRow(
                        game = g,
                        line = gameLine(s, st, found, npu),
                        state = st,
                        on = s.onOrAuto,
                        canSwitch = npuCanSwitch(s, found),
                        onFocus = { onFocus(path, it) },
                        onOpen = { onOpen(path) },
                        onSwitch = { onSwitch(g, !s.onOrAuto) },
                    )
                }
            }
        }
    }
}

/** One game: its title, what it upscales with, its state and its switch (the switch is a tap of its own, not a D-pad stop). */
@Composable
private fun NpuGameRow(
    game: Shortcut, line: String, state: GState, on: Boolean, canSwitch: Boolean,
    onFocus: (Boolean) -> Unit, onOpen: () -> Unit, onSwitch: () -> Unit,
) {
    CtlRow(onClick = onOpen, modifier = Modifier.onFocusChanged { onFocus(it.isFocused) }) { cs ->
        Box(
            contentAlignment = Alignment.Center,
            modifier = Modifier.size(40.dp).clip(deckShape(12.dp)).background(cs.primary.copy(alpha = 0.14f)),
        ) {
            Icon(Icons.Filled.SportsEsports, contentDescription = null, tint = cs.primary, modifier = Modifier.size(22.dp))
        }
        Column(Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(2.dp)) {
            Text(LabTitles.of(game), color = cs.onSurface, fontWeight = FontWeight.SemiBold, fontSize = 15.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (line.isNotEmpty()) Text(line, color = cs.onSurfaceVariant, fontSize = 12.5.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
        }
        Text(
            npuStateWord(state),
            color = when (state) {
                GState.RUNNING, GState.ACTIVE -> cs.primary
                GState.NO_UPSCALER, GState.NOT_FOUND -> cs.error
                else -> cs.onSurfaceVariant
            },
            fontWeight = FontWeight.Bold,
            fontSize = 13.sp,
            maxLines = 1,
        )
        Switch(
            checked = on,
            enabled = canSwitch,
            onCheckedChange = { onSwitch() },
            modifier = Modifier.focusProperties { canFocus = false },
        )
    }
}
