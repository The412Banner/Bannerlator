package com.winlator.star.ui.screens.contents

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.widget.Toast
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.horizontalScroll
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.ExperimentalLayoutApi
import androidx.compose.foundation.layout.FlowRow
import androidx.compose.foundation.layout.IntrinsicSize
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxHeight
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.Apps
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.ChevronRight
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.Dns
import androidx.compose.material.icons.filled.DeveloperBoard
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.DeleteOutline
import androidx.compose.material.icons.filled.Download
import androidx.compose.material.icons.filled.Event
import androidx.compose.material.icons.filled.Extension
import androidx.compose.material.icons.filled.ExpandMore
import androidx.compose.material.icons.filled.FileDownload
import androidx.compose.material.icons.filled.FileUpload
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.FolderOpen
import androidx.compose.material.icons.filled.FolderSpecial
import androidx.compose.material.icons.filled.FolderZip
import androidx.compose.material.icons.filled.GridView
import androidx.compose.material.icons.filled.InstallDesktop
import androidx.compose.material.icons.filled.Inventory2
import androidx.compose.material.icons.filled.LocalBar
import androidx.compose.material.icons.filled.Memory
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.OpenInNew
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Restore
import androidx.compose.material.icons.filled.Save
import androidx.compose.material.icons.filled.Science
import androidx.compose.material.icons.filled.SdStorage
import androidx.compose.material.icons.filled.Search
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Share
import androidx.compose.material.icons.filled.Star
import androidx.compose.material.icons.filled.ViewInAr
import androidx.compose.material.icons.filled.Widgets
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.SnackbarDuration
import androidx.compose.material3.SnackbarHost
import androidx.compose.material3.SnackbarHostState
import androidx.compose.material3.SnackbarResult
import androidx.compose.material3.Divider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.NavigationRail
import androidx.compose.material3.NavigationRailItem
import androidx.compose.material3.NavigationRailItemDefaults
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Switch
import androidx.compose.material3.SwitchDefaults
import androidx.compose.material3.Tab
import androidx.compose.material3.TabRow
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.VerticalDivider
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.lifecycle.viewmodel.compose.viewModel
import com.winlator.star.R
import com.winlator.star.ui.deck.XmbInk
import com.winlator.star.ui.deck.XmbTapToEdit
import com.winlator.star.ui.deck.rememberXmbFocusGroup
import com.winlator.star.ui.deck.rememberXmbHighlightItem
import com.winlator.star.ui.deck.xmbDoneActions
import com.winlator.star.ui.deck.rememberXmbHome
import com.winlator.star.contents.AdrenotoolsManager
import com.winlator.star.contents.DriverGpuLabel
import com.winlator.star.contents.WaylandGameDriverManager
import com.winlator.star.contents.ContentProfile
import com.winlator.star.contents.ContentsManager
import com.winlator.star.store.download.ContentDownloadPhase
import com.winlator.star.store.download.ContentDownloadRegistry
import com.winlator.star.store.download.ContentDownloadState
import com.winlator.star.store.download.InstallProgressDialog
import com.winlator.star.ui.screens.XmbGroupColumn
import com.winlator.star.ui.screens.XmbGroupRow
import com.winlator.star.ui.screens.XmbPanelColumn
import com.winlator.star.ui.screens.adrenodownload.DriverFeed
import com.winlator.star.ui.screens.adrenodownload.DriverSourceStore
import com.winlator.star.ui.screens.MenuItemDivider
import com.winlator.star.ui.screens.OfficialSourceColor
import com.winlator.star.ui.screens.OutlinedAlertDialog
import com.winlator.star.ui.screens.SourceTagBadge
import com.winlator.star.ui.screens.outlinedMenuCard
import com.winlator.star.ui.screens.xmbBtn
import com.winlator.star.ui.screens.xmbListPadding
import com.winlator.star.ui.screens.xmbMenuBack
import com.winlator.star.ui.screens.xmbStop
import com.winlator.star.util.InAppFilePicker
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

private val InstalledGreen = Color(0xFF37C26B)
private val SavedBlue = Color(0xFF3D9BFF)

private enum class HubTab(val label: String, val railLabel: String) {
    DOWNLOAD("Download Components", "Download"),
    INSTALLED("Installed", "Installed"),
    MY_FILES("My Files", "My Files"),
    LINUX("Linux Runtime", "Linux"),
}

private fun tabIcon(t: HubTab): ImageVector = when (t) {
    HubTab.DOWNLOAD -> Icons.Filled.Download
    HubTab.MY_FILES -> Icons.Filled.Folder
    HubTab.INSTALLED -> Icons.Filled.CheckCircle
    HubTab.LINUX -> Icons.Filled.DeveloperBoard
}

/**
 * [hostTab] is for the Deck shell, which draws its own tab strip: when set (0 Download, 1 Installed,
 * 2 My Files, 3 Linux) only that tab's content is shown, without the rail or the TabRow. Classic
 * passes nothing and gets the screen exactly as before.
 */
@Composable
fun ContentsHubScreen(vm: ContentsHubViewModel = viewModel(), hostTab: Int? = null) {
    val cs = MaterialTheme.colorScheme
    var tab by remember { mutableStateOf(HubTab.DOWNLOAD) }
    // The Linux runtime is no longer offered (the Steam screen took its place); the tab stays only
    // where it is already installed, so it can still be updated or removed.
    val context = androidx.compose.ui.platform.LocalContext.current
    val tabs = remember { HubTab.values().filter { it != HubTab.LINUX || com.winlator.star.linux.LinuxRuntime.isInstalled(context) } }

    // Same wide/narrow signal the Download tab uses for master–detail governs the tab chrome:
    // narrow → top TabRow; wide → a left vertical NavigationRail, content filling the rest
    // (so landscape reads rail · repo-list · detail).
    BoxWithConstraints(modifier = Modifier.fillMaxSize().background(cs.background)) {
        val wide = maxWidth >= 760.dp
        if (hostTab != null) {
            HubTabContent(vm, HubTab.values()[hostTab.coerceIn(0, HubTab.values().size - 1)], wide)
        } else if (wide) {
            Row(modifier = Modifier.fillMaxSize()) {
                NavigationRail(containerColor = cs.background) {
                    tabs.forEach { t ->
                        NavigationRailItem(
                            selected = tab == t,
                            onClick = { tab = t },
                            icon = { Icon(tabIcon(t), contentDescription = null) },
                            label = { Text(t.railLabel, fontWeight = FontWeight.Bold, maxLines = 1) },
                            colors = NavigationRailItemDefaults.colors(
                                selectedIconColor = cs.primary,
                                selectedTextColor = cs.primary,
                                indicatorColor = cs.primary.copy(alpha = 0.16f),
                                unselectedIconColor = cs.onSurfaceVariant,
                                unselectedTextColor = cs.onSurfaceVariant,
                            ),
                        )
                    }
                }
                Box(modifier = Modifier.weight(1f).fillMaxHeight()) { HubTabContent(vm, tab, wide = true) }
            }
        } else {
            Column(modifier = Modifier.fillMaxSize()) {
                TabRow(
                    selectedTabIndex = tab.ordinal,
                    containerColor = cs.background,
                    contentColor = cs.primary,
                ) {
                    tabs.forEach { t ->
                        Tab(
                            selected = tab == t,
                            onClick = { tab = t },
                            text = { Text(t.label, fontWeight = FontWeight.Bold) },
                            selectedContentColor = cs.primary,
                            unselectedContentColor = cs.onSurfaceVariant,
                        )
                    }
                }
                // Weighted so the tab content gets the REMAINING height after the TabRow and its own
                // internal lists scroll within it (never clipped, incl. large interface scale).
                Box(modifier = Modifier.weight(1f).fillMaxWidth()) { HubTabContent(vm, tab, wide = false) }
            }
        }
    }

    // ── Shared install-progress popup ──────────────────────────────────────────────
    // The SAME composable + SAME cancel path the container-create sheet uses. It picks up any active
    // Contents install straight off the process-lifetime registry (keys are "contents::…" — see
    // ContentsInstaller.keyFor), so a download OR a from-file install both surface a live popup —
    // crucially the file-install path, which otherwise had no on-screen feedback at all.
    //
    // The popup holds its OWN snapshot rather than reading the registry live: while the registry entry
    // exists we keep [shown] synced to it (live progress + the terminal flip); once the launcher's
    // finally removes the entry (~2s after done) we KEEP the last snapshot so the finished popup — real
    // name, type chip, description, "Version … • build N" — stays up until the user taps Done/Close.
    val registry by ContentDownloadRegistry.states.collectAsState()
    var shownKey by remember { mutableStateOf<String?>(null) }
    var shown by remember { mutableStateOf<ContentDownloadState?>(null) }
    LaunchedEffect(registry) {
        val k = shownKey
        if (k == null) {
            // Attach to the next active Contents install once nothing is being shown.
            registry.entries.firstOrNull { it.key.startsWith("contents::") && !it.value.terminal }?.let {
                shownKey = it.key
                shown = it.value
            }
        } else {
            // Sync while the entry lives; after removal keep the last snapshot (don't null it out).
            registry[k]?.let { shown = it }
        }
    }
    shown?.let { st ->
        InstallProgressDialog(
            state = st,
            onCancel = { ContentDownloadRegistry.requestCancel(st.key) },
            onDismiss = {
                // Explicit close: drop the registry entry (frees the host to attach to the next
                // install) and clear the held snapshot.
                ContentDownloadRegistry.remove(st.key)
                shown = null
                shownKey = null
            },
        )
    }
}

@Composable
private fun HubTabContent(vm: ContentsHubViewModel, tab: HubTab, wide: Boolean) {
    when (tab) {
        // A single wide/narrow decision, taken once from the full screen width, drives BOTH the tab
        // chrome (rail vs top tabs) and the Download master–detail — so it's never rail + single-pane.
        HubTab.DOWNLOAD -> DownloadTab(vm, wide)
        HubTab.MY_FILES -> MyFilesTab(vm)
        HubTab.INSTALLED -> InstalledTab(vm)
        HubTab.LINUX -> LinuxRuntimeTab()
    }
}

// ── Download tab (master–detail) ───────────────────────────────────────────────
@Composable
private fun DownloadTab(vm: ContentsHubViewModel, wide: Boolean) {
    val sources by vm.sources.collectAsState()
    val selected by vm.selected.collectAsState()
    val query by vm.query.collectAsState()

    var showAdd by remember { mutableStateOf(false) }
    var showImport by remember { mutableStateOf(false) }
    var showSettings by remember { mutableStateOf(false) }
    var showLocation by remember { mutableStateOf(false) }
    var menuFor by remember { mutableStateOf<HubSource?>(null) }

    // Device/gesture back returns to the source list (both narrow single-pane and wide) instead of
    // leaving the Contents screen; only intercepts while a repo detail is open.
    BackHandler(enabled = selected != null) { vm.selectSource(null) }

    // [wide] is decided once from the FULL screen width (passed down), so a wide screen always gets
    // rail + master–detail and never rail + single-pane.
    if (wide) {
        Row(modifier = Modifier.fillMaxSize()) {
            Box(modifier = Modifier.width(360.dp).fillMaxHeight()) {
                // Left column always shows the search field + repo list (results go right).
                SourceListPane(vm, sources, query, selected, showInlineResults = false,
                    onAdd = { showAdd = true }, onImport = { showImport = true },
                    onSettings = { showSettings = true }, onMenu = { menuFor = it })
            }
            VerticalDivider(modifier = Modifier.fillMaxHeight(), color = MaterialTheme.colorScheme.outline)
            Box(modifier = Modifier.weight(1f).fillMaxHeight()) {
                // Right pane priority: active search → results (full width); else selected repo; else empty.
                when {
                    query.isNotBlank() -> SearchResultsPane(vm, Modifier.fillMaxSize().padding(top = 12.dp, start = 14.dp, end = 14.dp))
                    selected != null -> RepoDetail(vm, showBack = false)
                    else -> EmptyDetailPlaceholder()
                }
            }
        }
    } else {
        if (selected == null) {
            SourceListPane(vm, sources, query, selected, showInlineResults = true,
                onAdd = { showAdd = true }, onImport = { showImport = true },
                onSettings = { showSettings = true }, onMenu = { menuFor = it })
        } else {
            RepoDetail(vm, showBack = true)
        }
    }

    if (showAdd) AddRepoDialog(vm, onDismiss = { showAdd = false })
    if (showImport) ImportExportDialog(vm, onDismiss = { showImport = false })
    if (showSettings) SettingsDialog(vm,
        onDismiss = { showSettings = false },
        onLocation = { showSettings = false; showLocation = true })
    if (showLocation) LocationDialog(vm, onDismiss = { showLocation = false })
    menuFor?.let { RepoMenuDialog(vm, it, onDismiss = { menuFor = null }) }
}

@Composable
private fun SourceListPane(
    vm: ContentsHubViewModel,
    sources: List<HubSource>,
    query: String,
    selected: HubSource?,
    // Narrow: results replace the list inline when a query is active. Wide: false — the left column
    // always shows the search field + repo list, and results render in the right detail pane instead.
    showInlineResults: Boolean,
    onAdd: () -> Unit,
    onImport: () -> Unit,
    onSettings: () -> Unit,
    onMenu: (HubSource) -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    val xmbHome = rememberXmbHome()

    val searchField: @Composable () -> Unit = {
        // XMB home: tap-to-edit (A or a tap starts typing, Done / B ends it), so passing over it opens no keyboard.
        XmbTapToEdit(Modifier.fillMaxWidth()) { fieldModifier, stopEditing ->
            OutlinedTextField(
                value = query,
                onValueChange = { vm.setQuery(it) },
                modifier = fieldModifier,
                placeholder = { Text("Search all repositories…") },
                leadingIcon = { Icon(Icons.Filled.Search, null, tint = cs.onSurfaceVariant) },
                trailingIcon = {
                    if (query.isNotEmpty()) {
                        IconButton(onClick = { vm.setQuery("") }) {
                            Icon(Icons.Filled.Close, contentDescription = "Clear search", tint = cs.onSurfaceVariant)
                        }
                    }
                },
                singleLine = true,
                keyboardActions = xmbDoneActions(stopEditing),
            )
        }
    }
    val listHeader: @Composable () -> Unit = {
        Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
            Text("Select Online Repository", style = MaterialTheme.typography.titleMedium,
                color = cs.onSurface, modifier = Modifier.weight(1f))
            IconButton(onClick = { vm.reloadSources(); vm.refreshSelected() }, modifier = Modifier.xmbBtn(CircleShape)) {
                Icon(Icons.Filled.Refresh, "Refresh", tint = cs.primary)
            }
            IconButton(onClick = onImport, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.FileDownload, "Import list", tint = cs.primary) }
            IconButton(onClick = onSettings, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.Settings, "Settings", tint = cs.primary) }
            IconButton(onClick = onAdd, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.Add, "Add repository", tint = cs.primary) }
        }
    }

    // XMB home with results inline: the results are items of the same list as the search field, so typing the first
    // letter does not move the field to another place in the layout (which would drop its focus and the typing).
    val inlineResults = xmbHome && showInlineResults
    val searchResults = if (inlineResults) vm.searchResults.collectAsState().value else emptyList()
    val searching = if (inlineResults) vm.searching.collectAsState().value else false

    Column(modifier = Modifier.fillMaxSize().padding(horizontal = 14.dp)) {
        if (xmbHome) {
            // XMB home: the search field and the header are the list's first items, so they scroll away with the
            // repositories and come back when you scroll up.
            LazyColumn(modifier = Modifier.weight(1f).fillMaxWidth(), contentPadding = xmbListPadding()) {
                item(key = "search") {
                    Spacer(Modifier.height(12.dp))
                    searchField()
                    Spacer(Modifier.height(12.dp))
                }
                if (query.isBlank() || !showInlineResults) {
                    item(key = "header") {
                        listHeader()
                        Spacer(Modifier.height(6.dp))
                    }
                    itemsIndexed(sources, key = { i, s -> "$i-${s.name}-${s.driverOnly}" }) { _, source ->
                        RepoCard(source, isSelected = selected == source,
                            onClick = { vm.selectSource(source) }, onMenu = { onMenu(source) })
                        Spacer(Modifier.height(10.dp))
                    }
                } else if (searching) {
                    item(key = "searching") {
                        Box(Modifier.fillMaxWidth().padding(vertical = 48.dp), contentAlignment = Alignment.Center) {
                            CircularProgressIndicator(color = cs.primary)
                        }
                    }
                } else {
                    item(key = "results-count") {
                        Text("${searchResults.size} result${if (searchResults.size != 1) "s" else ""}",
                            style = MaterialTheme.typography.titleMedium, color = cs.onSurface)
                        Spacer(Modifier.height(8.dp))
                    }
                    if (searchResults.isEmpty()) {
                        item(key = "results-none") {
                            Text("No components match “$query”.", color = cs.onSurfaceVariant, modifier = Modifier.padding(vertical = 24.dp))
                        }
                    } else {
                        itemsIndexed(searchResults, key = { i, it -> "$i-${it.sourceName}-${it.type}-${it.downloadUrl}" }) { _, item ->
                            ComponentRow(vm, item, showSource = true)
                            Spacer(Modifier.height(10.dp))
                        }
                    }
                }
            }
            return@Column
        }
        Spacer(Modifier.height(12.dp))
        searchField()
        Spacer(Modifier.height(12.dp))

        if (query.isBlank() || !showInlineResults) {
            listHeader()
            Spacer(Modifier.height(6.dp))
            LazyColumn(modifier = Modifier.weight(1f).fillMaxWidth(), contentPadding = xmbListPadding()) {
                itemsIndexed(sources, key = { i, s -> "$i-${s.name}-${s.driverOnly}" }) { _, source ->
                    RepoCard(source, isSelected = selected == source,
                        onClick = { vm.selectSource(source) }, onMenu = { onMenu(source) })
                    Spacer(Modifier.height(10.dp))
                }
            }
        } else {
            SearchResultsPane(vm, Modifier.weight(1f).fillMaxWidth())
        }
    }
}

/** The cross-source search results block: "N results" header + full-width ComponentRow list. Rendered
 *  inline in the single column when narrow, and in the right detail pane when wide. */
@Composable
private fun SearchResultsPane(vm: ContentsHubViewModel, modifier: Modifier = Modifier) {
    val cs = MaterialTheme.colorScheme
    val query by vm.query.collectAsState()
    val searchResults by vm.searchResults.collectAsState()
    val searching by vm.searching.collectAsState()

    Column(modifier = modifier) {
        if (searching) {
            Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) { CircularProgressIndicator(color = cs.primary) }
        } else {
            Text("${searchResults.size} result${if (searchResults.size != 1) "s" else ""}",
                style = MaterialTheme.typography.titleMedium, color = cs.onSurface)
            Spacer(Modifier.height(8.dp))
            if (searchResults.isEmpty()) {
                Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                    Text("No components match “$query”.", color = cs.onSurfaceVariant)
                }
            } else {
                LazyColumn(modifier = Modifier.weight(1f).fillMaxWidth(), contentPadding = xmbListPadding()) {
                    itemsIndexed(searchResults, key = { i, it -> "$i-${it.sourceName}-${it.type}-${it.downloadUrl}" }) { _, item ->
                        ComponentRow(vm, item, showSource = true)
                        Spacer(Modifier.height(10.dp))
                    }
                }
            }
        }
    }
}

@Composable
private fun RepoCard(
    source: HubSource,
    isSelected: Boolean,
    onClick: () -> Unit,
    onMenu: () -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    val driverOnly = source.driverOnly
    if (rememberXmbHome()) {
        // XMB interface: the card is one D-pad stop (selected: a faint accent fill and edge); A enters it, the first stop
        // inside is the card's own action (open the repository), then the options button.
        val group = rememberXmbFocusGroup()
        XmbGroupColumn(group, RoundedCornerShape(16.dp), Modifier, PaddingValues(16.dp), accent = isSelected) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Row(
                    verticalAlignment = Alignment.CenterVertically,
                    modifier = Modifier.weight(1f).xmbBtn(RoundedCornerShape(12.dp), first = true).clickable(onClick = onClick),
                ) {
                    Icon(if (driverOnly) Icons.Filled.ViewInAr else Icons.Filled.Folder, null,
                        tint = cs.primary, modifier = Modifier.size(26.dp))
                    Spacer(Modifier.width(14.dp))
                    RepoCardInfo(source, Modifier.weight(1f))
                }
                IconButton(onClick = onMenu, modifier = Modifier.xmbBtn(CircleShape)) {
                    Icon(Icons.Filled.MoreVert, "Options", tint = cs.onSurfaceVariant)
                }
                Icon(Icons.Filled.ChevronRight, null, tint = cs.onSurfaceVariant)
            }
        }
        return
    }
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .border(1.dp, if (isSelected) cs.primary else cs.outline, RoundedCornerShape(16.dp))
            .background(if (isSelected) cs.primary.copy(alpha = 0.12f) else cs.surface, RoundedCornerShape(16.dp))
            .clickable(onClick = onClick)
            .padding(16.dp),
    ) {
        Icon(if (driverOnly) Icons.Filled.ViewInAr else Icons.Filled.Folder, null,
            tint = cs.primary, modifier = Modifier.size(26.dp))
        Spacer(Modifier.width(14.dp))
        RepoCardInfo(source, Modifier.weight(1f))
        IconButton(onClick = onMenu) { Icon(Icons.Filled.MoreVert, "Options", tint = cs.onSurfaceVariant) }
        Icon(Icons.Filled.ChevronRight, null, tint = cs.onSurfaceVariant)
    }
}

/** The name, format and type pills of a [RepoCard] (the same column in both looks). */
@Composable
private fun RepoCardInfo(source: HubSource, modifier: Modifier) {
    val cs = MaterialTheme.colorScheme
    val pills = source.typePills
    Column(modifier = modifier) {
        // Name takes the slack and ellipsises; the Official tag is fixed-width so it never wraps
        // the row, narrow or wide.
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text(source.name, style = MaterialTheme.typography.titleSmall, color = cs.onSurface,
                maxLines = 1, overflow = TextOverflow.Ellipsis, fontWeight = FontWeight.Bold,
                modifier = Modifier.weight(1f, fill = false))
            if (source.isOfficial) {
                Spacer(Modifier.width(8.dp))
                SourceTagBadge("Official", OfficialSourceColor)
            }
        }
        Text(source.displayFormat, style = MaterialTheme.typography.bodySmall,
            color = cs.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
        if (pills.isNotEmpty()) {
            Spacer(Modifier.height(6.dp))
            Row(horizontalArrangement = Arrangement.spacedBy(5.dp),
                modifier = Modifier.horizontalScroll(rememberScrollState())) {
                pills.take(4).forEach { TypePill(it) }
                if (pills.size > 4) TypePill("+${pills.size - 4}")
            }
        }
    }
}

@Composable
private fun TypePill(label: String) {
    val cs = MaterialTheme.colorScheme
    val driver = ContentsTypes.isDriver(label)
    Text(
        text = label.uppercase(),
        fontSize = 10.sp, fontWeight = FontWeight.Bold,
        color = if (driver) cs.primary else cs.onSurfaceVariant,
        modifier = Modifier
            .background(if (driver) cs.primary.copy(alpha = 0.14f) else cs.onSurface.copy(alpha = 0.06f),
                RoundedCornerShape(20.dp))
            .padding(horizontal = 7.dp, vertical = 2.dp),
    )
}

@Composable
private fun EmptyDetailPlaceholder() {
    val cs = MaterialTheme.colorScheme
    Column(modifier = Modifier.fillMaxSize().padding(40.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.Center) {
        Icon(Icons.Filled.Apps, null, tint = cs.outline, modifier = Modifier.size(56.dp))
        Spacer(Modifier.height(12.dp))
        Text("Pick a repository", style = MaterialTheme.typography.titleMedium, color = cs.onSurfaceVariant)
        Spacer(Modifier.height(6.dp))
        Text("Choose a source from the list to browse and download its components.",
            style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
    }
}

@Composable
private fun RepoDetail(vm: ContentsHubViewModel, showBack: Boolean) {
    val cs = MaterialTheme.colorScheme
    val source by vm.selected.collectAsState()
    val types by vm.detailTypes.collectAsState()
    val items by vm.detailItems.collectAsState()
    val loading by vm.detailLoading.collectAsState()
    val src = source ?: return
    var filter by remember(src) { mutableStateOf("All") }

    Column(modifier = Modifier.fillMaxSize().padding(horizontal = 14.dp)) {
        Spacer(Modifier.height(10.dp))
        Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
            if (showBack) {
                IconButton(onClick = { vm.selectSource(null) }, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.ArrowBack, "Back", tint = cs.onSurface) }
            }
            Column(modifier = Modifier.weight(1f)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text(src.name, style = MaterialTheme.typography.titleMedium, color = cs.onSurface,
                        maxLines = 1, overflow = TextOverflow.Ellipsis, fontWeight = FontWeight.Bold,
                        modifier = Modifier.weight(1f, fill = false))
                    if (src.isOfficial) {
                        Spacer(Modifier.width(8.dp))
                        SourceTagBadge("Official", OfficialSourceColor)
                    }
                }
                Text("${src.displayFormat} · ${items.size} ${if (src.driverOnly) "drivers" else "components"}",
                    style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
            }
            IconButton(onClick = { vm.refreshSelected() }, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.Refresh, "Refresh", tint = cs.primary) }
        }

        // Keep-raw is controlled once from Contents settings (single source of truth); no per-repo bar.
        Spacer(Modifier.height(12.dp))
        // Filter chips
        Row(modifier = Modifier.fillMaxWidth().horizontalScroll(rememberScrollState()),
            horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            FilterPill("All", filter == "All") { filter = "All" }
            types.forEach { t -> FilterPill(t, filter == t) { filter = t } }
        }

        Spacer(Modifier.height(12.dp))
        when {
            loading -> Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) { CircularProgressIndicator(color = cs.primary) }
            items.isEmpty() -> Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                Text("No components available.", color = cs.onSurfaceVariant)
            }
            else -> {
                val shown = if (filter == "All") items else items.filter { it.type == filter }
                LazyColumn(modifier = Modifier.weight(1f).fillMaxWidth(), contentPadding = xmbListPadding()) {
                    itemsIndexed(shown, key = { i, it -> "$i-${it.type}-${it.downloadUrl}" }) { _, item ->
                        ComponentRow(vm, item, showSource = false)
                        Spacer(Modifier.height(10.dp))
                    }
                }
            }
        }
    }
}

@Composable
private fun FilterPill(label: String, active: Boolean, onClick: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val stop = rememberXmbHighlightItem()
    XmbInk(stop) {
        Text(
            text = label,
            style = MaterialTheme.typography.bodyMedium,
            color = if (active) Color.Black else MaterialTheme.colorScheme.onSurfaceVariant,
            fontWeight = FontWeight.SemiBold,
            modifier = Modifier
                .xmbStop(RoundedCornerShape(20.dp), stop)
                .border(1.dp, if (active) cs.primary else cs.outline, RoundedCornerShape(20.dp))
                .background(if (active) cs.primary else Color.Transparent, RoundedCornerShape(20.dp))
                .clickable(onClick = onClick)
                .padding(horizontal = 15.dp, vertical = 8.dp),
        )
    }
}

// ── Component / driver row ─────────────────────────────────────────────────────
@OptIn(ExperimentalLayoutApi::class)
@Composable
private fun ComponentRow(vm: ContentsHubViewModel, item: ContentsHubViewModel.CatalogItem, showSource: Boolean) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    val installedKeys by vm.installedKeys.collectAsState()
    val savedKeys by vm.savedKeys.collectAsState()
    val registry by ContentDownloadRegistry.states.collectAsState()

    val baseDisplay by vm.baseDisplay.collectAsState()

    // recompute cheap booleans against the observed sets
    val installed = installedKeys.let { vm.isInstalled(item) }
    val saved = savedKeys.let { vm.isSaved(item) }
    val state: ContentDownloadState? = registry[ContentsInstaller.keyFor(item.type, item.sourceName, item.versionName)]
    val busy = state != null && !state.terminal

    // XMB interface: the card is one D-pad stop; A enters it and reaches Download / Save below.
    val group = rememberXmbFocusGroup()
    XmbGroupColumn(group, RoundedCornerShape(14.dp),
        classicModifier = Modifier.fillMaxWidth()
            .border(1.dp, cs.outline, RoundedCornerShape(14.dp))
            .background(cs.surface, RoundedCornerShape(14.dp))
            .padding(14.dp),
        contentPadding = PaddingValues(14.dp)) {
        val cs = MaterialTheme.colorScheme
        Row(verticalAlignment = Alignment.Top) {
            Box(modifier = Modifier.size(38.dp)
                .background(if (item.isDriver) cs.primary.copy(alpha = 0.14f) else cs.onSurface.copy(alpha = 0.05f),
                    RoundedCornerShape(10.dp)),
                contentAlignment = Alignment.Center) {
                Icon(typeIcon(item.type), null,
                    tint = if (item.isDriver) cs.primary else cs.onSurface, modifier = Modifier.size(20.dp))
            }
            Spacer(Modifier.width(12.dp))
            Column(modifier = Modifier.weight(1f)) {
                if (showSource) Text(item.sourceName, style = MaterialTheme.typography.labelSmall, color = cs.primary, fontWeight = FontWeight.Bold)
                // PACK_JSON / release-tag sources set name == version (both the tag), so a naive
                // "name version" doubles the title. The filename row below already shows the version.
                val title = remember(item.displayName, item.versionName) {
                    val n = item.displayName.trim(); val v = item.versionName.trim()
                    if (v.isEmpty() || n == v || n.contains(v, ignoreCase = true)) n else "$n $v"
                }
                Text(title, style = MaterialTheme.typography.bodyLarge,
                    color = cs.onSurface, fontWeight = FontWeight.Bold, maxLines = 2, overflow = TextOverflow.Ellipsis)
                Spacer(Modifier.height(4.dp))
                Row(horizontalArrangement = Arrangement.spacedBy(12.dp), verticalAlignment = Alignment.CenterVertically) {
                    MetaBit(Icons.Filled.Inventory2, item.fileName)
                    item.sizeBytes?.let { MetaBit(Icons.Filled.SdStorage, RemoteSourceRepository.formatFileSize(it)) }
                    item.publishedAt?.let { MetaBit(Icons.Filled.Event, it) }
                }
                Spacer(Modifier.height(8.dp))
                // Which Adreno GPUs a driver is for, from its name (null when the name does not say).
                val gpu = remember(item.displayName, item.fileName) {
                    if (item.isDriver) DriverGpuLabel.of(item.displayName, item.fileName) else null
                }
                FlowRow(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalArrangement = Arrangement.spacedBy(6.dp)) {
                    StatusBadge(item.type, cs.onSurface.copy(alpha = 0.08f), cs.onSurfaceVariant, typeIcon(item.type))
                    if (gpu != null) StatusBadge(gpu, cs.primary.copy(alpha = 0.14f), cs.primary, Icons.Filled.Memory)
                    if (installed) StatusBadge("Installed", InstalledGreen.copy(alpha = 0.16f), InstalledGreen, Icons.Filled.CheckCircle)
                    if (saved) StatusBadge("Saved", SavedBlue.copy(alpha = 0.16f), SavedBlue, Icons.Filled.Save)
                }
            }
        }

        if (state != null) {
            Spacer(Modifier.height(10.dp))
            // A save-only run shares the key with an install; only the wording differs.
            val label = when (state.phase) {
                ContentDownloadPhase.DOWNLOADING -> "Downloading ${(state.fraction * 100).toInt()}%"
                ContentDownloadPhase.INSTALLING -> if (state.saveOnly) "Saving to My Files" else "Installing"
                ContentDownloadPhase.DONE -> if (state.saveOnly) "Saved" else state.note ?: "Installed"
                ContentDownloadPhase.ERROR -> state.error ?: "Failed"
            }
            if (!state.terminal) {
                LinearProgressIndicator(progress = { state.fraction.coerceIn(0f, 1f) },
                    modifier = Modifier.fillMaxWidth(), color = cs.primary)
                Spacer(Modifier.height(4.dp))
            }
            Text(label, style = MaterialTheme.typography.labelSmall,
                color = if (state.phase == ContentDownloadPhase.ERROR) cs.error else cs.onSurfaceVariant)
        }

        Spacer(Modifier.height(12.dp))
        // Install button takes the slack; the save-only action is a fixed-width square matched to the
        // button's height (IntrinsicSize.Min), so the pair never wraps in portrait or landscape.
        Row(horizontalArrangement = Arrangement.spacedBy(9.dp), verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().height(IntrinsicSize.Min)) {
            // A driver with the same name is installed: the same download again overwrites it.
            val replace = state != null && state.phase == ContentDownloadPhase.ERROR && state.replaceable
            if (installed && !replace) {
                PrimaryButton("Installed", Icons.Filled.CheckCircle, enabled = false,
                    container = InstalledGreen.copy(alpha = 0.16f), content = InstalledGreen, modifier = Modifier.weight(1f)) {}
            } else {
                PrimaryButton(if (busy) "Working…" else if (replace) "Replace" else "Download & Install", Icons.Filled.Download,
                    enabled = !busy, container = cs.primary, content = Color.Black, modifier = Modifier.weight(1f), first = true) {
                    ContentsInstaller.install(
                        context.applicationContext, item.type, item.sourceName, item.versionName,
                        item.downloadUrl, vm.keepRaw.value, replace = replace,
                    ) { vm.refreshStatus(); vm.refreshFolders() }
                }
            }
            // "Save archive only": raw archive → My Files (Contents save location), nothing installed.
            // Already saved → dimmed, tap explains, long-press re-downloads. Available on every row
            // (installed ones too — the archive is still worth keeping) across all repos and drivers.
            SaveArchiveAction(
                saved = saved, enabled = !busy,
                onClick = {
                    if (saved) {
                        Toast.makeText(context, "Already saved to $baseDisplay${item.type}/. Long-press to re-download.", Toast.LENGTH_SHORT).show()
                    } else vm.saveArchive(item)
                },
                onLongClick = { vm.saveArchive(item, force = true) },
                first = installed,
            )
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun SaveArchiveAction(
    saved: Boolean, enabled: Boolean, onClick: () -> Unit, onLongClick: () -> Unit, first: Boolean = false,
) {
    val cs = MaterialTheme.colorScheme
    Box(
        contentAlignment = Alignment.Center,
        modifier = Modifier
            .fillMaxHeight()
            .width(46.dp)
            .xmbBtn(RoundedCornerShape(11.dp), first)
            .border(1.dp, if (saved) SavedBlue.copy(alpha = 0.5f) else cs.outline, RoundedCornerShape(11.dp))
            .background(if (saved) SavedBlue.copy(alpha = 0.10f) else cs.onSurface.copy(alpha = 0.04f), RoundedCornerShape(11.dp))
            .then(if (enabled) Modifier.combinedClickable(
                onClickLabel = "Save archive only",
                onLongClickLabel = "Re-download archive",
                onClick = onClick, onLongClick = onLongClick,
            ) else Modifier)
            .alpha(if (!enabled) 0.4f else if (saved) 0.6f else 1f),
    ) {
        Icon(Icons.Filled.Save, "Save archive only", tint = if (saved) SavedBlue else cs.onSurface, modifier = Modifier.size(18.dp))
    }
}

@Composable
private fun MetaBit(icon: ImageVector, text: String) {
    val cs = MaterialTheme.colorScheme
    Row(verticalAlignment = Alignment.CenterVertically) {
        Icon(icon, null, tint = cs.onSurfaceVariant, modifier = Modifier.size(13.dp))
        Spacer(Modifier.width(3.dp))
        Text(text, style = MaterialTheme.typography.labelSmall, color = cs.onSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
    }
}

@Composable
private fun StatusBadge(text: String, bg: Color, fg: Color, icon: ImageVector) {
    Row(verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.background(bg, RoundedCornerShape(20.dp)).padding(horizontal = 9.dp, vertical = 4.dp)) {
        Icon(icon, null, tint = fg, modifier = Modifier.size(13.dp))
        Spacer(Modifier.width(4.dp))
        Text(text, style = MaterialTheme.typography.labelSmall, color = fg, fontWeight = FontWeight.Bold)
    }
}

@Composable
private fun PrimaryButton(
    text: String, icon: ImageVector, enabled: Boolean, container: Color, content: Color,
    modifier: Modifier = Modifier, first: Boolean = false, onClick: () -> Unit,
) {
    // Respect the caller's container alpha (faint tints must stay translucent); dim the whole
    // component when disabled rather than forcing the fill opaque.
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.Center,
        modifier = modifier
            .xmbBtn(RoundedCornerShape(11.dp), first, tint = if (container == MaterialTheme.colorScheme.primary) Color.White else Color.Unspecified)
            .background(container, RoundedCornerShape(11.dp))
            .then(if (enabled) Modifier.clickable(onClick = onClick) else Modifier)
            .alpha(if (enabled) 1f else 0.5f)
            .padding(vertical = 10.dp)) {
        Icon(icon, null, tint = content, modifier = Modifier.size(18.dp))
        Spacer(Modifier.width(6.dp))
        Text(text, color = content, fontWeight = FontWeight.Bold, style = MaterialTheme.typography.labelLarge)
    }
}

// ── My Files tab ───────────────────────────────────────────────────────────────
@Composable
private fun MyFilesTab(vm: ContentsHubViewModel) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    val folders by vm.savedFolders.collectAsState()
    val expanded = remember { mutableStateOf(setOf<String>()) }

    val installPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedUri(result.data)?.let { uri ->
                val name = uri.lastPathSegment?.substringAfterLast('/') ?: "file"
                val type = if (name.endsWith(".wcp", true) || name.endsWith(".tzst", true)) "" else ContentsTypes.GPU_DRIVERS
                ContentsInstaller.installFromFile(context.applicationContext, type, name, uri) { vm.refreshStatus() }
            }
        }
    }

    Column(modifier = Modifier.fillMaxSize().padding(14.dp)) {
        // Info bar
        Row(modifier = Modifier.fillMaxWidth()
            .background(cs.primary.copy(alpha = 0.12f), RoundedCornerShape(12.dp))
            .padding(12.dp)) {
            Icon(Icons.Filled.Inventory2, null, tint = cs.primary, modifier = Modifier.size(18.dp))
            Spacer(Modifier.width(9.dp))
            Text("Raw .wcp / .zip / .tzst archives you chose to keep, filed by component type. Re-install offline, share, or delete.",
                style = MaterialTheme.typography.bodySmall, color = cs.primary)
        }
        Spacer(Modifier.height(12.dp))
        // Save location lives once in Contents settings (the cog) — no duplicate bar here.
        PrimaryButton("Install content from file…", Icons.Filled.FolderOpen, enabled = true,
            container = cs.onSurface.copy(alpha = 0.06f), content = cs.onSurface, modifier = Modifier.fillMaxWidth()) {
            installPicker.launch(InAppFilePicker.buildIntent(context, InAppFilePicker.WCP, "Select content pack"))
        }
        Spacer(Modifier.height(14.dp))

        if (folders.isEmpty()) {
            Box(Modifier.weight(1f).fillMaxWidth(), contentAlignment = Alignment.Center) {
                Text("No saved archives yet.\nUse the disk icon on a component to save its archive here, or enable “Keep raw archive” before installing.",
                    color = cs.onSurfaceVariant, style = MaterialTheme.typography.bodySmall)
            }
        } else {
            LazyColumn(modifier = Modifier.weight(1f).fillMaxWidth(), contentPadding = xmbListPadding()) {
                itemsIndexed(folders.keys.toList(), key = { i, t -> "$i-$t" }) { _, type ->
                    FolderCard(vm, type, folders[type].orEmpty(),
                        open = type in expanded.value,
                        onToggle = {
                            expanded.value = if (type in expanded.value) expanded.value - type else expanded.value + type
                        })
                    Spacer(Modifier.height(10.dp))
                }
            }
        }
    }
}

@Composable
private fun FolderCard(
    vm: ContentsHubViewModel, type: String, files: List<ComponentLibrary.SavedFile>,
    open: Boolean, onToggle: () -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    // XMB interface: a glass panel; its header is one stop (A opens / closes it), each file below is a two-level stop
    // (A enters it, then Install / Share / Delete). Elsewhere the Column it was.
    XmbPanelColumn(RoundedCornerShape(14.dp),
        classicModifier = Modifier.fillMaxWidth()
            .border(1.dp, cs.outline, RoundedCornerShape(14.dp))
            .background(cs.surface, RoundedCornerShape(14.dp))) {
        val cs = MaterialTheme.colorScheme
        val head = rememberXmbHighlightItem()
        XmbInk(head) {
            Row(verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(14.dp), head).clickable(onClick = onToggle).padding(15.dp)) {
                Icon(if (ContentsTypes.isDriver(type)) Icons.Filled.ViewInAr else Icons.Filled.Folder, null,
                    tint = cs.primary, modifier = Modifier.size(24.dp))
                Spacer(Modifier.width(13.dp))
                Text(type, style = MaterialTheme.typography.titleSmall, color = cs.onSurface,
                    fontWeight = FontWeight.Bold, modifier = Modifier.weight(1f))
                Text("${files.size}", style = MaterialTheme.typography.labelMedium, color = cs.onSurfaceVariant,
                    modifier = Modifier.background(cs.onSurface.copy(alpha = 0.08f), RoundedCornerShape(20.dp))
                        .padding(horizontal = 9.dp, vertical = 2.dp))
                Spacer(Modifier.width(8.dp))
                Icon(Icons.Filled.ExpandMore, null, tint = cs.onSurfaceVariant)
            }
        }
        if (open) {
            Divider(color = cs.outline)
            files.forEach { f ->
                val group = rememberXmbFocusGroup()
                XmbGroupRow(group, RoundedCornerShape(10.dp),
                    classicModifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 10.dp), card = false,
                    verticalAlignment = Alignment.CenterVertically) {
                    Icon(if (f.name.endsWith(".zip", true)) Icons.Filled.FolderZip else Icons.Filled.Inventory2,
                        null, tint = cs.onSurfaceVariant, modifier = Modifier.size(20.dp))
                    Spacer(Modifier.width(12.dp))
                    Column(modifier = Modifier.weight(1f)) {
                        Text(f.name, style = MaterialTheme.typography.bodySmall, color = cs.onSurface,
                            maxLines = 1, overflow = TextOverflow.Ellipsis, fontWeight = FontWeight.SemiBold)
                        // Only the library can tell a save-only archive from one kept on install.
                        Text(
                            if (f.savedOnly) "${RemoteSourceRepository.formatFileSize(f.sizeBytes)} · saved only, not installed"
                            else RemoteSourceRepository.formatFileSize(f.sizeBytes),
                            style = MaterialTheme.typography.labelSmall,
                            color = if (f.savedOnly) SavedBlue else cs.onSurfaceVariant,
                            maxLines = 1, overflow = TextOverflow.Ellipsis,
                        )
                    }
                    IconButton(onClick = {
                        // Reinstall = the normal offline install; on success the file stops being "saved only".
                        ContentsInstaller.installFromFile(context.applicationContext, f.type, f.name, f.uri) { ok ->
                            if (ok) vm.markInstalledFromSaved(f) else vm.refreshStatus()
                        }
                    }, modifier = Modifier.xmbBtn(CircleShape, first = true)) { Icon(Icons.Filled.InstallDesktop, "Install", tint = cs.primary) }
                    IconButton(onClick = { shareArchive(context, f) }, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.Share, "Share", tint = cs.onSurfaceVariant) }
                    IconButton(onClick = { vm.deleteSaved(f) }, modifier = Modifier.xmbBtn(CircleShape)) { Icon(Icons.Filled.DeleteOutline, "Delete", tint = cs.onSurfaceVariant) }
                }
            }
        }
    }
}

internal fun shareArchive(context: Context, f: ComponentLibrary.SavedFile) {
    runCatching {
        val shareUri = if (f.uri.scheme == "content") f.uri else {
            val file = java.io.File(f.uri.path!!)
            androidx.core.content.FileProvider.getUriForFile(context, "${context.packageName}.tileprovider", file)
        }
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "application/octet-stream"
            putExtra(Intent.EXTRA_STREAM, shareUri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        context.startActivity(Intent.createChooser(intent, "Share ${f.name}"))
    }
}

// ── Installed tab (parity with AdrenoToolsScreen) ────────────────────────────────
@Composable
private fun InstalledTab(vm: ContentsHubViewModel) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    val manager = remember { AdrenotoolsManager(context) }
    var refreshKey by remember { mutableStateOf(0) }

    // Metadata-only listing (name/version) — never probes a driver (a6xx-safe).
    val drivers = remember(refreshKey) { manager.enumarateInstalledDrivers().toList() }
    // Imported Wayland GAME drivers (Linux ICDs the game renders on under the Wayland backend) — a
    // separate kind from the adrenotools zips above, which only the X11 game path / Wayland compositor
    // load. Listed from meta.json, never probed.
    val waylandManager = remember { WaylandGameDriverManager(context) }
    val waylandDrivers = remember(refreshKey) { waylandManager.enumerateInstalledDrivers().toList() }
    var confirmRemoveWaylandDriver by remember { mutableStateOf<String?>(null) }
    // Imported LINUX Vulkan drivers: glibc Turnip ICDs for the Linux runtime, i.e. the driver the
    // native Steam client and the games it launches draw with. The third kind, and the only one the
    // client can load at all - the two above are bionic. Listed from meta.json, never probed.
    val linuxDriverManager = remember { com.winlator.star.contents.LinuxVulkanDriverManager(context) }
    val linuxDrivers = remember(refreshKey) { linuxDriverManager.enumerateInstalledDrivers().toList() }
    var confirmRemoveLinuxDriver by remember { mutableStateOf<String?>(null) }
    val scope = rememberCoroutineScope()
    val components = remember(refreshKey) {
        val cm = ContentsManager(context)
        cm.syncContents()
        ContentProfile.ContentType.values().mapNotNull { type ->
            val installed = (cm.getProfiles(type) ?: emptyList()).filter { it.remoteUrl == null }
            if (installed.isEmpty()) null else type to installed
        }
    }

    var confirmRemoveDriver by remember { mutableStateOf<String?>(null) }
    var confirmRemoveProfile by remember { mutableStateOf<ContentProfile?>(null) }
    val expanded = remember { mutableStateOf(setOf<String>()) }

    // "Set as default…" (graphics drivers + components; never the Linux runtime drivers). The gold
    // badges re-read the New Container Defaults whenever an apply or undo bumps defaultsKey.
    var setDefaultItem by remember { mutableStateOf<SetAsDefault.Item?>(null) }
    var defaultsKey by remember { mutableStateOf(0) }
    val snackbar = remember { SnackbarHostState() }
    val profileItems = remember(refreshKey) {
        val cm = ContentsManager(context)
        components.flatMap { it.second }.associateWith { SetAsDefault.componentItem(context, cm, it) }
    }
    fun defaultArchs(item: SetAsDefault.Item?): List<String> = item?.let { i ->
        listOf(SetAsDefault.ARM64EC, SetAsDefault.X86_64).filter { a ->
            a in i.archs && SetAsDefault.currentDefault(context, a, i.kind) == i.value
        }
    } ?: emptyList()
    val driverBadges = remember(refreshKey, defaultsKey) {
        drivers.associateWith { defaultArchs(SetAsDefault.driverItem(it, manager.getDriverName(it))) }
    }
    val profileBadges = remember(refreshKey, defaultsKey) { profileItems.mapValues { defaultArchs(it.value) } }

    // Install-from-file — mirrors the My Files tab: the in-app file manager (no system SAF), route by
    // extension (.wcp/.tzst → component pipeline, anything else e.g. a driver .zip → GPU driver).
    val filePicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedUri(result.data)?.let { uri ->
                val name = uri.lastPathSegment?.substringAfterLast('/') ?: "file"
                val type = if (name.endsWith(".wcp", true) || name.endsWith(".tzst", true)) "" else ContentsTypes.GPU_DRIVERS
                ContentsInstaller.installFromFile(context.applicationContext, type, name, uri) { refreshKey++; vm.refreshStatus() }
            }
        }
    }
    // Wayland game-driver import: its own picker (zip only) and a direct, synchronous import — the
    // validation reasons (no libvulkan_freedreno*.so, not an AArch64 ELF) are surfaced as a Toast.
    val waylandDriverPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedUri(result.data)?.let { uri ->
                val name = uri.lastPathSegment?.substringAfterLast('/') ?: "wayland-driver.zip"
                scope.launch {
                    val r = withContext(Dispatchers.IO) { runCatching { waylandManager.installDriver(uri, name) } }
                    r.onSuccess { id ->
                        Toast.makeText(context, "Imported Wayland game driver: ${waylandManager.getDriverName(id)}", Toast.LENGTH_LONG).show()
                        refreshKey++
                    }.onFailure { e ->
                        Toast.makeText(context, "Not imported: ${e.message ?: e.javaClass.simpleName}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }
    }

    // Linux runtime driver import: same shape as the Wayland one. The reasons a zip is refused
    // (no libvulkan_freedreno*.so, not an AArch64 ELF, links Android's libc) reach the user as a Toast.
    val linuxDriverPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedUri(result.data)?.let { uri ->
                val name = uri.lastPathSegment?.substringAfterLast('/') ?: "linux-driver.zip"
                scope.launch {
                    val r = withContext(Dispatchers.IO) { runCatching { linuxDriverManager.installDriver(uri, name) } }
                    r.onSuccess { id ->
                        Toast.makeText(context, "Imported Linux runtime driver: ${linuxDriverManager.getDriverName(id)}", Toast.LENGTH_LONG).show()
                        refreshKey++
                    }.onFailure { e ->
                        Toast.makeText(context, "Not imported: ${e.message ?: e.javaClass.simpleName}", Toast.LENGTH_LONG).show()
                    }
                }
            }
        }
    }

    Box(Modifier.fillMaxSize()) {
        Column(modifier = Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(14.dp)) {
            InstalledSectionHeader("GPU Drivers", Icons.Filled.ViewInAr)
            Spacer(Modifier.height(10.dp))
            PrimaryButton("Install content from file…", Icons.Filled.FolderOpen, enabled = true,
                container = cs.onSurface.copy(alpha = 0.06f), content = cs.onSurface, modifier = Modifier.fillMaxWidth()) {
                filePicker.launch(InAppFilePicker.buildIntent(context, InAppFilePicker.WCP, "Select content pack"))
            }
            Spacer(Modifier.height(12.dp))
            if (drivers.isEmpty()) {
                InstalledEmpty("No GPU drivers installed.")
            } else {
                drivers.forEach { id ->
                    InstalledRow(icon = Icons.Filled.ViewInAr, driver = true,
                        title = manager.getDriverName(id), subtitle = manager.getDriverVersion(id),
                        defaultArchs = driverBadges[id].orEmpty(),
                        onSetDefault = { setDefaultItem = SetAsDefault.driverItem(id, manager.getDriverName(id)) },
                        onRemove = { confirmRemoveDriver = id })
                    Spacer(Modifier.height(10.dp))
                }
            }

            Spacer(Modifier.height(20.dp))
            InstalledSectionHeader("Wayland game drivers (Linux ICD)", Icons.Filled.ViewInAr)
            Spacer(Modifier.height(6.dp))
            Text("The Vulkan driver a game renders on under the Wayland display backend. Import a zip with a " +
                "libvulkan_freedreno*.so built for Wayland/Linux (optional libdrm.so, meta.json). Android Turnip " +
                "zips (vulkan.adXXXX.so) belong under GPU Drivers above and are rejected here.",
                style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
            Spacer(Modifier.height(10.dp))
            PrimaryButton("Import Wayland game driver (.zip)…", Icons.Filled.FolderOpen, enabled = true,
                container = cs.onSurface.copy(alpha = 0.06f), content = cs.onSurface, modifier = Modifier.fillMaxWidth()) {
                waylandDriverPicker.launch(InAppFilePicker.buildIntent(context, arrayOf("zip"), "Select Wayland game driver zip"))
            }
            Spacer(Modifier.height(12.dp))
            if (waylandDrivers.isEmpty()) {
                InstalledEmpty("No Wayland game drivers imported. Containers on Wayland use the Turnips bundled in the Proton.")
            } else {
                waylandDrivers.forEach { id ->
                    val ver = waylandManager.getDriverVersion(id)
                    val wsiNote = if (waylandManager.hasWaylandWsi(id)) "" else "  ·  no Wayland WSI detected"
                    InstalledRow(icon = Icons.Filled.ViewInAr, driver = true,
                        title = waylandManager.getDriverName(id),
                        subtitle = (if (ver.isEmpty()) "imported" else ver) + wsiNote,
                        onRemove = { confirmRemoveWaylandDriver = id })
                    Spacer(Modifier.height(10.dp))
                }
            }

            Spacer(Modifier.height(20.dp))
            InstalledSectionHeader("Linux runtime drivers (Steam client)", Icons.Filled.ViewInAr)
            Spacer(Modifier.height(6.dp))
            Text("The Vulkan driver the Linux runtime draws with: the native Steam client\u2019s interface and every " +
                "game it launches. Import a \"-Linux\" Turnip zip (glibc). The client and its games are Linux " +
                "processes, so an Android (vulkan.adXXXX.so) or \"-Wayland\" zip cannot be loaded by them and is " +
                "rejected here. Frames still reach the screen through the GPU driver above.",
                style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
            Spacer(Modifier.height(10.dp))
            PrimaryButton("Import Linux runtime driver (.zip)\u2026", Icons.Filled.FolderOpen, enabled = true,
                container = cs.onSurface.copy(alpha = 0.06f), content = cs.onSurface, modifier = Modifier.fillMaxWidth()) {
                linuxDriverPicker.launch(InAppFilePicker.buildIntent(context, arrayOf("zip"), "Select Linux runtime driver zip"))
            }
            Spacer(Modifier.height(12.dp))
            if (linuxDrivers.isEmpty()) {
                InstalledEmpty("No Linux runtime drivers imported. Linux sessions use the Turnip built into the runtime.")
            } else {
                linuxDrivers.forEach { id ->
                    val ver = linuxDriverManager.getDriverVersion(id)
                    val glibc = linuxDriverManager.getMinGlibc(id)
                    InstalledRow(icon = Icons.Filled.ViewInAr, driver = true,
                        title = linuxDriverManager.getDriverName(id),
                        subtitle = (if (ver.isEmpty()) "imported" else ver) + (if (glibc.isEmpty()) "" else "  \u00b7  glibc $glibc+"),
                        onRemove = { confirmRemoveLinuxDriver = id })
                    Spacer(Modifier.height(10.dp))
                }
            }

            Spacer(Modifier.height(20.dp))
            InstalledSectionHeader("Components", Icons.Filled.Extension)
            Spacer(Modifier.height(10.dp))
            if (components.isEmpty()) {
                InstalledEmpty("No components installed.")
            } else {
                components.forEach { (type, profiles) ->
                    val label = type.toString()
                    InstalledComponentFolder(
                        type = label, profiles = profiles,
                        open = label in expanded.value,
                        onToggle = { expanded.value = if (label in expanded.value) expanded.value - label else expanded.value + label },
                        defaultArchs = { profileBadges[it].orEmpty() },
                        onSetDefault = { p -> profileItems[p]?.let { item -> { setDefaultItem = item } } },
                        onRemove = { confirmRemoveProfile = it })
                    Spacer(Modifier.height(10.dp))
                }
            }
        }
        SnackbarHost(snackbar, modifier = Modifier.align(Alignment.BottomCenter).padding(12.dp))
    }

    setDefaultItem?.let { item ->
        SetAsDefaultSheet(item, onDismiss = { setDefaultItem = null }) { outcome ->
            setDefaultItem = null
            defaultsKey++
            scope.launch {
                val r = snackbar.showSnackbar(outcome.message, actionLabel = if (outcome.canUndo) "Undo" else null,
                    duration = SnackbarDuration.Long)
                if (r == SnackbarResult.ActionPerformed) {
                    val msg = withContext(Dispatchers.IO) { SetAsDefault.undo(context.applicationContext) }
                    defaultsKey++
                    snackbar.showSnackbar(msg)
                }
            }
        }
    }

    // Confirm: remove driver (same manager.removeDriver path as AdrenoToolsScreen).
    confirmRemoveDriver?.let { id ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemoveDriver = null },
            containerColor = cs.surfaceContainerHigh,
            title = { Text("Remove driver?", color = cs.onSurface) },
            text = { Text("Remove \"${manager.getDriverName(id)}\"?", color = cs.onSurface) },
            confirmButton = {
                TextButton(onClick = {
                    manager.removeDriver(id); confirmRemoveDriver = null; refreshKey++; vm.refreshStatus()
                }) { Text("Remove", color = cs.primary) }
            },
            dismissButton = { TextButton(onClick = { confirmRemoveDriver = null }) { Text("Cancel", color = cs.primary) } },
        )
    }

    // Confirm: remove an imported Linux runtime driver. A shortcut still set to it falls back to the
    // runtime's own driver at launch (LinuxVulkanDriver logs that), so nothing else needs rewriting.
    confirmRemoveLinuxDriver?.let { id ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemoveLinuxDriver = null },
            containerColor = cs.surfaceContainerHigh,
            title = { Text("Remove Linux runtime driver?", color = cs.onSurface) },
            text = { Text("Remove \"${linuxDriverManager.getDriverName(id)}\"? Linux sessions set to it go back to the " +
                    "driver built into the runtime.", color = cs.onSurface) },
            confirmButton = {
                TextButton(onClick = {
                    linuxDriverManager.removeDriver(id); confirmRemoveLinuxDriver = null; refreshKey++
                }) { Text("Remove", color = cs.primary) }
            },
            dismissButton = { TextButton(onClick = { confirmRemoveLinuxDriver = null }) { Text("Cancel", color = cs.primary) } },
        )
    }

    // Confirm: remove an imported Wayland game driver. Containers/games still set to it fall back to
    // Auto at launch (WaylandGameDriver logs that), so nothing else needs rewriting.
    confirmRemoveWaylandDriver?.let { id ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemoveWaylandDriver = null },
            containerColor = cs.surfaceContainerHigh,
            title = { Text("Remove Wayland game driver?", color = cs.onSurface) },
            text = { Text("Remove \"${waylandManager.getDriverName(id)}\"? Containers using it switch to Auto.", color = cs.onSurface) },
            confirmButton = {
                TextButton(onClick = {
                    waylandManager.removeDriver(id); confirmRemoveWaylandDriver = null; refreshKey++
                }) { Text("Remove", color = cs.primary) }
            },
            dismissButton = { TextButton(onClick = { confirmRemoveWaylandDriver = null }) { Text("Cancel", color = cs.primary) } },
        )
    }

    // Confirm: remove component.
    confirmRemoveProfile?.let { profile ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemoveProfile = null },
            containerColor = cs.surfaceContainerHigh,
            title = { Text("Remove component?", color = cs.onSurface) },
            text = { Text("Remove \"${profile.verName}\"?", color = cs.onSurface) },
            confirmButton = {
                TextButton(onClick = {
                    val cm = ContentsManager(context); cm.removeContent(profile); cm.syncContents()
                    confirmRemoveProfile = null; refreshKey++; vm.refreshStatus()
                }) { Text("Remove", color = cs.primary) }
            },
            dismissButton = { TextButton(onClick = { confirmRemoveProfile = null }) { Text("Cancel", color = cs.primary) } },
        )
    }
}

@Composable
private fun InstalledSectionHeader(title: String, icon: ImageVector) {
    val cs = MaterialTheme.colorScheme
    Row(verticalAlignment = Alignment.CenterVertically) {
        Icon(icon, null, tint = cs.primary, modifier = Modifier.size(22.dp))
        Spacer(Modifier.width(10.dp))
        Text(title, style = MaterialTheme.typography.titleMedium, color = cs.onSurface, fontWeight = FontWeight.Bold)
    }
}

@Composable
private fun InstalledEmpty(text: String) {
    Text(text, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant,
        modifier = Modifier.padding(vertical = 8.dp))
}

@Composable
private fun InstalledRow(
    icon: ImageVector, driver: Boolean, title: String, subtitle: String,
    defaultArchs: List<String> = emptyList(), onSetDefault: (() -> Unit)? = null, onRemove: () -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    // XMB interface: the row is a glass card and one D-pad stop; A enters it (the ⋮ menu, then the trash).
    val group = rememberXmbFocusGroup()
    XmbGroupRow(group, RoundedCornerShape(14.dp),
        classicModifier = Modifier.fillMaxWidth()
            .border(1.dp, cs.outline, RoundedCornerShape(14.dp))
            .background(cs.surface, RoundedCornerShape(14.dp))
            .padding(horizontal = 14.dp, vertical = 12.dp),
        contentPadding = PaddingValues(horizontal = 14.dp, vertical = 12.dp), card = true,
        verticalAlignment = Alignment.CenterVertically) {
        val cs = MaterialTheme.colorScheme
        Box(modifier = Modifier.size(38.dp)
            .background(if (driver) cs.primary.copy(alpha = 0.14f) else cs.onSurface.copy(alpha = 0.05f), RoundedCornerShape(10.dp)),
            contentAlignment = Alignment.Center) {
            Icon(icon, null, tint = if (driver) cs.primary else cs.onSurface, modifier = Modifier.size(20.dp))
        }
        Spacer(Modifier.width(12.dp))
        Column(modifier = Modifier.weight(1f)) {
            Text(title, style = MaterialTheme.typography.bodyLarge, color = cs.onSurface, fontWeight = FontWeight.Bold,
                maxLines = 1, overflow = TextOverflow.Ellipsis)
            if (subtitle.isNotBlank()) Text(subtitle, style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant,
                maxLines = 1, overflow = TextOverflow.Ellipsis)
            DefaultBadges(defaultArchs)
        }
        // The trash is the first stop when there is no menu before it.
        onSetDefault?.let { SetDefaultMenuButton(it, first = true) }
        IconButton(onClick = onRemove, modifier = Modifier.xmbBtn(CircleShape, first = onSetDefault == null)) {
            Icon(Icons.Filled.DeleteOutline, "Remove", tint = cs.onSurfaceVariant)
        }
    }
}

@Composable
private fun InstalledComponentFolder(
    type: String, profiles: List<ContentProfile>, open: Boolean, onToggle: () -> Unit,
    defaultArchs: (ContentProfile) -> List<String> = { emptyList() },
    onSetDefault: (ContentProfile) -> (() -> Unit)? = { null },
    onRemove: (ContentProfile) -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    // XMB interface: same as FolderCard (a glass panel, the header a stop, each profile a two-level stop).
    XmbPanelColumn(RoundedCornerShape(14.dp),
        classicModifier = Modifier.fillMaxWidth()
            .border(1.dp, cs.outline, RoundedCornerShape(14.dp))
            .background(cs.surface, RoundedCornerShape(14.dp))) {
        val cs = MaterialTheme.colorScheme
        val head = rememberXmbHighlightItem()
        XmbInk(head) {
            Row(verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(14.dp), head).clickable(onClick = onToggle).padding(15.dp)) {
                Icon(typeIcon(type), null, tint = cs.primary, modifier = Modifier.size(24.dp))
                Spacer(Modifier.width(13.dp))
                Text(type, style = MaterialTheme.typography.titleSmall, color = cs.onSurface,
                    fontWeight = FontWeight.Bold, modifier = Modifier.weight(1f))
                Text("${profiles.size}", style = MaterialTheme.typography.labelMedium, color = cs.onSurfaceVariant,
                    modifier = Modifier.background(cs.onSurface.copy(alpha = 0.08f), RoundedCornerShape(20.dp))
                        .padding(horizontal = 9.dp, vertical = 2.dp))
                Spacer(Modifier.width(8.dp))
                Icon(Icons.Filled.ExpandMore, null, tint = cs.onSurfaceVariant)
            }
        }
        if (open) {
            Divider(color = cs.outline)
            profiles.forEach { p ->
                val group = rememberXmbFocusGroup()
                val setDefault = onSetDefault(p)
                XmbGroupRow(group, RoundedCornerShape(10.dp),
                    classicModifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 10.dp),
                    contentPadding = PaddingValues(horizontal = 10.dp, vertical = 10.dp), card = false,
                    verticalAlignment = Alignment.CenterVertically) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text(p.verName, style = MaterialTheme.typography.bodySmall, color = cs.onSurface,
                            maxLines = 1, overflow = TextOverflow.Ellipsis, fontWeight = FontWeight.SemiBold)
                        Text("Code ${p.verCode}", style = MaterialTheme.typography.labelSmall, color = cs.onSurfaceVariant)
                        DefaultBadges(defaultArchs(p))
                    }
                    setDefault?.let { SetDefaultMenuButton(it, first = true) }
                    IconButton(onClick = { onRemove(p) }, modifier = Modifier.xmbBtn(CircleShape, first = setDefault == null)) {
                        Icon(Icons.Filled.DeleteOutline, "Remove", tint = cs.onSurfaceVariant)
                    }
                }
            }
        }
    }
}

@Composable
private fun DefaultBadges(archs: List<String>) {
    if (archs.isEmpty()) return
    Row(horizontalArrangement = Arrangement.spacedBy(6.dp), modifier = Modifier.padding(top = 5.dp)) {
        archs.forEach { DefaultBadge(it) }
    }
}

/** The ⋮ beside an installed item's trash: holds "Set as default…". */
@Composable
private fun SetDefaultMenuButton(onSetDefault: () -> Unit, first: Boolean = false) {
    val cs = MaterialTheme.colorScheme
    var open by remember { mutableStateOf(false) }
    Box {
        IconButton(onClick = { open = true }, modifier = Modifier.xmbBtn(CircleShape, first)) {
            Icon(Icons.Filled.MoreVert, "More options", tint = cs.onSurfaceVariant)
        }
        // The menu is a window of its own: the controller's B closes it (nothing outside the XMB interface).
        DropdownMenu(expanded = open, onDismissRequest = { open = false },
            modifier = Modifier.outlinedMenuCard().xmbMenuBack { open = false }) {
            DropdownMenuItem(
                text = { Text("Set as default\u2026", color = DefaultGold, fontWeight = FontWeight.Bold) },
                leadingIcon = { Icon(Icons.Filled.Star, null, tint = DefaultGold) },
                onClick = { open = false; onSetDefault() },
            )
        }
    }
}

// ── Type icon ──────────────────────────────────────────────────────────────────
private fun typeIcon(type: String): ImageVector = when {
    ContentsTypes.isDriver(type) -> Icons.Filled.ViewInAr
    type.equals("DXVK", true) -> Icons.Filled.GridView
    type.equals("VKD3D", true) -> Icons.Filled.Widgets
    type.equals("Box64", true) -> Icons.Filled.Memory
    type.equals("WOWBox64", true) -> Icons.Filled.DeveloperBoard
    type.equals("FEXCore", true) -> Icons.Filled.Dns
    type.equals("Wine", true) -> Icons.Filled.LocalBar
    type.equals("Proton", true) -> Icons.Filled.Science
    else -> Icons.Filled.Extension
}

// ── Dialogs ────────────────────────────────────────────────────────────────────
@Composable
internal fun AddRepoDialog(vm: ContentsHubViewModel, onDismiss: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    var name by remember { mutableStateOf("") }
    var url by remember { mutableStateOf("") }
    var isDriver by remember { mutableStateOf(false) }
    var format by remember { mutableStateOf(RemoteSourceRepository.SourceFormat.WCP_JSON) }
    var formatMenu by remember { mutableStateOf(false) }

    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        containerColor = cs.surfaceContainerHigh,
        title = { Text("Add repository", color = cs.onSurface) },
        text = {
            Column(modifier = Modifier.verticalScroll(rememberScrollState())) {
                Text("Paste any component or GPU-driver source — it joins the list like a built-in.",
                    style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
                Spacer(Modifier.height(12.dp))
                OutlinedTextField(value = name, onValueChange = { name = it }, singleLine = true,
                    label = { Text("Display name") }, modifier = Modifier.fillMaxWidth())
                Spacer(Modifier.height(8.dp))
                OutlinedTextField(value = url, onValueChange = { url = it }, singleLine = true,
                    label = { Text(if (isDriver) "GitHub repo (owner/repo) or JSON URL" else "URL (repo, releases API, or JSON)") },
                    modifier = Modifier.fillMaxWidth())
                Spacer(Modifier.height(8.dp))
                // GPU-driver sources persist through the shared adrenotools store (also visible in
                // the AdrenoTools screen); component sources use the Contents source store.
                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(10.dp), wholeSubtree = true)) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text("GPU driver source", style = MaterialTheme.typography.bodyMedium, color = cs.onSurface)
                        Text("Shared with the AdrenoTools screen", style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
                    }
                    Switch(checked = isDriver, onCheckedChange = { isDriver = it },
                        colors = SwitchDefaults.colors(checkedThumbColor = Color.White, checkedTrackColor = cs.primary))
                }
                if (!isDriver) {
                    Spacer(Modifier.height(8.dp))
                    Text("Source format", style = MaterialTheme.typography.labelSmall, color = cs.onSurfaceVariant)
                    Box {
                        TextButton(onClick = { formatMenu = true }, modifier = Modifier.xmbBtn(CircleShape)) { Text(format.name.replace('_', ' '), color = cs.primary) }
                        androidx.compose.material3.DropdownMenu(expanded = formatMenu, onDismissRequest = { formatMenu = false },
                            modifier = Modifier.outlinedMenuCard().xmbMenuBack { formatMenu = false }) {
                            RemoteSourceRepository.SourceFormat.values().forEach { fmt ->
                                androidx.compose.material3.DropdownMenuItem(text = { Text(fmt.name.replace('_', ' ')) },
                                    onClick = { format = fmt; formatMenu = false })
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(onClick = {
                val n = name.trim(); val u = url.trim()
                if (n.isNotBlank() && u.isNotBlank()) {
                    if (isDriver) {
                        val feed = driverFeedFor(u)
                        vm.addDriverSource(n, feed)
                    } else {
                        vm.addComponentSource(RemoteSourceRepository.RemoteSource(
                            name = n, url = u, format = format, supportedTypes = emptyList(), isCustom = true))
                    }
                    onDismiss()
                }
            }) { Text("Add source", color = cs.primary) }
        },
        dismissButton = { TextButton(onClick = onDismiss) { Text("Cancel", color = cs.primary) } },
    )
}

/** JSON feeds (.json / raw github) stay JSON; anything that parses as owner/repo becomes a releases feed. */
internal fun driverFeedFor(url: String): DriverFeed {
    val looksJson = url.endsWith(".json", true) || url.contains("raw.githubusercontent.com", true)
    if (!looksJson) {
        DriverSourceStore.parseGithubRepo(url, "")?.let { (owner, repo) ->
            return DriverFeed.GithubReleases(owner, repo)
        }
    }
    return DriverFeed.Json(url)
}

@Composable
private fun RepoMenuDialog(
    vm: ContentsHubViewModel, source: HubSource, onDismiss: () -> Unit,
) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        containerColor = cs.surfaceContainerHigh,
        title = { Text(source.name, color = cs.onSurface) },
        text = {
            Column {
                MenuRow(Icons.Filled.Apps, if (source.driverOnly) "Browse drivers" else "Browse components") { onDismiss(); vm.selectSource(source) }
                MenuItemDivider()
                MenuRow(Icons.Filled.OpenInNew, "Open source page") {
                    runCatching { context.startActivity(Intent(Intent.ACTION_VIEW, Uri.parse(vm.browseUrl(source)))) }
                    onDismiss()
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.Delete, if (source.removeIsHide) "Hide default repository" else "Remove repository",
                    tint = cs.error) { vm.removeSource(source); onDismiss() }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close", color = cs.primary) } },
    )
}

@Composable
private fun MenuRow(icon: ImageVector, label: String, tint: Color = MaterialTheme.colorScheme.onSurfaceVariant, onClick: () -> Unit) {
    val stop = rememberXmbHighlightItem()
    XmbInk(stop) {
        Row(verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(10.dp), stop).clickable(onClick = onClick).padding(vertical = 12.dp)) {
            Icon(icon, null, tint = tint, modifier = Modifier.size(22.dp))
            Spacer(Modifier.width(14.dp))
            Text(label, style = MaterialTheme.typography.bodyMedium, color = if (tint == MaterialTheme.colorScheme.error) tint else MaterialTheme.colorScheme.onSurface)
        }
    }
}

@Composable
private fun ImportExportDialog(vm: ContentsHubViewModel, onDismiss: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    val importer = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            result.data?.data?.let { uri ->
                runCatching {
                    val json = context.contentResolver.openInputStream(uri)?.bufferedReader()?.use { it.readText() } ?: return@let
                    vm.importRepoListJson(json, merge = true)
                }
                onDismiss()
            }
        }
    }
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        containerColor = cs.surfaceContainerHigh,
        title = { Text("Import / export sources", color = cs.onSurface) },
        text = {
            Column {
                MenuRow(Icons.Filled.FileDownload, "Import list from file…") {
                    importer.launch(Intent(Intent.ACTION_OPEN_DOCUMENT).apply {
                        addCategory(Intent.CATEGORY_OPENABLE); type = "application/json"
                    })
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.FileUpload, "Export current list") {
                    runCatching {
                        val json = vm.exportRepoListJson()
                        val share = Intent(Intent.ACTION_SEND).apply {
                            type = "application/json"; putExtra(Intent.EXTRA_TEXT, json)
                        }
                        context.startActivity(Intent.createChooser(share, "Export sources"))
                    }
                    onDismiss()
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close", color = cs.primary) } },
    )
}

@Composable
private fun SettingsDialog(vm: ContentsHubViewModel, onDismiss: () -> Unit, onLocation: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val keepRaw by vm.keepRaw.collectAsState()
    val showOfficial by vm.showOfficial.collectAsState()
    val baseDisplay by vm.baseDisplay.collectAsState()
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        containerColor = cs.surfaceContainerHigh,
        title = { Text("Contents settings", color = cs.onSurface) },
        text = {
            // Scrolls so the taller body still fits a landscape phone (dialog height is capped there).
            Column(modifier = Modifier.verticalScroll(rememberScrollState())) {
                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(10.dp), wholeSubtree = true).padding(vertical = 6.dp)) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text("Keep raw archive by default", style = MaterialTheme.typography.bodyMedium, color = cs.onSurface)
                        Text("Save every install's download to My Files", style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
                    }
                    Switch(checked = keepRaw, onCheckedChange = { vm.setKeepRaw(it) },
                        colors = SwitchDefaults.colors(checkedThumbColor = Color.White, checkedTrackColor = cs.primary))
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.FolderSpecial, "Save location") { onLocation() }
                Text(baseDisplay, style = MaterialTheme.typography.labelSmall, color = cs.onSurfaceVariant,
                    modifier = Modifier.padding(start = 36.dp))
                Text("Save-only archives (the disk icon) are filed by type in this folder too.",
                    style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant,
                    modifier = Modifier.padding(start = 36.dp, top = 2.dp))
                MenuItemDivider()
                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth().xmbStop(RoundedCornerShape(10.dp), wholeSubtree = true).padding(vertical = 6.dp)) {
                    Column(modifier = Modifier.weight(1f)) {
                        Text("Show Official catalog in repositories", style = MaterialTheme.typography.bodyMedium, color = cs.onSurface)
                        Text("Off hides it here; container and shortcut sheets keep it", style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
                    }
                    Switch(checked = showOfficial, onCheckedChange = { vm.setShowOfficial(it) },
                        colors = SwitchDefaults.colors(checkedThumbColor = Color.White, checkedTrackColor = cs.primary))
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.Restore, "Restore default repositories") { vm.restoreDefaultSources(); onDismiss() }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close", color = cs.primary) } },
    )
}

@Composable
private fun LocationDialog(vm: ContentsHubViewModel, onDismiss: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    val context = LocalContext.current
    // In-app file manager in directory-pick mode (issue #70) — returns an absolute path, stored the
    // same way as the other two options (plain File base). No SAF, no persistable-permission dance:
    // the app holds all-files access, so direct path writes work.
    val dirPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == android.app.Activity.RESULT_OK) {
            InAppFilePicker.pickedPath(result.data)?.let { path ->
                vm.library.setFileBase(path)
                vm.refreshBase(); vm.refreshFolders(); onDismiss()
            }
        }
    }
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        containerColor = cs.surfaceContainerHigh,
        title = { Text("Component save location", color = cs.onSurface) },
        text = {
            Column {
                Text("Raw archives are filed under <folder>/components/<type>/ — next to Bannerlator's logs and saves.",
                    style = MaterialTheme.typography.bodySmall, color = cs.onSurfaceVariant)
                Spacer(Modifier.height(10.dp))
                MenuRow(Icons.Filled.Folder, "Downloads › bannerlator (default)") {
                    vm.library.setDefaultBase(); vm.refreshBase(); vm.refreshFolders(); onDismiss()
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.FolderSpecial, "App-private storage") {
                    vm.library.setFileBase(vm.library.appPrivateBasePath()); vm.refreshBase(); vm.refreshFolders(); onDismiss()
                }
                MenuItemDivider()
                MenuRow(Icons.Filled.FolderOpen, "Choose another folder…") {
                    dirPicker.launch(
                        InAppFilePicker.buildDirIntent(
                            context,
                            title = "Select save folder",
                            initialDir = vm.library.currentFileBasePath(),
                        ),
                    )
                }
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close", color = cs.primary) } },
    )
}
