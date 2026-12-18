package com.winlator.star.macgames

import android.app.Activity
import android.content.Context
import android.util.Log
import android.widget.Toast
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.rememberCoroutineScope
import androidx.compose.runtime.setValue
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import com.K1rAQu.Machlator.DmgInstallJob
import com.K1rAQu.Machlator.DmgInstallUi
import com.K1rAQu.Machlator.DmgInstaller
import com.K1rAQu.Machlator.GameLibrary
import com.K1rAQu.Machlator.MacBundles
import com.winlator.star.util.InAppFilePicker
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import java.io.File

/**
 * "+" → Mac game, in Bannerlator's own screens: its file picker for a game folder (with the game's .app) or a disk
 * image (.dmg), then Bannerlator's dialogs. The Mac engine (Machlator) does the work underneath: reading the bundle,
 * unpacking the image (its install job, resumable) and keeping the game in its library, which the Games list follows.
 */
object MacAdd {
    const val FOLDER = "folder"
    const val IMAGE = "image"

    /** What "+" asked for; [MacAddHost] picks it up. */
    var request by mutableStateOf<String?>(null)

    @JvmStatic
    fun start(kind: String) {
        request = kind
    }

    /** Room kept free beside a game's own size. */
    const val SPARE = 256L * 1024 * 1024

    /** Where a game can go: the Games folder on the phone and on each memory card or USB drive (with its free room). */
    class Place(val label: String, val dir: File, val free: Long)

    fun places(ctx: android.content.Context, chosen: File): List<Place> {
        val roots = ctx.getExternalFilesDirs(null).filterNotNull().mapNotNull { f ->
            f.absolutePath.substringBefore("/Android/").takeIf { it.isNotEmpty() }?.let { File(it) }
        }.distinct()
        val sm = ctx.getSystemService(android.os.storage.StorageManager::class.java)
        return roots.map { root ->
            val vol = runCatching { sm.getStorageVolume(root) }.getOrNull()
            val label = when {
                vol == null || vol.isPrimary -> "Phone"
                vol.isRemovable -> (vol.getDescription(ctx)?.takeIf { it.isNotBlank() } ?: "SD card")
                else -> vol.getDescription(ctx) ?: root.name
            }
            val dir = File(root, "Games")
            Place(label, dir, runCatching { DmgInstallUi.freeBytes(dir) }.getOrDefault(0L))
        }
    }

    fun gib(bytes: Long): String = if (bytes >= 1L shl 30) "%.1f GB".format(bytes / 1073741824.0) else "${bytes shr 20} MB"
}

private sealed class Step {
    object Idle : Step()
    class Busy(val text: String) : Step()
    class Message(val title: String, val text: String) : Step()
    class FoundApps(val names: List<String>, val add: () -> Int) : Step()
    class Intel(val image: File, val found: DmgInstaller.Found, val title: String, val icon: ByteArray?) : Step()
    class Confirm(val image: File, val found: DmgInstaller.Found, val into: File, val title: String, val icon: ByteArray?) : Step()
}

/** Always composed by GameActionsHost: runs the add flow [MacAdd.request] asks for. */
@Composable
fun MacAddHost(onAdded: () -> Unit) {
    val context = LocalContext.current
    val scope = rememberCoroutineScope()
    var step by remember { mutableStateOf<Step>(Step.Idle) }
    var pendingImage by remember { mutableStateOf<Step.Confirm?>(null) }

    fun showFolder(dir: File) {
        step = Step.Busy("Looking for Mac games in ${dir.name}…")
        scope.launch {
            val bundles = withContext(Dispatchers.IO) { runCatching { MacBundles.scan(dir) }.getOrDefault(emptyList()) }
            step = if (bundles.isEmpty()) Step.Message("No Mac game found", "There is no Mac game (.app) in ${dir.path}.")
            else Step.FoundApps(bundles.map { it.name }) {
                val beside = bundles.map { it.appDir }
                bundles.count { b -> runCatching { GameLibrary.add(context.applicationContext, b, beside = beside) }.isSuccess }
            }
        }
    }

    fun showImage(image: File) {
        step = Step.Busy("Reading ${image.name}…")
        scope.launch {
            val found = withContext(Dispatchers.IO) {
                runCatching { DmgInstallJob.installer(context.applicationContext).bundlesIn(image) }
            }
            val list = found.getOrNull()
            // The game's name and icon from inside the image (its Info.plist), else a title from the image's file name.
            val first = list?.firstOrNull()
            val peek = if (first != null) withContext(Dispatchers.IO) {
                com.K1rAQu.Machlator.BannerlatorPeek.info(context.applicationContext, image, first.volumePath)
            } else null
            val title = peek?.name ?: MacGames.titleFromImage(image) ?: first?.name?.removeSuffix(".app") ?: image.nameWithoutExtension
            step = when {
                list == null -> Step.Message("Can't read this disk image", found.exceptionOrNull()?.message ?: image.path)
                first == null -> Step.Message("No Mac game found", "There is no Mac game (.app) in ${image.name}.")
                first.foreignCpu != null -> Step.Intel(image, first, title, peek?.iconPng)
                else -> Step.Confirm(image, first, DmgInstallUi.defaultInstallDir(context), title, peek?.iconPng)
            }
        }
    }

    val folderPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { r ->
        val path = if (r.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedPath(r.data) else null
        if (path != null) showFolder(File(path))
    }
    val imagePicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { r ->
        val path = if (r.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedPath(r.data) else null
        if (path != null) showImage(File(path))
    }
    val installDirPicker = rememberLauncherForActivityResult(ActivityResultContracts.StartActivityForResult()) { r ->
        val path = if (r.resultCode == Activity.RESULT_OK) InAppFilePicker.pickedPath(r.data) else null
        val p = pendingImage
        pendingImage = null
        if (p != null) step = Step.Confirm(p.image, p.found, if (path != null) File(path) else p.into, p.title, p.icon)
    }

    // An install runs on its own (its card shows the bar): when it ends, the list takes the game in, or says why not.
    LaunchedEffect(Unit) {
        var was = DmgInstallJob.running
        while (true) {
            delay(1000)
            val now = DmgInstallJob.running
            if (was && !now) {
                val err = DmgInstallJob.error
                val done = DmgInstallJob.finished
                if (err != null) {
                    DmgInstallJob.error = null
                    step = Step.Message("Install stopped", "$err\n\nPlay on the game's card goes on from where it stopped.")
                } else if (done != null) {
                    DmgInstallJob.finished = null
                    Toast.makeText(context, "Installed ${done.name.removeSuffix(".app")}", Toast.LENGTH_SHORT).show()
                }
                onAdded()
            }
            was = now
        }
    }

    LaunchedEffect(MacAdd.request) {
        val kind = MacAdd.request ?: return@LaunchedEffect
        MacAdd.request = null
        if (kind == MacAdd.IMAGE && DmgInstallJob.running) {
            step = Step.Message("A Mac game is installing", "${DmgInstallJob.name} is installing now; its card shows how far. " +
                "Add the next disk image when it is done.")
            return@LaunchedEffect
        }
        when (kind) {
            MacAdd.FOLDER -> folderPicker.launch(InAppFilePicker.buildDirIntent(context, "Folder with the Mac game"))
            MacAdd.IMAGE -> imagePicker.launch(InAppFilePicker.buildIntent(context, arrayOf("dmg"), "Mac game disk image (.dmg)"))
        }
    }

    when (val s = step) {
        Step.Idle -> {}
        is Step.Busy -> AlertDialog(
            onDismissRequest = {},
            confirmButton = {},
            title = { Text("Mac game") },
            text = { Column { Text(s.text); Spacer(Modifier.height(12.dp)); LinearProgressIndicator(Modifier.fillMaxWidth()) } },
        )
        is Step.Message -> AlertDialog(
            onDismissRequest = { step = Step.Idle },
            confirmButton = { TextButton(onClick = { step = Step.Idle }) { Text("OK") } },
            title = { Text(s.title) },
            text = { Text(s.text) },
        )
        is Step.FoundApps -> AlertDialog(
            onDismissRequest = { step = Step.Idle },
            dismissButton = { TextButton(onClick = { step = Step.Idle }) { Text("Cancel") } },
            confirmButton = {
                TextButton(onClick = {
                    step = Step.Busy("Adding…")
                    scope.launch {
                        val n = withContext(Dispatchers.IO) { s.add() }
                        step = Step.Idle
                        Toast.makeText(context, if (n == 1) "Added ${s.names.first()}" else "Added $n Mac games", Toast.LENGTH_SHORT).show()
                        onAdded()
                    }
                }) { Text("Add") }
            },
            title = { Text(if (s.names.size == 1) "Add this Mac game?" else "Add ${s.names.size} Mac games?") },
            text = { Column(Modifier.verticalScroll(rememberScrollState())) { s.names.forEach { Text("• ${it.removeSuffix(".app")}") } } },
        )
        is Step.Intel -> AlertDialog(
            onDismissRequest = { step = Step.Idle },
            dismissButton = { TextButton(onClick = { step = Step.Idle }) { Text("Cancel") } },
            confirmButton = {
                TextButton(onClick = { step = Step.Confirm(s.image, s.found, DmgInstallUi.defaultInstallDir(context), s.title, s.icon) }) { Text("Install anyway") }
            },
            title = { Text("This game will not run") },
            text = { Text("${s.title} is built for ${s.found.foreignCpu} only (Macs with Intel). " +
                "Mac games here need Apple Silicon (arm64) builds.") },
        )
        is Step.Confirm -> {
            val title = s.title
            // The folder keeps the bundle's own name (…/tld/tld.app); the card shows the game's title.
            val folder = s.found.name.removeSuffix(".app")
            val places = remember(s) { MacAdd.places(context, s.into) }
            val imageVolume = remember(s) { DmgInstallUi.volumeOf(s.image) }
            // The pick: the folder chosen with "Other folder…", else the image's own drive when it has room, else any with room.
            var into by remember(s) {
                mutableStateOf(
                    if (places.none { it.dir == s.into } || s.into != DmgInstallUi.defaultInstallDir(context)) s.into
                    else (places.firstOrNull { DmgInstallUi.volumeOf(it.dir) == imageVolume && it.free >= s.found.bytes + MacAdd.SPARE }
                        ?: places.firstOrNull { it.free >= s.found.bytes + MacAdd.SPARE } ?: places.firstOrNull { DmgInstallUi.volumeOf(it.dir) == imageVolume }
                        ?: places.firstOrNull())?.dir ?: s.into,
                )
            }
            var useUp by remember(s) { mutableStateOf(false) }
            val dest = File(File(into, folder), s.found.name)
            val sameDrive = DmgInstallUi.volumeOf(into) == imageVolume
            // The image is used up as it unpacks: only on its own drive, and when the bundle can be laid out that way.
            val canUseUp = sameDrive && s.found.consumeRoom >= 0
            val problem = remember(into) { DmgInstallUi.folderProblem(into) }
            val free = remember(into) { runCatching { DmgInstallUi.freeBytes(into) }.getOrDefault(-1L) }
            val needs = if (useUp && canUseUp) s.found.consumeRoom + MacAdd.SPARE else s.found.bytes + MacAdd.SPARE
            val blocked = problem ?: when {
                dest.exists() -> "${dest.path} already exists."
                free in 0 until needs -> "Not enough room: ${MacAdd.gib(needs)} needed, ${MacAdd.gib(free)} free." +
                    if (canUseUp && !useUp) " Turn on \"Delete the disk image as it installs\"." else ""
                else -> null
            }
            AlertDialog(
                onDismissRequest = { step = Step.Idle },
                dismissButton = { TextButton(onClick = { step = Step.Idle }) { Text("Cancel") } },
                confirmButton = {
                    TextButton(enabled = blocked == null, onClick = {
                        val keep = !(useUp && canUseUp)
                        val target = into
                        step = Step.Busy("Preparing the install…")
                        scope.launch {
                            val plan = withContext(Dispatchers.IO) {
                                runCatching {
                                    DmgInstallJob.installer(context.applicationContext)
                                        .plan(s.image, s.found.volumePath, File(target, folder), keepImage = keep)
                                }
                            }
                            val p = plan.getOrNull()
                            if (p == null) {
                                step = Step.Message("Can't install", plan.exceptionOrNull()?.message ?: "The disk image could not be laid out.")
                                return@launch
                            }
                            withContext(Dispatchers.IO) {
                                runCatching {
                                    MacGames.addInstalling(context.applicationContext,
                                        com.winlator.star.container.ContainerManager(context.applicationContext), title, p.dest, s.icon)
                                }.onFailure { Log.w("MacAdd", "installing card", it) }
                            }
                            DmgInstallJob.start(context.applicationContext, p)
                            MacInstallService.start(context.applicationContext, title)
                            step = Step.Idle
                            onAdded()
                        }
                    }) { Text("Install") }
                },
                title = { Text("Install $title?") },
                text = {
                    Column(Modifier.verticalScroll(rememberScrollState())) {
                        Text("Size: ${MacAdd.gib(s.found.bytes)}")
                        Spacer(Modifier.height(8.dp))
                        Text("Install to", style = MaterialTheme.typography.labelLarge, color = MaterialTheme.colorScheme.primary)
                        for (pl in places) {
                            androidx.compose.foundation.layout.Row(
                                Modifier.fillMaxWidth().clickable { into = pl.dir },
                                verticalAlignment = androidx.compose.ui.Alignment.CenterVertically,
                            ) {
                                androidx.compose.material3.RadioButton(selected = into == pl.dir, onClick = { into = pl.dir })
                                Column {
                                    Text(pl.label)
                                    Text("${MacAdd.gib(pl.free)} free", style = MaterialTheme.typography.bodySmall,
                                        color = MaterialTheme.colorScheme.onSurfaceVariant)
                                }
                            }
                        }
                        if (places.none { it.dir == into }) Text("Folder: ${into.path}", style = MaterialTheme.typography.bodySmall)
                        TextButton(onClick = {
                            pendingImage = Step.Confirm(s.image, s.found, into, s.title, s.icon)
                            installDirPicker.launch(InAppFilePicker.buildDirIntent(context, "Install Mac games into"))
                        }) { Text("Other folder…") }
                        if (canUseUp) {
                            androidx.compose.foundation.layout.Row(
                                Modifier.fillMaxWidth().clickable { useUp = !useUp },
                                verticalAlignment = androidx.compose.ui.Alignment.CenterVertically,
                            ) {
                                Text("Delete the disk image as it installs", modifier = Modifier.weight(1f))
                                androidx.compose.material3.Switch(checked = useUp, onCheckedChange = { useUp = it })
                            }
                        } else {
                            Text("The disk image is kept.", style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant)
                        }
                        if (blocked != null) {
                            Spacer(Modifier.height(8.dp))
                            Text(blocked, color = MaterialTheme.colorScheme.error)
                        }
                    }
                },
            )
        }
    }
}

/**
 * A Mac card's install bar (under its MAC pill): 0..1 while unpacking, -1 while the image is checked, -2 paused or
 * stopped; null on every other card. Read about once a second while the card is on screen.
 */
@Composable
fun rememberMacInstall(shortcut: com.winlator.star.container.Shortcut): Float? {
    val context = LocalContext.current
    val path = remember(shortcut.file.path) { MacGames.installingPath(shortcut) } ?: return null
    var fraction by remember(path) { mutableStateOf(MacGames.installFraction(context, path)) }
    LaunchedEffect(path) {
        while (true) {
            delay(900)
            fraction = withContext(Dispatchers.IO) { MacGames.installFraction(context, path) }
        }
    }
    return fraction ?: -2f
}
