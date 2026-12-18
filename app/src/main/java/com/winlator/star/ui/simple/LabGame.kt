package com.winlator.star.ui.simple

import android.widget.Toast
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.MoreHoriz
import androidx.compose.material.icons.filled.PlayArrow
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.lifecycle.viewmodel.compose.viewModel
import com.winlator.star.container.GameDetails
import com.winlator.star.container.Shortcut
import com.winlator.star.ui.deck.LocalDeckActions
import com.winlator.star.ui.deck.SoraFamily
import com.winlator.star.ui.deck.lastPlayedLabel
import com.winlator.star.ui.deck.playtimeLabel
import com.winlator.star.ui.deck.readPlayStats
import com.winlator.star.ui.deck.settings.Control
import com.winlator.star.ui.deck.settings.DeckSettingsRoutes
import com.winlator.star.ui.deck.settings.EditorScope
import com.winlator.star.ui.deck.settings.GameSource
import com.winlator.star.ui.deck.settings.Origin
import com.winlator.star.ui.deck.settings.SettingDef
import com.winlator.star.ui.deck.settings.SettingsEnv
import com.winlator.star.ui.deck.settings.SettingsRegistry
import com.winlator.star.ui.deck.settings.SimplePicker
import com.winlator.star.ui.deck.settings.labelFor
import com.winlator.star.ui.deck.settings.optionsOf
import com.winlator.star.ui.deck.storeLabelOf
import com.winlator.star.ui.screens.ContainerDetailViewModel
import com.winlator.star.ui.screens.GameMenuAction
import com.winlator.star.ui.screens.GamesScreenRequests
import com.winlator.star.ui.screens.ShortcutActionDialogs
import com.winlator.star.ui.screens.ShortcutLaunchDialogs
import com.winlator.star.ui.screens.ShortcutsViewModel
import com.winlator.star.ui.screens.isWineEntry
import com.winlator.star.ui.screens.rememberGameModsSetting
import com.winlator.star.ui.screens.rememberShortcutActions
import com.winlator.star.ui.screens.rememberShortcutLauncher
import java.io.File
import kotlin.math.roundToInt
import kotlinx.coroutines.launch

/** The game page's quick settings: the first of each group that applies to this game (X11 or Wayland driver ...). */
private val QUICK = listOf(
    listOf("graphics.driver", "graphics.compositorDriver") to L("GPU driver"),
    listOf("graphics.dxWrapper") to L("DX wrapper"),
    listOf("display.resolution") to L("Resolution"),
    listOf("hud.show") to L("FPS overlay"),
    listOf("performance.frameGen") to L("Frame gen"),
    listOf("performance.fpsLimiter") to L("FPS limiter"),
    listOf("performance.syncMode") to L("Sync"),
    listOf("input.controlsProfile") to L("Controls"),
)

/** The game page's cache tiles (a row of their own under the FPS tile): both caches are on by default for every game. */
private val CACHE_QUICK = listOf(
    "performance.shaderCache" to L("Shader cache"),
    "performance.fexCache" to L("FEX cache"),
    "performance.cacheSize" to L("Cache size"),
)

/** One of the game page's tiles that opens something: its label, what it shows and how many lines that takes. [blocked]: greyed out, it only says why. */
private class NavTile(val label: String, val value: String, val lines: Int, val blocked: Boolean = false, val onClick: () -> Unit)

/**
 * A game's Lab page: its cover, Play and the game menu, its main settings as tiles (A: the next value, X: every value;
 * each change is saved at once, on the same storage as the full editor), its playtime, and All settings (the full
 * Classic-shaped editor).
 */
@Composable
internal fun LabGamePage(path: String, onNavigate: (String) -> Unit, onBack: () -> Unit, vm: ShortcutsViewModel = viewModel()) {
    val context = LocalContext.current
    com.winlator.star.sound.PageSound()
    // The game on show. Its .desktop path follows a rename made on another page (Game details, All settings); [exe] is
    // its program, kept to find it again under the new name.
    var current by rememberSaveable(path) { mutableStateOf(path) }
    var exe by rememberSaveable(path) { mutableStateOf<String?>(null) }
    val loaded = remember(current) { loadLabShortcut(context, current) }
    // The live library, as on the Deck game page: null until it has loaded.
    val shortcuts by vm.shortcuts.collectAsState<List<Shortcut>, List<Shortcut>?>(initial = null)
    val lifecycleOwner = LocalLifecycleOwner.current
    // Re-read on coming back (from Game details, All settings or another app); the first open already has a fresh list.
    var resumed by rememberSaveable(path) { mutableStateOf(false) }
    DisposableEffect(lifecycleOwner, vm) {
        val observer = LifecycleEventObserver { _, e -> if (e == Lifecycle.Event.ON_RESUME) { if (resumed) vm.refresh() else resumed = true } }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }
    var gone by remember { mutableStateOf(false) }
    fun leave() { if (!gone) { gone = true; onBack() } }
    // The paths of the last list that still had this game, so a game that was already there is never taken for it.
    val known = remember(current) { mutableSetOf<String>() }
    LaunchedEffect(shortcuts, current) {
        val list = shortcuts ?: return@LaunchedEffect
        if (gone) return@LaunchedEffect
        // Still there (also a file the list leaves out, such as a store client's own entry).
        if (list.any { it.file.path == current } || File(current).isFile) { known.clear(); list.mapTo(known) { it.file.path }; return@LaunchedEffect }
        val next = renamedFrom(current, exe, list, known)
        if (next != null) current = next.file.path else leave()
    }
    if (loaded == null) {
        // Shown only while the list still has it (it is being re-read); otherwise the page follows the rename or goes back.
        if (shortcuts?.any { it.file.path == current } == true) {
            Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) { Text(L("This game is no longer in your library."), color = SimpleMuted) }
        }
        return
    }
    // A Mac game (macgames/): its own short page, none of the Wine container's settings.
    if (com.winlator.star.macgames.MacGames.isMacEntry(loaded)) {
        LabMacGamePage(loaded, onNavigate, vm)
        return
    }
    LaunchedEffect(loaded) { exe = loaded.path }
    val shortcutState = remember(path) { mutableStateOf(loaded) }
    LaunchedEffect(loaded) { if (shortcutState.value.file.path != loaded.file.path) shortcutState.value = loaded }
    val containerId = loaded.container.id
    val containerVm: ContainerDetailViewModel = viewModel(key = "lab-game-$containerId-c")
    val defaultsVm: ContainerDetailViewModel = viewModel(key = "lab-game-$containerId-d")
    var ready by remember(containerVm) { mutableStateOf(false) }
    LaunchedEffect(containerVm, defaultsVm) {
        containerVm.init(containerId)
        defaultsVm.init(ContainerDetailViewModel.EDIT_DEFAULTS_ID)
        defaultsVm.selectDefaultsArch(
            if (containerVm.isArm64EC) com.winlator.star.core.NewContainerDefaults.ARCH_ARM64EC else com.winlator.star.core.NewContainerDefaults.ARCH_X86_64,
        )
        ready = true
    }
    val env = remember(containerVm) { SettingsEnv(context, EditorScope.GAME, containerVm, shortcutState.value) }
    val source = remember(env, defaultsVm) { GameSource(env, shortcutState, containerVm, defaultsVm) }
    LaunchedEffect(env) { env.loadAsync() }
    val launcher = rememberShortcutLauncher()
    val actions = rememberShortcutActions(vm)
    var resumeTick by remember { mutableIntStateOf(0) }
    var modsOpen by remember { mutableStateOf(false) }
    var modsTick by remember { mutableIntStateOf(0) }
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, e ->
            if (e == Lifecycle.Event.ON_RESUME) { resumeTick++; source.reloadFrom(); if (!modsOpen) modsTick++ }
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }
    val deckActions = LocalDeckActions.current
    DisposableEffect(deckActions) {
        val legend = listOf("B" to L("Back"), "A" to L("Change / open"), "X" to L("All values"), "L1 R1" to L("Section"))
        deckActions.ownLegend.value = legend
        onDispose { if (deckActions.ownLegend.value === legend) deckActions.ownLegend.value = null }
    }
    if (!ready) {
        Box(Modifier.fillMaxSize(), contentAlignment = Alignment.Center) { CircularProgressIndicator(color = MaterialTheme.colorScheme.primary) }
        return
    }
    val shortcut = shortcutState.value
    LaunchedEffect(shortcut.file.path) { LabArt.selected = shortcut; LabArt.resolve(context, shortcut) }
    val defs = SettingsRegistry.defs
    val byId = remember(defs) { defs.associateBy { it.id } }
    val values: (String) -> String = { id -> byId[id]?.takeIf { source.shows(it) }?.let { source.value(it) } ?: "" }
    fun applies(d: SettingDef) = source.shows(d) && env.world in d.worlds && d.visible(env, values)
    val quick = QUICK.mapNotNull { (ids, label) -> ids.firstNotNullOfOrNull { id -> defs.firstOrNull { it.id == id && applies(it) } }?.let { it to label } }
    val cacheQuick = CACHE_QUICK.mapNotNull { (id, label) -> defs.firstOrNull { it.id == id && applies(it) }?.let { it to label } }
    val stats = remember(resumeTick) { readPlayStats(context, listOf(shortcut)) }[shortcut.file.path]
    LaunchedEffect(shortcut.path) { exe = shortcut.path }
    // Moves, mods and the Container tile are Wine things, as in the Classic menu and editor.
    val wine = remember(shortcut.file.path) { isWineEntry(shortcut) }
    // An Xbox entry not downloaded yet: its settings apply to the installed copy, so, as in the Classic editor, the tiles
    // that change something (settings, Mods, the container, Properties) are greyed out and only say so.
    val locked = remember(shortcut.file.path) { com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(shortcut) }
    val lockNotice = L("Not installed yet: these settings apply once the game is downloaded (launch options › Download).")
    fun lockedToast() = Toast.makeText(context, lockNotice, Toast.LENGTH_SHORT).show()
    // The Classic editor's Mods state, read again when the page comes back or the game is renamed (not on every save).
    val modsFor = remember(shortcut.file.path, modsTick) { shortcut }
    val mods = if (wine) rememberGameModsSetting(modsFor) else null
    val details = remember(shortcut, resumeTick) { GameDetails.from(shortcut) }

    var pickerFor by remember { mutableStateOf<Pair<SettingDef, String>?>(null) }
    // The setting whose "+ Download from source" pages are open, and its tile's label.
    var downloadFor by remember { mutableStateOf<Pair<SettingDef, String>?>(null) }
    val downloadScope = rememberCoroutineScope()
    var confirm by remember { mutableStateOf<Pair<SettingDef, String>?>(null) }
    var menuOpen by remember { mutableStateOf(false) }
    val playFocus = remember { FocusRequester() }
    LaunchedEffect(Unit) { kotlinx.coroutines.delay(120); runCatching { playFocus.requestFocus() } }

    fun commit(def: SettingDef, v: String) {
        source.set(def, v)
        source.save { ok -> if (!ok) Toast.makeText(context, L("Could not save"), Toast.LENGTH_SHORT).show() }
    }
    fun take(def: SettingDef, v: String) {
        if (source.value(def) == v) return
        if (def.confirm?.invoke(v) != null) confirm = def to v else commit(def, v)
    }
    fun next(def: SettingDef, label: String) {
        if (locked) { lockedToast(); return }
        def.disabled(env, values)?.let { Toast.makeText(context, it, Toast.LENGTH_SHORT).show(); return }
        if (!source.editable(def)) { Toast.makeText(context, L("%1\$s is a container setting.", label), Toast.LENGTH_SHORT).show(); return }
        when (val c = def.control(env, values)) {
            Control.Toggle -> take(def, if (source.value(def) == "1") "0" else "1")
            is Control.Segmented, is Control.Chips, is Control.Select -> {
                val opts = optionsOf(c).filter { it.disabledReason == null }
                if (opts.isEmpty()) return
                if (opts.size > 6) { pickerFor = def to label; return }
                val i = opts.indexOfFirst { it.value == source.value(def) }
                take(def, opts[(i + 1).mod(opts.size)].value)
            }
            else -> pickerFor = def to label
        }
    }

    BoxWithConstraints(Modifier.fillMaxSize()) {
        val portrait = maxHeight > maxWidth
        val cols = if (portrait) 2 else 4
        val tileH = 84.dp

        @Composable
        fun QuickTile(def: SettingDef, label: String, m: Modifier) {
            val control = def.control(env, values)
            val v = L(runCatching { labelFor(control, source.value(def)) }.getOrDefault(source.value(def)))
            val origin = source.origin(def)
            Column(
                verticalArrangement = Arrangement.spacedBy(4.dp),
                modifier = m.labPanel().labTile(onClick = { next(def, label) }, onMenu = { if (locked) lockedToast() else pickerFor = def to label })
                    .then(if (locked) Modifier.alpha(0.45f) else Modifier).padding(12.dp),
            ) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    LabTileLabel(label)
                    Spacer(Modifier.weight(1f))
                    if (origin == Origin.SET_HERE) Text(L("This game"), color = MaterialTheme.colorScheme.primary, fontSize = 10.sp, fontWeight = FontWeight.Bold)
                }
                Text(v.ifBlank { "—" }, color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
            }
        }

        val header: @Composable (Modifier) -> Unit = { m ->
            Column(m, verticalArrangement = Arrangement.spacedBy(8.dp)) {
                LabTitle(shortcut, 72.dp, 24.sp)
                Text(
                    listOfNotNull(storeLabelOf(shortcut), playtimeLabel(stats?.ms ?: 0L), lastPlayedLabel(context, stats?.lastPlayed ?: 0L), shortcut.container.name).joinToString(" · "),
                    color = SimpleMuted, fontSize = 13.sp, maxLines = 2,
                )
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    LabButton(L("Play"), primary = true, icon = Icons.Filled.PlayArrow, requester = playFocus) { launcher.requestLaunch(shortcut) }
                    LabButton("", icon = Icons.Filled.MoreHoriz) { menuOpen = true }
                }
                if (locked) Text(lockNotice, color = MaterialTheme.colorScheme.tertiary, fontSize = 12.sp, maxLines = 3)
            }
        }

        val grid: @Composable (Modifier) -> Unit = { m ->
            Column(m, verticalArrangement = Arrangement.spacedBy(10.dp)) {
                quick.chunked(cols).forEach { row ->
                    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                        row.forEach { (def, label) -> QuickTile(def, label, Modifier.weight(1f).height(tileH)) }
                        repeat(cols - row.size) { Spacer(Modifier.weight(1f)) }
                    }
                }
                // Container (a move to another one), Mods, Lab's Game details (the details, the pictures and this game's
                // background) and All settings.
                val nav = listOfNotNull(
                    if (wine) NavTile(L("Container"), shortcut.container.name, 1, blocked = locked) {
                        leave()
                        GamesScreenRequests.pending = GamesScreenRequests.Request(GameMenuAction.MOVE_TO_CONTAINER, shortcut.file.path)
                    } else null,
                    mods?.let { g -> NavTile(L("Mods"), g.enabledNames().ifEmpty { "—" }, 2, blocked = locked) { modsOpen = true } },
                    NavTile(L("Game details"), L("Details, artwork, background ›"), 2) { onNavigate(LabRoutes.details(shortcut.file.path)) },
                    NavTile(L("Everything else"), L("All settings ›"), 1) { onNavigate(DeckSettingsRoutes.game(shortcut.file.path)) },
                )
                nav.chunked(cols).forEach { row ->
                    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                        row.forEach { t ->
                            Column(
                                verticalArrangement = Arrangement.spacedBy(4.dp),
                                modifier = Modifier.weight(1f).height(tileH).labPanel().labTile(onClick = { if (t.blocked) lockedToast() else t.onClick() })
                                    .then(if (t.blocked) Modifier.alpha(0.45f) else Modifier).padding(12.dp),
                            ) {
                                LabTileLabel(t.label)
                                Text(t.value, color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = t.lines, overflow = TextOverflow.Ellipsis)
                            }
                        }
                        repeat(cols - row.size) { Spacer(Modifier.weight(1f)) }
                    }
                }
                // The saved FPS of its sessions (a chart), or its playtime until it has one. A opens Properties (times
                // played, playtime and Reset), as the game menu's Properties does.
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    val fps = remember(resumeTick) { com.winlator.star.ui.deck.readFpsStats(context, shortcut) }
                    Column(
                        Modifier.weight(1f).height(if (fps != null) 110.dp else tileH).labPanel()
                            .labTile(onClick = { if (locked) lockedToast() else actions.perform(GameMenuAction.PROPERTIES, shortcut) }).padding(12.dp),
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                    ) {
                        if (fps != null) {
                            LabTileLabel(if (fps.history.size == 1) L("FPS · last session") else L("FPS · last %1\$s sessions", fps.history.size))
                            Text(
                                L("%1\$s avg", fps.lastAvg.roundToInt()) + (if (fps.lastLow > 0) L(" · 1%% low %1\$s", fps.lastLow) else "") + " · ${playtimeLabel(stats?.ms ?: 0L)}",
                                color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 15.sp, maxLines = 1,
                            )
                            LabSparkline(fps.history, Modifier.fillMaxWidth().weight(1f))
                        } else {
                            LabTileLabel(L("Playtime"))
                            Text(
                                (stats?.count ?: 0).let { n -> if (n == 1) L("%1\$s · 1 session", playtimeLabel(stats?.ms ?: 0L)) else L("%1\$s · %2\$s sessions", playtimeLabel(stats?.ms ?: 0L), n) },
                                color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 1,
                            )
                        }
                    }
                }
                // This game's caches: the shader cache, FEX's code cache and their size (A: the next value, X: every value),
                // then Prepare shaders (Wine games).
                val cacheItems: List<@Composable (Modifier) -> Unit> =
                    cacheQuick.map { (def, label) -> @Composable { m: Modifier -> QuickTile(def, label, m) } } +
                        (if (wine) listOf(@Composable { m: Modifier -> PrepareShadersTile(shortcut, resumeTick, locked, m) }) else emptyList())
                cacheItems.chunked(cols).forEach { row ->
                    Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                        row.forEach { it(Modifier.weight(1f).height(tileH)) }
                        repeat(cols - row.size) { Spacer(Modifier.weight(1f)) }
                    }
                }
                // Its Game details (genres, release year, Metacritic, description), as the launch screen shows them.
                if (details.hasDisplayableDetails()) {
                    val facts = listOfNotNull(
                        details.releaseYear,
                        details.genres.takeIf { it.isNotEmpty() }?.joinToString(", "),
                        details.metacritic?.let { L("Metacritic %1\$s", it) },
                    ).joinToString(" · ")
                    Column(
                        verticalArrangement = Arrangement.spacedBy(4.dp),
                        modifier = Modifier.fillMaxWidth().labPanel().labTile(onClick = { onNavigate(LabRoutes.details(shortcut.file.path)) }).padding(12.dp),
                    ) {
                        LabTileLabel(L("About this game"))
                        if (facts.isNotEmpty()) Text(facts, color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 15.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
                        details.description?.let { Text(it, color = SimpleMuted, fontSize = 13.sp, maxLines = 4, overflow = TextOverflow.Ellipsis) }
                    }
                }
            }
        }

        if (portrait) {
            Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(12.dp), verticalArrangement = Arrangement.spacedBy(14.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(14.dp)) {
                    SimpleCover(shortcut, Modifier.width(150.dp).height(200.dp), title = false)
                    header(Modifier.weight(1f))
                }
                grid(Modifier.fillMaxWidth())
            }
        } else {
            Row(Modifier.fillMaxSize().padding(start = 18.dp, end = 18.dp, top = 4.dp, bottom = 18.dp), horizontalArrangement = Arrangement.spacedBy(18.dp)) {
                Column(Modifier.width(230.dp), verticalArrangement = Arrangement.spacedBy(14.dp)) {
                    SimpleCover(shortcut, Modifier.fillMaxWidth().height(300.dp), title = false)
                    header(Modifier.fillMaxWidth())
                }
                grid(Modifier.weight(1f).verticalScroll(rememberScrollState()))
            }
        }
    }

    pickerFor?.let { (def, label) ->
        val c = def.control(env, values)
        SimplePicker(
            title = label,
            options = optionsOf(c),
            current = source.value(def),
            customLabel = null,
            onDismiss = { pickerFor = null },
            onPick = { v -> pickerFor = null; take(def, v) },
            onCustom = { pickerFor = null },
            onDownload = LabDownloads.typesFor(def.id, env)?.let { { pickerFor = null; downloadFor = def to label } },
        )
    }
    downloadFor?.let { (def, label) ->
        val types = LabDownloads.typesFor(def.id, env)
        if (types == null) downloadFor = null
        else LabDownloadPicker(types, onClose = {
            downloadFor = null
            downloadScope.launch {
                // Back to the picker with the list read again; nothing is picked for the user.
                runCatching { LabDownloads.refresh(def.id, env) }
                pickerFor = def to label
                if (LabDownloads.downloading()) {
                    LabDownloads.awaitDownloads()
                    runCatching { LabDownloads.refresh(def.id, env) }
                }
            }
        })
    }
    confirm?.let { (def, v) ->
        val ask = def.confirm?.invoke(v)
        if (ask == null) { confirm = null; commit(def, v) }
        else SimpleActionSheet(
            title = ask.title,
            message = ask.body,
            actions = listOf(MenuAction(ask.confirmLabel, { confirm = null; commit(def, v) }), MenuAction(L("Cancel"), { confirm = null })),
            onDismiss = { confirm = null },
        ) { it.run() }
    }
    if (menuOpen) {
        LabGameMenu(
            shortcut = shortcut,
            subtitle = storeLabelOf(shortcut) + " · " + playtimeLabel(stats?.ms ?: 0L),
            onDismiss = { menuOpen = false },
            onPlay = { menuOpen = false; launcher.requestLaunch(shortcut) },
            onAction = { menuOpen = false; actions.perform(it, shortcut) },
            onContainer = { menuOpen = false; onNavigate(DeckSettingsRoutes.container(shortcut.container.id)) },
            onDetails = { tab -> menuOpen = false; onNavigate(LabRoutes.details(shortcut.file.path, tab)) },
        )
    }
    ShortcutActionDialogs(actions)
    // Properties' Reset: the playtime tile reads the stats again once it closes.
    val propertiesOpen = actions.propertiesShortcut != null
    var propertiesWasOpen by remember { mutableStateOf(false) }
    LaunchedEffect(propertiesOpen) {
        if (propertiesWasOpen && !propertiesOpen) resumeTick++
        propertiesWasOpen = propertiesOpen
    }
    if (modsOpen && mods != null) {
        LabModsDialog(
            mods,
            onChange = {
                // Into the game's own extras, saved at once like the tiles.
                mods.write { k, v -> source.extras.put(k, v) }
                source.save { ok -> if (!ok) Toast.makeText(context, L("Could not save"), Toast.LENGTH_SHORT).show() }
            },
            onDismiss = { modsOpen = false },
        )
    }
    ShortcutLaunchDialogs(launcher, onRemove = { val removed = vm.remove(it, context); if (removed) leave(); removed })
}

/**
 * The entry [path] became after a rename (the name is the file's name): the one game in the same folder that runs the same
 * [exe] and was not in the list before ([known]); when there are more, the one Lab's Game details just renamed
 * (LabArt.selected). Null when it can't be told, and the page goes back.
 */
private fun renamedFrom(path: String, exe: String?, list: List<Shortcut>, known: Set<String>): Shortcut? {
    if (exe.isNullOrEmpty()) return null
    val dir = File(path).parent ?: return null
    val found = list.filter { it.file.path != path && it.file.path !in known && it.file.parent == dir && it.path == exe }
    return found.singleOrNull() ?: found.firstOrNull { it.file.path == LabArt.selected?.file?.path }
}

/**
 * The game page's Prepare shaders tile (core.PrepareShaders): compiles the pipelines recorded while the game played,
 * with the driver of that launch, so its shader cache is warm before it starts. A starts it (and cancels it while it
 * runs); after a driver change it is marked to run at the next start, where the launch has that driver's setup.
 */
@Composable
private fun PrepareShadersTile(shortcut: Shortcut, tick: Int, locked: Boolean, m: Modifier) {
    val context = LocalContext.current
    val jobs by com.winlator.star.core.PrepareShaders.jobs.collectAsState()
    val job = jobs[shortcut.file.path]
    val running = job != null && !job.finished
    val state = remember(shortcut.file.path, tick, job?.finished, job?.error) {
        com.winlator.star.core.PrepareShaders.state(context, shortcut)
    }
    var marked by remember(shortcut.file.path, tick) { mutableStateOf(com.winlator.star.core.PrepareShaders.markedForNextStart(shortcut)) }
    val accent = MaterialTheme.colorScheme.primary
    val p = job?.progress
    val pct = if (p != null && p.total > 0) (p.done * 100 / p.total) else 0
    fun act() {
        if (locked) return
        when {
            running -> com.winlator.star.core.PrepareShaders.cancel()
            state is com.winlator.star.core.PrepareShaders.State.Recorded -> com.winlator.star.core.PrepareShaders.start(context, shortcut)
            state is com.winlator.star.core.PrepareShaders.State.DriverChanged -> {
                marked = !marked
                com.winlator.star.core.PrepareShaders.markForNextStart(shortcut, marked)
            }
            else -> {}
        }
    }
    Column(
        verticalArrangement = Arrangement.spacedBy(4.dp),
        modifier = m.labPanel().labTile(onClick = { act() }).then(if (locked) Modifier.alpha(0.45f) else Modifier).padding(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            LabTileLabel(if (running) L("Preparing shaders · %1\$s%%", pct) else L("Prepare shaders"))
            Spacer(Modifier.weight(1f))
            if (running && p != null && p.done > 0 && p.total > 0) {
                val elapsed = System.currentTimeMillis() - p.startedAt
                val left = elapsed * (p.total - p.done) / p.done / 1000
                Text(if (left >= 60) L("%1\$s min left", (left + 59) / 60) else L("%1\$s s left", left), color = SimpleMuted, fontSize = 10.sp, fontWeight = FontWeight.Bold)
            }
        }
        Row(verticalAlignment = Alignment.CenterVertically) {
            val (text, dim) = when {
                running -> (if (p != null && p.total > 0) "${"%,d".format(p.done)} / ${"%,d".format(p.total)}" else L("Starting…")) to false
                job?.error != null && job.finished -> job.error to true
                state is com.winlator.star.core.PrepareShaders.State.Recorded && state.preparedAt > 0 ->
                    L("Ready ✓ · %1\$s s", state.preparedSeconds) to false
                state is com.winlator.star.core.PrepareShaders.State.Recorded -> L("Recorded") to false
                state is com.winlator.star.core.PrepareShaders.State.DriverChanged -> (if (marked) L("At next start ✓") else L("Driver changed")) to false
                state is com.winlator.star.core.PrepareShaders.State.NotRecorded -> L("Play once first") to true
                else -> L("Shader cache off") to true
            }
            Text(text, color = if (dim) SimpleMuted else SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 1,
                overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f))
            val label = when {
                running -> L("Cancel")
                state is com.winlator.star.core.PrepareShaders.State.Recorded && state.preparedAt > 0 -> L("Again")
                state is com.winlator.star.core.PrepareShaders.State.Recorded -> L("Prepare")
                state is com.winlator.star.core.PrepareShaders.State.DriverChanged -> if (marked) L("Undo") else L("Prepare")
                else -> null
            }
            if (label != null) {
                val primary = !running && !(state is com.winlator.star.core.PrepareShaders.State.Recorded && state.preparedAt > 0) && !marked
                LabButton(label, primary = primary, icon = if (primary) Icons.Filled.PlayArrow else null) { act() }
            }
        }
        if (running) {
            Box(Modifier.fillMaxWidth().height(4.dp).background(SimpleCard, SimpleShape)) {
                Box(Modifier.fillMaxWidth(pct / 100f).height(4.dp).background(accent, SimpleShape))
            }
        }
    }
}
