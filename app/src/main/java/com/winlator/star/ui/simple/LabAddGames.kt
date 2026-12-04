package com.winlator.star.ui.simple

import android.graphics.Bitmap
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.RowScope
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Android
import androidx.compose.material.icons.filled.ChevronRight
import androidx.compose.material.icons.filled.DesktopWindows
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.InsertDriveFile
import androidx.compose.material.icons.filled.Search
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import coil.compose.SubcomposeAsyncImage
import coil.request.CachePolicy
import coil.request.ImageRequest
import com.winlator.star.androidgames.AndroidGames
import com.winlator.star.container.Container
import com.winlator.star.core.GameFolderScanner
import com.winlator.star.store.SteamSdInstall
import com.winlator.star.store.SteamStoreSearch
import com.winlator.star.store.WindowsSteamClient
import com.winlator.star.ui.screens.AndroidPickerTab
import com.winlator.star.ui.screens.PickerItem
import com.winlator.star.ui.screens.SteamResultThumbnail
import com.winlator.star.ui.screens.displayName
import com.winlator.star.ui.screens.loadIcon
import java.io.File
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.withContext

// Lab's versions of the "Add games" popups (GameActionsHost, AndroidGamePicker): the same state and handlers as the stock
// and XMB dialogs they stand in for, passed as plain parameters, drawn with the Lab dialog kit (LabGameActions.kt).

/** "Add games": what to add (one .exe, a games folder, Android games, Windows Steam x64). */
@Composable
internal fun LabImportMethodDialog(onDismiss: () -> Unit, onExe: () -> Unit, onFolder: () -> Unit, onAndroid: () -> Unit, onWindowsSteam: () -> Unit) {
    val first = rememberLabFirstFocus()
    LabActionDialog(
        title = L("Add games"),
        onDismiss = onDismiss,
        buttons = { LabActionButton(L("Cancel"), onClick = onDismiss) },
    ) {
        LabActionRow(L("Add game EXE"), subtitle = L("Pick one game's .exe file"), icon = Icons.Filled.InsertDriveFile, requester = first, onClick = onExe)
        LabActionRow(L("Add games folder"), subtitle = L("Pick the folder holding all your games — each one is scanned for its .exe"), icon = Icons.Filled.Folder, onClick = onFolder)
        LabActionRow(L("Add Android game"), subtitle = L("Pick games installed on this phone — they open as normal Android apps"), icon = Icons.Filled.Android, onClick = onAndroid)
        LabActionRow(L("Add Windows Steam client x64"), subtitle = L("Valve's 64-bit Steam for Windows, downloaded from Steam"), icon = Icons.Filled.DesktopWindows, onClick = onWindowsSteam)
    }
}

/** The container a Wine import goes into. [systemPickerChecked] non-null (the .exe import): the system picker switch. */
@Composable
internal fun LabImportContainerDialog(
    containers: List<Container>,
    subtitle: String?,
    onPick: (Int) -> Unit,
    onDismiss: () -> Unit,
    systemPickerChecked: Boolean?,
    onSystemPickerChange: (Boolean) -> Unit,
) {
    LabContainerPickerDialog(
        title = L("Select container"),
        subtitle = subtitle,
        containers = containers,
        emptyText = L("No containers found."),
        onPick = onPick,
        onDismiss = onDismiss,
        systemPickerChecked = systemPickerChecked,
        onSystemPickerChange = onSystemPickerChange,
    )
}

/** "Scanning for games": the folder being scanned; Cancel stops waiting for it. */
@Composable
internal fun LabScanProgressDialog(root: String, onCancel: () -> Unit) {
    val first = rememberLabFirstFocus()
    LabActionDialog(
        title = L("Scanning for games"),
        onDismiss = onCancel,
        buttons = { LabActionButton(L("Cancel"), requester = first, onClick = onCancel) },
    ) {
        LabProgressLine(L("Looking for each game's .exe"), detail = root)
    }
}

/** A scanned game's cover (its first letter while it loads or when it has none). */
@Composable
private fun LabScanCover(url: String?, name: String) {
    SubcomposeAsyncImage(
        model = ImageRequest.Builder(LocalContext.current).data(url).memoryCachePolicy(CachePolicy.ENABLED).crossfade(true).build(),
        contentDescription = null,
        contentScale = ContentScale.Crop,
        modifier = Modifier.size(width = 36.dp, height = 50.dp).clip(SimpleShape),
        loading = { Box(Modifier.fillMaxSize().background(SimpleCard)) },
        error = {
            Box(Modifier.fillMaxSize().background(SimpleCard), contentAlignment = Alignment.Center) {
                Text(name.take(1).uppercase(), color = SimpleMuted, fontWeight = FontWeight.Bold, fontSize = 16.sp)
            }
        },
    )
}

/**
 * The review of a scanned games folder ("Found N games"): a tick row per game (its cover, name, folder and .exe; a
 * flagged pick says "Check this one") with Change beside it, [componentsFor] under it. While the import runs the list
 * gives way to its progress and nothing can be closed.
 */
@Composable
internal fun LabFolderReviewDialog(
    candidates: List<GameFolderScanner.Candidate>,
    selected: Set<String>,
    importing: Boolean,
    importProgress: Pair<Int, Int>?,
    onToggle: (GameFolderScanner.Candidate) -> Unit,
    onChangeExe: (GameFolderScanner.Candidate) -> Unit,
    onAdd: () -> Unit,
    onCancel: () -> Unit,
    componentsFor: @Composable (GameFolderScanner.Candidate) -> Unit,
) {
    val importable = candidates.count { !it.alreadyAdded }
    val skipped = candidates.size - importable
    val first = rememberLabFirstFocus()
    val firstPick = candidates.firstOrNull { !it.alreadyAdded }
    LabActionDialog(
        title = L("Found %1\$s", labCount(importable, "1 game", "%1\$s games")),
        subtitle = if (skipped > 0) L("%1\$s already added", skipped) else null,
        onDismiss = onCancel,
        dismissible = !importing,
        wide = true,
        scroll = false,
        buttons = {
            LabActionButton(L("Cancel"), enabled = !importing, onClick = onCancel)
            LabActionButton(
                if (importing) L("Adding…") else L("Add %1\$s", selected.size),
                primary = true,
                enabled = selected.isNotEmpty() && !importing,
                onClick = onAdd,
            )
        },
    ) {
        if (importing) {
            val done = importProgress?.first ?: 0
            val total = importProgress?.second ?: selected.size
            LabProgressLine(
                L("Adding %1\$s…", labCount(total, "1 game", "%1\$s games")),
                fraction = if (total > 0) done.toFloat() / total else null,
                trailing = if (total > 0) "$done / $total" else null,
                detail = L("Writing the shortcuts and fetching the cover art"),
            )
        } else {
            val warn = MaterialTheme.colorScheme.tertiary
            LazyColumn(modifier = Modifier.weight(1f, fill = false), verticalArrangement = Arrangement.spacedBy(4.dp), contentPadding = PaddingValues(vertical = 2.dp)) {
                items(candidates, key = { it.exe.absolutePath }) { c ->
                    val flagged = c.uncertain && !c.alreadyAdded
                    Column(Modifier.fillMaxWidth()) {
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            LabActionRow(
                                c.name,
                                modifier = Modifier.weight(1f),
                                subtitle = c.folder.name,
                                note = when {
                                    c.alreadyAdded -> L("Already added")
                                    flagged -> L("Check this one: %1\$s", c.exe.name)
                                    else -> c.exe.name
                                },
                                noteColor = if (flagged) warn else Color.Unspecified,
                                box = c.exe.absolutePath in selected,
                                enabled = !c.alreadyAdded,
                                requester = if (c === firstPick) first else null,
                                leading = { LabScanCover(c.coverUrl, c.name) },
                            ) { onToggle(c) }
                            // Every row, flagged or not: a confident pick can still be the wrong one.
                            if (!c.alreadyAdded) LabActionButton(L("Change")) { onChangeExe(c) }
                        }
                        componentsFor(c)
                    }
                }
            }
        }
    }
}

/** The "Components (n)" row under a scanned game, and the section itself once it is open. */
@Composable
internal fun LabScanComponents(count: Int, open: Boolean, onToggle: () -> Unit, content: @Composable () -> Unit) {
    Column(Modifier.fillMaxWidth().padding(start = 48.dp)) {
        LabActionRow((if (open) "▾ " else "▸ ") + L("Components (%1\$s)", count), onClick = onToggle)
        if (open) Box(Modifier.padding(start = 8.dp, end = 4.dp, bottom = 8.dp)) { content() }
    }
}

/** Every exe found in a scanned game's folder (where it sits in the folder under its name), and Browse… for another. */
@Composable
internal fun LabExePickerDialog(
    target: GameFolderScanner.Candidate,
    options: List<File>,
    onPick: (File) -> Unit,
    onBrowse: () -> Unit,
    onDismiss: () -> Unit,
) {
    val first = rememberLabFirstFocus()
    LabActionDialog(
        title = L("Choose the game's .exe"),
        subtitle = target.name,
        onDismiss = onDismiss,
        wide = true,
        scroll = false,
        buttons = {
            LabActionButton(L("Cancel"), onClick = onDismiss)
            // The real exe can be missing from the list if it was filtered as an installer / helper or sits deeper than the scan goes.
            LabActionButton(L("Browse…"), icon = Icons.Filled.Folder, onClick = onBrowse)
        },
    ) {
        LazyColumn(modifier = Modifier.weight(1f, fill = false), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            items(options, key = { it.absolutePath }) { exe ->
                val current = exe.absolutePath == target.exe.absolutePath
                val rel = exe.absolutePath.removePrefix(target.folder.absolutePath).removePrefix("/")
                LabActionRow(
                    exe.name,
                    subtitle = if (rel.contains('/')) rel.substringBeforeLast('/') else L("(folder root)"),
                    selected = current,
                    requester = if (current) first else null,
                ) { onPick(exe) }
            }
        }
    }
}

/**
 * "Confirm game": the game's name with Search Steam, the Steam results (the linked one first, marked), [components] under
 * them, Skip and Save.
 */
@Composable
internal fun LabConfirmGameDialog(
    name: String,
    onNameChange: (String) -> Unit,
    onNameClear: () -> Unit,
    searching: Boolean,
    onSearch: () -> Unit,
    results: List<SteamStoreSearch.SteamSuggestion>,
    linkedAppId: Int?,
    onPickResult: (SteamStoreSearch.SteamSuggestion) -> Unit,
    onSave: () -> Unit,
    onSkip: () -> Unit,
    onDismiss: () -> Unit,
    components: @Composable () -> Unit = {},
) {
    val save = rememberLabFirstFocus()
    LabActionDialog(
        title = L("Confirm game"),
        onDismiss = onDismiss,
        wide = true,
        buttons = {
            LabActionButton(L("Skip"), onClick = onSkip)
            LabActionButton(L("Save"), primary = true, requester = save, onClick = onSave)
        },
    ) {
        Row(Modifier.fillMaxWidth().padding(horizontal = 8.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            LabActionField(name, onNameChange, placeholder = L("Game name"), modifier = Modifier.weight(1f), onClear = onNameClear)
            LabActionButton(if (searching) L("Searching…") else L("Search Steam"), enabled = !searching && name.isNotBlank(), icon = Icons.Filled.Search, onClick = onSearch)
        }
        if (results.isNotEmpty()) {
            LabActionText(L("Tap a result to set the name + cover art:"), small = true)
            results.sortedByDescending { it.appId == linkedAppId }.forEach { hit ->
                val linked = hit.appId == linkedAppId
                LabActionRow(
                    hit.name,
                    subtitle = L("App ID: %1\$s", hit.appId),
                    note = if (linked) L("✓ Linked") else null,
                    noteColor = MaterialTheme.colorScheme.primary,
                    selected = linked,
                    leading = { SteamResultThumbnail(hit.appId) },
                ) { onPickResult(hit) }
            }
        } else if (searching) {
            LabProgressLine(L("Searching Steam…"))
        } else {
            LabActionText(L("Not the right game? Edit the name and tap Search Steam to pick the correct one."), small = true)
        }
        components()
    }
}

/**
 * Windows Steam client x64: the storage to put it on (a full one greyed out) and Download / Add, or the download's
 * progress, which can't be cancelled.
 */
@Composable
internal fun LabWindowsSteamDialog(
    title: String,
    places: List<WindowsSteamClient.Place>,
    pick: Int,
    onPick: (Int) -> Unit,
    progress: Int?,
    confirmText: String,
    confirmEnabled: Boolean,
    onConfirm: () -> Unit,
    onCancel: () -> Unit,
) {
    val running = progress != null
    val first = rememberLabFirstFocus(places.size)
    val buttons: @Composable RowScope.() -> Unit = {
        LabActionButton(L("Cancel"), onClick = onCancel)
        LabActionButton(confirmText, primary = true, enabled = confirmEnabled, onClick = onConfirm)
    }
    LabActionDialog(
        title = title,
        subtitle = if (running) null else L("Where should Steam go?"),
        onDismiss = onCancel,
        dismissible = !running,
        buttons = if (running) null else buttons,
    ) {
        if (progress != null) {
            LabProgressLine(L("Downloading Steam… %1\$s%%", progress), fraction = progress / 100f, detail = places.getOrNull(pick)?.let { L("Saving to %1\$s", L(it.label)) })
        } else if (places.isEmpty()) {
            LabProgressLine(L("Checking the storage…"))
        } else {
            places.forEachIndexed { i, place ->
                LabActionRow(
                    L(place.label),
                    subtitle = when {
                        place.hasClient -> L("Steam is already here")
                        place.fits -> L("%1\$s free", SteamSdInstall.fmtBytes(place.freeBytes))
                        else -> L("Not enough space (%1\$s free)", SteamSdInstall.fmtBytes(place.freeBytes))
                    },
                    selected = pick == i,
                    enabled = place.fits,
                    requester = if (i == pick.coerceAtLeast(0)) first else null,
                ) { onPick(i) }
            }
        }
    }
}

/** "Also uninstall Steam?": what would go, or its progress. Keeping is the default. */
@Composable
internal fun LabSteamUninstallDialog(plan: WindowsSteamClient.UninstallPlan?, running: Boolean, onUninstall: (WindowsSteamClient.UninstallPlan) -> Unit, onKeep: () -> Unit) {
    val keep = rememberLabFirstFocus(plan != null)
    val buttons: @Composable RowScope.() -> Unit = {
        LabActionButton(L("Uninstall"), danger = true, enabled = plan != null) { plan?.let(onUninstall) }
        LabActionButton(L("Keep Steam"), primary = true, requester = keep, onClick = onKeep)
    }
    LabActionDialog(
        title = L("Also uninstall Steam?"),
        onDismiss = onKeep,
        dismissible = !running,
        buttons = if (running) null else buttons,
    ) {
        if (running || plan == null) {
            LabProgressLine(if (running) L("Uninstalling Steam…") else L("Checking Steam's folder…"))
        } else {
            LabActionText(L("Deletes Steam from %1\$s (%2\$s).", plan.where, SteamSdInstall.fmtBytes(plan.bytes)), muted = false)
            if (plan.games > 0) LabActionText(labCount(plan.games, "Includes 1 game installed in Steam's folder.", "Includes %1\$s games installed in Steam's folder."))
            if (plan.keptGames > 0) LabActionText(labCount(plan.keptGames, "Keeps 1 game from Bannerlator's Steam store.", "Keeps %1\$s games from Bannerlator's Steam store."))
            if (plan.keptLibraries > 0) LabActionText(labCount(plan.keptLibraries, "1 library folder with games is kept.", "%1\$s library folders with games are kept."))
        }
    }
}

/** A Lab choice chip (Games / All apps): the accent fill when it is the current one. */
@Composable
private fun LabChoiceChip(text: String, selected: Boolean, enabled: Boolean, onClick: () -> Unit) {
    val accent = MaterialTheme.colorScheme.primary
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier
            .height(40.dp)
            .background(if (selected) accent.copy(alpha = 0.3f) else SimpleCard, SimpleShape)
            .labTile(onClick = { if (enabled) onClick() })
            .padding(horizontal = 14.dp),
    ) { Text(text, color = if (selected) SimpleStrong else SimpleInk, fontWeight = if (selected) FontWeight.Bold else FontWeight.SemiBold, fontSize = 14.sp, maxLines = 1) }
}

/** An item's icon (read off the main thread), its first letter until it is there. */
@Composable
private fun LabPickIcon(item: PickerItem) {
    val context = LocalContext.current
    val iconPx = with(LocalDensity.current) { 40.dp.roundToPx() }
    val icon by produceState<Bitmap?>(null, item.key) {
        value = withContext(Dispatchers.IO) { item.loadIcon(context.applicationContext, iconPx) }
    }
    Box(Modifier.size(40.dp).clip(SimpleShape), contentAlignment = Alignment.Center) {
        val bmp = icon
        if (bmp != null) Image(bitmap = bmp.asImageBitmap(), contentDescription = null, modifier = Modifier.fillMaxSize())
        else Box(Modifier.fillMaxSize().background(SimpleCard), contentAlignment = Alignment.Center) {
            Text(item.displayName().take(1).uppercase(), color = SimpleMuted, fontWeight = FontWeight.Bold, fontSize = 16.sp)
        }
    }
}

/**
 * "Add Android game": search, the tabs (Games, All apps, Shortcuts), the rows as tick rows with their icon (an app's shortcuts
 * and the create-shortcut screen open a list instead, with Back in the buttons), Add N / Cancel. [loading] while the installed
 * apps are read; [adding] while the entries are written. [countLine] is the count under the title.
 */
@Composable
internal fun LabAndroidGamePickerDialog(
    loading: Boolean,
    countLine: String,
    tab: AndroidPickerTab,
    onTabChange: (AndroidPickerTab) -> Unit,
    opened: AndroidGames.ShortcutApp?,
    onBack: () -> Unit,
    query: String,
    onQueryChange: (String) -> Unit,
    rows: List<PickerItem>,
    isChecked: (PickerItem) -> Boolean,
    isAdded: (PickerItem) -> Boolean,
    onItemClick: (PickerItem) -> Unit,
    adding: Boolean,
    chosenCount: Int,
    onAdd: () -> Unit,
    onDismiss: () -> Unit,
) {
    val first = remember { androidx.compose.ui.focus.FocusRequester() }
    val firstRow = rows.firstOrNull { !isAdded(it) }
    LabActionDialog(
        title = opened?.label ?: L("Add Android game"),
        subtitle = if (loading) L("Reading installed apps…") else countLine,
        onDismiss = onDismiss,
        dismissible = !adding,
        wide = true,
        scroll = false,
        buttons = {
            if (opened != null) LabActionButton(L("Back"), enabled = !adding, onClick = onBack)
            else LabActionButton(L("Cancel"), enabled = !adding, onClick = onDismiss)
            LabActionButton(
                when {
                    adding -> L("Adding…")
                    chosenCount == 0 -> L("Add")
                    else -> L("Add %1\$s", chosenCount)
                },
                primary = true,
                enabled = chosenCount > 0 && !adding,
                onClick = onAdd,
            )
        },
    ) {
        Row(Modifier.fillMaxWidth().padding(horizontal = 8.dp, vertical = 2.dp), verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            LabActionField(query, onQueryChange, placeholder = L("Search installed apps"), modifier = Modifier.weight(1f), onClear = { onQueryChange("") })
            LabChoiceChip(L("Games"), selected = tab == AndroidPickerTab.GAMES, enabled = !adding) { onTabChange(AndroidPickerTab.GAMES) }
            LabChoiceChip(L("All apps"), selected = tab == AndroidPickerTab.ALL, enabled = !adding) { onTabChange(AndroidPickerTab.ALL) }
            LabChoiceChip(L("Shortcuts"), selected = tab == AndroidPickerTab.SHORTCUTS, enabled = !adding) { onTabChange(AndroidPickerTab.SHORTCUTS) }
        }
        when {
            loading -> LabProgressLine(L("Reading installed apps…"))
            adding -> LabProgressLine(L("Adding %1\$s…", labCount(chosenCount, "1 game", "%1\$s games")), detail = L("Writing the shortcuts"))
            else -> {
                if (tab == AndroidPickerTab.GAMES && rows.isEmpty() && query.isBlank()) LabActionText(L("Some games don't tell Android they are games — try All apps."), small = true)
                if (tab == AndroidPickerTab.SHORTCUTS && opened == null) LabActionText(L("Shortcuts that apps make for single games on the home screen can't be listed by Android."), small = true)
                LazyColumn(modifier = Modifier.weight(1f, fill = false).heightIn(min = 0.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    items(rows, key = { it.key }) { item ->
                        val added = isAdded(item)
                        val requester = if (item == firstRow) first else null
                        when (item) {
                            is PickerItem.App -> LabActionRow(
                                item.app.label,
                                subtitle = if (added) L("Already added") else item.app.packageName,
                                box = added || isChecked(item),
                                enabled = !added,
                                requester = requester,
                                leading = { LabPickIcon(item) },
                            ) { onItemClick(item) }
                            is PickerItem.ShortcutApp -> LabActionRow(
                                item.app.label,
                                subtitle = listOfNotNull(
                                    item.app.shortcuts.takeIf { it.isNotEmpty() }?.let { labCount(it.size, "1 shortcut", "%1\$s shortcuts") },
                                    item.app.createActivities.takeIf { it.isNotEmpty() }?.let { L("has a create-shortcut screen") },
                                ).joinToString(" · "),
                                icon = Icons.Filled.ChevronRight,
                                leading = { LabPickIcon(item) },
                            ) { onItemClick(item) }
                            is PickerItem.Pick -> LabActionRow(
                                item.pick.label,
                                subtitle = if (added) L("Already added") else L("Shortcut"),
                                box = added || isChecked(item),
                                enabled = !added,
                                requester = requester,
                                leading = { LabPickIcon(item) },
                            ) { onItemClick(item) }
                            is PickerItem.Create -> LabActionRow(
                                item.ownLabel ?: L("Create a shortcut…"),
                                subtitle = L("Opens the app's own shortcut screen"),
                                icon = Icons.Filled.ChevronRight,
                                leading = { LabPickIcon(item) },
                            ) { onItemClick(item) }
                        }
                    }
                }
            }
        }
    }
    // The first row not yet added once the list is there (the search field would open the keyboard).
    LaunchedEffect(loading, firstRow?.key) {
        if (loading || firstRow == null) return@LaunchedEffect
        delay(120)
        runCatching { first.requestFocus() }
    }
}
