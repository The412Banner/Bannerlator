@file:OptIn(androidx.compose.material3.ExperimentalMaterial3Api::class)

package com.winlator.star.ui.screens

import android.app.Activity
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.graphics.Bitmap
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.BorderStroke
import com.winlator.star.ui.deck.XmbTapToEdit
import com.winlator.star.ui.deck.xmbDoneActions
import androidx.compose.foundation.Image
import androidx.compose.foundation.background
import androidx.compose.foundation.border
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.shape.RoundedCornerShape
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.ChevronRight
import androidx.compose.material3.Card
import androidx.compose.material3.CardDefaults
import androidx.compose.material3.Checkbox
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.FilterChip
import androidx.compose.material3.Icon
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.produceState
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.draw.alpha
import androidx.compose.ui.draw.clip
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.asImageBitmap
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.platform.LocalDensity
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.DialogProperties
import com.winlator.star.androidgames.AndroidGames
import com.winlator.star.ui.deck.rememberXmbHome
import com.winlator.star.ui.simple.LabAndroidGamePickerDialog
import com.winlator.star.ui.simple.labCount
import com.winlator.star.ui.theme.OnSurface
import com.winlator.star.ui.theme.OnSurfaceVariant
import com.winlator.star.ui.theme.SurfaceVariant
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** The tabs of the Add Android game picker: the apps Android marks as games, every app, and the apps' shortcuts. */
internal enum class AndroidPickerTab { GAMES, ALL, SHORTCUTS }

/**
 * One row of the picker, whichever tab it is on: an installed app, an app that has shortcuts (tapping it
 * opens its shortcut list), one shortcut, or a "create shortcut" screen of an app. The three looks draw
 * these; [AndroidGamePickerDialog] decides what a tap does.
 */
internal sealed interface PickerItem {
    val key: String

    data class App(val app: AndroidGames.InstalledApp) : PickerItem {
        override val key: String get() = "app|${app.packageName}"
    }

    data class ShortcutApp(val app: AndroidGames.ShortcutApp) : PickerItem {
        override val key: String get() = "shortcutApp|${app.packageName}"
    }

    data class Pick(val pick: AndroidGames.ShortcutPick) : PickerItem {
        override val key: String get() = "pick|${pick.key}"
    }

    /** [ownLabel] is the screen's own label, set only when its app has several create screens (else null). */
    data class Create(val component: ComponentName, val ownLabel: String?) : PickerItem {
        override val key: String get() = "create|${component.flattenToString()}"
    }
}

/** The name an item's row shows (the app's or the shortcut's label). */
internal fun PickerItem.displayName(): String = when (this) {
    is PickerItem.App -> app.label
    is PickerItem.ShortcutApp -> app.label
    is PickerItem.Pick -> pick.label
    is PickerItem.Create -> ownLabel ?: "Create a shortcut…"
}

/** The app's icon for an item's row, rasterised to [px] (a shortcut's own picture when it has one). Blocking. */
internal fun PickerItem.loadIcon(context: Context, px: Int): Bitmap? = when (this) {
    is PickerItem.App -> AndroidGames.iconBitmap(context, app.packageName, px)
    is PickerItem.ShortcutApp -> AndroidGames.iconBitmap(context, app.packageName, px)
    is PickerItem.Pick -> AndroidGames.shortcutIconBitmap(context, pick, px) ?: AndroidGames.iconBitmap(context, pick.packageName, px)
    is PickerItem.Create -> AndroidGames.iconBitmap(context, component.packageName, px)
}

/**
 * "+" → Add games → Add Android game: pick apps installed on this phone to list in the Games tab, or
 * one of an app's shortcuts to list as its own game (the Shortcuts tab). Same shape as the games-folder
 * confirm screen (a wide dialog with a checked list, Add N / Cancel), plus a search field and the tabs.
 * Nothing is written until Add; [adding] greys the dialog while the caller writes the entries.
 *
 * [alreadyAdded] holds the packages added as whole apps, [alreadyAddedShortcuts] the shortcut keys
 * ([AndroidGames.ShortcutPick.key]) already added. [onAdd] gets the chosen apps and shortcuts.
 */
@Composable
internal fun AndroidGamePickerDialog(
    alreadyAdded: Set<String>,
    alreadyAddedShortcuts: Set<String>,
    adding: Boolean,
    onDismiss: () -> Unit,
    onAdd: (List<AndroidGames.InstalledApp>, List<AndroidGames.ShortcutPick>) -> Unit,
) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var apps by remember { mutableStateOf<List<AndroidGames.InstalledApp>?>(null) }
    var shortcutApps by remember { mutableStateOf<List<AndroidGames.ShortcutApp>?>(null) }
    LaunchedEffect(Unit) {
        apps = withContext(Dispatchers.IO) { AndroidGames.listInstalledApps(context.applicationContext) }
    }
    var tab by remember { mutableStateOf(AndroidPickerTab.GAMES) }
    // Reading every game app's shortcut XML takes a moment, so it waits for the first visit to the tab.
    LaunchedEffect(tab) {
        if (tab == AndroidPickerTab.SHORTCUTS && shortcutApps == null) {
            shortcutApps = withContext(Dispatchers.IO) { AndroidGames.listShortcutApps(context.applicationContext) }
        }
    }
    var query by remember { mutableStateOf("") }
    var selected by remember { mutableStateOf<Set<String>>(emptySet()) }
    var picks by remember { mutableStateOf<Map<String, AndroidGames.ShortcutPick>>(emptyMap()) }
    var created by remember { mutableStateOf<List<AndroidGames.ShortcutPick>>(emptyList()) }
    var opened by remember { mutableStateOf<AndroidGames.ShortcutApp?>(null) }
    var creatingFor by remember { mutableStateOf<String?>(null) }

    // The "create shortcut" screen of an app: its result becomes a shortcut, ticked, in the app's list.
    val createLauncher = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        val pkg = creatingFor
        creatingFor = null
        val data = result.data
        if (pkg == null || result.resultCode != Activity.RESULT_OK || data == null) return@rememberLauncherForActivityResult
        scope.launch {
            val pick = withContext(Dispatchers.IO) {
                AndroidGames.shortcutFromCreateResult(context.applicationContext, pkg, data)
            }
            if (pick == null) {
                Toast.makeText(context, "That shortcut can't be added: the app didn't give a launchable one.", Toast.LENGTH_LONG).show()
            } else {
                // A result picked again replaces the old one (latest name wins); its row stays one row, ticked.
                created = AndroidGames.latestByKey(created + pick) { it.key }
                picks = picks + (pick.key to pick)
            }
        }
    }
    fun startCreate(component: ComponentName) {
        creatingFor = component.packageName
        try {
            createLauncher.launch(Intent(Intent.ACTION_CREATE_SHORTCUT).setComponent(component))
        } catch (e: RuntimeException) {
            // ActivityNotFoundException, or SecurityException for a non-exported or permission-protected screen.
            creatingFor = null
            Toast.makeText(context, "Couldn't open that app's shortcut screen.", Toast.LENGTH_LONG).show()
        }
    }

    val all = apps.orEmpty()
    val allShortcutApps = shortcutApps.orEmpty()
    val rows: List<PickerItem> = remember(all, allShortcutApps, query, tab, opened, created) {
        val q = query.trim()
        fun hit(label: String, pkg: String) =
            q.isEmpty() || label.contains(q, ignoreCase = true) || pkg.contains(q, ignoreCase = true)
        when (tab) {
            AndroidPickerTab.GAMES -> all.filter { it.isGame && hit(it.label, it.packageName) }.map { PickerItem.App(it) }
            AndroidPickerTab.ALL -> all.filter { hit(it.label, it.packageName) }.map { PickerItem.App(it) }
            AndroidPickerTab.SHORTCUTS -> {
                val app = opened
                if (app == null) {
                    allShortcutApps.filter { hit(it.label, it.packageName) }.map { PickerItem.ShortcutApp(it) }
                } else {
                    // Every create screen of the app is a row; with several, each row shows its own label.
                    val several = app.createActivities.size > 1
                    val createRows: List<PickerItem> = app.createActivities.map { act ->
                        PickerItem.Create(act.component, act.label.takeIf { several && it.isNotEmpty() })
                    }
                    // One row per shortcut key, whatever the source: static, or a create-screen result.
                    val pickRows: List<PickerItem> = AndroidGames.latestByKey(app.shortcuts + created.filter { it.packageName == app.packageName }) { it.key }
                        .filter { hit(it.label, app.packageName) }
                        .map { PickerItem.Pick(it) }
                    createRows + pickRows
                }
            }
        }
    }
    val chosenApps = all.filter { it.packageName in selected }
    val chosenPicks = picks.values.toList()
    val chosenCount = chosenApps.size + chosenPicks.size
    val loading = if (tab == AndroidPickerTab.SHORTCUTS) shortcutApps == null else apps == null
    val app = opened
    val n = rows.count { it !is PickerItem.Create }

    fun isChecked(item: PickerItem): Boolean = when (item) {
        is PickerItem.App -> item.app.packageName in selected
        is PickerItem.Pick -> item.pick.key in picks
        else -> false
    }
    fun isAdded(item: PickerItem): Boolean = when (item) {
        is PickerItem.App -> item.app.packageName in alreadyAdded
        is PickerItem.Pick -> item.pick.key in alreadyAddedShortcuts
        else -> false
    }
    fun onItemClick(item: PickerItem) {
        when (item) {
            is PickerItem.App -> if (!isAdded(item)) {
                val pkg = item.app.packageName
                selected = if (pkg in selected) selected - pkg else selected + pkg
            }
            is PickerItem.ShortcutApp -> {
                opened = item.app
                query = ""
            }
            is PickerItem.Pick -> if (!isAdded(item)) {
                val key = item.pick.key
                picks = if (key in picks) picks - key else picks + (key to item.pick)
            }
            is PickerItem.Create -> startCreate(item.component)
        }
    }
    val selectTab: (AndroidPickerTab) -> Unit = { t ->
        if (t != tab) {
            tab = t
            opened = null
        }
    }
    val goBack: () -> Unit = { opened = null }
    // What Back, B and a tap outside do: leave an app's shortcut list first (the ticks are kept), then close.
    val backOrDismiss: () -> Unit = { if (opened != null) goBack() else onDismiss() }

    // The XMB interface: the same state and handlers in an XMB dialog (see XmbAndroidGamePickerDialog).
    if (rememberXmbHome()) {
        XmbAndroidGamePickerDialog(
            loading = loading,
            subtitle = when (tab) {
                AndroidPickerTab.GAMES -> "${xmbCountLabel(n, "game")} found (apps Android marks as games)"
                AndroidPickerTab.ALL -> "${xmbCountLabel(n, "app")} installed"
                AndroidPickerTab.SHORTCUTS ->
                    if (app == null) "${xmbCountLabel(n, "game")} with shortcuts (apps Android marks as games)"
                    else "${xmbCountLabel(n, "shortcut")} in ${app.label}"
            },
            tab = tab,
            onTabChange = selectTab,
            opened = app,
            onBack = goBack,
            query = query,
            onQueryChange = { query = it },
            rows = rows,
            isChecked = { isChecked(it) },
            isAdded = { isAdded(it) },
            onItemClick = { onItemClick(it) },
            adding = adding,
            chosenCount = chosenCount,
            onAdd = { onAdd(chosenApps, chosenPicks) },
            onDismiss = backOrDismiss,
        )
        return
    }
    // Lab: the same state and handlers in a Lab dialog (LabAndroidGamePickerDialog).
    if (com.winlator.star.ui.theme.AppThemeState.simpleLook) {
        LabAndroidGamePickerDialog(
            loading = loading,
            countLine = when (tab) {
                AndroidPickerTab.GAMES -> labCount(n, "1 game found (apps Android marks as games)", "%1\$s games found (apps Android marks as games)")
                AndroidPickerTab.ALL -> labCount(n, "1 app installed", "%1\$s apps installed")
                AndroidPickerTab.SHORTCUTS ->
                    if (app == null) labCount(n, "1 game with shortcuts", "%1\$s games with shortcuts")
                    else labCount(n, "1 shortcut", "%1\$s shortcuts")
            },
            tab = tab,
            onTabChange = selectTab,
            opened = app,
            onBack = goBack,
            query = query,
            onQueryChange = { query = it },
            rows = rows,
            isChecked = { isChecked(it) },
            isAdded = { isAdded(it) },
            onItemClick = { onItemClick(it) },
            adding = adding,
            chosenCount = chosenCount,
            onAdd = { onAdd(chosenApps, chosenPicks) },
            onDismiss = backOrDismiss,
        )
        return
    }

    OutlinedAlertDialog(
        modifier = Modifier.fillMaxWidth(0.94f),
        properties = DialogProperties(usePlatformDefaultWidth = false),
        onDismissRequest = { if (!adding) backOrDismiss() },
        title = { Text(app?.label ?: "Add Android game") },
        text = {
            Column(verticalArrangement = Arrangement.spacedBy(8.dp)) {
                XmbTapToEdit(Modifier.fillMaxWidth()) { fieldModifier, stopEditing ->
                    OutlinedTextField(
                        value = query,
                        onValueChange = { query = it },
                        label = { Text("Search installed apps") },
                        singleLine = true,
                        modifier = fieldModifier,
                        keyboardActions = xmbDoneActions(stopEditing),
                    )
                }
                Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                    FilterChip(selected = tab == AndroidPickerTab.GAMES, onClick = { selectTab(AndroidPickerTab.GAMES) }, label = { Text("Games") })
                    FilterChip(selected = tab == AndroidPickerTab.ALL, onClick = { selectTab(AndroidPickerTab.ALL) }, label = { Text("All apps") })
                    FilterChip(selected = tab == AndroidPickerTab.SHORTCUTS, onClick = { selectTab(AndroidPickerTab.SHORTCUTS) }, label = { Text("Shortcuts") })
                }
                if (loading) {
                    Row(verticalAlignment = Alignment.CenterVertically) {
                        CircularProgressIndicator(modifier = Modifier.size(20.dp), strokeWidth = 2.dp)
                        Spacer(Modifier.width(10.dp))
                        Text("Reading installed apps…", color = OnSurfaceVariant, style = MaterialTheme.typography.bodySmall)
                    }
                } else {
                    Text(
                        when {
                            tab == AndroidPickerTab.GAMES -> "$n game${if (n == 1) "" else "s"} found (apps Android marks as games)"
                            tab == AndroidPickerTab.ALL -> "$n app${if (n == 1) "" else "s"} installed"
                            app == null -> "$n game${if (n == 1) "" else "s"} with shortcuts (apps Android marks as games)"
                            else -> "$n shortcut${if (n == 1) "" else "s"} in ${app.label}"
                        },
                        color = OnSurfaceVariant,
                        style = MaterialTheme.typography.bodySmall,
                    )
                    if (tab == AndroidPickerTab.GAMES && rows.isEmpty() && query.isBlank()) {
                        Text(
                            "Some games don't tell Android they are games — try All apps.",
                            color = OnSurfaceVariant,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    if (tab == AndroidPickerTab.SHORTCUTS && app == null) {
                        Text(
                            "Shortcuts that apps make for single games on the home screen can't be listed by Android.",
                            color = OnSurfaceVariant,
                            style = MaterialTheme.typography.bodySmall,
                        )
                    }
                    LazyColumn(modifier = Modifier.heightIn(max = 380.dp)) {
                        items(rows, key = { it.key }) { item ->
                            val added = isAdded(item)
                            when (item) {
                                is PickerItem.App -> AndroidPickRow(
                                    item = item,
                                    title = item.app.label,
                                    subtitle = if (added) "Already added" else item.app.packageName,
                                    checked = isChecked(item),
                                    added = added,
                                    enabled = !added && !adding,
                                    showCheck = true,
                                    showChevron = false,
                                    gameTag = item.app.isGame,
                                ) { onItemClick(item) }
                                is PickerItem.ShortcutApp -> AndroidPickRow(
                                    item = item,
                                    title = item.app.label,
                                    subtitle = listOfNotNull(
                                        item.app.shortcuts.takeIf { it.isNotEmpty() }?.let { xmbCountLabel(it.size, "shortcut") },
                                        item.app.createActivities.takeIf { it.isNotEmpty() }?.let { "has a create-shortcut screen" },
                                    ).joinToString(" · "),
                                    checked = false,
                                    added = false,
                                    enabled = !adding,
                                    showCheck = false,
                                    showChevron = true,
                                    gameTag = false,
                                ) { onItemClick(item) }
                                is PickerItem.Pick -> AndroidPickRow(
                                    item = item,
                                    title = item.pick.label,
                                    subtitle = if (added) "Already added" else "Shortcut",
                                    checked = isChecked(item),
                                    added = added,
                                    enabled = !added && !adding,
                                    showCheck = true,
                                    showChevron = false,
                                    gameTag = false,
                                ) { onItemClick(item) }
                                is PickerItem.Create -> AndroidPickRow(
                                    item = item,
                                    title = item.ownLabel ?: "Create a shortcut…",
                                    subtitle = "Opens the app's own shortcut screen",
                                    checked = false,
                                    added = false,
                                    enabled = !adding,
                                    showCheck = false,
                                    showChevron = true,
                                    gameTag = false,
                                ) { onItemClick(item) }
                            }
                        }
                    }
                }
            }
        },
        confirmButton = {
            TextButton(enabled = chosenCount > 0 && !adding, onClick = { onAdd(chosenApps, chosenPicks) }) {
                Text(
                    when {
                        adding -> "Adding…"
                        chosenCount == 0 -> "Add"
                        else -> "Add $chosenCount"
                    }
                )
            }
        },
        dismissButton = {
            if (app != null) {
                TextButton(enabled = !adding, onClick = goBack) { Text("Back") }
            } else {
                TextButton(enabled = !adding, onClick = onDismiss) { Text("Cancel") }
            }
        },
    )
}

/** One picker row of the default look: the icon, the title and subtitle, then a tick box or a chevron. */
@Composable
private fun AndroidPickRow(
    item: PickerItem,
    title: String,
    subtitle: String,
    checked: Boolean,
    added: Boolean,
    enabled: Boolean,
    showCheck: Boolean,
    showChevron: Boolean,
    gameTag: Boolean,
    onClick: () -> Unit,
) {
    val context = LocalContext.current
    val iconPx = with(LocalDensity.current) { 40.dp.roundToPx() }
    // Off the main thread: an adaptive icon is rasterised on first use, then served from the cache.
    val icon by produceState<Bitmap?>(null, item.key) {
        value = withContext(Dispatchers.IO) { item.loadIcon(context.applicationContext, iconPx) }
    }
    val alpha = if (added) 0.45f else 1f
    Card(
        modifier = Modifier
            .fillMaxWidth()
            .padding(vertical = 3.dp)
            .clickable(enabled = enabled, onClick = onClick),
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
            Box(
                modifier = Modifier
                    .size(40.dp)
                    .clip(RoundedCornerShape(10.dp))
                    .alpha(alpha),
                contentAlignment = Alignment.Center,
            ) {
                val bmp = icon
                if (bmp != null) {
                    Image(bitmap = bmp.asImageBitmap(), contentDescription = null, modifier = Modifier.fillMaxSize())
                } else {
                    Box(
                        modifier = Modifier.fillMaxSize().background(SurfaceVariant),
                        contentAlignment = Alignment.Center,
                    ) {
                        Text(title.take(1).uppercase(), color = OnSurfaceVariant, style = MaterialTheme.typography.titleMedium)
                    }
                }
            }
            Spacer(Modifier.width(10.dp))
            Column(modifier = Modifier.weight(1f).alpha(alpha)) {
                Row(verticalAlignment = Alignment.CenterVertically) {
                    Text(
                        title,
                        color = OnSurface,
                        maxLines = 1,
                        overflow = TextOverflow.Ellipsis,
                        style = MaterialTheme.typography.bodyMedium,
                        modifier = Modifier.weight(1f, fill = false),
                    )
                    if (gameTag) {
                        Spacer(Modifier.width(6.dp))
                        GameTag()
                    }
                }
                Text(
                    subtitle,
                    color = OnSurfaceVariant,
                    maxLines = 1,
                    overflow = TextOverflow.Ellipsis,
                    style = MaterialTheme.typography.bodySmall,
                )
            }
            if (showCheck) {
                Checkbox(checked = checked || added, onCheckedChange = { onClick() }, enabled = enabled)
            }
            if (showChevron) {
                Icon(Icons.Filled.ChevronRight, contentDescription = null, tint = OnSurfaceVariant, modifier = Modifier.size(22.dp))
            }
        }
    }
}

/** Small "GAME" marker on picker rows Android classes as games. */
@Composable
private fun GameTag() {
    Box(
        modifier = Modifier
            .clip(RoundedCornerShape(4.dp))
            .background(Color(0xFF1F1F1F))
            .border(1.dp, Color(0xFF2C3A31), RoundedCornerShape(4.dp))
            .padding(horizontal = 5.dp, vertical = 1.dp),
    ) {
        Text("GAME", color = Color(0xFF9ADBB8), style = MaterialTheme.typography.labelSmall)
    }
}
