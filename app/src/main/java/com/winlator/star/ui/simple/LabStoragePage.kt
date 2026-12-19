package com.winlator.star.ui.simple

import android.content.Context
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Dashboard
import androidx.compose.material.icons.filled.DeleteSweep
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.Inventory2
import androidx.compose.material.icons.filled.SportsEsports
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.winlator.star.core.AppStorage
import com.winlator.star.store.DownloadActions
import com.winlator.star.store.MoveGameStorage
import com.winlator.star.store.MoveProgressDialog
import com.winlator.star.store.MoveStorageDialog
import com.winlator.star.store.MoveTargetDialog
import com.winlator.star.store.SteamLibraryLocations
import com.winlator.star.store.download.DownloadRegistry
import com.winlator.star.ui.deck.SoraFamily
import com.winlator.star.ui.findActivity
import com.winlator.star.ui.theme.AppThemeState
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.util.Locale

internal object LabStorageRoutes {
    /** Under "simple_tools", so the rail keeps Files & tools lit. */
    const val PAGE = "simple_tools_storage"
}

/** The last measurement and a running one, kept for the whole process so the page opens at once the next time. */
private object StorageScanState {
    val result = mutableStateOf<AppStorage.Result?>(null)
    val scanning = mutableStateOf(false)
    val progress = mutableFloatStateOf(0f)
    val folderPart = mutableStateOf(false)
    /** An action that is running ("Freeing up space…"), shown over the page. */
    val busy = mutableStateOf<String?>(null)
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    fun loadOnce(ctx: Context) {
        if (result.value != null) return
        scope.launch { if (result.value == null) result.value = AppStorage.load(ctx) }
    }

    fun start(ctx: Context) {
        if (scanning.value) return
        scanning.value = true
        progress.floatValue = 0f
        folderPart.value = false
        val app = ctx.applicationContext
        scope.launch {
            val r = runCatching {
                AppStorage.scan(app, { f, what -> progress.floatValue = f; if (what == "folders") folderPart.value = true }, partial = { p ->
                    // The inside-the-app part is ready: show it, keep the last game folders until the new ones are in.
                    val old = result.value
                    result.value = AppStorage.Result(p.time, p.androidTotal, p.inside, old?.folders ?: emptyList(), old?.volumes ?: p.volumes)
                })
            }.getOrNull()
            if (r != null) result.value = r
            scanning.value = false
        }
    }

    /** Takes [keys] out of the shown result after they were removed (the next check measures again). */
    fun drop(keys: Set<String>) {
        val r = result.value ?: return
        val gone = r.inside.filter { it.key in keys }.sumOf { it.bytes }
        result.value = AppStorage.Result(r.time, (r.androidTotal - gone).coerceAtLeast(0L), r.inside.filterNot { it.key in keys },
            r.folders.filterNot { it.key in keys }, r.volumes)
    }

    fun launch(block: suspend () -> Unit) { scope.launch { block() } }
}

/** Sizes as Android shows them: decimal units. */
internal fun storageSize(bytes: Long): String {
    val gb = bytes / 1e9
    return when {
        gb >= 100 -> String.format(Locale.ENGLISH, "%.0f GB", gb)
        gb >= 10 -> String.format(Locale.ENGLISH, "%.1f GB", gb)
        gb >= 1 -> String.format(Locale.ENGLISH, "%.2f GB", gb)
        bytes >= 1_000_000 -> String.format(Locale.ENGLISH, "%.0f MB", bytes / 1e6)
        else -> String.format(Locale.ENGLISH, "%.0f KB", bytes / 1e3)
    }
}

/** The bar's order and colours (categorical slots, validated for the dark and the light Lab look). */
private val BAR_ORDER = listOf(
    AppStorage.Kind.GAMES, AppStorage.Kind.CONTAINERS, AppStorage.Kind.WINE, AppStorage.Kind.SYSTEM,
    AppStorage.Kind.COMPONENTS, AppStorage.Kind.CACHES, AppStorage.Kind.APP,
)
private val DARK = listOf(0xFF338CED, 0xFFE76624, 0xFF00A888, 0xFFD28E05, 0xFFE24D8B, 0xFF0AAC23, 0xFF9887EF)
private val LIGHT = listOf(0xFF257DE0, 0xFFF47230, 0xFF00B894, 0xFFF2A600, 0xFFEE7FAC, 0xFF008A17, 0xFF6A4CE2)

private fun kindColor(k: AppStorage.Kind?): Color? {
    val i = BAR_ORDER.indexOf(k ?: return null)
    return Color((if (AppThemeState.labLight) LIGHT else DARK)[i])
}

private fun kindName(k: AppStorage.Kind): String = when (k) {
    AppStorage.Kind.GAMES -> L("Games inside the app")
    AppStorage.Kind.CONTAINERS -> L("Containers")
    AppStorage.Kind.WINE -> L("Wine layers")
    AppStorage.Kind.SYSTEM -> L("Base system and Steam")
    AppStorage.Kind.COMPONENTS -> L("Components")
    AppStorage.Kind.CACHES -> L("App caches")
    AppStorage.Kind.APP -> L("App itself")
}

/**
 * Files & tools › Storage: what Bannerlator keeps on the device, the way Android counts it, with the game folders it
 * uses outside the app; each part can be opened in the file manager, cleared, deleted, uninstalled or moved.
 */
@Composable
internal fun LabStoragePage(onNavigate: (String) -> Unit, onBack: () -> Unit) {
    val context = LocalContext.current
    val result by StorageScanState.result
    val scanning by StorageScanState.scanning
    val progress by StorageScanState.progress
    val folderPart by StorageScanState.folderPart
    val busy by StorageScanState.busy
    val actions = remember(context) { context.findActivity()?.let { DownloadActions(it) } }
    remember(context) { runCatching { DownloadActions.prepare(context) } }

    LaunchedEffect(Unit) {
        StorageScanState.loadOnce(context)
        // A first visit, or a check older than an hour: measure again (the last result shows meanwhile).
        val last = withContext(Dispatchers.IO) { StorageScanState.result.value ?: AppStorage.load(context) }
        if (last == null || System.currentTimeMillis() - last.time > 60 * 60 * 1000L) StorageScanState.start(context)
    }

    // Moving a Steam game: the store's own move (copy, check, re-point shortcuts, then delete), as on its game page.
    var moveName by remember { mutableStateOf("") }
    var moveTargets by remember { mutableStateOf<List<SteamLibraryLocations.Location>?>(null) }
    var movePlan by remember { mutableStateOf<MoveGameStorage.Plan?>(null) }
    var moveProgress by remember { mutableStateOf<MoveGameStorage.Progress?>(null) }
    var moveCancel by remember { mutableStateOf(false) }

    fun planMove(appId: Int, target: SteamLibraryLocations.Location?) {
        StorageScanState.launch {
            val plan = runCatching { MoveGameStorage.buildPlan(context, appId, target = target) }
            withContext(Dispatchers.Main) {
                moveProgress = null
                plan.onSuccess { movePlan = it }.onFailure { toast(context, it.message ?: L("This game cannot be moved.")) }
            }
        }
    }

    fun startMove(item: AppStorage.Item, appId: Int) {
        if (MoveGameStorage.moveInProgress) { toast(context, L("A move is already running.")); return }
        moveName = item.gameTitle ?: item.title
        pendingMoveId = appId
        moveProgress = MoveGameStorage.Progress(MoveGameStorage.Phase.VERIFYING)
        StorageScanState.launch {
            val targets = runCatching { MoveGameStorage.moveTargets(context, appId) }.getOrDefault(emptyList())
            withContext(Dispatchers.Main) {
                when {
                    targets.isEmpty() -> { moveProgress = null; toast(context, L("There is no other place to move it to.")) }
                    targets.size > 1 -> { moveProgress = null; moveTargets = targets }
                    else -> planMove(appId, targets.first())
                }
            }
        }
    }

    fun runOps(label: String, list: List<Pair<AppStorage.Item, AppStorage.Op>>) {
        StorageScanState.busy.value = label
        StorageScanState.launch {
            val done = HashSet<String>()
            var freed = 0L
            val errors = ArrayList<String>()
            for ((item, op) in list) {
                val err = AppStorage.run(context, op)
                if (err == null) { done += item.key; freed += item.bytes } else errors += "${item.title}: $err"
            }
            withContext(Dispatchers.Main) {
                StorageScanState.busy.value = null
                StorageScanState.drop(done)
                toast(context, if (errors.isEmpty()) L("Freed %1\$s", storageSize(freed)) else errors.first())
            }
        }
    }

    fun opAction(item: AppStorage.Item, op: AppStorage.Op, prefix: String? = null): MenuAction? {
        val size = storageSize(item.bytes)
        fun named(s: String) = if (prefix == null) s else "$s · $prefix"
        return when (op) {
            is AppStorage.Op.Clear -> MenuAction(named(L("Clear")), { runOps(L("Clearing…"), listOf(item to op)) },
                confirm = L("Frees %1\$s. It fills again the next time it is needed.", size))
            is AppStorage.Op.Delete -> MenuAction(named(L("Delete")), { runOps(L("Deleting…"), listOf(item to op)) }, danger = true,
                confirm = L("Frees %1\$s. This cannot be undone.", size))
            is AppStorage.Op.RemoveContent, is AppStorage.Op.RemoveDriver ->
                MenuAction(named(L("Delete")), { runOps(L("Deleting…"), listOf(item to op)) }, danger = true,
                    confirm = L("Frees %1\$s. You can download it again from Contents.", size))
            is AppStorage.Op.UninstallXbox -> MenuAction(named(L("Uninstall")), { runOps(L("Uninstalling…"), listOf(item to op)) }, danger = true,
                confirm = L("Frees %1\$s. Its shortcuts go too.", size))
            is AppStorage.Op.DeleteGameFolder -> MenuAction(named(L("Delete")), { runOps(L("Deleting…"), listOf(item to op)) }, danger = true,
                confirm = L("Deletes the folder (%1\$s) and the shortcuts that start it. This cannot be undone.", size))
            is AppStorage.Op.UninstallStore -> {
                val a = actions ?: return null
                MenuAction(named(L("Uninstall")), {
                    val e = DownloadRegistry.get(op.key)
                    if (e == null) toast(context, L("It is already gone.")) else { a.uninstall(e); StorageScanState.drop(setOf(item.key)) }
                }, danger = true, confirm = L("Frees %1\$s. Its shortcuts go too.", size))
            }
            is AppStorage.Op.MoveSteam -> MenuAction(named(L("Move")), { startMove(item, op.appId) })
        }
    }

    fun rowActions(item: AppStorage.Item, withView: Boolean = true): List<MenuAction> = buildList {
        item.ops.mapNotNull { opAction(item, it) }.forEach { add(it) }
        if (withView && item.dir != null) add(MenuAction(L("Open in File manager"), { onNavigate(LabToolRoutes.filesAt(File(item.dir))) }))
    }

    fun subtitle(item: AppStorage.Item): String = listOfNotNull(
        item.sub.takeIf { it.isNotBlank() },
        when {
            item.leftover -> L("Leftover")
            item.inUse -> null
            item.notUsed -> null
            item.rebuilds -> L("Fills again by itself")
            else -> null
        },
    ).joinToString(" · ")

    fun entry(item: AppStorage.Item, swatch: Color?): MenuEntry = MenuEntry(
        key = item.key,
        title = item.title,
        subtitle = subtitle(item).ifBlank { null },
        trailing = storageSize(item.bytes),
        swatch = swatch,
        group = item.group,
        current = item.inUse,
        actions = rowActions(item),
    )

    val res = result
    val inside = res?.inside.orEmpty()
    val folders = res?.folders.orEmpty()

    // Free up space: what is safe to remove, ticked; what fills again by itself, offered unticked. The small unused
    // component versions are one row.
    val candidates = (inside + folders).filter { it.suggest && it.ops.isNotEmpty() }
    val smallUnused = candidates.filter { it.kind == AppStorage.Kind.COMPONENTS && it.notUsed }
    val suggestions = (candidates.filterNot { it in smallUnused }.map { Sug(it.key, it.title,
        listOfNotNull(it.group.takeIf { g -> g.isNotBlank() }, subtitle(it).ifBlank { null }).joinToString(" · "), listOf(it), it.suggestOn) } +
        listOfNotNull(smallUnused.takeIf { it.isNotEmpty() }?.let { list ->
            Sug("components", L("Unused components"), L("%1\$s versions no container or game uses", list.size), list, true)
        })).sortedByDescending { it.bytes }
    val ticked = remember { mutableStateMapOf<String, Boolean>() }
    val picked = suggestions.filter { ticked[it.key] ?: it.on }
    val pickedBytes = picked.sumOf { it.bytes }
    val freeEntries = suggestions.map { s ->
        MenuEntry(
            key = "free:" + s.key, title = s.title, subtitle = s.sub.ifBlank { null },
            trailing = storageSize(s.bytes), toggle = ticked[s.key] ?: s.on,
            onA = { ticked[s.key] = !(ticked[s.key] ?: s.on) },
        )
    }
    val freeAction = if (picked.isNotEmpty()) MenuAction(
        L("Free %1\$s", storageSize(pickedBytes)),
        { runOps(L("Freeing up space…"), picked.flatMap { s -> s.items.map { it to it.ops.first() } }) },
        danger = true,
        confirm = picked.joinToString("\n") { "• " + it.title + " (" + storageSize(it.bytes) + ")" },
    ) else null

    // By game: every part that belongs to a game (its folder, leftovers, shader caches), added up.
    val games = (inside + folders).filter { it.game != null && it.game.isNotEmpty() }.groupBy { it.game!! }
        .map { (_, parts) -> parts.sortedByDescending { it.bytes } }
        .sortedByDescending { p -> p.sumOf { it.bytes } }
    val gameEntries = games.map { parts ->
        val main = parts.first()
        MenuEntry(
            key = "game:" + main.key,
            title = main.gameTitle ?: main.title,
            subtitle = parts.joinToString(" · ") { p -> partWhere(p) + " " + storageSize(p.bytes) },
            trailing = storageSize(parts.sumOf { it.bytes }),
            actions = parts.flatMap { p -> p.ops.mapNotNull { opAction(p, it, partName(p) + " " + storageSize(p.bytes) + if (p.notUsed) " · " + L("not used") else "") } } +
                listOfNotNull(main.dir?.let { d -> MenuAction(L("Open in File manager"), { onNavigate(LabToolRoutes.filesAt(File(d))) }) }),
        )
    }

    val banner = when {
        busy != null -> busy
        scanning && !folderPart -> L("Checking the app… %1\$s%%", (progress * 100).toInt())
        scanning -> L("Checking the game folders… %1\$s%%", (progress * 100).toInt())
        else -> null
    }

    SimpleMenuPage(
        overline = L("Files & tools"),
        title = L("Storage"),
        banner = banner,
        sections = listOf(
            MenuSection("overview", L("Overview"), Icons.Filled.Dashboard, emptyList(),
                content = { StorageOverview(res, scanning, progress, onCheck = { StorageScanState.start(context) }) }),
            MenuSection("free", L("Free up space"), Icons.Filled.DeleteSweep, freeEntries,
                empty = if (res == null) L("Checking…") else L("Nothing to free up."), primary = freeAction),
            MenuSection("app", L("In the app"), Icons.Filled.Inventory2, inside.map { entry(it, kindColor(it.kind)) },
                empty = L("Checking…")),
            MenuSection("folders", L("Game folders"), Icons.Filled.FolderOpen, folders.map { entry(it, null) },
                empty = if (scanning) L("Checking…") else L("No game folders found.")),
            MenuSection("games", L("By game"), Icons.Filled.SportsEsports, gameEntries,
                empty = if (scanning) L("Checking…") else L("No games found.")),
        ),
        onBack = onBack,
    )

    actions?.Dialogs()
    moveTargets?.let { t ->
        MoveTargetDialog(gameName = moveName, targets = t, onPick = { target ->
            moveTargets = null
            moveProgress = MoveGameStorage.Progress(MoveGameStorage.Phase.VERIFYING)
            // The plan needs the game's id: it is in the row the move started from.
            pendingMoveId?.let { planMove(it, target) }
        }, onDismiss = { moveTargets = null })
    }
    movePlan?.let { plan ->
        MoveStorageDialog(plan = plan, onConfirm = {
            movePlan = null
            moveCancel = false
            moveProgress = MoveGameStorage.Progress(MoveGameStorage.Phase.COPYING, 0L, plan.sizeBytes)
            StorageScanState.launch {
                val r = runCatching { MoveGameStorage.execute(context, plan, { moveCancel }) { p -> moveProgress = p } }
                withContext(Dispatchers.Main) {
                    moveProgress = null
                    toast(context, if (r.isSuccess) L("%1\$s moved to %2\$s", plan.gameName, plan.to.label)
                        else r.exceptionOrNull()?.message ?: L("The move failed. The game is still where it was."))
                    if (r.isSuccess) StorageScanState.start(context)
                }
            }
        }, onDismiss = { movePlan = null })
    }
    moveProgress?.let { p -> MoveProgressDialog(gameName = moveName, progress = p, onCancel = { moveCancel = true }) }
}

/** One row of Free up space: one item, or several small ones together. */
private class Sug(val key: String, val title: String, val sub: String, val items: List<AppStorage.Item>, val on: Boolean) {
    val bytes: Long get() = items.sumOf { it.bytes }
}

/** The id of the game a move was started for, while the place is being picked. */
private var pendingMoveId: Int? = null

private fun partName(p: AppStorage.Item): String = when {
    p.key.startsWith("dl:") -> L("Leftover download")
    p.key.contains(":shader:") -> L("Shader cache")
    p.key.startsWith("xbox:") || p.key.startsWith("steamint:") || p.key.startsWith("folder:") -> L("Game files")
    else -> p.title
}

/** Where a game's files are, for the By game line ("Game files · SD card 118 GB"). */
private fun partWhere(p: AppStorage.Item): String = when {
    p.key.startsWith("xbox:") || p.key.startsWith("steamint:") -> L("Game files") + " · " + L("in the app")
    p.key.startsWith("folder:") -> L("Game files") + " · " + p.group.substringBefore(" · ")
    else -> partName(p)
}

@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun StorageOverview(res: AppStorage.Result?, scanning: Boolean, progress: Float, onCheck: () -> Unit) {
    val context = LocalContext.current
    val check = remember { FocusRequester() }
    Column(
        Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(horizontal = 20.dp, vertical = 16.dp),
        verticalArrangement = Arrangement.spacedBy(14.dp),
    ) {
        Row(verticalAlignment = Alignment.Bottom, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            Text(if (res != null) storageSize(res.androidTotal) else "…", color = SimpleStrong, fontFamily = SoraFamily,
                fontWeight = FontWeight.ExtraBold, fontSize = 34.sp)
            Text(L("used by Bannerlator · the number Android shows"), color = SimpleMuted, fontSize = 13.sp, modifier = Modifier.padding(bottom = 6.dp))
        }
        if (res != null) {
            val parts = BAR_ORDER.map { it to res.kindBytes(it) }.filter { it.second > 0 }
            val total = parts.sumOf { it.second }.coerceAtLeast(1L)
            // One bar: each part's share, 2 dp apart, the ends rounded.
            Row(Modifier.fillMaxWidth().height(20.dp), horizontalArrangement = Arrangement.spacedBy(2.dp)) {
                parts.forEachIndexed { i, (k, b) ->
                    val shape = RoundedCornerShape(
                        topStart = if (i == 0) 4.dp else 0.dp, bottomStart = if (i == 0) 4.dp else 0.dp,
                        topEnd = if (i == parts.lastIndex) 4.dp else 0.dp, bottomEnd = if (i == parts.lastIndex) 4.dp else 0.dp,
                    )
                    Box(Modifier.weight((b.toFloat() / total).coerceAtLeast(0.006f)).height(20.dp).background(kindColor(k)!!, shape))
                }
            }
            FlowRow(horizontalArrangement = Arrangement.spacedBy(16.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                parts.forEach { (k, b) ->
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Box(Modifier.size(10.dp).background(kindColor(k)!!, RoundedCornerShape(2.dp)))
                        Spacer(Modifier.width(6.dp))
                        Text(kindName(k), color = SimpleInk, fontSize = 13.sp)
                        Spacer(Modifier.width(5.dp))
                        Text(storageSize(b), color = SimpleMuted, fontSize = 13.sp)
                    }
                }
            }
            if (res.folders.isNotEmpty()) {
                Box(Modifier.fillMaxWidth().height(1.dp).background(SimpleLine))
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(L("Plus games in your game folders:"), color = SimpleMuted, fontSize = 13.sp)
                    Text(storageSize(res.foldersTotal), color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp)
                }
            }
            // Each volume: Bannerlator's share, the rest, and what is free.
            res.volumes.forEach { v ->
                Column(verticalArrangement = Arrangement.spacedBy(5.dp)) {
                    Row(Modifier.fillMaxWidth()) {
                        Text(v.label, color = SimpleStrong, fontWeight = FontWeight.SemiBold, fontSize = 13.sp, modifier = Modifier.weight(1f))
                        Text(L("%1\$s free of %2\$s", storageSize(v.free), storageSize(v.total)), color = SimpleMuted, fontSize = 12.sp,
                            fontFamily = FontFamily.Monospace)
                    }
                    val used = (v.total - v.free).coerceAtLeast(0L)
                    val ours = v.ours.coerceAtMost(used)
                    val other = (used - ours).coerceAtLeast(0L)
                    val accent = MaterialTheme.colorScheme.primary
                    Row(Modifier.fillMaxWidth().height(10.dp), horizontalArrangement = Arrangement.spacedBy(2.dp)) {
                        listOf(ours to accent, other to SimpleDim, v.free to SimpleLine).filter { it.first > 0 }.forEach { (b, c) ->
                            Box(Modifier.weight((b.toFloat() / v.total.coerceAtLeast(1L)).coerceAtLeast(0.004f)).height(10.dp).background(c, SimpleShape))
                        }
                    }
                    Row(horizontalArrangement = Arrangement.spacedBy(14.dp)) {
                        LegendDot(accent, L("Bannerlator %1\$s", storageSize(ours)))
                        LegendDot(SimpleDim, L("Everything else %1\$s", storageSize(other)))
                        LegendDot(SimpleLine, L("Free"))
                    }
                }
            }
            Text(
                L("Checked %1\$s", android.text.format.DateFormat.getTimeFormat(context).format(java.util.Date(res.time))),
                color = SimpleDim, fontSize = 12.sp,
            )
        }
        if (scanning) LabBar(progress, Modifier.fillMaxWidth())
        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            LabButton(if (scanning) L("Checking…") else L("Check again"), primary = true, requester = check) { if (!scanning) onCheck() }
        }
    }
}

@Composable
private fun LegendDot(c: Color, text: String) {
    Row(verticalAlignment = Alignment.CenterVertically) {
        Box(Modifier.size(9.dp).background(c, RoundedCornerShape(2.dp)))
        Spacer(Modifier.width(5.dp))
        Text(text, color = SimpleMuted, fontSize = 11.sp)
    }
}
