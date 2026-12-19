package com.winlator.star.ui.simple

import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.BoxWithConstraints
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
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
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.focus.FocusRequester
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import com.winlator.star.container.Shortcut
import com.winlator.star.macgames.MacGames
import com.winlator.star.macgames.MacSettingsDialog
import com.winlator.star.ui.deck.lastPlayedLabel
import com.winlator.star.ui.deck.playtimeLabel
import com.winlator.star.ui.deck.readPlayStats
import com.winlator.star.ui.deck.storeLabelOf
import com.winlator.star.ui.screens.ShortcutActionDialogs
import com.winlator.star.ui.screens.ShortcutsViewModel
import com.winlator.star.ui.screens.rememberShortcutActions
import com.winlator.star.ui.screens.rememberShortcutLauncher

/**
 * A Mac game's Lab page (macgames/): cover, name, Play and the game menu, then its Mac settings, Game details and
 * playtime. No container tiles: Mac games run without Wine.
 */
@Composable
internal fun LabMacGamePage(shortcut: Shortcut, onNavigate: (String) -> Unit, vm: ShortcutsViewModel) {
    val context = LocalContext.current
    val launcher = rememberShortcutLauncher()
    val actions = rememberShortcutActions(vm)
    var menuOpen by remember { mutableStateOf(false) }
    var settingsOpen by remember { mutableStateOf(false) }
    val playFocus = remember { FocusRequester() }
    LaunchedEffect(Unit) { kotlinx.coroutines.delay(120); runCatching { playFocus.requestFocus() } }
    LaunchedEffect(shortcut.file.path) { LabArt.selected = shortcut; LabArt.resolve(context, shortcut) }
    val stats = remember(shortcut.file.path) { readPlayStats(context, listOf(shortcut)) }[shortcut.file.path]
    val install = com.winlator.star.macgames.rememberMacInstall(shortcut)

    val header: @Composable (Modifier) -> Unit = { m ->
        Column(m, verticalArrangement = Arrangement.spacedBy(8.dp)) {
            LabTitle(shortcut, 72.dp, 24.sp)
            Text(
                listOfNotNull(storeLabelOf(shortcut), playtimeLabel(stats?.ms ?: 0L), lastPlayedLabel(context, stats?.lastPlayed ?: 0L)).joinToString(" · "),
                color = SimpleMuted, fontSize = 13.sp, maxLines = 2,
            )
            if (install != null) Text(
                when {
                    install >= 2f -> L("Checking the disk image · %1\$s%%", ((install - 2f) * 100).toInt())
                    install >= 0f -> L("Installing · %1\$s%%", (install * 100).toInt())
                    install == -1f -> L("Installing")
                    else -> L("Install paused")
                },
                color = SimpleMuted, fontSize = 13.sp,
            )
            Row(horizontalArrangement = Arrangement.spacedBy(8.dp)) {
                LabButton(L("Play"), primary = true, icon = Icons.Filled.PlayArrow, requester = playFocus) { launcher.requestLaunch(shortcut) }
                LabButton("", icon = Icons.Filled.MoreHoriz) { menuOpen = true }
            }
        }
    }

    @Composable
    fun Tile(label: String, value: String, m: Modifier, onClick: () -> Unit) {
        Column(m.labPanel().labTile(onClick = onClick).padding(12.dp), verticalArrangement = Arrangement.spacedBy(4.dp)) {
            LabTileLabel(label)
            Text(value, color = SimpleStrong, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 2, overflow = TextOverflow.Ellipsis)
        }
    }

    BoxWithConstraints(Modifier.fillMaxSize()) {
        val portrait = maxHeight > maxWidth
        val grid: @Composable (Modifier) -> Unit = { m ->
            Column(m, verticalArrangement = Arrangement.spacedBy(10.dp)) {
                Row(horizontalArrangement = Arrangement.spacedBy(10.dp)) {
                    Tile(L("Settings"), L("Driver, picture, frame rate ›"), Modifier.weight(1f).height(84.dp)) { settingsOpen = true }
                    Tile(L("Game details"), L("Details, artwork, background ›"), Modifier.weight(1f).height(84.dp)) {
                        onNavigate(LabRoutes.details(shortcut.file.path))
                    }
                }
                Tile(L("Playtime"), (stats?.count ?: 0).let { n ->
                    if (n == 1) L("%1\$s · 1 session", playtimeLabel(stats?.ms ?: 0L)) else L("%1\$s · %2\$s sessions", playtimeLabel(stats?.ms ?: 0L), n)
                }, Modifier.fillMaxWidth().height(84.dp)) { actions.perform(com.winlator.star.ui.screens.GameMenuAction.PROPERTIES, shortcut) }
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

    if (menuOpen) {
        LabGameMenu(
            shortcut = shortcut,
            subtitle = storeLabelOf(shortcut) + " · " + playtimeLabel(stats?.ms ?: 0L),
            onDismiss = { menuOpen = false },
            onPlay = { menuOpen = false; launcher.requestLaunch(shortcut) },
            onAction = { menuOpen = false; actions.perform(it, shortcut) },
            onContainer = { menuOpen = false },
            onDetails = { tab -> menuOpen = false; onNavigate(LabRoutes.details(shortcut.file.path, tab)) },
        )
    }
    if (settingsOpen) MacSettingsDialog(shortcut) { settingsOpen = false }
    ShortcutActionDialogs(actions)
}
