@file:OptIn(androidx.compose.material3.ExperimentalMaterial3Api::class)

package com.winlator.star.ui.screens

import com.winlator.star.core.PresetScope
import com.winlator.star.core.PresetOverrides
import com.winlator.star.core.ImageUtils
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.res.Configuration
import android.content.SharedPreferences
import android.content.pm.ShortcutInfo
import android.content.pm.ShortcutManager
import android.media.MediaScannerConnection
import android.os.Environment
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import coil.compose.SubcomposeAsyncImage
import coil.request.CachePolicy
import coil.request.ImageRequest
import android.graphics.drawable.Icon
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.ExperimentalFoundationApi
import androidx.compose.foundation.relocation.BringIntoViewRequester
import androidx.compose.foundation.relocation.bringIntoViewRequester
import androidx.compose.foundation.clickable
import androidx.compose.foundation.focusable
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.foundation.combinedClickable
import androidx.compose.foundation.shape.CircleShape
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.ui.draw.clip
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.aspectRatio
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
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
import androidx.compose.foundation.layout.wrapContentHeight
import androidx.compose.animation.AnimatedContent
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.lazy.itemsIndexed
import androidx.compose.foundation.lazy.rememberLazyListState
import androidx.compose.foundation.lazy.grid.GridCells
import androidx.compose.foundation.lazy.grid.LazyVerticalGrid
import androidx.compose.foundation.lazy.grid.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.AccountCircle
import androidx.compose.material.icons.filled.Android
import androidx.compose.material.icons.filled.Add
import androidx.compose.material.icons.filled.Apps
import androidx.compose.material.icons.filled.AddToHomeScreen
import androidx.compose.material.icons.filled.Check
import androidx.compose.material.icons.filled.CheckCircle
import androidx.compose.material.icons.filled.Checklist
import androidx.compose.material.icons.filled.ArrowBack
import androidx.compose.material.icons.filled.GridView
import androidx.compose.material.icons.filled.SwapVert
import androidx.compose.material.icons.filled.ViewCarousel
import androidx.compose.material.icons.filled.ViewList
import androidx.compose.material.icons.filled.Archive
import androidx.compose.material.icons.filled.CloudDownload
import androidx.compose.material.icons.filled.CloudSync
import androidx.compose.material.icons.filled.CloudUpload
import androidx.compose.material.icons.filled.Unarchive
import androidx.compose.material.icons.filled.Close
import androidx.compose.material.icons.filled.ContentCopy
import androidx.compose.material.icons.filled.Delete
import androidx.compose.material.icons.filled.Edit
import androidx.compose.material.icons.filled.Extension
import androidx.compose.material.icons.filled.SportsEsports
import androidx.compose.material.icons.filled.Tune
import androidx.compose.material.icons.filled.Tv
import androidx.compose.material.icons.filled.Layers
import androidx.compose.material.icons.filled.DeveloperBoard
import androidx.compose.material.icons.filled.Widgets
import androidx.compose.material.icons.filled.ExpandLess
import androidx.compose.material.icons.filled.ExpandMore
import androidx.compose.material.icons.filled.KeyboardArrowRight
import androidx.compose.material.icons.filled.Help
import androidx.compose.material.icons.filled.Description
import androidx.compose.material.icons.filled.Info
import androidx.compose.material.icons.filled.MoreVert
import androidx.compose.material.icons.filled.OpenInNew
import androidx.compose.material.icons.filled.Public
import androidx.compose.material.icons.filled.RadioButtonUnchecked
import androidx.compose.material.icons.filled.Refresh
import androidx.compose.material.icons.filled.Share
import androidx.compose.material.icons.filled.SwapHoriz
import androidx.compose.material.icons.filled.Download
import androidx.compose.material.icons.filled.DriveFileMove
import androidx.compose.material.icons.filled.FileUpload
import androidx.compose.material.icons.filled.Folder
import androidx.compose.material.icons.filled.InsertDriveFile
import androidx.compose.material.icons.filled.SdCard
import androidx.compose.material.icons.filled.Search
import androidx.compose.material.icons.filled.Settings
import androidx.compose.material.icons.filled.Upload
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Checkbox
import androidx.compose.material3.Divider
import androidx.compose.material3.FilledTonalButton
import androidx.compose.material3.DropdownMenu
import androidx.compose.material3.DropdownMenuItem
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.OutlinedTextFieldDefaults
import androidx.compose.material3.RadioButton
import com.winlator.star.communityconfigs.AccountManager
import com.winlator.star.store.SteamFriendsAction
import com.winlator.star.communityconfigs.CanonicalDevice
import com.winlator.star.communityconfigs.CanonicalGame
import com.winlator.star.communityconfigs.CommunityConfigApply
import com.winlator.star.communityconfigs.CommunityConfigRef
import com.winlator.star.communityconfigs.DeviceIdentity
import com.winlator.star.communityconfigs.EnvVarScrub
import com.winlator.star.communityconfigs.ShortcutExporter
import com.winlator.star.communityconfigs.UploadedConfigsStore.UploadedConfig
import com.winlator.star.communityconfigs.GameMatcher
import com.winlator.star.communityconfigs.ShortcutConfig
import com.winlator.star.communityconfigs.WorkerConfigEntry
import androidx.compose.material3.Slider
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Tab
import androidx.compose.material3.TabRow
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.MutableState
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableIntStateOf
import androidx.compose.runtime.mutableStateListOf
import androidx.compose.runtime.mutableStateMapOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.setValue
import androidx.compose.runtime.SideEffect
import com.winlator.star.ui.AccountAvatar
import com.winlator.star.ui.AccountUiBus
import com.winlator.star.ui.ComponentReturnBus
import com.winlator.star.ui.EmulatorLabels
import com.winlator.star.ui.LocalTopBarActions
import com.winlator.star.ui.LocalTopBarTransparent
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.focus.focusRequester
import androidx.compose.ui.focus.onFocusChanged
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.compose.ui.input.key.Key
import androidx.compose.ui.input.key.KeyEventType
import androidx.compose.ui.input.key.key
import androidx.compose.ui.input.key.onPreviewKeyEvent
import androidx.compose.ui.input.key.type
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.input.pointer.pointerInput
import androidx.compose.ui.graphics.Brush
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.layout.ContentScale
import androidx.compose.ui.platform.LocalClipboardManager
import androidx.compose.ui.platform.LocalConfiguration
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalLifecycleOwner
import androidx.compose.ui.platform.LocalSoftwareKeyboardController
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleEventObserver
import androidx.compose.ui.text.AnnotatedString
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.input.PasswordVisualTransformation
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.sp
import androidx.compose.ui.res.stringResource
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import androidx.core.content.ContextCompat
import androidx.core.content.FileProvider
import androidx.lifecycle.viewmodel.compose.viewModel
import androidx.preference.PreferenceManager
import androidx.compose.ui.viewinterop.AndroidView
import com.winlator.star.R
import com.winlator.star.SettingsFragment
import com.winlator.star.XServerDisplayActivity
import com.winlator.star.XrActivity
import com.winlator.star.box64.Box64Preset
import com.winlator.star.box64.Box64PresetManager
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.ui.text.input.KeyboardType
import com.winlator.star.container.Container
import com.winlator.star.container.GameDetails
import com.winlator.star.components.ComponentCatalog
import com.winlator.star.components.GameRecommendations
import com.winlator.star.container.Shortcut
import com.winlator.star.linux.LinuxRuntimeInstaller
import com.winlator.star.linux.LinuxRuntimeUpdate
import com.winlator.star.linux.LinuxShortcuts
import com.winlator.star.androidgames.AndroidGames
import com.winlator.star.reshade.ReshadeManager
import com.winlator.star.contentdialog.GraphicsDriverConfigDialog
import com.winlator.star.contents.AdrenotoolsManager
import com.winlator.star.contents.WrapperManager
import com.winlator.star.contents.ContentProfile
import com.winlator.star.contents.ContentsManager
import com.winlator.star.contents.Downloader
import com.winlator.star.ui.findActivity
import com.winlator.star.ui.screens.adrenodownload.AdrenoDriverDownloadSheet
import com.winlator.star.ui.screens.adrenodownload.RemoteDriverEntry
import com.winlator.star.ui.screens.adrenodownload.RemoteDriverRepository
import com.winlator.star.core.BannerinDInput
import com.winlator.star.core.BannerinXInput
import com.winlator.star.core.ControllerIdentity
import com.winlator.star.core.DInputVibration
import com.winlator.star.core.DInputVisibility
import com.winlator.star.core.GameXInputDlls
import com.winlator.star.core.GameModCache
import com.winlator.star.core.GameMods
import com.winlator.star.core.RumbleMotors
import com.winlator.star.core.StickPacing
import com.winlator.star.core.CopyGameToDriveC
import com.winlator.star.core.MoveGameToContainer
import com.winlator.star.core.DefaultVersion
import com.winlator.star.core.MediaDecoder
import com.winlator.star.core.FileUtils
import com.winlator.star.core.GameFolderScanner
import com.winlator.star.core.CustomSaveVault
import com.winlator.star.core.GameSaveBackup
import com.winlator.star.core.KeyValueSet
import com.winlator.star.ui.components.ContainerGlossarySheet
import com.winlator.star.ui.components.DraggableAddButton
import com.winlator.star.ui.components.EmuAccountConflictDialog
import com.winlator.star.ui.theme.DangerRed
import com.winlator.star.core.LogInventory
import com.winlator.star.core.LogLocation
import com.winlator.star.core.StringUtils
import com.winlator.star.contentdialog.DXVKConfigDialog
import com.winlator.star.core.WineInfo
import com.winlator.star.core.WinePath
import com.winlator.star.core.WineUtils
import com.winlator.star.util.InAppFilePicker
import com.winlator.star.fexcore.FEXCoreManager
import com.winlator.star.fexcore.FEXCorePreset
import com.winlator.star.fexcore.FEXCorePresetManager
import com.winlator.star.inputcontrols.ControlsProfile
import com.winlator.star.inputcontrols.InputControlsManager
import com.winlator.star.midi.MidiManager
import com.winlator.star.store.GoldbergComponent
import com.winlator.star.store.GoldbergMode
import com.winlator.star.store.GoldbergPatcher
import com.winlator.star.store.SteamDatabase
import com.winlator.star.store.SteamGameUpdater
import com.winlator.star.store.SteamHostComponent
import com.winlator.star.store.SteamLiteComponent
import com.winlator.star.store.EaSupport
import com.winlator.star.store.steamscript.InstallScriptExecutor
import com.winlator.star.store.SteamLoginActivity
import com.winlator.star.store.SteamPrefs
import com.winlator.star.store.SteamSessionManager
import com.winlator.star.store.StarLaunchBridge
import com.winlator.star.store.SteamSaveManagerActivity
import com.winlator.star.store.SteamStoreSearch
import com.winlator.star.store.compose.ContainerPickerDialog
import com.winlator.star.ui.theme.Divider as DividerColor
import com.winlator.star.ui.theme.LocalAccentDim
import com.winlator.star.ui.theme.OnSurface
import com.winlator.star.ui.theme.OnSurfaceVariant
import com.winlator.star.ui.theme.Surface as SurfaceColor
import com.winlator.star.ui.theme.SurfaceVariant
import com.winlator.star.ui.theme.SurfaceVariant as SurfaceVariantColor
import com.winlator.star.widget.CPUListView
import com.winlator.star.ui.components.EnvVarsEditor
import com.winlator.star.ui.components.StickRateStepper
import com.winlator.star.ui.components.AudioSettingsDialog
import com.winlator.star.ui.components.audioConfigFromEnv
import com.winlator.star.ui.components.audioConfigToEnv
import com.winlator.star.ui.components.PlayerSlotsEditor
import com.winlator.star.ui.components.CollapsibleRail
import com.winlator.star.ui.components.RailItem
import com.winlator.star.ui.components.RailLink
import com.winlator.star.ui.components.RailSection
import com.winlator.star.ui.components.RailTopTabs
import com.winlator.star.ui.components.rememberRailState
import android.net.Uri
import android.os.Build
import androidx.documentfile.provider.DocumentFile
import com.winlator.star.ui.DeckDialogBars
import com.winlator.star.ui.DeckDialogScaled
import kotlin.math.roundToInt
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.awaitAll
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File
import java.io.FileOutputStream
import java.io.FileWriter
import java.io.BufferedReader
import java.io.FileReader
import java.io.IOException
import java.lang.reflect.Field
import org.json.JSONArray
import org.json.JSONObject

@Composable
fun ShortcutsScreen(vm: ShortcutsViewModel = viewModel()) {
    val shortcuts by vm.shortcuts.collectAsState(initial = emptyList())
    val sortOrder by vm.sortOrder.collectAsState()
    val viewMode by vm.viewMode.collectAsState()
    val context = LocalContext.current
    val activity = context as Activity

    // The per-game ⋮ menu (which dialog is open for which game, and the flows behind each item) lives in ShortcutActions, shared with the Deck game page.
    // The local delegates keep every call site below reading exactly as before.
    val actions = rememberShortcutActions(vm)
    var confirmRemove by actions::confirmRemove
    // Multi-select. Keyed by file path rather than by Shortcut because refresh() rebuilds the
    // objects, and a set of stale instances would silently stop matching anything.
    var selectionMode by remember { mutableStateOf(false) }
    var selectedPaths by remember { mutableStateOf(setOf<String>()) }
    var confirmRemoveSelected by remember { mutableStateOf(false) }
    var cloneTarget by actions::cloneTarget
    var settingsShortcut by actions::settingsShortcut
    var copyToDriveCTarget by actions::copyToDriveCTarget
    var changeExeTarget by actions::changeExeTarget
    var gameDetailsShortcut by actions::gameDetailsShortcut
    var propertiesShortcut by actions::propertiesShortcut
    var logsShortcut by actions::logsShortcut
    var showCommunityBrowser by actions::showCommunityBrowser
    // XMB view: a nested menu is open (hides the + button).
    var xmbNested by remember { mutableStateOf(false) }
    // The launch flow (EA checks, launch-method sheet, SteamLite pre-flight, Goldberg, component downloads, Steam update/verify) lives in ShortcutLauncher.
    // The Deck home shares it verbatim.
    val launcher = rememberShortcutLauncher()
    fun requestLaunch(shortcut: Shortcut) = launcher.requestLaunch(shortcut)
    // Resume a SteamLite launch that failed inside the container once the library is loaded.
    LaunchedEffect(shortcuts) { launcher.resumePendingRelaunch(shortcuts) }
    var showSortMenu by remember { mutableStateOf(false) }

    // The ⋮ items that start a flow rather than open a dialog.
    val scrapeCoverFor: (Shortcut) -> Unit = actions::scrapeCoverFor
    val communityConfigsFor: (Shortcut) -> Unit = actions::communityConfigsFor

    fun startSaveBackup(shortcut: Shortcut) = actions.startSaveBackup(shortcut)
    fun startSaveRestore(shortcut: Shortcut) = actions.startSaveRestore(shortcut)
    val topBarActions = LocalTopBarActions.current
    // The XMB view draws its own backdrop, so it asks for a see-through top bar (MainActivity only
    // honours that on the Games route). Dropped when leaving XMB or this screen.
    val topBarTransparent = LocalTopBarTransparent.current
    LaunchedEffect(viewMode, shortcuts.isEmpty()) {
        topBarTransparent.value = viewMode == ShortcutViewMode.XMB && shortcuts.isNotEmpty()
    }
    DisposableEffect(Unit) { onDispose { topBarTransparent.value = false } }
    // LaunchedEffect — not SideEffect — so this runs in the same dispatcher queue as
    // MainActivity's route-change clear (which is a LaunchedEffect). Parent enqueues
    // first and runs first (clears); we enqueue second and run after (sets). A
    // SideEffect would run synchronously during commit, getting steamrolled by the
    // parent's clear when it fires post-commit.
    LaunchedEffect(viewMode, selectionMode, selectedPaths) {
        topBarActions.value = {
            // Steam friends + chat — only renders when signed in to Steam (login-gated internally).
            SteamFriendsAction()
            IconButton(onClick = { showCommunityBrowser = true }) {
                Icon(
                    imageVector = Icons.Filled.Public,
                    contentDescription = "Community configs",
                    tint = androidx.compose.ui.graphics.Color.White,
                )
            }
            if (selectionMode) {
                Text(
                    "${selectedPaths.size}",
                    color = androidx.compose.ui.graphics.Color.White,
                    modifier = Modifier.padding(end = 2.dp),
                )
                IconButton(
                    onClick = { confirmRemoveSelected = true },
                    enabled = selectedPaths.isNotEmpty(),
                ) {
                    Icon(
                        Icons.Filled.Delete,
                        contentDescription = "Remove selected",
                        tint = if (selectedPaths.isEmpty())
                            androidx.compose.ui.graphics.Color.White.copy(alpha = 0.4f)
                        else DangerRed,
                    )
                }
            }
            IconButton(onClick = {
                selectionMode = !selectionMode
                if (!selectionMode) selectedPaths = emptySet()
            }) {
                Icon(
                    imageVector = if (selectionMode) Icons.Filled.Close else Icons.Filled.Checklist,
                    contentDescription = if (selectionMode) "Cancel selection" else "Select shortcuts",
                    tint = androidx.compose.ui.graphics.Color.White,
                )
            }
            // One button cycling list → grid → compact grid → XMB. The icon shows what you get NEXT,
            // matching how the two-state version behaved.
            IconButton(onClick = { vm.cycleViewMode() }) {
                Icon(
                    imageVector = when (viewMode) {
                        ShortcutViewMode.LIST -> Icons.Filled.GridView
                        ShortcutViewMode.GRID -> Icons.Filled.Apps
                        ShortcutViewMode.GRID_COMPACT -> Icons.Filled.ViewCarousel
                        ShortcutViewMode.XMB -> Icons.Filled.ViewList
                    },
                    contentDescription = when (viewMode) {
                        ShortcutViewMode.LIST -> "Grid view"
                        ShortcutViewMode.GRID -> "Compact grid view"
                        ShortcutViewMode.GRID_COMPACT -> "XMB view"
                        ShortcutViewMode.XMB -> "List view"
                    },
                    tint = androidx.compose.ui.graphics.Color.White,
                )
            }
            Box {
                IconButton(onClick = { showSortMenu = true }) {
                    Icon(Icons.Filled.SwapVert, contentDescription = "Sort", tint = androidx.compose.ui.graphics.Color.White)
                }
                DropdownMenu(expanded = showSortMenu, onDismissRequest = { showSortMenu = false }) {
                    val orders = listOf(
                        ShortcutSortOrder.NAME_ASC  to "Name A→Z",
                        ShortcutSortOrder.NAME_DESC to "Name Z→A",
                        ShortcutSortOrder.CONTAINER to "Container",
                    )
                    orders.forEach { (order, label) ->
                        DropdownMenuItem(
                            text = {
                                Text(
                                    label,
                                    color = if (sortOrder == order)
                                        MaterialTheme.colorScheme.primary
                                    else
                                        MaterialTheme.colorScheme.onSurface,
                                )
                            },
                            onClick = { vm.setSortOrder(order); showSortMenu = false },
                        )
                    }
                }
            }
        }
    }

    // Refresh list whenever this screen resumes (consistent with ContainersScreen and SavesScreen)
    val lifecycleOwner = LocalLifecycleOwner.current
    DisposableEffect(lifecycleOwner) {
        val observer = LifecycleEventObserver { _, event ->
            if (event == Lifecycle.Event.ON_RESUME) vm.refresh()
        }
        lifecycleOwner.lifecycle.addObserver(observer)
        onDispose { lifecycleOwner.lifecycle.removeObserver(observer) }
    }

    // XMB options column = a card's ⋮ menu, reordered for a D-pad (common first, Remove last). Items with
    // a `menu` open as nested XMB columns (XmbGameSettings.kt / XmbGameTools*.kt); Settings opens the Shortcut Settings page
    // (or the classic dialog outside the Deck shell) and the three that hand off to Android or a full screen keep their handlers.
    val xmbHost = XmbGameHost(
        remove = { vm.remove(it, context) },
        containers = { vm.containers() },
    )
    val xmbActionsFor: (Shortcut) -> List<XmbAction> = { shortcut ->
        xmbGameActions(context, shortcut, xmbHost, openSettings = { settingsShortcut = it })
    }

    Column(modifier = Modifier.fillMaxSize()) {
        Box(modifier = Modifier.weight(1f).fillMaxWidth()) {
            if (shortcuts.isEmpty()) {
                Text(
                    text = "No shortcuts yet.",
                    color = OnSurfaceVariant,
                    modifier = Modifier.align(Alignment.Center),
                )
            } else {
                AnimatedContent(targetState = viewMode, label = "layout") { mode ->
                    if (mode == ShortcutViewMode.XMB) {
                        // The row holds the latest XMB_ROW_LIMIT games (the rest are on the All Games page); picking games to
                        // select needs them all.
                        val xmbRow = remember(shortcuts, selectionMode) {
                            if (selectionMode) shortcuts else xmbRowOf(xmbRecentFirst(context, shortcuts))
                        }
                        ShortcutsXmbView(
                            shortcuts = xmbRow,
                            allShortcuts = shortcuts,
                            selectionMode = selectionMode,
                            selectedPaths = selectedPaths,
                            onToggleSelect = { selectedPaths = selectedPaths.toggle(it.file.path) },
                            onExitSelection = { selectionMode = false; selectedPaths = emptySet() },
                            onPlay = { requestLaunch(it) },
                            actionsFor = xmbActionsFor,
                            storeBadges = { XmbStoreBadges(it) },
                            sdBadge = { XmbSdBadge(it) },
                            onReloadGames = { vm.refresh() },
                            onNestedChange = { xmbNested = it },
                        )
                    } else if (mode != ShortcutViewMode.LIST) {
                        // Compact keeps a CONSTANT tile size across orientation: derive the column
                        // count from the shortest screen edge so portrait resolves to exactly 4 and
                        // landscape flows to more columns of the SAME width (was Fixed(4) → tiles
                        // ballooned to giants in landscape). The original grid stays adaptive.
                        val cfg = LocalConfiguration.current
                        val compactCols = (cfg.screenWidthDp.toFloat() /
                            (minOf(cfg.screenWidthDp, cfg.screenHeightDp) / 4f)).roundToInt().coerceAtLeast(4)
                        LazyVerticalGrid(
                            columns = if (mode == ShortcutViewMode.GRID_COMPACT) GridCells.Fixed(compactCols)
                                      else GridCells.Adaptive(minSize = 120.dp),
                            modifier = Modifier.fillMaxSize(),
                            contentPadding = PaddingValues(8.dp),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            items(shortcuts, key = { it.file.path }) { shortcut ->
                                // Android games keep only what makes sense outside Wine: no settings, container moves, exe,
                                // export, community configs, logs or saves.
                                val wine = remember(shortcut) { !AndroidGames.isAndroidEntry(shortcut) }
                                val wineOnly = remember(shortcut) { isWineEntry(shortcut) }
                                ShortcutGridItem(
                                    shortcut = shortcut,
                                    selectionMode = selectionMode,
                                    selected = shortcut.file.path in selectedPaths,
                                    onRun = {
                                        if (selectionMode) selectedPaths = selectedPaths.toggle(shortcut.file.path)
                                        else requestLaunch(shortcut)
                                    },
                                    onSettings = if (wine) ({ settingsShortcut = shortcut }) else null,
                                    onRemove = { confirmRemove = shortcut },
                                    onClone = if (wineOnly) ({ cloneTarget = shortcut }) else null,
                                    onCopyToDriveC = if (wineOnly) ({ copyToDriveCTarget = shortcut }) else null,
                                    onChangeExe = if (wineOnly) ({ changeExeTarget = shortcut }) else null,
                                    onAddToHome = { addToHomeScreen(context, shortcut) },
                                    onExport = if (wineOnly) ({ exportShortcut(context, shortcut) }) else null,
                                    onProperties = { propertiesShortcut = shortcut },
                                    onScrapeCover = { scrapeCoverFor(shortcut) },
                                    onCommunityConfigs = if (wineOnly) ({ communityConfigsFor(shortcut) }) else null,
                                    onGameDetails = { gameDetailsShortcut = shortcut },
                                    onViewLogs = if (wineOnly) ({ logsShortcut = shortcut }) else null,
                                    onShareLogs = if (wineOnly) ({ shareGameLogs(context, shortcut.name) }) else null,
                                    onCloudSaves = if (wineOnly && isSteamOriginShortcut(shortcut))
                                        ({ launchSaveManager(context, steamAppIdOf(shortcut)) }) else null,
                                    onBackupSaves = if (wine && isCustomShortcut(shortcut))
                                        ({ startSaveBackup(shortcut) }) else null,
                                    onRestoreSaves = if (wine && isCustomShortcut(shortcut))
                                        ({ startSaveRestore(shortcut) }) else null,
                                )
                            }
                        }
                    } else {
                        LazyColumn(modifier = Modifier.fillMaxSize()) {
                            items(shortcuts, key = { it.file.path }) { shortcut ->
                                val itemRun = {
                                    if (selectionMode) selectedPaths = selectedPaths.toggle(shortcut.file.path)
                                    else requestLaunch(shortcut)
                                }
                                val itemSettings = { settingsShortcut = shortcut }
                                val itemRemove = { confirmRemove = shortcut }
                                val itemClone = { cloneTarget = shortcut }
                                val itemCopyToDriveC = { copyToDriveCTarget = shortcut }
                                val itemChangeExe = { changeExeTarget = shortcut }
                                val itemAddToHome = { addToHomeScreen(context, shortcut) }
                                val itemExport = { exportShortcut(context, shortcut) }
                                val itemProperties = { propertiesShortcut = shortcut }
                                val wine = remember(shortcut) { !AndroidGames.isAndroidEntry(shortcut) }
                                val wineOnly = remember(shortcut) { isWineEntry(shortcut) }
                                ShortcutItemLayoutL(
                                    shortcut = shortcut,
                                    selectionMode = selectionMode,
                                    selected = shortcut.file.path in selectedPaths,
                                    onRun = itemRun,
                                    onSettings = if (wine) itemSettings else null,
                                    onRemove = itemRemove,
                                    onClone = if (wineOnly) itemClone else null,
                                    onCopyToDriveC = if (wineOnly) itemCopyToDriveC else null,
                                    onChangeExe = if (wineOnly) itemChangeExe else null,
                                    onAddToHome = itemAddToHome,
                                    onExport = if (wineOnly) itemExport else null,
                                    onProperties = itemProperties,
                                    onScrapeCover = { scrapeCoverFor(shortcut) },
                                    onCommunityConfigs = if (wineOnly) ({ communityConfigsFor(shortcut) }) else null,
                                    onGameDetails = { gameDetailsShortcut = shortcut },
                                    onViewLogs = if (wineOnly) ({ logsShortcut = shortcut }) else null,
                                    onShareLogs = if (wineOnly) ({ shareGameLogs(context, shortcut.name) }) else null,
                                    onCloudSaves = if (wineOnly && isSteamOriginShortcut(shortcut))
                                        ({ launchSaveManager(context, steamAppIdOf(shortcut)) }) else null,
                                    onBackupSaves = if (wine && isCustomShortcut(shortcut))
                                        ({ startSaveBackup(shortcut) }) else null,
                                    onRestoreSaves = if (wine && isCustomShortcut(shortcut))
                                        ({ startSaveRestore(shortcut) }) else null,
                                )
                            }
                        }
                    }
                }
            }
            // Long-press and slide along the bottom to move it off a card's buttons. Hidden while an XMB
            // menu is open (it would sit on top of the menu's rows).
            if (!(viewMode == ShortcutViewMode.XMB && xmbNested)) DraggableAddButton(
                prefKey = "games",
                onClick = { GamesScreenRequests.pending = GamesScreenRequests.Request(GameMenuAction.ADD_GAME) },
                outerPadding = 16.dp,
                buttonModifier = Modifier
                    .size(56.dp)
                    .clip(RoundedCornerShape(12.dp))
                    .border(1.5.dp, MaterialTheme.colorScheme.primary, RoundedCornerShape(12.dp))
                    .background(MaterialTheme.colorScheme.surface),
            ) {
                Icon(
                    Icons.Filled.Add,
                    contentDescription = "Add Shortcut",
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(28.dp),
                )
            }
        }
    }

    // The add-games flows and the one-shot requests (Deck hand-offs, My account, the component-install
    // return) live in GameActionsHost, which the Deck shell also mounts on its own.
    GameActionsHost(vm, actions)

    // Bulk remove. Counts rather than names: a list of twenty titles is not something anyone
    // reads, and the number is the part that decides whether you meant it.
    if (confirmRemoveSelected) {
        val targets = shortcuts.filter { it.file.path in selectedPaths }
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemoveSelected = false },
            title = { Text("Remove ${targets.size} shortcut${if (targets.size == 1) "" else "s"}?") },
            text = {
                Text(
                    if (targets.size == 1) "Remove \"${targets.first().name}\"?"
                    else "Remove these ${targets.size} shortcuts? The games themselves are left " +
                         "on disk — only the shortcuts go."
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    var ok = 0
                    targets.forEach { if (vm.remove(it, context)) ok++ }
                    confirmRemoveSelected = false
                    selectedPaths = emptySet()
                    selectionMode = false
                    Toast.makeText(
                        context,
                        if (ok == targets.size) "Removed $ok shortcut${if (ok == 1) "" else "s"}."
                        else "Removed $ok of ${targets.size} — the rest could not be deleted.",
                        Toast.LENGTH_SHORT,
                    ).show()
                }) { Text("Remove", color = DangerRed) }
            },
            dismissButton = {
                TextButton(onClick = { confirmRemoveSelected = false }) { Text("Cancel") }
            },
        )
    }

    // Per-game ⋮ menu dialogs (shared with the Deck game page).
    ShortcutActionDialogs(actions)

    // Launch-flow dialogs (EA, launch method, SteamLite pre-flight, component download, Steam update/verify).
    ShortcutLaunchDialogs(launcher, onRemove = { vm.remove(it, context) })
}

/**
 * Every dialog behind the per-game ⋮ menu (remove, clone, Drive C, change exe, save backup/restore,
 * logs, properties, cover scraping, community configs with its apply/upload flows, the per-game
 * editor and Game Details). Shared by the Games screen and the Deck game page.
 */
@Composable
internal fun ShortcutActionDialogs(actions: ShortcutActions) {
    val vm = actions.vm
    val context = LocalContext.current
    val scope = actions.scope
    var confirmRemove by actions::confirmRemove
    var cloneTarget by actions::cloneTarget
    var moveTarget by actions::moveTarget
    var restoreZipUri by actions::restoreZipUri
    var restoreForName by actions::restoreForName
    var emuConflicts by actions::emuConflicts
    var backupFormatShortcut by actions::backupFormatShortcut
    var settingsShortcut by actions::settingsShortcut
    var copyToDriveCTarget by actions::copyToDriveCTarget
    var changeExeTarget by actions::changeExeTarget
    var gameDetailsShortcut by actions::gameDetailsShortcut
    var propertiesShortcut by actions::propertiesShortcut
    var logsShortcut by actions::logsShortcut
    var scrapeTarget by actions::scrapeTarget
    val scrapeCovers = actions.scrapeCovers
    var scrapeLoading by actions::scrapeLoading
    var communityTarget by actions::communityTarget
    var communityResult by actions::communityResult
    var communityLoading by actions::communityLoading
    var communitySearch by remember(communityTarget) { mutableStateOf("") }
    var communitySearchResults by remember(communityTarget) { mutableStateOf<List<CanonicalGame>>(emptyList()) }
    var showCommunityBrowser by actions::showCommunityBrowser
    var applyPicker by actions::applyPicker
    var applyMismatch by actions::applyMismatch
    var applyBusy by actions::applyBusy
    var applyResult by actions::applyResult
    var applyTarget by actions::applyTarget
    var installSheetFor by actions::installSheetFor
    var driverSheetFor by actions::driverSheetFor
    var exportResult by actions::exportResult
    var importPendingTarget by actions::importPendingTarget
    var importedConfigUri by actions::importedConfigUri
    var uploadingConfig by actions::uploadingConfig
    var uploadStarted by actions::uploadStarted
    var replaceUploadPrompt by actions::replaceUploadPrompt
    var showMyUploads by actions::showMyUploads
    var showMyAccount by actions::showMyAccount
    var myUploads by actions::myUploads
    var deleteUploadRow by actions::deleteUploadRow
    var expandedUploadSha by actions::expandedUploadSha
    var uploadDescText by actions::uploadDescText
    var uploadDescLoading by actions::uploadDescLoading
    var configAction by actions::configAction
    var detailFor by actions::detailFor
    // Labels of missing components/drivers that resolved after an install (→ checkmark instead of a
    // button). Drivers are namespaced "driver:<wanted>" so they can't collide with component labels.
    val resolvedMissing = remember(applyResult) { mutableStateListOf<String>() }
    // Any install sheet (component OR driver) open → hide EVERY community dialog layer so the
    // ModalBottomSheet isn't rendered behind an AlertDialog's window; they reappear when it closes.
    // The chooser + detail layers join the predicate so the lower community dialogs (match/browser/
    // picker/result) don't stack behind them; the chooser/detail themselves are gated on installSheetOpen.
    val installSheetOpen = installSheetFor != null || driverSheetFor != null
    val communityDialogsGated = installSheetOpen || configAction != null || detailFor != null
    // Lab: its own pages for the community configs, a game's logs and My account (LabCommunity.kt), instead of these dialogs.
    val labPages = com.winlator.star.ui.simple.LabNav.ready
    if (labPages) com.winlator.star.ui.simple.LabActionHandoffs(actions)

    // Shared apply runner — used by both the catalog browser and the per-shortcut sheet. Dispatches by
    // pick kind: a specific uploaded file applies THAT file; a device-row fallback applies the
    // best-for-device pick (offline path). Same downstream applyResult → smart-install flow either way.
    val runCommunityApply: (Shortcut, CommunityPick) -> Unit = { sc, pick ->
        applyBusy = true
        applyResult = null
        applyTarget = sc
        val onDone: (CommunityConfigApply.ConfigApplyResult) -> Unit = { res ->
            applyBusy = false
            applyResult = res
        }
        when (pick) {
            is CommunityPick.File -> vm.applyCommunityConfigFile(sc, pick.ref, onDone)
            is CommunityPick.Device -> vm.applyCommunityConfig(sc, pick.game, pick.device, onDone)
        }
    }
    // Kick off the real apply for a config: with an in-context shortcut (per-shortcut sheet) run it
    // straight; without one (browser) fall to the target picker. Reused by BOTH the chooser's "Apply to
    // game…" and the detail dialog's "Apply" so details never duplicates the apply/install flow.
    val startConfigApply: (CommunityPick, Shortcut?) -> Unit = { pick, sc ->
        if (sc != null) runCommunityApply(sc, pick) else applyPicker = pick
    }
    // Pick a target shortcut for a browser-selected config; warn when its game doesn't match.
    val chooseApplyTarget: (Shortcut, CommunityPick) -> Unit = { sc, pick ->
        applyPicker = null
        if (GameMatcher.match(sc.name, listOf(pick.game)).isNotEmpty()) runCommunityApply(sc, pick)
        else applyMismatch = sc to pick
    }

    // Phase 3 step 2 — IMPORT runner. Read + translate + apply an imported file to [sc], funnelling
    // into the SAME applyBusy → applyResult → smart-install flow a browsed config takes. A malformed
    // file returns a clean ok=false result (shown by the existing "Couldn't apply" dialog), never a crash.
    val runImport: (Shortcut, Uri) -> Unit = { sc, uri ->
        applyBusy = true
        applyResult = null
        applyTarget = sc
        vm.importConfigFile(uri, sc) { res ->
            applyBusy = false
            applyResult = res
        }
    }

    // Phase 3 step 2 — EXPORT. Write the generated config to cacheDir/community_configs/export/<file>
    // off-main, then hand it off. Share uses the app's existing FileProvider (${applicationId}.tileprovider,
    // the same authority the save-share + updater use); Save copies it to public Downloads and toasts.
    val shareExport: (ShortcutExporter.ExportResult) -> Unit = { res ->
        exportResult = null
        shareCommunityExport(context, scope, res)
    }
    val saveExportToDownloads: (ShortcutExporter.ExportResult) -> Unit = { res ->
        exportResult = null
        saveCommunityExportToDownloads(context, scope, res)
    }

    // Post-install fixup shared by the inline installer and the "Browse all versions" fallback sheet:
    // re-read what's on disk off-main, surgically auto-apply the resolved version to the target
    // shortcut, then mark the row done + refresh. Same behaviour the download sheet's onContentChanged had.
    val applyAfterInstall: (CommunityConfigApply.MissingComponent) -> Unit = { mc ->
        val target = applyTarget
        if (target != null) {
            scope.launch {
                val resolved = withContext(Dispatchers.IO) { applyCommunityComponentAfterInstall(context, target, mc) }
                if (resolved) {
                    if (mc.label !in resolvedMissing) resolvedMissing.add(mc.label)
                    vm.refresh()
                    Toast.makeText(context, "Installed and applied to \"${target.name}\".", Toast.LENGTH_SHORT).show()
                } else {
                    Toast.makeText(
                        context,
                        "Installed, but couldn't auto-apply — open \"Browse all versions\" to finish.",
                        Toast.LENGTH_LONG,
                    ).show()
                }
            }
        }
    }
    // ── Save Backup / Restore (custom-import games only) ──────────────────────────────────────────
    // In-app file picker for a backup .zip; on pick we hold the uri and show a target-container picker.
    // (GameSaveBackup.restore auto-detects the layout — GameHub steamuser <-> our xuser — so a GameHub
    // or Bannerlator save both restore through this one path; no format prompt needed.)
    val restoreSaveLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedUri(result.data)?.let { restoreZipUri = it }
    }

    // Back up this game's saves into the shared per-game folder via the one shared impl
    // (CustomSaveVault.manualBackup) so the ⋮ menu and the Save Manager agree; the dialog/UX + toasts
    // stay here. manualBackup discovers roots (with whole-container fallback) and zips off the main
    // thread, posting its result on the main thread.
    fun runCustomBackup(shortcut: Shortcut, layout: GameSaveBackup.BackupLayout) {
        val name = shortcut.name
        Toast.makeText(context, "Backing up saves for \"$name\"…", Toast.LENGTH_SHORT).show()
        CustomSaveVault.manualBackup(context, shortcut.container, shortcut, layout) { r ->
            if (r.wholeContainer && r.ok) {
                Toast.makeText(context, "No per-game saves detected — backed up the whole container.", Toast.LENGTH_LONG).show()
            }
            Toast.makeText(
                context,
                if (r.ok) "Backed up ${r.fileCount} files → ${r.path?.substringAfterLast('/')}"
                else "Backup failed: ${r.error ?: "unknown error"}",
                Toast.LENGTH_LONG,
            ).show()
        }
    }


    // The ⋮ menu's "Restore saves" (ShortcutActions.startSaveRestore) goes through this launcher.
    SideEffect {
        actions.launchRestorePicker = {
            restoreSaveLauncher.launch(InAppFilePicker.buildIntent(context, InAppFilePicker.SAVE, "Select a save .zip"))
        }
    }

    // Phase 3 step 2 — config-import picker (in-app File Manager, `.json` only). A known
    // [importPendingTarget] applies straight to that shortcut; otherwise (from the catalog browser)
    // the picked file is stashed and a target picker is shown.
    val importConfigInAppLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedUri(result.data)?.let { uri ->
                val target = importPendingTarget
                if (target != null) runImport(target, uri) else importedConfigUri = uri
            }
        }
    }
    // Launch the config-import picker for [target] (null = from the browser → pick a target afterwards).
    val launchConfigImport: (Shortcut?) -> Unit = { target ->
        importPendingTarget = target
        importConfigInAppLauncher.launch(
            InAppFilePicker.buildIntent(context, InAppFilePicker.JSON, "Select a config .json")
        )
    }
    // Open the My-uploads manager (shared by the per-game dialog button AND the My-account sheet).
    val openMyUploads: () -> Unit = {
        myUploads = null
        expandedUploadSha = null
        showMyUploads = true
        vm.loadMyUploads { myUploads = it }
    }
    // Open the My-account sheet (Phase 2), the globe browser's person-icon entry point.
    val openMyAccount: () -> Unit = { showMyAccount = true }

    // Lab draws the game menu's Remove, Clone, Copy to Drive C, Change executable, Move, save backup / restore and
    // Properties itself (LabGameActions.kt), on the same state and steps; the Classic dialogs below are skipped there.
    val lab = com.winlator.star.ui.theme.AppThemeState.simpleLook
    if (lab) com.winlator.star.ui.simple.LabShortcutActionDialogs(actions) { s, layout -> runCustomBackup(s, layout) }

    // Remove confirmation
    if (!lab) confirmRemove?.let { s ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmRemove = null },
            title = { Text("Remove shortcut?") },
            text = { Text("Remove \"${s.name}\"?") },
            confirmButton = {
                TextButton(onClick = {
                    val ok = vm.remove(s, context)
                    confirmRemove = null
                    Toast.makeText(
                        context,
                        if (ok) "Shortcut removed." else "Failed to remove shortcut.",
                        Toast.LENGTH_SHORT,
                    ).show()
                }) { Text("Remove") }
            },
            dismissButton = { TextButton(onClick = { confirmRemove = null }) { Text("Cancel") } },
        )
    }

    // Clone-to-container dialog. The copy is MoveGameToContainer with keepCopy: no overwrite of a same-name
    // game, the cover and exe drive follow, and the copy gets its own home-screen id.
    if (!lab) cloneTarget?.let { s ->
        val containers = vm.containers().filter { it.id != s.container.id }
        OutlinedAlertDialog(
            onDismissRequest = { cloneTarget = null },
            title = { Text("Select container") },
            text = {
                // Scroll so a long container list isn't clipped in landscape / on short screens.
                Column(
                    modifier = Modifier
                        .heightIn(max = 420.dp)
                        .verticalScroll(rememberScrollState()),
                ) {
                    if (containers.isEmpty()) Text(NO_OTHER_CONTAINER, color = OnSurfaceVariant)
                    containers.forEach { c ->
                        Text(
                            text = c.name,
                            modifier = Modifier
                                .fillMaxWidth()
                                .clickable {
                                    cloneTarget = null
                                    scope.launch {
                                        val r = withContext(Dispatchers.IO) { MoveGameToContainer.run(context, s, c, keepCopy = true) }
                                        Toast.makeText(
                                            context,
                                            MoveGameToContainer.message(r, s.name, c.name, keepCopy = true),
                                            Toast.LENGTH_LONG,
                                        ).show()
                                        if (r is MoveGameToContainer.Result.Done) vm.refresh()
                                    }
                                }
                                .padding(vertical = 12.dp),
                            color = OnSurface,
                        )
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { cloneTarget = null }) { Text("Cancel") } },
        )
    }

    // "Copy to Drive C…" — the shared confirm→copy→repoint flow, fed by the ⋮ menu item and the
    // editor's Storage row. Owns its own dialogs/progress; clears the target and refreshes on finish.
    if (!lab) CopyToDriveCCoordinator(
        target = copyToDriveCTarget,
        onFinished = { copyToDriveCTarget = null; vm.refresh() },
    )

    // "Change executable…" — pick a different .exe/.lnk in the game's folder and repoint the shortcut
    // at it (shared Exec-rewrite with copy-to-C). Fed by the ⋮ item and the editor's Executable row.
    if (!lab) ChangeExecutableCoordinator(
        target = changeExeTarget,
        onFinished = { changeExeTarget = null; vm.refresh() },
    )

    // "Container" — move this game to another container (or copy it there). Fed by the editor's Container
    // row and the Deck settings hand-off; clears the target and refreshes on finish.
    if (!lab) MoveToContainerCoordinator(
        target = moveTarget,
        containers = { vm.containers() },
        // Copied saves can carry an emulator account id the target already has a different one of.
        onEmuConflicts = { emuConflicts = it },
        onFinished = { moveTarget = null; vm.refresh() },
    )

    // Save Restore: a backup .zip has been picked — choose the TARGET container to restore it into,
    // then hand off to GameSaveBackup.restore (which unzips into that container and remaps the user).
    if (!lab) restoreZipUri?.let { uri ->
        ContainerPickerDialog(
            gameName = restoreForName,
            containers = vm.containers(),
            onDismiss = { restoreZipUri = null },
            onSelected = { chosen ->
                restoreZipUri = null
                Toast.makeText(context, "Restoring saves into \"${chosen.name}\"…", Toast.LENGTH_SHORT).show()
                GameSaveBackup.restore(context, uri, chosen) { r ->
                    Toast.makeText(
                        context,
                        if (r.ok) "Restored ${r.filesWritten} files to \"${chosen.name}\""
                        else "Restore failed: ${r.error ?: "unknown error"}",
                        Toast.LENGTH_LONG,
                    ).show()
                    emuConflicts = r.emuConflicts
                }
            },
        )
    }

    if (!lab) EmuAccountConflictDialog(conflicts = emuConflicts) { applied, _ ->
        emuConflicts = emptyList()
        if (applied > 0) {
            Toast.makeText(
                context,
                "Emulator account switched to the backup's — relaunch the game",
                Toast.LENGTH_LONG,
            ).show()
        }
    }

    // Save Backup: choose the archive layout before backing up (mirrors the Containers backup menu's
    // GameHub / Winlator-native choice), then run the scoped backup into the per-game folder.
    if (!lab) backupFormatShortcut?.let { s ->
        OutlinedAlertDialog(
            onDismissRequest = { backupFormatShortcut = null },
            title = { Text(stringResource(R.string.save_backup_format_title)) },
            text = {
                Column {
                    Text(
                        text = stringResource(R.string.save_backup_format_prompt),
                        color = OnSurfaceVariant,
                        style = MaterialTheme.typography.bodySmall,
                    )
                    Spacer(Modifier.height(8.dp))
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable {
                                backupFormatShortcut = null
                                runCustomBackup(s, GameSaveBackup.BackupLayout.WINLATOR)
                            }
                            .padding(vertical = 8.dp),
                    ) {
                        Text(stringResource(R.string.save_backup_format_winlator), color = MaterialTheme.colorScheme.primary)
                        Text(stringResource(R.string.save_backup_format_winlator_sub), color = OnSurfaceVariant, style = MaterialTheme.typography.bodySmall)
                    }
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable {
                                backupFormatShortcut = null
                                runCustomBackup(s, GameSaveBackup.BackupLayout.GAMEHUB)
                            }
                            .padding(vertical = 8.dp),
                    ) {
                        Text(stringResource(R.string.save_backup_format_gamehub), color = MaterialTheme.colorScheme.primary)
                        Text(stringResource(R.string.save_backup_format_gamehub_sub), color = OnSurfaceVariant, style = MaterialTheme.typography.bodySmall)
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { backupFormatShortcut = null }) { Text("Cancel") } },
        )
    }

    // "View logs" — straight to this game's logs, no trip through App Settings.
    //
    // Three outcomes, and it matters that they read differently: per-game folders off (nothing is
    // filed per game, so we cannot show "this game's" logs at all), on but nothing captured yet, or
    // the viewer. Silently opening an empty viewer for the first two would look like a bug.
    if (!labPages) logsShortcut?.let { s ->
        val entry = remember(s.name) { LogInventory.forGame(context, s.name) }
        val perGameOff = remember { !LogLocation.isPerGameEnabled(context) }
        if (entry != null) {
            androidx.compose.ui.window.Dialog(
                onDismissRequest = { logsShortcut = null },
                properties = androidx.compose.ui.window.DialogProperties(usePlatformDefaultWidth = false),
            ) {
                DeckDialogBars()
                DeckDialogScaled {
                    Surface(modifier = Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
                        LogViewerScreen(entry = entry, onClose = { logsShortcut = null })
                    }
                }
            }
        } else {
            OutlinedAlertDialog(
                onDismissRequest = { logsShortcut = null },
                title = { Text("No logs for ${s.name}") },
                text = {
                    Text(
                        if (perGameOff)
                            "Per-game log folders are turned off, so everything is written to one " +
                            "shared folder and logs can't be traced back to a single game. Turn them " +
                            "on in Settings › Logs, then play ${s.name} once."
                        else
                            "Nothing has been captured for ${s.name} yet. Logs are written while a " +
                            "game runs — play it once, then check back here."
                    )
                },
                confirmButton = { TextButton(onClick = { logsShortcut = null }) { Text("OK") } },
            )
        }
    }

    // Shortcut properties dialog
    if (!lab) propertiesShortcut?.let { s ->
        val playtimePrefs = context.getSharedPreferences("playtime_stats", Context.MODE_PRIVATE)
        val playtimeKey = "${s.name}_playtime"
        val playCountKey = "${s.name}_play_count"
        val totalMs = playtimePrefs.getLong(playtimeKey, 0L)
        val playCount = playtimePrefs.getInt(playCountKey, 0)
        val seconds = (totalMs / 1000) % 60
        val minutes = (totalMs / (1000 * 60)) % 60
        val hours   = (totalMs / (1000 * 60 * 60)) % 24
        val days    = (totalMs / (1000 * 60 * 60 * 24))
        val formatted = String.format("%dd %02dh %02dm %02ds", days, hours, minutes, seconds)
        var didReset by remember { mutableStateOf(false) }
        OutlinedAlertDialog(
            onDismissRequest = { propertiesShortcut = null },
            title = { Text("Properties") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text(if (didReset) "Number of times played: 0" else "Number of times played: $playCount")
                    Text(if (didReset) "Playtime: 0d 00h 00m 00s" else "Playtime: $formatted")
                    Button(
                        onClick = {
                            playtimePrefs.edit().remove(playtimeKey).remove(playCountKey).apply()
                            didReset = true
                        },
                        modifier = Modifier.fillMaxWidth()
                    ) { Text("Reset Properties") }
                }
            },
            confirmButton = { TextButton(onClick = { propertiesShortcut = null }) { Text("Close") } }
        )
    }

    // Scrape cover dialog
    val sc = scrapeTarget
    if (sc != null) {
        OutlinedAlertDialog(
            onDismissRequest = { scrapeTarget = null },
            title = { Text("Scrape cover for \"${sc.name}\"") },
            text = {
                if (scrapeLoading) {
                    Text("Searching SteamGridDB...", color = OnSurfaceVariant)
                } else if (scrapeCovers.isEmpty()) {
                    Text("No covers found.", color = OnSurfaceVariant)
                } else {
                    Column(
                        modifier = Modifier
                            .fillMaxWidth()
                            .heightIn(max = 400.dp)
                            .verticalScroll(rememberScrollState()),
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        scrapeCovers.forEach { (bmp, url) ->
                            Box(
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .clip(RoundedCornerShape(8.dp))
                                    .clickable {
                                        scope.launch(Dispatchers.IO) {
                                            val conn = java.net.URL(url).openConnection() as java.net.HttpURLConnection
                                            conn.connectTimeout = 15000
                                            conn.readTimeout = 20000
                                            val full = ImageUtils.fitCoverArt(BitmapFactory.decodeStream(conn.inputStream))
                                            conn.disconnect()
                                            if (full != null) {
                                                sc.saveCustomCoverArt(full)
                                                sc.icon = full
                                                val iconsDir = sc.container.getIconsDir(64)
                                                if (iconsDir != null) {
                                                    if (!iconsDir.exists()) iconsDir.mkdirs()
                                                    val iconName = kotlin.runCatching { sc.file.readLines().firstOrNull { it.startsWith("Icon=") }?.substringAfter("Icon=")?.trim() }.getOrNull() ?: sc.name
                                                    FileUtils.saveBitmapToFile(full, File(iconsDir, iconName + ".png"))
                                                }
                                            }
                                            withContext(Dispatchers.Main) {
                                                scrapeTarget = null
                                                vm.reloadShortcut(sc.file.path, full)
                                                Toast.makeText(context, "Cover saved.", Toast.LENGTH_SHORT).show()
                                            }
                                        }
                                    },
                            ) {
                                Image(
                                    bitmap = bmp.asImageBitmap(),
                                    contentDescription = null,
                                    contentScale = ContentScale.Crop,
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .heightIn(min = 120.dp),
                                )
                            }
                        }
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { scrapeTarget = null }) { Text("Cancel") } },
        )
    }

    // Community configs dialog (Phase 1 — match + suggest, read-only)
    if (!communityDialogsGated && !labPages) communityTarget?.let { s ->
        val dismiss = { communityTarget = null; communityResult = null }
        val communityDialogShape = RoundedCornerShape(28.dp)
        OutlinedAlertDialog(
            onDismissRequest = dismiss,
            // Drop the dialog surface a notch below the cards' surfaceContainer fill so the config
            // cards + their 1dp outline separate from the background the same way the game/container
            // cards do on the main screen (default surfaceContainerHigh washed the outline out).
            containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
            shape = communityDialogShape,
            // Outline the whole dialog box (AlertDialog has no border param) so it reads as a bordered
            // panel like the catalog browser, matched to the dialog's rounded shape.
            modifier = Modifier.border(1.dp, MaterialTheme.colorScheme.outline, communityDialogShape),
            title = { Text("Community configs") },
            text = {
                val result = communityResult
                val game = result?.match
                Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                // Phase 3 step 2 — local export/import for THIS shortcut. Share generates a config file
                // and opens the Share/Save sheet; Import picks a `.json` and applies it straight to `s`.
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp), modifier = Modifier.fillMaxWidth()) {
                    OutlinedButton(
                        onClick = { vm.exportShortcutConfig(s) { exportResult = it } },
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Filled.Share, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Share config")
                    }
                    OutlinedButton(
                        onClick = { launchConfigImport(s) },
                        modifier = Modifier.weight(1f),
                    ) {
                        Icon(Icons.Filled.FileUpload, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Import")
                    }
                }
                // Phase 3 (online sharing) — UPLOAD this shortcut's effective config to OUR community repo
                // (ns=bannerlator). Disabled + spinner while in flight; if the user already shared one for
                // this game, [replaceUploadPrompt] surfaces a replace-confirm before the upload proceeds.
                OutlinedButton(
                    onClick = {
                        uploadingConfig = true
                        uploadStarted = false
                        vm.uploadShortcutConfig(
                            s,
                            onExisting = { existing, proceed, cancel ->
                                replaceUploadPrompt = Triple(existing, proceed, cancel)
                            },
                            onStart = { uploadStarted = true },
                            onResult = { ok, msg ->
                                uploadingConfig = false
                                uploadStarted = false
                                replaceUploadPrompt = null
                                Toast.makeText(context, msg, Toast.LENGTH_LONG).show()
                            },
                        )
                    },
                    enabled = !uploadingConfig,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    if (uploadingConfig) {
                        CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(6.dp))
                        Text(if (uploadStarted) "Uploading…" else "Preparing…")
                    } else {
                        Icon(Icons.Filled.CloudUpload, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Upload to community")
                    }
                }
                // Manage the configs the user has shared (list / delete / edit description). Reinstall-
                // proof: the list hydrates from the durable manifest when SharedPreferences is empty.
                OutlinedButton(
                    onClick = openMyUploads,
                    modifier = Modifier.fillMaxWidth(),
                ) {
                    Icon(Icons.Filled.AccountCircle, null, modifier = Modifier.size(18.dp))
                    Spacer(Modifier.width(6.dp))
                    Text("My uploads")
                }
                Divider(color = DividerColor)
                OutlinedTextField(
                    value = communitySearch,
                    onValueChange = { q ->
                        communitySearch = q
                        if (q.trim().length >= 2) vm.searchCommunityGames(q) { communitySearchResults = it }
                        else communitySearchResults = emptyList()
                    },
                    label = { Text("Search all games") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
                if (communitySearch.trim().length >= 2) {
                    if (communitySearchResults.isEmpty()) {
                        Text("No games match \"$communitySearch\".", color = OnSurfaceVariant)
                    } else {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .heightIn(max = 360.dp)
                                .verticalScroll(rememberScrollState()),
                        ) {
                            communitySearchResults.forEach { cg ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clickable {
                                            // Manually correcting the game via search also sticks for
                                            // next time (issue #167), same as tapping a tie alternative.
                                            vm.rememberCommunityGame(s, cg)
                                            vm.selectCommunityGame(cg) { communityResult = it }
                                            communitySearch = ""
                                            communitySearchResults = emptyList()
                                        }
                                        .padding(vertical = 8.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(8.dp),
                                ) {
                                    Text(
                                        text = cg.name,
                                        style = MaterialTheme.typography.bodyMedium,
                                        color = OnSurface,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                        modifier = Modifier.weight(1f),
                                    )
                                    Text("${cg.configCount}", style = MaterialTheme.typography.labelSmall, color = OnSurfaceVariant)
                                    CommunityStoreBadge(isSteam = cg.isSteam)
                                }
                            }
                        }
                    }
                } else {
                when {
                    communityLoading -> Text("Matching \"${s.name}\"…", color = OnSurfaceVariant)
                    game == null -> Text("No auto-match for \"${s.name}\" — search above to pick one.", color = OnSurfaceVariant)
                    else -> {
                        Column(
                            modifier = Modifier
                                .fillMaxWidth()
                                .heightIn(max = 420.dp)
                                .verticalScroll(rememberScrollState()),
                            verticalArrangement = Arrangement.spacedBy(10.dp),
                        ) {
                            // Genuine tie (e.g. "Dragon Age" → Inquisition vs Veilguard): let the user
                            // pick the right game rather than silently trusting the top candidate. The
                            // choice is remembered per shortcut, so this only asks once. (issue #167)
                            val tieOptions = result?.alternatives.orEmpty()
                            if (tieOptions.size > 1) {
                                Text(
                                    text = "Which game is this?",
                                    style = MaterialTheme.typography.bodyMedium,
                                    color = OnSurface,
                                )
                                tieOptions.forEach { alt ->
                                    Row(
                                        modifier = Modifier
                                            .fillMaxWidth()
                                            .clickable {
                                                vm.rememberCommunityGame(s, alt)
                                                vm.selectCommunityGame(alt) { communityResult = it }
                                            }
                                            .padding(vertical = 8.dp),
                                        verticalAlignment = Alignment.CenterVertically,
                                        horizontalArrangement = Arrangement.spacedBy(8.dp),
                                    ) {
                                        Text(
                                            text = alt.name,
                                            style = MaterialTheme.typography.bodyMedium,
                                            color = OnSurface,
                                            maxLines = 1,
                                            overflow = TextOverflow.Ellipsis,
                                            modifier = Modifier.weight(1f),
                                        )
                                        CommunityStoreBadge(isSteam = alt.isSteam)
                                    }
                                }
                                Divider(color = DividerColor)
                            }
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                            ) {
                                Text(
                                    text = game.name,
                                    style = MaterialTheme.typography.bodyLarge,
                                    color = OnSurface,
                                    maxLines = 2,
                                    overflow = TextOverflow.Ellipsis,
                                    modifier = Modifier.weight(1f, fill = false),
                                )
                                CommunityStoreBadge(isSteam = game.isSteam)
                            }
                            Text(
                                text = CanonicalGame.countsLine(game, result?.userGpu),
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                            Text(
                                text = "Your device: ${deviceHeaderLabel(DeviceIdentity.deviceModel(), result?.userHardwareLabel)}",
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                            // "Matches my device" — filters the per-config list to configs whose
                            // device/soc match your hardware. Mirrors the catalog browser's chip; enabled
                            // only when we actually detected a SoC/GPU to compare against.
                            val uSoc = result?.userSoc
                            val uGpu = result?.userGpu
                            var matchesMine by rememberSaveable(game.identity) { mutableStateOf(false) }
                            FilterChip(
                                selected = matchesMine,
                                onClick = { matchesMine = !matchesMine },
                                label = { Text("Matches my device") },
                                enabled = uSoc != null || uGpu != null,
                            )
                            Divider(color = DividerColor)
                            // One card per uploaded config from the worker (already votes-desc). Offline /
                            // bucket miss → fall back to the per-device index rows so apply-by-device still
                            // works (no vote counts in that mode). Whole card taps → the chooser; the
                            // in-context shortcut `s` is carried so details can preview the diff.
                            // Also look under THIS shortcut's own folder (sanitized the SAME way the
                            // exporter keys uploads) so the user's OWN Bannerlator upload shows up even
                            // though it isn't in the canonical index yet.
                            val myFolder = s.name.replace(Regex("[^a-zA-Z0-9_\\-]"), "_")
                            val cfg = rememberGameConfigs(vm, game, extraBannerlatorFolders = listOf(myFolder))
                            when {
                                cfg.loading -> Text("Loading configs…", color = OnSurfaceVariant)
                                cfg.entries.isNotEmpty() -> {
                                    val shown = if (!matchesMine) cfg.entries
                                        else cfg.entries.filter {
                                            GameMatcher.hardwareMatchesUser(uSoc, uGpu, listOf(it.second.device, it.second.soc))
                                        }
                                    if (shown.isEmpty()) {
                                        Text("No uploaded configs match your device.", color = OnSurfaceVariant)
                                    } else {
                                        shown.forEach { (folder, e) ->
                                            val isMatch = (uSoc != null || uGpu != null) &&
                                                GameMatcher.hardwareMatchesUser(uSoc, uGpu, listOf(e.device, e.soc))
                                            CommunityConfigEntryCard(entry = e, isMatch = isMatch) {
                                                configAction = CommunityPick.File(
                                                    game,
                                                    CommunityConfigRef(game, folder, e.filename, e.sha.ifBlank { null }, ns = if (e.appSource == "bannerlator") "bannerlator" else ""),
                                                    e,
                                                ) to s
                                            }
                                        }
                                    }
                                }
                                result?.rankedDevices.isNullOrEmpty() -> Text("No device configs listed.", color = OnSurfaceVariant)
                                else -> {
                                    Text(
                                        "Showing device configs (vote counts unavailable offline).",
                                        style = MaterialTheme.typography.labelSmall,
                                        color = OnSurfaceVariant,
                                    )
                                    val hw = result?.userHardwareLabel?.lowercase()
                                    val devs = result?.rankedDevices.orEmpty().let { list ->
                                        if (!matchesMine) list
                                        else list.filter { GameMatcher.deviceMatchesUser(it, uSoc, uGpu) }
                                    }
                                    devs.forEach { d ->
                                        val isMatch = hw != null && (
                                            (d.soc.isNotBlank() && (hw.contains(d.soc.lowercase()) || d.soc.lowercase().contains(hw))) ||
                                            (d.gpu.isNotBlank() && (hw.contains(d.gpu.lowercase()) || d.gpu.lowercase().contains(hw)))
                                        )
                                        CommunityCard(onClick = { configAction = CommunityPick.Device(game, d) to s }) {
                                            Column(modifier = Modifier.weight(1f)) {
                                                Text(
                                                    text = d.model.ifBlank { "Unknown device" },
                                                    style = MaterialTheme.typography.bodyMedium,
                                                    color = if (isMatch) MaterialTheme.colorScheme.primary else OnSurface,
                                                    maxLines = 1,
                                                    overflow = TextOverflow.Ellipsis,
                                                )
                                                val sub = listOf(d.gpu, d.soc).filter { it.isNotBlank() }.joinToString(" · ")
                                                if (sub.isNotEmpty()) {
                                                    Text(
                                                        text = sub,
                                                        style = MaterialTheme.typography.bodySmall,
                                                        color = OnSurfaceVariant,
                                                        maxLines = 1,
                                                        overflow = TextOverflow.Ellipsis,
                                                    )
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
                }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = dismiss) { Text("Close") } },
        )

        // Replace-confirm for an already-shared config (surfaced by uploadShortcutConfig's onExisting).
        // Replace calls proceed() to resume the upload; Cancel calls cancel() so the parked coroutine
        // unwinds cleanly, then clears the busy state.
        replaceUploadPrompt?.let { (_, proceed, cancel) ->
            val dismissReplace = {
                replaceUploadPrompt = null
                uploadingConfig = false
                uploadStarted = false
                cancel()
            }
            OutlinedAlertDialog(
                onDismissRequest = dismissReplace,
                title = { Text("Replace your shared config?") },
                text = {
                    Text(
                        "You already shared a config for \"${s.name}\". Replace it?",
                        color = OnSurface,
                    )
                },
                confirmButton = {
                    TextButton(onClick = {
                        replaceUploadPrompt = null
                        proceed()
                    }) { Text("Replace") }
                },
                dismissButton = {
                    TextButton(onClick = dismissReplace) { Text("Cancel") }
                },
            )
        }
    }

    // Phase 3 (online sharing) — MY UPLOADS manager. A summary header + expandable list of the user's OWN
    // shared configs (reinstall-proof: hydrates from the durable manifest when SharedPreferences is empty).
    // Expanding a row (single-expand via expandedUploadSha) reveals its inline description editor +
    // Save / Delete. The expanded row's description is (re)loaded from the worker by this LaunchedEffect.
    LaunchedEffect(expandedUploadSha, showMyUploads) {
        val sha = expandedUploadSha
        val row = if (showMyUploads && sha != null) myUploads?.firstOrNull { it.record.sha == sha } else null
        if (row != null) {
            uploadDescLoading = true
            uploadDescText = ""
            vm.loadMyUploadDescription(row) { uploadDescText = it; uploadDescLoading = false }
        }
    }
    if (showMyUploads) {
        val myUploadsShape = RoundedCornerShape(28.dp)
        val closeMyUploads = { showMyUploads = false; expandedUploadSha = null }
        OutlinedAlertDialog(
            onDismissRequest = closeMyUploads,
            containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
            shape = myUploadsShape,
            modifier = Modifier.border(1.dp, MaterialTheme.colorScheme.outline, myUploadsShape),
            title = { Text("My uploads") },
            text = {
                when (val rows = myUploads) {
                    null -> Row(verticalAlignment = Alignment.CenterVertically) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(10.dp))
                        Text("Loading…", color = OnSurfaceVariant)
                    }
                    else -> if (rows.isEmpty()) {
                        Text("You haven't shared any configs yet.", color = OnSurfaceVariant)
                    } else {
                        Column(
                            modifier = Modifier.fillMaxWidth().heightIn(max = 460.dp).verticalScroll(rememberScrollState()),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            // Summary header — aggregate across every uploaded config.
                            Text(
                                "Shared ${rows.size} config${if (rows.size == 1) "" else "s"} · ↓ ${rows.sumOf { it.downloads }} · ★ ${rows.sumOf { it.votes }}",
                                style = MaterialTheme.typography.labelLarge,
                                color = Color(0xFFE0701C),
                            )
                            rows.forEach { row ->
                                val expanded = expandedUploadSha == row.record.sha
                                Card(
                                    modifier = Modifier.fillMaxWidth(),
                                    shape = RoundedCornerShape(10.dp),
                                    colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
                                    border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
                                ) {
                                    Column(modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp)) {
                                        // Collapsed header — tapping anywhere on it toggles expand.
                                        Row(
                                            modifier = Modifier.fillMaxWidth().clickable {
                                                expandedUploadSha = if (expanded) null else row.record.sha
                                            },
                                            verticalAlignment = Alignment.CenterVertically,
                                            horizontalArrangement = Arrangement.spacedBy(8.dp),
                                        ) {
                                            Column(modifier = Modifier.weight(1f)) {
                                                Text(
                                                    row.record.game,
                                                    style = MaterialTheme.typography.bodyMedium,
                                                    fontWeight = FontWeight.Bold,
                                                    color = OnSurface,
                                                    maxLines = 1,
                                                    overflow = TextOverflow.Ellipsis,
                                                )
                                                val dateStr = java.text.SimpleDateFormat("yyyy-MM-dd", java.util.Locale.US)
                                                    .format(java.util.Date(row.record.date))
                                                val sub = listOf(row.record.device, row.record.soc, dateStr)
                                                    .filter { it.isNotBlank() }.joinToString(" · ") +
                                                    if (!row.stillOnline) " · offline" else ""
                                                Text(sub, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                            }
                                            Text("★${row.votes}  ↓${row.downloads}", style = MaterialTheme.typography.labelMedium, color = OnSurfaceVariant)
                                            Icon(
                                                if (expanded) Icons.Filled.ExpandLess else Icons.Filled.ExpandMore,
                                                contentDescription = if (expanded) "Collapse" else "Expand",
                                            )
                                        }
                                        if (expanded) {
                                            Spacer(Modifier.height(8.dp))
                                            Text(
                                                if (row.stillOnline) "● Online" else "● Removed",
                                                style = MaterialTheme.typography.labelSmall,
                                                color = if (row.stillOnline) Color(0xFF3BA55D) else MaterialTheme.colorScheme.error,
                                            )
                                            Spacer(Modifier.height(6.dp))
                                            OutlinedTextField(
                                                value = uploadDescText,
                                                onValueChange = { if (it.length <= 500) uploadDescText = it },
                                                label = { Text(if (uploadDescLoading) "Loading description…" else "Description") },
                                                enabled = !uploadDescLoading,
                                                modifier = Modifier.fillMaxWidth(),
                                            )
                                            Text("${uploadDescText.length}/500", style = MaterialTheme.typography.labelSmall, color = OnSurfaceVariant)
                                            Spacer(Modifier.height(6.dp))
                                            Row(
                                                modifier = Modifier.fillMaxWidth(),
                                                horizontalArrangement = Arrangement.spacedBy(8.dp),
                                                verticalAlignment = Alignment.CenterVertically,
                                            ) {
                                                OutlinedButton(onClick = { deleteUploadRow = row }) {
                                                    Icon(Icons.Filled.Delete, null, modifier = Modifier.size(18.dp))
                                                    Spacer(Modifier.width(6.dp))
                                                    Text("Delete")
                                                }
                                                Spacer(Modifier.weight(1f))
                                                Button(
                                                    enabled = !uploadDescLoading,
                                                    onClick = {
                                                        val text = uploadDescText
                                                        vm.editMyUploadDescription(row, text) { ok ->
                                                            Toast.makeText(
                                                                context,
                                                                if (ok) "Description updated." else "Couldn't reach the server.",
                                                                Toast.LENGTH_SHORT,
                                                            ).show()
                                                        }
                                                    },
                                                ) { Text("Save") }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = closeMyUploads) { Text("Close") } },
        )
    }

    // Delete-confirm for one of the user's uploads.
    deleteUploadRow?.let { row ->
        OutlinedAlertDialog(
            onDismissRequest = { deleteUploadRow = null },
            title = { Text("Delete shared config?") },
            text = { Text("Delete your shared config for \"${row.record.game}\"?", color = OnSurface) },
            confirmButton = {
                TextButton(onClick = {
                    deleteUploadRow = null
                    vm.deleteMyUpload(row) { ok ->
                        if (ok) {
                            myUploads = myUploads?.filterNot { it.record.sha == row.record.sha }
                            Toast.makeText(context, "Deleted your shared config.", Toast.LENGTH_SHORT).show()
                        } else {
                            Toast.makeText(context, "Couldn't reach the server.", Toast.LENGTH_SHORT).show()
                        }
                    }
                }) { Text("Delete") }
            },
            dismissButton = { TextButton(onClick = { deleteUploadRow = null }) { Text("Cancel") } },
        )
    }

    // Catalog browser (Part A) — full-catalog entry from the header button.
    if (showCommunityBrowser && !communityDialogsGated && !labPages) {
        CommunityCatalogBrowser(
            vm = vm,
            onDismiss = { showCommunityBrowser = false },
            // No in-context shortcut from the browser (null) → chooser's "Apply to game…" runs the picker.
            onPick = { pick -> configAction = pick to null },
            // My account — the global entry point (Phase 2); the sheet hosts the "My uploads" button.
            onMyAccount = openMyAccount,
        )
    }

    // Phase 2 (optional accounts) — the My-account sheet. Its "My uploads" button dismisses this and opens
    // the existing My-uploads manager (the per-game dialog still opens My uploads directly, unchanged).
    if (showMyAccount && !labPages) {
        MyAccountDialog(
            vm = vm,
            onDismiss = { showMyAccount = false },
            onOpenMyUploads = {
                showMyAccount = false
                openMyUploads()
            },
            onLoggedIn = {
                // Phase 4 (cross-device recovery): if the My-uploads sheet is already open behind the
                // account dialog, reload it so the just-restored entries appear immediately.
                if (showMyUploads) vm.loadMyUploads { myUploads = it }
            },
        )
    }

    // Config-row chooser — "Apply to game… | View details" before any apply happens. Gated only on an
    // open install sheet (it IS one of the layers communityDialogsGated hides beneath itself).
    if (!installSheetOpen) configAction?.let { (pick, ctxShortcut) ->
        val subtitle = when (pick) {
            is CommunityPick.File -> "Config from ${pick.entry.device.ifBlank { pick.entry.soc.ifBlank { "that device" } }}."
            is CommunityPick.Device -> "Config from ${pick.device.model.ifBlank { "that device" }}."
        }
        OutlinedAlertDialog(
            onDismissRequest = { configAction = null },
            title = { Text(pick.game.name, maxLines = 2, overflow = TextOverflow.Ellipsis) },
            text = {
                Text(subtitle, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
            },
            confirmButton = {
                TextButton(onClick = {
                    configAction = null
                    startConfigApply(pick, ctxShortcut)
                }) { Text("Apply to game…") }
            },
            dismissButton = {
                TextButton(onClick = {
                    configAction = null
                    detailFor = pick to ctxShortcut
                }) { Text("View details") }
            },
        )
    }

    // Read-only Community Config detail page. Loads fetch+translate (+preview when a shortcut is in
    // context) via the VM, then renders provenance + "what it sets" + the pre-apply diff. Apply reuses
    // the same startConfigApply → applyResult → smart-install flow, so details never duplicates apply.
    if (!installSheetOpen) detailFor?.let { (pick, ctxShortcut) ->
        var detail by remember(pick, ctxShortcut) { mutableStateOf<CommunityConfigDetail?>(null) }
        var detailLoading by remember(pick, ctxShortcut) { mutableStateOf(true) }
        var detailFailed by remember(pick, ctxShortcut) { mutableStateOf(false) }
        LaunchedEffect(pick, ctxShortcut) {
            detailLoading = true
            detailFailed = false
            val onDetail: (CommunityConfigDetail?) -> Unit = { d ->
                detail = d
                detailLoading = false
                detailFailed = d == null
            }
            when (pick) {
                is CommunityPick.File -> vm.loadCommunityConfigDetail(pick.ref, ctxShortcut, onDetail)
                is CommunityPick.Device -> vm.loadCommunityConfigDetail(pick.game, pick.device, ctxShortcut, onDetail)
            }
        }
        // Provenance fallback device — the real device row for a device pick, or one synthesized from
        // the uploaded config's own device/soc so the detail page reads identically.
        val provDevice = when (pick) {
            is CommunityPick.File -> CanonicalDevice(pick.entry.device, "", pick.entry.soc)
            is CommunityPick.Device -> pick.device
        }
        CommunityConfigDetailDialog(
            game = pick.game,
            device = provDevice,
            detail = detail,
            loading = detailLoading,
            failed = detailFailed,
            vm = vm,
            onApply = {
                detailFor = null
                startConfigApply(pick, ctxShortcut)
            },
            onDismiss = { detailFor = null },
        )
    }

    // Apply-target picker — choose which of your shortcuts to apply a browser-selected config to.
    if (!communityDialogsGated) applyPicker?.let { pick ->
        val shortcutList = vm.currentShortcuts()
        val fromLabel = when (pick) {
            is CommunityPick.File -> pick.entry.device.ifBlank { pick.entry.soc.ifBlank { "a device" } }
            is CommunityPick.Device -> pick.device.model.ifBlank { "a device" }
        }
        OutlinedAlertDialog(
            onDismissRequest = { applyPicker = null },
            title = { Text("Apply to game…") },
            text = {
                if (shortcutList.isEmpty()) {
                    Text("You have no shortcuts yet.", color = OnSurfaceVariant)
                } else {
                    Column(
                        modifier = Modifier.fillMaxWidth().heightIn(max = 380.dp).verticalScroll(rememberScrollState()),
                    ) {
                        Text(
                            "Config from $fromLabel for \"${pick.game.name}\".",
                            style = MaterialTheme.typography.bodySmall,
                            color = OnSurfaceVariant,
                            modifier = Modifier.padding(bottom = 6.dp),
                        )
                        shortcutList.forEach { sc ->
                            Text(
                                text = sc.name,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .clickable { chooseApplyTarget(sc, pick) }
                                    .padding(vertical = 12.dp),
                                color = OnSurface,
                            )
                        }
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { applyPicker = null }) { Text("Cancel") } },
        )
    }

    // Mismatch confirmation — target shortcut's game doesn't match the config's game.
    applyMismatch?.let { (sc, pick) ->
        OutlinedAlertDialog(
            onDismissRequest = { applyMismatch = null },
            title = { Text("Different game") },
            text = { Text("This config is for \"${pick.game.name}\" — apply to \"${sc.name}\" anyway?") },
            confirmButton = {
                TextButton(onClick = {
                    applyMismatch = null
                    runCommunityApply(sc, pick)
                }) { Text("Apply anyway") }
            },
            dismissButton = { TextButton(onClick = { applyMismatch = null }) { Text("Cancel") } },
        )
    }

    // Phase 3 step 2 — EXPORT hand-off. After a config artifact is generated, offer the two local
    // sinks: Share (ACTION_SEND via the app FileProvider) or Save to the public Downloads folder.
    exportResult?.let { res ->
        OutlinedAlertDialog(
            onDismissRequest = { exportResult = null },
            title = { Text("Share this game's config") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                    Text("A config file for \"${res.game}\" is ready.", color = OnSurface)
                    Text(res.fileName, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                }
            },
            confirmButton = {
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    TextButton(onClick = { saveExportToDownloads(res) }) {
                        Icon(Icons.Filled.Download, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Save to Downloads")
                    }
                    TextButton(onClick = { shareExport(res) }) {
                        Icon(Icons.Filled.Share, null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Share")
                    }
                }
            },
            dismissButton = { TextButton(onClick = { exportResult = null }) { Text("Cancel") } },
        )
    }

    // Phase 3 step 2 — IMPORT target picker. Reached only from the catalog browser (no in-context
    // shortcut): mirrors the apply-target picker — pick which shortcut the imported file applies to.
    importedConfigUri?.let { uri ->
        val shortcutList = vm.currentShortcuts()
        OutlinedAlertDialog(
            onDismissRequest = { importedConfigUri = null },
            title = { Text("Apply imported config to…") },
            text = {
                if (shortcutList.isEmpty()) {
                    Text("You have no shortcuts yet.", color = OnSurfaceVariant)
                } else {
                    Column(
                        modifier = Modifier.fillMaxWidth().heightIn(max = 380.dp).verticalScroll(rememberScrollState()),
                    ) {
                        shortcutList.forEach { sc ->
                            Text(
                                text = sc.name,
                                modifier = Modifier
                                    .fillMaxWidth()
                                    .clickable {
                                        importedConfigUri = null
                                        runImport(sc, uri)
                                    }
                                    .padding(vertical = 12.dp),
                                color = OnSurface,
                            )
                        }
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = { importedConfigUri = null }) { Text("Cancel") } },
        )
    }

    // Applying spinner (blocking) while the config is fetched + merged.
    if (applyBusy) {
        OutlinedAlertDialog(
            onDismissRequest = {},
            title = { Text("Applying config") },
            text = {
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                    CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                    Text("Fetching and merging…", color = OnSurfaceVariant)
                }
            },
            confirmButton = {},
        )
    }

    // Result summary — what changed + install / Proton advisories. Hidden while a component-install
    // sheet is open (a ModalBottomSheet renders behind an AlertDialog's window); it reappears — with
    // any new checkmark — once the sheet closes, since applyResult / resolvedMissing persist.
    if (!communityDialogsGated) applyResult?.let { res ->
        // Downloadable catalog for the inline installer — one fetch per result, per missing type.
        // null value = still loading (row shows a spinner instead of a button).
        val installCm = remember(res) { ContentsManager(context) }
        var remoteByType by remember(res) {
            mutableStateOf<Map<ContentProfile.ContentType, List<ContentProfile>>?>(null)
        }
        LaunchedEffect(res) {
            if (res.missingComponents.isEmpty()) { remoteByType = emptyMap(); return@LaunchedEffect }
            val types = res.missingComponents.map { it.type }.toSet()
            remoteByType = withContext(Dispatchers.IO) {
                val json = Downloader.downloadString(ContentsManager.REMOTE_PROFILES)
                if (json != null) installCm.setRemoteProfiles(json) else installCm.syncContents()
                types.associateWith { t ->
                    (installCm.getProfiles(t) ?: emptyList()).filter { it.remoteUrl != null }
                }
            }
        }
        OutlinedAlertDialog(
            onDismissRequest = { applyResult = null },
            title = { Text(if (res.ok) "Config applied" else "Couldn't apply") },
            text = {
                Column(
                    modifier = Modifier.fillMaxWidth().heightIn(max = 420.dp).verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(res.message, color = OnSurface)
                    if (res.changed.isNotEmpty()) {
                        Divider(color = DividerColor)
                        Text("Changed", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                        res.changed.forEach { Text("• $it", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
                    }
                    // Missing components — smart inline installer: exact-match confirm, or a shortlist of
                    // the closest catalog versions, with "Browse all versions" as the full-menu fallback.
                    if (res.missingComponents.isNotEmpty()) {
                        Divider(color = DividerColor)
                        Text("Needs a component", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                        res.missingComponents.forEach { mc ->
                            SmartComponentInstallRow(
                                mc = mc,
                                done = mc.label in resolvedMissing,
                                candidates = remoteByType?.get(mc.type) ?: emptyList(),
                                catalogLoading = remoteByType == null,
                                cm = installCm,
                                onBrowseAll = { installSheetFor = mc },
                                onProfileInstalled = { applyAfterInstall(mc) },
                            )
                        }
                    }
                    // Missing GPU driver(s) — smart inline installer over all 5 adrenotools repos:
                    // every exact-version repo-variant as its own quick-install, then closest others,
                    // then the full driver browser. Adreno-only (the apply engine gates emission).
                    if (res.missingDrivers.isNotEmpty()) {
                        Divider(color = DividerColor)
                        Text("Needs a GPU driver", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                        res.missingDrivers.forEach { md ->
                            SmartDriverInstallRow(
                                md = md,
                                vm = vm,
                                done = ("driver:" + md.wanted) in resolvedMissing,
                                onBrowseAll = { driverSheetFor = md },
                                onApplied = { driverId ->
                                    val target = applyTarget
                                    if (target != null) {
                                        scope.launch {
                                            val ok = withContext(Dispatchers.IO) {
                                                CommunityConfigApply.applyResolvedDriver(target, driverId)
                                            }
                                            if (ok) {
                                                if (("driver:" + md.wanted) !in resolvedMissing) {
                                                    resolvedMissing.add("driver:" + md.wanted)
                                                }
                                                vm.refresh()
                                                Toast.makeText(context, "Driver installed and applied to \"${target.name}\".", Toast.LENGTH_SHORT).show()
                                            } else {
                                                Toast.makeText(context, "Installed, but couldn't apply the driver.", Toast.LENGTH_LONG).show()
                                            }
                                        }
                                    }
                                },
                            )
                        }
                    }
                    if (res.advisories.isNotEmpty()) {
                        Divider(color = DividerColor)
                        Text("Heads up", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                        res.advisories.forEach { Text("• $it", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
                    }
                }
            },
            confirmButton = { TextButton(onClick = { applyResult = null }) { Text("Done") } },
        )
    }

    // Install a config's missing component via the app's normal single-type download sheet. When a
    // build gets installed we re-resolve it against what's now on disk and, if it resolves, surgically
    // write the version sub-field back to the target shortcut (same merge the apply engine uses).
    installSheetFor?.let { mc ->
        ContentDownloadSheet(
            contentType = mc.type,
            onDismiss = { installSheetFor = null },
            onContentChanged = { applyAfterInstall(mc) },
        )
    }

    // "Browse all drivers" fallback — the full adrenotools driver browser (5 source chips). When a
    // driver installs, surgically write its id back to the target shortcut and mark the row done.
    driverSheetFor?.let { md ->
        AdrenoDriverDownloadSheet(
            onDismiss = { driverSheetFor = null },
            onDriverInstalled = { driverId ->
                driverSheetFor = null
                val target = applyTarget
                if (target != null) {
                    scope.launch {
                        val ok = withContext(Dispatchers.IO) {
                            CommunityConfigApply.applyResolvedDriver(target, driverId)
                        }
                        if (ok) {
                            if (("driver:" + md.wanted) !in resolvedMissing) {
                                resolvedMissing.add("driver:" + md.wanted)
                            }
                            vm.refresh()
                            Toast.makeText(context, "Driver applied to \"${target.name}\".", Toast.LENGTH_SHORT).show()
                        }
                    }
                }
            },
        )
    }

    // Compose shortcut settings dialog
    // Inside the Deck shell a game's Settings opens the Deck editor instead (DeckSettingsBus is only set there).
    val deckSettings = com.winlator.star.ui.deck.settings.DeckSettingsBus.openGame
    if (deckSettings != null) settingsShortcut?.let { s ->
        LaunchedEffect(s) {
            settingsShortcut = null
            deckSettings(s.file.path)
        }
    } else settingsShortcut?.let { s ->
        ShortcutSettingsDialogScreen(
            shortcut = s,
            onDismiss = { settingsShortcut = null; vm.refresh() },
            // "Move to Drive C" (Storage row, General tab): close the editor and hand this game to
            // the shared coordinator. Same destination as the ⋮ "Copy to Drive C…" item.
            onMoveToDriveC = { settingsShortcut = null; copyToDriveCTarget = s },
            // "Change executable…" (Executable row): close the editor and hand off to the coordinator.
            onChangeExe = { settingsShortcut = null; changeExeTarget = s },
            // Container row: the editor has stored its edits (a rename re-points s.file), so re-read the entry.
            onChangeContainer = { settingsShortcut = null; moveTarget = Shortcut(s.container, s.file) },
        )
    }

    // Game Details editor (Edit Game): name + Steam link/search + genres/description/year/metacritic.
    if (!labPages) gameDetailsShortcut?.let { s ->
        GameDetailsSheet(
            shortcut = s,
            onDismiss = { gameDetailsShortcut = null },
            onSaved = { vm.refresh() },
        )
    }
}

/**
 * Shares an exported config: written to cacheDir/community_configs/export/<file> off the main thread, then handed to
 * the system share sheet through the app's FileProvider (${applicationId}.tileprovider, as the save share and the
 * updater use). Shared by Classic's export sheet and Lab's.
 */
internal fun shareCommunityExport(context: Context, scope: CoroutineScope, res: ShortcutExporter.ExportResult) {
    scope.launch(Dispatchers.IO) {
        val dir = File(context.cacheDir, "community_configs/export").apply { mkdirs() }
        val file = File(dir, res.fileName)
        file.writeText(res.json)
        withContext(Dispatchers.Main) {
            try {
                val authority = context.packageName + ".tileprovider"
                val uri = FileProvider.getUriForFile(context, authority, file)
                val send = Intent(Intent.ACTION_SEND).apply {
                    type = "application/json"
                    putExtra(Intent.EXTRA_STREAM, uri)
                    putExtra(Intent.EXTRA_SUBJECT, res.game)
                    putExtra(Intent.EXTRA_TEXT, "Bannerlator config for ${res.game}")
                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
                }
                context.startActivity(Intent.createChooser(send, "Share config"))
            } catch (e: Exception) {
                Toast.makeText(context, "Couldn't share the config.", Toast.LENGTH_SHORT).show()
            }
        }
    }
}

/** Saves an exported config to the public Download/bannerlator/game-configs/ folder and says where. Shared by Classic and Lab. */
internal fun saveCommunityExportToDownloads(context: Context, scope: CoroutineScope, res: ShortcutExporter.ExportResult) {
    scope.launch(Dispatchers.IO) {
        val ok = try {
            val downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
            // Exported configs live under Download/bannerlator/game-configs/ (created if absent).
            val exportDir = File(downloads, "bannerlator/game-configs")
            if (!exportDir.exists()) exportDir.mkdirs()
            val out = File(exportDir, res.fileName)
            out.writeText(res.json)
            out.setReadable(true, false)
            MediaScannerConnection.scanFile(context, arrayOf(out.absolutePath), null, null)
            out.absolutePath
        } catch (e: Exception) {
            null
        }
        withContext(Dispatchers.Main) {
            if (ok != null) Toast.makeText(context, "Saved to $ok", Toast.LENGTH_LONG).show()
            else Toast.makeText(context, "Couldn't save the config.", Toast.LENGTH_SHORT).show()
        }
    }
}

/**
 * After a config's missing component was installed: writes the build now on disk to [target]. Tries the exact wanted
 * version first. If the user installed a CLOSEST build instead (e.g. a date-stamped FEX like "Fex-20260103" that has no
 * exact catalog match), the wanted string never re-resolves — so it falls back to the NEWEST installed build of this
 * type, i.e. the one that was just installed, and applies that. BLOCKING. Shared by Classic and Lab.
 */
internal fun applyCommunityComponentAfterInstall(context: Context, target: Shortcut, mc: CommunityConfigApply.MissingComponent): Boolean {
    val installed = com.winlator.star.communityconfigs.InstalledComponents.read(context)
    if (CommunityConfigApply.applyResolvedComponent(target, mc, installed)) return true
    val newest = CommunityConfigApply.installedTypeKey(mc.type)?.let { installed.newestToken(it) }
    return newest != null && CommunityConfigApply.applyResolvedComponent(target, mc.copy(wanted = newest), installed)
}

// Small "BANNERLATOR" source pill for configs shared through our own repo (app_source=bannerlator), so
// users can tell them apart from BannerHub-sourced configs. Subtle orange fill, same pill shape as
// [CommunityStoreBadge].
@Composable
private fun BannerlatorSourceBadge() {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFFE0701C))
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = "BANNERLATOR",
            style = MaterialTheme.typography.labelSmall,
            color = Color.White,
        )
    }
}

// Small Steam / Title provenance badge for the community-config sheet header.
@Composable
internal fun CommunityStoreBadge(isSteam: Boolean) {
    val bg = if (isSteam) MaterialTheme.colorScheme.primary else SurfaceVariantColor
    val fg = if (isSteam) MaterialTheme.colorScheme.onPrimary else OnSurfaceVariant
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(4.dp))
            .background(bg)
            .padding(horizontal = 6.dp, vertical = 2.dp),
    ) {
        Text(
            text = if (isSteam) "STEAM" else "TITLE",
            style = MaterialTheme.typography.labelSmall,
            color = fg,
        )
    }
}

// Map a worker account error code to a human message. Reset reads "invalid" as a bad recovery key; every
// other flow reads it as bad credentials; unknown / "network" collapses to a connection message.
internal fun accountErrorMessage(code: String, isReset: Boolean): String = when (code) {
    "invalid_username" -> "Usernames are 3–20 characters: letters, numbers, _ or -."
    "username_reserved" -> "That username is reserved — pick another."
    "weak_password" -> "Password must be at least 6 characters."
    "username_taken" -> "That username is taken."
    "rate_limited" -> "Too many attempts — please wait a bit and try again."
    "invalid" -> if (isReset) "That recovery key isn't right for this username." else "Wrong username or password."
    else -> "Couldn't reach the server. Check your connection and try again."
}

/** Phase 3 (optional accounts) — the worker's typed avatar-upload rejections, in plain language. */
internal fun avatarErrorMessage(code: String): String = when (code) {
    "bad_type" -> "That image type isn't supported — pick a JPEG, PNG, or WebP."
    "bad_size" -> "That image is too large — pick a smaller one."
    "bad_image" -> "That file isn't a valid image."
    "not_signed_in" -> "Sign in first to set a profile picture."
    else -> "Couldn't reach the server. Check your connection and try again."
}

/**
 * Phase 3 (optional accounts) — decode [uri] downscaled (longest side ~512px via [ImageUtils]) and
 * re-encode to a JPEG ByteArray that fits the worker's 512KB cap, dropping quality until it does. Runs
 * off the main thread (bitmap work + IO); returns null on any read/decode failure so the caller degrades
 * to a toast rather than crashing.
 */
internal fun compressAvatar(context: Context, uri: Uri): ByteArray? {
    return try {
        val bitmap = com.winlator.star.core.ImageUtils.getBitmapFromUri(context, uri, 512) ?: return null
        val maxBytes = 512 * 1024
        var quality = 85
        var bytes: ByteArray
        do {
            val out = java.io.ByteArrayOutputStream()
            bitmap.compress(Bitmap.CompressFormat.JPEG, quality, out)
            bytes = out.toByteArray()
            quality -= 10
        } while (bytes.size > maxBytes && quality >= 35)
        if (bytes.size > maxBytes) null else bytes
    } catch (e: Exception) {
        null
    }
}

// Phase 2 (optional accounts) — the "My account" sheet. Accounts are OPTIONAL: they only let a user
// recover / attribute the community configs they share. Styled like the other community dialogs (outlined
// box, orange accent). Three states:
//  - LOGGED OUT: a Create / Login tab pair, plus a "Forgot password?" reset (username + recovery key +
//    new password). Passwords go only to the worker over HTTPS — never logged, never stored locally.
//  - AFTER CREATE: the one-time recovery key with a Copy button + an "I've saved it" confirm.
//  - LOGGED IN: the avatar (tap or "Change picture" → system image picker → ≤512KB JPEG → upload) + the
//    username, "Show my recovery key", "My uploads", and "Log out".
@Composable
internal fun MyAccountDialog(
    vm: ShortcutsViewModel,
    onDismiss: () -> Unit,
    onOpenMyUploads: () -> Unit,
    onLoggedIn: () -> Unit,
) {
    val context = LocalContext.current
    val clipboard = LocalClipboardManager.current
    val shape = RoundedCornerShape(28.dp)
    val orange = Color(0xFFE0701C)

    // Local mirror of the (non-Compose) AccountManager state; re-read after every action that changes it.
    var account by remember { mutableStateOf(AccountManager.current(context)) }
    // Non-null right after a successful create → show the one-time recovery key before anything else.
    var justCreated by remember { mutableStateOf<AccountManager.CreateData?>(null) }

    // Shared form state (logged-out). Passwords live ONLY in this transient field state, never persisted.
    var tab by remember { mutableStateOf(0) } // 0 = Create, 1 = Login
    var showReset by remember { mutableStateOf(false) }
    var username by remember { mutableStateOf("") }
    var password by remember { mutableStateOf("") }
    var recoveryKeyInput by remember { mutableStateOf("") }
    var newPassword by remember { mutableStateOf("") }
    var busy by remember { mutableStateOf(false) }
    var error by remember { mutableStateOf<String?>(null) }
    // Logged-in: reveal the saved recovery key on demand.
    var revealRecovery by remember { mutableStateOf(false) }

    // Phase 3 (optional accounts) — AVATAR. avatarBusy gates the upload spinner. The cache-bust now lives in
    // AccountManager's avatar_version (Phase 4): uploadAvatar bumps it, so account.displayAvatarUrl below
    // changes and every avatar surface (this dialog + the ☰ + the drawer + the browser 👤) refetches in
    // lockstep. The picker compresses to ≤512KB JPEG off-main, then uploads via AccountManager.
    val scope = rememberCoroutineScope()
    var avatarBusy by remember { mutableStateOf(false) }
    val avatarPicker = rememberLauncherForActivityResult(ActivityResultContracts.GetContent()) { uri ->
        if (uri == null) return@rememberLauncherForActivityResult
        avatarBusy = true
        scope.launch {
            val bytes = withContext(Dispatchers.IO) { compressAvatar(context, uri) }
            if (bytes == null) {
                avatarBusy = false
                Toast.makeText(context, "Couldn't read that image.", Toast.LENGTH_SHORT).show()
                return@launch
            }
            val result = withContext(Dispatchers.IO) {
                AccountManager.uploadAvatar(context, bytes, "image/jpeg")
            }
            avatarBusy = false
            when (result) {
                is AccountManager.AccountResult.Success -> {
                    // uploadAvatar already bumped avatar_version → re-reading the account yields a fresh
                    // displayAvatarUrl, and refresh() propagates it to the ☰ / drawer / browser 👤 too.
                    account = AccountManager.current(context)
                    AccountUiBus.refresh(context)
                    Toast.makeText(context, "Profile picture updated.", Toast.LENGTH_SHORT).show()
                }
                is AccountManager.AccountResult.Error ->
                    Toast.makeText(context, avatarErrorMessage(result.code), Toast.LENGTH_LONG).show()
            }
        }
    }

    @Composable
    fun ErrorText() {
        error?.let {
            Text(it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.error)
        }
    }

    OutlinedAlertDialog(
        onDismissRequest = { if (!busy) onDismiss() },
        containerColor = MaterialTheme.colorScheme.surfaceContainerLow,
        shape = shape,
        modifier = Modifier.border(1.dp, MaterialTheme.colorScheme.outline, shape),
        title = {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                Icon(Icons.Filled.AccountCircle, contentDescription = null, tint = orange)
                Text("My account")
            }
        },
        text = {
            Column(
                modifier = Modifier.fillMaxWidth().heightIn(max = 520.dp).verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) {
                when {
                    // --- AFTER CREATE: one-time recovery key ---------------------------------------
                    justCreated != null -> {
                        val data = justCreated!!
                        Text(
                            "Account \"${data.username}\" created.",
                            style = MaterialTheme.typography.bodyMedium,
                            color = OnSurface,
                        )
                        Text("Your recovery key", style = MaterialTheme.typography.labelLarge, color = orange)
                        Surface(
                            color = MaterialTheme.colorScheme.surfaceContainer,
                            shape = RoundedCornerShape(10.dp),
                            border = BorderStroke(1.dp, orange),
                            modifier = Modifier.fillMaxWidth(),
                        ) {
                            Text(
                                data.recoveryKey,
                                style = MaterialTheme.typography.titleMedium,
                                color = OnSurface,
                                modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
                            )
                        }
                        Text(
                            "⚠️ Save this — it's the only way to reset your password if you forget it.",
                            style = MaterialTheme.typography.bodySmall,
                            color = OnSurfaceVariant,
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            OutlinedButton(onClick = {
                                clipboard.setText(AnnotatedString(data.recoveryKey))
                                Toast.makeText(context, "Recovery key copied.", Toast.LENGTH_SHORT).show()
                            }) {
                                Icon(Icons.Filled.ContentCopy, null, modifier = Modifier.size(18.dp))
                                Spacer(Modifier.width(6.dp))
                                Text("Copy")
                            }
                            Spacer(Modifier.weight(1f))
                            Button(onClick = {
                                justCreated = null
                                account = AccountManager.current(context)
                                AccountUiBus.refresh(context)
                            }) { Text("I've saved it") }
                        }
                    }

                    // --- LOGGED IN: profile + actions ---------------------------------------------
                    account != null -> {
                        val acc = account!!
                        // Versioned URL from AccountManager (Phase 4) — bumped on every picture change.
                        val displayAvatarUrl = acc.displayAvatarUrl
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                            Box(contentAlignment = Alignment.Center) {
                                AccountAvatar(
                                    avatarUrl = displayAvatarUrl,
                                    size = 48.dp,
                                    fallbackTint = orange,
                                    modifier = Modifier.clickable(enabled = !avatarBusy) {
                                        avatarPicker.launch("image/*")
                                    },
                                )
                                if (avatarBusy) {
                                    CircularProgressIndicator(Modifier.size(26.dp), strokeWidth = 2.dp)
                                }
                            }
                            Column(modifier = Modifier.weight(1f)) {
                                Text(
                                    acc.username,
                                    style = MaterialTheme.typography.titleMedium,
                                    color = OnSurface,
                                    maxLines = 1,
                                    overflow = TextOverflow.Ellipsis,
                                )
                                TextButton(
                                    onClick = { avatarPicker.launch("image/*") },
                                    enabled = !avatarBusy,
                                    contentPadding = PaddingValues(vertical = 2.dp),
                                ) { Text("Change picture", style = MaterialTheme.typography.labelMedium) }
                            }
                        }
                        Divider(color = DividerColor)
                        OutlinedButton(
                            onClick = { revealRecovery = !revealRecovery },
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text(if (revealRecovery) "Hide my recovery key" else "Show my recovery key") }
                        if (revealRecovery) {
                            val key = AccountManager.recoveryKey(context)
                            if (key != null) {
                                Surface(
                                    color = MaterialTheme.colorScheme.surfaceContainer,
                                    shape = RoundedCornerShape(10.dp),
                                    border = BorderStroke(1.dp, orange),
                                    modifier = Modifier.fillMaxWidth(),
                                ) {
                                    Row(
                                        modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp).fillMaxWidth(),
                                        verticalAlignment = Alignment.CenterVertically,
                                    ) {
                                        Text(key, style = MaterialTheme.typography.titleMedium, color = OnSurface, modifier = Modifier.weight(1f))
                                        IconButton(onClick = {
                                            clipboard.setText(AnnotatedString(key))
                                            Toast.makeText(context, "Recovery key copied.", Toast.LENGTH_SHORT).show()
                                        }) { Icon(Icons.Filled.ContentCopy, contentDescription = "Copy recovery key", modifier = Modifier.size(18.dp)) }
                                    }
                                }
                            } else {
                                Text(
                                    "No recovery key is saved on this device.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = OnSurfaceVariant,
                                )
                            }
                        }
                        OutlinedButton(onClick = onOpenMyUploads, modifier = Modifier.fillMaxWidth()) {
                            Icon(Icons.Filled.CloudUpload, null, modifier = Modifier.size(18.dp))
                            Spacer(Modifier.width(6.dp))
                            Text("My uploads")
                        }
                        OutlinedButton(
                            onClick = {
                                AccountManager.logout(context)
                                account = null
                                revealRecovery = false
                                username = ""; password = ""; error = null
                                AccountUiBus.refresh(context)
                            },
                            modifier = Modifier.fillMaxWidth(),
                        ) { Text("Log out") }
                    }

                    // --- LOGGED OUT: reset flow ---------------------------------------------------
                    showReset -> {
                        Text("Reset password", style = MaterialTheme.typography.labelLarge, color = orange)
                        Text(
                            "Enter your username, your recovery key, and a new password.",
                            style = MaterialTheme.typography.bodySmall,
                            color = OnSurfaceVariant,
                        )
                        OutlinedTextField(
                            value = username,
                            onValueChange = { username = it; error = null },
                            label = { Text("Username") },
                            singleLine = true,
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        OutlinedTextField(
                            value = recoveryKeyInput,
                            onValueChange = { recoveryKeyInput = it; error = null },
                            label = { Text("Recovery key") },
                            singleLine = true,
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        OutlinedTextField(
                            value = newPassword,
                            onValueChange = { newPassword = it; error = null },
                            label = { Text("New password") },
                            singleLine = true,
                            visualTransformation = PasswordVisualTransformation(),
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        ErrorText()
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            TextButton(onClick = { showReset = false; error = null }, enabled = !busy) { Text("Back") }
                            Spacer(Modifier.weight(1f))
                            Button(
                                enabled = !busy && username.isNotBlank() && recoveryKeyInput.isNotBlank() && newPassword.isNotBlank(),
                                onClick = {
                                    busy = true; error = null
                                    vm.resetAccountPassword(username.trim(), recoveryKeyInput.trim(), newPassword) { result ->
                                        busy = false
                                        when (result) {
                                            is AccountManager.AccountResult.Success -> {
                                                account = AccountManager.current(context)
                                                AccountUiBus.refresh(context)
                                                showReset = false
                                                password = ""; newPassword = ""; recoveryKeyInput = ""
                                                Toast.makeText(context, "Password reset — you're signed in.", Toast.LENGTH_SHORT).show()
                                            }
                                            is AccountManager.AccountResult.Error ->
                                                error = accountErrorMessage(result.code, isReset = true)
                                        }
                                    }
                                },
                            ) { if (busy) CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp) else Text("Reset") }
                        }
                    }

                    // --- LOGGED OUT: create / login tabs ------------------------------------------
                    else -> {
                        TabRow(selectedTabIndex = tab, containerColor = Color.Transparent, contentColor = orange) {
                            Tab(selected = tab == 0, onClick = { tab = 0; error = null }, text = { Text("Create") })
                            Tab(selected = tab == 1, onClick = { tab = 1; error = null }, text = { Text("Log in") })
                        }
                        OutlinedTextField(
                            value = username,
                            onValueChange = { username = it; error = null },
                            label = { Text("Username") },
                            singleLine = true,
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        OutlinedTextField(
                            value = password,
                            onValueChange = { password = it; error = null },
                            label = { Text("Password") },
                            singleLine = true,
                            visualTransformation = PasswordVisualTransformation(),
                            enabled = !busy,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        if (tab == 0) {
                            Text(
                                "This is just to recover your shared configs — use a throwaway password, not one you use elsewhere.",
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                        }
                        ErrorText()
                        Button(
                            enabled = !busy && username.isNotBlank() && password.isNotBlank(),
                            modifier = Modifier.fillMaxWidth(),
                            onClick = {
                                busy = true; error = null
                                if (tab == 0) {
                                    vm.createAccount(username.trim(), password) { result ->
                                        busy = false
                                        when (result) {
                                            is AccountManager.AccountResult.Success -> {
                                                justCreated = result.data
                                                password = ""
                                            }
                                            is AccountManager.AccountResult.Error ->
                                                error = accountErrorMessage(result.code, isReset = false)
                                        }
                                    }
                                } else {
                                    vm.loginAccount(username.trim(), password) { result ->
                                        busy = false
                                        when (result) {
                                            is AccountManager.AccountResult.Success -> {
                                                account = AccountManager.current(context)
                                                AccountUiBus.refresh(context)
                                                password = ""
                                                // Phase 4: the login already folded the account's uploads into
                                                // the local store — refresh My uploads if that sheet is open.
                                                onLoggedIn()
                                                Toast.makeText(context, "Signed in.", Toast.LENGTH_SHORT).show()
                                            }
                                            is AccountManager.AccountResult.Error ->
                                                error = accountErrorMessage(result.code, isReset = false)
                                        }
                                    }
                                }
                            },
                        ) {
                            if (busy) CircularProgressIndicator(Modifier.size(18.dp), strokeWidth = 2.dp)
                            else Text(if (tab == 0) "Create account" else "Log in")
                        }
                        TextButton(
                            onClick = { showReset = true; error = null },
                            enabled = !busy,
                            modifier = Modifier.align(Alignment.End),
                        ) { Text("Forgot password? Reset with recovery key") }
                    }
                }
            }
        },
        confirmButton = {},
        dismissButton = { TextButton(onClick = { if (!busy) onDismiss() }) { Text("Close") } },
    )
}

// One missing-component row on the "Config applied" screen — the SMART inline installer. Resolves the
// config's wanted version against the downloadable catalog and offers the shortest path:
//  - exact match  → "Install" → a small confirm → inline download+install → auto-apply → checkmark.
//  - no exact      → "Install" reveals the ~3 closest versions (press = install, no confirm) plus a
//                    "Browse all versions…" link that opens the full single-type download sheet.
// Download + install reuse the same downloadToCache / installContent path as the sheet; the actual
// version write-back (auto-apply) happens in the parent via [onProfileInstalled].
@Composable
private fun SmartComponentInstallRow(
    mc: CommunityConfigApply.MissingComponent,
    done: Boolean,
    candidates: List<ContentProfile>,
    catalogLoading: Boolean,
    cm: ContentsManager,
    onBrowseAll: () -> Unit,
    onProfileInstalled: () -> Unit,
) {
    val context = LocalContext.current
    val activity = context.findActivity()
    val scope = rememberCoroutineScope()
    val installedBlue = Color(0xFF4FC3F7) // intentional: matches the sheet's installed/in-use status blue

    val shortlist = remember(candidates, mc.wanted) {
        CommunityConfigApply.rankVersions(mc.wanted, candidates)
    }

    var expanded by remember { mutableStateOf(false) }                       // shortlist revealed (no-exact case)
    var confirmProfile by remember { mutableStateOf<ContentProfile?>(null) } // exact-match confirm
    var busy by remember { mutableStateOf(false) }
    var installing by remember { mutableStateOf(false) }                     // false = downloading phase
    var progress by remember { mutableStateOf(0f) }

    fun install(profile: ContentProfile) {
        confirmProfile = null
        expanded = false
        busy = true
        installing = false
        progress = 0f
        scope.launch {
            val uri = withContext(Dispatchers.IO) {
                downloadToCache(context, profile) { frac -> activity?.runOnUiThread { progress = frac } }
            }
            if (uri == null) {
                busy = false
                Toast.makeText(context, "Download failed.", Toast.LENGTH_SHORT).show()
                return@launch
            }
            installing = true
            progress = 0f
            // installContent already marshals onProgress / onDone back to the UI thread.
            installContent(context, cm, uri, onProgress = { f, _ -> progress = maxOf(progress, f) }) { ok ->
                busy = false
                if (ok) onProfileInstalled()
                else Toast.makeText(context, "Install failed.", Toast.LENGTH_SHORT).show()
            }
        }
    }

    Column(modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                "• ${mc.label}",
                style = MaterialTheme.typography.bodySmall,
                color = OnSurfaceVariant,
                modifier = Modifier.weight(1f),
            )
            when {
                done -> Icon(
                    Icons.Filled.CheckCircle, contentDescription = "Installed",
                    tint = installedBlue, modifier = Modifier.size(20.dp),
                )
                busy || catalogLoading -> CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                else -> {
                    val exact = shortlist.exact
                    TextButton(onClick = {
                        when {
                            exact != null -> confirmProfile = exact
                            shortlist.closest.isEmpty() -> onBrowseAll()
                            else -> expanded = !expanded
                        }
                    }) { Text("Install", color = MaterialTheme.colorScheme.primary) }
                }
            }
        }

        // Progress line under the label while downloading / installing.
        if (busy) {
            val frac = progress.coerceIn(0f, 1f)
            Text(
                if (installing) "Installing…" else "Downloading ${(frac * 100).toInt()}%…",
                style = MaterialTheme.typography.labelSmall,
                color = OnSurfaceVariant,
                modifier = Modifier.padding(start = 10.dp, top = 2.dp),
            )
            LinearProgressIndicator(
                progress = frac,
                modifier = Modifier.fillMaxWidth().height(3.dp).padding(top = 2.dp),
                color = MaterialTheme.colorScheme.primary,
            )
        }

        // Shortlist (no exact match) — the ~3 closest versions + "Browse all versions".
        if (!busy && !done && expanded && shortlist.exact == null) {
            Column(
                modifier = Modifier.padding(start = 10.dp, top = 4.dp),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                shortlist.closest.forEach { p ->
                    Text(
                        "Install ${p.verName}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { install(p) }
                            .padding(vertical = 6.dp),
                    )
                }
                Text(
                    "Browse all versions…",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.primary,
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable { expanded = false; onBrowseAll() }
                        .padding(vertical = 6.dp),
                )
            }
        }
    }

    // Exact-match confirm dialog (stacks over the result dialog).
    confirmProfile?.let { p ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmProfile = null },
            title = { Text("Install ${p.verName}?") },
            text = { Text("Download and install ${mc.type} ${p.verName}, then apply it to this shortcut?") },
            confirmButton = { TextButton(onClick = { install(p) }) { Text("Install") } },
            dismissButton = { TextButton(onClick = { confirmProfile = null }) { Text("Cancel") } },
        )
    }
}

// One missing-GPU-driver row on the "Config applied" screen — the SMART inline adrenotools installer.
// Mirrors [SmartComponentInstallRow] but the catalog is the 5 remote Turnip repos (fetched on expand)
// and the pick axis is repo-source at a given mesa version:
//  - "Install" fetches+ranks, then reveals EVERY exact-version repo-variant as its own quick-install
//    (labelled "<source> · <displayName>" so identical versions are distinguishable), the ~3 closest
//    OTHER versions, and a "Browse all drivers…" link to the full driver browser.
//  - each quick-install → a small confirm → inline download+install → auto-apply → checkmark.
// Only reached on Adreno GPUs (the apply engine only emits MissingDriver there).
@Composable
private fun SmartDriverInstallRow(
    md: CommunityConfigApply.MissingDriver,
    vm: ShortcutsViewModel,
    done: Boolean,
    onBrowseAll: () -> Unit,
    onApplied: (String) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val installedBlue = Color(0xFF4FC3F7) // matches the component row's installed/in-use status blue
    val repo = remember { RemoteDriverRepository(context) }

    val label = remember(md) {
        buildString {
            append("config wants ")
            append(md.wanted)
            md.current?.let { append("; you have ").append(it) }
        }
    }

    var loading by remember { mutableStateOf(false) }                         // fetching + ranking repos
    var shortlist by remember { mutableStateOf<CommunityConfigApply.DriverShortlist?>(null) }
    var expanded by remember { mutableStateOf(false) }                        // variants revealed
    var confirmEntry by remember { mutableStateOf<RemoteDriverEntry?>(null) } // per-variant confirm
    var busy by remember { mutableStateOf(false) }                           // download/install running
    var installing by remember { mutableStateOf(false) }                     // false = downloading phase
    var progress by remember { mutableStateOf(0) }                           // 0..100

    // Decide what to reveal once the shortlist is known: no options at all → open the full browser.
    fun reveal(sl: CommunityConfigApply.DriverShortlist) {
        if (sl.exactMatches.isEmpty() && sl.closest.isEmpty()) onBrowseAll() else expanded = true
    }

    fun onInstallClick() {
        val sl = shortlist
        if (sl != null) { reveal(sl); return }
        if (loading) return
        loading = true
        vm.fetchDriverShortlist(md.wanted) { fetched ->
            shortlist = fetched
            loading = false
            reveal(fetched)
        }
    }

    fun install(entry: RemoteDriverEntry) {
        confirmEntry = null
        expanded = false
        busy = true
        installing = false
        progress = 0
        scope.launch {
            repo.downloadEntry(entry) { pct -> progress = pct }.fold(
                onSuccess = { file ->
                    installing = true
                    val driverId = withContext(Dispatchers.IO) {
                        AdrenotoolsManager(context).installDriver(Uri.fromFile(file))
                    }
                    file.delete()
                    busy = false
                    if (driverId.isNotEmpty()) onApplied(driverId)
                    else Toast.makeText(context, "Install failed — invalid driver package", Toast.LENGTH_LONG).show()
                },
                onFailure = { t ->
                    busy = false
                    Toast.makeText(context, "Download failed: ${t.message ?: "unknown error"}", Toast.LENGTH_LONG).show()
                },
            )
        }
    }

    Column(modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)) {
        Row(
            modifier = Modifier.fillMaxWidth(),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            Text(
                "• $label",
                style = MaterialTheme.typography.bodySmall,
                color = OnSurfaceVariant,
                modifier = Modifier.weight(1f),
            )
            when {
                done -> Icon(
                    Icons.Filled.CheckCircle, contentDescription = "Installed",
                    tint = installedBlue, modifier = Modifier.size(20.dp),
                )
                busy || loading -> CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                else -> TextButton(onClick = { onInstallClick() }) {
                    Text("Install", color = MaterialTheme.colorScheme.primary)
                }
            }
        }

        // Progress line under the label while downloading / installing.
        if (busy) {
            val frac = (progress / 100f).coerceIn(0f, 1f)
            Text(
                if (installing) "Installing…" else "Downloading $progress%…",
                style = MaterialTheme.typography.labelSmall,
                color = OnSurfaceVariant,
                modifier = Modifier.padding(start = 10.dp, top = 2.dp),
            )
            LinearProgressIndicator(
                progress = frac,
                modifier = Modifier.fillMaxWidth().height(3.dp).padding(top = 2.dp),
                color = MaterialTheme.colorScheme.primary,
            )
        }

        // Revealed options: exact-version repo-variants first (each its own quick-install), then the
        // closest OTHER versions, then the full browser.
        val sl = shortlist
        if (!busy && !done && expanded && sl != null) {
            Column(
                modifier = Modifier.padding(start = 10.dp, top = 4.dp),
                verticalArrangement = Arrangement.spacedBy(2.dp),
            ) {
                sl.exactMatches.forEach { e ->
                    Text(
                        "Install ${e.source} · ${e.displayName}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { confirmEntry = e }
                            .padding(vertical = 6.dp),
                    )
                }
                sl.closest.forEach { e ->
                    Text(
                        "Install ${e.source} · ${e.displayName}",
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                        modifier = Modifier
                            .fillMaxWidth()
                            .clickable { confirmEntry = e }
                            .padding(vertical = 6.dp),
                    )
                }
                Text(
                    "Browse all drivers…",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.primary,
                    modifier = Modifier
                        .fillMaxWidth()
                        .clickable { expanded = false; onBrowseAll() }
                        .padding(vertical = 6.dp),
                )
            }
        }
    }

    // Per-variant confirm dialog (stacks over the result dialog).
    confirmEntry?.let { e ->
        OutlinedAlertDialog(
            onDismissRequest = { confirmEntry = null },
            title = { Text("Quick install ${e.displayName}?") },
            text = { Text("Download and install this Turnip driver from ${e.source}, then apply it to this shortcut?") },
            confirmButton = { TextButton(onClick = { install(e) }) { Text("Install") } },
            dismissButton = { TextButton(onClick = { confirmEntry = null }) { Text("Cancel") } },
        )
    }
}

// The filter/sort enums and the list rules of the browser are in CommunityBrowserLogic.kt.

// Full-catalog browser (Part A) — a catalog-first entry from the header. Lists every game in the
// community index with search / device + store filters / sort; a tapped game opens its per-device
// config list (user's-hardware first), and a device row starts the Phase 2 apply flow.
@Composable
internal fun CommunityCatalogBrowser(
    vm: ShortcutsViewModel,
    onDismiss: () -> Unit,
    onPick: (CommunityPick) -> Unit,
    onMyAccount: () -> Unit,
) {
    val context = LocalContext.current
    var catalog by remember { mutableStateOf<CommunityCatalog?>(null) }
    var loading by remember { mutableStateOf(true) }
    // True while a manual index refresh is in flight (disables the button + shows a spinner).
    var refreshing by remember { mutableStateOf(false) }
    // Filters/search/selection survive rotation (rememberSaveable) so the user keeps their place;
    // the drilled-in game is keyed by its identity string (CanonicalGame isn't itself saveable).
    var query by rememberSaveable { mutableStateOf("") }
    var matchesMyDevice by rememberSaveable { mutableStateOf(false) }
    var storeFilter by rememberSaveable { mutableStateOf(CatalogStoreFilter.ALL) }
    var sort by rememberSaveable { mutableStateOf(CatalogSort.CONFIGS) }
    var selectedIdentity by rememberSaveable { mutableStateOf<String?>(null) }

    // Controller D-pad model — index-based with a SINGLE focus target on the panel (the same philosophy
    // Big Picture uses). gameFocus walks the visible game list; configFocus walks the drilled game's
    // published picks; drilledPicks is that in-render-order list the device panel hands up so A can apply
    // picks[configFocus]. Everything here is inert for touch/phone users: the handler consumes ONLY the
    // D-pad/A/B keys and returns false otherwise, so taps + the soft keyboard are unaffected.
    var gameFocus by remember { mutableStateOf(0) }
    var configFocus by remember { mutableStateOf(0) }
    var drilledPicks by remember { mutableStateOf<List<CommunityPick>>(emptyList()) }
    // Two-pane zone model (only meaningful at the top level, i.e. NOT drilled into a game):
    //   RIGHT (leftZone=false) = the game list — Up/Down walk it, A drills in, LEFT crosses to controls.
    //   LEFT  (leftZone=true)  = the controls column, walked top-to-bottom by [leftRow]:
    //        0 = Search field · 1 = store-filter group · 2 = Matches-my-device · 3 = sort group.
    //   For the two chip GROUPS, Left/Right cycles the focused chip; a further RIGHT past the last chip
    //   crosses to the list. On Search / Matches (single controls) RIGHT crosses to the list directly.
    //   [storeChipFocus]/[sortChipFocus] seed from the current selection so focus starts on it.
    var leftZone by remember { mutableStateOf(false) }
    var leftRow by remember { mutableStateOf(0) }
    var storeChipFocus by remember { mutableStateOf(storeFilter.ordinal) }
    var sortChipFocus by remember { mutableStateOf(sort.ordinal) }
    val browserFocus = remember { FocusRequester() }
    // A on the search control hands focus to the field + pops the soft keyboard; B pulls it back down
    // first (so the first B closes the keyboard, a second B closes/backs out of the browser).
    val searchFocus = remember { FocusRequester() }
    val keyboard = LocalSoftwareKeyboardController.current
    // Reliable "keyboard is up" signal (WindowInsets.isImeVisible is unreliable in this dialog's window):
    // true while the search field holds focus. B closes the keyboard first, then closes the browser.
    var searchFieldFocused by remember { mutableStateOf(false) }
    val gameListState = rememberLazyListState()

    LaunchedEffect(Unit) { vm.getCommunityCatalog { catalog = it; loading = false } }
    // Seed focus so the panel receives D-pad from the first frame (it's its own Dialog window, so the
    // Big Picture root handler never sees these keys).
    LaunchedEffect(Unit) { runCatching { browserFocus.requestFocus() } }
    // Reset the drilled cursor AND drop the previous game's picks the instant we drill in/out, so A can't
    // apply a stale pick in the frame before the new device panel republishes its list.
    LaunchedEffect(selectedIdentity) { configFocus = 0; drilledPicks = emptyList() }

    val userSoc = catalog?.userSoc
    val userGpu = catalog?.userGpu
    val games = catalog?.games ?: emptyList()
    val selectedGame = selectedIdentity?.let { id -> games.firstOrNull { it.identity == id } }

    // Search relevance is preserved while a query is active; otherwise the chosen sort applies (communityVisibleGames).
    val visible: List<CanonicalGame> = remember(games, query, matchesMyDevice, storeFilter, sort, userSoc, userGpu) {
        communityVisibleGames(games, query, sort) { g ->
            val storeOk = when (storeFilter) {
                CatalogStoreFilter.ALL -> true
                CatalogStoreFilter.STEAM -> g.isSteam
                CatalogStoreFilter.TITLE -> !g.isSteam
            }
            storeOk && (!matchesMyDevice || g.devices.any { GameMatcher.deviceMatchesUser(it, userSoc, userGpu) })
        }
    }

    // Keep the game-list cursor in range as filters change, and keep the highlighted game on-screen.
    LaunchedEffect(visible.size) { if (gameFocus > visible.lastIndex) gameFocus = visible.lastIndex.coerceAtLeast(0) }
    LaunchedEffect(gameFocus, selectedGame, visible.size) {
        if (selectedGame == null && visible.isNotEmpty())
            runCatching { gameListState.animateScrollToItem(gameFocus.coerceIn(0, visible.lastIndex)) }
    }

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        DeckDialogBars()
        DeckDialogScaled {
            Surface(
                modifier = Modifier
                    .fillMaxWidth(0.95f)
                    .fillMaxHeight(0.92f)
                    .focusRequester(browserFocus)
                    .focusable()
                    .onPreviewKeyEvent { event ->
                        if (event.type != KeyEventType.KeyDown) return@onPreviewKeyEvent false
                        val drilled = selectedGame != null
                        when (event.key) {
                            Key.DirectionUp -> {
                                when {
                                    drilled -> { if (configFocus > 0) configFocus-- }
                                    leftZone -> { if (leftRow > 0) leftRow-- }
                                    else -> { if (gameFocus > 0) gameFocus-- }
                                }
                                true
                            }
                            Key.DirectionDown -> {
                                when {
                                    drilled -> { if (configFocus < drilledPicks.lastIndex) configFocus++ }
                                    leftZone -> { if (leftRow < 3) leftRow++ }
                                    else -> { if (gameFocus < visible.lastIndex) gameFocus++ }
                                }
                                true
                            }
                            Key.DirectionLeft -> {
                                when {
                                    drilled -> {} // config list is single-column; nothing to the left
                                    !leftZone -> leftZone = true // cross from the game list to the controls
                                    leftRow == 1 -> { if (storeChipFocus > 0) storeChipFocus-- }
                                    leftRow == 3 -> { if (sortChipFocus > 0) sortChipFocus-- }
                                    else -> {} // Search / Matches: already at the left edge
                                }
                                true
                            }
                            Key.DirectionRight -> {
                                when {
                                    drilled -> {}
                                    !leftZone -> {} // already on the game list (rightmost)
                                    // Chip groups: step right through the chips, then cross to the list.
                                    leftRow == 1 -> { if (storeChipFocus < 2) storeChipFocus++ else leftZone = false }
                                    leftRow == 3 -> { if (sortChipFocus < 2) sortChipFocus++ else leftZone = false }
                                    else -> leftZone = false // Search / Matches: cross straight to the list
                                }
                                true
                            }
                            Key.ButtonA, Key.Enter, Key.DirectionCenter -> {
                                when {
                                    drilled -> drilledPicks.getOrNull(configFocus)?.let(onPick)
                                    leftZone -> when (leftRow) {
                                        0 -> { searchFocus.requestFocus(); keyboard?.show() } // Search: pop the keyboard
                                        1 -> storeFilter = when (storeChipFocus) {
                                            0 -> CatalogStoreFilter.ALL
                                            1 -> CatalogStoreFilter.STEAM
                                            else -> CatalogStoreFilter.TITLE
                                        }
                                        2 -> matchesMyDevice = !matchesMyDevice
                                        3 -> sort = when (sortChipFocus) {
                                            0 -> CatalogSort.CONFIGS
                                            1 -> CatalogSort.NAME
                                            else -> CatalogSort.DEVICES
                                        }
                                    }
                                    else -> visible.getOrNull(gameFocus)?.let { selectedIdentity = it.identity }
                                }
                                true
                            }
                            // B / Back: first close the keyboard if it's up; else up a level when drilled,
                            // otherwise close the browser.
                            Key.ButtonB, Key.Back -> {
                                when {
                                    searchFieldFocused -> { keyboard?.hide(); browserFocus.requestFocus() }
                                    drilled -> selectedIdentity = null
                                    else -> onDismiss()
                                }
                                true
                            }
                            else -> false
                        }
                    },
                shape = MaterialTheme.shapes.large,
                color = MaterialTheme.colorScheme.surface,
                tonalElevation = 6.dp,
                // Outline the whole popup so the panel reads as a distinct bordered box (like the cards)
                // instead of bleeding edge-to-edge into the background behind the dialog.
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
            ) {
                // Game-list controls (device line + search + filter/sort chips + count). Extracted as a
                // local composable so portrait (stacked) and landscape (left column) share one definition.
                @Composable
                fun ListControls(modifier: Modifier) {
                    Column(
                        modifier = modifier,
                        verticalArrangement = Arrangement.spacedBy(8.dp),
                    ) {
                        Text(
                            "Your device: ${deviceHeaderLabel(catalog?.deviceModel, catalog?.hardwareLabel)}",
                            style = MaterialTheme.typography.bodySmall,
                            color = OnSurfaceVariant,
                        )
                        // Left-pane control 0 — Search (D-pad highlight-reachable; text entry stays touch/IME).
                        DpadHighlight(focused = leftZone && leftRow == 0) {
                            OutlinedTextField(
                                value = query,
                                onValueChange = { query = it },
                                label = { Text("Search all games") },
                                leadingIcon = { Icon(Icons.Filled.Search, null) },
                                singleLine = true,
                                modifier = Modifier.fillMaxWidth()
                                    .focusRequester(searchFocus)
                                    .onFocusChanged { searchFieldFocused = it.isFocused }
                                    // Guaranteed B handling while the field holds focus: close the keyboard
                                    // and hand focus back to the browser for D-pad nav.
                                    .onPreviewKeyEvent { e ->
                                        if (e.type == KeyEventType.KeyDown && (e.key == Key.ButtonB || e.key == Key.Back)) {
                                            keyboard?.hide(); browserFocus.requestFocus(); true
                                        } else false
                                    },
                            )
                        }
                        // Left-pane control 1 — store filter group (Left/Right cycles the focused chip).
                        Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) {
                            DpadHighlight(focused = leftZone && leftRow == 1 && storeChipFocus == 0) {
                                FilterChip(selected = storeFilter == CatalogStoreFilter.ALL, onClick = { storeFilter = CatalogStoreFilter.ALL; leftZone = true; leftRow = 1; storeChipFocus = 0 }, label = { Text("All") })
                            }
                            DpadHighlight(focused = leftZone && leftRow == 1 && storeChipFocus == 1) {
                                FilterChip(selected = storeFilter == CatalogStoreFilter.STEAM, onClick = { storeFilter = CatalogStoreFilter.STEAM; leftZone = true; leftRow = 1; storeChipFocus = 1 }, label = { Text("Steam") })
                            }
                            DpadHighlight(focused = leftZone && leftRow == 1 && storeChipFocus == 2) {
                                FilterChip(selected = storeFilter == CatalogStoreFilter.TITLE, onClick = { storeFilter = CatalogStoreFilter.TITLE; leftZone = true; leftRow = 1; storeChipFocus = 2 }, label = { Text("Title") })
                            }
                        }
                        // Left-pane control 2 — Matches my device.
                        DpadHighlight(focused = leftZone && leftRow == 2) {
                            FilterChip(
                                selected = matchesMyDevice,
                                onClick = { matchesMyDevice = !matchesMyDevice; leftZone = true; leftRow = 2 },
                                label = { Text("Matches my device") },
                                enabled = userSoc != null || userGpu != null,
                            )
                        }
                        // Left-pane control 3 — sort group (Left/Right cycles the focused chip).
                        Row(horizontalArrangement = Arrangement.spacedBy(6.dp), verticalAlignment = Alignment.CenterVertically) {
                            Text("Sort:", style = MaterialTheme.typography.labelMedium, color = OnSurfaceVariant)
                            DpadHighlight(focused = leftZone && leftRow == 3 && sortChipFocus == 0) {
                                FilterChip(selected = sort == CatalogSort.CONFIGS, onClick = { sort = CatalogSort.CONFIGS; leftZone = true; leftRow = 3; sortChipFocus = 0 }, label = { Text("Configs") })
                            }
                            DpadHighlight(focused = leftZone && leftRow == 3 && sortChipFocus == 1) {
                                FilterChip(selected = sort == CatalogSort.NAME, onClick = { sort = CatalogSort.NAME; leftZone = true; leftRow = 3; sortChipFocus = 1 }, label = { Text("Name") })
                            }
                            DpadHighlight(focused = leftZone && leftRow == 3 && sortChipFocus == 2) {
                                FilterChip(selected = sort == CatalogSort.DEVICES, onClick = { sort = CatalogSort.DEVICES; leftZone = true; leftRow = 3; sortChipFocus = 2 }, label = { Text("Devices") })
                            }
                        }
                        Text(
                            "${visible.size} game${if (visible.size == 1) "" else "s"}",
                            style = MaterialTheme.typography.labelSmall,
                            color = OnSurfaceVariant,
                        )
                    }
                }

                // The scrollable game list (or its empty state). `modifier` sizes the LazyColumn.
                @Composable
                fun GameList(modifier: Modifier) {
                    if (visible.isEmpty()) {
                        Text(
                            "No games match your filters.",
                            color = OnSurfaceVariant,
                            modifier = Modifier.padding(24.dp),
                        )
                    } else {
                        LazyColumn(
                            state = gameListState,
                            modifier = modifier,
                            contentPadding = PaddingValues(horizontal = 12.dp, vertical = 8.dp),
                            verticalArrangement = Arrangement.spacedBy(8.dp),
                        ) {
                            itemsIndexed(visible, key = { _, g -> g.identity }) { index, g ->
                                // The D-pad highlight border wraps the row; touch users see nothing extra. Only
                                // shown while the RIGHT (list) zone is active, so focus reads as being in one
                                // place at a time. A tap also snaps the cursor back to the list.
                                DpadHighlight(focused = !leftZone && index == gameFocus) {
                                    CommunityGameRow(game = g, userGpu = userGpu, onClick = { leftZone = false; gameFocus = index; selectedIdentity = g.identity })
                                }
                            }
                        }
                    }
                }

                Column {
                    // Title bar (with a back affordance when drilled into a game).
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        if (selectedGame != null) {
                            IconButton(onClick = { selectedIdentity = null }) {
                                Icon(Icons.Filled.ArrowBack, contentDescription = "Back")
                            }
                        }
                        Text(
                            text = selectedGame?.name ?: "Community configs",
                            style = MaterialTheme.typography.titleMedium,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f).padding(start = if (selectedGame == null) 4.dp else 0.dp),
                        )
                        // Force-refresh the community index (bypass the 24h cache) so freshly-folded uploads
                        // appear now. Only at the top level; spinner + disabled while refreshing.
                        if (selectedGame == null) {
                            IconButton(
                                onClick = {
                                    refreshing = true
                                    vm.refreshCommunityIndex { fresh ->
                                        refreshing = false
                                        if (fresh != null) {
                                            catalog = fresh
                                            Toast.makeText(
                                                context,
                                                "Community index refreshed (${fresh.games.size} games)",
                                                Toast.LENGTH_SHORT,
                                            ).show()
                                        } else {
                                            Toast.makeText(
                                                context,
                                                "Couldn't refresh the community index.",
                                                Toast.LENGTH_SHORT,
                                            ).show()
                                        }
                                    }
                                },
                                enabled = !refreshing,
                            ) {
                                if (refreshing) {
                                    CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                                } else {
                                    Icon(Icons.Filled.Refresh, contentDescription = "Refresh community index")
                                }
                            }
                        }
                        // My account — the global entry point (Phase 2). Opens the SAME My-account sheet as the
                        // nav-drawer, and reads the SAME AccountUiBus state (Phase 4) so signed-in + a picture →
                        // this 👤 shows the user's avatar (versioned, in lockstep with the ☰ / drawer). The 🌐
                        // globe that OPENS this browser stays a globe — only this person icon becomes the avatar.
                        if (selectedGame == null) {
                            val myAvatarUrl = AccountUiBus.account?.displayAvatarUrl
                            IconButton(onClick = onMyAccount) {
                                if (myAvatarUrl != null) {
                                    AccountAvatar(avatarUrl = myAvatarUrl, size = 28.dp)
                                } else {
                                    Icon(Icons.Filled.AccountCircle, contentDescription = "My account")
                                }
                            }
                        }
                        IconButton(onClick = onDismiss) { Icon(Icons.Default.Close, contentDescription = "Close") }
                    }
                    Divider(color = DividerColor)

                    // Landscape (wide): controls/header become a left column so the scrollable list keeps
                    // the full height. Portrait (narrow): the original single-column top-to-bottom stack.
                    BoxWithConstraints(modifier = Modifier.weight(1f).fillMaxWidth()) {
                        val wide = maxWidth >= 600.dp
                        when {
                            loading -> CircularProgressIndicator(modifier = Modifier.align(Alignment.Center))
                            selectedGame != null -> CommunityDevicePanel(
                                vm = vm,
                                game = selectedGame,
                                userSoc = userSoc,
                                userGpu = userGpu,
                                hardwareLabel = catalog?.hardwareLabel,
                                deviceModel = catalog?.deviceModel,
                                onPick = onPick,
                                wide = wide,
                                focusedIndex = configFocus,
                                onPicks = { drilledPicks = it },
                            )
                            games.isEmpty() -> Text(
                                "No community configs available yet (offline, or the index hasn't been fetched).",
                                color = OnSurfaceVariant,
                                modifier = Modifier.align(Alignment.Center).padding(24.dp),
                                textAlign = TextAlign.Center,
                            )
                            wide -> Row(modifier = Modifier.fillMaxSize()) {
                                ListControls(
                                    modifier = Modifier
                                        .width(320.dp)
                                        .fillMaxHeight()
                                        .verticalScroll(rememberScrollState())
                                        .padding(horizontal = 12.dp, vertical = 8.dp),
                                )
                                Box(modifier = Modifier.fillMaxHeight().width(1.dp).background(DividerColor))
                                GameList(modifier = Modifier.weight(1f).fillMaxHeight())
                            }
                            else -> Column(modifier = Modifier.fillMaxSize()) {
                                ListControls(modifier = Modifier.padding(horizontal = 12.dp, vertical = 8.dp))
                                Divider(color = DividerColor)
                                GameList(modifier = Modifier.fillMaxSize())
                            }
                        }
                    }
                }
            }
        }
    }
}

// Draws the app's controller-focus border (primary, rounded to the card shape) around a game/config
// card when it's the D-pad-highlighted item, otherwise a plain passthrough. Kept as a wrapper (rather
// than a `focused` param on each card) so the touch/phone path renders byte-identically when nothing
// is focused. Same visual idiom as Big Picture's RailButton/CoverCard focus border.
@Composable
internal fun DpadHighlight(focused: Boolean, modifier: Modifier = Modifier, content: @Composable () -> Unit) {
    Box(
        modifier = modifier.then(
            if (focused) Modifier.border(2.dp, MaterialTheme.colorScheme.primary, RoundedCornerShape(10.dp))
            else Modifier
        ),
    ) { content() }
}

// Shared thin outlined card for the community browser's game + config rows. Matches the app's
// FileManager/Containers card idiom (surfaceContainer fill, 1dp outline, rounded 10dp) but with a
// tighter vertical rhythm so the rows read as a compact list. The whole card is the tap target.
@Composable
internal fun CommunityCard(
    onClick: () -> Unit,
    content: @Composable RowScope.() -> Unit,
) {
    Card(
        onClick = onClick,
        modifier = Modifier.fillMaxWidth(),
        shape = RoundedCornerShape(10.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
    ) {
        Row(
            modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
            verticalAlignment = Alignment.CenterVertically,
            horizontalArrangement = Arrangement.spacedBy(8.dp),
            content = content,
        )
    }
}

// What the chooser / detail / apply flow acts on when a config card is tapped. A [File] is a specific
// uploaded config from the worker (with votes/downloads, applied exactly); a [Device] is the offline
// fallback — a canonical device row whose best-matching file is resolved at apply time (no vote counts).
internal sealed class CommunityPick {
    abstract val game: CanonicalGame

    data class File(
        override val game: CanonicalGame,
        val ref: CommunityConfigRef,
        val entry: WorkerConfigEntry,
    ) : CommunityPick()

    data class Device(
        override val game: CanonicalGame,
        val device: CanonicalDevice,
    ) : CommunityPick()
}

// Async state of the per-game worker fetch. [entries] is the merged, deduped, votes-desc list across
// ALL the game's folders; each entry is paired with the folder (`/list` key) it came from so its
// per-entry [CommunityConfigRef.workerGame] is correct. [loading] gates the spinner.
internal data class GameConfigsState(
    val loading: Boolean,
    val entries: List<Pair<String, WorkerConfigEntry>>,
)

// Fetch (once per [game]) the uploaded configs for a game from the worker and expose them as Compose
// state. Shared by the per-shortcut sheet and the catalog browser's device panel. [extraBannerlatorFolders]
// (the per-shortcut sheet passes the shortcut's own sanitized folder name) is queried in the bannerlator
// namespace ONLY, so a user's own upload is surfaced even before it lands in the canonical index.
@Composable
internal fun rememberGameConfigs(
    vm: ShortcutsViewModel,
    game: CanonicalGame,
    extraBannerlatorFolders: List<String> = emptyList(),
): GameConfigsState {
    var loading by remember(game) { mutableStateOf(true) }
    var entries by remember(game) { mutableStateOf<List<Pair<String, WorkerConfigEntry>>>(emptyList()) }
    LaunchedEffect(game) {
        loading = true
        vm.fetchGameConfigs(game, extraBannerlatorFolders) { list ->
            entries = list
            loading = false
        }
    }
    return GameConfigsState(loading, entries)
}

// One card per uploaded config: primary = the device it was captured on (soc/filename fallback),
// sub-line = soc · date, and a `★ votes  ↓ downloads` stats row (same iconography as the detail page).
// The primary line is emphasized in the theme's primary colour when this config matches your hardware.
@Composable
internal fun CommunityConfigEntryCard(entry: WorkerConfigEntry, isMatch: Boolean, onClick: () -> Unit) {
    CommunityCard(onClick = onClick) {
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = entry.device.ifBlank { entry.soc.ifBlank { entry.filename } },
                style = MaterialTheme.typography.bodyMedium,
                color = if (isMatch) MaterialTheme.colorScheme.primary else OnSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            val sub = listOf(entry.soc, entry.date).filter { it.isNotBlank() }.joinToString(" · ")
            if (sub.isNotEmpty()) {
                Text(sub, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
            }
        }
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(10.dp)) {
            if (entry.appSource == "bannerlator") BannerlatorSourceBadge()
            Text("★ ${entry.votes}", style = MaterialTheme.typography.labelMedium, color = OnSurface)
            Text("↓ ${entry.downloads}", style = MaterialTheme.typography.labelMedium, color = OnSurfaceVariant)
        }
    }
}

// One game card in the catalog browser: name, Steam/Title badge, config + device counts.
@Composable
private fun CommunityGameRow(game: CanonicalGame, userGpu: String? = null, onClick: () -> Unit) {
    CommunityCard(onClick = onClick) {
        Column(modifier = Modifier.weight(1f)) {
            Text(
                text = game.name,
                style = MaterialTheme.typography.bodyMedium,
                color = OnSurface,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
            Text(
                text = CanonicalGame.countsLine(game, userGpu),
                style = MaterialTheme.typography.labelSmall,
                color = OnSurfaceVariant,
            )
        }
        CommunityStoreBadge(isSteam = game.isSteam)
    }
}

// Compose the "Your device" header value: "<model> · <soc/gpu>" when both slots are known, otherwise
// the literal "Unresolved" fills whichever slot we couldn't detect — so the user can always tell which
// value was found and which wasn't. The both-missing case collapses to a single "Unresolved" (never
// "Unresolved · Unresolved"). Display-only; the caller decides which values to pass and this never
// affects device matching.
internal fun deviceHeaderLabel(model: String?, hardware: String?): String {
    val m = model?.takeIf { it.isNotBlank() }
    val hw = hardware?.takeIf { it.isNotBlank() }
    return when {
        m != null && hw != null -> "$m · $hw"
        m != null -> "$m · Unresolved"
        hw != null -> "Unresolved · $hw"
        else -> "Unresolved"
    }
}

// Per-uploaded-config list for a browser-selected game: one card per config the worker returns (votes
// desc), each whole-row-tappable → the Apply-to-game… | View-details chooser. A "Matches my device"
// toggle filters to configs matching your hardware. Offline / bucket miss falls back to the per-device
// index rows (apply-by-device, no vote counts). Header sits on top in portrait, in the left column in
// landscape; the two-column landscape layout is preserved.
@Composable
private fun CommunityDevicePanel(
    vm: ShortcutsViewModel,
    game: CanonicalGame,
    userSoc: String?,
    userGpu: String?,
    hardwareLabel: String?,
    deviceModel: String?,
    onPick: (CommunityPick) -> Unit,
    wide: Boolean,
    // Controller D-pad support (defaulted so the phone caller stays untouched): [focusedIndex] draws a
    // highlight border on the config card at that position, and [onPicks] publishes the CURRENT visible
    // config list — in render order — up to the browser so A can apply the highlighted one by index.
    focusedIndex: Int = -1,
    onPicks: (List<CommunityPick>) -> Unit = {},
) {
    val cfg = rememberGameConfigs(vm, game)
    val fallback = remember(game, userSoc, userGpu) { GameMatcher.rankDevices(game.devices, userSoc, userGpu) }
    var matchesMyDevice by rememberSaveable(game.identity) { mutableStateOf(false) }
    val hwEnabled = userSoc != null || userGpu != null

    val shownEntries = remember(cfg.entries, matchesMyDevice, userSoc, userGpu) {
        if (!matchesMyDevice) cfg.entries
        else cfg.entries.filter { GameMatcher.hardwareMatchesUser(userSoc, userGpu, listOf(it.second.device, it.second.soc)) }
    }
    // The offline per-device fallback list, filtered the same way the render below does — hoisted so the
    // published picks match exactly what ConfigList draws.
    val shownDevs = remember(fallback, matchesMyDevice, userSoc, userGpu) {
        if (!matchesMyDevice) fallback else fallback.filter { GameMatcher.deviceMatchesUser(it, userSoc, userGpu) }
    }
    // The flat, in-render-order list of picks the config list currently shows: worker entries when we have
    // them, else the device fallback. Published to the browser so its D-pad handler can apply picks[index].
    val orderedPicks = remember(shownEntries, shownDevs, cfg.entries, game) {
        if (cfg.entries.isNotEmpty()) shownEntries.map { (folder, e) -> communityFilePick(game, folder, e) }
        else shownDevs.map { CommunityPick.Device(game, it) }
    }
    LaunchedEffect(orderedPicks) { onPicks(orderedPicks) }

    // Header (counts + store badge + your-device + the "Matches my device" toggle). Sits on top in
    // portrait, in the left column in landscape.
    @Composable
    fun Header() {
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
            Text(
                CanonicalGame.countsLine(game, userGpu),
                style = MaterialTheme.typography.bodySmall,
                color = OnSurfaceVariant,
                modifier = Modifier.weight(1f),
            )
            CommunityStoreBadge(isSteam = game.isSteam)
        }
        Text(
            "Your device: ${deviceHeaderLabel(deviceModel, hardwareLabel)}",
            style = MaterialTheme.typography.bodySmall,
            color = OnSurfaceVariant,
        )
        FilterChip(
            selected = matchesMyDevice,
            onClick = { matchesMyDevice = !matchesMyDevice },
            label = { Text("Matches my device") },
            enabled = hwEnabled,
        )
    }

    // The config cards (whole-row tap → chooser). `modifier` provides the scroll container.
    @Composable
    fun ConfigList(modifier: Modifier) {
        Column(modifier = modifier, verticalArrangement = Arrangement.spacedBy(8.dp)) {
            when {
                cfg.loading -> {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Text("Loading configs…", color = OnSurfaceVariant)
                    }
                }
                cfg.entries.isNotEmpty() -> {
                    if (shownEntries.isEmpty()) {
                        Text("No uploaded configs match your device.", color = OnSurfaceVariant)
                    } else {
                        shownEntries.forEachIndexed { idx, (folder, e) ->
                            val isMatch = hwEnabled &&
                                GameMatcher.hardwareMatchesUser(userSoc, userGpu, listOf(e.device, e.soc))
                            DpadHighlight(focused = idx == focusedIndex) {
                                CommunityConfigEntryCard(entry = e, isMatch = isMatch) {
                                    onPick(communityFilePick(game, folder, e))
                                }
                            }
                        }
                    }
                }
                fallback.isEmpty() -> Text("No configs listed.", color = OnSurfaceVariant)
                else -> {
                    // Offline fallback: per-device index rows (best-matching file resolved at apply).
                    Text(
                        "Showing device configs (vote counts unavailable offline).",
                        style = MaterialTheme.typography.labelSmall,
                        color = OnSurfaceVariant,
                    )
                    val hw = hardwareLabel?.lowercase()
                    shownDevs.forEachIndexed { idx, d ->
                        val isMatch = hw != null && (
                            (d.soc.isNotBlank() && (hw.contains(d.soc.lowercase()) || d.soc.lowercase().contains(hw))) ||
                            (d.gpu.isNotBlank() && (hw.contains(d.gpu.lowercase()) || d.gpu.lowercase().contains(hw)))
                        )
                        DpadHighlight(focused = idx == focusedIndex) {
                            CommunityCard(onClick = { onPick(CommunityPick.Device(game, d)) }) {
                                Column(modifier = Modifier.weight(1f)) {
                                    Text(
                                        text = d.model.ifBlank { "Unknown device" },
                                        style = MaterialTheme.typography.bodyMedium,
                                        color = if (isMatch) MaterialTheme.colorScheme.primary else OnSurface,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                    val sub = listOf(d.gpu, d.soc).filter { it.isNotBlank() }.joinToString(" · ")
                                    if (sub.isNotEmpty()) {
                                        Text(sub, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    if (wide) {
        // Landscape: header pinned in a left column, config list scrolls on the right at full height.
        Row(modifier = Modifier.fillMaxSize()) {
            Column(
                modifier = Modifier
                    .width(320.dp)
                    .fillMaxHeight()
                    .verticalScroll(rememberScrollState())
                    .padding(12.dp),
                verticalArrangement = Arrangement.spacedBy(10.dp),
            ) { Header() }
            Box(modifier = Modifier.fillMaxHeight().width(1.dp).background(DividerColor))
            ConfigList(
                modifier = Modifier
                    .weight(1f)
                    .fillMaxHeight()
                    .verticalScroll(rememberScrollState())
                    .padding(12.dp),
            )
        }
    } else {
        // Portrait: the original single scrolling column (header, divider, then the config rows).
        Column(
            modifier = Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(12.dp),
            verticalArrangement = Arrangement.spacedBy(10.dp),
        ) {
            Header()
            Divider(color = DividerColor)
            ConfigList(modifier = Modifier.fillMaxWidth())
        }
    }
}

// Human display name for a config's meta.app_source — the actual project that produced it. BannerHub
// and BannerHub Lite are distinct apps writing "bannerhub" / "bannerhub_lite"; ours would be "bannerlator".
internal fun communitySourceLabel(appSource: String?): String = when (appSource?.lowercase()?.trim()) {
    "bannerhub" -> "BannerHub"
    "bannerhub_lite" -> "BannerHub Lite"
    "bannerlator" -> "Bannerlator"
    null, "" -> "BannerHub"
    else -> appSource.split('_', ' ').filter { it.isNotBlank() }
        .joinToString(" ") { it.replaceFirstChar { c -> c.uppercase() } }
}

// Turn a translated config into "what it sets" lines in OUR component terms (the same fields the apply
// engine consumes). Only present fields are listed; Proton/wineVersion is advisory (container-only) so
// it is surfaced separately, not here.
internal fun configSummaryLines(config: ShortcutConfig): List<Pair<String, String>> {
    val out = ArrayList<Pair<String, String>>()
    config.dxwrapperConfig["version"]?.takeIf { it.isNotBlank() }?.let { out.add("DXVK" to it) }
    config.dxwrapperConfig["vkd3dVersion"]?.takeIf { it.isNotBlank() }?.let { out.add("VKD3D" to it) }
    config.dxwrapperConfig["async"]?.let { out.add("DXVK async" to if (it == "1") "on" else "off") }
    config.dxwrapperConfig["anisotropy"]?.takeIf { it.isNotBlank() && it != "0" }?.let { out.add("Anisotropic filtering" to "${it}x") }
    config.dxwrapperConfig["lodBias"]?.takeIf { it.isNotBlank() && it != "0" }?.let { out.add("Texture sharpness" to it) }
    config.graphicsDriverConfig["version"]?.takeIf { it.isNotBlank() }?.let { out.add("Turnip driver" to it) }
    config.scalars["dxwrapper"]?.takeIf { it.isNotBlank() }?.let { out.add("DX wrapper" to it) }
    config.scalars["emulator"]?.let { emu ->
        val fex = config.scalars["fexcoreVersion"]
        out.add("x86 translator" to if (emu == "fexcore" && !fex.isNullOrBlank()) "FEXCore $fex" else emu)
    }
    config.scalars["audioDriver"]?.takeIf { it.isNotBlank() }?.let { out.add("Audio driver" to it) }
    if (config.scalars["inputType"] != null || config.scalars["exclusiveXInput"] != null) {
        val visible = DInputVisibility.fromExtras(config.scalars["exclusiveXInput"], config.scalars["inputType"], null)
        out.add("DirectInput sees the controller" to if (visible) "on" else "off")
    }
    config.scalars["screenSize"]?.takeIf { it.isNotBlank() }?.let { out.add("Resolution" to it) }
    config.scalars["renderer"]?.takeIf { it.isNotBlank() }?.let { out.add("Renderer" to it) }
    config.scalars["execArgs"]?.takeIf { it.isNotBlank() }?.let { out.add("Launch args" to it) }
    // Scrub credentials/identity out before displaying — a config uploaded before the export-side scrub
    // existed can still carry a WN_STEAM_TOKEN/USERNAME/STEAMID, and the details view must not show it.
    config.scalars["envVars"]?.let { EnvVarScrub.scrub(it) }?.takeIf { it.isNotBlank() }?.let { out.add("Env vars" to it) }
    return out
}

// Read-only Community Config detail page. Renders only data we already fetch: provenance ([detail.meta]),
// the config in our own component terms ([configSummaryLines]), and (when a target shortcut was in
// context) the non-mutating pre-apply diff ([detail.preview]). Apply is delegated to the caller, which
// hands it to the shared apply → applyResult → smart-install flow — this page never applies/installs itself.
@Composable
private fun CommunityConfigDetailDialog(
    game: CanonicalGame,
    device: CanonicalDevice,
    detail: CommunityConfigDetail?,
    loading: Boolean,
    failed: Boolean,
    vm: ShortcutsViewModel,
    onApply: () -> Unit,
    onDismiss: () -> Unit,
) {
    val context = LocalContext.current
    // Live social state, seeded from [detail] (re-seeds when the async load lands). Vote dedup is local
    // per-sha in a `banner_config_votes` prefs file, mirroring BannerHub's `bh_config_votes`; the worker
    // also enforces one vote / IP / 24h.
    val votePrefs = remember { context.getSharedPreferences("banner_config_votes", Context.MODE_PRIVATE) }
    var votes by remember(detail) { mutableStateOf(detail?.votes ?: 0) }
    var comments by remember(detail) { mutableStateOf(detail?.comments ?: emptyList()) }
    var voted by remember(detail) {
        mutableStateOf(detail?.sha?.let { votePrefs.getBoolean(it, false) } ?: false)
    }
    var voting by remember(detail) { mutableStateOf(false) }
    var commentText by remember(detail) { mutableStateOf("") }
    var commenting by remember(detail) { mutableStateOf(false) }

    // The live social block: ★ votes · ↓ downloads, uploader description, an Upvote button (local +
    // worker dedup), the comment thread, and a compact add-comment field. Only rendered when a worker
    // /list entry matched this file ([workerGame] != null) — otherwise there's no social data to show.
    @Composable
    fun Social(d: CommunityConfigDetail) {
        Divider(color = DividerColor)
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(16.dp)) {
            Text("★ $votes", style = MaterialTheme.typography.bodyMedium, color = OnSurface)
            Text("↓ ${d.downloads}", style = MaterialTheme.typography.bodyMedium, color = OnSurfaceVariant)
        }
        if (d.description.isNotBlank()) {
            Text(d.description, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
        }
        d.sha?.let { sha ->
            OutlinedButton(
                onClick = {
                    val g = d.workerGame ?: return@OutlinedButton
                    if (voted || voting) return@OutlinedButton
                    voting = true
                    vm.voteConfig(sha, g, d.fileName) { newVotes ->
                        voting = false
                        if (newVotes != null) {
                            votes = newVotes
                            voted = true
                            votePrefs.edit().putBoolean(sha, true).apply()
                        } else {
                            Toast.makeText(context, "Couldn't record your vote.", Toast.LENGTH_SHORT).show()
                        }
                    }
                },
                enabled = !voted && !voting,
                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 4.dp),
            ) {
                if (voting) {
                    CircularProgressIndicator(modifier = Modifier.size(16.dp), strokeWidth = 2.dp)
                } else {
                    Text(if (voted) "Voted ✓" else "Upvote")
                }
            }
        }

        Text("Comments", style = MaterialTheme.typography.labelLarge, color = OnSurface)
        if (comments.isEmpty()) {
            Text("No comments yet.", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
        } else {
            comments.forEach { c ->
                Column(verticalArrangement = Arrangement.spacedBy(1.dp)) {
                    val head = listOf(c.device, c.date).filter { it.isNotBlank() }.joinToString(" · ")
                    if (head.isNotEmpty()) {
                        Text(head, style = MaterialTheme.typography.labelSmall, color = OnSurfaceVariant)
                    }
                    Text(c.text, style = MaterialTheme.typography.bodySmall, color = OnSurface)
                }
            }
        }
        // Add a comment (worker caps text at 500 chars).
        val workerGame = d.workerGame
        if (workerGame != null) {
            OutlinedTextField(
                value = commentText,
                onValueChange = { if (it.length <= 500) commentText = it },
                label = { Text("Add a comment") },
                modifier = Modifier.fillMaxWidth(),
                maxLines = 3,
            )
            Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
                TextButton(
                    onClick = {
                        val text = commentText.trim()
                        if (text.isEmpty() || commenting) return@TextButton
                        commenting = true
                        val dev = Build.MANUFACTURER + "_" + Build.MODEL
                        vm.addConfigComment(workerGame, d.fileName, text, dev) { refreshed ->
                            commenting = false
                            if (refreshed != null) {
                                comments = refreshed
                                commentText = ""
                            } else {
                                Toast.makeText(context, "Couldn't post your comment.", Toast.LENGTH_SHORT).show()
                            }
                        }
                    },
                    enabled = commentText.isNotBlank() && !commenting,
                ) { Text(if (commenting) "Sending…" else "Send") }
            }
        }
    }

    // Provenance — game · device · soc · uploaded date · BannerHub source badge. Prefers the config's
    // own meta, falling back to the catalog device row when a field is blank.
    @Composable
    fun Provenance(modifier: Modifier) {
        Column(modifier = modifier, verticalArrangement = Arrangement.spacedBy(6.dp)) {
            Text(
                game.name,
                style = MaterialTheme.typography.titleMedium,
                color = OnSurface,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
            )
            val meta = detail?.meta
            val dev = meta?.device ?: device.model.ifBlank { null }
            val soc = meta?.soc ?: device.soc.ifBlank { null }
            val hw = listOfNotNull(dev, device.gpu.ifBlank { null }, soc).distinct().joinToString(" · ")
            if (hw.isNotEmpty()) {
                Text(hw, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
            }
            meta?.uploadedDate?.let {
                Text("Uploaded $it", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
            }
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                CommunityStoreBadge(isSteam = game.isSteam)
                if (meta != null) {
                    // Name the actual source project (meta.app_source distinguishes BannerHub vs
                    // BannerHub Lite vs a future Bannerlator upload), with the version appended if present.
                    val label = "From ${communitySourceLabel(meta.appSource)}" + (meta.bhVersion?.let { " $it" } ?: "")
                    Surface(
                        color = SurfaceVariantColor,
                        shape = MaterialTheme.shapes.small,
                    ) {
                        Text(
                            label,
                            style = MaterialTheme.typography.labelSmall,
                            color = OnSurfaceVariant,
                            modifier = Modifier.padding(horizontal = 8.dp, vertical = 3.dp),
                        )
                    }
                }
            }
            // Uploader attribution (Phase 2 label + Phase 3 avatar). A signed-in upload carries
            // meta.uploader → "by <username>" plus its avatar when set; an anonymous config has none →
            // "Anonymous user" with the person-icon placeholder (AccountAvatar's null fallback).
            if (meta != null) {
                val uploaderLabel = meta.uploaderName?.let { "by $it" } ?: "Anonymous user"
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    AccountAvatar(
                        avatarUrl = meta.uploaderAvatarUrl,
                        size = 16.dp,
                        fallbackTint = OnSurfaceVariant,
                    )
                    Text(uploaderLabel, style = MaterialTheme.typography.labelMedium, color = OnSurfaceVariant)
                }
            }
        }
    }

    // "What this config sets" + (when previewed) the pre-apply diff against the in-context shortcut.
    @Composable
    fun Body(modifier: Modifier) {
        Column(
            modifier = modifier,
            verticalArrangement = Arrangement.spacedBy(8.dp),
        ) {
            when {
                loading -> {
                    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(12.dp)) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Text("Loading config…", color = OnSurfaceVariant)
                    }
                }
                failed || detail == null -> {
                    Text(
                        "Couldn't fetch this config (offline, or no matching file in the repo).",
                        color = OnSurfaceVariant,
                    )
                }
                else -> {
                    Text("What this config sets", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                    val lines = configSummaryLines(detail.config)
                    if (lines.isEmpty()) {
                        Text("Nothing this app can set.", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                    } else {
                        lines.forEach { (label, value) ->
                            Text(
                                "• $label: $value",
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                        }
                    }
                    detail.config.advisories["wineVersion"]?.let { proton ->
                        Text(
                            "• Proton (container-only): $proton",
                            style = MaterialTheme.typography.bodySmall,
                            color = OnSurfaceVariant,
                        )
                    }

                    // Pre-apply diff — only when a target shortcut was in context.
                    detail.preview?.let { pre ->
                        Divider(color = DividerColor)
                        Text("Changes to \"${game.name}\"", style = MaterialTheme.typography.labelLarge, color = OnSurface)
                        Text(pre.message, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                        if (pre.changed.isNotEmpty()) {
                            Text("Would change", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                            pre.changed.forEach { Text("• $it", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
                        }
                        if (pre.missingComponents.isNotEmpty()) {
                            Text("Needs a component", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                            pre.missingComponents.forEach { Text("• ${it.label}", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
                        }
                        if (pre.missingDrivers.isNotEmpty()) {
                            Text("Needs a GPU driver", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                            pre.missingDrivers.forEach {
                                val had = it.current?.let { c -> " (you have $c)" } ?: ""
                                Text("• Turnip ${it.wanted}$had", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                            }
                        }
                        if (pre.advisories.isNotEmpty()) {
                            Text("Heads up", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                            pre.advisories.forEach { Text("• $it", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
                        }
                    }

                    // Live social layer (votes / downloads / description / comments) — only when a
                    // worker /list entry matched this file; otherwise there's nothing to show.
                    if (detail.workerGame != null) Social(detail)
                }
            }
        }
    }

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        DeckDialogBars()
        DeckDialogScaled {
            Surface(
                modifier = Modifier.fillMaxWidth(0.95f).fillMaxHeight(0.92f),
                shape = MaterialTheme.shapes.large,
                color = MaterialTheme.colorScheme.surface,
                tonalElevation = 6.dp,
                // Outline the whole popup so the panel reads as a distinct bordered box (like the cards)
                // instead of bleeding edge-to-edge into the background behind the dialog.
                border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
            ) {
                Column {
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        Text(
                            "Config details",
                            style = MaterialTheme.typography.titleMedium,
                            modifier = Modifier.weight(1f),
                        )
                        IconButton(onClick = onDismiss) { Icon(Icons.Default.Close, contentDescription = "Close") }
                    }
                    Divider(color = DividerColor)

                    // Landscape (wide): provenance pinned left, "what it sets" + diff scroll on the right.
                    // Portrait (narrow): a single top-to-bottom scroll of both.
                    BoxWithConstraints(modifier = Modifier.weight(1f).fillMaxWidth()) {
                        if (maxWidth >= 600.dp) {
                            Row(modifier = Modifier.fillMaxSize()) {
                                Provenance(
                                    modifier = Modifier
                                        .width(320.dp)
                                        .fillMaxHeight()
                                        .verticalScroll(rememberScrollState())
                                        .padding(12.dp),
                                )
                                Box(modifier = Modifier.fillMaxHeight().width(1.dp).background(DividerColor))
                                Body(
                                    modifier = Modifier
                                        .weight(1f)
                                        .fillMaxHeight()
                                        .verticalScroll(rememberScrollState())
                                        .padding(12.dp),
                                )
                            }
                        } else {
                            Column(
                                modifier = Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(12.dp),
                                verticalArrangement = Arrangement.spacedBy(10.dp),
                            ) {
                                Provenance(modifier = Modifier.fillMaxWidth())
                                Divider(color = DividerColor)
                                Body(modifier = Modifier.fillMaxWidth())
                            }
                        }
                    }
                    Divider(color = DividerColor)
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 8.dp),
                        horizontalArrangement = Arrangement.End,
                    ) {
                        TextButton(onClick = onDismiss) { Text("Close") }
                        TextButton(onClick = onApply, enabled = detail != null) { Text("Apply") }
                    }
                }
            }
        }
    }
}

// Game-list card (poster cover + primary chips + muted secondary line, issue #19). A tall
// ─────────────────────────────────────────────────────────────────────────────
// Steam Save Manager entry point (Games-tab ⋮ menu). A shortcut is "Steam-origin" when it was
// tagged at creation (storeSource=steam) or, for pre-tagging shortcuts, when its exec path lives
// under the steam_games install root. The linked appId reuses the existing `steamAppId` extra.
// `internal` (not `private`) so the couch UI (BigPictureScreen) shares the exact same Steam-origin gate
// and appId reader as the phone UI — the launch-method popup fires on the same set of games on both.
internal fun isSteamOriginShortcut(shortcut: Shortcut): Boolean {
    if (shortcut.getExtra("storeSource") == "steam") return true
    return com.winlator.star.store.SteamInstallPaths.isUnderInstallRoot(shortcut.path, shortcut.getExtra("storeSource"))
}

internal fun steamAppIdOf(shortcut: Shortcut): Int =
    shortcut.getExtra("steamAppId", "").toIntOrNull() ?: 0

// A shortcut is "custom" (exe/folder import) when it is NOT a genuine Steam-library game. Steam games
// get the "Cloud Saves" item; custom games get the local-only "Back up / Restore saves" items.
internal fun isCustomShortcut(shortcut: Shortcut): Boolean =
    !isSteamOriginShortcut(shortcut) && !AndroidGames.isAndroidEntry(shortcut) && !LinuxShortcuts.isLinuxEntry(shortcut)

// A game that runs in a Wine container. The Linux Steam entry and Android games don't, so they never get
// the Wine-only actions (clone, Drive C, exe, export, community configs, logs, save backups).
internal fun isWineEntry(shortcut: Shortcut): Boolean =
    !AndroidGames.isAndroidEntry(shortcut) && !LinuxShortcuts.isLinuxEntry(shortcut)

internal fun launchSaveManager(context: Context, focusAppId: Int) {
    // Lab: its own Save Manager page on this game, in the Lab frame (the Activity, Lab-skinned, when the frame is not up).
    if (com.winlator.star.ui.simple.LabNav.go(com.winlator.star.ui.simple.LabCommunityRoutes.saves(focusAppId))) return
    context.startActivity(
        Intent(context, SteamSaveManagerActivity::class.java)
            .putExtra(SteamSaveManagerActivity.EXTRA_FOCUS_APP_ID, focusAppId)
            .putExtra(SteamSaveManagerActivity.EXTRA_LAB, com.winlator.star.ui.theme.AppThemeState.simpleLook),
    )
}

// 3:4 cover on the left, name + container · resolution subtitle in the middle. Components are
// split by how often you check them: renderer, DXVK and frame-gen are bright chips; driver,
// VKD3D and x86 backend sit on a calm muted line with a colour dot each. "Calm but complete."
@Composable
private fun ShortcutItemLayoutL(
    shortcut: Shortcut,
    selectionMode: Boolean,
    selected: Boolean,
    onRun: () -> Unit,
    // Null = the item doesn't apply to this entry (an Android game has no Wine side) and is hidden.
    onSettings: (() -> Unit)?,
    onRemove: () -> Unit,
    onClone: (() -> Unit)?,
    onCopyToDriveC: (() -> Unit)?,
    onChangeExe: (() -> Unit)?,
    onAddToHome: () -> Unit,
    onExport: (() -> Unit)?,
    onProperties: () -> Unit,
    onScrapeCover: () -> Unit,
    onCommunityConfigs: (() -> Unit)?,
    onGameDetails: () -> Unit,
    onViewLogs: (() -> Unit)?,
    onShareLogs: (() -> Unit)? = null,
    onCloudSaves: (() -> Unit)? = null,
    onBackupSaves: (() -> Unit)? = null,
    onRestoreSaves: (() -> Unit)? = null,
) {
    val context = LocalContext.current

    // Resolved component metadata (shortcut override → container default). Shared with the launch
    // overlay via buildLaunchSpec() so the card and the launch screen can never drift.
    val spec = buildLaunchSpec(shortcut, context)
    val rendererLabel = spec.rendererLabel
    val dxvkVersion = spec.dxvkVersion
    val vkd3dVersion = spec.vkd3dVersion
    val driverLabel = spec.driverLabel
    val frameGenLabel = spec.frameGenLabel
    val backendLabel = spec.backendLabel
    // An Android game has no Wine components to show; its package name says what it is instead.
    val isAndroid = remember(shortcut) { AndroidGames.isAndroidEntry(shortcut) }
    val xboxNotInstalled = remember(shortcut) { com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(shortcut) }
    val subtitle = if (isAndroid) AndroidGames.packageOf(shortcut).orEmpty()
        else if (xboxNotInstalled) "Not installed · Stream now, or Download from its launch options" else spec.meta

    // Floating card to match the Containers list (rounded surfaceVariant panel + outline
    // border + side margins) instead of a flat edge-to-edge row.
    Card(
        onClick = onRun,
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = 16.dp, vertical = 6.dp),
        shape = RoundedCornerShape(12.dp),
        colors = CardDefaults.cardColors(
            containerColor = MaterialTheme.colorScheme.surfaceVariant,
        ),
        border = BorderStroke(
            if (selected) 2.dp else 1.dp,
            if (selected) DangerRed else MaterialTheme.colorScheme.outline,
        ),
    ) {
      Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier
            .fillMaxWidth()
            .padding(start = 12.dp, end = 8.dp, top = 12.dp, bottom = 12.dp),
    ) {
        // Checkbox replaces nothing — it is inserted ahead of the cover, so the row keeps its
        // shape and the cover does not jump when selection mode turns on.
        if (selectionMode) {
            Icon(
                imageVector = if (selected) Icons.Filled.CheckCircle else Icons.Filled.RadioButtonUnchecked,
                contentDescription = null,
                tint = if (selected) DangerRed else MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(end = 8.dp).size(22.dp),
            )
        }
        // 3:4 poster cover (same as layout A); fall back to a glyph tile.
        Box(
            modifier = Modifier
                .size(width = 48.dp, height = 64.dp)
                .clip(RoundedCornerShape(6.dp))
                .background(SurfaceVariantColor),
            contentAlignment = Alignment.Center,
        ) {
            if (shortcut.icon != null) {
                Image(
                    bitmap = shortcut.icon.asImageBitmap(),
                    contentDescription = null,
                    contentScale = ContentScale.Crop,
                    modifier = Modifier.fillMaxSize(),
                )
            } else {
                Icon(
                    imageVector = Icons.Filled.OpenInNew,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(22.dp),
                )
            }
        }
        Spacer(modifier = Modifier.width(12.dp))
        Column(modifier = Modifier.weight(1f)) {
            // Store badges beside the name (thumbnail too small to overlay): EPIC (storeSource==epic)
            // then EOS, then GOG (storeSource==gog or gog_games exec path).
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text(
                    text = shortcut.name,
                    style = MaterialTheme.typography.bodyLarge,
                    color = OnSurface,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    modifier = Modifier.weight(1f, fill = false),
                )
                ShortcutBadgeOverlay(
                    showSteam = remember(shortcut) { isSteamOriginShortcut(shortcut) },
                    showEa = remember(shortcut) { EaSupport.isTagged(shortcut) },
                    showEpic = remember(shortcut) { shortcut.getExtra("storeSource") == "epic" },
                    showEos = rememberEosBadge(shortcut),
                    showGog = remember(shortcut) { isGogShortcut(shortcut) },
                    showAmazon = remember(shortcut) { isAmazonShortcut(shortcut) },
                    showXbox = remember(shortcut) { isXboxShortcut(shortcut) },
                    showCustom = remember(shortcut) { isCustomOriginShortcut(shortcut) },
                                    showLinux = remember(shortcut) { LinuxShortcuts.isLinuxEntry(shortcut) },
                                    showAndroid = remember(shortcut) { AndroidGames.isAndroidEntry(shortcut) },
                    showWindowsSteam = remember(shortcut) { com.winlator.star.store.WindowsSteamClient.isWindowsSteamShortcut(shortcut) },
                    modifier = Modifier.padding(start = 6.dp),
                )
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                if (subtitle.isNotEmpty()) {
                    Text(
                        text = subtitle,
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        modifier = Modifier.weight(1f, fill = false),
                    )
                }
                if (remember(shortcut) { WinePath.isOnRemovableStorage(shortcut.container, shortcut.path) }) {
                    Spacer(Modifier.width(6.dp))
                    SdCardBadge()
                }
            }
            // Component specs: bright primary chips (renderer · DXVK · frame-gen) then a
            // muted secondary dot-line (driver · VKD3D · backend). Shared with Containers.
            if (!isAndroid) SpecChipRows(
                rendererLabel = rendererLabel,
                dxvkVersion = dxvkVersion,
                frameGenLabel = frameGenLabel,
                driverLabel = driverLabel,
                vkd3dVersion = vkd3dVersion,
                backendLabel = backendLabel,
            )
        }
        ShortcutOverflowButton(
            installed = !xboxNotInstalled,
            onSettings = onSettings,
            onRemove = onRemove,
            onClone = onClone,
            onCopyToDriveC = onCopyToDriveC,
            onChangeExe = onChangeExe,
            onAddToHome = onAddToHome,
            onExport = onExport,
            onProperties = onProperties,
            onScrapeCover = onScrapeCover,
            onCommunityConfigs = onCommunityConfigs,
            onGameDetails = onGameDetails,
            onViewLogs = onViewLogs,
            onShareLogs = onShareLogs,
            onCloudSaves = onCloudSaves,
            onBackupSaves = onBackupSaves,
            onRestoreSaves = onRestoreSaves,
        )
      }
    }
}

// Shared overflow (⋮) button + menu for the list-view cards.
@Composable
private fun ShortcutOverflowButton(
    /** False for an Xbox entry not downloaded yet: options that need the installed game are greyed out. */
    installed: Boolean = true,
    // Null = the item doesn't apply to this entry (an Android game has no Wine side) and is hidden.
    onSettings: (() -> Unit)?,
    onRemove: () -> Unit,
    onClone: (() -> Unit)?,
    onCopyToDriveC: (() -> Unit)?,
    onChangeExe: (() -> Unit)?,
    onAddToHome: () -> Unit,
    onExport: (() -> Unit)?,
    onProperties: () -> Unit,
    onScrapeCover: () -> Unit,
    onCommunityConfigs: (() -> Unit)?,
    onGameDetails: () -> Unit,
    onViewLogs: (() -> Unit)?,
    onShareLogs: (() -> Unit)? = null,
    onCloudSaves: (() -> Unit)? = null,
    onBackupSaves: (() -> Unit)? = null,
    onRestoreSaves: (() -> Unit)? = null,
) {
    var menuExpanded by remember { mutableStateOf(false) }
    Box {
        IconButton(onClick = { menuExpanded = true }) {
            Icon(Icons.Filled.MoreVert, contentDescription = "Options", tint = OnSurfaceVariant)
        }
        ScrollingDropdownMenu(
            expanded = menuExpanded,
            onDismissRequest = { menuExpanded = false },
        ) {
            if (onSettings != null) {
                DropdownMenuItem(
                    text = { Text("Settings") },
                    leadingIcon = { Icon(Icons.Filled.Settings, null) },
                    onClick = { menuExpanded = false; onSettings() },
                )
                MenuItemDivider()
            }
            DropdownMenuItem(
                text = { Text("Remove") },
                leadingIcon = { Icon(Icons.Filled.Delete, null) },
                onClick = { menuExpanded = false; onRemove() },
            )
            if (onClone != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Clone to container") },
                    leadingIcon = { Icon(Icons.Filled.ContentCopy, null) },
                    onClick = { menuExpanded = false; onClone() },
                )
            }
            if (onCopyToDriveC != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Copy to Drive C…") },
                    leadingIcon = { Icon(Icons.Filled.DriveFileMove, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onCopyToDriveC() },
                )
            }
            if (onChangeExe != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Change executable…") },
                    leadingIcon = { Icon(Icons.Filled.SwapHoriz, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onChangeExe() },
                )
            }
            MenuItemDivider()
            DropdownMenuItem(
                    enabled = installed,
                text = { Text("Add to home screen") },
                leadingIcon = { Icon(Icons.Filled.AddToHomeScreen, null) },
                onClick = { menuExpanded = false; onAddToHome() },
            )
            if (onExport != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Export") },
                    leadingIcon = { Icon(Icons.Filled.Upload, null) },
                    onClick = { menuExpanded = false; onExport() },
                )
            }
            MenuItemDivider()
            DropdownMenuItem(
                text = { Text("Game Details") },
                leadingIcon = { Icon(Icons.Filled.Edit, null, tint = MaterialTheme.colorScheme.primary) },
                onClick = { menuExpanded = false; onGameDetails() },
            )
            // Steam-origin only — opens the Save Manager focused on this game.
            if (onCloudSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Cloud Saves") },
                    leadingIcon = { Icon(Icons.Filled.CloudSync, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onCloudSaves() },
                )
            }
            // Custom-import games only — local save backup/restore (the non-Steam equivalent).
            if (onBackupSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Back up saves") },
                    leadingIcon = { Icon(Icons.Filled.Archive, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onBackupSaves() },
                )
            }
            if (onRestoreSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Restore saves") },
                    leadingIcon = { Icon(Icons.Filled.Unarchive, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onRestoreSaves() },
                )
            }
            MenuItemDivider()
            DropdownMenuItem(
                text = { Text("Scrape cover") },
                leadingIcon = { Icon(Icons.Filled.Search, null, tint = MaterialTheme.colorScheme.primary) },
                onClick = { menuExpanded = false; onScrapeCover() },
            )
            if (onCommunityConfigs != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Community configs") },
                    leadingIcon = { Icon(Icons.Filled.Public, null, tint = MaterialTheme.colorScheme.primary) },
                    onClick = { menuExpanded = false; onCommunityConfigs() },
                )
            }
            if (onViewLogs != null) {
                MenuItemDivider()
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("View logs") },
                    leadingIcon = { Icon(Icons.Filled.Description, null) },
                    onClick = { menuExpanded = false; onViewLogs() },
                )
            }
            if (onShareLogs != null) {
                DropdownMenuItem(
                    enabled = installed,
                    text = { Text("Share logs") },
                    leadingIcon = { Icon(Icons.Filled.Share, null) },
                    onClick = { menuExpanded = false; onShareLogs() },
                )
            }
            MenuItemDivider()
            DropdownMenuItem(
                    enabled = installed,
                text = { Text("Properties") },
                leadingIcon = { Icon(Icons.Filled.Info, null) },
                onClick = { menuExpanded = false; onProperties() },
            )
        }
    }
}

@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun ShortcutGridItem(
    shortcut: Shortcut,
    selectionMode: Boolean,
    selected: Boolean,
    onRun: () -> Unit,
    // Null = the item doesn't apply to this entry (an Android game has no Wine side) and is hidden.
    onSettings: (() -> Unit)?,
    onRemove: () -> Unit,
    onClone: (() -> Unit)?,
    onCopyToDriveC: (() -> Unit)?,
    onChangeExe: (() -> Unit)?,
    onAddToHome: () -> Unit,
    onExport: (() -> Unit)?,
    onProperties: () -> Unit,
    onScrapeCover: () -> Unit,
    onCommunityConfigs: (() -> Unit)?,
    onGameDetails: () -> Unit,
    onViewLogs: (() -> Unit)?,
    onShareLogs: (() -> Unit)? = null,
    onCloudSaves: (() -> Unit)? = null,
    onBackupSaves: (() -> Unit)? = null,
    onRestoreSaves: (() -> Unit)? = null,
) {
    var menuExpanded by remember { mutableStateOf(false) }
    val isAndroidTile = remember(shortcut) { AndroidGames.isAndroidEntry(shortcut) }
    val xboxNotInstalled = remember(shortcut) { com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(shortcut) }
    val installed = !xboxNotInstalled

    Box(
        modifier = Modifier
            .aspectRatio(2f / 3f)
            .clip(RoundedCornerShape(8.dp))
            .background(SurfaceColor)
            .border(
                width = if (selected) 3.dp else 2.dp,
                brush = if (selected)
                    Brush.linearGradient(listOf(DangerRed, DangerRed))
                else Brush.linearGradient(
                    // accent-family gradient: dim → accent → accent, so the grid-tile border follows the theme
                    colors = listOf(LocalAccentDim.current, MaterialTheme.colorScheme.primary, MaterialTheme.colorScheme.primary),
                ),
                shape = RoundedCornerShape(8.dp),
            )
            .combinedClickable(onClick = onRun, onLongClick = { menuExpanded = true }),
    ) {
        // Cover image fills the entire tile
        if (shortcut.icon != null) {
            Image(
                bitmap = shortcut.icon.asImageBitmap(),
                contentDescription = null,
                contentScale = ContentScale.Crop,
                modifier = Modifier.fillMaxSize(),
            )
        } else {
            Icon(
                imageVector = Icons.Filled.OpenInNew,
                contentDescription = null,
                tint = MaterialTheme.colorScheme.primary,
                modifier = Modifier
                    .fillMaxSize()
                    .padding(24.dp),
            )
        }

        // Removable-storage marker, over the art's top corner so it never fights the title scrim.
        if (remember(shortcut) { WinePath.isOnRemovableStorage(shortcut.container, shortcut.path) }) {
            SdCardBadge(
                modifier = Modifier
                    .align(Alignment.TopEnd)
                    .padding(6.dp),
            )
        }

        // Store badges overlaid top-left on the cover: EPIC (storeSource==epic) then EOS, then GOG
        // (storeSource==gog or gog_games exec path).
        ShortcutBadgeOverlay(
            showSteam = remember(shortcut) { isSteamOriginShortcut(shortcut) },
            showEa = remember(shortcut) { EaSupport.isTagged(shortcut) },
            showEpic = remember(shortcut) { shortcut.getExtra("storeSource") == "epic" },
            showEos = rememberEosBadge(shortcut),
            showGog = remember(shortcut) { isGogShortcut(shortcut) },
            showAmazon = remember(shortcut) { isAmazonShortcut(shortcut) },
            showXbox = remember(shortcut) { isXboxShortcut(shortcut) },
            showCustom = remember(shortcut) { isCustomOriginShortcut(shortcut) },
            showLinux = remember(shortcut) { LinuxShortcuts.isLinuxEntry(shortcut) },
            showAndroid = remember(shortcut) { AndroidGames.isAndroidEntry(shortcut) },
            showWindowsSteam = remember(shortcut) { com.winlator.star.store.WindowsSteamClient.isWindowsSteamShortcut(shortcut) },
            modifier = Modifier
                .align(Alignment.TopStart)
                .padding(6.dp),
        )

        // Gradient scrim + name/container at the bottom
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .align(Alignment.BottomStart)
                .background(
                    Brush.verticalGradient(
                        colors = listOf(Color.Transparent, Color.Black.copy(alpha = 0.75f))
                    )
                )
                .padding(horizontal = 8.dp, vertical = 6.dp),
        ) {
            Column {
                Text(
                    text = shortcut.name,
                    style = MaterialTheme.typography.bodySmall,
                    fontWeight = FontWeight.Bold,
                    color = Color.White,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                )
                // Android games have no container to name (their home is not one).
                if (!shortcut.container?.name.isNullOrEmpty() && !isAndroidTile) {
                    Text(
                        // A not-installed Xbox entry only sits in its container until it is downloaded.
                        text = if (xboxNotInstalled) "Not installed · Stream" else shortcut.container?.name ?: "",
                        fontSize = 10.sp,
                        color = Color.White.copy(alpha = 0.7f),
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                    )
                }
                // The Linux entry is the runtime's own tile, so it carries the runtime's state:
                // while an install runs, the same "Downloading 45% · about 2 min left" the Contents
                // tab shows, from the same source; otherwise a chip when a newer build is waiting.
                if (remember(shortcut) { LinuxShortcuts.isLinuxEntry(shortcut) }) {
                    val rt by LinuxRuntimeUpdate.state.collectAsState()
                    val linuxCtx = LocalContext.current
                    val linuxScope = rememberCoroutineScope()
                    // Ask the catalog once so the chip appears even when Contents was never opened.
                    LaunchedEffect(Unit) {
                        LinuxRuntimeUpdate.refreshInstalled(linuxCtx)
                        if (rt.available == null) {
                            val rel = withContext(Dispatchers.IO) { LinuxRuntimeInstaller.fetchRelease() }
                            LinuxRuntimeUpdate.setAvailable(rel)
                        }
                    }
                    if (rt.busy) {
                        Spacer(Modifier.height(3.dp))
                        Text(
                            text = LinuxRuntimeUpdate.line(rt),
                            fontSize = 10.sp,
                            color = Color.White,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                        )
                        LinearProgressIndicator(
                            progress = { if (rt.percent in 0..100) rt.percent / 100f else 0f },
                            modifier = Modifier.fillMaxWidth().height(3.dp).padding(top = 2.dp),
                        )
                    } else if (rt.updateAvailable) {
                        Spacer(Modifier.height(3.dp))
                        Row(
                            modifier = Modifier
                                .clip(RoundedCornerShape(4.dp))
                                .background(MaterialTheme.colorScheme.primary)
                                .clickable {
                                    linuxScope.launch { LinuxRuntimeUpdate.runInstall(linuxCtx) }
                                }
                                .padding(horizontal = 6.dp, vertical = 2.dp),
                            verticalAlignment = Alignment.CenterVertically,
                        ) {
                            Text(
                                text = "Update to ${rt.available}",
                                fontSize = 10.sp,
                                color = MaterialTheme.colorScheme.onPrimary,
                                maxLines = 1,
                            )
                        }
                    }
                }
            }
        }

        // Selection badge. Only while selecting — a permanent empty circle on every tile would
        // read as part of the artwork.
        if (selectionMode) {
            Box(
                modifier = Modifier
                    .align(Alignment.TopStart)
                    .padding(6.dp)
                    .size(22.dp)
                    .clip(CircleShape)
                    .background(
                        if (selected) DangerRed
                        else androidx.compose.ui.graphics.Color.Black.copy(alpha = 0.55f)
                    ),
                contentAlignment = Alignment.Center,
            ) {
                if (selected) {
                    Icon(
                        Icons.Filled.Check,
                        contentDescription = null,
                        tint = androidx.compose.ui.graphics.Color.White,
                        modifier = Modifier.size(15.dp),
                    )
                }
            }
        }

        // Long-press context menu
        ScrollingDropdownMenu(
            expanded = menuExpanded,
            onDismissRequest = { menuExpanded = false },
        ) {
            if (onSettings != null) {
                DropdownMenuItem(text = { Text("Settings") }, leadingIcon = { Icon(Icons.Filled.Settings, null) }, onClick = { menuExpanded = false; onSettings() })
                MenuItemDivider()
            }
            DropdownMenuItem(text = { Text("Remove") }, leadingIcon = { Icon(Icons.Filled.Delete, null) }, onClick = { menuExpanded = false; onRemove() })
            if (onClone != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Clone to container") }, leadingIcon = { Icon(Icons.Filled.ContentCopy, null) }, onClick = { menuExpanded = false; onClone() })
            }
            if (onCopyToDriveC != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Copy to Drive C…") }, leadingIcon = { Icon(Icons.Filled.DriveFileMove, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onCopyToDriveC() })
            }
            if (onChangeExe != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Change executable…") }, leadingIcon = { Icon(Icons.Filled.SwapHoriz, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onChangeExe() })
            }
            MenuItemDivider()
            DropdownMenuItem(enabled = installed, text = { Text("Add to home screen") }, leadingIcon = { Icon(Icons.Filled.AddToHomeScreen, null) }, onClick = { menuExpanded = false; onAddToHome() })
            if (onExport != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Export") }, leadingIcon = { Icon(Icons.Filled.Upload, null) }, onClick = { menuExpanded = false; onExport() })
            }
            MenuItemDivider()
            DropdownMenuItem(text = { Text("Game Details") }, leadingIcon = { Icon(Icons.Filled.Edit, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onGameDetails() })
            // Steam-origin only — opens the Save Manager focused on this game.
            if (onCloudSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Cloud Saves") }, leadingIcon = { Icon(Icons.Filled.CloudSync, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onCloudSaves() })
            }
            // Custom-import games only — local save backup/restore (the non-Steam equivalent).
            if (onBackupSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Back up saves") }, leadingIcon = { Icon(Icons.Filled.Archive, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onBackupSaves() })
            }
            if (onRestoreSaves != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Restore saves") }, leadingIcon = { Icon(Icons.Filled.Unarchive, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onRestoreSaves() })
            }
            MenuItemDivider()
            DropdownMenuItem(text = { Text("Scrape cover") }, leadingIcon = { Icon(Icons.Filled.Search, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onScrapeCover() })
            if (onCommunityConfigs != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("Community configs") }, leadingIcon = { Icon(Icons.Filled.Public, null, tint = MaterialTheme.colorScheme.primary) }, onClick = { menuExpanded = false; onCommunityConfigs() })
            }
            if (onViewLogs != null) {
                MenuItemDivider()
                DropdownMenuItem(enabled = installed, text = { Text("View logs") }, leadingIcon = { Icon(Icons.Filled.Description, null) }, onClick = { menuExpanded = false; onViewLogs() })
            }
            if (onShareLogs != null) {
                DropdownMenuItem(enabled = installed, text = { Text("Share logs") }, leadingIcon = { Icon(Icons.Filled.Share, null) }, onClick = { menuExpanded = false; onShareLogs() })
            }
            MenuItemDivider()
            DropdownMenuItem(enabled = installed, text = { Text("Properties") }, leadingIcon = { Icon(Icons.Filled.Info, null) }, onClick = { menuExpanded = false; onProperties() })
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
/**
 * "Edit Game" details editor — a full-screen dialog (matching [ShortcutSettingsDialogScreen]'s idiom)
 * that lets the user set a shortcut's name + link it to a Steam app and accumulate editorial details
 * (genres, description, release year, metacritic) shown on the launch overlay. Ported from the
 * BannersComponentInjector `GameEditSheet`, adapted to this app's shortcut/extras model.
 *
 * Save is best-effort and entirely off the main thread: renames the shortcut if the name changed
 * (via [ExeShortcutImporter.renameShortcutFiles], which moves cover/icon too), writes the detail
 * extras ([GameDetails.writeTo]), and re-applies the Steam cover for the linked appId ([applySteamCover]).
 * Nothing here throws to the caller. Seeded via remember(shortcut) so re-opening for a different game
 * reseeds cleanly (the compose-state "key on the config" rule).
 */
@Composable
private fun GameDetailsSheet(
    shortcut: Shortcut,
    onDismiss: () -> Unit,
    onSaved: () -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val container = shortcut.container

    // Seed all editable state from the shortcut's current on-disk details (keyed on shortcut).
    val initial = remember(shortcut) { GameDetails.from(shortcut) }
    var nameField by remember(shortcut) { mutableStateOf(shortcut.name) }
    var genresField by remember(shortcut) { mutableStateOf(initial.genres.joinToString(", ")) }
    var descField by remember(shortcut) { mutableStateOf(initial.description ?: "") }
    var yearField by remember(shortcut) { mutableStateOf(initial.releaseYear ?: "") }
    var metaField by remember(shortcut) { mutableStateOf(initial.metacritic?.toString() ?: "") }
    var linkedAppId by remember(shortcut) { mutableStateOf(initial.steamAppId) }

    var searchResults by remember(shortcut) { mutableStateOf<List<SteamStoreSearch.SteamSuggestion>>(emptyList()) }
    var searching by remember(shortcut) { mutableStateOf(false) }
    var searchError by remember(shortcut) { mutableStateOf<String?>(null) }
    var filling by remember(shortcut) { mutableStateOf(false) }
    var saving by remember(shortcut) { mutableStateOf(false) }

    // Game art: an image the user picked (in-app file manager), or a reset back to Steam's. A picked
    // image is marked on the shortcut (coverSource=user) so later saves don't swap Steam's art over it.
    val userArt = remember(shortcut) { shortcut.getExtra("coverSource", "") == "user" }
    val currentArt = remember(shortcut) { shortcut.customCoverArtPath?.takeIf { File(it).isFile } }
    var pickedArt by remember(shortcut) { mutableStateOf<String?>(null) }
    var useSteamArt by remember(shortcut) { mutableStateOf(false) }
    var showArtPicker by remember(shortcut) { mutableStateOf(false) }
    val artPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode == android.app.Activity.RESULT_OK) {
            InAppFilePicker.pickedPath(result.data)?.let { pickedArt = it; useSteamArt = false }
        }
    }

    fun doSearch() {
        val query = nameField.trim()
        if (query.isEmpty()) return
        searching = true
        searchError = null
        searchResults = emptyList()
        scope.launch(Dispatchers.IO) {
            val results = SteamStoreSearch.searchByName(query)
            withContext(Dispatchers.Main) {
                searchResults = results
                if (results.isEmpty()) searchError = "No results found for \"$query\""
                searching = false
            }
        }
    }

    // Tapping a result auto-fills every field from Steam and links the appId. If the details fetch
    // fails (network), we still link the appId so the cover applies and the user can fill fields by hand.
    fun fillFromSteam(appId: Int, keepName: Boolean = false) {
        filling = true
        searchResults = emptyList()
        scope.launch(Dispatchers.IO) {
            val info = SteamStoreSearch.fetchDetails(appId)
            withContext(Dispatchers.Main) {
                if (info != null) {
                    if (!keepName) nameField = info.name
                    genresField = info.genres.joinToString(", ")
                    descField = info.shortDescription ?: ""
                    yearField = info.releaseYear ?: ""
                    metaField = info.metacritic?.toString() ?: ""
                }
                linkedAppId = appId
                filling = false
            }
        }
    }

    // A game already linked to a Steam app opens filled in: its empty details come from the store
    // (the name is left as it is).
    LaunchedEffect(shortcut) {
        val id = initial.steamAppId
        if (id != null && !initial.hasDisplayableDetails()) fillFromSteam(id, keepName = true)
    }

    fun save() {
        if (saving) return
        saving = true
        val oldBase = shortcut.name
        val newBase = nameField.replace(Regex("""[\\/:*?"<>|]"""), "_").trim()
        val genres = genresField.split(",").map { it.trim() }.filter { it.isNotBlank() }
        val metacritic = metaField.trim().toIntOrNull()?.takeIf { it in 1..100 }
        val year = yearField.trim().takeIf { it.isNotBlank() }
        val desc = descField.trim().takeIf { it.isNotBlank() }
        val appId = linkedAppId
        scope.launch(Dispatchers.IO) {
            try {
                // 1. Rename if the name changed (moves .desktop/.lnk + icon + cover, rewrites extras).
                var base = oldBase
                if (newBase.isNotBlank() && newBase != oldBase &&
                    ExeShortcutImporter.renameShortcutFiles(container, oldBase, newBase)
                ) {
                    base = newBase
                }
                val file = File(container.getDesktopDir(), "$base.desktop")
                if (file.isFile) {
                    // 2. Persist the editorial details (steamAppId included / cleared on unlink).
                    GameDetails(
                        steamAppId = appId,
                        genres = genres,
                        description = desc,
                        releaseYear = year,
                        metacritic = metacritic,
                    ).writeTo(Shortcut(container, file))
                    // 3. Game art: the image the user picked; else the Steam cover for the linked appId
                    //    (re-reads disk, so the detail extras written in step 2 are preserved) - but
                    //    not over an image the user picked before, unless they relinked or asked for
                    //    Steam's art back.
                    val picked = pickedArt
                    if (picked != null) {
                        loadPickedArt(picked)?.let { bmp ->
                            val sc = Shortcut(container, file)
                            sc.putExtra("coverSource", "user")
                            sc.saveCustomCoverArt(bmp)
                            container.getIconsDir(64)?.let { icons ->
                                if (!icons.exists()) icons.mkdirs()
                                FileUtils.saveBitmapToFile(bmp, File(icons, "$base.png"))
                            }
                        }
                    } else if (appId != null && appId > 0 && (!userArt || useSteamArt || appId != initial.steamAppId)) {
                        Shortcut(container, file).apply { putExtra("coverSource", null); saveData() }
                        applySteamCover(container, base, appId)
                    }
                }
            } catch (_: Exception) {
                // Best-effort — never crash the shortcuts screen on a save.
            }
            withContext(Dispatchers.Main) {
                saving = false
                onSaved()
                onDismiss()
            }
        }
    }

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        DeckDialogBars()
        DeckDialogScaled {
            // The art picker opens from inside this dialog's window: a sheet from outside it would sit
            // under the full-screen dialog, out of sight.
            if (showArtPicker) {
                GameArtPickerSheet(
                    steamAppId = linkedAppId,
                    name = nameField.ifBlank { shortcut.name },
                    onPick = { url -> pickedArt = url; useSteamArt = false; showArtPicker = false },
                    onPickFile = {
                        showArtPicker = false
                        artPicker.launch(InAppFilePicker.buildIntent(context, InAppFilePicker.IMAGES, "Select game art"))
                    },
                    onDismiss = { showArtPicker = false },
                )
            }
            Surface(modifier = Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
                Column(modifier = Modifier.fillMaxSize()) {
                    // Header: Close · title · Save.
                    Row(
                        modifier = Modifier
                            .fillMaxWidth()
                            .background(MaterialTheme.colorScheme.surfaceVariant)
                            .padding(horizontal = 8.dp, vertical = 6.dp),
                        verticalAlignment = Alignment.CenterVertically,
                    ) {
                        IconButton(onClick = onDismiss) {
                            Icon(Icons.Default.Close, contentDescription = "Cancel", tint = OnSurface)
                        }
                        Text(
                            text = "Edit Game",
                            style = MaterialTheme.typography.titleMedium,
                            fontWeight = FontWeight.Bold,
                            color = OnSurface,
                            maxLines = 1,
                            overflow = TextOverflow.Ellipsis,
                            modifier = Modifier.weight(1f),
                        )
                        TextButton(onClick = { save() }, enabled = !saving) {
                            if (saving) {
                                CircularProgressIndicator(modifier = Modifier.size(16.dp), strokeWidth = 2.dp)
                            } else {
                                Text("Save", fontWeight = FontWeight.Bold, color = MaterialTheme.colorScheme.primary)
                            }
                        }
                    }
                    Divider(color = DividerColor)

                    Column(
                        modifier = Modifier
                            .fillMaxSize()
                            .verticalScroll(rememberScrollState())
                            .padding(horizontal = 16.dp, vertical = 12.dp),
                        verticalArrangement = Arrangement.spacedBy(10.dp),
                    ) {
                        // Header: the game's art beside its name. Tapping the art picks an image (in-app
                        // file manager); the name field searches Steam from its trailing icon.
                        Row(verticalAlignment = Alignment.Top, horizontalArrangement = Arrangement.spacedBy(14.dp)) {
                            val shown = pickedArt ?: currentArt.takeIf { !useSteamArt }
                            Box(
                                modifier = Modifier
                                    .size(width = 84.dp, height = 120.dp)
                                    .clip(RoundedCornerShape(8.dp))
                                    .background(SurfaceVariant)
                                    .clickable { showArtPicker = true },
                                contentAlignment = Alignment.Center,
                            ) {
                                val model: Any? = shown?.let { if (it.startsWith("http")) it else File(it) }
                                    ?: linkedAppId?.let { SteamStoreSearch.coverUrl(it) }
                                if (model != null) {
                                    SubcomposeAsyncImage(
                                        model = ImageRequest.Builder(context).data(model).memoryCachePolicy(CachePolicy.DISABLED).build(),
                                        contentDescription = "Game art",
                                        contentScale = ContentScale.Crop,
                                        modifier = Modifier.fillMaxSize(),
                                    )
                                } else {
                                    Text("Tap to\nadd art", fontSize = 11.sp, color = OnSurfaceVariant, textAlign = TextAlign.Center)
                                }
                            }
                            Column(modifier = Modifier.weight(1f), verticalArrangement = Arrangement.spacedBy(4.dp)) {
                                OutlinedTextField(
                                    value = nameField,
                                    onValueChange = { nameField = it; searchResults = emptyList(); searchError = null },
                                    label = { Text("Name") },
                                    singleLine = true,
                                    modifier = Modifier.fillMaxWidth(),
                                    trailingIcon = {
                                        if (searching) {
                                            CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                                        } else {
                                            IconButton(onClick = { doSearch() }, enabled = nameField.isNotBlank()) {
                                                Icon(Icons.Default.Search, contentDescription = "Search Steam")
                                            }
                                        }
                                    },
                                )
                                // Steam link, in one line.
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    val id = linkedAppId
                                    if (id != null) {
                                        Text("Steam app $id", fontSize = 12.sp, fontWeight = FontWeight.SemiBold, color = MaterialTheme.colorScheme.primary)
                                        Text("  ·  ", fontSize = 12.sp, color = OnSurfaceVariant)
                                        Text(
                                            "Unlink",
                                            fontSize = 12.sp,
                                            color = MaterialTheme.colorScheme.error,
                                            modifier = Modifier.clickable { linkedAppId = null },
                                        )
                                    } else {
                                        Text("Not linked to Steam", fontSize = 12.sp, color = OnSurfaceVariant)
                                    }
                                    if (filling) {
                                        Spacer(Modifier.width(8.dp))
                                        CircularProgressIndicator(modifier = Modifier.size(12.dp), strokeWidth = 1.5.dp)
                                    }
                                }
                                // Art actions, in one line.
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    Text(
                                        "Change art",
                                        fontSize = 12.sp,
                                        color = MaterialTheme.colorScheme.primary,
                                        modifier = Modifier.clickable { showArtPicker = true },
                                    )
                                    if (linkedAppId != null && (pickedArt != null || (userArt && !useSteamArt))) {
                                        Text("  ·  ", fontSize = 12.sp, color = OnSurfaceVariant)
                                        Text(
                                            "Use Steam art",
                                            fontSize = 12.sp,
                                            color = MaterialTheme.colorScheme.primary,
                                            modifier = Modifier.clickable { pickedArt = null; useSteamArt = true },
                                        )
                                    }
                                }
                                when {
                                    pickedArt != null -> Text(
                                        if (pickedArt!!.startsWith("http")) "New art is applied on Save" else File(pickedArt!!).name,
                                        fontSize = 11.sp, color = OnSurfaceVariant, maxLines = 1, overflow = TextOverflow.Ellipsis,
                                    )
                                    useSteamArt -> Text("Steam's art is applied on Save", fontSize = 11.sp, color = OnSurfaceVariant)
                                }
                            }
                        }

                        searchError?.let { Text(it, fontSize = 12.sp, color = MaterialTheme.colorScheme.error) }
                        if (searchResults.isNotEmpty()) {
                            Text("Tap a result to auto-fill all fields:", fontSize = 11.sp, color = OnSurfaceVariant)
                            searchResults.forEach { hit ->
                                Row(
                                    modifier = Modifier
                                        .fillMaxWidth()
                                        .clip(RoundedCornerShape(8.dp))
                                        .clickable { fillFromSteam(hit.appId) }
                                        .padding(vertical = 6.dp),
                                    verticalAlignment = Alignment.CenterVertically,
                                    horizontalArrangement = Arrangement.spacedBy(10.dp),
                                ) {
                                    SteamResultThumbnail(hit.appId)
                                    Column(modifier = Modifier.weight(1f)) {
                                        Text(hit.name, fontSize = 14.sp, maxLines = 1, overflow = TextOverflow.Ellipsis)
                                        Text("App ID: ${hit.appId}", fontSize = 11.sp, color = OnSurfaceVariant)
                                    }
                                }
                            }
                        }

                        Divider(color = DividerColor)

                        Text("DETAILS", fontSize = 11.sp, fontWeight = FontWeight.SemiBold, letterSpacing = 1.sp, color = OnSurfaceVariant)
                        OutlinedTextField(
                            value = genresField,
                            onValueChange = { genresField = it },
                            label = { Text("Genres") },
                            placeholder = { Text("Action, RPG, Strategy") },
                            singleLine = true,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                            OutlinedTextField(
                                value = yearField,
                                onValueChange = { if (it.length <= 4) yearField = it.filter { c -> c.isDigit() } },
                                label = { Text("Release year") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                                modifier = Modifier.weight(1f),
                            )
                            OutlinedTextField(
                                value = metaField,
                                onValueChange = { if (it.length <= 3) metaField = it.filter { c -> c.isDigit() } },
                                label = { Text("Metacritic") },
                                placeholder = { Text("1–100") },
                                singleLine = true,
                                keyboardOptions = KeyboardOptions(keyboardType = KeyboardType.Number),
                                modifier = Modifier.weight(1f),
                            )
                        }
                        OutlinedTextField(
                            value = descField,
                            onValueChange = { descField = it },
                            label = { Text("Description") },
                            minLines = 3,
                            maxLines = 6,
                            modifier = Modifier.fillMaxWidth(),
                        )
                        Text(
                            "Shown on the game's launch screen. Genres are comma-separated; leave Metacritic blank to hide it.",
                            fontSize = 11.sp,
                            color = OnSurfaceVariant,
                        )
                    }
                }
            }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// internal (not private) so the Big Picture screen can reuse the exact same shortcut editor dialog.
// ─────────────────────────────────────────────────────────────────────────────
// Controller / D-pad navigation for the Shortcut editor. Same MANUAL, single-root model as Big
// Picture's GameCommunitySheet / CommunityCatalogBrowser: ONE focusable root owns the keys; a per-frame
// ORDERED id list (`dpadIds`, rebuilt in the dialog body from current visibility so conditional rows
// survive) drives Up/Down; each control publishes its A / Left / Right actions into [actions] via a
// SideEffect so they always reflect current state (only the FOCUSED control's action is ever invoked,
// and every control re-publishes whenever the focus id changes because it reads it). Inert for touch:
// [focusedId] is null until the first D-pad key, and every control keeps its own onClick/onValueChange.
private class ControlActions(
    val activate: () -> Unit = {},
    val onLeft: (() -> Unit)? = null,
    val onRight: (() -> Unit)? = null,
)

private class SettingsDpad {
    var focusedId by mutableStateOf<String?>(null)
    var openId by mutableStateOf<String?>(null)      // the dropdown whose menu is open (sub-nav target)
    var menuIndex by mutableStateOf(0)
    var imeFieldId by mutableStateOf<String?>(null)  // a text field currently holding IME focus
    var menuOptions: List<String> = emptyList()
    var menuOnSelect: (String) -> Unit = {}
    val actions = HashMap<String, ControlActions>()
    val rootFocus = FocusRequester()
    // Previous/next section with wrap-around, published by [DpTabs]; L1/R1 call it from anywhere.
    var tabStep: ((Int) -> Unit)? = null

    fun isFocused(id: String) = focusedId == id
    fun openMenu(id: String, options: List<String>, selected: String, onSelect: (String) -> Unit) {
        openId = id; menuOptions = options; menuOnSelect = onSelect
        menuIndex = options.indexOf(selected).coerceAtLeast(0)
    }
    fun closeMenu() { openId = null }
}

// Root key handler for the whole editor window (placed on the dialog Surface). Consumes ONLY the
// DPAD / A / B keys and returns false otherwise, so phone touch, scrolling and the soft keyboard are
// unaffected. [ids] is a lambda so the handler always reads the freshest ordered id list.
private fun Modifier.settingsDpad(dp: SettingsDpad, ids: () -> List<String>, onDismiss: () -> Unit): Modifier =
    this
        .focusRequester(dp.rootFocus)
        .focusable()
        .onPreviewKeyEvent { ev ->
            if (ev.type != KeyEventType.KeyDown) return@onPreviewKeyEvent false
            // A focused text field owns the keys (its own on-field handler does B / close-keyboard).
            if (dp.imeFieldId != null) return@onPreviewKeyEvent false
            // Open dropdown → its options get Up/Down + A(select) + B(close JUST the menu).
            if (dp.openId != null) {
                return@onPreviewKeyEvent when (ev.key) {
                    Key.DirectionUp -> { if (dp.menuIndex > 0) dp.menuIndex--; true }
                    Key.DirectionDown -> { if (dp.menuIndex < dp.menuOptions.lastIndex) dp.menuIndex++; true }
                    Key.ButtonA, Key.Enter, Key.DirectionCenter -> {
                        dp.menuOptions.getOrNull(dp.menuIndex)?.let(dp.menuOnSelect); dp.closeMenu(); true
                    }
                    Key.ButtonB, Key.Back -> { dp.closeMenu(); true }
                    Key.DirectionLeft, Key.DirectionRight -> true
                    else -> false
                }
            }
            val order = ids()
            val idx = order.indexOf(dp.focusedId)
            when (ev.key) {
                Key.DirectionUp -> { dp.focusedId = if (idx <= 0) order.firstOrNull() else order[idx - 1]; true }
                Key.DirectionDown -> { dp.focusedId = when { idx < 0 -> order.firstOrNull(); idx < order.lastIndex -> order[idx + 1]; else -> order.getOrNull(idx) }; true }
                Key.DirectionLeft -> { dp.focusedId?.takeIf { it in order }?.let { dp.actions[it]?.onLeft?.invoke() }; true }
                Key.DirectionRight -> { dp.focusedId?.takeIf { it in order }?.let { dp.actions[it]?.onRight?.invoke() }; true }
                Key.ButtonA, Key.Enter, Key.DirectionCenter -> { dp.focusedId?.takeIf { it in order }?.let { dp.actions[it]?.activate?.invoke() }; true }
                Key.ButtonB, Key.Back -> { onDismiss(); true }
                // Shoulder buttons switch sections from anywhere (the landscape rail is otherwise
                // only reachable at the very end of the D-pad order).
                Key.ButtonL1 -> { dp.tabStep?.invoke(-1); true }
                Key.ButtonR1 -> { dp.tabStep?.invoke(1); true }
                else -> false
            }
        }

// Scrolls the focused control into view as the D-pad cursor moves down/up past the fold. The editor's
// body is one verticalScroll Column, which acts as the bring-into-view responder, so requesting it on the
// focused control makes the Column follow the highlight. Keyed on this control's own focused state so it
// only fires on the frame it gains focus.
@OptIn(ExperimentalFoundationApi::class)
@Composable
private fun Modifier.dpadBringIntoView(dp: SettingsDpad, id: String): Modifier {
    val requester = remember { BringIntoViewRequester() }
    val focused = dp.focusedId == id
    LaunchedEffect(focused) { if (focused) runCatching { requester.bringIntoView() } }
    return this.bringIntoViewRequester(requester)
}

// ── Per-control wrappers. Each publishes its action(s) via SideEffect and renders with the focus
// highlight. `onLeftId`/`onRightId` move focus to a laterally-adjacent sibling (custom W|H, gfx
// driver|wrapper button, Cancel|OK). ──
@Composable
private fun DpField(
    dp: SettingsDpad, id: String, value: String, onValueChange: (String) -> Unit, label: String,
    modifier: Modifier = Modifier, singleLine: Boolean = false, onLeftId: String? = null, onRightId: String? = null,
) {
    val fr = remember { FocusRequester() }
    val keyboard = LocalSoftwareKeyboardController.current
    SideEffect {
        dp.actions[id] = ControlActions(
            activate = { runCatching { fr.requestFocus() }; keyboard?.show() },
            onLeft = onLeftId?.let { target -> { dp.focusedId = target } },
            onRight = onRightId?.let { target -> { dp.focusedId = target } },
        )
    }
    OutlinedTextField(
        value = value, onValueChange = onValueChange, label = { Text(label) }, singleLine = singleLine,
        modifier = modifier
            .dpadBringIntoView(dp, id)
            .focusRequester(fr)
            .onFocusChanged { st -> if (st.isFocused) dp.imeFieldId = id else if (dp.imeFieldId == id) dp.imeFieldId = null }
            .then(if (dp.isFocused(id)) Modifier.border(2.dp, MaterialTheme.colorScheme.primary, MaterialTheme.shapes.extraSmall) else Modifier)
            // On-field B fallback: first B closes the keyboard and hands focus back to the root.
            .onPreviewKeyEvent { ev ->
                if (ev.type == KeyEventType.KeyDown && (ev.key == Key.Back || ev.key == Key.ButtonB)) {
                    keyboard?.hide(); runCatching { dp.rootFocus.requestFocus() }; dp.imeFieldId = null; true
                } else false
            },
    )
}

@Composable
private fun DpDrop(
    dp: SettingsDpad, id: String, label: String, options: List<String>, selected: String, onSelect: (String) -> Unit,
    enabled: Boolean = true, disabledOptions: Set<String> = emptySet(), modifier: Modifier = Modifier,
    onLeftId: String? = null, onRightId: String? = null,
) {
    SideEffect {
        dp.actions[id] = ControlActions(
            activate = { if (enabled) dp.openMenu(id, options, selected, onSelect) },
            onLeft = onLeftId?.let { target -> { dp.focusedId = target } },
            onRight = onRightId?.let { target -> { dp.focusedId = target } },
        )
    }
    LabeledDropdown(
        label = label, options = options, selectedOption = selected, onSelect = onSelect,
        enabled = enabled, disabledOptions = disabledOptions, modifier = modifier.dpadBringIntoView(dp, id),
        focused = dp.isFocused(id),
        expandedOverride = dp.openId == id,
        onExpandedChange = { want -> if (want) dp.openMenu(id, options, selected, onSelect) else dp.closeMenu() },
        highlightedIndex = if (dp.openId == id) dp.menuIndex else -1,
    )
}

// A per-game override row: "Use container default (<its value>)" first, then [labels] (index-matched
// with [values]); picking the first clears the game's own value (""), so the game follows its container.
@Composable
private fun OverrideDrop(
    dp: SettingsDpad, id: String, label: String, containerLabel: String,
    values: List<String>, labels: List<String>, selected: String, onSelect: (String) -> Unit,
    helpRes: Int, enabled: Boolean = true, onHelp: (Int) -> Unit,
) {
    val allValues = listOf("") + values
    val allLabels = listOf("Use container default ($containerLabel)") + labels
    Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
        DpDrop(
            dp, id,
            label = label,
            options = allLabels,
            selected = allLabels[allValues.indexOf(selected).coerceAtLeast(0)],
            onSelect = { opt -> onSelect(allValues[allLabels.indexOf(opt).coerceAtLeast(0)]) },
            enabled = enabled,
            modifier = Modifier.weight(1f)
        )
        IconButton(onClick = { onHelp(helpRes) }) {
            Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
        }
    }
}

@Composable
private fun DpSwitch(dp: SettingsDpad, id: String, checked: Boolean, onCheckedChange: (Boolean) -> Unit, enabled: Boolean = true) {
    SideEffect { dp.actions[id] = ControlActions(activate = { if (enabled) onCheckedChange(!checked) }) }
    DpadHighlight(focused = dp.isFocused(id), modifier = Modifier.dpadBringIntoView(dp, id)) { Switch(checked = checked, onCheckedChange = onCheckedChange, enabled = enabled) }
}

@Composable
private fun DpCheck(dp: SettingsDpad, id: String, checked: Boolean, onCheckedChange: (Boolean) -> Unit) {
    SideEffect { dp.actions[id] = ControlActions(activate = { onCheckedChange(!checked) }) }
    DpadHighlight(focused = dp.isFocused(id), modifier = Modifier.dpadBringIntoView(dp, id)) { Checkbox(checked = checked, onCheckedChange = onCheckedChange) }
}

/**
 * Game settings > General > Mods (core.GameMods): the mods this game's EXE can take, each one's per-game
 * switch (off by default), Special K's DLL name ("" = picked from the EXE) and a program to start with the
 * game (GameMods.EXTRA_START_WITH, a Windows path; "" = none). Switching a mod on
 * downloads it from its release if this device does not have it yet; switching it off removes the file we
 * placed in the game folder right away (GameMods.remove, for Special K also its logs; the launch does the
 * same). Lives outside the settings screen (D8 8.8.18 crashed dexing it with state inline).
 */
internal class GameModsSetting(
    val mods: List<GameMods.Mod>, val machine: Int, val imports: Set<String>,
    initialOn: Map<String, Boolean>, initialSkDll: String, initialStartWith: String,
    private val gameDir: File?,
) {
    val on = mutableStateMapOf<String, Boolean>().apply { putAll(initialOn) }
    var skDll by mutableStateOf(initialSkDll)
    var startWith by mutableStateOf(initialStartWith)
    /** Per mod id: "" or a short download state ("40 %", "ready", "download failed"). */
    val status = mutableStateMapOf<String, String>()
    private val main = android.os.Handler(android.os.Looper.getMainLooper())

    fun write(putExtra: (String, String?) -> Unit) {
        for (m in mods) putExtra(m.extra, if (on[m.id] == true) "1" else null)
        if (GameMods.SPECIAL_K in mods) putExtra(GameMods.EXTRA_SPECIALK_DLL, skDll.ifEmpty { null })
        putExtra(GameMods.EXTRA_START_WITH, startWith.trim().ifEmpty { null })
    }

    fun nextSkDll() {
        val names = listOf("") + GameMods.SPECIALK_DLLS
        skDll = names[(names.indexOf(skDll).coerceAtLeast(0) + 1) % names.size]
    }

    fun removeNow(mod: GameMods.Mod) {
        val dir = gameDir ?: return
        Thread {
            try {
                GameMods.remove(dir, mod)?.let { android.util.Log.i("GameMods", "${mod.name} off: $it") }
            } catch (e: Exception) {
                android.util.Log.w("GameMods", "${mod.name} off: remove failed", e)
            }
        }.apply { isDaemon = true }.start()
    }

    fun download(filesDir: File, mod: GameMods.Mod) {
        val asset = GameMods.asset(mod, machine) ?: return
        if (GameModCache.cached(filesDir, asset) != null) { status[mod.id] = ""; return }
        status[mod.id] = "0 %"
        Thread {
            val done = try {
                GameModCache.get(filesDir, asset) { f -> main.post { status[mod.id] = "${(f * 100).toInt()} %" } }
                "ready"
            } catch (e: Exception) {
                "download failed"
            }
            main.post { status[mod.id] = done }
        }.apply { isDaemon = true }.start()
    }
}

@Composable
internal fun rememberGameModsSetting(shortcut: Shortcut): GameModsSetting = remember(shortcut) {
    val exe = runCatching { WinePath.resolveAndroidPath(shortcut.container, shortcut.path) }.getOrNull()
    val machine = GameMods.peMachine(exe)
    val mods = GameMods.ALL.filter { GameMods.supports(it, shortcut.path, machine) }
    val imports = if (GameMods.SPECIAL_K in mods) GameMods.peImports(exe) else emptySet()
    // Same folder the launch uses (XServerDisplayActivity.gameExeFolders).
    val dir = if (shortcut.path == null || shortcut.path.endsWith(".lnk")) null else runCatching {
        WinePath.resolveAndroidPath(shortcut.container, FileUtils.getDirname(shortcut.path))
    }.getOrNull()?.takeIf { it.isDirectory }
    GameModsSetting(
        mods, machine, imports,
        GameMods.ALL.associate { it.id to (shortcut.getExtra(it.extra) == "1") },
        shortcut.getExtra(GameMods.EXTRA_SPECIALK_DLL) ?: "",
        shortcut.getExtra(GameMods.EXTRA_START_WITH) ?: "",
        dir,
    )
}

@Composable
private fun GameModsRow(dp: SettingsDpad, setting: GameModsSetting) {
    var open by remember { mutableStateOf(false) }
    val enabled = (setting.mods.filter { setting.on[it.id] == true }.map { it.name } +
        listOfNotNull(setting.startWith.trim().substringAfterLast('\\').ifEmpty { null })).joinToString()
    DpButton(dp, "mods", onActivate = { open = true }) {
        OutlinedButton(onClick = { open = true }) { Text(if (enabled.isEmpty()) "Mods" else "Mods: $enabled") }
    }
    if (open) GameModsDialog(setting) { open = false }
}

@Composable
private fun GameModsDialog(setting: GameModsSetting, onDismiss: () -> Unit) {
    val filesDir = LocalContext.current.filesDir
    OutlinedAlertDialog(
        onDismissRequest = onDismiss,
        title = { Text("Mods") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                for (mod in setting.mods) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        Switch(
                            checked = setting.on[mod.id] == true,
                            onCheckedChange = { checked ->
                                setting.on[mod.id] = checked
                                if (checked) setting.download(filesDir, mod) else setting.removeNow(mod)
                            },
                        )
                        Spacer(Modifier.width(12.dp))
                        Text(mod.name, modifier = Modifier.weight(1f))
                        val state = setting.status[mod.id].orEmpty()
                        if (state.isNotEmpty()) {
                            Text(
                                state, style = MaterialTheme.typography.bodySmall,
                                color = if (state == "download failed") MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                    if (mod === GameMods.SPECIAL_K && setting.on[mod.id] == true) {
                        val auto = GameMods.targetDll(mod, "", setting.imports, setting.machine)
                        TextButton(onClick = { setting.nextSkDll() }) {
                            Text(if (setting.skDll.isEmpty()) "$auto (auto)" else setting.skDll)
                        }
                    }
                }
                OutlinedTextField(
                    value = setting.startWith,
                    onValueChange = { setting.startWith = it },
                    label = { Text("Start with the game") },
                    placeholder = { Text("F:\\Trainers\\Trainer.exe") },
                    singleLine = true,
                    modifier = Modifier.fillMaxWidth(),
                )
            }
        },
        confirmButton = { TextButton(onClick = onDismiss) { Text("Done") } },
    )
}

// Labels for the six root perf keys (extraData name -> display label), matching PerfRootApplier.KEY_*.
private val ROOT_PERF_LABELS = mapOf(
    "rootCpuGovernorPerf" to "CPU governor → performance",
    "rootCpuFreqLockMax" to "Lock CPU frequency to max",
    "rootAllCoresOnline" to "Keep all cores online",
    "rootGpuMaxClockLock" to "Lock GPU to max clock",
    "rootThermalDisable" to "Disable thermal throttling",
    "rootFanMax" to "Fan to maximum",
)

/** Per-game override value to persist, or null (clear the extra) when it equals the global default. */
internal fun perfExtraOrNull(value: Boolean, global: Boolean): String? =
    if (value == global) null else if (value) "1" else "0"

/** A per-game perf toggle row with an override/inherit indicator and a per-toggle Reset. */
@Composable
private fun PerfEditRow(dp: SettingsDpad, id: String, label: String, checked: Boolean, global: Boolean, onChange: (Boolean) -> Unit) {
    val overridden = checked != global
    // Compact single-line row: switch + label, with a trailing state hint. Overridden → an accent
    // "Reset" tap; otherwise a faint "default" marker. (Full explanation lives in the section "?" help.)
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().padding(vertical = 1.dp)
    ) {
        DpSwitch(dp, id, checked = checked, onCheckedChange = onChange)
        Spacer(Modifier.width(8.dp))
        Text(label, fontSize = 13.sp, modifier = Modifier.weight(1f))
        if (overridden) Text(
            "● Reset", fontSize = 11.sp, color = MaterialTheme.colorScheme.primary,
            modifier = Modifier.clickable { onChange(global) }.padding(start = 8.dp)
        ) else Text(
            "default", fontSize = 10.sp, color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(start = 8.dp)
        )
    }
}

@Composable
private fun DpSlider(
    dp: SettingsDpad, id: String, value: Float, onValueChange: (Float) -> Unit,
    valueRange: ClosedFloatingPointRange<Float>, step: Float, steps: Int = 0, modifier: Modifier = Modifier,
) {
    SideEffect {
        dp.actions[id] = ControlActions(
            onLeft = { onValueChange((value - step).coerceIn(valueRange.start, valueRange.endInclusive)) },
            onRight = { onValueChange((value + step).coerceIn(valueRange.start, valueRange.endInclusive)) },
        )
    }
    DpadHighlight(focused = dp.isFocused(id), modifier = Modifier.dpadBringIntoView(dp, id)) {
        Slider(value = value, onValueChange = onValueChange, valueRange = valueRange, steps = steps, modifier = modifier)
    }
}

/** The Stick updates rate's − / + (ui.components.StickRateStepper); D-pad left / right step it too. */
@Composable
private fun DpStickRate(dp: SettingsDpad, id: String, pacing: StickPacing, onChange: (StickPacing) -> Unit) {
    SideEffect {
        dp.actions[id] = ControlActions(
            onLeft = { onChange(pacing.step(-1)) },
            onRight = { onChange(pacing.step(1)) },
        )
    }
    DpadHighlight(focused = dp.isFocused(id), modifier = Modifier.dpadBringIntoView(dp, id)) {
        StickRateStepper(pacing, onChange = onChange)
    }
}

@Composable
private fun DpButton(
    dp: SettingsDpad, id: String, onActivate: () -> Unit, modifier: Modifier = Modifier,
    onLeftId: String? = null, onRightId: String? = null, content: @Composable () -> Unit,
) {
    SideEffect {
        dp.actions[id] = ControlActions(
            activate = onActivate,
            onLeft = onLeftId?.let { target -> { dp.focusedId = target } },
            onRight = onRightId?.let { target -> { dp.focusedId = target } },
        )
    }
    DpadHighlight(focused = dp.isFocused(id), modifier = modifier.dpadBringIntoView(dp, id)) { content() }
}

/**
 * The game dialog's upscaler values: the game's own ([overridden]) or its container's while it has none. Any edit gives the
 * game its own values and "Use container settings" drops them; OK then stores them as NeuralScale.saveToShortcut /
 * clearShortcut would. Untouched, OK leaves the stored keys as they are (a game the Lab editor gave only some keeps those).
 */
private class NsDialogState(shortcut: Shortcut) {
    var overridden by mutableStateOf(com.winlator.star.core.neuralscale.NeuralScale.shortcutOverrides(shortcut))
    var settings by mutableStateOf(com.winlator.star.core.neuralscale.NeuralScale.settingsFor(shortcut.container, shortcut))
    var touched by mutableStateOf(false)
}

/** The upscaler block of the game dialog, in a function of its own: the General tab's lambda is at the JVM method size limit. */
@Composable
private fun ShortcutNeuralScaleSection(dp: SettingsDpad, ns: NsDialogState, shortcut: Shortcut) {
    val context = LocalContext.current
    val kit = remember(dp) { DpNsRows(dp) }
    SectionBox(stringResource(R.string.neuralscale_title)) {
        com.winlator.star.ui.neuralscale.NeuralScaleBlock(
            settings = ns.settings,
            onChange = { ns.settings = it; ns.overridden = true; ns.touched = true },
            kit = kit,
            text = remember(context) { com.winlator.star.ui.neuralscale.NsText.of(context) },
            override = com.winlator.star.ui.neuralscale.NsOverride(ns.overridden) {
                ns.overridden = false
                ns.touched = true
                ns.settings = com.winlator.star.core.neuralscale.NeuralScale.containerSettings(shortcut.container)
            },
            screenSize = remember(shortcut) { shortcut.getExtra("screenSize", shortcut.container.getScreenSize()) },
        )
    }
}

/** The upscaler block's rows with this editor's D-pad focus (ids from NeuralScaleUi.visibleIds). */
private class DpNsRows(private val dp: SettingsDpad) : com.winlator.star.ui.neuralscale.MaterialNsRows() {
    @Composable
    override fun SwitchControl(id: String, checked: Boolean, enabled: Boolean, onChange: (Boolean) -> Unit) =
        DpSwitch(dp, id, checked, onChange, enabled)

    @Composable
    override fun DropdownControl(id: String, label: String, labels: List<String>, selected: String, enabled: Boolean, onSelect: (String) -> Unit) =
        DpDrop(dp, id, label = label, options = labels, selected = selected, onSelect = onSelect, enabled = enabled, modifier = Modifier.fillMaxWidth())

    @Composable
    override fun SliderControl(id: String, value: Int, enabled: Boolean, onChange: (Int) -> Unit, onFinished: () -> Unit) =
        DpSlider(dp, id, value.toFloat(), { onChange(it.roundToInt().coerceIn(0, 100)) }, 0f..100f, step = 5f, modifier = Modifier.fillMaxWidth())

    @Composable
    override fun Action(id: String, label: String, enabled: Boolean, onClick: () -> Unit) =
        DpButton(dp, id, onActivate = { if (enabled) onClick() }) { OutlinedButton(onClick = onClick, enabled = enabled) { Text(label) } }
}

@Composable
private fun DpTabs(dp: SettingsDpad, id: String, selected: Int, count: Int, onSelect: (Int) -> Unit, content: @Composable () -> Unit) {
    SideEffect {
        dp.actions[id] = ControlActions(
            onLeft = { if (selected > 0) onSelect(selected - 1) },
            onRight = { if (selected < count - 1) onSelect(selected + 1) },
        )
        dp.tabStep = { step -> if (count > 0) onSelect(((selected + step) % count + count) % count) }
    }
    DpadHighlight(focused = dp.isFocused(id), modifier = Modifier.dpadBringIntoView(dp, id)) { content() }
}

/**
 * The "?" a Linux entry's rows get. It draws nothing unless [show], so the ordinary Windows form keeps
 * exactly the help buttons it already has — and, like every other "?" in this editor, it is not a
 * D-pad target, so it can never be focused whether the row beside it is drawn or not.
 */
@Composable
private fun LinuxHelp(show: Boolean, textResId: Int, onOpen: (Int) -> Unit) {
    if (!show) return
    IconButton(onClick = { onOpen(textResId) }) {
        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
    }
}

/** The game dialog's version lists: Box64 (WOWBox64 on arm64ec), FEXCore and Box64EC, built-in ones first. */
private fun translatorVersionLists(context: Context, cm: ContentsManager, arm64ec: Boolean): Triple<List<String>, List<String>, List<String>> {
    val res = context.resources
    fun installed(type: ContentProfile.ContentType) = (cm.getProfiles(type) ?: emptyList()).map {
        val n = ContentsManager.getEntryName(it)
        n.substring(n.indexOf('-') + 1)
    }
    val b64 = res.getStringArray(if (arm64ec) R.array.wowbox64_version_entries else R.array.box64_version_entries).toList() +
        installed(if (arm64ec) ContentProfile.ContentType.CONTENT_TYPE_WOWBOX64 else ContentProfile.ContentType.CONTENT_TYPE_BOX64)
    val fex = res.getStringArray(R.array.fexcore_version_entries).toList() + installed(ContentProfile.ContentType.CONTENT_TYPE_FEXCORE)
    return Triple(b64, fex, installed(ContentProfile.ContentType.CONTENT_TYPE_BOX64EC))
}

@Composable
internal fun ShortcutSettingsDialogScreen(
    shortcut: Shortcut,
    onDismiss: () -> Unit,
    // Non-null when the host can run the "Copy to Drive C" flow (the Games list). The Storage row's
    // "Move to Drive C" button calls this; it stays hidden for a game already on C:.
    onMoveToDriveC: (() -> Unit)? = null,
    // Non-null when the host can run the "Change executable" flow (the Games list). The Executable
    // row's "Change…" button calls this.
    onChangeExe: (() -> Unit)? = null,
    // Non-null when the host can run the move-to-container flow. The Container row's "Change…" button
    // stores pending edits, then calls this.
    onChangeContainer: (() -> Unit)? = null,
) {
    val context = LocalContext.current
    val res = context.resources
    // An Xbox entry not downloaded yet: its settings apply to the installed copy, so they are shown greyed out,
    // ignore touches, and OK stores nothing.
    val xboxNotInstalled = remember(shortcut) { com.winlator.star.store.xbox.XboxCloudShortcuts.isNotInstalled(shortcut) }
    // Controller / D-pad state for this editor (see the SettingsDpad model above).
    val dp = remember { SettingsDpad() }

    // Epic Online Services (EOS) auth — only relevant for Epic-origin shortcuts. Default ON.
    val isEpicShortcut = remember { shortcut.getExtra("storeSource") == "epic" }
    // An entry the Linux runtime owns (the Steam client and the games it starts). Nothing below the
    // gamescope session's proot reads the Wine half of this editor - no prefix, no wineserver, no
    // dxwrapper, no guest launcher exist there (XServerDisplayActivity.setupLinuxSession) - so those
    // rows are conditioned off rather than shown as settings that quietly do nothing. Stored values
    // are never touched: an entry converted either way keeps whatever it had.
    val isLinuxEntry = remember { com.winlator.star.linux.LinuxShortcuts.isLinuxEntry(shortcut) }
    var epicEosEnabled by remember { mutableStateOf(shortcut.getExtra("epicEos", "1") != "0") }
    // Manual override: force the -epicovt ownership-token path even when the auto
    // DenuvoDetector misses an obfuscated Denuvo exe. Default OFF.
    var epicOvtForce by remember { mutableStateOf(shortcut.getExtra("epicOvtForce", "0") == "1") }
    // Launch offline — skip EOS online auth for this game (keeps its Epic identity args). Default OFF.
    var epicOffline by remember { mutableStateOf(shortcut.getExtra("epicOffline", "0") == "1") }
    // Epic Friends Overlay (Phase 3) — provision Epic's real EOS overlay into the prefix so the game's
    // own EOS SDK renders friends/notifications on Shift+F3. Default OFF (opt-in per game).
    var epicOverlayEnabled by remember { mutableStateOf(shortcut.getExtra("epicOverlay", "0") == "1") }
    // Windows Steam client: start in Big Picture. null = not a Windows Steam shortcut.
    var steamBigPicture by remember { mutableStateOf(if (com.winlator.star.store.WindowsSteamClient.isWindowsSteamShortcut(shortcut)) shortcut.getExtra(com.winlator.star.store.WindowsSteamClient.EXTRA_BIG_PICTURE) == "1" else null) }
    // Xbox game whose install ships Microsoft's xgameruntime.dll: use the app's (Xodus Nexus) instead. Default ON.
    val xboxShipsRuntime = remember {
        shortcut.getExtra("storeSource") == "xbox" && shortcut.getExtra("xboxProductId").let { id ->
            !id.isNullOrEmpty() && runCatching { com.winlator.star.store.xbox.XboxRuntime.shipsOwnRuntime(context, id) }.getOrDefault(false)
        }
    }
    var xboxNexusRuntime by remember { mutableStateOf(shortcut.getExtra(com.winlator.star.store.xbox.XboxRuntime.NEXUS_RUNTIME_EXTRA, "1") != "0") }

    // Async-loaded state
    var isArm64EC by remember { mutableStateOf(false) }
    // A Box64EC component is installed, so the per-game "Emulator (64-bit)" override is offered.
    var box64ECInstalled by remember { mutableStateOf(false) }
    // isArm64EC is resolved asynchronously (WineInfo load below). Until it lands we must not
    // relabel the Emulator field, or an arm64ec container would flash "Box64" on first frame.
    var archLoaded by remember { mutableStateOf(false) }
    var box64Versions by remember { mutableStateOf(listOf<String>()) }
    var box64ECVersions by remember { mutableStateOf(listOf<String>()) }
    var box64Presets by remember { mutableStateOf(listOf<Box64Preset>()) }
    var fexCoreVersions by remember { mutableStateOf(listOf<String>()) }
    var fexCorePresets by remember { mutableStateOf(listOf<FEXCorePreset>()) }
    var controlsProfiles by remember { mutableStateOf(listOf<ControlsProfile>()) }
    var midiList by remember { mutableStateOf(listOf<String>()) }

    // Screen size
    val screenSizeEntries = remember { res.getStringArray(R.array.screen_size_entries).toList() }
    val rawScreenSize = remember { shortcut.getExtra("screenSize", shortcut.container.getScreenSize()) }
    var selectedScreenSize by remember {
        val display = screenSizeEntries.firstOrNull {
            StringUtils.parseIdentifier(it).equals(rawScreenSize, ignoreCase = true)
        }
        mutableStateOf(display ?: "Custom")
    }
    var customWidth by remember {
        mutableStateOf(if (rawScreenSize.contains("x")) rawScreenSize.substringBefore("x") else "800")
    }
    var customHeight by remember {
        mutableStateOf(if (rawScreenSize.contains("x")) rawScreenSize.substringAfter("x") else "600")
    }

    // Screen alignment (#413) — per-game override of the container's letterbox pinning. Sentinel model:
    // "" = inherit container (Container Default), "0"/"1"/"2" = Center/Top/Bottom (Container.ALIGN_*).
    // Launch reads shortcut.getExtra("screenAlignment") and falls back to the container when empty/absent,
    // so a true inherit is a CLEARED extra — not a snapshot of the container's current value.
    var screenAlignment by remember { mutableStateOf(shortcut.getExtra("screenAlignment", "")) }

    // Graphics driver — bundled entries + user-imported wrappers (issue #132 Step 2), built via the
    // SHARED WrapperManager.driverEntries helper so this list matches ContainerDetailViewModel's
    // exactly (dynamic-dropdown drift is the feature's top-ranked risk). Keyed on wrapperRefreshKey
    // so a wrapper imported/deleted via the manager appears without reopening the editor.
    var wrapperRefreshKey by remember { mutableStateOf(0) }
    val graphicsDriverEntries = remember(wrapperRefreshKey) {
        WrapperManager.driverEntries(context, res.getStringArray(R.array.graphics_driver_entries))
    }
    var selectedGfxDriver by remember {
        val id = shortcut.getExtra("graphicsDriver", shortcut.container.graphicsDriver)
        mutableStateOf(graphicsDriverEntries.firstOrNull { StringUtils.parseIdentifier(it) == id }
            ?: graphicsDriverEntries.firstOrNull() ?: id)
    }
    var graphicsDriverConfig by remember {
        // A game without its own config starts from a copy of the container's — with the Wayland adapter
        // keys (core.WaylandAdapterSettings) blanked, so they read as "Inherit" instead of pinning the
        // container's choices of today onto the game. Every other key is copied as before.
        val own = shortcut.getExtra("graphicsDriverConfig", "")
        mutableStateOf(
            if (own.isNotEmpty()) own
            else withGraphicsDriverKeys(
                shortcut.container.getGraphicsDriverConfig(),
                com.winlator.star.core.WaylandAdapterSettings.KEYS.associateWith { "" }
            )
        )
    }

    // DX wrapper
    val dxWrapperEntries = remember { res.getStringArray(R.array.dxwrapper_entries).toList() }
    var selectedDxWrapper by remember {
        val id = shortcut.getExtra("dxwrapper", shortcut.container.getDXWrapper())
        mutableStateOf(dxWrapperEntries.firstOrNull { StringUtils.parseIdentifier(it) == id }
            ?: dxWrapperEntries.firstOrNull() ?: id)
    }
    var dxWrapperConfig by remember {
        mutableStateOf(shortcut.getExtra("dxwrapperConfig", shortcut.container.getDXWrapperConfig()))
    }

    // Renderer (host: OpenGL / Vulkan) — per-game override, defaults to the container's value.
    var selectedRenderer by remember {
        val id = shortcut.getExtra("renderer", shortcut.container.renderer)
        mutableStateOf(
            when {
                id.equals("vulkan", ignoreCase = true) -> "Vulkan"
                id.equals("surfaceflinger", ignoreCase = true) -> "SurfaceFlinger"
                else -> "OpenGL"
            }
        )
    }

    // SurfaceFlinger colour correction (ASR-only, GN #1620) — per-game override, defaults to the
    // container's value. Stored via the shortcut "sfCompatMode" extra ("1"/"0"). Default ON.
    var sfCompatMode by remember {
        mutableStateOf(shortcut.getExtra("sfCompatMode",
            if (shortcut.container.getRendererSfCompatMode()) "1" else "0") == "1")
    }

    // Display backend per-game override: "" = use the container's Display backend, else force
    // "x11"/"wayland". Absent extra falls back to the container default at launch. When the
    // effective backend is Wayland the embedded compositor replaces the Renderer group, so the
    // renderer overrides below are greyed (mirrors the container settings screen).
    //
    // Wayland needs the container's Proton layer to ship winewayland.so + its bundled Wayland Turnip
    // (WineWaylandSupport). On any other layer "Force Wayland" is disabled, a stored "Force Wayland"
    // displays (and saves) as X11, and "Use container default" resolves to the container's EFFECTIVE
    // backend — X11 when the container says wayland but its layer can't drive it. Keyed on the wine
    // version so the cached probe only re-runs when the layer changes.
    var displayBackendOverride by remember { mutableStateOf(shortcut.getExtra("displayBackend", "")) }
    val containerWaylandCapable = remember(shortcut.container.wineVersion) {
        com.winlator.star.core.WineWaylandSupport.isWaylandCapable(context, shortcut.container.wineVersion)
    }
    val containerWaylandDefault = shortcut.container.isWaylandBackend && containerWaylandCapable
    val effectiveWaylandShortcut = when (displayBackendOverride) {
        Container.DISPLAY_BACKEND_WAYLAND -> containerWaylandCapable
        Container.DISPLAY_BACKEND_X11 -> false
        else -> containerWaylandDefault
    }
    // Sync per-game override (extra "syncMode"; core.SyncSupport). null = follow the container. The
    // stored value is the extra, else what this game's own env string said before the selector
    // existed (WINEESYNC=0 → wineserver, WINENTSYNC=1 → ntsync, WINEESYNC=1 → esync). Greyed against
    // the layer the game runs on — the container's (a shortcut has no layer of its own); the probe
    // reads ntdll.so off-main and is cached per layer, so it's keyed on the wine version.
    val syncLayer = shortcut.container.wineVersion ?: ""
    val containerSyncStored = remember(shortcut.container) {
        com.winlator.star.core.SyncSupport.storedMode(
            shortcut.container.getExtra(com.winlator.star.core.SyncMode.EXTRA, ""), shortcut.container.envVars)
    }
    var syncCaps by remember(syncLayer) { mutableStateOf(com.winlator.star.core.SyncSupport.peek(syncLayer)) }
    LaunchedEffect(syncLayer) {
        if (isLinuxEntry) return@LaunchedEffect
        syncCaps = withContext(Dispatchers.IO) {
            com.winlator.star.core.SyncSupport.capsFor(context, null, syncLayer)
        }
    }
    var syncOverride by remember {
        mutableStateOf(com.winlator.star.core.SyncSupport.storedMode(
            shortcut.getExtra(com.winlator.star.core.SyncMode.EXTRA, ""), shortcut.getExtra("envVars")))
    }
    val containerSyncEffective = syncCaps?.resolve(containerSyncStored)
        ?: containerSyncStored ?: com.winlator.star.core.SyncMode.ESYNC
    val syncEffective = syncOverride?.let { o -> syncCaps?.resolve(o) ?: o } ?: containerSyncEffective
    val syncOverriding = syncOverride != null && syncEffective != containerSyncEffective
    val syncOverrideUnavailable = syncOverride != null && syncCaps?.isAvailable(syncOverride!!) == false
    val pickSync: (String) -> Unit = { m ->
        if (syncCaps?.isAvailable(m) != false && com.winlator.star.core.SyncMode.normalize(m) != null)
            syncOverride = if (m == containerSyncEffective) null else m
    }

    // Fast OpenGL per-game override (extra "fastOpenGL"; core.FastOpenGL): "" = follow the container,
    // "1" / "0" = this game only. Locked with one reason when the effective backend is Wayland (always
    // on there) or, on X11, when the game's driver isn't a Turnip or the APK has no X11 GL set. Any
    // layer works on X11: the launch picks the EGL or GLX route.
    var fastGlOverride by remember {
        mutableStateOf(com.winlator.star.core.FastOpenGL.normalize(
            shortcut.getExtra(com.winlator.star.core.FastOpenGL.EXTRA)) ?: "")
    }
    val fastGlDriverVersion = GraphicsDriverConfigDialog.getVersion(graphicsDriverConfig) ?: ""
    val fastGlDriverOk = remember(fastGlDriverVersion) {
        com.winlator.star.core.FastOpenGL.driverUsable(context, fastGlDriverVersion)
    }
    val fastGlBundled = remember { com.winlator.star.core.X11Egl.isBundled(context) }
    val fastGlLocked = if (effectiveWaylandShortcut) com.winlator.star.core.FastOpenGL.WAYLAND_ALWAYS_ON
        else com.winlator.star.core.FastOpenGL.unavailableReason(fastGlDriverOk, fastGlBundled)
    // Show OpenGL FPS / OpenGL vsync off per-game overrides (extras "glFpsHud" / "glVsyncOff"): same
    // "" / "1" / "0" as Fast OpenGL, on both backends, never locked.
    var glFpsHudOverride by remember {
        mutableStateOf(com.winlator.star.core.FastOpenGL.normalize(
            shortcut.getExtra(com.winlator.star.core.FastOpenGL.FPS_HUD.extra)) ?: "")
    }
    var glVsyncOffOverride by remember {
        mutableStateOf(com.winlator.star.core.FastOpenGL.normalize(
            shortcut.getExtra(com.winlator.star.core.FastOpenGL.VSYNC_OFF.extra)) ?: "")
    }

    // Wayland GAME driver override (per-game, same extra name as the container's): "" = the
    // container's choice. Only shown when the effective backend is Wayland; see core.WaylandGameDriver.
    var waylandGameDriverOverride by remember { mutableStateOf(shortcut.getExtra("waylandGameDriver", "")) }
    // The game driver row sits under a fold on Wayland; folded while the effective choice is the
    // adapter (one driver pick), open otherwise, until the user toggles it (null = not toggled).
    var waylandAdvancedToggled by remember { mutableStateOf<Boolean?>(null) }
    val waylandAdapterChoice = com.winlator.star.core.WaylandGameDriver.isAdapterChoice(
        waylandGameDriverOverride.ifEmpty { shortcut.container.waylandGameDriver })
    val waylandAdvancedOpen = waylandAdvancedToggled ?: !waylandAdapterChoice
    // Which Vulkan driver a LINUX session draws with ("" = the one inside the runtime). Separate
    // from the row above it in the editor, which picks the Android driver that displays the session.
    var linuxVulkanDriverOverride by remember {
        mutableStateOf(shortcut.getExtra(com.winlator.star.core.LinuxVulkanDriver.EXTRA, ""))
    }
    // The Linux session's performance switches, one extra each.
    // LinuxTuning owns what an unset one means, so the editor and the launch path can never disagree about a default.
    var linuxGlThread by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_GLTHREAD))
    }
    var linuxLazyDescriptors by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_LAZY_DESCRIPTORS))
    }
    var linuxNoGlError by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_NO_GL_ERROR))
    }
    var linuxDeckMode by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_STEAMDECK))
    }
    // Scaling mode and scaling filter: gamescope's own controls, the same ones the Quick Access Menu offers.
    // LinuxTuning validates each against what this gamescope accepts, so a stale saved value reads as unset.
    var linuxScaler by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.scaler(shortcut)) }
    // "" follows Deck mode; LinuxTuning.steamChannel says what that resolves to.
    var linuxSteamChannel by remember {
        mutableStateOf(shortcut.getExtra(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_CHANNEL, "").let { v -> if (v in com.winlator.star.linux.LinuxTuning.STEAM_CHANNELS) v else "" })
    }
    var linuxFilter by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.filter(shortcut)) }
    // Steam client switches, mirrored in the in-game drawer's Steam client section (which saves to the same extras).
    var linuxFillScreen by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_FILL_SCREEN)) }
    var linuxIdTech3 by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_IDTECH3)) }
    var linuxSteamButtons by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_BUTTONS)) }
    var linuxDoubleBackQam by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_DOUBLE_BACK_QAM)) }
    var linuxNoXalia by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_NO_XALIA)) }
    var linuxProotNoSeccomp by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_PROOT_NO_SECCOMP)) }
    var linuxOffline by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_OFFLINE)) }
    var linuxTurnipSysmem by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.turnipSysmemChoice(shortcut)) }
    var linuxTouch by remember { mutableStateOf(com.winlator.star.linux.LinuxTuning.touchChoice(shortcut)) }
    // The app's own games in the client's library, their shared saves, and any Games folders (LinuxAppGames).
    var linuxAppGames by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_APP_GAMES))
    }
    var linuxShareSaves by remember {
        mutableStateOf(com.winlator.star.linux.LinuxTuning.isOn(
            shortcut, com.winlator.star.linux.LinuxTuning.EXTRA_SHARE_SAVES))
    }
    var linuxGamesFolders by remember { mutableStateOf(com.winlator.star.linux.LinuxAppGames.folders(shortcut)) }
    val gamesFolderPicker = rememberLauncherForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        val path = uri?.let { runCatching { FileUtils.getFilePathFromUri(context, it) }.getOrNull() }
        when {
            uri == null -> {}
            path.isNullOrEmpty() || !File(path).isDirectory ->
                Toast.makeText(context, "That folder cannot be used: pick one on internal storage or an SD card", Toast.LENGTH_LONG).show()
            path.contains(com.winlator.star.linux.LinuxAppGames.FOLDER_SEPARATOR) ->
                Toast.makeText(context, "Folder names with | cannot be used", Toast.LENGTH_LONG).show()
            path !in linuxGamesFolders -> linuxGamesFolders = linuxGamesFolders + path
        }
    }
    // Deck mode is only turned on through a warning that says what it breaks.
    var confirmDeckMode by remember { mutableStateOf(false) }
    // HDR output override (per-game, same extra name as the container's): "" = the container's,
    // "1" on, "0" off. Only shown when the effective backend is Wayland; see display.WaylandHdr.
    var waylandHdrOverride by remember { mutableStateOf(com.winlator.star.display.WaylandHdr.shortcutChoice(shortcut)) }
    // Unreal Engine HDR override (per-game, same extra name as the container's): "" = the container's,
    // else off / dx12 / dx11. Both backends; see core.UnrealHdr.
    var unrealHdrOverride by remember { mutableStateOf(com.winlator.star.core.UnrealHdr.shortcutChoice(shortcut)) }
    // In-game upscaler (core.neuralscale), see NsDialogState.
    val ns = remember { NsDialogState(shortcut) }

    // ── TV tab (display.ExternalDisplay) — per game only, deliberately with NO container default: which
    // screen a game belongs on is a property of the game. Launching the session ON the TV is what opens
    // the compositor's HDR gate there (the gate reads the activity's own display), so HDR is not a
    // setting in this tab at all — it is reported from whatever the display says.
    var tvLaunch by remember { mutableStateOf(com.winlator.star.display.ExternalDisplay.launchOnTv(shortcut)) }
    // What was STORED when the dialog opened — only this decides whether the tab is shown for a game
    // whose TV is currently unplugged (see tvTabVisible below).
    val tvLaunchStored = remember { com.winlator.star.display.ExternalDisplay.launchOnTv(shortcut) }
    var tvModeId by remember { mutableStateOf(com.winlator.star.display.ExternalDisplay.modeId(shortcut)) }
    var tvMatchRes by remember { mutableStateOf(com.winlator.star.display.ExternalDisplay.matchResolution(shortcut)) }
    // The tab has to appear and disappear with the cable WITHOUT reopening the dialog, and every value
    // on it (name, mode list, HDR) is read live — so a DisplayListener bumps a tick that re-reads the
    // display on the next composition. Unregistered with the dialog.
    var tvDisplayTick by remember { mutableIntStateOf(0) }
    DisposableEffect(Unit) {
        val dm = context.getSystemService(Context.DISPLAY_SERVICE) as? android.hardware.display.DisplayManager
        val listener = object : android.hardware.display.DisplayManager.DisplayListener {
            override fun onDisplayAdded(displayId: Int) { tvDisplayTick++ }
            override fun onDisplayRemoved(displayId: Int) { tvDisplayTick++ }
            override fun onDisplayChanged(displayId: Int) { tvDisplayTick++ }
        }
        runCatching {
            dm?.registerDisplayListener(listener, android.os.Handler(android.os.Looper.getMainLooper()))
        }
        onDispose { runCatching { dm?.unregisterDisplayListener(listener) } }
    }
    val tvDisplay = remember(tvDisplayTick) { com.winlator.star.display.ExternalDisplay.find(context) }

    // Gyro (motion aim) per-game overrides — seeded from the shortcut extra, falling back to the
    // container's value. Only the game-facing half lives here (deadzone/smoothing stay container-wide,
    // they're hand-tremor/latency settings, not game settings). These are ALWAYS written on save —
    // there's no "inherit" sentinel because enabled=false is a legitimate override — so once this
    // dialog has been saved for a shortcut, changing the container's gyro defaults only affects
    // NEW shortcuts.
    var gyroEnabled by remember {
        mutableStateOf(shortcut.getExtra("gyroEnabled",
            if (shortcut.container.isGyroEnabled) "1" else "0") == "1")
    }
    var gyroTarget by remember {
        mutableStateOf(shortcut.getExtra("gyroTarget",
            shortcut.container.gyroTarget.toString()).toIntOrNull() ?: Container.GYRO_TARGET_DEFAULT)
    }
    var gyroActivator by remember {
        mutableStateOf(shortcut.getExtra("gyroActivator",
            shortcut.container.gyroActivator.toString()).toIntOrNull() ?: Container.GYRO_ACTIVATOR_DEFAULT)
    }
    var gyroActivationMode by remember {
        mutableStateOf(shortcut.getExtra("gyroActivationMode",
            shortcut.container.gyroActivationMode.toString()).toIntOrNull() ?: Container.GYRO_ACTIVATION_MODE_DEFAULT)
    }
    var gyroMode by remember {
        mutableStateOf(shortcut.getExtra("gyroMode",
            shortcut.container.gyroMode.toString()).toIntOrNull() ?: Container.GYRO_MODE_DEFAULT)
    }
    var gyroSensitivity by remember {
        mutableStateOf(shortcut.getExtra("gyroSensitivity",
            shortcut.container.gyroSensitivity.toString()).toFloatOrNull() ?: Container.GYRO_SENSITIVITY_DEFAULT)
    }
    var gyroInvertX by remember {
        mutableStateOf(shortcut.getExtra("gyroInvertX",
            if (shortcut.container.isGyroInvertX) "1" else "0") == "1")
    }
    var gyroInvertY by remember {
        mutableStateOf(shortcut.getExtra("gyroInvertY",
            if (shortcut.container.isGyroInvertY) "1" else "0") == "1")
    }

    // Vulkan renderer per-game overrides (native / Colors=swapRB / present mode) — default to the
    // container's values; only shown + relevant when this shortcut runs on the Vulkan renderer.
    // Stored via the same "native"/"swapRB"/"presentMode" extras the launch resolver reads.
    var vkNative by remember {
        mutableStateOf(shortcut.getExtra("native",
            if (shortcut.container.isRendererNative()) "true" else "false") == "true")
    }
    var vkSwapRB by remember {
        mutableStateOf(shortcut.getExtra("swapRB",
            if (shortcut.container.getRendererSwapRB()) "true" else "false") == "true")
    }
    var vkPresentMode by remember {
        mutableStateOf(shortcut.getExtra("presentMode", shortcut.container.getRendererPresentMode()))
    }
    // Native backend (Auto / SurfaceFlinger / Vulkan direct-scanout) — per-game override, defaults to
    // the container's value. Stored via the "nativeBackend" extra the launch resolver reads; only
    // relevant when Native Rendering is on.
    var vkNativeBackend by remember {
        mutableStateOf(shortcut.getExtra("nativeBackend", shortcut.container.getRendererNativeBackend()))
    }
    // Compositor (present-layer) Vulkan driver — per-game override, defaults to the container's value.
    // This is the driver the present layer runs on (System or an installed Turnip), NOT the guest
    // graphics driver above. Launch already resolves shortcut.getExtra("rendererDriverId", ...).
    var vkRendererDriverId by remember {
        mutableStateOf(shortcut.getExtra("rendererDriverId", shortcut.container.getRendererDriverId()))
    }

    // Render scale (supersampling) — per-game override, defaults to the container's "renderScale"
    // extra. Stored via the shortcut "renderScale" extra. "1.0" = Off.
    var renderScale by remember {
        mutableStateOf(shortcut.getExtra("renderScale", shortcut.container.getExtra("renderScale", "1.0")))
    }

    // Single guest-side refresh control (per-game override). Backed by two extras that the merged
    // "In-game refresh rate" dropdown drives together: unlockGameRefreshRate ("" inherit / "1" / "0")
    // and maxGameRefreshRate ("" inherit / "0" unlimited / "N" cap). Both empty = inherit container.
    // See Container.isUnlockGameRefreshRate / getMaxGameRefreshRate.
    var maxGameRefreshRate by remember {
        mutableStateOf(shortcut.getExtra("maxGameRefreshRate", ""))
    }
    var unlockGameRefreshRate by remember {
        mutableStateOf(shortcut.getExtra("unlockGameRefreshRate", ""))
    }

    // Frame Generation engine (off / bionic / lsfg) — per-game override.
    // lsfg-vk retired from the list (see ContainerDetailScreen); a legacy "lsfg" override
    // shows and saves as LSFG Native.
    val fgEngines = remember { listOf("off", "bionic", "lsfg-native", "wfg") }
    var frameGenEngine by remember {
        mutableStateOf(shortcut.getExtra("frameGenEngine", shortcut.container.frameGenEngine)
            .let { if (it == "lsfg") "lsfg-native" else it })
    }
    val lsfgDllAvailable = remember { File(context.filesDir, "lsfg-vk/Lossless.dll").isFile }
    // LSFG Native model (auto / 4 / 3.1) — per-game override; saved only when it differs from the container's.
    var lsfgModel by remember {
        mutableStateOf(Container.normalizeLsfgModel(
            shortcut.getExtra("lsfgModel", "").ifEmpty { shortcut.container.lsfgModel }))
    }
    // LSFG 4 motion detail ("1" / "2" / "3") — per-game override; saved only when it differs from the container's.
    var lsfg4MotionDetail by remember {
        mutableStateOf(Container.normalizeLsfg4MotionDetail(
            shortcut.getExtra("lsfg4MotionDetail", "").ifEmpty { shortcut.container.lsfg4MotionDetail }))
    }

    // FPS limiter — per-game override.
    var fpsLimiterEnabled by remember {
        mutableStateOf(
            shortcut.getExtra("fpsLimiterEnabled", if (shortcut.container.isFpsLimiterEnabled) "1" else "0") == "1"
        )
    }

    // Power-user performance toggles — per-game overrides. Effective seed = per-game override (if the
    // shortcut already has the key) else the GLOBAL default (App Settings > Performance). No container
    // level. Saving writes the key ONLY when it DIFFERS from the global default, else clears it so the
    // game re-inherits (see the save block below).
    var sustainedPerfMode by remember {
        mutableStateOf(shortcut.getExtra("sustainedPerfMode",
            if (com.winlator.star.perf.PerformanceSettings.sustainedPerfMode.value) "1" else "0") == "1")
    }
    var perfPriorityBoost by remember {
        mutableStateOf(shortcut.getExtra("perfPriorityBoost",
            if (com.winlator.star.perf.PerformanceSettings.perfPriorityBoost.value) "1" else "0") == "1")
    }
    var preferBigCores by remember {
        mutableStateOf(shortcut.getExtra("preferBigCores",
            if (com.winlator.star.perf.PerformanceSettings.preferBigCores.value) "1" else "0") == "1")
    }
    // Root six — same override/inherit treatment, kept in an observable map keyed by extraData name.
    val rootOverrides = remember {
        mutableStateMapOf<String, Boolean>().apply {
            for (k in com.winlator.star.perf.PerfRootApplier.ROOT_KEYS)
                put(k, shortcut.getExtra(k, if (com.winlator.star.perf.PerformanceSettings.rootDefaultValue(k)) "1" else "0") == "1")
        }
    }
    // The 9 power-user perf toggles live in a collapsed "Performance" section to keep this dialog short.
    var perfExpanded by rememberSaveable { mutableStateOf(false) }

    // Audio driver. DirectAudio only loads on layers DirectAudioSupport.isSupported accepts; a shortcut
    // can't override the Wine version (container-only), so support is fixed by the container's layer.
    // Grey the option out off those layers and coerce a stale saved pick back to the default so the
    // dropdown never shows an unselectable value as selected.
    val audioDriverEntries = remember { res.getStringArray(R.array.audio_driver_entries).toList() }
    // A Linux entry's DirectAudio is the relay driver inside the Linux runtime, wired to Valve's
    // own ARM64 Proton by the session - no layer of ours is involved, so the container's Wine
    // version says nothing about it. Its settings container has none, and gating on it greyed
    // the option out (device-seen) for a driver that is device-proven on that path.
    val directAudioSupported = remember {
        isLinuxEntry || com.winlator.star.core.DirectAudioSupport.isSupported(shortcut.container.wineVersion)
    }
    val directAudioEntry = remember {
        audioDriverEntries.firstOrNull { StringUtils.parseIdentifier(it) == "directaudio" }
    }
    var selectedAudioDriver by remember {
        var id = shortcut.getExtra("audioDriver", shortcut.container.audioDriver)
        if (id == "directaudio" && !directAudioSupported) id = Container.DEFAULT_AUDIO_DRIVER
        mutableStateOf(audioDriverEntries.firstOrNull { StringUtils.parseIdentifier(it) == id }
            ?: audioDriverEntries.firstOrNull() ?: id)
    }

    // Emulator
    val emulatorEntries = remember { res.getStringArray(R.array.emulator_entries).toList() }
    var selectedEmulator by remember {
        val id = shortcut.getExtra("emulator", shortcut.container.emulator) ?: ""
        mutableStateOf(emulatorEntries.firstOrNull { StringUtils.parseIdentifier(it) == id }
            ?: emulatorEntries.firstOrNull() ?: id)
    }
    // x86-64 translator override. Entry 0 = no extra, so the game follows the container
    // (existing shortcuts never carry the extra and keep doing exactly that).
    val emulator64Entries = remember { listOf("Container default", "FEXCore", "Box64EC") }
    var selectedEmulator64 by remember {
        val id = shortcut.getExtra("emulator64", "") ?: ""
        mutableStateOf(emulator64Entries.drop(1).firstOrNull { StringUtils.parseIdentifier(it) == id }
            ?: emulator64Entries.first())
    }

    // MIDI
    var selectedMidi by remember {
        mutableStateOf(shortcut.getExtra("midiSoundFont", shortcut.container.getMIDISoundFont()))
    }

    // Basic text fields
    var name by remember { mutableStateOf(shortcut.name) }
    var execArgs by remember { mutableStateOf(shortcut.getExtra("execArgs")) }
    var lcAll by remember { mutableStateOf(shortcut.getExtra("lc_all", shortcut.container.getLC_ALL())) }

    // Checkboxes / switches
    // Per-game fullscreen aspect-ratio override (#71): -1 = use container default, else
    // Container.FULLSCREEN_OFF/FIT/STRETCH. Migrates the legacy per-game "fullscreenStretched".
    var fullscreenModeOverride by remember {
        mutableStateOf(
            run {
                val m = shortcut.getExtra("fullscreenMode")
                when {
                    m.isNotEmpty() -> m.toIntOrNull() ?: -1
                    shortcut.getExtra("fullscreenStretched", "") == "1" -> com.winlator.star.container.Container.FULLSCREEN_STRETCH
                    else -> -1
                }
            }
        )
    }
    // Close the session when this game exits — per-game override, defaults to the container's setting (ON).
    var autoCloseOnExit by remember {
        mutableStateOf(shortcut.getExtra("autoCloseOnExit", shortcut.container.getExtra("autoCloseOnExit", "1")) == "1")
    }
    // Mods (core.GameMods: REFramework, Special K): the ones this game's EXE can take, off by default. Their
    // state and row live outside this function (D8 8.8.18 crashed dexing it with them inline).
    val gameMods = rememberGameModsSetting(shortcut)
    // The container editor's Game Controller and Vibration settings as per-game overrides, tri-state:
    // "" = use the container's setting, else this game's own value under the extra key the container
    // uses. The launch resolvers read the game's value first (DInputVisibility, BannerinXInput,
    // StickPacing, ControllerIdentity, and the activity's resolvedVibrationMode / -Intensity /
    // resolvedRumbleMotors).
    fun ownOnOff(raw: String) = raw.takeIf { it == "1" || it == "0" } ?: ""
    // DirectInput visibility: "1" / "0", stored in the inputType / exclusiveXInput extras older builds read.
    var dinputOwn by remember {
        mutableStateOf(if (!DInputVisibility.gameOwns(shortcut)) ""
                       else if (DInputVisibility.forGame(shortcut.container, shortcut)) "1" else "0")
    }
    // DirectInput vibration: "1" / "0" under the container's key (core.DInputVibration).
    var dinputVibrationOwn by remember { mutableStateOf(ownOnOff(shortcut.getExtra(DInputVibration.EXTRA))) }
    // Direct controller (core.DirectController): this game's own "1" / "0", carried over from the old
    // Direct XInput / Direct DInput values when it had one.
    var directControllerOwn by remember { mutableStateOf(com.winlator.star.core.DirectController.gameChoice(shortcut) ?: "") }
    // This game only, off by default: move the game's own xinput DLLs aside for the session (GameXInputDlls).
    var xinputOverGameDll by remember { mutableStateOf(shortcut.getExtra(GameXInputDlls.EXTRA_OVER_GAME) == "1") }
    var stickPacingOwn by remember { mutableStateOf(StickPacing.parse(shortcut.getExtra(StickPacing.EXTRA))?.format() ?: "") }
    // Controller identity: kept as stored (a Linux-only value on a Linux entry survives a save).
    val containerIdentity = remember { ControllerIdentity.forWine(shortcut.container.getControllerIdentity()) }
    var identityOwn by remember { mutableStateOf(ControllerIdentity.normalize(shortcut.getExtra(ControllerIdentity.EXTRA)) ?: "") }
    var disabledXInput by remember { mutableStateOf(shortcut.getExtra("disableXinput", "0") == "1") }
    var vibrationModeOwn by remember {
        mutableStateOf(shortcut.getExtra("vibrationMode").toIntOrNull()
            ?.takeIf { it in Container.VIBRATION_MODE_OFF..Container.VIBRATION_MODE_BOTH }?.toString() ?: "")
    }
    var vibrationIntensityOwn by remember {
        mutableStateOf(shortcut.getExtra("vibrationIntensity").toIntOrNull()?.takeIf { it in 0..100 }?.toString() ?: "")
    }
    var rumbleMotorsOwn by remember { mutableStateOf(RumbleMotors.parse(shortcut.getExtra(RumbleMotors.EXTRA))?.toString() ?: "") }
    var simTouchScreen by remember { mutableStateOf(shortcut.getExtra("simTouchScreen", "0") == "1") }

    // Per-game controller->player-slot pins. EMPTY string = no shortcut override (inherit the container's
    // Player Slots); any non-empty value means this shortcut OWNS the pins. Same JSON schema (and editor)
    // as the container editor and the in-game Players tab — mutated only via WinHandler.parse/build. The
    // launch resolver reads this extra first, else the container's (resolvedControllerSlotOverridesJson).
    var controllerSlotOverridesJson by remember { mutableStateOf(shortcut.getExtra("controllerSlotOverrides", "")) }

    // #333 per-game auto-hide override. "" = inherit the container; "1"/"0" = explicit on/off for this
    // game. The launch resolver (resolvedAutoHideControlsOnPad) reads this extra first, else the container.
    var autoHideControlsOnPad by remember { mutableStateOf(shortcut.getExtra("autoHideControlsOnPad", "")) }

    // Num controllers
    val numControllersEntries = remember { res.getStringArray(R.array.num_controllers_entries).toList() }
    var selectedNumControllers by remember {
        val n = (shortcut.getExtra("numControllers", "1").toIntOrNull() ?: 1).coerceIn(1, numControllersEntries.size)
        mutableStateOf(numControllersEntries.getOrElse(n - 1) { numControllersEntries.first() })
    }

    // Box64 / FEXCore / controls
    // Both fall back to the container's value, and a container can have none: the Linux
    // runtime's settings container carries no Box64 or FEX at all (a Linux session runs neither),
    // and on a fresh install nothing seeds them. A null here reached .isEmpty() below and crashed
    // the editor the moment it opened for the Steam (Linux) entry.
    var selectedBox64Version by remember {
        mutableStateOf(shortcut.getExtra("box64Version", shortcut.container.getBox64Version()) ?: "")
    }
    var selectedBox64PresetIndex by remember { mutableIntStateOf(0) }
    var selectedFexCoreVersion by remember {
        mutableStateOf(shortcut.getExtra("fexcoreVersion", shortcut.container.getFEXCoreVersion()) ?: "")
    }
    // Box64EC build for this game; "" = no extra = the container's pick (BOX64EC_CONTAINER_DEFAULT shown).
    var selectedBox64ECVersion by remember { mutableStateOf(shortcut.getExtra("box64ecVersion", "") ?: "") }
    // Force SSBS override: "" = no extra = the container's switch, "1" = on, "0" = off.
    var forceSsbs by remember { mutableStateOf(shortcut.getExtra("forceSsbs", "") ?: "") }
    // Sync CPU topology override: "" = the container's switch, "1" = on, "0" = off.
    var syncCpuTopology by remember { mutableStateOf(shortcut.getExtra("syncCpuTopology", "") ?: "") }
    // Idle-thread throttle override (core.IdleThrottle): "" = the container's list, else the game's own ("dx7", "none").
    var idleThrottle by remember {
        mutableStateOf(com.winlator.star.core.IdleThrottle.normalize(shortcut.getExtra(com.winlator.star.core.IdleThrottle.KEY, "")) ?: "")
    }
    var selectedFexCorePresetIndex by remember { mutableIntStateOf(0) }
    var selectedControlsProfileIndex by remember { mutableIntStateOf(0) }

    // Startup selection
    val startupSelectionEntries = remember { res.getStringArray(R.array.startup_selection_entries).toList() }
    var selectedStartupSelection by remember {
        val idx = (shortcut.getExtra("startupSelection", shortcut.container.getStartupSelection().toString())
            .toIntOrNull() ?: 0).coerceIn(0, startupSelectionEntries.lastIndex)
        mutableStateOf(startupSelectionEntries.getOrElse(idx) { startupSelectionEntries.first() })
    }
    // Custom-startup per-service enabled set (raw names). Inherits the container default when the
    // shortcut has no override, same fallback pattern as startupSelection above.
    var startupServicesEnabled by remember {
        mutableStateOf(
            WineUtils.parseStartupServicesCsv(
                shortcut.getExtra("startupServices", shortcut.container.startupServices)
            ).toSet()
        )
    }

    // Sharpness
    val sharpnessEffectEntries = remember { res.getStringArray(R.array.vkbasalt_sharpness_entries).toList() }
    var selectedSharpnessEffect by remember {
        val v = shortcut.getExtra("sharpnessEffect", "None")
        mutableStateOf(sharpnessEffectEntries.firstOrNull { it == v } ?: sharpnessEffectEntries.firstOrNull() ?: v)
    }
    var sharpnessLevel by remember {
        mutableIntStateOf(shortcut.getExtra("sharpnessLevel", "100").toIntOrNull() ?: 100)
    }
    var sharpnessDenoise by remember {
        mutableIntStateOf(shortcut.getExtra("sharpnessDenoise", "100").toIntOrNull() ?: 100)
    }

    // ReShade multi-effect LOADOUT (vkBasalt drop-in). Scan the user folder; ReshadeLoadoutState holds
    // the ordered effects, per-effect enabled + params, and the solo/stack mode. Loaded from the
    // shortcut override → container default (migrating a legacy single effect + flat params). Serialized
    // back to the reshadeLoadout/reshadeMode/reshadeParams extras on save. reshadeEffects is mutable so
    // a catalog download can rescan the drop-in folder and surface the new effect.
    var reshadeEffects by remember { mutableStateOf(ReshadeManager.scanEffects(context)) }
    val reshadeLoadout = remember { ReshadeLoadoutState() }
    // Initial load (once): resolve the shortcut override else the container default.
    LaunchedEffect(Unit) {
        reshadeLoadout.init(
            reshadeEffects,
            shortcut.getExtra("reshadeLoadout", shortcut.container.getReshadeLoadout()).ifEmpty { null },
            shortcut.getExtra("reshadeMode", shortcut.container.getReshadeMode()),
            shortcut.getExtra("reshadeParams", shortcut.container.getReshadeParams()).ifEmpty { null },
            shortcut.getExtra("reshadeEffect", shortcut.container.getReshadeEffect()),
        )
    }

    // Win components
    val winComponents = remember {
        val raw = shortcut.getExtra("wincomponents", shortcut.container.getWinComponents())
        mutableStateListOf<WinComponentEntry>().also { list ->
            for (parts in KeyValueSet(raw)) {
                val key = parts[0]; val idx = parts[1].toIntOrNull() ?: 0
                val resId = res.getIdentifier(key, "string", context.packageName)
                val label = if (resId != 0) res.getString(resId) else key
                list.add(WinComponentEntry(key, idx, label))
            }
        }
    }

    // Env vars live in dialog-level state (not in the tab) so switching tabs can't drop
    // in-progress edits; written back to the shortcut's extras in save() below.
    // The sync variables left the env string for the Sync selector (read into syncOverride above),
    // so they're dropped here and on save; a Linux entry's env is handed back untouched.
    var envVarsStr by remember {
        mutableStateOf(shortcut.getExtra("envVars").let {
            if (isLinuxEntry) it else com.winlator.star.core.SyncSupport.stripSyncVars(it)
        })
    }
    var showScAudioSettings by remember { mutableStateOf(false) }
    // The game's folder on the Android side, derived from the shortcut's Exec= path, so the
    // editor can look for DLLs the game ships. Null when the drive letter isn't mapped.
    val gameDir = remember(shortcut) {
        runCatching { WinePath.resolveAndroidPath(shortcut.container, shortcut.path)?.parentFile }
            .getOrNull()
    }
    // The game's .exe on the Android side — feeds DependencyDetector's game-root resolution for the
    // "Recommended components" chips in the Win Components tab.
    val gameExe = remember(shortcut) {
        runCatching { WinePath.resolveAndroidPath(shortcut.container, shortcut.path) }.getOrNull()
    }

    // AndroidView refs
    val cpuListViewRef = remember { mutableStateOf<CPUListView?>(null) }
    // A Linux entry splits the affinity in two (see the Advanced tab): the Steam client plus the
    // compositor drawing its UI, and the games the client launches. Wine keeps the single list above.
    val linuxClientCpuListViewRef = remember { mutableStateOf<CPUListView?>(null) }
    val linuxGameCpuListViewRef = remember { mutableStateOf<CPUListView?>(null) }

    // Icon
    var iconBitmap by remember { mutableStateOf<Bitmap?>(shortcut.icon) }

    // Sub-dialog show states
    var showGfxConfig by remember { mutableStateOf(false) }
    // The Wayland game driver's gear (WaylandDriverSettingsDialog: GPU name spoof, memory cap, present
    // mode, UBWC hint), editing the same graphicsDriverConfig as the X11 dialog above.
    var showWaylandDriverCfg by remember { mutableStateOf(false) }
    var showDxvkConfig by remember { mutableStateOf(false) }
    var showWineD3DConfig by remember { mutableStateOf(false) }
    // Per-field "?" help (helpRes) + the newcomer glossary ("What is all this?"), mirrored from the
    // container editor. null = hidden; glossaryQuery == "" opens the glossary unfiltered.
    var helpRes by remember { mutableStateOf<Int?>(null) }
    var glossaryQuery by remember { mutableStateOf<String?>(null) }
    var showBox64DownloadSheet by remember { mutableStateOf(false) }
    var showFexCoreDownloadSheet by remember { mutableStateOf(false) }
    var showBox64ECDownloadSheet by remember { mutableStateOf(false) }
    var showDxvkDownloadSheet by remember { mutableStateOf(false) }
    var showVegasDownloadSheet by remember { mutableStateOf(false) }
    var showVkd3dDownloadSheet by remember { mutableStateOf(false) }
    var showD7vkDownloadSheet by remember { mutableStateOf(false) }

    // Tab
    var selectedTab by remember { mutableIntStateOf(0) }
    // Tab positions: General(0), Win Components(1), Env Vars(2), Advanced(3), Controller(4), TV(5), NPU(7). The
    // old top "general" scrolling block became the General tab; its controller half became Controller.
    // TV is appended only while an external display is plugged in OR this game is already set to launch
    // on one — so a setting left behind by a since-unplugged TV is never hidden where it can't be turned
    // off. It comes and goes live with the cable (tvDisplayTick above).
    // tvLaunchStored, not the live switch: turning the switch off with no TV plugged in must not yank
    // the tab out from under the finger that just moved it. It goes when the dialog is next opened.
    val tvTabVisible = tvDisplay != null || tvLaunchStored || tvLaunch
    // selectedTab is the CONTENT index in the when() below, and tabIndices is which of those the tab
    // strip offers, in order. The two were the same list until a Linux entry had to drop a whole tab:
    // Win Components is Wine DLL-override plumbing and a gamescope session has no prefix to override.
    // Keeping selectedTab a content index means the when() branches never have to be renumbered.
    // A Linux entry gets Components (6) instead: FEX / DXVK / VKD3D-Proton per Proton of the Linux
    // Steam client, which no Windows entry has (ScLinuxComponentsTab).
    // NPU (7): the in-game upscaler, right after Controller (Windows entries only: the upscaler is a Wine launch's).
    val tabIndices = remember(tvTabVisible, isLinuxEntry) {
        listOf(0) + (if (isLinuxEntry) emptyList() else listOf(1)) + listOf(2, 3, 4) +
            (if (isLinuxEntry) listOf(6) else listOf(7)) +
            (if (tvTabVisible) listOf(5) else emptyList())
    }
    val tabTitles = remember(tabIndices) {
        tabIndices.map {
            when (it) {
                0 -> "General"; 1 -> "Win Components"; 2 -> "Env Vars"
                3 -> "Advanced"; 4 -> "Controller"; 6 -> "Components"; 7 -> "NPU"; else -> "TV"
            }
        }
    }
    // Unplugging a TV on a game that never wanted one takes the tab away under the user's finger; land
    // them back on General rather than on an index that no longer has content.
    LaunchedEffect(tabIndices) { if (selectedTab !in tabIndices) selectedTab = tabIndices.first() }

    // Icon picker
    fun applyIconFromUri(uri: Uri) {
        runCatching {
            val bitmap = context.contentResolver.openInputStream(uri)?.use { stream ->
                BitmapFactory.decodeStream(stream)
            } ?: return@runCatching
            shortcut.iconFile?.let { f ->
                f.parentFile?.mkdirs()
                FileOutputStream(f).use { out -> bitmap.compress(Bitmap.CompressFormat.PNG, 100, out) }
            }
            shortcut.icon = bitmap
            iconBitmap = bitmap
        }
    }
    // System SAF picker (secondary).
    val iconPickerLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.GetContent()
    ) { uri -> uri?.let { applyIconFromUri(it) } }
    // Built-in in-app image picker (primary).
    val iconPickerInAppLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedUri(result.data)?.let { applyIconFromUri(it) }
    }
    var showIconPickMenu by remember { mutableStateOf(false) }

    // A Box64 / WOWBox64 / FEXCore / Box64EC download from this dialog: re-read only those lists, so a new
    // version can be picked at once and unsaved edits stay.
    var translatorListsKey by remember { mutableIntStateOf(0) }
    LaunchedEffect(translatorListsKey) {
        if (translatorListsKey == 0 || !archLoaded) return@LaunchedEffect
        val (b64Arr, fexList, ecList) = withContext(Dispatchers.IO) {
            translatorVersionLists(context, ContentsManager(context).apply { syncContents() }, isArm64EC)
        }
        box64Versions = b64Arr
        fexCoreVersions = fexList
        box64ECVersions = ecList
        box64ECInstalled = ecList.isNotEmpty()
    }

    // Load async data
    LaunchedEffect(Unit) {
        withContext(Dispatchers.IO) {
            val cm = ContentsManager(context)
            cm.syncContents()
            val wineInfo = WineInfo.fromIdentifier(context, cm, shortcut.container.wineVersion)
            val arm64ec = wineInfo.isArm64EC()

            val (b64Arr, fexList, ecList) = translatorVersionLists(context, cm, arm64ec)
            // A saved FEX build that is gone (the bundled 2508 left the APK) shows as the one the launch uses.
            val savedFex = shortcut.getExtra("fexcoreVersion", shortcut.container.getFEXCoreVersion()) ?: ""
            val usableFex = FEXCoreManager.resolveVersion(context, cm, savedFex)
            val b64Presets = Box64PresetManager.getPresets("box64", context)
            val fexPresets = FEXCorePresetManager.getPresets(context)
            val ecInstalled = ecList.isNotEmpty()
            val profiles = InputControlsManager(context).getProfiles(true)

            val midi = mutableListOf("-- ${context.getString(R.string.disabled)} --", MidiManager.DEFAULT_SF2_FILE)
            val sfDir = File(context.filesDir, MidiManager.SF_DIR)
            if (sfDir.exists()) sfDir.listFiles()?.forEach { midi.add(it.name) }

            withContext(Dispatchers.Main) {
                isArm64EC = arm64ec
                box64ECInstalled = ecInstalled
                box64ECVersions = ecList
                archLoaded = true
                box64Versions = b64Arr
                fexCoreVersions = fexList
                if (selectedFexCoreVersion == savedFex) selectedFexCoreVersion = usableFex
                box64Presets = b64Presets
                fexCorePresets = fexPresets
                controlsProfiles = profiles
                midiList = midi

                val b64Id = shortcut.getExtra("box64Preset", shortcut.container.getBox64Preset())
                selectedBox64PresetIndex = b64Presets.indexOfFirst { it.id == b64Id }.coerceAtLeast(0)

                val fexId = shortcut.getExtra("fexcorePreset", shortcut.container.getFEXCorePreset())
                selectedFexCorePresetIndex = fexPresets.indexOfFirst { it.id == fexId }.coerceAtLeast(0)

                val cpId = shortcut.getExtra("controlsProfile", "0").toIntOrNull() ?: 0
                selectedControlsProfileIndex = if (cpId == 0) 0
                    else profiles.indexOfFirst { it.id == cpId }.let { if (it >= 0) it + 1 else 0 }

                if (selectedBox64Version.isEmpty()) selectedBox64Version = b64Arr.firstOrNull() ?: ""
            }
        }
    }

    // Save
    // Every per-game value the OK button stores, handed to [putExtra] one key at a time.
    // save() writes them onto the shortcut; the unsaved-changes check collects them into a map instead, so the two can never disagree about what changed.
    fun writeExtras(putExtra: (String, String?) -> Unit) {
        val screenSize = if (selectedScreenSize == "Custom") {
            val w = customWidth.trim(); val h = customHeight.trim()
            if (w.matches(Regex("[0-9]+")) && h.matches(Regex("[0-9]+"))) {
                val wi = w.toInt(); val hi = h.toInt()
                if (wi % 2 == 0 && hi % 2 == 0) "${wi}x${hi}" else Container.DEFAULT_SCREEN_SIZE
            } else Container.DEFAULT_SCREEN_SIZE
        } else {
            StringUtils.parseIdentifier(selectedScreenSize)
        }

        val wincomps = winComponents.joinToString(",") { "${it.key}=${it.selectedIndex}" }
        val envVars = if (isLinuxEntry) envVarsStr else com.winlator.star.core.SyncSupport.stripSyncVars(envVarsStr)
        val cpuList = cpuListViewRef.value?.getCheckedCPUListAsString() ?: shortcut.getExtra("cpuList", shortcut.container.getCPUList(true))
        val linuxClientCpuList = linuxClientCpuListViewRef.value?.getCheckedCPUListAsString()
            ?: shortcut.getExtra("linuxClientCpuList", shortcut.container.getCPUList(true))
        val linuxGameCpuList = linuxGameCpuListViewRef.value?.getCheckedCPUListAsString()
            ?: shortcut.getExtra("linuxGameCpuList", shortcut.container.getCPUList(true))

        val b64PresetId = box64Presets.getOrElse(selectedBox64PresetIndex) { null }?.id ?: Box64Preset.COMPATIBILITY
        val fexPresetId = fexCorePresets.getOrElse(selectedFexCorePresetIndex) { null }?.id ?: FEXCorePreset.COMPATIBILITY
        val ctrlProfileId = if (selectedControlsProfileIndex == 0) 0
            else controlsProfiles.getOrElse(selectedControlsProfileIndex - 1) { null }?.id ?: 0

        val midiVal = if (midiList.isNotEmpty() && selectedMidi == midiList.firstOrNull()) "" else selectedMidi
        val startupIdx = startupSelectionEntries.indexOf(selectedStartupSelection).coerceAtLeast(0)
        val numCtrl = (numControllersEntries.indexOf(selectedNumControllers) + 1).coerceAtLeast(1)

        run {
            putExtra("execArgs", execArgs.ifEmpty { null })
            if (isEpicShortcut) putExtra("epicEos", if (epicEosEnabled) "1" else "0")
            if (isEpicShortcut) putExtra("epicOvtForce", if (epicOvtForce) "1" else "0")
            if (isEpicShortcut) putExtra("epicOffline", if (epicOffline) "1" else "0")
            if (isEpicShortcut) putExtra("epicOverlay", if (epicOverlayEnabled) "1" else "0")
            steamBigPicture?.let { putExtra(com.winlator.star.store.WindowsSteamClient.EXTRA_BIG_PICTURE, if (it) "1" else "0") }
            if (xboxShipsRuntime) putExtra(com.winlator.star.store.xbox.XboxRuntime.NEXUS_RUNTIME_EXTRA, if (xboxNexusRuntime) "1" else "0")
            putExtra("screenSize", screenSize)
            // #413: "" (Container Default) -> null -> putExtra removes the key, so launch re-inherits the
            // container each time (true inherit, not a snapshot). "0"/"1"/"2" store the Center/Top/Bottom override.
            putExtra("screenAlignment", screenAlignment.ifEmpty { null })
            putExtra("graphicsDriver", StringUtils.parseIdentifier(selectedGfxDriver))
            putExtra("graphicsDriverConfig", graphicsDriverConfig)
            // Display backend override: "" clears the extra (use container default) via putExtra(null).
            // A "Force Wayland" the container's layer can't honour displayed as X11, so X11 is saved.
            // Not for a Linux entry: its backend isn't shown as a choice and the launch path pins
            // Wayland regardless, so saving must hand back exactly what the entry already carried.
            putExtra("displayBackend",
                if (!isLinuxEntry && displayBackendOverride == Container.DISPLAY_BACKEND_WAYLAND && !containerWaylandCapable) Container.DISPLAY_BACKEND_X11
                else displayBackendOverride.ifEmpty { null })
            // Wayland game driver override: "" clears the extra (container default).
            putExtra("waylandGameDriver", waylandGameDriverOverride.ifEmpty { null })
            putExtra(com.winlator.star.core.LinuxVulkanDriver.EXTRA, linuxVulkanDriverOverride.ifEmpty { null })
            // HDR output override: "" clears the extra (container default).
            putExtra(com.winlator.star.display.WaylandHdr.EXTRA, waylandHdrOverride.ifEmpty { null })
            // Unreal Engine HDR override: "" clears the extra (container default).
            putExtra(com.winlator.star.core.UnrealHdr.EXTRA, unrealHdrOverride.ifEmpty { null })
            // Upscaler, once edited: every ns* key while the game has its own values, none otherwise. Not for a Linux entry.
            if (!isLinuxEntry && ns.touched) {
                val nsExtras = if (ns.overridden) ns.settings.toExtras() else null
                com.winlator.star.core.neuralscale.NeuralScaleKeys.ALL.forEach { putExtra(it, nsExtras?.get(it)) }
            }
            // TV tab (display.ExternalDisplay) — per game, no container fallback, so these are always
            // written as a plain "1"/"0" (there is no inherit sentinel to preserve). tvModeId 0 = leave
            // the TV on whatever output mode it is already running.
            putExtra(com.winlator.star.display.ExternalDisplay.EXTRA_LAUNCH, if (tvLaunch) "1" else "0")
            putExtra(com.winlator.star.display.ExternalDisplay.EXTRA_MODE_ID, tvModeId.toString())
            putExtra(com.winlator.star.display.ExternalDisplay.EXTRA_MATCH_RES, if (tvMatchRes) "1" else "0")
            putExtra("renderer", StringUtils.parseIdentifier(selectedRenderer))
            putExtra("sfCompatMode", if (sfCompatMode) "1" else "0")
            // Gyro per-game overrides (read by the launch resolver in XServerDisplayActivity).
            putExtra("gyroEnabled", if (gyroEnabled) "1" else "0")
            putExtra("gyroTarget", gyroTarget.toString())
            putExtra("gyroActivator", gyroActivator.toString())
            putExtra("gyroActivationMode", gyroActivationMode.toString())
            putExtra("gyroMode", gyroMode.toString())
            putExtra("gyroSensitivity", gyroSensitivity.toString())
            putExtra("gyroInvertX", if (gyroInvertX) "1" else "0")
            putExtra("gyroInvertY", if (gyroInvertY) "1" else "0")
            // Vulkan per-game overrides (read by resolvedRendererNative/SwapRB/PresentMode at launch).
            putExtra("native", if (vkNative) "true" else "false")
            putExtra("swapRB", if (vkSwapRB) "true" else "false")
            putExtra("presentMode", vkPresentMode)
            putExtra("nativeBackend", vkNativeBackend)
            putExtra("rendererDriverId", vkRendererDriverId)
            putExtra("renderScale", if (renderScale == "1.0") null else renderScale)
            // "In-game refresh rate" per-game override: both extras written together, "" = inherit the
            // container (store null so the extra is cleared, not left empty → keeps the shortcut default).
            putExtra("maxGameRefreshRate", maxGameRefreshRate.ifEmpty { null })
            putExtra("unlockGameRefreshRate", unlockGameRefreshRate.ifEmpty { null })
            putExtra("frameGenEngine", frameGenEngine)
            putExtra("lsfgModel", lsfgModel.takeIf { it != shortcut.container.lsfgModel })
            putExtra("lsfg4MotionDetail", lsfg4MotionDetail.takeIf { it != shortcut.container.lsfg4MotionDetail })
            putExtra("fpsLimiterEnabled", if (fpsLimiterEnabled) "1" else "0")
            // Override-when-different: write the per-game key only when it differs from the global
            // default; otherwise null clears the extra so the game re-inherits (hasExtra=false).
            putExtra("sustainedPerfMode", perfExtraOrNull(sustainedPerfMode, com.winlator.star.perf.PerformanceSettings.sustainedPerfMode.value))
            putExtra("perfPriorityBoost", perfExtraOrNull(perfPriorityBoost, com.winlator.star.perf.PerformanceSettings.perfPriorityBoost.value))
            putExtra("preferBigCores", perfExtraOrNull(preferBigCores, com.winlator.star.perf.PerformanceSettings.preferBigCores.value))
            for (rk in com.winlator.star.perf.PerfRootApplier.ROOT_KEYS)
                putExtra(rk, perfExtraOrNull(rootOverrides[rk] ?: false, com.winlator.star.perf.PerformanceSettings.rootDefaultValue(rk)))
            putExtra("dxwrapper", StringUtils.parseIdentifier(selectedDxWrapper))
            putExtra("dxwrapperConfig", dxWrapperConfig)
            // Belt-and-suspenders: never persist Audio=directaudio for a layer that can't load it (the
            // grey-out blocks a fresh pick; this catches an already-set one edited without touching it).
            putExtra("audioDriver", StringUtils.parseIdentifier(selectedAudioDriver).let {
                if (it == "directaudio" && !directAudioSupported) Container.DEFAULT_AUDIO_DRIVER else it
            })
            putExtra("emulator", StringUtils.parseIdentifier(selectedEmulator))
            putExtra("emulator64", if (selectedEmulator64 == emulator64Entries.first()) null
                                   else StringUtils.parseIdentifier(selectedEmulator64))
            putExtra("midiSoundFont", midiVal.ifEmpty { null })
            putExtra("lc_all", lcAll)
            // #71: write the per-game mode override (or null = use container default) and clear the
            // legacy boolean so it can never shadow the new key.
            putExtra("fullscreenMode", if (fullscreenModeOverride < 0) null else fullscreenModeOverride.toString())
            putExtra("fullscreenStretched", null)
            putExtra("autoCloseOnExit", if (autoCloseOnExit) "1" else "0")
            gameMods.write(putExtra)
            // Controller and rumble overrides: "" clears the game's own value, so it follows the container.
            // DirectInput visibility goes in the inputType / exclusiveXInput extras older builds read.
            val ownDInput: Boolean? = dinputOwn.ifEmpty { null }?.let { it == "1" }
            putExtra(DInputVisibility.EXTRA_EXCLUSIVE, ownDInput?.let { "1" })
            putExtra(DInputVisibility.EXTRA_INPUT_TYPE, ownDInput?.let { DInputVisibility.inputTypeFor(it).toString() })
            putExtra(DInputVibration.EXTRA, dinputVibrationOwn.ifEmpty { null })
            // Direct controller replaces the per-API values (which would otherwise still decide).
            putExtra(com.winlator.star.core.DirectController.EXTRA, directControllerOwn.ifEmpty { null })
            putExtra(BannerinXInput.EXTRA_KEY, null)
            putExtra(BannerinXInput.EXTRA_SWITCHING, null)
            putExtra(BannerinDInput.EXTRA_KEY, null)
            putExtra(GameXInputDlls.EXTRA_OVER_GAME, if (xinputOverGameDll) "1" else null)
            putExtra(StickPacing.EXTRA, stickPacingOwn.ifEmpty { null })
            putExtra(ControllerIdentity.EXTRA, identityOwn.ifEmpty { null })
            putExtra("disableXinput", if (disabledXInput) "1" else null)
            putExtra("vibrationMode", vibrationModeOwn.ifEmpty { null })
            putExtra("vibrationIntensity", vibrationIntensityOwn.ifEmpty { null })
            putExtra(RumbleMotors.EXTRA, rumbleMotorsOwn.ifEmpty { null })
            putExtra("simTouchScreen", if (simTouchScreen) "1" else "0")
            // Empty = clear the extra so the game re-inherits the container's Player Slots.
            putExtra("controllerSlotOverrides", controllerSlotOverridesJson.ifEmpty { null })
            // #333: empty = re-inherit the container's auto-hide setting.
            putExtra("autoHideControlsOnPad", autoHideControlsOnPad.ifEmpty { null })
            putExtra("numControllers", numCtrl.toString())
            putExtra("box64Version", selectedBox64Version)
            putExtra("box64Preset", b64PresetId)
            putExtra("fexcoreVersion", selectedFexCoreVersion)
            putExtra("fexcorePreset", fexPresetId)
            putExtra("box64ecVersion", selectedBox64ECVersion.ifEmpty { null })
            putExtra("forceSsbs", forceSsbs.ifEmpty { null })
            putExtra("syncCpuTopology", syncCpuTopology.ifEmpty { null })
            putExtra(com.winlator.star.core.IdleThrottle.KEY, idleThrottle.ifEmpty { null })
            putExtra("controlsProfile", if (ctrlProfileId > 0) ctrlProfileId.toString() else null)
            putExtra("startupSelection", startupIdx.toString())
            // Persist the Custom enabled set alongside the selection (launch reads it only when
            // the selection is Custom). Written regardless so switching presets keeps the picks.
            putExtra("startupServices", startupServicesEnabled.joinToString(","))
            putExtra("sharpnessEffect", selectedSharpnessEffect)
            putExtra("sharpnessLevel", sharpnessLevel.toString())
            putExtra("sharpnessDenoise", sharpnessDenoise.toString())
            putExtra("reshadeLoadout", reshadeLoadout.loadoutJsonOrNull())
            putExtra("reshadeMode", reshadeLoadout.mode)
            putExtra("reshadeParams", reshadeLoadout.paramsJsonOrNull())
            putExtra("reshadeEffect", reshadeLoadout.firstEffectName())
            putExtra("wincomponents", wincomps)
            putExtra("envVars", envVars.ifEmpty { null })
            // Sync override: only a pick that differs from the container's is stored (null clears the
            // extra = follow the container). A pick the layer can't run saves as what it resolves to.
            if (!isLinuxEntry) {
                putExtra(com.winlator.star.core.SyncMode.EXTRA,
                    syncOverride?.let { o -> syncCaps?.resolve(o) ?: o }?.takeIf { it != containerSyncEffective })
                // Fast OpenGL override: "" clears the extra (follow the container). Kept as picked while
                // it's locked, so a later layer/driver/backend change brings the choice back.
                putExtra(com.winlator.star.core.FastOpenGL.EXTRA, fastGlOverride.ifEmpty { null })
                putExtra(com.winlator.star.core.FastOpenGL.FPS_HUD.extra, glFpsHudOverride.ifEmpty { null })
                putExtra(com.winlator.star.core.FastOpenGL.VSYNC_OFF.extra, glVsyncOffOverride.ifEmpty { null })
            }
            putExtra("cpuList", cpuList)
            // Only a Linux entry draws the two pickers, so only a Linux entry writes their keys — a
            // Wine shortcut keeps exactly the extras it had.
            if (isLinuxEntry) {
                putExtra("linuxClientCpuList", linuxClientCpuList)
                putExtra("linuxGameCpuList", linuxGameCpuList)
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_GLTHREAD, if (linuxGlThread) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_LAZY_DESCRIPTORS, if (linuxLazyDescriptors) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_NO_GL_ERROR, if (linuxNoGlError) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_STEAMDECK, if (linuxDeckMode) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_CHANNEL, linuxSteamChannel.ifEmpty { null })
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_SCALER, linuxScaler.ifEmpty { null })
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_FILTER, linuxFilter.ifEmpty { null })
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_FILL_SCREEN, if (linuxFillScreen) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_IDTECH3, if (linuxIdTech3) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_BUTTONS, if (linuxSteamButtons) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_DOUBLE_BACK_QAM, if (linuxDoubleBackQam) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_NO_XALIA, if (linuxNoXalia) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_PROOT_NO_SECCOMP, if (linuxProotNoSeccomp) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_OFFLINE, if (linuxOffline) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_TU_SYSMEM, linuxTurnipSysmem.ifEmpty { null })
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_TOUCH, linuxTouch.ifEmpty { null })
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_APP_GAMES, if (linuxAppGames) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_SHARE_SAVES, if (linuxShareSaves) "1" else "0")
                putExtra(com.winlator.star.linux.LinuxTuning.EXTRA_GAMES_FOLDERS,
                    linuxGamesFolders.joinToString(com.winlator.star.linux.LinuxAppGames.FOLDER_SEPARATOR).ifEmpty { null })
            }
        }
    }

    fun save() {
        if (xboxNotInstalled) return
        val newName = name.trim()
        if (newName.isNotEmpty() && newName != shortcut.name) {
            renameShortcut(shortcut, newName)
        }
        writeExtras { key, value -> shortcut.putExtra(key, value) }
        shortcut.saveData()
    }

    // ── Unsaved-changes check ──
    // What OK would store right now. CPU lists are compared as sets, since CPUListView and the stored string can order the same picks differently.
    fun formSignature(): Map<String, String?> {
        val sig = linkedMapOf<String, String?>()
        writeExtras { key, value -> sig[key] = value }
        for (k in listOf("cpuList", "linuxClientCpuList", "linuxGameCpuList")) {
            sig[k] = sig[k]?.split(',')?.map { it.trim() }?.filter { it.isNotEmpty() }?.distinct()?.sorted()?.joinToString(",")
        }
        sig["name"] = name.trim().ifEmpty { shortcut.name }
        return sig
    }
    // Taken once the async lists (presets, versions, controls profiles) have landed, since they settle several values. null = never dirty.
    var cleanSignature by remember { mutableStateOf<Map<String, String?>?>(null) }
    LaunchedEffect(archLoaded) {
        if (archLoaded && cleanSignature == null) cleanSignature = runCatching { formSignature() }.getOrNull()
    }
    var showUnsavedPrompt by remember { mutableStateOf(false) }
    // Back, tap outside, ✕ and Cancel all come here: they close straight away unless there are edits OK hasn't stored.
    val requestClose: () -> Unit = {
        val clean = cleanSignature
        val dirty = clean != null && runCatching { formSignature() != clean }.getOrDefault(false)
        if (dirty) showUnsavedPrompt = true else onDismiss()
    }
    // The Container row's hand-off. The move works on the stored file, so pending edits are stored first.
    val changeContainer: (() -> Unit)? = if (onChangeContainer == null || isLinuxEntry || xboxNotInstalled) null else fun() {
        val clean = cleanSignature
        if (clean != null && runCatching { formSignature() != clean }.getOrDefault(false)) save()
        onChangeContainer()
    }

    // Panel refresh rates (drives whether the "In-game refresh rate" row exists) — hoisted so the D-pad
    // order list below can account for that conditional row.
    val panelRates = remember {
        com.winlator.star.widget.XServerView.getSupportedRefreshRates(
            if (android.os.Build.VERSION.SDK_INT >= 30) context.display
            else (context.getSystemService(android.content.Context.WINDOW_SERVICE)
                    as android.view.WindowManager).defaultDisplay)
    }

    // The ORDERED, currently-visible focusable ids (mirrors the render conditionals below). Rebuilt each
    // recomposition so conditional rows (custom W/H, SF/Vulkan blocks, refresh, MIDI, gyro block) drop in
    // and out of the D-pad order automatically. Now that each tab is its own screen, only the SELECTED
    // tab's controls are in the order — the tab selector ("tabs", Left/Right switches tabs) plus the
    // title-close and OK/Cancel are always present. Tab content on Win/Env/Advanced is touch-navigable.
    // The Components tab's controls come and go with what is stored and listed, which only the tab
    // knows, so it publishes its own ordered ids (ScLinuxComponentsTab) and they are spliced in here.
    var linuxComponentIds by remember { mutableStateOf(emptyList<String>()) }
    val dpadIds = buildList {
        add("titleX")
        when (selectedTab) {
            0 -> { // General
                add("name")
                if (!isLinuxEntry) add("execArgs")
                if (changeContainer != null) add("container")
                add("screenSize")
                if (selectedScreenSize == "Custom") { add("customW"); add("customH") }
                add("screenAlignment")
                add("selectIcon")
                // The Wine/X11 graphics stack is not registered for a Linux entry, so the D-pad
                // cursor can never land on a row that isn't drawn (see the render conditionals).
                if (!isLinuxEntry) { add("syncMode"); add("displayBackend"); add("openglHelp"); add("fastOpenGL"); add("glFpsHud"); add("glVsyncOff") }
                add("gfxDriver")   // the compositor driver: live on the gamescope path too
                if (effectiveWaylandShortcut && !isLinuxEntry) {
                    add("waylandAdvanced"); add("waylandDriverCfg")
                    if (waylandAdvancedOpen) add("waylandGameDriver")
                }
                if (isLinuxEntry) add("linuxVulkanDriver")
                if (isLinuxEntry) {
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_GLTHREAD)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_LAZY_DESCRIPTORS)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_NO_GL_ERROR)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_STEAMDECK)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_CHANNEL)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_SCALER)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_FILTER)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_BUTTONS)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_DOUBLE_BACK_QAM)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_FILL_SCREEN)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_IDTECH3)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_OFFLINE)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_NO_XALIA)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_PROOT_NO_SECCOMP)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_TU_SYSMEM)
                    add(com.winlator.star.linux.LinuxTuning.EXTRA_APP_GAMES)
                    if (linuxAppGames) add(com.winlator.star.linux.LinuxTuning.EXTRA_SHARE_SAVES)
                    linuxGamesFolders.forEach { add("linuxGamesFolderRemove:$it") }
                    add("linuxGamesFolderAdd")
                }
                if (effectiveWaylandShortcut || isLinuxEntry) add(com.winlator.star.display.WaylandHdr.EXTRA)
                if (!effectiveWaylandShortcut && !isLinuxEntry) { add("gfxWrapper"); add("gfxConfig") } // hidden on Wayland (X11 shims/tuning)
                if (!isLinuxEntry) {
                    add(com.winlator.star.core.UnrealHdr.EXTRA)
                    add("dxWrapper"); add("dxConfig"); add("renderer")
                    if (!effectiveWaylandShortcut && selectedRenderer == "SurfaceFlinger") add("sfCompat")
                    if (!effectiveWaylandShortcut && selectedRenderer == "Vulkan") { add("vkNative"); add("vkColors"); add("vkPresent"); if (vkNative) add("vkBackend"); add("vkDriver") }
                    add("renderScale")
                    if (panelRates.isNotEmpty()) add("refresh")
                }
                add("frameGen")
                if (frameGenEngine == "lsfg-native") add("lsfgModel")
                if (frameGenEngine == "lsfg-native" && lsfgModel != Container.LSFG_MODEL_3_1) add("lsfg4MotionDetail")
                add("fpsLimiter"); add("audio")
                if (!isLinuxEntry) {
                    add("emulator")
                    if (isArm64EC && box64ECInstalled) add("emulator64")
                    if (midiList.isNotEmpty()) add("midi")
                    add("lcAll")
                }
                add("fullscreen")
                if (!isLinuxEntry) add("autoClose")
                if (!isLinuxEntry && gameMods.mods.isNotEmpty()) add("mods")
            }
            4 -> { // Controller
                if (!isLinuxEntry) {
                    add("directController"); add("xinputOverGameDll"); add("stickPacing")
                    if (StickPacing.parse(stickPacingOwn)?.let { it.mode != StickPacing.MODE_OFF } == true) add("stickPacingHz")
                    add("controllerIdentity"); add("disableXInput")
                }
                val vibMode = vibrationModeOwn.toIntOrNull() ?: shortcut.container.getVibrationMode()
                add("vibrationMode")
                if (vibMode != Container.VIBRATION_MODE_OFF) {
                    add("vibrationIntensity")
                    if (vibrationIntensityOwn.isNotEmpty()) add("vibrationIntensityValue")
                }
                if (vibMode == Container.VIBRATION_MODE_CONTROLLER || vibMode == Container.VIBRATION_MODE_BOTH) add("rumbleMotors")
                add("simTouch")
                if (!isLinuxEntry) add("numControllers")
                add("gyroEnabled")
                if (gyroEnabled) {
                    add("gyroMode"); add("gyroTarget"); add("gyroActivator")
                    if (gyroActivator != Container.GYRO_ACTIVATOR_ALWAYS) add("gyroActivationMode")
                    add("gyroSensitivity"); add("gyroInvertX"); add("gyroInvertY")
                }
            }
            5 -> { // TV — only reachable while the tab exists (see tvTabVisible)
                add("tvLaunch")
                // A display advertising a single mode renders as a read-only row, so it takes no focus.
                if (com.winlator.star.display.ExternalDisplay.selectableModes(tvDisplay).size > 1) add("tvModeId")
                add("tvMatchRes")
            }
            6 -> addAll(linuxComponentIds) // Components — Linux entries only (see tabIndices)
            7 -> addAll(com.winlator.star.ui.neuralscale.NeuralScaleUi.visibleIds(ns.settings, useContainer = ns.overridden, allowDownload = true)) // NPU
        }
        add("tabs"); add("cancel"); add("ok")
    }
    // After a section switch (L1/R1 or touch) the D-pad cursor may point at a control the new section
    // doesn't have: move it to that section's first control (index 1, just past the title close).
    // Untouched for touch users, whose cursor stays null.
    LaunchedEffect(selectedTab) {
        val f = dp.focusedId
        if (f != null && f !in dpadIds) dp.focusedId = dpadIds.getOrNull(1)
    }
    // Seed the root focus so the editor receives D-pad from the first frame (it's its own Dialog window).
    LaunchedEffect(Unit) { runCatching { dp.rootFocus.requestFocus() } }

    val isPortrait = LocalConfiguration.current.orientation == Configuration.ORIENTATION_PORTRAIT

    Dialog(
        onDismissRequest = requestClose,
        properties = DialogProperties(usePlatformDefaultWidth = false)
    ) {
        DeckDialogBars()
        DeckDialogScaled {
            Surface(
                // A DEFINITE height (not fillMaxHeight fraction): inside a Dialog the window height is
                // effectively unbounded, so fillMaxHeight(fraction) silently no-ops and the Surface
                // wrapped its content — which left a dead band under the footer and kept the weighted
                // content from expanding. A concrete dp height propagates bounded constraints, so the
                // inner Column fills it and the footer pins flush to the bottom, mirroring the top bar.
                modifier = Modifier.fillMaxWidth(0.95f)
                    .height((LocalConfiguration.current.screenHeightDp * 0.92f).dp)
                    .settingsDpad(dp, { dpadIds }, requestClose),
                shape = MaterialTheme.shapes.large,
                color = MaterialTheme.colorScheme.surface,
                tonalElevation = 6.dp
            ) {
                // Fill the fixed-height Surface so the weighted content region actually expands and the
                // footer pins to the real bottom edge. Without this the Column wrapped its content and
                // floated near the top, leaving a large dead band under the OK/Cancel bar.
                Column(modifier = Modifier.fillMaxSize()) {
                    // Title bar — compact: minimal vertical padding + a shrunk close button so the
                    // header (and its footer twin below) don't eat vertical space, most noticeable in
                    // landscape where height is scarce.
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(horizontal = 16.dp, vertical = 3.dp),
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        Text(shortcut.name, style = MaterialTheme.typography.titleMedium, modifier = Modifier.weight(1f))
                        DpButton(dp, "titleX", onActivate = requestClose) {
                            IconButton(onClick = requestClose, modifier = Modifier.size(28.dp)) {
                                Icon(Icons.Default.Close, contentDescription = "Close")
                            }
                        }
                    }
                    Divider(color = DividerColor)
                    if (xboxNotInstalled) Text(
                        "Not installed yet: these settings apply once the game is downloaded (launch options › Download).",
                        style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.tertiary,
                        modifier = Modifier.padding(horizontal = 16.dp, vertical = 6.dp))

                    // Scrollable tab content — ONE region shared by both orientations (portrait pins the
                    // tab strip above it; landscape puts the rail beside it). Scrolls internally so the
                    // Cancel/OK footer stays pinned. Branch labels are tab indices: General(0),
                    // Win Components(1), Env Vars(2), Advanced(3), Controller(4). General and Controller are
                    // authored next to each other because both came from the old single top form; the
                    // Controller TAB sits last (index 4).
                    val contentScroll = rememberScrollState()
                    val mainContent: @Composable () -> Unit = {
                        Column(
                            modifier = Modifier.fillMaxSize()
                                .then(if (xboxNotInstalled) Modifier.alpha(0.4f).pointerInput(Unit) {
                                    awaitPointerEventScope {
                                        while (true) awaitPointerEvent(androidx.compose.ui.input.pointer.PointerEventPass.Initial).changes.forEach { it.consume() }
                                    }
                                } else Modifier)
                                .verticalScroll(contentScroll).padding(12.dp),
                            verticalArrangement = Arrangement.spacedBy(8.dp)
                        ) {
                            when (selectedTab) {
                                0 -> Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        // Name
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            DpField(
                                dp, "name",
                                value = name,
                                onValueChange = { name = it },
                                label = stringResource(R.string.name),
                                modifier = Modifier.weight(1f),
                                singleLine = true
                            )
                            LinuxHelp(isLinuxEntry, R.string.help_linux_name) { helpRes = it }
                        }

                        // Exec Args — appended to the Wine start command. A Linux entry's Exec line is
                        // never run as written (linuxSessionArgs decides from the extras), so there is
                        // nothing for arguments to be appended to.
                        if (!isLinuxEntry) {
                            DpField(
                                dp, "execArgs",
                                value = execArgs,
                                onValueChange = { execArgs = it },
                                label = stringResource(R.string.exec_arguments),
                                modifier = Modifier.fillMaxWidth()
                            )
                        }

                        // Storage — where this game's files currently live, and (unless it's already on
                        // C:) a one-tap "Move to Drive C" that copies the folder onto native app storage.
                        // Games that stream assets over FUSE-backed shared storage stall; from C: they run.
                        // Both this and Executable below describe a Windows install under a drive letter;
                        // a Linux entry has neither, and the client owns where its games live.
                        if (!isLinuxEntry) StorageRow(shortcut, onMoveToDriveC)

                        // Executable — the .exe this shortcut launches, with a one-tap repoint to a
                        // different exe in the same game (launcher → real exe, dx11 ↔ dx9, a config tool).
                        if (onChangeExe != null && !isLinuxEntry) {
                            val currentExeName = remember(shortcut) {
                                CopyGameToDriveC.parse(shortcut).exeWin.substringAfterLast('\\').substringAfterLast('/')
                            }
                            Row(
                                verticalAlignment = Alignment.CenterVertically,
                                modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
                            ) {
                                Column(modifier = Modifier.weight(1f)) {
                                    Text("Executable", fontSize = 14.sp)
                                    Text(
                                        currentExeName.ifEmpty { "Unknown" },
                                        fontSize = 11.sp,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        maxLines = 1,
                                        overflow = TextOverflow.Ellipsis,
                                    )
                                }
                                Spacer(Modifier.width(8.dp))
                                OutlinedButton(onClick = onChangeExe) {
                                    Icon(
                                        Icons.Filled.SwapHoriz,
                                        contentDescription = null,
                                        modifier = Modifier.size(18.dp),
                                    )
                                    Spacer(Modifier.width(6.dp))
                                    Text("Change…")
                                }
                            }
                        }

                        // Container — which container this game runs in, with a hand-off to move it to another.
                        if (changeContainer != null) ContainerRow(dp, shortcut.container.name, changeContainer)

                        StoreOptionRows(
                            isEpicShortcut, epicEosEnabled, { epicEosEnabled = it }, epicOvtForce, { epicOvtForce = it },
                            epicOffline, { epicOffline = it }, epicOverlayEnabled, { epicOverlayEnabled = it },
                            xboxShipsRuntime, xboxNexusRuntime, { xboxNexusRuntime = it },
                            steamBigPicture, { steamBigPicture = it },
                        )

                        // Screen size
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            DpDrop(
                                dp, "screenSize",
                                label = stringResource(R.string.screen_size),
                                options = screenSizeEntries,
                                selected = selectedScreenSize,
                                onSelect = { selectedScreenSize = it },
                                modifier = Modifier.weight(1f)
                            )
                            IconButton(onClick = { helpRes = if (isLinuxEntry) R.string.help_linux_screen_size else R.string.help_screen_size }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                        }
                        if (selectedScreenSize == "Custom") {
                            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                                DpField(
                                    dp, "customW",
                                    value = customWidth,
                                    onValueChange = { customWidth = it },
                                    label = "Width",
                                    modifier = Modifier.weight(1f),
                                    singleLine = true,
                                    onRightId = "customH"
                                )
                                DpField(
                                    dp, "customH",
                                    value = customHeight,
                                    onValueChange = { customHeight = it },
                                    label = "Height",
                                    modifier = Modifier.weight(1f),
                                    singleLine = true,
                                    onLeftId = "customW"
                                )
                            }
                        }

                        // Screen alignment (#413) — per-game override. Sentinel value "" = inherit the
                        // container (Container Default); "0"/"1"/"2" = Center/Top/Bottom. Reuses the same
                        // strings the container editor + in-game drawer show, plus the shared "Use container
                        // default" inherit label used by the refresh dropdown above.
                        run {
                            val saValues = listOf("", "0", "1", "2")
                            val saLabels = listOf(
                                stringResource(R.string.use_container_default),
                                stringResource(R.string.screen_alignment_center),
                                stringResource(R.string.screen_alignment_top),
                                stringResource(R.string.screen_alignment_bottom)
                            )
                            val saIdx = saValues.indexOf(screenAlignment).coerceAtLeast(0)
                            // Applies on X11 and Wayland alike (the compositor fits the desktop the same way).
                            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                DpDrop(
                                    dp, "screenAlignment",
                                    label = stringResource(R.string.screen_alignment),
                                    options = saLabels,
                                    selected = saLabels[saIdx],
                                    onSelect = { screenAlignment = saValues[saLabels.indexOf(it)] },
                                    modifier = Modifier.weight(1f)
                                )
                                LinuxHelp(isLinuxEntry, R.string.help_linux_screen_alignment) { helpRes = it }
                            }
                        }

                        // Icon
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                            iconBitmap?.let { bmp ->
                                Image(
                                    bitmap = bmp.asImageBitmap(),
                                    contentDescription = null,
                                    modifier = Modifier.size(48.dp)
                                )
                            }
                            Box(modifier = Modifier.weight(1f)) {
                                DpButton(dp, "selectIcon", onActivate = { showIconPickMenu = true }, modifier = Modifier.fillMaxWidth()) {
                                    OutlinedButton(onClick = { showIconPickMenu = true }, modifier = Modifier.fillMaxWidth()) {
                                        Text("Select Icon")
                                    }
                                }
                                DropdownMenu(expanded = showIconPickMenu, onDismissRequest = { showIconPickMenu = false }) {
                                    DropdownMenuItem(text = { Text("Browse files") }, onClick = {
                                        showIconPickMenu = false
                                        iconPickerInAppLauncher.launch(InAppFilePicker.buildIntent(context, InAppFilePicker.IMAGES, "Select icon image"))
                                    })
                                    DropdownMenuItem(text = { Text("Pick via system…") }, onClick = {
                                        showIconPickMenu = false
                                        iconPickerLauncher.launch("image/*")
                                    })
                                }
                            }
                            LinuxHelp(isLinuxEntry, R.string.help_linux_icon) { helpRes = it }
                        }

                        // "What is all this?" — the same newcomer glossary the container editor shows,
                        // reused verbatim so the per-game editor's terms match the container's.
                        TextButton(onClick = { glossaryQuery = "" }) {
                            Text("❔  What is all this?")
                        }

                        // Sync (esync / ntsync / fsync / wineserver) — follows the container unless this game
                        // picks otherwise. D-pad: Left/Right step through the runnable modes, A goes back
                        // to the container's. Not for a Linux entry: no Wine of ours runs there.
                        if (!isLinuxEntry) {
                            val runnable = com.winlator.star.core.SyncMode.ALL.filter { syncCaps?.isAvailable(it) ?: (it != com.winlator.star.core.SyncMode.FSYNC && it != com.winlator.star.core.SyncMode.NTSYNC) }
                            SideEffect {
                                dp.actions["syncMode"] = ControlActions(
                                    activate = { syncOverride = null },
                                    onLeft = { runnable.getOrNull(runnable.indexOf(syncEffective) - 1)?.let(pickSync) },
                                    onRight = { runnable.getOrNull(runnable.indexOf(syncEffective) + 1)?.let(pickSync) },
                                )
                            }
                            com.winlator.star.ui.components.SyncModeSelector(
                                selected = syncEffective,
                                caps = syncCaps,
                                helper = when {
                                    syncOverrideUnavailable && syncCaps != null ->
                                        com.winlator.star.ui.components.syncSwitchedBackNotice(syncOverride!!, syncLayer, syncCaps!!)
                                    syncOverriding -> "$syncEffective for this game only (container: $containerSyncEffective)."
                                    else -> "Following the container: $containerSyncEffective."
                                },
                                onPick = pickSync,
                                focused = dp.isFocused("syncMode"),
                                onUseContainer = if (syncOverriding) ({ syncOverride = null }) else null,
                                onHelp = { helpRes = R.string.help_sync_mode },
                                modifier = Modifier.dpadBringIntoView(dp, "syncMode"),
                            )
                        }

                        // Display backend override (per-game): default to the container, or force
                        // X11 / Wayland. Wayland greys the Renderer group below (compositor replaces it)
                        // and the driver-config button (the game runs on the Proton's bundled Turnip).
                        // gamescope is a Wayland client and the launch path pins the backend to Wayland
                        // for a Linux entry whatever this says, so there is no choice left to offer.
                        if (!isLinuxEntry) {
                            val dbLabels = listOf("Use container default", "Force X11", "Force Wayland")
                            val dbValues = listOf("", Container.DISPLAY_BACKEND_X11, Container.DISPLAY_BACKEND_WAYLAND)
                            // A stored "Force Wayland" the container's layer can't honour shows as the
                            // effective backend (Force X11); see containerWaylandCapable above.
                            val waylandStoredUnusable =
                                displayBackendOverride == Container.DISPLAY_BACKEND_WAYLAND && !containerWaylandCapable
                            val dbIdx = if (waylandStoredUnusable) 1
                                        else dbValues.indexOf(displayBackendOverride).coerceAtLeast(0)
                            DpDrop(
                                dp, "displayBackend",
                                label = "Display backend",
                                options = dbLabels,
                                selected = dbLabels[dbIdx],
                                disabledOptions = if (containerWaylandCapable) emptySet() else setOf(dbLabels[2]),
                                onSelect = {
                                    val picked = dbValues[dbLabels.indexOf(it)]
                                    displayBackendOverride =
                                        if (picked == Container.DISPLAY_BACKEND_WAYLAND && !containerWaylandCapable) Container.DISPLAY_BACKEND_X11
                                        else picked
                                }
                            )
                            if (effectiveWaylandShortcut) {
                                Text(
                                    "Wayland (experimental): renders through the embedded compositor " +
                                        "(winewayland). Needs " + com.winlator.star.core.WineWaylandSupport.LAYER_HINT +
                                        ". The game renders on the Turnip bundled with that " +
                                        "Proton — the graphics-driver picker only affects the compositor. " +
                                        "DX wrapper (DXVK/VKD3D) settings apply as on X11. Renderer " +
                                        "options below don't apply.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            } else if (!containerWaylandCapable) {
                                Text(
                                    "Wayland needs " + com.winlator.star.core.WineWaylandSupport.LAYER_HINT +
                                        ". The selected layer does not include winewayland and its Wayland Turnip.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                if (waylandStoredUnusable || shortcut.container.isWaylandBackend) {
                                    Text(
                                        if (waylandStoredUnusable)
                                            "This game was set to Force Wayland, but the container's Proton layer is not Wayland-capable: it runs on X11 and will be saved as Force X11."
                                        else
                                            "The container is set to Wayland, but its Proton layer is not Wayland-capable: the game runs on X11.",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.error
                                    )
                                }
                            }
                        }

                        // OpenGL card (per-game): Fast / Show FPS / Vsync off, each `Auto | On | Off` (Auto =
                        // follow the container), under one "?" and a summary of what the game will get. Fast
                        // is locked to Auto with Wayland (always on there) or with a short X11 reason.
                        // D-pad: the "?" and each row are stops; Left/Right step the pills, A goes back to Auto.
                        // Launch-only (EGL vs GLX is fixed when the game starts), so there is no drawer twin.
                        if (!isLinuxEntry) {
                            val glOptions = com.winlator.star.ui.components.OPENGL_OVERRIDES
                            val fpsSw = com.winlator.star.core.FastOpenGL.FPS_HUD
                            val vsyncSw = com.winlator.star.core.FastOpenGL.VSYNC_OFF
                            val pickFastGl: (String) -> Unit = { v -> if (fastGlLocked == null || v.isEmpty()) fastGlOverride = v }
                            val pickFps: (String) -> Unit = { v -> glFpsHudOverride = v }
                            val pickVsync: (String) -> Unit = { v -> glVsyncOffOverride = v }
                            val stepActions = { value: String, pick: (String) -> Unit ->
                                ControlActions(
                                    activate = { pick("") },
                                    onLeft = { glOptions.getOrNull(glOptions.indexOf(value) - 1)?.let(pick) },
                                    onRight = { glOptions.getOrNull(glOptions.indexOf(value) + 1)?.let(pick) },
                                )
                            }
                            SideEffect {
                                dp.actions["openglHelp"] = ControlActions(activate = { helpRes = R.string.help_opengl_settings })
                                dp.actions["fastOpenGL"] = stepActions(fastGlOverride, pickFastGl)
                                dp.actions[fpsSw.extra] = stepActions(glFpsHudOverride, pickFps)
                                dp.actions[vsyncSw.extra] = stepActions(glVsyncOffOverride, pickVsync)
                            }
                            val containerFast = shortcut.container.isFastOpenGL()
                            val containerFps = fpsSw.containerOn(shortcut.container.getExtra(fpsSw.extra))
                            val containerVsync = vsyncSw.containerOn(shortcut.container.getExtra(vsyncSw.extra))
                            val fastEffective = effectiveWaylandShortcut || (fastGlLocked == null &&
                                com.winlator.star.core.FastOpenGL.requested(if (containerFast) "1" else "0", fastGlOverride))
                            com.winlator.star.ui.components.OpenGLCard(
                                onHelp = { helpRes = R.string.help_opengl_settings },
                                summary = com.winlator.star.ui.components.openGLSummary(
                                    fastEffective,
                                    fpsSw.requested(if (containerFps) "1" else "0", glFpsHudOverride),
                                    vsyncSw.requested(if (containerVsync) "1" else "0", glVsyncOffOverride)),
                                helpFocused = dp.isFocused("openglHelp"),
                                modifier = Modifier.dpadBringIntoView(dp, "openglHelp"),
                            ) {
                                com.winlator.star.ui.components.OpenGLCardRow(
                                    com.winlator.star.ui.components.OPENGL_FAST_ICON, "Fast",
                                    com.winlator.star.ui.components.openGLFastNote(fastGlLocked),
                                    focused = dp.isFocused("fastOpenGL"),
                                    modifier = Modifier.dpadBringIntoView(dp, "fastOpenGL"),
                                ) {
                                    com.winlator.star.ui.components.OpenGLPills(fastGlOverride,
                                        autoOn = containerFast || effectiveWaylandShortcut, locked = fastGlLocked != null, onPick = pickFastGl)
                                }
                                com.winlator.star.ui.components.OpenGLCardRow(
                                    com.winlator.star.ui.components.OPENGL_FPS_ICON, "Show FPS", null,
                                    focused = dp.isFocused(fpsSw.extra),
                                    modifier = Modifier.dpadBringIntoView(dp, fpsSw.extra),
                                ) {
                                    com.winlator.star.ui.components.OpenGLPills(glFpsHudOverride,
                                        autoOn = containerFps, locked = false, onPick = pickFps)
                                }
                                com.winlator.star.ui.components.OpenGLCardRow(
                                    com.winlator.star.ui.components.OPENGL_VSYNC_ICON, "Vsync off", null,
                                    focused = dp.isFocused(vsyncSw.extra),
                                    modifier = Modifier.dpadBringIntoView(dp, vsyncSw.extra),
                                ) {
                                    com.winlator.star.ui.components.OpenGLPills(glVsyncOffOverride,
                                        autoOn = containerVsync, locked = false, onPick = pickVsync)
                                }
                            }
                        }

                        // Graphics Driver + wrapper manager (cloud). Under Wayland the wrapper flavour is
                        // irrelevant: the compositor loads the installed Turnip named by the "version" key of
                        // graphicsDriverConfig (XServerDisplayActivity's Wayland resolve → adrenotools), and the
                        // game renders on the Proton's bundled Wayland Turnip. So the flavour dropdown is swapped
                        // for a "Compositor driver" picker over the installed Turnip ids that writes ONLY the
                        // version key back (see withGraphicsDriverVersion); the config button stays live.
                        var showWrapperManager by remember { mutableStateOf(false) }
                        val gfxContext = LocalContext.current
                        var compositorChoices by remember { mutableStateOf<List<String>>(emptyList()) }
                        var compositorChoicesLoaded by remember { mutableStateOf(false) }
                        // Wayland GAME driver choices + the variant Auto resolves to (native probe, off-main
                        // under graphicsProbeMutex with the compositor choices; cached after the first run).
                        var waylandGameDriverValues by remember { mutableStateOf<List<String>>(emptyList()) }
                        // Imported Linux ICDs, for a Linux entry's draw-driver row (same probe pass).
                        var linuxVulkanDriverValues by remember { mutableStateOf<List<String>>(emptyList()) }
                        var waylandAutoPick by remember { mutableStateOf(com.winlator.star.core.WaylandGameDriver.autoVariantIfKnown()) }
                        LaunchedEffect(effectiveWaylandShortcut, isLinuxEntry) {
                            if (!effectiveWaylandShortcut && !isLinuxEntry) return@LaunchedEffect
                            compositorChoices = compositorDriverChoices(gfxContext) // same source as the config dialog
                            compositorChoicesLoaded = true
                            waylandGameDriverValues = com.winlator.star.core.WaylandGameDriver.optionValues(gfxContext)
                            waylandAutoPick = waylandAutoVariant(gfxContext)
                            linuxVulkanDriverValues = com.winlator.star.core.LinuxVulkanDriver.optionValues(gfxContext)
                        }
                        val compositorVersion = GraphicsDriverConfigDialog.getVersion(graphicsDriverConfig) ?: ""
                        // Two different drivers are involved in a Linux session and only one of them is
                        // chosen here. This row picks the ANDROID driver the app's own compositor loads to
                        // import the session's finished frames and put them on screen - it is live on this
                        // path, and "System" here is a black screen. What the client and its games render
                        // WITH is the Linux-built driver inside the runtime, which no row here touches.
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            if (effectiveWaylandShortcut || isLinuxEntry) {
                                DpDrop(
                                    dp, "gfxDriver",
                                    // Named for what it does on each path. On a Linux entry the distinction
                                    // matters: this is the Android driver that DISPLAYS the session, while a
                                    // separate Linux driver inside the runtime is what draws it.
                                    label = if (isLinuxEntry) "Display driver (Android side)" else stringResource(R.string.graphics_driver),
                                    options = compositorChoices,
                                    selected = compositorDriverLabel(compositorVersion, compositorChoices, compositorChoicesLoaded),
                                    onSelect = { graphicsDriverConfig = withGraphicsDriverVersion(graphicsDriverConfig, it) },
                                    modifier = Modifier.weight(1f)
                                )
                            } else {
                                DpDrop(
                                    dp, "gfxDriver",
                                    label = stringResource(R.string.graphics_driver),
                                    options = graphicsDriverEntries,
                                    selected = selectedGfxDriver,
                                    onSelect = { selectedGfxDriver = it },
                                    modifier = Modifier.weight(1f),
                                    onRightId = "gfxWrapper"
                                )
                            }
                            IconButton(onClick = {
                                helpRes = if (isLinuxEntry) R.string.help_linux_display_driver
                                          else R.string.help_graphics_driver
                            }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                            // Wrappers are X11 game-driver shims: nothing on the Wayland path uses them,
                            // so the manager button is left out there (the "?" stays).
                            if (!effectiveWaylandShortcut && !isLinuxEntry) {
                                DpButton(dp, "gfxWrapper", onActivate = { showWrapperManager = true }, onLeftId = "gfxDriver") {
                                    IconButton(onClick = { showWrapperManager = true }) {
                                        Icon(Icons.Default.CloudDownload, contentDescription = stringResource(R.string.wrapper_manager_open))
                                    }
                                }
                            }
                        }
                        if (showWrapperManager) WrapperManagerDialog(onDismiss = {
                            showWrapperManager = false
                            wrapperRefreshKey++ // pick up a just-imported/deleted wrapper
                        })
                        // Driver configuration is X11 tuning; on Wayland its only live field (the Turnip
                        // version) is covered by the Compositor driver dropdown, so the button is hidden.
                        // The Wayland branch is also where HDR output lives, and that one DOES reach a
                        // Linux session (the compositor gates HDR for every Wayland session, gamescope
                        // included), so a Linux entry takes it with the driver rows conditioned off.
                        if (!effectiveWaylandShortcut && !isLinuxEntry) {
                            DpButton(dp, "gfxConfig", onActivate = { showGfxConfig = true }, modifier = Modifier.fillMaxWidth()) {
                                OutlinedButton(onClick = { showGfxConfig = true }, modifier = Modifier.fillMaxWidth()) {
                                    Text("${stringResource(R.string.graphics_driver)}: ${GraphicsDriverConfigDialog.getVersion(graphicsDriverConfig)}")
                                }
                            }
                        } else {
                            // A Linux session has two drivers and the row above picked the wrong half of
                            // the pair on its own: that one DISPLAYS, this one DRAWS - the client's UI
                            // through the runtime's Zink and every game the client launches through
                            // Proton. Imported "-Linux" zips only; "" leaves the runtime's own driver in
                            // place. A stored id whose import is gone stays listed and labelled, and the
                            // launch path falls back to the runtime's driver for it.
                            if (isLinuxEntry) {
                                // The row above is live on this path and "System"/a missing driver is a
                                // black screen here too, so the same warning applies - it used to be
                                // inside the Wayland-only branch below.
                                if (compositorDriverUnusable(compositorVersion, compositorChoices, compositorChoicesLoaded, linux = true)) {
                                    Text(
                                        "The display driver above cannot show this session. \"System\" or a driver that is no "
                                            + "longer installed leaves the compositor on the system Vulkan, which shows a black screen.",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.error
                                    )
                                    Spacer(Modifier.height(8.dp))
                                }
                                val linuxValues = if (linuxVulkanDriverOverride.isEmpty() || linuxVulkanDriverOverride in linuxVulkanDriverValues)
                                    linuxVulkanDriverValues.ifEmpty { listOf("") }
                                else linuxVulkanDriverValues + linuxVulkanDriverOverride
                                val linuxLabels = linuxValues.map { com.winlator.star.core.LinuxVulkanDriver.optionLabel(gfxContext, it) }
                                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                    DpDrop(
                                        dp, "linuxVulkanDriver",
                                        label = "Draw driver (Linux runtime)",
                                        options = linuxLabels,
                                        selected = linuxLabels[linuxValues.indexOf(linuxVulkanDriverOverride).coerceAtLeast(0)],
                                        onSelect = { linuxVulkanDriverOverride = linuxValues[linuxLabels.indexOf(it)] },
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_linux_draw_driver }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                                Text(
                                    com.winlator.star.core.LinuxVulkanDriver.HELP_TEXT
                                            + if (linuxVulkanDriverValues.size > 1) ""
                                              else " Nothing imported yet: Contents \u2192 Installed \u2192 Linux runtime drivers.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))

                                // Performance switches for the chain that draws the client's interface.
                                // They make that chain cheaper rather than asking for more hardware.
                                // None of them is device-proven.
                                // Change ONE, launch, and read the HUD; the session's device.txt says what was set when the number was taken.
                                Text("Performance (experimental)", style = MaterialTheme.typography.titleSmall)
                                Spacer(Modifier.height(4.dp))
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_GLTHREAD,
                                    "Threaded GL (mesa_glthread)", linuxGlThread,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(
                                        com.winlator.star.linux.LinuxTuning.EXTRA_GLTHREAD)) { linuxGlThread = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_LAZY_DESCRIPTORS,
                                    "Lazy descriptors (ZINK_DESCRIPTORS)", linuxLazyDescriptors,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(
                                        com.winlator.star.linux.LinuxTuning.EXTRA_LAZY_DESCRIPTORS)) { linuxLazyDescriptors = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_NO_GL_ERROR,
                                    "Skip GL error checks (MESA_NO_ERROR)", linuxNoGlError,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(
                                        com.winlator.star.linux.LinuxTuning.EXTRA_NO_GL_ERROR)) { linuxNoGlError = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_STEAMDECK,
                                    "Steam Deck mode (-steamdeck)", linuxDeckMode,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(
                                        com.winlator.star.linux.LinuxTuning.EXTRA_STEAMDECK)) { on ->
                                    if (on) confirmDeckMode = true else linuxDeckMode = false
                                }
                                if (linuxDeckMode) {
                                    Text(
                                        "Deck mode is on: games do not receive the controller. If a Steam Client update shows under System that will not install, do not press Apply on it.",
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.error
                                    )
                                }
                                if (confirmDeckMode) {
                                    OutlinedAlertDialog(
                                        onDismissRequest = { confirmDeckMode = false },
                                        title = { Text("Turn on Steam Deck mode?") },
                                        text = {
                                            Text(
                                                "Deck mode makes the Steam client behave as it does on a Steam Deck and adds the Quick Access Menu.\n\n"
                                                    + "Known problems, found on device:\n"
                                                    + "\u2022 Games stop receiving the controller. Steam's own menus still work, but in a game the pad does nothing.\n"
                                                    + "\u2022 The client may show a Steam Client update under System that will not install. Deck mode now uses the Steam Deck beta channel to avoid it, but if it appears, do not press Apply.\n"
                                                    + "\u2022 The Quick Access Menu's performance overlay is new and not yet tried on a device.\n\n"
                                                    + "The scaling controls below do the useful part without it, and the in-game drawer's FPS limit caps the frame rate. Turn Deck mode off again if a game stops responding to the controller."
                                            )
                                        },
                                        confirmButton = {
                                            TextButton(onClick = { linuxDeckMode = true; confirmDeckMode = false }) { Text("Turn on anyway") }
                                        },
                                        dismissButton = {
                                            TextButton(onClick = { confirmDeckMode = false }) { Text("Keep it off") }
                                        },
                                    )
                                }
                                val channelLabels = com.winlator.star.linux.LinuxTuning.STEAM_CHANNELS.map {
                                    when (it) {
                                        "" -> if (linuxDeckMode) "Automatic (Steam Deck beta, for Deck mode)" else "Automatic (public beta)"
                                        "publicbeta" -> "Public beta"
                                        else -> "Steam Deck beta"
                                    }
                                }
                                DpDrop(
                                    dp, com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_CHANNEL,
                                    label = "Steam client update channel",
                                    options = channelLabels,
                                    selected = channelLabels[com.winlator.star.linux.LinuxTuning.STEAM_CHANNELS.indexOf(linuxSteamChannel).coerceAtLeast(0)],
                                    onSelect = { linuxSteamChannel = com.winlator.star.linux.LinuxTuning.STEAM_CHANNELS[channelLabels.indexOf(it).coerceAtLeast(0)] }
                                )
                                val scalerLabels = com.winlator.star.linux.LinuxTuning.SCALERS.map { if (it.isEmpty()) "Default" else it.replaceFirstChar(Char::uppercase) }
                                DpDrop(
                                    dp, com.winlator.star.linux.LinuxTuning.EXTRA_SCALER,
                                    label = "Scaling mode",
                                    options = scalerLabels,
                                    selected = scalerLabels[com.winlator.star.linux.LinuxTuning.SCALERS.indexOf(linuxScaler).coerceAtLeast(0)],
                                    onSelect = { linuxScaler = com.winlator.star.linux.LinuxTuning.SCALERS[scalerLabels.indexOf(it).coerceAtLeast(0)] }
                                )
                                val filterLabels = com.winlator.star.linux.LinuxTuning.FILTERS.map {
                                    when (it) {
                                        "" -> "Default"
                                        "fsr", "nis", "sgsr" -> it.uppercase()
                                        else -> it.replaceFirstChar(Char::uppercase)
                                    }
                                }
                                DpDrop(
                                    dp, com.winlator.star.linux.LinuxTuning.EXTRA_FILTER,
                                    label = "Scaling filter",
                                    options = filterLabels,
                                    selected = filterLabels[com.winlator.star.linux.LinuxTuning.FILTERS.indexOf(linuxFilter).coerceAtLeast(0)],
                                    onSelect = { linuxFilter = com.winlator.star.linux.LinuxTuning.FILTERS[filterLabels.indexOf(it).coerceAtLeast(0)] }
                                )
                                Text(
                                    "Scaling mode and filter only matter when a game renders below the session's resolution. "
                                        + "FSR, NIS and SGSR upscale and sharpen; SGSR is Qualcomm's, made for Adreno.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))

                                // The Steam client switches. The in-game drawer's Steam client section shows the same
                                // ones and saves to the same extras; there they apply live where they can.
                                Text("Steam client", style = MaterialTheme.typography.titleSmall)
                                Spacer(Modifier.height(4.dp))
                                val touchLabels = listOf("App setting (the Touchscreen switch)", "Touchscreen", "Touchpad")
                                DpDrop(
                                    dp, com.winlator.star.linux.LinuxTuning.EXTRA_TOUCH,
                                    label = "Touch",
                                    options = touchLabels,
                                    selected = touchLabels[com.winlator.star.linux.LinuxTuning.TOUCH_CHOICES.indexOf(linuxTouch).coerceAtLeast(0)],
                                    onSelect = { linuxTouch = com.winlator.star.linux.LinuxTuning.TOUCH_CHOICES[touchLabels.indexOf(it).coerceAtLeast(0)] }
                                )
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_BUTTONS,
                                    "On-screen Steam and Quick Access buttons", linuxSteamButtons,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_STEAM_BUTTONS)) { linuxSteamButtons = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_DOUBLE_BACK_QAM,
                                    "Double Back opens Quick Access", linuxDoubleBackQam,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_DOUBLE_BACK_QAM)) { linuxDoubleBackQam = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_FILL_SCREEN,
                                    "Stretch games to fill the screen", linuxFillScreen,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_FILL_SCREEN)) { linuxFillScreen = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_IDTECH3,
                                    "Quake-engine games windowed", linuxIdTech3,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_IDTECH3)) { linuxIdTech3 = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_OFFLINE,
                                    "Offline mode (no sign-in to Valve)", linuxOffline,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_OFFLINE)) { linuxOffline = it }
                                Text(
                                    "Touchscreen sends fingers to Steam as real touches (Big Picture scrolls under one); Touchpad moves the pointer with a drag and clicks with a tap. "
                                        + "The buttons sit in the top corners: Steam's menu on the left, its Quick Access Menu on the right. "
                                        + "With double Back, one Back press still opens the in-game drawer. "
                                        + "Stretch keeps a game that shrinks its window (FlatOut after Resume game) filling the screen. "
                                        + "Quake III, Team Arena, Return to Castle Wolfenstein and Jedi Academy run windowed at the session's size, the one way they start here. "
                                        + "Offline mode starts Steam without signing in to Valve, and installed games still launch; it needs one online sign-in on this device first. "
                                        + "The in-game drawer has all of these too, and changes them without restarting, except offline mode, which applies at the next session.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))
                                Text("Troubleshooting", style = MaterialTheme.typography.titleSmall)
                                Spacer(Modifier.height(4.dp))
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_NO_XALIA,
                                    "Xalia off (PROTON_USE_XALIA=0)", linuxNoXalia,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_NO_XALIA)) { linuxNoXalia = it }
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_PROOT_NO_SECCOMP,
                                    "proot without seccomp (PROOT_NO_SECCOMP)", linuxProotNoSeccomp,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(com.winlator.star.linux.LinuxTuning.EXTRA_PROOT_NO_SECCOMP)) { linuxProotNoSeccomp = it }
                                val sysmemLabels = listOf("Automatic (A710/A720/A722 drivers)", "On", "Off")
                                DpDrop(
                                    dp, com.winlator.star.linux.LinuxTuning.EXTRA_TU_SYSMEM,
                                    label = "Turnip sysmem rendering (TU_DEBUG=sysmem)",
                                    options = sysmemLabels,
                                    selected = sysmemLabels[com.winlator.star.linux.LinuxTuning.TU_SYSMEM_CHOICES.indexOf(linuxTurnipSysmem).coerceAtLeast(0)],
                                    onSelect = { linuxTurnipSysmem = com.winlator.star.linux.LinuxTuning.TU_SYSMEM_CHOICES[sysmemLabels.indexOf(it).coerceAtLeast(0)] }
                                )
                                Text(
                                    "Xalia off is on by default: xalia costs every game CPU time under FEX, so turn it off only for a game that needs its gamepad navigation. "
                                        + "The others are only for a device that misbehaves. "
                                        + "proot without seccomp is slower, for a device whose seccomp gets in the way. "
                                        + "Sysmem rendering is what the A710/A720/A722 driver builds need; Automatic turns it on for those imports. "
                                        + "A TU_DEBUG in the env vars below wins.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))

                                // The app's own games in the client's library (LinuxAppGames and the runtime's bannerlator-steam-shortcuts).
                                Text("Your games in Steam", style = MaterialTheme.typography.titleSmall)
                                Spacer(Modifier.height(4.dp))
                                PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_APP_GAMES,
                                    "Show my Games-tab games in Steam", linuxAppGames,
                                    com.winlator.star.linux.LinuxTuning.defaultOn(
                                        com.winlator.star.linux.LinuxTuning.EXTRA_APP_GAMES)) { linuxAppGames = it }
                                if (linuxAppGames) {
                                    PerfEditRow(dp, com.winlator.star.linux.LinuxTuning.EXTRA_SHARE_SAVES,
                                        "Share saves with the app", linuxShareSaves,
                                        com.winlator.star.linux.LinuxTuning.defaultOn(
                                            com.winlator.star.linux.LinuxTuning.EXTRA_SHARE_SAVES)) { linuxShareSaves = it }
                                }
                                Text(
                                    "Games you added in the Games tab show in Steam's library under Non-Steam and run with Steam's Proton. "
                                        + "Steam's own games are already there, and Epic and Amazon games need the app's own launch, so those are left out. "
                                        + "Shared saves: the game's Documents, AppData and Saved Games folders are the same ones its container uses, so progress carries over both ways. "
                                        + "Do not run the same game in the app and in Steam at the same time.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(4.dp))
                                Text("Games folders", fontSize = 13.sp)
                                for (folder in linuxGamesFolders) {
                                    Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                                        Text(folder, fontSize = 12.sp, modifier = Modifier.weight(1f))
                                        DpButton(dp, "linuxGamesFolderRemove:$folder",
                                            onActivate = { linuxGamesFolders = linuxGamesFolders - folder }) {
                                            TextButton(onClick = { linuxGamesFolders = linuxGamesFolders - folder }) { Text("Remove") }
                                        }
                                    }
                                }
                                DpButton(dp, "linuxGamesFolderAdd", onActivate = { gamesFolderPicker.launch(null) }) {
                                    TextButton(onClick = { gamesFolderPicker.launch(null) }) { Text("Add a games folder\u2026") }
                                }
                                Text(
                                    "Each folder inside a games folder is one game; the app picks the program to start in it. They show in Steam the same way.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))
                                Text(
                                    "Threaded GL, lazy descriptors and skipped GL error checks make the chain that draws the client's interface cheaper. "
                                        + "None is proven on this device yet, so change one at a time.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                                Spacer(Modifier.height(8.dp))
                            }
                            if (!isLinuxEntry) {
                            // "System"/empty falls back to the system libvulkan, which can't import the
                            // game's dmabufs (black screen) — mirrors XServerDisplayActivity's resolve; so
                            // does an id that is no longer installed. Warn only.
                            if (compositorDriverUnusable(compositorVersion, compositorChoices, compositorChoicesLoaded)) {
                                Text(
                                    """Wayland needs a Turnip driver here. "System" or a missing driver cannot import the game's frames and shows a black screen.""",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.error
                                )
                            }
                            // What the one pick drives (same rules as the container editor).
                            val blobPicked = remember(compositorVersion) {
                                com.winlator.star.core.WaylandAdapter.isProprietaryBlob(gfxContext, compositorVersion)
                            }
                            val effectiveGameChoice = waylandGameDriverOverride.ifEmpty { shortcut.container.waylandGameDriver }
                            val adapterActive = remember(effectiveGameChoice, compositorVersion) {
                                com.winlator.star.core.WaylandGameDriver.adapterActive(gfxContext, effectiveGameChoice, compositorVersion)
                            }
                            Text(
                                when {
                                    blobPicked -> "Qualcomm's own driver cannot put Wayland frames on screen, so the screen uses a " +
                                        "bundled Turnip automatically" + (if (waylandAdapterChoice) " and the game renders on the bundled " +
                                        "Wayland Turnip (the adapter needs a Turnip driver here)." else ".")
                                    adapterActive -> "Used for the game (through the Wayland adapter) and for putting its frames on screen."
                                    else -> "Used by the Wayland compositor to put frames on screen; the game renders on the " +
                                        "Wayland game driver under Advanced."
                                },
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                            Spacer(Modifier.height(8.dp))
                            // The Wayland game driver (per-game): "Use container default (<its label>)" first, then
                            // Adapter / bundled variants / imported Linux ICDs (a stored auto shows as the adapter,
                            // which it resolves to: WaylandGameDriver.editorChoice). A stored imported:<id> whose
                            // import is gone stays listed (labelled missing); launch falls back for it. The bundled
                            // and imported choices are the fallback, under an expander folded while the effective
                            // choice is the adapter. The gear: this game's Wayland adapter settings (profile and
                            // switches, GPU name spoof, memory cap, UBWC hint) in its graphicsDriverConfig, blank
                            // adapter keys inheriting the container's.
                            run {
                                val containerChoice = shortcut.container.waylandGameDriver
                                val overrideShown = if (waylandGameDriverOverride.isEmpty()) ""
                                    else com.winlator.star.core.WaylandGameDriver.editorChoice(gfxContext, waylandGameDriverOverride)
                                val values = listOf("") + (
                                    if (overrideShown.isEmpty() || overrideShown in waylandGameDriverValues) waylandGameDriverValues
                                    else waylandGameDriverValues + overrideShown)
                                val labels = values.map {
                                    if (it.isEmpty()) "Use container default (" + com.winlator.star.core.WaylandGameDriver.optionLabel(gfxContext, containerChoice, waylandAutoPick) + ")"
                                    else com.winlator.star.core.WaylandGameDriver.optionLabel(gfxContext, it, waylandAutoPick)
                                }
                                val selectedLabel = labels[values.indexOf(overrideShown).coerceAtLeast(0)]
                                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                    Text(
                                        "Wayland game driver: $selectedLabel",
                                        style = MaterialTheme.typography.bodyMedium,
                                        modifier = Modifier.weight(1f)
                                    )
                                    DpButton(dp, "waylandDriverCfg", onActivate = { showWaylandDriverCfg = true }, onLeftId = "waylandAdvanced") {
                                        IconButton(onClick = { showWaylandDriverCfg = true }) {
                                            Icon(Icons.Default.Settings, contentDescription = "Wayland adapter settings")
                                        }
                                    }
                                }
                                DpButton(
                                    dp, "waylandAdvanced",
                                    onActivate = { waylandAdvancedToggled = !waylandAdvancedOpen },
                                    modifier = Modifier.fillMaxWidth(),
                                    onRightId = "waylandDriverCfg"
                                ) {
                                    TextButton(onClick = { waylandAdvancedToggled = !waylandAdvancedOpen }, modifier = Modifier.fillMaxWidth()) {
                                        Icon(if (waylandAdvancedOpen) Icons.Default.ExpandLess else Icons.Default.ExpandMore,
                                            contentDescription = null, modifier = Modifier.size(18.dp))
                                        Spacer(Modifier.width(6.dp))
                                        Text(com.winlator.star.core.WaylandGameDriver.FALLBACK_EXPANDER, modifier = Modifier.weight(1f))
                                    }
                                }
                                if (waylandAdvancedOpen) {
                                    Text(
                                        com.winlator.star.core.WaylandGameDriver.FALLBACK_HINT,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                    DpDrop(
                                        dp, "waylandGameDriver",
                                        label = "Wayland game driver",
                                        options = labels,
                                        selected = selectedLabel,
                                        onSelect = { waylandGameDriverOverride = values[labels.indexOf(it)] },
                                        modifier = Modifier.fillMaxWidth()
                                    )
                                    Text(
                                        com.winlator.star.core.WaylandGameDriver.HELP_TEXT,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                }
                                val spoof = com.winlator.star.core.GpuSpoof.gpuNameOf(graphicsDriverConfig)
                                if (com.winlator.star.core.GpuSpoof.isSpoofing(spoof)) Text(
                                    "GPU name spoof: $spoof (the gear)",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                            Spacer(Modifier.height(8.dp))
                            }
                            // HDR output (per-game): "Use container default (<On/Off>)" / On / Off, see
                            // display.WaylandHdr. On a screen that doesn't report HDR10 the dropdown is greyed
                            // with the reason but still shows what is stored.
                            run {
                                val hdrUnavailable = remember { com.winlator.star.display.WaylandHdr.unavailableReason(gfxContext) }
                                val containerHdr = shortcut.container.isWaylandHdr()
                                val values = listOf("", "1", "0")
                                val labels = listOf("Use container default (" + (if (containerHdr) "On" else "Off") + ")", "On", "Off")
                                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                    DpDrop(
                                        dp, com.winlator.star.display.WaylandHdr.EXTRA,
                                        label = com.winlator.star.display.WaylandHdr.TITLE,
                                        options = labels,
                                        selected = labels[values.indexOf(waylandHdrOverride).coerceAtLeast(0)],
                                        onSelect = { waylandHdrOverride = values[labels.indexOf(it)] },
                                        enabled = hdrUnavailable == null,
                                        modifier = Modifier.weight(1f)
                                    )
                                    LinuxHelp(isLinuxEntry, R.string.help_linux_hdr_output) { helpRes = it }
                                }
                                if (hdrUnavailable != null) {
                                    Text(
                                        hdrUnavailable,
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                }
                                Text(
                                    com.winlator.star.display.WaylandHdr.HELP_TEXT,
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                        }

                        // Everything from here to the Frame Generation row is Wine-side rendering: the
                        // Unreal HDR fix swaps DLLs in the prefix, the DX wrapper and its config are the
                        // prefix's D3D translation, and Renderer / render scale / in-game refresh belong to
                        // the X server and its Wine registry keys. A gamescope session has no prefix and no
                        // X server, and the Linux runtime brings its own D3D stack.
                        if (!isLinuxEntry) {

                        // Unreal Engine HDR (per-game, both backends; under HDR output on Wayland):
                        // "Use container default (<its mode>)" / Off / DirectX 12 fix / DirectX 11. See
                        // core.UnrealHdr; the DirectX 11 notes follow this game's GPU name spoof.
                        run {
                            val containerMode = com.winlator.star.core.UnrealHdr.containerMode(shortcut.container)
                            val values = listOf("") + com.winlator.star.core.UnrealHdr.MODES
                            val labels = values.map {
                                if (it.isEmpty()) "Use container default (" + com.winlator.star.core.UnrealHdr.label(containerMode) + ")"
                                else com.winlator.star.core.UnrealHdr.label(it)
                            }
                            DpDrop(
                                dp, com.winlator.star.core.UnrealHdr.EXTRA,
                                label = com.winlator.star.core.UnrealHdr.TITLE,
                                options = labels,
                                selected = labels[values.indexOf(unrealHdrOverride).coerceAtLeast(0)],
                                onSelect = { unrealHdrOverride = values[labels.indexOf(it)] },
                                modifier = Modifier.fillMaxWidth()
                            )
                            val effectiveMode = unrealHdrOverride.ifEmpty { containerMode }
                            if (effectiveMode == com.winlator.star.core.UnrealHdr.DX11) UnrealHdrDx11Notes(
                                gpuName = com.winlator.star.core.GpuSpoof.gpuNameOf(graphicsDriverConfig),
                                wayland = effectiveWaylandShortcut
                            )
                            Text(
                                com.winlator.star.core.UnrealHdr.help(effectiveWaylandShortcut),
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }

                        // DX Wrapper
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            DpDrop(
                                dp, "dxWrapper",
                                label = stringResource(R.string.dxwrapper),
                                options = dxWrapperEntries,
                                selected = selectedDxWrapper,
                                onSelect = { newWrapper ->
                                    val wasVegas = StringUtils.parseIdentifier(selectedDxWrapper).contains("vegas")
                                    val isVegas = StringUtils.parseIdentifier(newWrapper).contains("vegas")
                                    selectedDxWrapper = newWrapper
                                    // Strip dxvkConfigFile when leaving VEGAS — prevents stale
                                    // VEGAS config path from leaking into plain DXVK+VKD3D.
                                    if (wasVegas && !isVegas) {
                                        val cfg = DXVKConfigDialog.parseConfig(dxWrapperConfig)
                                        val path = cfg.get("dxvkConfigFile")
                                        if (path.isNotEmpty()) {
                                            val stripped = dxWrapperConfig.split(",").filter { !it.startsWith("dxvkConfigFile=") }.joinToString(",")
                                            dxWrapperConfig = stripped
                                        }
                                    }
                                },
                                modifier = Modifier.weight(1f)
                            )
                            IconButton(onClick = { helpRes = R.string.dxwrapper_help_content }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                        }
                        DpButton(dp, "dxConfig", onActivate = {
                            val w = StringUtils.parseIdentifier(selectedDxWrapper)
                            if (w.contains("dxvk") || w.contains("vegas")) showDxvkConfig = true
                            else showWineD3DConfig = true
                        }, modifier = Modifier.fillMaxWidth()) {
                            OutlinedButton(
                                onClick = {
                                    val w = StringUtils.parseIdentifier(selectedDxWrapper)
                                    if (w.contains("dxvk") || w.contains("vegas")) showDxvkConfig = true
                                    else showWineD3DConfig = true
                                },
                                modifier = Modifier.fillMaxWidth()
                            ) { Text("DX Wrapper Config") }
                        }

                        // Renderer (host) — per-game override of the container's OpenGL/Vulkan choice.
                        var showSfWarning by remember { mutableStateOf(false) }
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            // Display only while greyed on Wayland: the compositor is always Vulkan; the
                            // stored X11 choice is kept and returns with the X11 backend.
                            val rendererShown = if (effectiveWaylandShortcut) "Vulkan (Wayland compositor)" else selectedRenderer
                            DpDrop(
                                dp, "renderer",
                                label = stringResource(R.string.renderer),
                                options = if (effectiveWaylandShortcut) listOf(rendererShown) else listOf("OpenGL", "Vulkan", "SurfaceFlinger"),
                                selected = rendererShown,
                                onSelect = {
                                    // SurfaceFlinger is experimental and can reboot some devices — require opt-in.
                                    if (it == "SurfaceFlinger" && selectedRenderer != "SurfaceFlinger") showSfWarning = true
                                    else selectedRenderer = it
                                },
                                enabled = !effectiveWaylandShortcut,
                                modifier = Modifier.weight(1f)
                            )
                            IconButton(onClick = { helpRes = R.string.help_renderer }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                        }
                        if (showSfWarning) {
                            SurfaceFlingerWarningDialog(
                                onConfirm = { selectedRenderer = "SurfaceFlinger"; showSfWarning = false },
                                onDismiss = { showSfWarning = false }
                            )
                        }

                        // SurfaceFlinger colour correction (ASR-only, GN #1620) — only relevant when this
                        // game runs on the SurfaceFlinger renderer, so surface it under that choice.
                        if (!effectiveWaylandShortcut && selectedRenderer == "SurfaceFlinger") {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Column(Modifier.weight(1f)) {
                                    Text(stringResource(R.string.renderer_sf_compat))
                                    Text(
                                        stringResource(R.string.renderer_sf_compat_hint),
                                        style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                }
                                IconButton(onClick = { helpRes = R.string.help_renderer_sf_compat }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                                DpSwitch(dp, "sfCompat", checked = sfCompatMode, onCheckedChange = { sfCompatMode = it })
                            }
                        }

                        // Vulkan renderer per-game overrides — only relevant when this game runs on Vulkan.
                        if (!effectiveWaylandShortcut && selectedRenderer == "Vulkan") {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Text(stringResource(R.string.renderer_native), Modifier.weight(1f))
                                IconButton(onClick = { helpRes = R.string.help_renderer_native }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                                DpSwitch(dp, "vkNative", checked = vkNative, onCheckedChange = { vkNative = it })
                            }
                            // Colors = the game buffer's channel order. BGRA (default) presents as-is; RGBA
                            // swaps R/B (routes through the compositor — native can't swap). Per-game so one
                            // game can differ from the container / its siblings.
                            val vkColorOrders = listOf("BGRA", "RGBA")
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpDrop(
                                    dp, "vkColors",
                                    label = stringResource(R.string.renderer_colors),
                                    options = vkColorOrders,
                                    selected = if (vkSwapRB) "RGBA" else "BGRA",
                                    onSelect = { vkSwapRB = (it == "RGBA") },
                                    modifier = Modifier.weight(1f)
                                )
                                IconButton(onClick = { helpRes = R.string.help_renderer_colors }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                            }
                            // Present mode is ignored under Native Rendering (direct scanout), so grey it out.
                            val vkPmValues = listOf("fifo", "mailbox", "immediate")
                            val vkPmLabels = listOf(
                                stringResource(R.string.renderer_present_mode_fifo),
                                stringResource(R.string.renderer_present_mode_mailbox),
                                stringResource(R.string.renderer_present_mode_immediate)
                            )
                            val vkPmIdx = vkPmValues.indexOf(vkPresentMode).coerceAtLeast(0)
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpDrop(
                                    dp, "vkPresent",
                                    label = stringResource(R.string.renderer_present_mode),
                                    options = vkPmLabels,
                                    selected = vkPmLabels[vkPmIdx],
                                    onSelect = { vkPresentMode = vkPmValues[vkPmLabels.indexOf(it)] },
                                    enabled = !vkNative,
                                    modifier = (if (vkNative) Modifier.alpha(0.5f) else Modifier).weight(1f)
                                )
                                IconButton(onClick = { helpRes = R.string.renderer_present_mode_help_content }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                            }
                            // Native backend — which native path Native Rendering uses. Only meaningful when
                            // Native Rendering is on (matches the container Vulkan cog), so gate on vkNative.
                            if (vkNative) {
                                val vkBackendValues = listOf("auto", "asr", "flip")
                                val vkBackendLabels = listOf(
                                    stringResource(R.string.renderer_native_backend_auto),
                                    stringResource(R.string.renderer_native_backend_asr),
                                    stringResource(R.string.renderer_native_backend_flip)
                                )
                                val vkBackendIdx = vkBackendValues.indexOf(vkNativeBackend).coerceAtLeast(0)
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpDrop(
                                        dp, "vkBackend",
                                        label = stringResource(R.string.renderer_native_backend),
                                        options = vkBackendLabels,
                                        selected = vkBackendLabels[vkBackendIdx],
                                        onSelect = { vkNativeBackend = vkBackendValues[vkBackendLabels.indexOf(it)] },
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_renderer_native_backend }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                            }
                            // Compositor (present-layer) Vulkan driver: System or an installed Turnip. Applies
                            // regardless of native mode, so not gated on vkNative. Matches the container cog.
                            val vkDriverOptions = remember {
                                val installed = try {
                                    com.winlator.star.contents.AdrenotoolsManager(context).enumarateInstalledDrivers()
                                } catch (e: Exception) { arrayListOf<String>() }
                                (listOf("system") + installed).distinct()
                            }
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpDrop(
                                    dp, "vkDriver",
                                    label = stringResource(R.string.renderer_driver_id),
                                    options = vkDriverOptions,
                                    selected = if (vkDriverOptions.contains(vkRendererDriverId)) vkRendererDriverId else "system",
                                    onSelect = { vkRendererDriverId = it },
                                    modifier = Modifier.weight(1f)
                                )
                                IconButton(onClick = { helpRes = R.string.help_renderer_driver }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                            }
                            // FG temporarily forces Mailbox; caption the field so FIFO-while-FG-selected isn't confusing.
                            if (frameGenEngine != "off") {
                                Text(
                                    stringResource(R.string.renderer_present_mode_fg_note),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                        }

                        // Render scale (supersampling) — per-game override of the container default.
                        // Greyed on Wayland (downscale lives in the X11 Vulkan renderer only); displays
                        // "Not used on Wayland" while the stored value is left untouched.
                        run {
                            val renderScaleValues = listOf("1.0", "1.25", "1.5", "2.0")
                            val renderScaleLabels = listOf("Off", "1.25x", "1.5x", "2x")
                            val rsIdx = renderScaleValues.indexOf(renderScale).coerceAtLeast(0)
                            val rsShown = if (effectiveWaylandShortcut) "Not used on Wayland" else renderScaleLabels[rsIdx]
                            DpDrop(
                                dp, "renderScale",
                                label = "Render scale (supersampling)",
                                options = if (effectiveWaylandShortcut) listOf(rsShown) else renderScaleLabels,
                                selected = rsShown,
                                onSelect = { renderScale = renderScaleValues[renderScaleLabels.indexOf(it)] },
                                enabled = !effectiveWaylandShortcut
                            )
                            if (effectiveWaylandShortcut) {
                                Text(
                                    "Not used on Wayland: the compositor has no supersampling downscale. The stored value returns on X11.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                        }

                        // In-game refresh rate — single per-game override of the container default. Options:
                        // Use container default (inherit) / Locked (60) / <rate> Hz / Unlimited. Drives the
                        // two underlying extras (unlock + cap) together; empty = inherit.
                        run {
                            // panelRates is hoisted to the dialog body (so the D-pad order can see this row).
                            if (panelRates.isNotEmpty()) {
                                // Only rates ABOVE 60 are cap options — "Locked (60)" already covers 60.
                                val ratesAbove60 = panelRates.filter { it > 60 }
                                // Sentinel value model: "" = inherit, "locked" = Locked(60), "0" = Unlimited,
                                // "N" = cap N. Maps to the (unlock, cap) extra pair on select.
                                val rrValues = listOf("", "locked", "0") + ratesAbove60.map { it.toString() }
                                val rrLabels = listOf(
                                    stringResource(R.string.use_container_default),
                                    stringResource(R.string.in_game_refresh_locked),
                                    stringResource(R.string.max_game_refresh_rate_unlimited)) +
                                    ratesAbove60.map { "$it Hz" }
                                val currentValue = when {
                                    unlockGameRefreshRate.isEmpty() && maxGameRefreshRate.isEmpty() -> ""
                                    unlockGameRefreshRate == "0" -> "locked"
                                    else -> maxGameRefreshRate.ifEmpty { "0" }
                                }
                                val rrIdx = rrValues.indexOf(currentValue).coerceAtLeast(0)
                                DpDrop(
                                    dp, "refresh",
                                    label = stringResource(R.string.in_game_refresh_rate),
                                    options = rrLabels,
                                    selected = rrLabels[rrIdx],
                                    onSelect = {
                                        when (val v = rrValues[rrLabels.indexOf(it)]) {
                                            ""       -> { unlockGameRefreshRate = "";  maxGameRefreshRate = "" }
                                            "locked" -> { unlockGameRefreshRate = "0"; maxGameRefreshRate = "0" }
                                            else     -> { unlockGameRefreshRate = "1"; maxGameRefreshRate = v }
                                        }
                                    }
                                )
                            }
                        }

                        } // end of the Wine-side rendering rows (see isLinuxEntry above)

                        // Frame Generation engine — per-game override (lsfg grayed without Lossless.dll).
                        run {
                            val fgLabels = listOf(
                                stringResource(R.string.frame_generation_off),
                                stringResource(R.string.frame_generation_bionic),
                                stringResource(R.string.frame_generation_lsfg_native),
                                stringResource(R.string.frame_generation_wfg)
                            )
                            val fgIdx = fgEngines.indexOf(frameGenEngine).coerceAtLeast(0)
                            // FG's mailbox/present-mode delivery only exists on the Vulkan host renderer, so
                            // gate the whole dropdown on Vulkan (grey it out otherwise) — combined with the
                            // existing lsfg-DLL option gate. See ContainerDetailScreen for the rationale.
                            // On Wayland the renderer gate does not apply: FG runs inside the compositor
                            // (always Vulkan) and the drawer arms the engine picked here. See ContainerDetailScreen.
                            // A Linux session always presents through the Vulkan compositor, whatever
                            // its entry's renderer field says (gamescope is a Wayland client of it).
                            val fgVulkan = effectiveWaylandShortcut || isLinuxEntry || selectedRenderer == "Vulkan"
                            val fgShown = fgLabels[fgIdx]
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpDrop(
                                    dp, "frameGen",
                                    label = stringResource(R.string.frame_generation),
                                    options = fgLabels,
                                    selected = fgShown,
                                    onSelect = { frameGenEngine = fgEngines[fgLabels.indexOf(it)] },
                                    enabled = fgVulkan,
                                    disabledOptions = buildSet {
                                        // bionic-fg re-enabled (2.9.4+) — see ContainerDetailScreen note.
                                        if (!lsfgDllAvailable) add(fgLabels[2])   // LSFG Native — needs an imported Lossless.dll
                                    },
                                    modifier = (if (!fgVulkan) Modifier.alpha(0.5f) else Modifier).weight(1f)
                                )
                                IconButton(onClick = { helpRes = R.string.help_frame_generation }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                            }
                            if (!fgVulkan) {
                                Text(
                                    text = stringResource(R.string.frame_generation_requires_vulkan),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                            if (!lsfgDllAvailable) {
                                Text(
                                    text = stringResource(R.string.frame_generation_lsfg_needs_dll),
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                            // LSFG model (Auto / LSFG 4 / LSFG 3.1): the Rust Wayland compositor; Classic Wayland and X11 run 3.1.
                            if (frameGenEngine == "lsfg-native") {
                                val lsfgModels = listOf(Container.LSFG_MODEL_AUTO, Container.LSFG_MODEL_4, Container.LSFG_MODEL_3_1)
                                val lsfgModelLabels = listOf(
                                    stringResource(R.string.frame_generation_lsfg_model_auto),
                                    stringResource(R.string.frame_generation_lsfg_model_4),
                                    stringResource(R.string.frame_generation_lsfg_model_3_1)
                                )
                                DpDrop(
                                    dp, "lsfgModel",
                                    label = stringResource(R.string.frame_generation_lsfg_model),
                                    options = lsfgModelLabels,
                                    selected = lsfgModelLabels[lsfgModels.indexOf(lsfgModel).coerceAtLeast(0)],
                                    onSelect = { lsfgModel = lsfgModels[lsfgModelLabels.indexOf(it).coerceAtLeast(0)] },
                                    enabled = fgVulkan,
                                )
                            }
                            // LSFG 4 motion detail (Low / Medium / High): not for LSFG 3.1.
                            if (frameGenEngine == "lsfg-native" && lsfgModel != Container.LSFG_MODEL_3_1) {
                                val motionDetails = listOf("1", "2", "3")
                                val motionDetailLabels = listOf(
                                    stringResource(R.string.frame_generation_lsfg4_motion_detail_low),
                                    stringResource(R.string.frame_generation_lsfg4_motion_detail_medium),
                                    stringResource(R.string.frame_generation_lsfg4_motion_detail_high)
                                )
                                DpDrop(
                                    dp, "lsfg4MotionDetail",
                                    label = stringResource(R.string.frame_generation_lsfg4_motion_detail),
                                    options = motionDetailLabels,
                                    selected = motionDetailLabels[motionDetails.indexOf(lsfg4MotionDetail).coerceAtLeast(0)],
                                    onSelect = { lsfg4MotionDetail = motionDetails[motionDetailLabels.indexOf(it).coerceAtLeast(0)] },
                                    enabled = fgVulkan,
                                )
                            }
                        }

                        // FPS limiter — per-game override.
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            DpSwitch(dp, "fpsLimiter", checked = fpsLimiterEnabled, onCheckedChange = { fpsLimiterEnabled = it })
                            Spacer(Modifier.width(8.dp))
                            Text(stringResource(R.string.fps_limiter), modifier = Modifier.weight(1f))
                            IconButton(onClick = { helpRes = if (isLinuxEntry) R.string.help_linux_fps_limiter else R.string.help_fps_limiter }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                        }

                        // Power-user performance toggles — collapsed into an expandable "Performance" section
                        // (closed by default) so the shortcut dialog stays short. Each toggle is a compact row;
                        // a per-game toggle is only saved when it differs from the App Settings global default.
                        val anyPerfOverride = sustainedPerfMode != com.winlator.star.perf.PerformanceSettings.sustainedPerfMode.value ||
                            perfPriorityBoost != com.winlator.star.perf.PerformanceSettings.perfPriorityBoost.value ||
                            preferBigCores != com.winlator.star.perf.PerformanceSettings.preferBigCores.value ||
                            com.winlator.star.perf.PerfRootApplier.ROOT_KEYS.any { (rootOverrides[it] ?: false) != com.winlator.star.perf.PerformanceSettings.rootDefaultValue(it) }
                        val perfOverrideCount = (if (sustainedPerfMode != com.winlator.star.perf.PerformanceSettings.sustainedPerfMode.value) 1 else 0) +
                            (if (perfPriorityBoost != com.winlator.star.perf.PerformanceSettings.perfPriorityBoost.value) 1 else 0) +
                            (if (preferBigCores != com.winlator.star.perf.PerformanceSettings.preferBigCores.value) 1 else 0) +
                            com.winlator.star.perf.PerfRootApplier.ROOT_KEYS.count { (rootOverrides[it] ?: false) != com.winlator.star.perf.PerformanceSettings.rootDefaultValue(it) }

                        // Performance — one row opens the full dashboard menu (same as in-game), bound to
                        // this shortcut's saved-per-game toggles. Replaces the old inline toggle list; the
                        // save block below still persists whatever the dialog set (override-when-different).
                        var showPerfDialog by remember { mutableStateOf(false) }
                        // Styled to match the other outlined menu fields (notched "Performance" label +
                        // border + trailing chevron). The read-only field shows the override status; a
                        // transparent overlay Box catches taps so the whole field opens the dashboard
                        // dialog instead of focusing the text field.
                        Box(Modifier.fillMaxWidth().padding(vertical = 4.dp)) {
                            OutlinedTextField(
                                value = if (perfOverrideCount > 0) "$perfOverrideCount overridden" else "Global defaults",
                                onValueChange = {},
                                readOnly = true,
                                label = { Text("Performance") },
                                trailingIcon = { Icon(Icons.Default.KeyboardArrowRight, contentDescription = "Open") },
                                // Accent-colored outline so this opener stands out from the grey menu fields.
                                colors = OutlinedTextFieldDefaults.colors(
                                    focusedBorderColor = MaterialTheme.colorScheme.primary,
                                    unfocusedBorderColor = MaterialTheme.colorScheme.primary,
                                    focusedLabelColor = MaterialTheme.colorScheme.primary,
                                    unfocusedLabelColor = MaterialTheme.colorScheme.primary,
                                    focusedTrailingIconColor = MaterialTheme.colorScheme.primary,
                                    unfocusedTrailingIconColor = MaterialTheme.colorScheme.primary,
                                ),
                                modifier = Modifier.fillMaxWidth(),
                            )
                            Box(Modifier.matchParentSize().clickable { showPerfDialog = true })
                        }

                        if (showPerfDialog) {
                            com.winlator.star.ui.PerformanceDashboardDialogPerGame(
                                sustained = sustainedPerfMode, onSustained = { sustainedPerfMode = it },
                                priority = perfPriorityBoost, onPriority = { perfPriorityBoost = it },
                                bigCores = preferBigCores, onBigCores = { preferBigCores = it },
                                rootValue = { rootOverrides[it] ?: false },
                                onRoot = { k, v -> rootOverrides[k] = v },
                                onResetAll = {
                                    sustainedPerfMode = com.winlator.star.perf.PerformanceSettings.sustainedPerfMode.value
                                    perfPriorityBoost = com.winlator.star.perf.PerformanceSettings.perfPriorityBoost.value
                                    preferBigCores = com.winlator.star.perf.PerformanceSettings.preferBigCores.value
                                    for (rk in com.winlator.star.perf.PerfRootApplier.ROOT_KEYS)
                                        rootOverrides[rk] = com.winlator.star.perf.PerformanceSettings.rootDefaultValue(rk)
                                },
                                onDismiss = { showPerfDialog = false },
                            )
                        }

                        // Audio driver
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            DpDrop(
                                dp, "audio",
                                label = stringResource(R.string.audio_driver),
                                options = audioDriverEntries,
                                selected = selectedAudioDriver,
                                disabledOptions = if (!directAudioSupported && directAudioEntry != null) setOf(directAudioEntry) else emptySet(),
                                onSelect = {
                                    selectedAudioDriver = it
                                    // DirectAudio is experimental — warn on select (reuses the HelpDialog surface).
                                    if (StringUtils.parseIdentifier(it) == "directaudio") helpRes = R.string.directaudio_experimental_warning
                                },
                                modifier = Modifier.weight(1f)
                            )
                            val scAudioId = StringUtils.parseIdentifier(selectedAudioDriver)
                            if (scAudioId == "pulseaudio" || scAudioId == "alsa" || scAudioId == "directaudio") {
                                IconButton(onClick = { showScAudioSettings = true }) {
                                    Icon(Icons.Default.Settings, contentDescription = "Audio settings", modifier = Modifier.size(18.dp))
                                }
                            }
                            IconButton(onClick = { helpRes = if (isLinuxEntry) R.string.help_linux_audio_driver else R.string.help_audio_driver }) {
                                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                            }
                        }
                        if (!directAudioSupported && directAudioEntry != null) {
                            Text(
                                com.winlator.star.core.DirectAudioSupport.UNSUPPORTED_NOTE,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                                fontSize = 11.5.sp,
                                modifier = Modifier.padding(start = 4.dp, top = 2.dp)
                            )
                        }
                        if (showScAudioSettings) {
                            AudioSettingsDialog(
                                initial = audioConfigFromEnv(envVarsStr, StringUtils.parseIdentifier(selectedAudioDriver)),
                                scopeLabel = "this game",
                                latencyLive = true,
                                driverLabel = when (StringUtils.parseIdentifier(selectedAudioDriver)) {
                                    "alsa" -> "ALSA"; "pulseaudio" -> "PulseAudio"; "directaudio" -> "DirectAudio"
                                    else -> StringUtils.parseIdentifier(selectedAudioDriver)
                                },
                                driverId = StringUtils.parseIdentifier(selectedAudioDriver),
                                onDismiss = { showScAudioSettings = false },
                                onSave = { cfg ->
                                    envVarsStr = audioConfigToEnv(envVarsStr, cfg, StringUtils.parseIdentifier(selectedAudioDriver))
                                    showScAudioSettings = false
                                }
                            )
                        }

                        // Microphone (DirectAudio only). Opt-in per game, default OFF — a knowingly-granted
                        // permission. ON seeds BANNER_AUDIO_DIRECT_MIC=1 into this shortcut's env; the
                        // DirectAudio driver opens the AAudio INPUT stream itself when the flag is present
                        // (the app never records). Greyed off DirectAudio, since only that driver consumes the
                        // flag today. Keyed on the live envVarsStr so it can't capture a stale value and drift.
                        run {
                            val micCtx = LocalContext.current
                            val micDriverActive = StringUtils.parseIdentifier(selectedAudioDriver) == "directaudio" && directAudioSupported
                            val micOn = com.winlator.star.core.DirectAudioSupport.isMicEnabledInEnv(envVarsStr)
                            val micPermLauncher = rememberLauncherForActivityResult(
                                ActivityResultContracts.RequestPermission()
                            ) { granted ->
                                if (granted) {
                                    envVarsStr = com.winlator.star.core.DirectAudioSupport.withMicEnabled(envVarsStr, true)
                                } else {
                                    envVarsStr = com.winlator.star.core.DirectAudioSupport.withMicEnabled(envVarsStr, false)
                                    Toast.makeText(micCtx, "Microphone permission denied — mic stays off.", Toast.LENGTH_SHORT).show()
                                }
                            }
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Switch(
                                    enabled = micDriverActive,
                                    checked = micOn && micDriverActive,
                                    onCheckedChange = { want ->
                                        if (want) {
                                            if (androidx.core.content.ContextCompat.checkSelfPermission(micCtx, android.Manifest.permission.RECORD_AUDIO)
                                                    == android.content.pm.PackageManager.PERMISSION_GRANTED) {
                                                envVarsStr = com.winlator.star.core.DirectAudioSupport.withMicEnabled(envVarsStr, true)
                                            } else {
                                                micPermLauncher.launch(android.Manifest.permission.RECORD_AUDIO)
                                            }
                                        } else {
                                            envVarsStr = com.winlator.star.core.DirectAudioSupport.withMicEnabled(envVarsStr, false)
                                        }
                                    }
                                )
                                Spacer(Modifier.width(8.dp))
                                Column(Modifier.weight(1f)) {
                                    Text(
                                        "Microphone",
                                        color = if (micDriverActive) MaterialTheme.colorScheme.onSurface else MaterialTheme.colorScheme.onSurfaceVariant
                                    )
                                    Text(
                                        if (micDriverActive) "Let games use the mic (DirectAudio captures input)"
                                        else "Available on the DirectAudio driver",
                                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                                        fontSize = 11.5.sp
                                    )
                                }
                                LinuxHelp(isLinuxEntry, R.string.help_linux_microphone) { helpRes = it }
                            }
                        }

                        // Emulator — display-only relabel (see EmulatorLabels). On arm64ec the non-FEX
                        // backend is wowbox64, and on an x86_64 container this picker is inert (the
                        // launcher always runs bin/box64) so the disabled field must read Box64 instead
                        // of the stored "FEXCore" default. What save() persists is unchanged.
                        // It names which x86 backend the Wine launcher runs under, and the Linux runtime
                        // brings its own FEX; the preset it honours is on the Advanced tab.
                        if (!isLinuxEntry) {
                        val emulatorShown =
                            if (archLoaded && !isArm64EC) EmulatorLabels.box64EntryOf(emulatorEntries)
                            else EmulatorLabels.display(selectedEmulator, isArm64EC)
                        DpDrop(
                            dp, "emulator",
                            label = "Emulator (32-bit)",
                            options = EmulatorLabels.options(emulatorEntries, isArm64EC),
                            selected = emulatorShown,
                            onSelect = {
                                selectedEmulator = EmulatorLabels.fromDisplay(it, emulatorEntries, isArm64EC)
                            },
                            enabled = isArm64EC
                        )

                        // x86-64 translator override (arm64ec only, once a Box64EC component exists).
                        // "Container default" stores no extra: the game follows the container's
                        // Emulator (64-bit) choice, which is what every existing shortcut does.
                        if (isArm64EC && box64ECInstalled) {
                            DpDrop(
                                dp, "emulator64",
                                label = "Emulator (64-bit)",
                                options = emulator64Entries,
                                selected = selectedEmulator64,
                                onSelect = { selectedEmulator64 = it }
                            )
                        }

                        // MIDI
                        if (midiList.isNotEmpty()) {
                            val midiDisplay = midiList.firstOrNull { it == selectedMidi } ?: midiList.first()
                            DpDrop(
                                dp, "midi",
                                label = "MIDI Sound Font",
                                options = midiList,
                                selected = midiDisplay,
                                onSelect = { selectedMidi = it }
                            )
                        }

                        // LC_ALL — goes into the Wine environment (setupXEnvironment), which the gamescope
                        // path returns before ever building; the session's locale comes from the runtime.
                        DpField(
                            dp, "lcAll",
                            value = lcAll,
                            onValueChange = { lcAll = it },
                            label = "LC_ALL",
                            modifier = Modifier.fillMaxWidth(),
                            singleLine = true
                        )
                        } // end of the Wine launcher rows (Emulator / MIDI / LC_ALL)

                        // Fullscreen aspect-ratio mode (#71) — per-game override. Index 0 = use the
                        // container default; indices 1..5 map to Container.FULLSCREEN_OFF/FIT/STRETCH/FILL/INTEGER.
                        val fsOverrideLabels = listOf(
                            stringResource(R.string.fullscreen_mode_default),
                            stringResource(R.string.fullscreen_mode_off),
                            stringResource(R.string.fullscreen_mode_fit),
                            stringResource(R.string.fullscreen_mode_stretch),
                            stringResource(R.string.fullscreen_mode_fill),
                            stringResource(R.string.fullscreen_mode_integer)
                        )
                        val fsOverrideIdx = if (fullscreenModeOverride < 0) 0 else (fullscreenModeOverride + 1)
                            .coerceIn(1, fsOverrideLabels.size - 1)
                        // Applies on X11 and Wayland alike (the compositor fits the desktop the same way).
                        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                            DpDrop(
                                dp, "fullscreen",
                                label = stringResource(R.string.fullscreen_mode),
                                options = fsOverrideLabels,
                                selected = fsOverrideLabels[fsOverrideIdx],
                                onSelect = { sel ->
                                    val idx = fsOverrideLabels.indexOf(sel)
                                    fullscreenModeOverride = if (idx <= 0) -1 else idx - 1
                                },
                                modifier = Modifier.weight(1f)
                            )
                            LinuxHelp(isLinuxEntry, R.string.help_linux_fullscreen_mode) { helpRes = it }
                        }

                        // Close the session when this game exits (per-game override; container default is ON).
                        // The watcher that arms it lives past the gamescope early return and watches for a
                        // Windows exe leaving the prefix, so it never fires for a Linux entry.
                        if (!isLinuxEntry) {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpCheck(dp, "autoClose", checked = autoCloseOnExit, onCheckedChange = { autoCloseOnExit = it })
                                Text("Close when game exits")
                            }
                        }
                        if (!isLinuxEntry) GameModsRow(dp, gameMods)
                                }
                                4 -> Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        // Game Controller and Vibration: the container editor's sections in the same order
                        // and with the same help, each a per-game override whose first choice, "Use
                        // container default (<its value>)", follows the container. The Game Controller rows
                        // are how pads are presented to a Wine game (and its joystick registry keys); a
                        // Linux session's pads arrive as fake-evdev devices, so it shows Vibration only.
                        if (!isLinuxEntry) {
                        SectionBox(title = stringResource(R.string.game_controller)) {
                            val onOffValues = listOf("1", "0")
                            val onOffLabels = listOf("On", "Off")
                            fun onOff(on: Boolean) = if (on) "On" else "Off"
                            // Direct controller (core.DirectController): Direct XInput + Direct DInput as one
                            // switch; DirectInput visibility is automatic and DirectInput vibration always on.
                            OverrideDrop(
                                dp, "directController", stringResource(R.string.direct_controller),
                                onOff(com.winlator.star.core.DirectController.forContainer(shortcut.container)),
                                onOffValues, onOffLabels, directControllerOwn, { directControllerOwn = it },
                                R.string.help_direct_controller_game
                            ) { helpRes = it }
                            // A game that ships its own xinput DLL gets Wine's for that name unless this is on
                            // (core.GameXInputDlls): its copy is then moved aside while the game runs.
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpSwitch(dp, "xinputOverGameDll", checked = xinputOverGameDll, onCheckedChange = { xinputOverGameDll = it })
                                Spacer(Modifier.width(8.dp))
                                Text(stringResource(R.string.bannerin_xinput_over_game_dll), modifier = Modifier.weight(1f))
                                IconButton(onClick = { helpRes = R.string.help_bannerin_xinput_over_game_dll }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                            }
                            // Stick updates (core.StickPacing): the mode here, this game's rate on the slider.
                            val ownPacing = StickPacing.parse(stickPacingOwn)
                            OverrideDrop(
                                dp, "stickPacing", stringResource(R.string.stick_pacing_label),
                                StickPacing.forContainer(shortcut.container).describe(),
                                listOf("auto", "fixed", "off"), listOf("Auto", "Fixed", "Unpaced"),
                                when (ownPacing?.mode) {
                                    StickPacing.MODE_AUTO -> "auto"; StickPacing.MODE_FIXED -> "fixed"; StickPacing.MODE_OFF -> "off"; else -> ""
                                },
                                { v ->
                                    stickPacingOwn = when (v) {
                                        "auto" -> (ownPacing?.takeIf { it.mode == StickPacing.MODE_AUTO } ?: StickPacing.DEFAULT).format()
                                        "fixed" -> (ownPacing?.takeIf { it.mode == StickPacing.MODE_FIXED }
                                            ?: StickPacing(StickPacing.MODE_FIXED, StickPacing.FIXED_DEFAULT)).format()
                                        "off" -> StickPacing(StickPacing.MODE_OFF, 0).format()
                                        else -> ""
                                    }
                                },
                                R.string.help_stick_pacing_game
                            ) { helpRes = it }
                            if (ownPacing != null && ownPacing.mode != StickPacing.MODE_OFF) {
                                DpStickRate(dp, "stickPacingHz", ownPacing) { stickPacingOwn = it.format() }
                            }
                            // Controller identity: what the virtual pads say they are to this game.
                            val identityChoices = remember { ControllerIdentity.wineChoices() }
                            OverrideDrop(
                                dp, "controllerIdentity", stringResource(R.string.controller_identity_label),
                                ControllerIdentity.label(containerIdentity),
                                identityChoices.map { it.value }, identityChoices.map { it.label },
                                identityOwn.ifEmpty { null }?.let { ControllerIdentity.forWine(it) } ?: "",
                                { identityOwn = it },
                                R.string.help_controller_identity_game
                            ) { helpRes = it }
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpCheck(dp, "disableXInput", checked = disabledXInput, onCheckedChange = { disabledXInput = it })
                                Text("Disable XInput")
                            }
                        }
                        }

                        // Vibration: rumble target, intensity and motors, as in the container editor.
                        SectionBox(title = stringResource(R.string.vibration)) {
                            val c = shortcut.container
                            val modeLabels = listOf(
                                stringResource(R.string.vibration_mode_off),
                                stringResource(R.string.vibration_mode_controller),
                                stringResource(R.string.vibration_mode_device),
                                stringResource(R.string.vibration_mode_both),
                            )
                            OverrideDrop(
                                dp, "vibrationMode", stringResource(R.string.vibration_mode_label),
                                modeLabels.getOrElse(c.getVibrationMode()) { modeLabels[Container.VIBRATION_MODE_DEFAULT] },
                                listOf("0", "1", "2", "3"), modeLabels, vibrationModeOwn, { vibrationModeOwn = it },
                                R.string.help_vibration_mode_game
                            ) { helpRes = it }
                            val vibMode = vibrationModeOwn.toIntOrNull() ?: c.getVibrationMode()
                            if (vibMode != Container.VIBRATION_MODE_OFF) {
                                OverrideDrop(
                                    dp, "vibrationIntensity", stringResource(R.string.vibration_intensity_label),
                                    "${c.getVibrationIntensity()}%",
                                    listOf("own"), listOf("Set for this game"),
                                    if (vibrationIntensityOwn.isEmpty()) "" else "own",
                                    { v -> vibrationIntensityOwn = if (v.isEmpty()) "" else vibrationIntensityOwn.ifEmpty { c.getVibrationIntensity().toString() } },
                                    R.string.help_vibration_intensity_game
                                ) { helpRes = it }
                                vibrationIntensityOwn.toIntOrNull()?.let { pct ->
                                    Text("$pct%", style = MaterialTheme.typography.bodySmall)
                                    DpSlider(
                                        dp, "vibrationIntensityValue",
                                        value = pct.toFloat(),
                                        onValueChange = { vibrationIntensityOwn = it.toInt().coerceIn(0, 100).toString() },
                                        valueRange = 0f..100f,
                                        step = 5f,
                                        modifier = Modifier.fillMaxWidth()
                                    )
                                }
                            }
                            // Rumble motors: only a controller has two motors (the phone's vibrator is one).
                            if (vibMode == Container.VIBRATION_MODE_CONTROLLER || vibMode == Container.VIBRATION_MODE_BOTH) {
                                OverrideDrop(
                                    dp, "rumbleMotors", stringResource(R.string.rumble_motors_label),
                                    if (c.getRumbleMotors() == RumbleMotors.SINGLE) stringResource(R.string.rumble_motors_single)
                                    else stringResource(R.string.rumble_motors_both),
                                    listOf(RumbleMotors.BOTH.toString(), RumbleMotors.SINGLE.toString()),
                                    listOf(stringResource(R.string.rumble_motors_both), stringResource(R.string.rumble_motors_single)),
                                    rumbleMotorsOwn, { rumbleMotorsOwn = it },
                                    R.string.help_rumble_motors_game
                                ) { helpRes = it }
                            }
                        }

                        // Input section: the rows that still act on the host side in a Linux session too
                        // (touchscreen mode, on-screen-control auto-hide, player slots, gyro); the
                        // controller count is Wine-only.
                        SectionBox(title = "Input") {
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpCheck(dp, "simTouch", checked = simTouchScreen, onCheckedChange = { simTouchScreen = it })
                                Text("Touchscreen Mode")
                                LinuxHelp(isLinuxEntry, R.string.help_linux_touchscreen_mode) { helpRes = it }
                            }
                            if (!isLinuxEntry) {
                                DpDrop(
                                    dp, "numControllers",
                                    label = "Num Controllers",
                                    options = numControllersEntries,
                                    selected = selectedNumControllers,
                                    onSelect = { selectedNumControllers = it }
                                )
                            }

                            // #333 per-game auto-hide override (tri-state): inherit container / On / Off.
                            Spacer(Modifier.height(12.dp))
                            run {
                                val autoHideLabels = listOf("Use container default", "On", "Off")
                                val autoHideIdx = when (autoHideControlsOnPad) { "1" -> 1; "0" -> 2; else -> 0 }
                                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                                    LabeledDropdown(
                                        label = "Hide on-screen controls when a controller connects",
                                        options = autoHideLabels,
                                        selectedOption = autoHideLabels[autoHideIdx],
                                        onSelect = {
                                            autoHideControlsOnPad = when (autoHideLabels.indexOf(it)) { 1 -> "1"; 2 -> "0"; else -> "" }
                                        },
                                        modifier = Modifier.weight(1f)
                                    )
                                    LinuxHelp(isLinuxEntry, R.string.help_linux_autohide_controls) { helpRes = it }
                                }
                            }

                            // Player Slots (per-game override). Empty override = inherit the container's
                            // Player Slots; touching any slot makes this shortcut own the pins. The "Use
                            // container default" button clears the override so it re-inherits. Editing an
                            // empty override starts from an all-auto ("{}") view.
                            Spacer(Modifier.height(12.dp))
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                Text("Player Slots", modifier = Modifier.weight(1f), fontWeight = FontWeight.Medium)
                                IconButton(onClick = { helpRes = if (isLinuxEntry) R.string.help_linux_player_slots else R.string.help_player_slots }) {
                                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                }
                                if (controllerSlotOverridesJson.isNotEmpty()) {
                                    TextButton(onClick = { controllerSlotOverridesJson = "" }) {
                                        Text("Use container default")
                                    }
                                }
                            }
                            if (controllerSlotOverridesJson.isEmpty()) {
                                Text(
                                    "Inheriting the container's Player Slots. Pin a controller below to set a per-game override.",
                                    style = MaterialTheme.typography.bodySmall,
                                    color = MaterialTheme.colorScheme.onSurfaceVariant
                                )
                            }
                            PlayerSlotsEditor(
                                savedOverridesJson = controllerSlotOverridesJson.ifEmpty { "{}" },
                                onOverridesChange = { controllerSlotOverridesJson = it },
                            )

                            // Gyro (motion aim) per-game override. Deadzone/smoothing are deliberately
                            // absent — those stay on the container (Container Settings -> Gyro).
                            Row(verticalAlignment = Alignment.CenterVertically) {
                                DpSwitch(dp, "gyroEnabled", checked = gyroEnabled, onCheckedChange = { gyroEnabled = it })
                                Spacer(Modifier.width(8.dp))
                                Text(stringResource(R.string.gyro_enabled), modifier = Modifier.weight(1f))
                                LinuxHelp(isLinuxEntry, R.string.help_linux_gyro_enabled) { helpRes = it }
                            }
                            if (gyroEnabled) {
                                // Same pairing rule as the container editor: Tilt to Aim and the Mouse
                                // target can't coexist (a held tilt is a constant pointer delta), so each
                                // selection knocks the other back to a working value.
                                val gyroModeLabels = listOf(
                                    stringResource(R.string.gyro_mode_rate),
                                    stringResource(R.string.gyro_mode_orientation),
                                )
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpDrop(
                                        dp, "gyroMode",
                                        label = stringResource(R.string.gyro_mode_label),
                                        options = gyroModeLabels,
                                        selected = gyroModeLabels.getOrElse(gyroMode) {
                                            gyroModeLabels[Container.GYRO_MODE_DEFAULT]
                                        },
                                        onSelect = { opt ->
                                            gyroMode = gyroModeLabels.indexOf(opt).coerceAtLeast(0)
                                            if (gyroMode == Container.GYRO_MODE_ORIENTATION && gyroTarget == Container.GYRO_TARGET_MOUSE)
                                                gyroTarget = Container.GYRO_TARGET_DEFAULT
                                        },
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_gyro_mode }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                                Spacer(Modifier.height(8.dp))
                                val gyroTargetLabels = listOf(
                                    stringResource(R.string.gyro_target_right_stick),
                                    stringResource(R.string.gyro_target_left_stick),
                                    stringResource(R.string.gyro_target_mouse),
                                )
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpDrop(
                                        dp, "gyroTarget",
                                        label = stringResource(R.string.gyro_target_label),
                                        options = gyroTargetLabels,
                                        selected = gyroTargetLabels.getOrElse(gyroTarget) {
                                            gyroTargetLabels[Container.GYRO_TARGET_DEFAULT]
                                        },
                                        onSelect = { opt ->
                                            gyroTarget = gyroTargetLabels.indexOf(opt).coerceAtLeast(0)
                                            if (gyroTarget == Container.GYRO_TARGET_MOUSE)
                                                gyroMode = Container.GYRO_MODE_RATE
                                        },
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_gyro_target }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                                val gyroActivatorLabels = listOf(
                                    stringResource(R.string.gyro_activator_l1),
                                    stringResource(R.string.gyro_activator_l2),
                                    stringResource(R.string.gyro_activator_r1),
                                    stringResource(R.string.gyro_activator_r3),
                                    stringResource(R.string.gyro_activator_always),
                                )
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpDrop(
                                        dp, "gyroActivator",
                                        label = stringResource(R.string.gyro_activator_label),
                                        options = gyroActivatorLabels,
                                        selected = gyroActivatorLabels.getOrElse(gyroActivator) {
                                            gyroActivatorLabels[Container.GYRO_ACTIVATOR_DEFAULT]
                                        },
                                        onSelect = { opt -> gyroActivator = gyroActivatorLabels.indexOf(opt).coerceAtLeast(0) },
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_gyro_activator }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                                // Hold vs Toggle for that button — hidden under "Always On", which has no
                                // button to latch (same call the container editor makes).
                                if (gyroActivator != Container.GYRO_ACTIVATOR_ALWAYS) {
                                    val gyroActivationModeLabels = listOf(
                                        stringResource(R.string.gyro_activation_hold),
                                        stringResource(R.string.gyro_activation_toggle),
                                    )
                                    Row(verticalAlignment = Alignment.CenterVertically) {
                                        DpDrop(
                                            dp, "gyroActivationMode",
                                            label = stringResource(R.string.gyro_activation_mode_label),
                                            options = gyroActivationModeLabels,
                                            selected = gyroActivationModeLabels.getOrElse(gyroActivationMode) {
                                                gyroActivationModeLabels[Container.GYRO_ACTIVATION_MODE_DEFAULT]
                                            },
                                            onSelect = { opt -> gyroActivationMode = gyroActivationModeLabels.indexOf(opt).coerceAtLeast(0) },
                                            modifier = Modifier.weight(1f)
                                        )
                                        IconButton(onClick = { helpRes = R.string.help_gyro_activation_mode }) {
                                            Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                        }
                                    }
                                }
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    Text(
                                        "${stringResource(R.string.gyro_sensitivity_label)}: ${"%.1f".format(gyroSensitivity)}",
                                        style = MaterialTheme.typography.bodySmall,
                                        modifier = Modifier.weight(1f)
                                    )
                                    IconButton(onClick = { helpRes = R.string.help_gyro_sensitivity }) {
                                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                                    }
                                }
                                DpSlider(
                                    dp, "gyroSensitivity",
                                    value = gyroSensitivity,
                                    onValueChange = { gyroSensitivity = it },
                                    valueRange = 0.1f..10f,
                                    step = 0.5f,
                                    modifier = Modifier.fillMaxWidth()
                                )
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpSwitch(dp, "gyroInvertX", checked = gyroInvertX, onCheckedChange = { gyroInvertX = it })
                                    Spacer(Modifier.width(8.dp))
                                    Text(stringResource(R.string.gyro_invert_x), modifier = Modifier.weight(1f))
                                }
                                Row(verticalAlignment = Alignment.CenterVertically) {
                                    DpSwitch(dp, "gyroInvertY", checked = gyroInvertY, onCheckedChange = { gyroInvertY = it })
                                    Spacer(Modifier.width(8.dp))
                                    Text(stringResource(R.string.gyro_invert_y), modifier = Modifier.weight(1f))
                                }
                            }
                        }

                                }
                                1 -> Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                                RecommendedComponentsSection(
                                    container = shortcut.container,
                                    exeFile = gameExe,
                                    gameDir = gameDir,
                                    shortcutBaseName = shortcut.name,
                                )
                                // Every component, with what this game needs at the top, installed into
                                // the game's container (the same list as the container's Win Components tab).
                                var showAllComponents by remember { mutableStateOf(false) }
                                OutlinedButton(onClick = { showAllComponents = true }, modifier = Modifier.fillMaxWidth()) {
                                    Text("All components")
                                }
                                if (showAllComponents) {
                                    ComponentsSheet(
                                        container = shortcut.container,
                                        onDismiss = { showAllComponents = false },
                                        exeFile = gameExe,
                                        gameDir = gameDir,
                                    )
                                }
                                ScWinComponentsTab(winComponents)
                            }
                                2 -> ScEnvVarsTab(envVarsStr, { envVarsStr = it }, gameDir, isLinuxEntry)
                                3 -> ScAdvancedTab(
                shortcut = shortcut,
                onPresetListChanged = {
                    box64Presets = Box64PresetManager.getPresets("box64", context)
                    fexCorePresets = FEXCorePresetManager.getPresets(context)
                },
                isArm64EC = isArm64EC,
                isLinuxEntry = isLinuxEntry,
                box64Versions = box64Versions,
                selectedBox64Version = selectedBox64Version,
                onBox64VersionChange = { selectedBox64Version = it },
                box64Presets = box64Presets,
                selectedBox64PresetIndex = selectedBox64PresetIndex,
                onBox64PresetIndexChange = { selectedBox64PresetIndex = it },
                fexCoreVersions = fexCoreVersions,
                selectedFexCoreVersion = selectedFexCoreVersion,
                onFexVersionChange = { selectedFexCoreVersion = it },
                fexCorePresets = fexCorePresets,
                selectedFexPresetIndex = selectedFexCorePresetIndex,
                onFexPresetIndexChange = { selectedFexCorePresetIndex = it },
                controlsProfiles = controlsProfiles,
                selectedControlsProfileIndex = selectedControlsProfileIndex,
                onControlsProfileChange = { selectedControlsProfileIndex = it },
                startupSelectionEntries = startupSelectionEntries,
                selectedStartupSelection = selectedStartupSelection,
                onStartupChange = { selectedStartupSelection = it },
                startupServicesEnabled = startupServicesEnabled,
                onStartupServiceToggle = { raw, on ->
                    startupServicesEnabled =
                        if (on) startupServicesEnabled + raw else startupServicesEnabled - raw
                },
                cpuListViewRef = cpuListViewRef,
                initialCpuList = shortcut.getExtra("cpuList", shortcut.container.getCPUList(true)),
                onCpuListSnapshot = { shortcut.putExtra("cpuList", it) },
                linuxClientCpuListViewRef = linuxClientCpuListViewRef,
                initialLinuxClientCpuList = shortcut.getExtra("linuxClientCpuList", shortcut.container.getCPUList(true)),
                onLinuxClientCpuListSnapshot = { shortcut.putExtra("linuxClientCpuList", it) },
                linuxGameCpuListViewRef = linuxGameCpuListViewRef,
                initialLinuxGameCpuList = shortcut.getExtra("linuxGameCpuList", shortcut.container.getCPUList(true)),
                onLinuxGameCpuListSnapshot = { shortcut.putExtra("linuxGameCpuList", it) },
                sharpnessEffectEntries = sharpnessEffectEntries,
                selectedSharpnessEffect = selectedSharpnessEffect,
                onSharpnessEffectChange = { selectedSharpnessEffect = it },
                sharpnessLevel = sharpnessLevel,
                onSharpnessLevelChange = { sharpnessLevel = it },
                sharpnessDenoise = sharpnessDenoise,
                onSharpnessDenoiseChange = { sharpnessDenoise = it },
                reshadeLoadout = reshadeLoadout,
                reshadeEffects = reshadeEffects,
                onReshadeCatalogChanged = {
                    reshadeEffects = ReshadeManager.scanEffects(context)
                    reshadeLoadout.reconcile(reshadeEffects)
                },
                reshadeSupported = StringUtils.parseIdentifier(selectedDxWrapper).let { it.contains("dxvk") || it.contains("vegas") },
                onShowBox64DownloadSheet = { showBox64DownloadSheet = true },
                onShowFexCoreDownloadSheet = { showFexCoreDownloadSheet = true },
                box64ECVersions = box64ECVersions,
                selectedBox64ECVersion = selectedBox64ECVersion,
                onBox64ECVersionChange = { selectedBox64ECVersion = it },
                onShowBox64ECDownloadSheet = { showBox64ECDownloadSheet = true },
                forceSsbs = forceSsbs,
                onForceSsbsChange = { forceSsbs = it },
                syncCpuTopology = syncCpuTopology,
                onSyncCpuTopologyChange = { syncCpuTopology = it },
                idleThrottle = idleThrottle,
                onIdleThrottleChange = { idleThrottle = it },
            )
                                5 -> ScTvTab(
                                    dp = dp,
                                    display = tvDisplay,
                                    // This game's own render resolution, for the "instead of…" subtitle —
                                    // taken from the LIVE General-tab state, not the saved extra, so the
                                    // two tabs can't disagree while the dialog is open.
                                    gameScreenSize = if (selectedScreenSize == "Custom") "${customWidth}x${customHeight}"
                                                     else StringUtils.parseIdentifier(selectedScreenSize),
                                    tvLaunch = tvLaunch,
                                    onTvLaunchChange = { tvLaunch = it },
                                    tvModeId = tvModeId,
                                    onTvModeIdChange = { tvModeId = it },
                                    tvMatchRes = tvMatchRes,
                                    onTvMatchResChange = { tvMatchRes = it },
                                )
                                6 -> ScLinuxComponentsTab(dp) { linuxComponentIds = it }
                                // NPU: the in-game upscaler (core.neuralscale), this game's values.
                                7 -> ShortcutNeuralScaleSection(dp, ns, shortcut)
                            }
                        }
                    }

                    // ── Responsive tab layout ────────────────────────────────────────────────────────
                    // Portrait: the tab strip is pinned across the TOP (mirrors the container editor's
                    // top tab bar via the shared RailTopTabs). Landscape: the shared collapsible left rail
                    // beside the content. Left/Right on the focused "tabs" node still switches tabs for
                    // D-pad/controller users in both orientations, and L1/R1 switch from anywhere.
                    val railState = rememberRailState("shortcut")
                    val railItems = tabTitles.mapIndexed { position, tab ->
                        val contentIndex = tabIndices[position]
                        RailItem(tab, shortcutTabIcon(tab), contentIndex == selectedTab) { selectedTab = contentIndex }
                    }
                    // Same "What is all this?" glossary link the container editor surfaces on its rail.
                    val railLinks = listOf(RailLink("What is all this?", Icons.Filled.Help) { glossaryQuery = "" })
                    if (isPortrait) {
                        Column(modifier = Modifier.weight(1f).fillMaxWidth()) {
                            // Left/Right and L1/R1 step through the strip, so DpTabs works in POSITIONS.
                            DpTabs(dp, "tabs", selected = tabIndices.indexOf(selectedTab).coerceAtLeast(0),
                                   count = tabTitles.size, onSelect = { selectedTab = tabIndices[it] }) {
                                RailTopTabs(items = railItems, links = railLinks)
                            }
                            // Weighted so the internally-scrolling content takes exactly the space left
                            // between the pinned tab strip and the pinned footer (never overflows it).
                            Box(modifier = Modifier.weight(1f).fillMaxWidth()) { mainContent() }
                        }
                    } else {
                        Row(modifier = Modifier.weight(1f).fillMaxWidth()) {
                            DpTabs(dp, "tabs", selected = tabIndices.indexOf(selectedTab).coerceAtLeast(0),
                                   count = tabTitles.size, onSelect = { selectedTab = tabIndices[it] }) {
                                CollapsibleRail(
                                    state = railState,
                                    title = shortcut.name,
                                    links = railLinks,
                                    sections = listOf(RailSection(header = null, items = railItems)),
                                )
                            }
                            Column(modifier = Modifier.weight(1f).fillMaxHeight()) { mainContent() }
                        }
                    }

                    Divider(color = DividerColor)
                    // Compact footer — reduced padding + shrunk button height so the OK/Cancel bar
                    // matches the slimmed title bar above and frees vertical room for content.
                    Row(
                        modifier = Modifier.fillMaxWidth().padding(horizontal = 8.dp, vertical = 2.dp),
                        horizontalArrangement = Arrangement.End,
                        verticalAlignment = Alignment.CenterVertically
                    ) {
                        DpButton(dp, "cancel", onActivate = requestClose, onRightId = "ok") {
                            TextButton(
                                onClick = requestClose,
                                // Definite height overrides TextButton's internal 40dp defaultMinSize
                                // floor (which heightIn(min=…) can't lower), so the footer bar is genuinely
                                // short — roughly matching the slim title bar at the top.
                                modifier = Modifier.height(30.dp),
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 0.dp)
                            ) { Text(stringResource(android.R.string.cancel)) }
                        }
                        Spacer(Modifier.width(8.dp))
                        DpButton(dp, "ok", onActivate = { save(); onDismiss() }, onLeftId = "cancel") {
                            TextButton(
                                onClick = { save(); onDismiss() },
                                // Definite height overrides TextButton's internal 40dp defaultMinSize
                                // floor (which heightIn(min=…) can't lower), so the footer bar is genuinely
                                // short — roughly matching the slim title bar at the top.
                                modifier = Modifier.height(30.dp),
                                contentPadding = PaddingValues(horizontal = 12.dp, vertical = 0.dp)
                            ) { Text(stringResource(android.R.string.ok)) }
                        }
                    }
                }
            }

        // Config dialogs + download sheets are composed INSIDE the settings Dialog's window so the
        // ModalBottomSheet (ContentDownloadSheet) renders on top of it. When they were outside the
        // Dialog, the bottom sheet's window appeared BEHIND the settings dialog (couldn't be used).
        if (showGfxConfig) {
            GraphicsDriverConfigDialog(
                graphicsDriver = StringUtils.parseIdentifier(selectedGfxDriver),
                initialConfig = graphicsDriverConfig,
                onConfirm = { graphicsDriverConfig = it; showGfxConfig = false },
                onDismiss = { showGfxConfig = false },
                waylandCompositorNote = effectiveWaylandShortcut
            )
        }
        if (showWaylandDriverCfg) {
            // Per-game: the container's config is the fallback every blank adapter key inherits.
            WaylandDriverSettingsDialog(
                initialConfig = graphicsDriverConfig,
                onConfirm = { graphicsDriverConfig = it; showWaylandDriverCfg = false },
                onDismiss = { showWaylandDriverCfg = false },
                containerConfig = shortcut.container.getGraphicsDriverConfig()
            )
        }
        val isVegasCfg = StringUtils.parseIdentifier(selectedDxWrapper).contains("vegas")
        // See ContainerDetailScreen: relax the #113 DXVK-2.x filter only for the Mali "Wrapper + compat
        // + bcn" driver, so per-game shortcuts can also reach the DXVK 1.10.3 workaround (#137).
        val relaxDxvkFilter = StringUtils.parseIdentifier(selectedGfxDriver) == "wrapper-compat-bcn"
        if (showDxvkConfig) {
            DxvkConfigDialog(
                isArm64EC = isArm64EC,
                isVegas = isVegasCfg,
                relaxDxvkFilter = relaxDxvkFilter,
                initialConfig = dxWrapperConfig,
                onConfirm = { dxWrapperConfig = it; showDxvkConfig = false },
                onDismiss = { showDxvkConfig = false },
                onDownloadDxvk = { showDxvkConfig = false; if (isVegasCfg) showVegasDownloadSheet = true else showDxvkDownloadSheet = true },
                onDownloadVkd3d = { showDxvkConfig = false; showVkd3dDownloadSheet = true },
                onDownloadD7vk = { showDxvkConfig = false; showD7vkDownloadSheet = true }
            )
        }
        if (showWineD3DConfig) {
            WineD3DConfigDialog(
                initialConfig = dxWrapperConfig,
                onConfirm = { dxWrapperConfig = it; showWineD3DConfig = false },
                onDismiss = { showWineD3DConfig = false }
            )
        }

        // Per-field "?" help + newcomer glossary — composed INSIDE the settings Dialog's window (like the
        // config dialogs above) so HelpDialog / the glossary ModalBottomSheet render on top of it.
        helpRes?.let { HelpDialog(it) { helpRes = null } }
        glossaryQuery?.let { ContainerGlossarySheet(initialQuery = it, onDismiss = { glossaryQuery = null }) }
        if (showUnsavedPrompt) {
            UnsavedChangesDialog(
                onSave = { showUnsavedPrompt = false; save(); onDismiss() },
                onDiscard = { showUnsavedPrompt = false; onDismiss() },
                onKeepEditing = { showUnsavedPrompt = false },
            )
        }

        if (showBox64DownloadSheet) {
            // Arch-match the download sheet to the selector above it: arm64ec containers use WOWBox64,
            // everything else Box64 (mirrors ContainerDetailScreen). Was hardcoded to Box64, so the
            // "download more" button on an arm64ec shortcut opened the wrong content type.
            ContentDownloadSheet(
                contentType = if (isArm64EC)
                    com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_WOWBOX64
                else
                    com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_BOX64,
                onDismiss = { showBox64DownloadSheet = false },
                onContentChanged = { translatorListsKey++ }
            )
        }
        if (showFexCoreDownloadSheet) {
            ContentDownloadSheet(
                contentType = com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_FEXCORE,
                onDismiss = { showFexCoreDownloadSheet = false },
                onContentChanged = { translatorListsKey++ }
            )
        }
        if (showBox64ECDownloadSheet) {
            ContentDownloadSheet(
                contentType = com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_BOX64EC,
                onDismiss = { showBox64ECDownloadSheet = false },
                onContentChanged = { translatorListsKey++ }
            )
        }
        if (showDxvkDownloadSheet) {
            ContentDownloadSheet(
                contentType = com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_DXVK,
                onDismiss = { showDxvkDownloadSheet = false },
                onContentChanged = {}
            )
        }
        if (showVkd3dDownloadSheet) {
            ContentDownloadSheet(
                contentType = com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_VKD3D,
                onDismiss = { showVkd3dDownloadSheet = false },
                onContentChanged = {}
            )
        }
        if (showD7vkDownloadSheet) {
            ContentDownloadSheet(
                contentType = com.winlator.star.contents.ContentProfile.ContentType.CONTENT_TYPE_D7VK,
                onDismiss = { showD7vkDownloadSheet = false },
                onContentChanged = {}
            )
        }
        if (showVegasDownloadSheet) {
            VegasDownloadSheet(
                onDismiss = { showVegasDownloadSheet = false },
                onContentChanged = {}
            )
        }
        }
    } // settings Dialog
}

/** The Material icon for each shortcut-settings tab (mirrors the container editor's tabIcon glyphs;
 *  Controller gets a gamepad). Used by both the portrait top bar and the landscape rail. */
private fun shortcutTabIcon(title: String): ImageVector = when (title) {
    "General" -> Icons.Filled.Settings
    "Win Components" -> Icons.Filled.Widgets
    "Env Vars" -> Icons.Filled.Extension
    "Advanced" -> Icons.Filled.Tune
    "Controller" -> Icons.Filled.SportsEsports
    "TV" -> Icons.Filled.Tv
    "Components" -> Icons.Filled.Layers
    "NPU" -> Icons.Filled.DeveloperBoard
    else -> Icons.Filled.Settings
}

/**
 * The "TV" tab — start this game's session ON a connected external display. See
 * com.winlator.star.display.ExternalDisplay.
 *
 * Everything about the display (its name, its output modes, its HDR) is READ LIVE here and never
 * stored: the caller re-reads it on every DisplayManager event, so unplugging the cable updates this
 * tab (and takes it away) without the dialog being reopened.
 *
 * HDR is shown rather than asked. The compositor's HDR gate is decided from the display the session
 * lands on (XServerDisplayActivity.hdrTargetDisplay), so a game started on an HDR10 TV simply gets HDR
 * and one started on a panel without it does not — there is nothing here for the user to switch, only
 * a reason to read when the answer is no.
 *
 * [display] null = the tab is only here because this game still has the setting stored.
 * [gameScreenSize] this game's own render resolution ("1280x720"), for the "Match the TV's" subtitle.
 */
@OptIn(androidx.compose.foundation.layout.ExperimentalLayoutApi::class)
@Composable
private fun ScTvTab(
    dp: SettingsDpad,
    display: android.view.Display?,
    gameScreenSize: String,
    tvLaunch: Boolean,
    onTvLaunchChange: (Boolean) -> Unit,
    tvModeId: Int,
    onTvModeIdChange: (Int) -> Unit,
    tvMatchRes: Boolean,
    onTvMatchResChange: (Boolean) -> Unit,
) {
    val modes = com.winlator.star.display.ExternalDisplay.selectableModes(display)
    val hdrReason = if (display == null) null else com.winlator.star.display.ExternalDisplay.hdrUnavailableReason(display)
    val hdrOk = display != null && hdrReason == null

    Column(verticalArrangement = Arrangement.spacedBy(10.dp)) {
        // ── The display, as Android describes it right now ──────────────────────────────────────
        Card(
            modifier = Modifier.fillMaxWidth(),
            colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
            border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
        ) {
            Column(modifier = Modifier.fillMaxWidth().padding(horizontal = 12.dp, vertical = 10.dp)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Icon(
                        Icons.Filled.Tv, contentDescription = null,
                        modifier = Modifier.size(28.dp),
                        tint = MaterialTheme.colorScheme.onSurfaceVariant,
                    )
                    Spacer(Modifier.width(10.dp))
                    Column(modifier = Modifier.weight(1f)) {
                        Text(
                            if (display != null) com.winlator.star.display.ExternalDisplay.title(display)
                            else "No external display",
                            fontSize = 14.sp, fontWeight = FontWeight.SemiBold,
                        )
                        Text(
                            if (display != null) com.winlator.star.display.ExternalDisplay.summary(display)
                            else "Nothing is plugged in. This game is still set to launch on a TV, so the tab stays here.",
                            fontSize = 12.sp, color = MaterialTheme.colorScheme.onSurfaceVariant,
                        )
                    }
                }
                if (display != null) {
                    Spacer(Modifier.height(8.dp))
                    androidx.compose.foundation.layout.FlowRow(
                        modifier = Modifier.fillMaxWidth(),
                        horizontalArrangement = Arrangement.spacedBy(6.dp),
                        verticalArrangement = Arrangement.spacedBy(6.dp),
                    ) {
                        com.winlator.star.display.ExternalDisplay.hdrChips(display).forEach { chip ->
                            val on = com.winlator.star.display.ExternalDisplay.isHdrFormatChip(chip) && hdrOk
                            Box(
                                modifier = Modifier
                                    .clip(RoundedCornerShape(8.dp))
                                    .background(
                                        if (on) MaterialTheme.colorScheme.primaryContainer
                                        else MaterialTheme.colorScheme.secondaryContainer
                                    )
                                    .padding(horizontal = 8.dp, vertical = 3.dp)
                            ) {
                                Text(
                                    chip,
                                    style = MaterialTheme.typography.labelSmall,
                                    color = if (on) MaterialTheme.colorScheme.onPrimaryContainer
                                            else MaterialTheme.colorScheme.onSecondaryContainer,
                                )
                            }
                        }
                    }
                }
            }
        }

        // ── The one switch that matters ─────────────────────────────────────────────────────────
        TvSettingRow(
            title = "Launch this game on the TV",
            subtitle = com.winlator.star.display.ExternalDisplay.HELP_LAUNCH,
        ) {
            DpSwitch(dp, "tvLaunch", checked = tvLaunch, onCheckedChange = onTvLaunchChange)
        }

        // ── Output mode: what the TV is asked to run at ─────────────────────────────────────────
        // A display that advertises exactly one mode has nothing to choose, so it reads back as a
        // plain row (and stays out of the D-pad order — see dpadIds).
        if (modes.size > 1) {
            val values = listOf(0) + modes.map { it.modeId }
            val labels = listOf("Default (leave the TV as it is)") +
                modes.map { com.winlator.star.display.ExternalDisplay.modeLabel(it) }
            DpDrop(
                dp, "tvModeId",
                label = "Output mode",
                options = labels,
                selected = labels[values.indexOf(tvModeId).coerceAtLeast(0)],
                onSelect = { onTvModeIdChange(values[labels.indexOf(it)]) },
                modifier = Modifier.fillMaxWidth(),
            )
            Text(
                "What the TV is told to run at.",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        } else {
            TvSettingRow(
                title = "Output mode",
                subtitle = if (display != null) "This screen advertises one output mode."
                           else "Plug a screen in to choose an output mode.",
            ) {
                Text(
                    com.winlator.star.display.ExternalDisplay.modeLabel(modes.firstOrNull()).ifEmpty { "—" },
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }

        // ── Render resolution ───────────────────────────────────────────────────────────────────
        TvSettingRow(
            title = "Match the TV's resolution",
            subtitle = run {
                val tvRes = com.winlator.star.display.ExternalDisplay.resolutionOf(
                    com.winlator.star.display.ExternalDisplay.effectiveMode(display, tvModeId))
                if (tvRes.isEmpty()) com.winlator.star.display.ExternalDisplay.HELP_MATCH_RES
                else "Render at ${tvRes.replace("x", "×")} instead of this game's " +
                     "${gameScreenSize.replace("x", "×")}. More pixels costs frame rate."
            },
        ) {
            DpSwitch(dp, "tvMatchRes", checked = tvMatchRes, onCheckedChange = onTvMatchResChange)
        }

        // ── HDR: reported, never asked ──────────────────────────────────────────────────────────
        TvSettingRow(
            title = "Use HDR on the TV",
            subtitle = hdrReason
                ?: "Automatic. This screen accepts HDR10, so HDR output switches on for this game.",
            dimSubtitle = !hdrOk,
        ) {
            // Deliberately a bare Switch, not a DpSwitch: it is a readout, so it must not be
            // reachable with the D-pad or invite a tap.
            Switch(checked = hdrOk, onCheckedChange = {}, enabled = false)
        }

        // ── The two things to know before the first try ─────────────────────────────────────────
        TvNote(com.winlator.star.display.ExternalDisplay.NOTE_UNPLUG)
        TvNote(com.winlator.star.display.ExternalDisplay.NOTE_TOUCH)
    }
}

/** One TV-tab row: title + explanation on the left, its control on the right (the approved design). */
@Composable
private fun TvSettingRow(
    title: String,
    subtitle: String,
    dimSubtitle: Boolean = false,
    control: @Composable () -> Unit,
) {
    Row(
        modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(title, fontSize = 14.sp)
            Text(
                subtitle,
                style = MaterialTheme.typography.bodySmall,
                color = if (dimSubtitle) MaterialTheme.colorScheme.onSurfaceVariant.copy(alpha = 0.65f)
                        else MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        Spacer(Modifier.width(10.dp))
        control()
    }
}

/** A quiet boxed note under the TV rows (the mockup's "info" blocks). */
@Composable
private fun TvNote(text: String) {
    Card(
        modifier = Modifier.fillMaxWidth(),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outlineVariant),
    ) {
        Text(
            text,
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant,
            modifier = Modifier.padding(horizontal = 10.dp, vertical = 8.dp),
        )
    }
}

@Composable
private fun ScWinComponentsTab(components: androidx.compose.runtime.snapshots.SnapshotStateList<WinComponentEntry>) {
    val directx = components.filter { it.key.startsWith("direct") }
    val general = components.filterNot { it.key.startsWith("direct") || MediaDecoder.isCodecKey(it.key) }
    // Media backend rows: not DLL overrides, their own option labels (see MediaDecoder).
    val codecs = components.filter { MediaDecoder.isCodecKey(it.key) }
    val options = listOf("Builtin (Wine)", "Native (Windows)")

    Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
        if (directx.isNotEmpty()) {
            SectionBox(title = "DirectX") {
                directx.forEach { comp ->
                    LabeledDropdown(
                        label = comp.label,
                        options = options,
                        selectedOption = options.getOrElse(comp.selectedIndex) { options[0] },
                        onSelect = { opt ->
                            val i = components.indexOfFirst { it.key == comp.key }
                            if (i >= 0) components[i] = components[i].copy(selectedIndex = options.indexOf(opt).coerceAtLeast(0))
                        }
                    )
                    Spacer(Modifier.height(4.dp))
                }
            }
            Spacer(Modifier.height(8.dp))
        }
        if (general.isNotEmpty()) {
            SectionBox(title = "General") {
                general.forEach { comp ->
                    LabeledDropdown(
                        label = comp.label,
                        options = options,
                        selectedOption = options.getOrElse(comp.selectedIndex) { options[0] },
                        onSelect = { opt ->
                            val i = components.indexOfFirst { it.key == comp.key }
                            if (i >= 0) components[i] = components[i].copy(selectedIndex = options.indexOf(opt).coerceAtLeast(0))
                        }
                    )
                    Spacer(Modifier.height(4.dp))
                }
            }
            Spacer(Modifier.height(8.dp))
        }
        if (codecs.isNotEmpty()) {
            SectionBox(title = "Codecs") {
                Text(
                    "Builtin decoder: which backend Wine's Media Foundation plays cutscenes with — GStreamer (default) or FFmpeg (winedmo; arm64ec layers only — on x86_64 it falls back to GStreamer). Software decoding keeps video frames off the GPU; try it for black video with sound.",
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                )
                Spacer(Modifier.height(8.dp))
                codecs.forEach { comp ->
                    val codecOptions = MediaDecoder.optionsFor(comp.key).toList()
                    LabeledDropdown(
                        label = comp.label,
                        options = codecOptions,
                        selectedOption = codecOptions.getOrElse(comp.selectedIndex) { codecOptions[0] },
                        onSelect = { opt ->
                            val i = components.indexOfFirst { it.key == comp.key }
                            if (i >= 0) components[i] = components[i].copy(selectedIndex = codecOptions.indexOf(opt).coerceAtLeast(0))
                        }
                    )
                    Spacer(Modifier.height(4.dp))
                }
            }
        }
    }
}

// ───── Components (Steam (Linux) entries) ─────
// FEX, DXVK and VKD3D-Proton per Proton of the Linux Steam client (LinuxComponents). What each Proton
// the client runs games with uses, swapped for a package from the Nightlies "-Linux" releases or an
// imported .wcp, and put back from the Proton's own files, which are saved as an original per Proton
// build the first time this tab opens. A choice applies the next time a game starts - Proton copies
// DXVK and VKD3D into the prefix at every launch - and is checked again by the Proton launch wrappers
// right before each start, so the client's own start-up runs cannot undo it. Nothing here is an
// extra on the entry: the choices belong to the Protons, which every Linux entry shares. The in-game
// drawer's Components tab swaps between what is stored here; downloading, importing and deleting
// live only on this tab. (From The412Banner/DroidDeck.)
@Composable
private fun ScLinuxComponentsTab(dp: SettingsDpad, onDpadIds: (List<String>) -> Unit) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var snapshot by remember { mutableStateOf<com.winlator.star.linux.LinuxComponents.Snapshot?>(null) }
    var catalog by remember { mutableStateOf<List<com.winlator.star.linux.LinuxComponents.CatalogItem>>(emptyList()) }
    var catalogAt by remember { mutableStateOf(0L) }
    var protonId by remember { mutableStateOf<String?>(null) }
    var busy by remember { mutableStateOf<String?>(null) }
    var checking by remember { mutableStateOf(false) }
    var downloads by remember { mutableStateOf<Map<String, Int>>(emptyMap()) }
    // A swap, restore or delete asks first: a stray A press on a controller must never change a Proton.
    var confirm by remember { mutableStateOf<Triple<String, String, () -> Unit>?>(null) }
    fun toast(text: String) = Toast.makeText(context, text, Toast.LENGTH_LONG).show()

    // Reads the Protons off the UI thread, first running the swaps a closed game was holding back; the
    // Nightlies list comes from its cache. The first open also saves every Proton's originals.
    fun refresh(snapshotFirst: Boolean = false) {
        scope.launch {
            val result = withContext(Dispatchers.IO) {
                if (snapshotFirst) runCatching { com.winlator.star.linux.LinuxComponents.snapshotAll(context) }
                val applied = runCatching { com.winlator.star.linux.LinuxComponents.applyQueued(context) }.getOrDefault(emptyList())
                val snap = runCatching { com.winlator.star.linux.LinuxComponents.snapshot(context) }.getOrNull()
                val cat = runCatching { com.winlator.star.linux.LinuxComponents.catalog(context, false) }.getOrNull()
                Triple(applied, snap, cat)
            }
            val (applied, snap, cat) = result
            snapshot = snap ?: com.winlator.star.linux.LinuxComponents.Snapshot(emptyList(), emptyList())
            if (cat != null && cat.fetchedAt > 0) { catalog = cat.items; catalogAt = cat.fetchedAt }
            if (protonId == null || snap?.protons?.none { it.proton.id == protonId } == true) protonId = snap?.protons?.firstOrNull()?.proton?.id
            if (applied.isNotEmpty()) toast("Applied: " + applied.joinToString(", "))
        }
    }
    // One action at a time; what happened is said in a toast, then the Protons are read again.
    fun action(label: String, work: () -> String) {
        if (busy != null) return
        busy = label
        scope.launch {
            val message = withContext(Dispatchers.IO) { runCatching(work).getOrElse { e -> "$label failed: ${e.message ?: e.javaClass.simpleName}" } }
            busy = null
            toast(message)
            refresh()
        }
    }
    fun refreshCatalog() {
        if (checking) return
        checking = true
        scope.launch {
            val cat = withContext(Dispatchers.IO) { runCatching { com.winlator.star.linux.LinuxComponents.catalog(context, true) }.getOrNull() }
            checking = false
            if (cat == null || cat.items.isEmpty()) toast("The Nightlies could not be reached")
            else { catalog = cat.items; catalogAt = cat.fetchedAt }
        }
    }
    fun download(item: com.winlator.star.linux.LinuxComponents.CatalogItem) {
        if (downloads.containsKey(item.file)) return
        downloads = downloads + (item.file to -1)
        scope.launch {
            val message = withContext(Dispatchers.IO) {
                runCatching {
                    val pkg = com.winlator.star.linux.LinuxComponents.download(context, item) { pc ->
                        scope.launch { if (downloads.containsKey(item.file)) downloads = downloads + (item.file to pc) }
                    }
                    "Stored ${pkg.version}"
                }.getOrElse { e -> "Download failed: ${e.message ?: e.javaClass.simpleName}" }
            }
            downloads = downloads - item.file
            toast(message)
            refresh()
        }
    }
    val importLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val path = if (result.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedPath(result.data) else null
        if (path != null) action("Importing") {
            "Imported " + com.winlator.star.linux.LinuxComponents.importPackage(context, File(path), File(path).name).version
        }
    }
    LaunchedEffect(Unit) { refresh(snapshotFirst = true) }

    val views = snapshot?.protons ?: emptyList()
    val view = views.firstOrNull { it.proton.id == protonId } ?: views.firstOrNull()
    val comps = com.winlator.star.linux.LinuxComponents.COMPONENTS
    val labelOf = com.winlator.star.linux.LinuxComponents.LABEL
    val build = view?.let { com.winlator.star.linux.LinuxComponents.safeName(it.proton.version) }
    // Everything stored: this Proton's older-build originals (this build's is the way back and stays)
    // and the packages, which every Proton shares.
    val olderOriginals = view?.originals?.filter { it.protonVersion != build } ?: emptyList()
    val packages = snapshot?.packages ?: emptyList()
    val storedNames = packages.map { it.file }.toSet()
    val available = catalog.filter { com.winlator.star.linux.LinuxComponents.safeName(it.file) !in storedNames }

    // The ordered D-pad ids of everything drawn below, handed to the editor's root handler.
    val ids = buildList {
        add("cmpRefresh")
        if (view != null) {
            add("cmpProton")
            for (comp in comps) {
                add("cmp:$comp")
                if (view.components.getValue(comp).queued != null) add("cmpCancel:$comp")
            }
            for (o in olderOriginals) add("cmpDelOrig:${o.comp}:${o.protonVersion}")
            for (p in packages) add("cmpDel:${p.file}")
            add("cmpImport")
            for (d in available) if (!downloads.containsKey(d.file)) add("cmpDl:${d.file}")
        }
    }
    SideEffect { onDpadIds(ids) }

    Column(verticalArrangement = Arrangement.spacedBy(6.dp)) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            Text("Components", style = MaterialTheme.typography.titleSmall, modifier = Modifier.weight(1f))
            DpButton(dp, "cmpRefresh", onActivate = { refreshCatalog() }) {
                TextButton(onClick = { refreshCatalog() }, enabled = !checking) { Text(if (checking) "Checking…" else "Check the Nightlies") }
            }
        }
        Text(
            "FEX, DXVK and VKD3D-Proton for each Proton the Steam client runs games with. "
                + "Pick one to swap it in; it applies the next time a game starts, and waits for a game running on that Proton to close. "
                + "Each Proton build's own files are kept as its original, so a Steam update never loses them, and your choice is put back "
                + "before every launch if anything changed the Proton's files. Packages come from the Nightlies \"-Linux\" releases or an imported .wcp.",
            style = MaterialTheme.typography.bodySmall,
            color = MaterialTheme.colorScheme.onSurfaceVariant
        )
        when {
            snapshot == null -> Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.padding(vertical = 8.dp)) {
                CircularProgressIndicator(strokeWidth = 2.dp, modifier = Modifier.size(18.dp))
                Spacer(Modifier.width(12.dp))
                Text("Reading the Protons…", fontSize = 13.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
            }
            view == null -> Text(
                "No Proton is installed in the Linux runtime yet. Start the Steam client once so it downloads its ARM64 Proton, "
                    + "or add GE-Proton / CachyOS from the Linux Protons catalog.",
                style = MaterialTheme.typography.bodySmall,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                modifier = Modifier.padding(vertical = 8.dp)
            )
            else -> {
                val p = view.proton
                // Name and build together: two installs of one Proton would otherwise read the same.
                val protonLabels = views.map { "${it.proton.name} · ${it.proton.version}" }
                DpDrop(
                    dp, "cmpProton", label = "Proton", options = protonLabels,
                    selected = protonLabels[views.indexOf(view)],
                    onSelect = { protonId = views[protonLabels.indexOf(it).coerceAtLeast(0)].proton.id }
                )
                Text(
                    listOfNotNull(
                        if (p.valve) "Valve's own Proton, replaced when Steam updates it; its originals are kept per build" else "Installed in compatibilitytools.d",
                        "a game is running on it".takeIf { view.inUseByGame },
                        view.reappliedAt.takeIf { it > 0 }?.let {
                            "re-applied at launch " + java.text.DateFormat.getTimeInstance(java.text.DateFormat.SHORT).format(java.util.Date(it * 1000))
                        },
                    ).joinToString(" · "),
                    style = MaterialTheme.typography.bodySmall,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                Spacer(Modifier.height(4.dp))
                for (comp in comps) {
                    val st = view.components.getValue(comp)
                    val originals = view.originals.filter { it.comp == comp }
                    val stored = packages.filter { it.comp == comp }
                    // Value -> label. Originals by build, then the stored packages by version - by file name
                    // where two packages share a version, so the dropdown never offers one label twice.
                    val versions = stored.groupingBy { it.version }.eachCount()
                    val options = originals.map { ("orig:" + it.protonVersion) to (if (it.protonVersion == build) "Original" else "Original · ${it.protonVersion}") } +
                        stored.map { it.file to (if ((versions[it.version] ?: 0) > 1) it.file.removeSuffix(".wcp") else it.version) }
                    val current = st.activeFile ?: "orig:$build"
                    val labels = options.map { it.second }
                    val selectedLabel = options.firstOrNull { it.first == current }?.second ?: st.inUse
                    fun pick(label: String) {
                        val value = options.firstOrNull { it.second == label }?.first ?: return
                        if (value == current && st.queued == null) return
                        val waits = if (view.inUseByGame) " A game is running on this Proton, so it waits until the game closes." else " It applies the next time a game starts."
                        if (value.startsWith("orig:")) {
                            val v = value.removePrefix("orig:")
                            confirm = Triple("Restore ${labelOf[comp]}?", "Put the $v original back into ${p.name}?$waits") {
                                action("Restoring") { com.winlator.star.linux.LinuxComponents.restore(context, p.id, comp, v) }
                            }
                        } else {
                            confirm = Triple("Swap ${labelOf[comp]}?", "Put $label into ${p.name}? Its shipped files stay saved as an original bundle.$waits") {
                                action("Swapping") { com.winlator.star.linux.LinuxComponents.swap(context, p.id, value) }
                            }
                        }
                    }
                    if (options.isEmpty()) {
                        Text("${labelOf[comp]}: nothing stored yet (${st.detected})", fontSize = 13.sp)
                        continue
                    }
                    DpDrop(
                        dp, "cmp:$comp", label = "${labelOf[comp]} · in use: ${st.inUse}", options = labels,
                        selected = selectedLabel, onSelect = { pick(it) }, enabled = busy == null
                    )
                    Text(
                        listOf(st.detected, st.detail).filter { it.isNotEmpty() }.joinToString(" · "),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                    if (st.queued != null) Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                        Text("Next: ${st.queued} · after the game closes", fontSize = 12.sp, color = MaterialTheme.colorScheme.primary, modifier = Modifier.weight(1f))
                        val cancel = { action("Cancelling") { com.winlator.star.linux.LinuxComponents.cancelQueued(context, p.id, comp); "The waiting swap was cancelled." } }
                        DpButton(dp, "cmpCancel:$comp", onActivate = cancel) { TextButton(onClick = cancel) { Text("Cancel") } }
                    }
                }
                Spacer(Modifier.height(8.dp))

                Text("Stored", style = MaterialTheme.typography.titleSmall)
                if (olderOriginals.isEmpty() && packages.isEmpty()) Text(
                    "Nothing stored yet. Each Proton's own files were saved as its original when this tab opened.",
                    style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                for (o in olderOriginals) {
                    val id = "cmpDelOrig:${o.comp}:${o.protonVersion}"
                    val remove = {
                        confirm = Triple("Delete this original?", "The ${o.protonVersion} original of ${labelOf[o.comp]} belongs to an earlier build of ${p.name}. The installed build's original is always kept.") {
                            action("Deleting") { com.winlator.star.linux.LinuxComponents.deleteOriginal(context, p.id, o.comp, o.protonVersion) }
                        }
                    }
                    Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                        Column(Modifier.weight(1f)) {
                            Text("${labelOf[o.comp]} · Original · ${o.protonVersion}", fontSize = 13.sp)
                            Text("earlier build of ${p.name} · " + String.format("%.1f MB", o.size / 1048576.0), fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        DpButton(dp, id, onActivate = remove) { TextButton(onClick = remove) { Text("Delete") } }
                    }
                }
                for (s in packages) {
                    val inUseBy = views.filter { it.components[s.comp]?.activeFile == s.file }.map { it.proton.name }
                    val remove = {
                        confirm = Triple("Delete ${s.version}?", "Its package file is removed from the app. You can download it again any time.") {
                            action("Deleting") { com.winlator.star.linux.LinuxComponents.deletePackage(context, s.file) }
                        }
                    }
                    Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                        Column(Modifier.weight(1f)) {
                            Text("${labelOf[s.comp]} · ${s.version}", fontSize = 13.sp)
                            Text(
                                String.format("%.1f MB", s.size / 1048576.0) + (if (inUseBy.isNotEmpty()) " · in use by " + inUseBy.joinToString(", ") else ""),
                                fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant
                            )
                        }
                        DpButton(dp, "cmpDel:${s.file}", onActivate = remove) { TextButton(onClick = remove, enabled = inUseBy.isEmpty()) { Text("Delete") } }
                    }
                }
                val pickFile = { importLauncher.launch(InAppFilePicker.buildIntent(context, arrayOf("wcp"), "Choose a component package (-linux .wcp)")) }
                DpButton(dp, "cmpImport", onActivate = pickFile) { TextButton(onClick = pickFile) { Text("Import a .wcp…") } }
                Spacer(Modifier.height(8.dp))

                Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                    Text("On the Nightlies", style = MaterialTheme.typography.titleSmall, modifier = Modifier.weight(1f))
                    Text(
                        if (checking) "checking…" else if (catalogAt > 0) "checked " + java.text.DateFormat.getTimeInstance(java.text.DateFormat.SHORT).format(java.util.Date(catalogAt * 1000)) else "never checked",
                        fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                if (available.isEmpty()) Text(
                    if (catalogAt == 0L) "Check the Nightlies to list the packages." else "Nothing new since the last check.",
                    style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.onSurfaceVariant
                )
                for (d in available) {
                    val progress = downloads[d.file]
                    Row(verticalAlignment = Alignment.CenterVertically, modifier = Modifier.fillMaxWidth()) {
                        Column(Modifier.weight(1f)) {
                            Text("${labelOf[d.comp]} · " + d.file.removeSuffix(".wcp"), fontSize = 13.sp)
                            Text("${d.release} · " + String.format("%.1f MB", d.size / 1048576.0), fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        if (progress == null) {
                            val start = { download(d) }
                            DpButton(dp, "cmpDl:${d.file}", onActivate = start) { TextButton(onClick = start, enabled = busy == null) { Text("Download") } }
                        } else Column(horizontalAlignment = Alignment.End, modifier = Modifier.width(96.dp)) {
                            Text(if (progress < 0) "…" else "$progress%", fontSize = 11.sp, color = MaterialTheme.colorScheme.onSurfaceVariant)
                            Spacer(Modifier.height(4.dp))
                            if (progress < 0) LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                            else LinearProgressIndicator(progress = { progress / 100f }, modifier = Modifier.fillMaxWidth())
                        }
                    }
                }
                Spacer(Modifier.height(8.dp))
            }
        }
    }

    confirm?.let { (title, body, go) ->
        AlertDialog(
            onDismissRequest = { confirm = null },
            title = { Text(title) },
            text = { Text(body, fontSize = 14.sp) },
            confirmButton = { DeckDialogBars(); TextButton(onClick = { confirm = null; go() }) { Text(title.substringBefore(' ')) } },
            dismissButton = { TextButton(onClick = { confirm = null }) { Text("Cancel") } },
        )
    }
}

// A shortcut stores only the variables explicitly set on it; the container's own values are
// merged underneath at launch (XServerDisplayActivity), so an empty editor here still inherits
// everything from the container. Nothing is seeded from the container into the shortcut.
@Composable
private fun ScEnvVarsTab(
    envVars: String,
    onEnvVarsChange: (String) -> Unit,
    gameDir: File?,
    /** A Linux (gamescope) entry: this tab carries its own "?" for the variables and the DLL toggle. */
    isLinuxEntry: Boolean = false,
) {
    // Own helpRes, like every other tab composable here (the dialog's is out of scope).
    var helpRes by remember { mutableStateOf<Int?>(null) }
    helpRes?.let { HelpDialog(it) { helpRes = null } }
    Column {
        if (isLinuxEntry) {
            Row(verticalAlignment = Alignment.CenterVertically) {
                Text("Environment variables", modifier = Modifier.weight(1f), fontWeight = FontWeight.Medium)
                LinuxHelp(true, R.string.help_linux_env_vars) { helpRes = it }
            }
        }
        EnvVarsEditor(
            value = envVars,
            onValueChange = onEnvVarsChange,
            modifier = Modifier.fillMaxWidth(),
            gameDir = gameDir,
            // The toggle lives inside the shared editor, so its Linux wording is handed in as text.
            preferDllsHelp = if (isLinuxEntry) stringResource(R.string.help_linux_prefer_game_dlls) else null
        )
    }
}

@Composable
private fun ScAdvancedTab(
    /** The shortcut being edited — preset edits made here belong to THIS game and are stored on it. */
    shortcut: Shortcut,
    /** A preset was added / duplicated / removed / imported, so both lists need re-reading. */
    onPresetListChanged: () -> Unit,
    isArm64EC: Boolean,
    /**
     * An entry the Linux runtime owns. Its session reads the FEXCore preset and the controls profile
     * and pins CPU affinity through the compositor, but has no prefix for the x86 Wine backend,
     * Wine's startup services or the vkBasalt/ReShade layers to act on.
     */
    isLinuxEntry: Boolean = false,
    box64Versions: List<String>,
    selectedBox64Version: String,
    onBox64VersionChange: (String) -> Unit,
    box64Presets: List<Box64Preset>,
    selectedBox64PresetIndex: Int,
    onBox64PresetIndexChange: (Int) -> Unit,
    fexCoreVersions: List<String>,
    selectedFexCoreVersion: String,
    onFexVersionChange: (String) -> Unit,
    fexCorePresets: List<FEXCorePreset>,
    selectedFexPresetIndex: Int,
    onFexPresetIndexChange: (Int) -> Unit,
    controlsProfiles: List<ControlsProfile>,
    selectedControlsProfileIndex: Int,
    onControlsProfileChange: (Int) -> Unit,
    startupSelectionEntries: List<String>,
    selectedStartupSelection: String,
    onStartupChange: (String) -> Unit,
    startupServicesEnabled: Set<String>,
    onStartupServiceToggle: (String, Boolean) -> Unit,
    cpuListViewRef: MutableState<CPUListView?>,
    initialCpuList: String,
    onCpuListSnapshot: (String) -> Unit,
    // Linux-only: the Steam client + compositor list, and the list a client-launched game gets.
    linuxClientCpuListViewRef: MutableState<CPUListView?> = mutableStateOf<CPUListView?>(null),
    initialLinuxClientCpuList: String = "",
    onLinuxClientCpuListSnapshot: (String) -> Unit = {},
    linuxGameCpuListViewRef: MutableState<CPUListView?> = mutableStateOf<CPUListView?>(null),
    initialLinuxGameCpuList: String = "",
    onLinuxGameCpuListSnapshot: (String) -> Unit = {},
    sharpnessEffectEntries: List<String>,
    selectedSharpnessEffect: String,
    onSharpnessEffectChange: (String) -> Unit,
    sharpnessLevel: Int,
    onSharpnessLevelChange: (Int) -> Unit,
    sharpnessDenoise: Int,
    onSharpnessDenoiseChange: (Int) -> Unit,
    reshadeLoadout: ReshadeLoadoutState = ReshadeLoadoutState(),
    reshadeEffects: List<ReshadeManager.ReshadeEffect> = emptyList(),
    onReshadeCatalogChanged: () -> Unit = {},
    reshadeSupported: Boolean = true,
    onShowBox64DownloadSheet: () -> Unit = {},
    onShowFexCoreDownloadSheet: () -> Unit = {},
    /** Installed Box64EC builds ("verName-verCode"); "" selection = follow the container. */
    box64ECVersions: List<String> = emptyList(),
    selectedBox64ECVersion: String = "",
    onBox64ECVersionChange: (String) -> Unit = {},
    onShowBox64ECDownloadSheet: () -> Unit = {},
    /** Force SSBS override: "" = follow the container, "1" = on, "0" = off. */
    forceSsbs: String = "",
    onForceSsbsChange: (String) -> Unit = {},
    /** Sync CPU topology override: "" = follow the container, "1" = on, "0" = off. */
    syncCpuTopology: String = "",
    onSyncCpuTopologyChange: (String) -> Unit = {},
    /** Idle-thread throttle override: "" = follow the container, else the game's own list ("dx7", "none"). */
    idleThrottle: String = "",
    onIdleThrottleChange: (String) -> Unit = {},
) {
    val context = LocalContext.current
    // Bumped when a preset's values or the preset list change, so the "customised" badges
    // re-evaluate — that state lives on the Shortcut, which Compose cannot observe by itself.
    var presetRevision by remember { mutableIntStateOf(0) }
    // Flush legacy CPUListView selection back to the parent (Shortcut extras)
    // before the tab leaves composition, so a tab switch doesn't drop edits.
    DisposableEffect(Unit) {
        onDispose {
            cpuListViewRef.value?.let { onCpuListSnapshot(it.checkedCPUListAsString) }
            cpuListViewRef.value = null
            linuxClientCpuListViewRef.value?.let { onLinuxClientCpuListSnapshot(it.checkedCPUListAsString) }
            linuxClientCpuListViewRef.value = null
            linuxGameCpuListViewRef.value?.let { onLinuxGameCpuListSnapshot(it.checkedCPUListAsString) }
            linuxGameCpuListViewRef.value = null
        }
    }
    // On arm64ec containers the x86 backend is WOWBox64, not Box64 — label it correctly (matching
    // the container editor). The dropdown data already reads the right content type; only the label
    // was hardcoded "Box64".
    val emulatorLabel = if (isArm64EC) "WOWBox64" else "Box64"
    // Per-field "?" help — this tab is its own composable, so it carries its own helpRes
    // (mirrors the container editor's per-composable HelpDialog pattern).
    var helpRes by remember { mutableStateOf<Int?>(null) }
    helpRes?.let { HelpDialog(it) { helpRes = null } }
    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
        // Box64/WOWBox64 runs x86 Windows code inside the prefix. The Linux runtime's x86 games go
        // through its own FEX, so this whole section (and its per-game preset) reaches nothing there.
        if (!isLinuxEntry) {
        SectionBox(title = emulatorLabel) {
            Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                LabeledDropdown(
                    label = "$emulatorLabel Version",
                    options = box64Versions,
                    selectedOption = box64Versions.firstOrNull { it == selectedBox64Version } ?: selectedBox64Version,
                    onSelect = onBox64VersionChange,
                    modifier = Modifier.weight(1f)
                )
                OutlinedButton(
                    onClick = onShowBox64DownloadSheet,
                    modifier = Modifier.size(40.dp),
                    border = androidx.compose.foundation.BorderStroke(2.dp, MaterialTheme.colorScheme.primary),
                    contentPadding = PaddingValues(0.dp),
                    shape = RoundedCornerShape(8.dp)
                ) {
                    Icon(Icons.Default.Settings, contentDescription = "Download $emulatorLabel", tint = MaterialTheme.colorScheme.primary)
                }
            }
            Spacer(Modifier.height(8.dp))
            val presetNames = box64Presets.map { it.name }
            val b64Id = box64Presets.getOrNull(selectedBox64PresetIndex)?.id ?: ""
            val b64Customised = remember(presetRevision, b64Id) {
                b64Id.isNotEmpty() && PresetOverrides.isCustomised(
                    context, false, b64Id, PresetScope.SHORTCUT, shortcut.container, shortcut
                )
            }
            Row(verticalAlignment = Alignment.CenterVertically) {
                LabeledDropdown(
                    label = "$emulatorLabel Preset",
                    options = presetNames,
                    selectedOption = presetNames.getOrElse(selectedBox64PresetIndex) { "" },
                    onSelect = { opt -> onBox64PresetIndexChange(presetNames.indexOf(opt).coerceAtLeast(0)) },
                    modifier = Modifier.weight(1f)
                )
                if (b64Customised) PresetCustomBadge()
            }
            // Scoped to this game: the shared preset, its container and every other game stay as
            // they are. Values ride this dialog's OK, like every other field here.
            PresetEditorRow(
                kind = PresetKind.BOX64,
                selectedPresetId = b64Id,
                scope = PresetScope.SHORTCUT,
                container = shortcut.container,
                shortcut = shortcut,
                onSelect = { id ->
                    box64Presets.indexOfFirst { it.id == id }
                        .takeIf { it >= 0 }?.let(onBox64PresetIndexChange)
                },
                onListChanged = { onPresetListChanged(); presetRevision++ },
                onValuesChanged = { presetRevision++ },
            )
        }
        }

        // Box64EC — the x86-64 translator alternative to FEXCore on arm64ec (General tab picks which
        // one runs). Per-game build override; the first entry keeps the container's choice.
        if (isArm64EC && !isLinuxEntry) {
            SectionBox(title = "Box64EC") {
                val containerDefault = "Container default"
                val ecOptions = listOf(containerDefault) + box64ECVersions
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    LabeledDropdown(
                        label = "Box64EC Version",
                        options = ecOptions,
                        selectedOption = if (selectedBox64ECVersion.isEmpty() || selectedBox64ECVersion !in box64ECVersions)
                            containerDefault else selectedBox64ECVersion,
                        onSelect = { onBox64ECVersionChange(if (it == containerDefault) "" else it) },
                        enabled = box64ECVersions.isNotEmpty(),
                        modifier = Modifier.weight(1f)
                    )
                    OutlinedButton(
                        onClick = onShowBox64ECDownloadSheet,
                        modifier = Modifier.size(40.dp),
                        border = androidx.compose.foundation.BorderStroke(2.dp, MaterialTheme.colorScheme.primary),
                        contentPadding = PaddingValues(0.dp),
                        shape = RoundedCornerShape(8.dp)
                    ) {
                        Icon(Icons.Default.Settings, contentDescription = "Download Box64EC", tint = MaterialTheme.colorScheme.primary)
                    }
                }
                Text(
                    if (box64ECVersions.isEmpty()) "No Box64EC installed. Import a Box64EC .wcp with the gear button."
                    else "Runs 64-bit games when Emulator (64-bit) is set to Box64EC. Presets: the WOWBox64 preset's BOX64_* variables apply to Box64EC too.",
                    color = MaterialTheme.colorScheme.onSurfaceVariant,
                    fontSize = 11.5.sp
                )
            }
        }

        // A Linux session hands the FEXCore preset to the games the Steam client launches whatever the
        // container's Windows architecture is, so the section is offered there even off arm64ec.
        if (isArm64EC || isLinuxEntry) {
            SectionBox(title = "FEXCore") {
                // The version picks which FEX build is staged into the container for the Wine
                // launcher; the Linux runtime carries its own, so only the preset is offered there.
                if (!isLinuxEntry) {
                Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
                    LabeledDropdown(
                        label = stringResource(R.string.fexcore_version),
                        options = fexCoreVersions,
                        selectedOption = fexCoreVersions.firstOrNull { it == selectedFexCoreVersion } ?: selectedFexCoreVersion,
                        onSelect = onFexVersionChange,
                        modifier = Modifier.weight(1f)
                    )
                    IconButton(onClick = { helpRes = R.string.help_fexcore_version }) {
                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                    }
                    OutlinedButton(
                        onClick = onShowFexCoreDownloadSheet,
                        modifier = Modifier.size(40.dp),
                        border = androidx.compose.foundation.BorderStroke(2.dp, MaterialTheme.colorScheme.primary),
                        contentPadding = PaddingValues(0.dp),
                        shape = RoundedCornerShape(8.dp)
                    ) {
                        Icon(Icons.Default.Settings, contentDescription = "Download FEXCore", tint = MaterialTheme.colorScheme.primary)
                    }
                }
                Spacer(Modifier.height(8.dp))
                }
                val fexNames = fexCorePresets.map { it.name }
                val fexId = fexCorePresets.getOrNull(selectedFexPresetIndex)?.id ?: ""
                val fexCustomised = remember(presetRevision, fexId) {
                    fexId.isNotEmpty() && PresetOverrides.isCustomised(
                        context, true, fexId, PresetScope.SHORTCUT, shortcut.container, shortcut
                    )
                }
                Row(verticalAlignment = Alignment.CenterVertically) {
                    LabeledDropdown(
                        label = stringResource(R.string.fexcore_preset),
                        options = fexNames,
                        selectedOption = fexNames.getOrElse(selectedFexPresetIndex) { "" },
                        onSelect = { opt -> onFexPresetIndexChange(fexNames.indexOf(opt).coerceAtLeast(0)) },
                        modifier = Modifier.weight(1f)
                    )
                    IconButton(onClick = { helpRes = if (isLinuxEntry) R.string.help_linux_fexcore_preset else R.string.help_fexcore_preset }) {
                        Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                    }
                    if (fexCustomised) PresetCustomBadge()
                }
                PresetEditorRow(
                    kind = PresetKind.FEXCORE,
                    selectedPresetId = fexId,
                    scope = PresetScope.SHORTCUT,
                    container = shortcut.container,
                    shortcut = shortcut,
                    onSelect = { id ->
                        fexCorePresets.indexOfFirst { it.id == id }
                            .takeIf { it >= 0 }?.let(onFexPresetIndexChange)
                    },
                    onListChanged = { onPresetListChanged(); presetRevision++ },
                    onValuesChanged = { presetRevision++ },
                )
                // Force SSBS — the Wine launcher's knob, so not offered to a Linux session.
                if (!isLinuxEntry) {
                    Spacer(Modifier.height(8.dp))
                    // Entry 0 names what the container is set to, so "follow the container" is not a guess.
                    val ssbsOn = stringResource(R.string.force_ssbs_on)
                    val ssbsOff = stringResource(R.string.force_ssbs_off)
                    val ssbsOptions = listOf(
                        stringResource(R.string.force_ssbs_container_default,
                            if (shortcut.container.isForceSsbs) ssbsOn else ssbsOff),
                        ssbsOn, ssbsOff
                    )
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        LabeledDropdown(
                            label = stringResource(R.string.force_ssbs),
                            options = ssbsOptions,
                            selectedOption = when (forceSsbs) { "1" -> ssbsOptions[1]; "0" -> ssbsOptions[2]; else -> ssbsOptions[0] },
                            onSelect = { onForceSsbsChange(when (it) { ssbsOptions[1] -> "1"; ssbsOptions[2] -> "0"; else -> "" }) },
                            modifier = Modifier.weight(1f)
                        )
                        IconButton(onClick = { helpRes = R.string.help_force_ssbs }) {
                            Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                        }
                    }
                    Text(
                        stringResource(R.string.force_ssbs_summary),
                        color = MaterialTheme.colorScheme.onSurfaceVariant,
                        fontSize = 11.5.sp
                    )
                }
            }
        }

        val profileNames = mutableListOf(stringResource(R.string.none))
        profileNames.addAll(controlsProfiles.map { it.getName() })
        Row(verticalAlignment = Alignment.CenterVertically, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
            LabeledDropdown(
                label = "Controls Profile",
                options = profileNames,
                selectedOption = profileNames.getOrElse(selectedControlsProfileIndex) { profileNames.first() },
                onSelect = { opt -> onControlsProfileChange(profileNames.indexOf(opt).coerceAtLeast(0)) },
                modifier = Modifier.weight(1f)
            )
            LinuxHelp(isLinuxEntry, R.string.help_linux_controls_profile) { helpRes = it }
        }

        // Which Wine services the prefix starts with. A gamescope session starts no wineserver at all.
        if (!isLinuxEntry) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            LabeledDropdown(
                label = stringResource(R.string.startup_selection),
                options = startupSelectionEntries,
                selectedOption = selectedStartupSelection,
                onSelect = onStartupChange,
                modifier = Modifier.weight(1f)
            )
            IconButton(onClick = { helpRes = R.string.help_startup_selection }) {
                Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
            }
        }

        // Custom per-service toggles — only shown when "Custom" (index 3) is selected. Shares the
        // container editor's list composable so the two screens can't drift.
        if (startupSelectionEntries.indexOf(selectedStartupSelection) == Container.STARTUP_SELECTION_CUSTOM.toInt()) {
            StartupServicesToggleList(
                enabled = startupServicesEnabled,
                onToggle = onStartupServiceToggle
            )
        }
        }

        // A Linux session runs two things that want different cores: the Steam client (the compositor
        // draws its Big Picture UI, which is what feels sluggish) and whatever game the client launches.
        // The Wine path has the one process tree, so it keeps the single section below.
        if (isLinuxEntry) {
            // Each section's title is drawn by SectionBox, so the "?" goes in that box's own top corner.
            SectionBox(title = "Steam client cores") {
                Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
                    LinuxHelp(true, R.string.help_linux_client_cores) { helpRes = it }
                }
                AndroidView(
                    factory = { ctx ->
                        CPUListView(ctx).also { cpv ->
                            cpv.setCheckedCPUList(initialLinuxClientCpuList)
                            linuxClientCpuListViewRef.value = cpv
                        }
                    },
                    modifier = Modifier.fillMaxWidth().wrapContentHeight()
                )
            }
            SectionBox(title = "Game cores") {
                Row(modifier = Modifier.fillMaxWidth(), horizontalArrangement = Arrangement.End) {
                    LinuxHelp(true, R.string.help_linux_game_cores) { helpRes = it }
                }
                AndroidView(
                    factory = { ctx ->
                        CPUListView(ctx).also { cpv ->
                            cpv.setCheckedCPUList(initialLinuxGameCpuList)
                            linuxGameCpuListViewRef.value = cpv
                        }
                    },
                    modifier = Modifier.fillMaxWidth().wrapContentHeight()
                )
            }
        } else {
        SectionBox(title = stringResource(R.string.processor_affinity)) {
            AndroidView(
                factory = { ctx ->
                    CPUListView(ctx).also { cpv ->
                        cpv.setCheckedCPUList(initialCpuList)
                        cpuListViewRef.value = cpv
                    }
                },
                modifier = Modifier.fillMaxWidth().wrapContentHeight()
            )
            Spacer(Modifier.height(8.dp))
            // Entry 0 names what the container is set to, as Force SSBS does.
            val topoOn = stringResource(R.string.force_ssbs_on)
            val topoOff = stringResource(R.string.force_ssbs_off)
            val topoOptions = listOf(
                stringResource(R.string.force_ssbs_container_default,
                    if (shortcut.container.isSyncCpuTopology) topoOn else topoOff),
                topoOn, topoOff
            )
            Row(verticalAlignment = Alignment.CenterVertically) {
                LabeledDropdown(
                    label = stringResource(R.string.sync_cpu_topology),
                    options = topoOptions,
                    selectedOption = when (syncCpuTopology) { "1" -> topoOptions[1]; "0" -> topoOptions[2]; else -> topoOptions[0] },
                    onSelect = { onSyncCpuTopologyChange(when (it) { topoOptions[1] -> "1"; topoOptions[2] -> "0"; else -> "" }) },
                    modifier = Modifier.weight(1f)
                )
                IconButton(onClick = { helpRes = R.string.help_sync_cpu_topology }) {
                    Icon(Icons.Default.Help, contentDescription = "What is this?", modifier = Modifier.size(18.dp))
                }
            }
            Spacer(Modifier.height(8.dp))
            // Idle-thread throttle: the game's own list, else the container's ("Use container setting" in the pop-up).
            IdleThrottleRow(
                value = idleThrottle.ifEmpty { null },
                containerValue = shortcut.container.sleep0ThrottleSkip,
                onChange = { onIdleThrottleChange(it ?: "") },
                onHelp = { helpRes = R.string.help_idle_throttle },
            )
        }
        }

        // vkBasalt (sharpness) and the ReShade loadout are Vulkan layers switched on through the Wine
        // environment, which the gamescope path never builds; the client's games load neither.
        if (!isLinuxEntry) {
        SectionBox(title = "Sharpness (VKBasalt)") {
            LabeledDropdown(
                label = "Effect",
                options = sharpnessEffectEntries,
                selectedOption = selectedSharpnessEffect,
                onSelect = onSharpnessEffectChange
            )
            Spacer(Modifier.height(8.dp))
            Text("Level: $sharpnessLevel%", style = MaterialTheme.typography.bodySmall)
            Slider(
                value = sharpnessLevel.toFloat(),
                onValueChange = { onSharpnessLevelChange(it.toInt()) },
                valueRange = 0f..100f,
                steps = 99
            )
            Text("Denoise: $sharpnessDenoise%", style = MaterialTheme.typography.bodySmall)
            Slider(
                value = sharpnessDenoise.toFloat(),
                onValueChange = { onSharpnessDenoiseChange(it.toInt()) },
                valueRange = 0f..100f,
                steps = 99
            )
        }

        // ReShade multi-effect loadout (vkBasalt drop-in). Multi-select picker + solo/stack mode + a
        // collapsible per-effect param block. Only applies to DXVK/VKD3D (Vulkan) games — a hint shows.
        SectionBox(title = "ReShade loadout") {
            ReshadeLoadoutEditor(
                state = reshadeLoadout,
                effects = reshadeEffects,
                supported = reshadeSupported,
                onCatalogChanged = onReshadeCatalogChanged,
            )
        }
        }
    }
}

// ─────────────────────────────────────────────────────────────────────────────
// Non-composable helpers
// ─────────────────────────────────────────────────────────────────────────────

/**
 * Small portrait thumbnail for a Steam search result: loads the 600x900 library cover via Coil,
 * falling back to the landscape header when the portrait 404s, then to a plain placeholder box.
 * Disk cache is disabled so Coil never serves a cached 404 for a since-published cover.
 */
@Composable
internal fun SteamResultThumbnail(appId: Int) {
    val context = LocalContext.current
    var useHeader by remember(appId) { mutableStateOf(false) }
    val url = if (useHeader) SteamStoreSearch.headerUrl(appId) else SteamStoreSearch.coverUrl(appId)
    val request = remember(url) {
        ImageRequest.Builder(context)
            .data(url)
            .diskCachePolicy(CachePolicy.DISABLED)
            .memoryCachePolicy(CachePolicy.ENABLED)
            .build()
    }
    SubcomposeAsyncImage(
        model = request,
        contentDescription = null,
        contentScale = ContentScale.Crop,
        modifier = Modifier
            .size(width = 34.dp, height = 50.dp)
            .clip(RoundedCornerShape(4.dp)),
        loading = {
            Box(Modifier.fillMaxSize().background(OnSurfaceVariant.copy(alpha = 0.1f)))
        },
        error = {
            if (!useHeader) useHeader = true
            else Box(Modifier.fillMaxSize().background(OnSurfaceVariant.copy(alpha = 0.15f)))
        },
    )
}

/** Record the resolved Steam [appId] as a shortcut extra (rides with the .desktop through renames). */
internal fun recordSteamAppId(container: Container, base: String, appId: Int) {
    val f = File(container.getDesktopDir(), "$base.desktop")
    if (!f.isFile) return
    runCatching { Shortcut(container, f).apply { putExtra("steamAppId", appId.toString()); saveData() } }
}

/** Best-effort blocking image download (call off the main thread). Null on any failure. */
private fun downloadBitmapOrNull(url: String): Bitmap? = try {
    val conn = java.net.URL(url).openConnection() as java.net.HttpURLConnection
    conn.connectTimeout = 15000
    conn.readTimeout = 20000
    conn.setRequestProperty("User-Agent", "Mozilla/5.0")
    val bmp = if (conn.responseCode in 200..299) BitmapFactory.decodeStream(conn.inputStream) else null
    conn.disconnect()
    ImageUtils.fitCoverArt(bmp)
} catch (_: Exception) { null }

/**
 * Apply the Steam [appId] to the shortcut named [base] in [container]: records the appId as a
 * shortcut extra (seeds later redist detection; it rides with the .desktop through any rename) and
 * sets its cover art — Steam CDN 600x900 portrait, falling back to the landscape header. Writes
 * both customCoverArt and the grid-tile icon PNG (keyed on the current base). Returns the bitmap or null.
 */
internal fun applySteamCover(container: Container, base: String, appId: Int): Bitmap? {
    val shortcutFile = File(container.getDesktopDir(), "$base.desktop")
    if (!shortcutFile.isFile) return null
    // A cover the user picked stays (coverSource=user); only the Steam link is recorded. The editor's
    // "use Steam's art" clears the mark before it calls here.
    if (runCatching { CustomCover.isCustom(Shortcut(container, shortcutFile)) }.getOrDefault(false)) {
        recordSteamAppId(container, base, appId)
        return null
    }
    // The tall library cover Steam lists for the app (older games name it differently), else the
    // usual cover file, else the header.
    val listed = runCatching { SteamStoreSearch.libraryAssets(appId) }.getOrDefault(LinkedHashMap())
    val bmp = (listed["Cover"] ?: listed["Store cover"])?.let { downloadBitmapOrNull(it) }
        ?: downloadBitmapOrNull(SteamStoreSearch.coverUrl(appId))
        ?: downloadBitmapOrNull(SteamStoreSearch.headerUrl(appId))
    return try {
        val shortcut = Shortcut(container, shortcutFile)
        shortcut.putExtra("steamAppId", appId.toString())
        if (bmp != null) {
            CustomCover.forget(shortcut) // the saved originals of an earlier custom cover no longer apply
            shortcut.saveCustomCoverArt(bmp) // persists cover + saveData() (writes the extra too)
            container.getIconsDir(64)?.let { iconsDir ->
                if (!iconsDir.exists()) iconsDir.mkdirs()
                FileUtils.saveBitmapToFile(bmp, File(iconsDir, "$base.png"))
            }
        } else {
            shortcut.saveData() // no art, but still persist the recorded appId
        }
        bmp
    } catch (_: Exception) { null }
}

private fun renameShortcut(shortcut: Shortcut, newName: String) {
    val parent = shortcut.file.parentFile ?: return
    val oldFile = shortcut.file
    val newFile = File(parent, "$newName.desktop")
    if (!newFile.isFile && oldFile.renameTo(newFile)) {
        runCatching {
            val field: Field = Shortcut::class.java.getDeclaredField("file")
            field.isAccessible = true
            field.set(shortcut, newFile)
        }
        val lnk = File(parent, "${shortcut.name}.lnk")
        if (lnk.isFile) lnk.renameTo(File(parent, "$newName.lnk"))
    }
}

/** Add if absent, drop if present — the whole of what tapping a card in selection mode does. */
private fun Set<String>.toggle(path: String): Set<String> =
    if (path in this) this - path else this + path

// The real launch — builds the XServerDisplayActivity intent (or the XR path) for a shortcut. Steam-
// origin games funnel through the launch-method popup (see requestLaunch) BEFORE reaching here; every
// other game comes straight in.
// [preflightDone] = the SteamLite pre-flight already pulled cloud saves; the activity skips its own pull.
internal fun launchShortcutNow(activity: Activity, shortcut: Shortcut, preflightDone: Boolean = false) {
    // Backstop for any path that reaches here without going through requestLaunch: an Android game
    // never opens a session.
    if (AndroidGames.isAndroidEntry(shortcut)) {
        val r = AndroidGames.launch(activity, shortcut)
        if (r == AndroidGames.LaunchResult.STARTED) {
            recordLastPlayed(shortcut)
            com.winlator.star.sound.UiSounds.cue(com.winlator.star.sound.UiCue.LAUNCH)
        }
        AndroidGames.failureMessage(shortcut, r)?.let { Toast.makeText(activity, it, Toast.LENGTH_SHORT).show() }
        return
    }
    recordLastPlayed(shortcut)
    com.winlator.star.sound.UiSounds.cue(com.winlator.star.sound.UiCue.LAUNCH)
    if (!XrActivity.isEnabled(activity)) {
        // Effective display backend: per-game override, else the container default. Wayland reuses
        // XServerDisplayActivity's launch machinery via a guarded wayland_mode flag.
        val backend = shortcut.getExtra("displayBackend", shortcut.container.displayBackend)
        val wayland = backend == com.winlator.star.container.Container.DISPLAY_BACKEND_WAYLAND
        val intent = Intent(activity, XServerDisplayActivity::class.java).apply {
            putExtra("container_id", shortcut.container.id)
            putExtra("shortcut_path", shortcut.file.path)
            putExtra("shortcut_name", shortcut.name)
            putExtra("disableXinput", shortcut.getExtra("disableXinput", "0"))
            if (preflightDone) putExtra(SteamSessionManager.EXTRA_PREFLIGHT_DONE, true)
            if (wayland) putExtra("wayland_mode", true)
        }
        if (!launchOnExternalDisplay(activity, shortcut, intent)) activity.startActivity(intent)
    } else {
        XrActivity.openIntent(activity, shortcut.container.id, shortcut.file.path)
    }
}

/**
 * Extra Data key holding the wall-clock millis of the game's last launch (absent = never launched from here).
 * Only a launch writes it; a game that was merely added carries `addedAt` instead (see ShortcutOrder), so
 * it never passes for played.
 */
internal const val EXTRA_LAST_PLAYED = "lastPlayed"

/**
 * Stamps [EXTRA_LAST_PLAYED] on the shortcut; the Deck's "Continue playing" order and "Last played" line
 * read it. saveData() rewrites the .desktop file, so its modified time is put back afterwards, since the
 * Deck's "Recently added" shelf sorts on it. Best-effort: a failed write never blocks the launch.
 */
internal fun recordLastPlayed(shortcut: Shortcut) {
    runCatching {
        val modified = shortcut.file.lastModified()
        shortcut.putExtra(EXTRA_LAST_PLAYED, System.currentTimeMillis().toString())
        shortcut.saveData()
        if (modified > 0L) shortcut.file.setLastModified(modified)
    }
}

/**
 * "Launch this game on the TV" (the shortcut's TV tab — see display.ExternalDisplay): start the session
 * ON the external display instead of the handheld. Returns true when it did, false when the caller
 * should launch normally.
 *
 * This is what makes HDR work on a TV: the compositor's HDR gate is decided from the display the
 * activity's window is on, so a session started here asks the TV about HDR10 rather than the handheld
 * panel. setLaunchDisplayId is allowed for any app on a public display (a plugged-in HDMI/DP screen),
 * so there is no root and no permission behind it — but the system may still decline, and a display can
 * vanish between the check and the call. Anything going wrong falls back to an ordinary launch with a
 * toast rather than leaving the user with no game.
 */
internal fun launchOnExternalDisplay(activity: Activity, shortcut: Shortcut, intent: Intent): Boolean {
    if (!com.winlator.star.display.ExternalDisplay.launchOnTv(shortcut)) return false
    val display = com.winlator.star.display.ExternalDisplay.find(activity) ?: return false
    val options = com.winlator.star.display.ExternalDisplay.launchOptions(display.displayId) ?: return false
    // The caller's intent is handed back to it untouched if this fails, so remember what it built:
    // NEW_TASK is ours to add for the TV launch, and ours to take away again.
    val callerHadNewTask = (intent.flags and Intent.FLAG_ACTIVITY_NEW_TASK) != 0
    return try {
        // A task on another display needs its own task; the session also has to be told WHICH display it
        // was aimed at, so it can tell "the TV was unplugged" from any other configuration change.
        intent.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        intent.putExtra(com.winlator.star.display.ExternalDisplay.EXTRA_DISPLAY_ID, display.displayId)
        // The handheld's companion screen goes up BEFORE the session, never after: Android focuses the
        // display whose activity was started LAST, and the physical controller follows that focus - so
        // starting it the other way round would take the pad off the TV at launch, the very problem the
        // screen is there to explain. It carries a copy of the finished intent, which is what its "Send
        // input back to the TV" button replays. The session takes the screen down again itself if the
        // system declines the TV (a refusal nothing here can see) or when the game ends.
        com.winlator.star.display.TvCompanionActivity.show(activity, shortcut.name, display, Intent(intent))
        activity.startActivity(intent, options)
        true
    } catch (_: Exception) {
        // Refused (an untrusted/private display, a vendor policy): drop the TV bits and let the caller
        // start it the ordinary way, but say why the game is not on the TV. BOTH bits — the extra and
        // NEW_TASK — or the ordinary startActivity below runs a singleTask activity with a flag no
        // normal launch sets, which is its own source of odd task/back-stack behaviour.
        // The companion went up first, so take it down: this game is about to open on the handheld.
        com.winlator.star.display.TvCompanionActivity.dismiss("the TV launch was refused")
        intent.removeExtra(com.winlator.star.display.ExternalDisplay.EXTRA_DISPLAY_ID)
        if (!callerHadNewTask) intent.removeFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        Toast.makeText(
            activity,
            "Couldn't start this game on ${com.winlator.star.display.ExternalDisplay.title(display)} — opening on the handheld instead.",
            Toast.LENGTH_LONG,
        ).show()
        false
    }
}

internal fun addToHomeScreen(context: Context, shortcut: Shortcut) {
    if (shortcut.getExtra("uuid").isEmpty()) shortcut.genUUID()
    try {
        val sm = ContextCompat.getSystemService(context, ShortcutManager::class.java)
        if (sm != null && sm.isRequestPinShortcutSupported) {
            // An Android game's pin opens the app itself, exactly like its own launcher icon.
            val pkg = AndroidGames.packageOf(shortcut)
            val intent = if (pkg != null) {
                val launch = AndroidGames.launchIntent(context, shortcut) ?: run {
                    val why = if (AndroidGames.isInstalled(context, pkg)) AndroidGames.LaunchResult.FAILED
                    else AndroidGames.LaunchResult.NOT_INSTALLED
                    AndroidGames.failureMessage(shortcut, why)?.let { Toast.makeText(context, it, Toast.LENGTH_SHORT).show() }
                    return
                }
                // A pin must name an action. ACTION_VIEW is what Android reads a stored intent without one as.
                if (launch.action == null) launch.action = Intent.ACTION_VIEW
                launch
            } else MoveGameToContainer.pinIntent(context, shortcut) // shared with the move, which re-points pins
            val bmp: Bitmap = shortcut.icon
                ?: BitmapFactory.decodeResource(context.resources, com.winlator.star.R.drawable.icon_wine)
            val info = ShortcutInfo.Builder(context, shortcut.getExtra("uuid"))
                .setShortLabel(shortcut.name)
                .setLongLabel(shortcut.name)
                .setIcon(Icon.createWithBitmap(bmp))
                .setIntent(intent)
                .build()
            sm.requestPinShortcut(info, null)
        }
    } catch (e: Exception) {
        // E.g. an intent with a float extra: Android can't keep it in a pinned shortcut.
        android.util.Log.w("ShortcutsScreen", "could not pin ${shortcut.name}", e)
        Toast.makeText(context, "Couldn't add ${shortcut.name} to the home screen", Toast.LENGTH_SHORT).show()
    }
}

internal fun exportShortcut(context: Context, shortcut: Shortcut) {
    val prefs: SharedPreferences = PreferenceManager.getDefaultSharedPreferences(context)
    val uriString = prefs.getString("shortcuts_export_path_uri", null)

    val shortcutsDir: File = if (uriString != null) {
        val folderUri = Uri.parse(uriString)
        val pickedDir = DocumentFile.fromTreeUri(context, folderUri)
        if (pickedDir == null || !pickedDir.canWrite()) {
            Toast.makeText(context, "Cannot write to the selected folder", Toast.LENGTH_SHORT).show()
            return
        }
        File(FileUtils.getFilePathFromUri(context, folderUri))
    } else {
        File(SettingsFragment.DEFAULT_SHORTCUT_EXPORT_PATH)
    }

    if (!shortcutsDir.exists() && !shortcutsDir.mkdirs()) {
        Toast.makeText(context, "Failed to create default directory", Toast.LENGTH_SHORT).show()
        return
    }

    val exportFile = File(shortcutsDir, shortcut.file.name)
    val fileExists = exportFile.exists()

    try {
        val lines = mutableListOf<String>()
        var containerIdFound = false
        BufferedReader(FileReader(shortcut.file)).use { reader ->
            reader.lineSequence().forEach { line ->
                if (line.startsWith("container_id:")) {
                    lines += "container_id:${shortcut.container.id}"
                    containerIdFound = true
                } else {
                    lines += line
                }
            }
        }
        if (!containerIdFound) lines += "container_id:${shortcut.container.id}"

        FileWriter(exportFile, false).use { w ->
            lines.forEach { w.write("$it\n") }
        }

        Toast.makeText(
            context,
            if (fileExists) "Shortcut updated at ${exportFile.path}" else "Shortcut exported to ${exportFile.path}",
            Toast.LENGTH_LONG,
        ).show()
    } catch (_: IOException) {
        Toast.makeText(context, "Failed to export shortcut", Toast.LENGTH_LONG).show()
    }
}


/**
 * Marks a game whose files live on removable storage (SD card / USB) rather than internal.
 *
 * Worth surfacing because it explains behaviour the user would otherwise have to guess at: a game
 * on a card is slower to load, and it disappears entirely if the card is removed.
 */
@Composable
private fun EosBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF1A73E8))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "EOS",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * Marks a shortcut whose store source is the Epic Games Store (storeSource=epic). Deliberately a
 * neutral dark-grey pill so it reads as distinct from the blue EOS badge when both appear together.
 */
@Composable
private fun EpicBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF2A2A2A))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "EPIC",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * Marks a shortcut whose store source is GOG (storeSource=gog, or — for untagged legacy GOG installs
 * — an exec path under `gog_games`). GOG-brand purple pill, sized like the EPIC/EOS pills.
 */
@Composable
private fun GogBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF7A2FBB))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "GOG",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/** Valve's Windows Steam client (storeSource=windows_steam): Steam's navy, sized like the other pills. */
@Composable
private fun WindowsSteamBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF1B2838))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "WINDOWS STEAM",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * Marks a shortcut whose store source is Steam (storeSource=steam, or — for untagged legacy Steam
 * installs — an exec path under `steam_games`; see [isSteamOriginShortcut]). Steam-brand dark navy
 * pill, sized identically to the EPIC/EOS/GOG pills.
 */
@Composable
private fun SteamBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF1B2838))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "STEAM",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/** Xbox store pill (Xbox green), sized like the other store pills. */
@Composable
private fun XboxBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF107C10))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "XBOX",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * Marks a user-added game — imported via the "+" button or File Manager → Add as shortcut — as
 * distinct from a store-library game. Teal pill, sized like the STEAM/EPIC/EOS/GOG pills. See
 * [isCustomOriginShortcut] for the detection rule.
 */
@Composable
private fun AmazonBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFFE47911))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "AMAZON",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/** The Linux runtime's own pill: these entries are not user-added games and are not from a store. */
@Composable
private fun LinuxBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF5C4B8A)),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "LINUX",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
            modifier = Modifier.padding(horizontal = 5.dp, vertical = 2.dp),
        )
    }
}

/** An Android app from this phone (storeSource=android): Android green, sized like the store pills. */
@Composable
private fun AndroidBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF3DDC84))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "ANDROID",
            color = Color(0xFF062B17),
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/** Amazon-brand orange pill, sized identically to the EPIC/EOS/GOG/STEAM/CUSTOM pills. */
@Composable
private fun CustomBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF2A8C82))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "CUSTOM",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * True when a shortcut is a GOG game. GOG shortcuts are UNTAGGED (StarLaunchBridge stamps no
 * `storeSource` for the legacy GOG overload), so the load-bearing signal is the exec path living
 * under `gog_games` (installs at `imagefs/gog_games/…` → `Z:\gog_games\…`); the `storeSource==gog`
 * branch is defensive / forward-compat. Mirrors CustomSaveVault.isCustom's GOG exclusion.
 */
internal fun isGogShortcut(shortcut: Shortcut): Boolean =
    shortcut.getExtra("storeSource") == "gog" ||
        (shortcut.path?.contains("gog_games", ignoreCase = true) == true)

/**
 * True for a user-added game (the "+" button or File Manager → Add as shortcut). New manual imports
 * are tagged `storeSource=custom` (ExeShortcutImporter.writeExeShortcut); older untagged imports are
 * inferred as custom when they match NO recognized store — no store tag, and not on the legacy
 * `steam_games`/`gog_games` exec paths. Any shortcut carrying a non-custom store tag (steam/epic/gog/…)
 * is excluded, so store-library games never show the CUSTOM badge.
 */
internal fun isCustomOriginShortcut(shortcut: Shortcut): Boolean {
    // The Linux runtime's own entries carry no store tag, so they would otherwise read as
    // user-added games. They are neither: they get their own badge.
    if (LinuxShortcuts.isLinuxEntry(shortcut)) return false
    // Android games are tagged storeSource=android, which the rule below already excludes; said
    // here too so the CUSTOM pill can never sit next to the ANDROID one.
    if (AndroidGames.isAndroidEntry(shortcut)) return false
    val src = shortcut.getExtra("storeSource", "")
    if (src.isNotEmpty() && src != "custom") return false
    if (isSteamOriginShortcut(shortcut)) return false
    if (isGogShortcut(shortcut)) return false
    if (isAmazonShortcut(shortcut)) return false
    return true
}

/**
 * True when a shortcut is an Amazon Games title. New Amazon shortcuts are tagged
 * `storeSource=amazon` (StarLaunchBridge store overload); pre-tagging ones are recognised by the exec
 * path living under the Amazon install root (`imagefs/Amazon/<title>/…` → `Z:\Amazon\…`).
 */
/** Xbox store games: tagged storeSource=xbox (with xboxProductId) by StarLaunchBridge. */
internal fun isXboxShortcut(shortcut: Shortcut): Boolean = shortcut.getExtra("storeSource") == "xbox"

internal fun isAmazonShortcut(shortcut: Shortcut): Boolean {
    if (shortcut.getExtra("storeSource") == "amazon") return true
    val p = shortcut.path ?: return false
    return AMAZON_ROOT_RE.containsMatchIn(p)
}

private val AMAZON_ROOT_RE = Regex("""(^|[\\/])Amazon[\\/]""")

/**
 * EPIC + EOS + GOG pills clustered for the top-left corner of a shortcut's cover art. Caller aligns
 * and insets this (Alignment.TopStart, ~6dp); each pill keeps its own opaque background for contrast.
 */
// The stages of the "Copy to Drive C" flow, in order: confirm the source root, resolve a
// destination collision, run the background copy, then offer to delete the original.
// The two "+" imports that run in a Wine container, and so ask for one after being picked.
internal enum class ImportKind { EXE, FOLDER, WINDOWS_STEAM }

/** Shown when the game's container is the only one. */
internal const val NO_OTHER_CONTAINER = "There's no other container. Create one in Containers first."

/**
 * Shared coordinator for the editor's Container row and the Deck "Move to another container" hand-off.
 * Picks the target container and whether to keep a copy in this one (off: a move), then offers what
 * can come along to that target ([MoveGameToContainer.plan]: saves, the game's C: folder, the extras
 * the target lacks), shows why a choice can't be used, and runs [MoveGameToContainer] off the main
 * thread. [onEmuConflicts] gets emulator account ids from the copied saves that differ from the
 * target's. [onFinished] clears [target] and refreshes the list.
 */
@Composable
private fun MoveToContainerCoordinator(
    target: Shortcut?,
    containers: () -> List<Container>,
    onEmuConflicts: (List<GameSaveBackup.EmuIdConflict>) -> Unit,
    onFinished: () -> Unit,
) {
    if (target == null) return
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    val others = remember(target) { containers().filter { it.id != target.container.id } }
    var chosen by remember(target) { mutableStateOf(others.singleOrNull()) }
    var keepCopy by remember(target) { mutableStateOf(false) }
    // What can come along to the chosen container (null while it is worked out), and what is ticked.
    var plan by remember(target) { mutableStateOf<MoveGameToContainer.Plan?>(null) }
    var bringSaves by remember(target) { mutableStateOf(false) }
    var bringFolder by remember(target) { mutableStateOf(false) }
    var bringExtras by remember(target) { mutableStateOf(emptySet<String>()) }
    // Why the current choice can't be used (null = it can), checked off the main thread.
    var problem by remember(target) { mutableStateOf<String?>(null) }
    var checking by remember(target) { mutableStateOf(false) }
    // The step running now; non-null while the move runs.
    var stage by remember(target) { mutableStateOf<String?>(null) }
    val busy = stage != null

    LaunchedEffect(chosen) {
        val c = chosen ?: return@LaunchedEffect
        plan = null
        val p = withContext(Dispatchers.IO) { MoveGameToContainer.plan(context, target, c) }
        bringSaves = p.saves != null
        bringFolder = p.gameFolder != null && p.gameFolder.problem == null
        bringExtras = p.extras.filter { it.suggested && it.source != MoveGameToContainer.ExtraSource.UNAVAILABLE }.map { it.name }.toSet()
        plan = p
    }
    val options = MoveGameToContainer.Options(
        saves = bringSaves && plan?.saves != null,
        gameFolder = bringFolder && plan?.gameFolder != null,
        extras = bringExtras,
    )
    LaunchedEffect(chosen, keepCopy, plan, bringSaves, bringFolder, bringExtras) {
        val c = chosen ?: return@LaunchedEffect
        if (plan == null) return@LaunchedEffect
        checking = true
        problem = withContext(Dispatchers.IO) { MoveGameToContainer.problem(context, target, c, keepCopy, options, plan) }
        checking = false
    }
    val from = target.container.name

    OutlinedAlertDialog(
        onDismissRequest = { if (!busy) onFinished() },
        title = { Text("Move \"${target.name}\"") },
        text = {
            Column(
                modifier = Modifier.heightIn(max = 460.dp).verticalScroll(rememberScrollState()),
                verticalArrangement = Arrangement.spacedBy(8.dp),
            ) {
                Text("Now in \"$from\".", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                if (others.isEmpty()) {
                    Text(NO_OTHER_CONTAINER, color = OnSurfaceVariant)
                    return@Column
                }
                Text("Move to", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                others.forEach { c ->
                    Row(
                        verticalAlignment = Alignment.CenterVertically,
                        modifier = Modifier.fillMaxWidth().clickable(enabled = !busy) { chosen = c },
                    ) {
                        RadioButton(selected = chosen?.id == c.id, onClick = { chosen = c }, enabled = !busy)
                        Column(modifier = Modifier.weight(1f)) {
                            Text(c.name, color = OnSurface)
                            Text(c.wineVersion.orEmpty(), style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                        }
                    }
                }
                MoveBringRow(keepCopy, !busy, "Keep a copy in \"$from\"", null) { keepCopy = it }
                val p = plan
                if (chosen != null) {
                    Text("Bring along", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                    if (p == null) {
                        Row(verticalAlignment = Alignment.CenterVertically) {
                            CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                            Spacer(Modifier.width(8.dp))
                            Text("Checking what this game uses…", style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant)
                        }
                    } else {
                        MoveBringRow(
                            bringSaves && p.saves != null, p.saves != null && !busy, "Saves",
                            p.saves?.label ?: "No save folders found for this game",
                        ) { bringSaves = it }
                        p.gameFolder?.let { gf ->
                            val size = android.text.format.Formatter.formatShortFileSize(context, gf.sizeBytes)
                            MoveBringRow(
                                bringFolder && gf.problem == null, gf.problem == null && !busy,
                                "Game files (C:\\${gf.relPath.replace('/', '\\')})",
                                gf.problem ?: if (keepCopy) "$size, copied" else "$size, moved (no copying)",
                            ) { bringFolder = it }
                        }
                        if (p.extras.isEmpty()) {
                            Text(
                                "Extras: nothing this game needs is missing in \"${chosen?.name}\".",
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                        }
                        p.extras.forEach { e ->
                            MoveBringRow(
                                e.name in bringExtras, e.source != MoveGameToContainer.ExtraSource.UNAVAILABLE && !busy, e.label, e.note,
                            ) { on -> bringExtras = if (on) bringExtras + e.name else bringExtras - e.name }
                        }
                    }
                }
                Text(
                    "The game's settings, icon and cover art always come along.",
                    style = MaterialTheme.typography.bodySmall,
                    color = OnSurfaceVariant,
                )
                problem?.let { Text(it, style = MaterialTheme.typography.bodySmall, color = MaterialTheme.colorScheme.error) }
                stage?.let { s ->
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        CircularProgressIndicator(modifier = Modifier.size(18.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(8.dp))
                        Text(s, color = OnSurface)
                    }
                }
            }
        },
        confirmButton = {
            val c = chosen
            val p = plan
            if (c != null) TextButton(
                enabled = !busy && !checking && p != null && problem == null,
                onClick = {
                    val copy = keepCopy
                    val opts = options
                    stage = if (copy) "Copying…" else "Moving…"
                    scope.launch {
                        val r = withContext(Dispatchers.IO) {
                            MoveGameToContainer.run(context, target, c, copy, opts, p) { s -> stage = s }
                        }
                        stage = null
                        when (r) {
                            is MoveGameToContainer.Result.Done -> {
                                Toast.makeText(context, MoveGameToContainer.message(r, target.name, c.name, copy), Toast.LENGTH_LONG).show()
                                if (r.emuConflicts.isNotEmpty()) onEmuConflicts(r.emuConflicts)
                                onFinished()
                            }
                            is MoveGameToContainer.Result.Refused -> { problem = r.reason }
                        }
                    }
                },
            ) { Text(if (keepCopy) "Copy" else "Move") }
        },
        dismissButton = { TextButton(enabled = !busy, onClick = onFinished) { Text("Cancel") } },
    )
}

/** One tick box of the move dialog, with a line under it saying what it means. */
@Composable
private fun MoveBringRow(checked: Boolean, enabled: Boolean, title: String, subtitle: String?, onChange: (Boolean) -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().clickable(enabled = enabled) { onChange(!checked) },
    ) {
        Checkbox(checked = checked, onCheckedChange = onChange, enabled = enabled)
        Column(modifier = Modifier.weight(1f)) {
            Text(title, color = if (enabled) OnSurface else OnSurfaceVariant)
            subtitle?.let { Text(it, style = MaterialTheme.typography.bodySmall, color = OnSurfaceVariant) }
        }
    }
}

private enum class CopyToCPhase { CONFIRM, OVERWRITE, COPYING, DELETE_ORIGINAL }

/**
 * Shared coordinator for "Copy to Drive C…". Fed a [target] shortcut by either entry point (the ⋮
 * menu item or the editor's Storage-row button); [onFinished] clears that target and refreshes the
 * list. Owns the whole flow and all its dialogs:
 *   1. Locate the exe on disk. Already on C: (or unmappable) → toast + finish, no dialogs.
 *   2. Confirm-source: propose the plausible game root, show its size, let the user Change folder…
 *      Validates the chosen folder is an ancestor of the exe so the repoint is correct.
 *   3. Free-space check against the data partition (drive_c lives under filesDir).
 *   4. Background copy (cancelable progress) into drive_c/Games/<name>, with an overwrite prompt.
 *   5. Repoint the shortcut to C:\Games\<name>\… — ONLY after a fully successful copy.
 *   6. Offer to delete the original folder (Move) vs keep it (Copy).
 * On cancel or any failure the partial destination is deleted and the shortcut is left untouched.
 */
@Composable
private fun CopyToDriveCCoordinator(
    target: Shortcut?,
    onFinished: () -> Unit,
) {
    if (target == null) return
    val context = LocalContext.current
    val scope = rememberCoroutineScope()

    // Parsed once per opened game. exeAndroid == null => the drive letter isn't mapped, so the
    // files can't be located; onDriveC => it's already where we'd copy it to.
    val info = remember(target) { CopyGameToDriveC.parse(target) }
    val actionable = info.exeAndroid != null && !info.onDriveC

    // Step 1 short-circuits — fire a toast and bail before any dialog shows.
    LaunchedEffect(target) {
        if (info.onDriveC) {
            Toast.makeText(context, "\"${target.name}\" already runs from Drive C.", Toast.LENGTH_SHORT).show()
            onFinished()
        } else if (info.exeAndroid == null) {
            Toast.makeText(context, "Couldn't locate this game's files on disk.", Toast.LENGTH_LONG).show()
            onFinished()
        }
    }
    if (!actionable) return
    val exeAndroid = info.exeAndroid!!

    var phase by remember(target) { mutableStateOf(CopyToCPhase.CONFIRM) }
    // Chosen/confirmed source root — defaults to the plausible game root, user can Change folder….
    var sourceRoot by remember(target) { mutableStateOf(CopyGameToDriveC.defaultSourceRoot(exeAndroid)) }
    var sourceSize by remember(target) { mutableStateOf<Long?>(null) } // null = still computing
    var validationError by remember(target) { mutableStateOf<String?>(null) }
    // Copy progress + cooperative cancel handle (read by copyTree on the IO thread).
    val cancelFlag = remember(target) { java.util.concurrent.atomic.AtomicBoolean(false) }
    var progress by remember(target) { mutableStateOf<CopyGameToDriveC.Progress?>(null) }

    fun fmt(bytes: Long) = android.text.format.Formatter.formatShortFileSize(context, bytes)

    // Size the source folder (background) and re-validate ancestry whenever the root changes.
    LaunchedEffect(sourceRoot) {
        validationError = if (!CopyGameToDriveC.isAncestor(sourceRoot, exeAndroid)) {
            "That folder doesn't contain this game's .exe. Pick the folder the game runs from."
        } else null
        sourceSize = null
        val size = withContext(Dispatchers.IO) { CopyGameToDriveC.folderSize(sourceRoot) }
        sourceSize = size
    }

    // Folder picker (real absolute path via buildDirIntent) so the user can navigate to the true root.
    val folderPicker = rememberLauncherForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode == Activity.RESULT_OK) {
            InAppFilePicker.pickedPath(result.data)?.let { sourceRoot = File(it) }
        }
    }

    // Kick the background copy of [sourceRoot] into [dest]; [cleanFirst] wipes an existing dest
    // (overwrite). Drives phase COPYING → DELETE_ORIGINAL on success, or finishes on cancel/failure.
    fun startCopy(dest: File, cleanFirst: Boolean) {
        cancelFlag.set(false)
        val total = sourceSize ?: 0L
        val src = sourceRoot
        progress = CopyGameToDriveC.Progress(0, total, "")
        phase = CopyToCPhase.COPYING
        scope.launch {
            val outcome = withContext(Dispatchers.IO) {
                runCatching {
                    if (cleanFirst) dest.deleteRecursively()
                    CopyGameToDriveC.copyTree(src, dest, total, { cancelFlag.get() }) { p -> progress = p }
                    CopyGameToDriveC.repoint(target, src, dest)
                        ?: throw java.io.IOException("Couldn't repoint the shortcut to the copied files.")
                }
            }
            outcome.fold(
                onSuccess = { phase = CopyToCPhase.DELETE_ORIGINAL },
                onFailure = { e ->
                    if (e is CopyGameToDriveC.CancelledException) {
                        Toast.makeText(context, "Copy cancelled — nothing was changed.", Toast.LENGTH_SHORT).show()
                    } else {
                        android.util.Log.e("CopyToDriveC", "copy/repoint failed for ${target.name}", e)
                        Toast.makeText(
                            context,
                            "Copy failed: ${e.message ?: "unknown error"}. Nothing was changed.",
                            Toast.LENGTH_LONG,
                        ).show()
                    }
                    onFinished()
                },
            )
        }
    }

    // Validate ancestry + free space, resolve a destination collision, then start.
    fun confirmAndCopy() {
        if (!CopyGameToDriveC.isAncestor(sourceRoot, exeAndroid)) {
            validationError = "That folder doesn't contain this game's .exe. Pick the folder the game runs from."
            return
        }
        val size = sourceSize ?: return // still sizing — Copy is disabled, but guard anyway
        if (!CopyGameToDriveC.hasRoomFor(context, size)) {
            validationError = "Not enough space on Drive C. Needs ${fmt(size)} plus headroom, but only " +
                "${fmt(CopyGameToDriveC.freeBytes(context))} is free."
            return
        }
        val dest = CopyGameToDriveC.destRootFor(target.container, sourceRoot.name)
        if (dest.exists()) phase = CopyToCPhase.OVERWRITE else startCopy(dest, cleanFirst = false)
    }

    when (phase) {
        CopyToCPhase.CONFIRM -> OutlinedAlertDialog(
            onDismissRequest = onFinished,
            title = { Text("Copy \"${target.name}\" to Drive C") },
            text = {
                Column(
                    modifier = Modifier.heightIn(max = 460.dp).verticalScroll(rememberScrollState()),
                    verticalArrangement = Arrangement.spacedBy(8.dp),
                ) {
                    Text(
                        "Copies the game onto this container's C: drive (native app storage) and points " +
                            "the shortcut there. Fixes games that stall streaming from shared storage.",
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    Text("Folder to copy", style = MaterialTheme.typography.labelMedium, color = OnSurface)
                    Text(
                        sourceRoot.absolutePath,
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    Text(
                        text = when {
                            validationError != null -> "Size —"
                            sourceSize == null -> "Calculating size…"
                            else -> "Size: ${fmt(sourceSize!!)}"
                        },
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    Text(
                        "Pick the folder that holds everything the game needs, not just the .exe.",
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    validationError?.let {
                        Text(it, style = MaterialTheme.typography.bodySmall, color = DangerRed)
                    }
                    OutlinedButton(onClick = {
                        val driveC = File(target.container.rootDir, ".wine/drive_c").takeIf { it.isDirectory }
                        folderPicker.launch(
                            InAppFilePicker.buildDirIntent(
                                context, "Select the game's folder", initialDir = sourceRoot.absolutePath,
                                driveCPath = driveC?.absolutePath,
                            )
                        )
                    }) {
                        Icon(Icons.Filled.Folder, contentDescription = null, modifier = Modifier.size(18.dp))
                        Spacer(Modifier.width(6.dp))
                        Text("Change folder…")
                    }
                }
            },
            confirmButton = {
                TextButton(
                    onClick = { confirmAndCopy() },
                    enabled = validationError == null && sourceSize != null,
                ) { Text("Copy") }
            },
            dismissButton = { TextButton(onClick = onFinished) { Text("Cancel") } },
        )

        CopyToCPhase.OVERWRITE -> OutlinedAlertDialog(
            onDismissRequest = onFinished,
            title = { Text("Already on Drive C") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text(
                        "A folder named \"${sourceRoot.name}\" already exists under C:\\${CopyGameToDriveC.GAMES_SUBDIR}. " +
                            "Overwrite it, or keep both by copying to a new folder?",
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    OutlinedButton(onClick = {
                        val dest = CopyGameToDriveC.autoRenamedDest(
                            CopyGameToDriveC.destRootFor(target.container, sourceRoot.name)
                        )
                        startCopy(dest, cleanFirst = false)
                    }) { Text("Keep both (new folder)") }
                }
            },
            confirmButton = {
                TextButton(onClick = {
                    startCopy(CopyGameToDriveC.destRootFor(target.container, sourceRoot.name), cleanFirst = true)
                }) { Text("Overwrite") }
            },
            dismissButton = { TextButton(onClick = onFinished) { Text("Cancel") } },
        )

        CopyToCPhase.COPYING -> {
            val p = progress
            val total = p?.totalBytes ?: 0L
            val done = p?.copiedBytes ?: 0L
            OutlinedAlertDialog(
                onDismissRequest = {}, // no accidental dismiss mid-copy; use Cancel
                title = { Text("Copying to Drive C…") },
                text = {
                    Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                        if (total > 0L) {
                            LinearProgressIndicator(
                                progress = (done.toFloat() / total.toFloat()).coerceIn(0f, 1f),
                                modifier = Modifier.fillMaxWidth(),
                            )
                            Text(
                                "${fmt(done)} / ${fmt(total)}",
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                            )
                        } else {
                            LinearProgressIndicator(modifier = Modifier.fillMaxWidth())
                        }
                        p?.currentFile?.takeIf { it.isNotEmpty() }?.let {
                            Text(
                                it,
                                style = MaterialTheme.typography.bodySmall,
                                color = OnSurfaceVariant,
                                maxLines = 1,
                                overflow = TextOverflow.Ellipsis,
                            )
                        }
                    }
                },
                confirmButton = {
                    TextButton(onClick = { cancelFlag.set(true) }) { Text("Cancel") }
                },
            )
        }

        CopyToCPhase.DELETE_ORIGINAL -> OutlinedAlertDialog(
            onDismissRequest = {
                Toast.makeText(context, "\"${target.name}\" now runs from Drive C.", Toast.LENGTH_SHORT).show()
                onFinished()
            },
            title = { Text("Copied to Drive C") },
            text = {
                Text(
                    "\"${target.name}\" now runs from Drive C. Delete the original folder to free " +
                        "${sourceSize?.let { fmt(it) } ?: "space"}, or keep it as a backup?",
                    style = MaterialTheme.typography.bodySmall,
                    color = OnSurfaceVariant,
                )
            },
            confirmButton = {
                TextButton(onClick = {
                    val src = sourceRoot
                    scope.launch {
                        withContext(Dispatchers.IO) { runCatching { src.deleteRecursively() } }
                        Toast.makeText(context, "Moved to Drive C — original deleted.", Toast.LENGTH_SHORT).show()
                        onFinished()
                    }
                }) { Text("Delete original", color = DangerRed) }
            },
            dismissButton = {
                TextButton(onClick = {
                    Toast.makeText(context, "Copied to Drive C — original kept.", Toast.LENGTH_SHORT).show()
                    onFinished()
                }) { Text("Keep original") }
            },
        )
    }
}

/**
 * "Change executable" coordinator. Given a [target] shortcut, opens the in-app file picker at the
 * current exe's folder (filtered to .exe/.lnk/.desktop, with the container's Drive-C rail available),
 * then repoints the shortcut at the picked file through the shared [CopyGameToDriveC.setShortcutExe]
 * — asking first whether to keep or clear the existing launch arguments. [onFinished] clears the
 * target and refreshes the list (Shortcut.path is final — same reload pattern as copy-to-C). The
 * shortcut is touched ONLY on a valid, mappable pick; anything else warns and aborts unchanged.
 */
@Composable
private fun ChangeExecutableCoordinator(
    target: Shortcut?,
    onFinished: () -> Unit,
) {
    if (target == null) return
    val context = LocalContext.current

    val info = remember(target) { CopyGameToDriveC.parse(target) }
    // A picked exe awaiting the keep/clear-args choice (null until then).
    var pendingExe by remember(target) { mutableStateOf<File?>(null) }

    // Extensions accepted as a launch target (matches the InAppFilePicker.SHORTCUT filter).
    fun isSupported(name: String) =
        name.substringAfterLast('.', "").lowercase() in setOf("exe", "lnk", "desktop")

    // Write the new exe via the shared helper, toast the outcome, and finish. argsSuffix "" clears
    // the launch args; a leading-space suffix keeps them.
    fun applyExe(exe: File, argsSuffix: String) {
        val win = CopyGameToDriveC.setShortcutExe(target, exe, argsSuffix)
        if (win == null) {
            Toast.makeText(
                context,
                "That file isn't on a drive this container can reach. Keep the game on storage the " +
                    "container maps (internal/SD, or its C: drive).",
                Toast.LENGTH_LONG,
            ).show()
        } else {
            Toast.makeText(context, "\"${target.name}\" now launches $win", Toast.LENGTH_LONG).show()
        }
        onFinished()
    }

    val picker = rememberLauncherForActivityResult(
        ActivityResultContracts.StartActivityForResult()
    ) { result ->
        if (result.resultCode != Activity.RESULT_OK) {
            onFinished(); return@rememberLauncherForActivityResult
        }
        val file = InAppFilePicker.pickedPath(result.data)?.let { File(it) }
        if (file == null || !file.isFile || !isSupported(file.name)) {
            Toast.makeText(context, "Pick a .exe, .lnk, or .desktop file.", Toast.LENGTH_LONG).show()
            onFinished(); return@rememberLauncherForActivityResult
        }
        // Ask about launch args only when there are some to keep; otherwise apply straight away.
        if (info.argsSuffix.isBlank()) applyExe(file, "") else pendingExe = file
    }

    // Launch the picker once when this target opens, seeded at the current exe's folder.
    LaunchedEffect(target) {
        val driveC = File(target.container.rootDir, ".wine/drive_c").takeIf { it.isDirectory }
        picker.launch(
            InAppFilePicker.buildIntent(
                context,
                InAppFilePicker.SHORTCUT,
                "Select the game's .exe",
                initialDir = info.exeAndroid?.parentFile?.absolutePath,
                driveCPath = driveC?.absolutePath,
            )
        )
    }

    // Keep-or-clear the launch arguments (default keep). Mirrors the backup-format chooser idiom.
    pendingExe?.let { exe ->
        OutlinedAlertDialog(
            onDismissRequest = onFinished,
            title = { Text("Launch arguments") },
            text = {
                Column(verticalArrangement = Arrangement.spacedBy(4.dp)) {
                    Text(
                        "This shortcut launches with arguments:",
                        style = MaterialTheme.typography.bodySmall,
                        color = OnSurfaceVariant,
                    )
                    Text(
                        info.argsSuffix.trim(),
                        style = MaterialTheme.typography.bodySmall,
                        color = MaterialTheme.colorScheme.primary,
                    )
                    Column(
                        modifier = Modifier.fillMaxWidth()
                            .clickable { applyExe(exe, info.argsSuffix) }
                            .padding(vertical = 8.dp),
                    ) {
                        Text("Keep arguments", color = MaterialTheme.colorScheme.primary)
                        Text(
                            "Launch the new .exe with the same arguments",
                            color = OnSurfaceVariant,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    Column(
                        modifier = Modifier.fillMaxWidth()
                            .clickable { applyExe(exe, "") }
                            .padding(vertical = 8.dp),
                    ) {
                        Text("Clear arguments", color = MaterialTheme.colorScheme.primary)
                        Text(
                            "Launch the new .exe with no arguments",
                            color = OnSurfaceVariant,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                }
            },
            confirmButton = {},
            dismissButton = { TextButton(onClick = onFinished) { Text("Cancel") } },
        )
    }
}

/**
 * Marks a Steam title that runs through EA Desktop (shortcut tag `eaSupport=1`, see [EaSupport]) —
 * it launches via SteamLite and needs the one-time EA setup. EA-brand red pill, sized like the others.
 */
@Composable
private fun EaBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFFC8102E))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            "EA",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

@Composable
internal fun ShortcutBadgeOverlay(
    showSteam: Boolean = false,
    showEpic: Boolean,
    showEos: Boolean,
    showGog: Boolean,
    showAmazon: Boolean = false,
    showXbox: Boolean = false,
    showCustom: Boolean = false,
    showEa: Boolean = false,
    showLinux: Boolean = false,
    showAndroid: Boolean = false,
    showWindowsSteam: Boolean = false,
    modifier: Modifier = Modifier,
) {
    // An Android game is only ever that: its package name can look like a store path to the
    // path-based rules above it, so it gets its own pill and nothing else.
    if (showAndroid) {
        Row(modifier = modifier) { AndroidBadge() }
        return
    }
    // Valve's Windows Steam client ("Add games" → Add Windows Steam client x64): its own pill only.
    if (showWindowsSteam) {
        Row(modifier = modifier) { WindowsSteamBadge() }
        return
    }
    if (!showSteam && !showEpic && !showEos && !showGog && !showAmazon && !showXbox && !showCustom && !showEa
        && !showLinux) return
    Row(modifier = modifier, horizontalArrangement = Arrangement.spacedBy(4.dp)) {
        if (showSteam) SteamBadge()
        if (showEa) EaBadge()
        if (showEpic) EpicBadge()
        if (showEos) EosBadge()
        if (showGog) GogBadge()
        if (showAmazon) AmazonBadge()
        if (showXbox) XboxBadge()
        if (showCustom) CustomBadge()
        if (showLinux) LinuxBadge()
    }
}

/**
 * Reads the cached {@code eos} identification extra for a shortcut and, if it has never
 * been computed, kicks a bounded background filesystem scan (off the render path) that
 * caches the result on the shortcut. Returns the current badge state, which flips to
 * true once a scan finds EOS markers. Source-agnostic: works for any store origin.
 */
@Composable
internal fun rememberEosBadge(shortcut: Shortcut): Boolean {
    var eos by remember(shortcut.path) { mutableStateOf(shortcut.getExtra("eos") == "1") }
    LaunchedEffect(shortcut.path) {
        if (!shortcut.hasExtra("eos")) {
            com.winlator.star.store.EpicEosDetector.scanShortcutIfNeeded(shortcut) {
                eos = shortcut.getExtra("eos") == "1"
            }
        }
    }
    return eos
}

@Composable
internal fun SdCardBadge(modifier: Modifier = Modifier) {
    Row(
        modifier = modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color.Black.copy(alpha = 0.55f))
            .padding(horizontal = 5.dp, vertical = 2.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Icon(
            Icons.Default.SdCard,
            contentDescription = "On SD card",
            tint = MaterialTheme.colorScheme.primary,
            modifier = Modifier.size(11.dp),
        )
        Spacer(Modifier.width(3.dp))
        Text(
            "SD",
            color = Color.White,
            style = MaterialTheme.typography.labelSmall,
        )
    }
}

/**
 * A selectable option card, styled to match the File Manager's rows and the game cards behind the
 * dialog — outlined rounded rectangle, optional leading icon, title over a dimmer subtitle — so the
 * import menus read as part of the same surface rather than as bare dialog text.
 */
@Composable
internal fun MenuOptionCard(
    title: String,
    subtitle: String? = null,
    icon: ImageVector? = null,
    onClick: () -> Unit,
) {
    Card(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 3.dp)
            .clickable(onClick = onClick),
        shape = RoundedCornerShape(if (com.winlator.star.ui.theme.AppThemeState.simpleLook) 4.dp else 10.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
    ) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.padding(horizontal = 12.dp, vertical = 10.dp),
        ) {
            if (icon != null) {
                Icon(
                    icon,
                    contentDescription = null,
                    tint = MaterialTheme.colorScheme.primary,
                    modifier = Modifier.size(22.dp),
                )
                Spacer(Modifier.width(12.dp))
            }
            Column(modifier = Modifier.weight(1f)) {
                Text(title, color = OnSurface, style = MaterialTheme.typography.bodyLarge)
                if (subtitle != null) {
                    Text(subtitle, color = OnSurfaceVariant, style = MaterialTheme.typography.bodySmall)
                }
            }
        }
    }
}

/**
 * One row of the bulk-import confirm list: cover art, resolved title, and the folder it came from.
 *
 * Games already in the container are shown dimmed and can't be ticked, so re-scanning the same
 * library after adding a few titles reads as "these are already here" rather than silently
 * duplicating them. Uncertain picks are badged instead of hidden — the scanner still chose its best
 * candidate, but the user gets told which ones are worth a second look before committing.
 */
@Composable
internal fun ScannedGameRow(
    candidate: GameFolderScanner.Candidate,
    checked: Boolean,
    enabled: Boolean,
    onToggle: () -> Unit,
    onChangeExe: () -> Unit,
    footer: @Composable () -> Unit = {},
) {
    val alpha = if (candidate.alreadyAdded) 0.45f else 1f
    Card(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 3.dp)
            .clickable(enabled = enabled, onClick = onToggle),
        shape = RoundedCornerShape(10.dp),
        colors = CardDefaults.cardColors(containerColor = MaterialTheme.colorScheme.surfaceContainer),
        border = BorderStroke(1.dp, MaterialTheme.colorScheme.outline),
    ) {
    Row(
        modifier = Modifier
            .fillMaxWidth()
            .padding(horizontal = 10.dp, vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Checkbox(checked = checked, onCheckedChange = { onToggle() }, enabled = enabled)
        Spacer(Modifier.width(8.dp))
        SubcomposeAsyncImage(
            model = ImageRequest.Builder(LocalContext.current)
                .data(candidate.coverUrl)
                .memoryCachePolicy(CachePolicy.ENABLED)
                .crossfade(true)
                .build(),
            contentDescription = null,
            contentScale = ContentScale.Crop,
            modifier = Modifier
                .size(width = 40.dp, height = 56.dp)
                .clip(RoundedCornerShape(4.dp))
                .alpha(alpha),
            loading = {
                Box(
                    modifier = Modifier.fillMaxSize().background(SurfaceVariant),
                    contentAlignment = Alignment.Center,
                ) { CircularProgressIndicator(modifier = Modifier.size(14.dp), strokeWidth = 1.5.dp) }
            },
            error = {
                Box(
                    modifier = Modifier.fillMaxSize().background(SurfaceVariant),
                    contentAlignment = Alignment.Center,
                ) {
                    Text(
                        candidate.name.take(1).uppercase(),
                        color = OnSurfaceVariant,
                        style = MaterialTheme.typography.titleMedium,
                    )
                }
            },
        )
        Spacer(Modifier.width(10.dp))
        Column(modifier = Modifier.weight(1f).alpha(alpha)) {
            Text(
                candidate.name,
                color = OnSurface,
                maxLines = 2,
                overflow = TextOverflow.Ellipsis,
                style = MaterialTheme.typography.bodyMedium,
            )
            Text(
                candidate.folder.name,
                color = OnSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
                style = MaterialTheme.typography.bodySmall,
            )
            when {
                candidate.alreadyAdded -> Text(
                    "Already added",
                    color = OnSurfaceVariant,
                    style = MaterialTheme.typography.labelSmall,
                )
                // Flagged rows name the exe, because that is what the user is being asked to judge.
                // Capped at two lines: a long name like AIO-Graphics-Test-64bit.exe otherwise wraps
                // to three and makes the cards uneven.
                candidate.uncertain -> Text(
                    "Check this one — ${candidate.exe.name}",
                    color = MaterialTheme.colorScheme.tertiary,
                    maxLines = 2,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelSmall,
                )
                else -> Text(
                    candidate.exe.name,
                    color = OnSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.labelSmall,
                )
            }
        }
        // Available on EVERY row, not just flagged ones — a confident pick can still be the wrong
        // one, and the user is the only one who actually knows.
        if (!candidate.alreadyAdded) {
            TextButton(onClick = onChangeExe, enabled = enabled) { Text("Change") }
        }
    }
    footer()
    }
}

/**
 * A picked image (a file, or an online image the art picker offered), scaled down to at most
 * [ImageUtils.COVER_ART_MAX] px on its long side (a phone photo would otherwise be tens of MB in memory and
 * on disk); null when it cannot be read. Blocking - call off the main thread.
 */
private fun loadPickedArt(path: String): Bitmap? = if (path.startsWith("http")) downloadBitmapOrNull(path) else try {
    ImageUtils.decodeCoverArt(path)
} catch (_: Exception) {
    null
}

/** The classic editor's "Use the app's Xbox runtime" row (its own function: the editor's body is at the JVM method size limit). */
@Composable
private fun XboxRuntimeRow(checked: Boolean, onChange: (Boolean) -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text("Use the app's Xbox runtime", fontSize = 14.sp)
            Text(
                "This game ships Microsoft's own Xbox runtime, which needs Windows' Gaming Services. " +
                        "Turn off only to try the game's own.",
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant
            )
        }
        Spacer(Modifier.width(8.dp))
        Switch(checked = checked, onCheckedChange = onChange)
    }
}

/** The classic editor's Storage row (its own function: the editor's body is at the JVM method size limit). */
@Composable
private fun StorageRow(shortcut: Shortcut, onMoveToDriveC: (() -> Unit)?) {
    val storageLabel = remember(shortcut) { CopyGameToDriveC.storageLabel(shortcut) }
    val alreadyOnC = remember(shortcut) { CopyGameToDriveC.parse(shortcut).onDriveC }
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text("Storage", fontSize = 14.sp)
            Text(
                storageLabel,
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
            )
        }
        if (onMoveToDriveC != null && !alreadyOnC) {
            Spacer(Modifier.width(8.dp))
            OutlinedButton(onClick = onMoveToDriveC) {
                Icon(
                    Icons.Filled.DriveFileMove,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text("Move to Drive C")
            }
        }
    }
}

/** The classic editor's Container row (its own function: the editor's body is at the JVM method size limit). */
@Composable
private fun ContainerRow(dp: SettingsDpad, containerName: String, onChange: () -> Unit) {
    Row(
        verticalAlignment = Alignment.CenterVertically,
        modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
    ) {
        Column(modifier = Modifier.weight(1f)) {
            Text(stringResource(R.string.container), fontSize = 14.sp)
            Text(
                containerName,
                fontSize = 11.sp,
                color = MaterialTheme.colorScheme.onSurfaceVariant,
                maxLines = 1,
                overflow = TextOverflow.Ellipsis,
            )
        }
        Spacer(Modifier.width(8.dp))
        DpButton(dp, "container", onActivate = onChange) {
            OutlinedButton(onClick = onChange) {
                Icon(
                    Icons.Filled.Widgets,
                    contentDescription = null,
                    modifier = Modifier.size(18.dp),
                )
                Spacer(Modifier.width(6.dp))
                Text("Change…")
            }
        }
    }
}

/**
 * The classic editor's store rows: Epic (EOS sign-in, ownership token, offline, overlay) and Xbox (the app's runtime).
 * Its own function: the editor's body is at the JVM method size limit.
 */
@Composable
private fun StoreOptionRows(
    isEpicShortcut: Boolean,
    epicEosEnabled: Boolean, onEpicEos: (Boolean) -> Unit,
    epicOvtForce: Boolean, onEpicOvtForce: (Boolean) -> Unit,
    epicOffline: Boolean, onEpicOffline: (Boolean) -> Unit,
    epicOverlayEnabled: Boolean, onEpicOverlay: (Boolean) -> Unit,
    xboxShipsRuntime: Boolean, xboxNexusRuntime: Boolean, onXboxNexusRuntime: (Boolean) -> Unit,
    steamBigPicture: Boolean?, onSteamBigPicture: (Boolean) -> Unit,
) {
    // Windows Steam client: start in Big Picture (-gamepadui).
    if (steamBigPicture != null) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text("Start in Big Picture", fontSize = 14.sp)
                Text(
                    "Opens Steam in Big Picture mode",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.width(8.dp))
            Switch(checked = steamBigPicture, onCheckedChange = onSteamBigPicture)
        }
    }
    // Epic Online Services (EOS) auth toggle — only for Epic-origin shortcuts.
    // When ON, the launcher injects real-Epic auth args (-EpicPortal + a fresh
    // exchange code) so EOS-requiring titles authenticate against the user's
    // logged-in Epic account. Harmless for non-EOS Epic games.
    if (isEpicShortcut) {
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text("Epic Online Services (EOS) auth", fontSize = 14.sp)
                Text(
                    "Sign EOS games in with your Epic account",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.width(8.dp))
            Switch(checked = epicEosEnabled, onCheckedChange = onEpicEos)
        }
        // Force the ownership-token (-epicovt) path for Denuvo EOS games
        // the auto-detector misses (obfuscated exes). Default OFF.
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text("Force Denuvo ownership token", fontSize = 14.sp)
                Text(
                    "Force the ownership token for Denuvo games we don't auto-detect",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.width(8.dp))
            // Sub-option of EOS auth: only meaningful when EOS auth is on.
            Switch(checked = epicOvtForce, onCheckedChange = onEpicOvtForce,
                   enabled = epicEosEnabled)
        }
        // Launch offline: skip the online EOS auth exchange (drops the -AUTH_* args)
        // but keep the game's Epic identity/portal args. Default OFF.
        Row(
            verticalAlignment = Alignment.CenterVertically,
            modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
        ) {
            Column(modifier = Modifier.weight(1f)) {
                Text("Launch offline", fontSize = 14.sp)
                Text(
                    "Skip Epic sign-in for this game (no online features)",
                    fontSize = 11.sp,
                    color = MaterialTheme.colorScheme.onSurfaceVariant
                )
            }
            Spacer(Modifier.width(8.dp))
            // Sub-option of EOS auth: offline has nothing to skip when EOS auth is off.
            Switch(checked = epicOffline, onCheckedChange = onEpicOffline,
                   enabled = epicEosEnabled)
        }
        // Epic Friends Overlay (Phase 3): provision Epic's real EOS overlay into the
        // prefix; the game's own EOS SDK renders it on Shift+F3. Default OFF.
        // Dark-launched: hidden behind FeatureFlags.EPIC_OVERLAY_ENABLED so no shortcut
        // can be set to epicOverlay=1 through the UI until the DXVK wrapper lands.
        if (com.winlator.star.FeatureFlags.EPIC_OVERLAY_ENABLED) {
            Row(
                verticalAlignment = Alignment.CenterVertically,
                modifier = Modifier.fillMaxWidth().padding(vertical = 2.dp)
            ) {
                Column(modifier = Modifier.weight(1f)) {
                    Text("Epic Friends Overlay", fontSize = 14.sp)
                    Text(
                        "Experimental — in-game Epic overlay on Shift+F3 (a draggable pill " +
                                "can summon it too). Needs the container to allow full services.",
                        fontSize = 11.sp,
                        color = MaterialTheme.colorScheme.onSurfaceVariant
                    )
                }
                Spacer(Modifier.width(8.dp))
                Switch(checked = epicOverlayEnabled, onCheckedChange = onEpicOverlay)
            }
        }
    }

    if (xboxShipsRuntime) XboxRuntimeRow(xboxNexusRuntime, onXboxNexusRuntime)
}
