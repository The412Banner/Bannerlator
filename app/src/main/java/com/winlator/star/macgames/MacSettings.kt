package com.winlator.star.macgames

import android.content.Context
import android.util.Log
import androidx.compose.foundation.background
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.heightIn
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.HorizontalDivider
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.RadioButton
import androidx.compose.material3.Surface
import androidx.compose.material3.Switch
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import com.K1rAQu.Machlator.GameActivity
import com.K1rAQu.Machlator.GameLibrary
import com.K1rAQu.Machlator.LiveSettings
import com.K1rAQu.Machlator.LogStorage
import com.K1rAQu.Machlator.MtlfxUpscaler
import com.winlator.star.container.Shortcut
import com.winlator.star.contents.AdrenotoolsManager

/**
 * A Mac game's settings in Bannerlator: what the Mac engine (Machlator) reads at the game's start and in the game,
 * written to the game's own Machlator settings (its prefs and live_settings.properties), so the in-game panel shows
 * the same values. The driver list is Bannerlator's.
 */
object MacSettings {
    private const val TAG = "MacSettings"

    data class Values(
        val driver: String,          // MacGames.KEY_BL_DRIVER: "" = the Mac engine's own choice, "system", or a driver id
        val renderHeight: Int,
        val upscaler: Int,           // MtlfxUpscaler id (the game's own MetalFX upscaling)
        val spatial: Int,            // LiveSettings.SPATIAL_*
        val frameGen: Int,           // 0 off, 2 / 3 LSFG, -1 FSR 3.1
        val fpsLimit: Int,
        val aspect: Int,
        val hud: Int,
        val controls: Boolean,
        val gpuTurbo: Int,
        val steamOffline: Boolean,   // the Mac engine's offline Steam API (LogStorage.KEY_STEAM_DRM_FREE)
        val padMode: com.K1rAQu.Machlator.PadMode,  // GAMEPAD = Bannerlator's Direct controller
    )

    /** Points Machlator's "current game" at [id] (its settings files are per game). False: not in the Mac library. */
    private fun select(ctx: Context, id: String): Boolean = GameLibrary.select(ctx.applicationContext, id) != null

    fun load(ctx: Context, id: String): Values? {
        if (!select(ctx, id)) return null
        val app = ctx.applicationContext
        val p = LogStorage.gamePrefs(app)
        val live = LiveSettings.load(app)
        val fg = when {
            live.frameGen == 0 -> 0
            live.fgEngine == LiveSettings.FG_ENGINE_FSR -> -1
            else -> live.frameGen
        }
        return Values(
            driver = p.getString(MacGames.KEY_BL_DRIVER, "") ?: "",
            renderHeight = p.getInt(LogStorage.KEY_RENDER_HEIGHT, GameActivity.DEFAULT_RENDER_HEIGHT),
            upscaler = live.mtlfxUpscaler,
            spatial = live.spatialUpscaler,
            frameGen = fg,
            fpsLimit = live.fpsLimit,
            aspect = live.aspectMode,
            hud = live.hudMode,
            controls = live.padEnabled,
            gpuTurbo = live.gpuTurbo,
            steamOffline = MacGames.steamOffline(p),
            padMode = live.padMode,
        )
    }

    fun save(ctx: Context, id: String, v: Values) {
        if (!select(ctx, id)) return
        val app = ctx.applicationContext
        try {
            LogStorage.gamePrefs(app).edit()
                .putString(MacGames.KEY_BL_DRIVER, v.driver)
                .putInt(LogStorage.KEY_RENDER_HEIGHT, v.renderHeight)
                .putBoolean(LogStorage.KEY_STEAM_DRM_FREE, v.steamOffline)
                .apply()
            val live = LiveSettings.load(app)
            live.mtlfxUpscaler = v.upscaler
            live.spatialUpscaler = v.spatial
            when {
                v.frameGen == 0 -> live.frameGen = 0
                v.frameGen < 0 -> { live.frameGen = 2; live.fgEngine = LiveSettings.FG_ENGINE_FSR }
                else -> { live.frameGen = v.frameGen; live.lsfgMultiplier = v.frameGen; live.fgEngine = LiveSettings.FG_ENGINE_LSFG }
            }
            live.fpsLimit = v.fpsLimit
            live.aspectMode = v.aspect
            live.hudMode = v.hud
            live.padEnabled = v.controls
            live.gpuTurbo = v.gpuTurbo
            live.padMode = v.padMode
            live.save(app)
        } catch (e: Exception) {
            Log.w(TAG, "could not save the settings of $id", e)
        }
    }

    /** Bannerlator's graphics drivers: installed ones and the bundled ones (unpacked when a game starts with one). */
    fun drivers(ctx: Context): List<Pair<String, String>> {
        val manager = AdrenotoolsManager(ctx)
        val ids = LinkedHashSet<String>()
        runCatching { ctx.assets.list("graphics_driver") }.getOrNull()?.forEach { n ->
            if (n.startsWith("adrenotools-") && n.endsWith(".tzst")) ids += n.removePrefix("adrenotools-").removeSuffix(".tzst")
        }
        ids += manager.enumarateInstalledDrivers()
        return ids.map { id -> id to (runCatching { manager.getDriverName(id) }.getOrNull()?.takeIf { it.isNotBlank() } ?: id) }
            .sortedBy { it.second.lowercase() }
    }
}

private class Choice(val value: Int, val label: String)

private val FRAME_LIMITS = listOf(0, 30, 40, 45, 60, 90, 120)

/** A Mac game's settings page: short rows, a tap opens the choices; each change is saved at once. */
@Composable
fun MacSettingsDialog(shortcut: Shortcut, onDismiss: () -> Unit) {
    val context = LocalContext.current
    val id = remember(shortcut) { MacGames.gameIdOf(shortcut) }
    val start = remember(id) { id?.let { MacSettings.load(context, it) } }
    if (id == null || start == null) {
        AlertDialog(
            onDismissRequest = onDismiss,
            confirmButton = { TextButton(onClick = onDismiss) { Text("OK") } },
            title = { Text(shortcut.name) },
            text = { Text(if (MacGames.installingPath(shortcut) != null) "Its settings open once it is installed."
                else "This game is not in the Mac library any more.") },
        )
        return
    }
    var v by remember { mutableStateOf(start) }
    fun change(new: MacSettings.Values) {
        v = new
        MacSettings.save(context, id, new)
    }
    val drivers = remember { MacSettings.drivers(context) }
    var open by remember { mutableStateOf<String?>(null) }

    Dialog(onDismissRequest = onDismiss, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        Surface(Modifier.fillMaxSize(), color = MaterialTheme.colorScheme.background) {
            Column(Modifier.fillMaxSize()) {
                Row(Modifier.fillMaxWidth().padding(start = 16.dp, end = 4.dp, top = 8.dp, bottom = 4.dp),
                    verticalAlignment = Alignment.CenterVertically) {
                    Column(Modifier.weight(1f)) {
                        Text(shortcut.name, style = MaterialTheme.typography.titleMedium, fontWeight = FontWeight.Bold,
                            maxLines = 1, overflow = TextOverflow.Ellipsis)
                        Text("Mac game", style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary)
                    }
                    IconButton(onClick = onDismiss) { Icon(Icons.Filled.Close, contentDescription = "Close") }
                }
                HorizontalDivider()
                Column(Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(bottom = 24.dp)) {
                    Group("Graphics")
                    SettingRow("Graphics driver", when (v.driver) {
                        "" -> "Mac engine's choice"
                        MacGames.SYSTEM_DRIVER -> "System"
                        else -> drivers.firstOrNull { it.first == v.driver }?.second ?: v.driver
                    }) { open = "driver" }
                    SettingRow("Resolution", GameActivity.resolutionForHeight(v.renderHeight).first) { open = "res" }
                    SettingRow("Game upscaler", MtlfxUpscaler.label(v.upscaler)) { open = "upscaler" }
                    SettingRow("Screen upscaler", spatialLabel(v.spatial)) { open = "spatial" }
                    SettingRow("Screen shape", aspectLabel(v.aspect)) { open = "aspect" }
                    Group("Frame rate")
                    SettingRow("Frame generation", frameGenLabel(v.frameGen)) { open = "fg" }
                    SettingRow("Frame limit", if (v.fpsLimit == 0) "Off" else "${v.fpsLimit} fps") { open = "fps" }
                    SettingRow("GPU boost", turboLabel(v.gpuTurbo)) { open = "turbo" }
                    Group("Controls")
                    SettingRow("Controller", padLabel(v.padMode)) { open = "pad" }
                    Group("Steam")
                    SettingRow("Steam", if (v.steamOffline) "Offline" else "Off") { open = "steam" }
                    Group("Screen")
                    SettingRow("HUD", hudLabel(v.hud)) { open = "hud" }
                    SwitchRow("On-screen controls", v.controls) { change(v.copy(controls = it)) }
                }
            }
        }
    }

    when (open) {
        "driver" -> {
            val list = listOf(Choice(-2, "Mac engine's choice"), Choice(-1, "System")) +
                drivers.mapIndexed { i, d -> Choice(i, d.second) }
            val now = when (v.driver) { "" -> -2; MacGames.SYSTEM_DRIVER -> -1; else -> drivers.indexOfFirst { it.first == v.driver } }
            ChoiceDialog("Graphics driver", list, now, { open = null }) { c ->
                change(v.copy(driver = when (c) { -2 -> ""; -1 -> MacGames.SYSTEM_DRIVER; else -> drivers[c].first }))
            }
        }
        "res" -> ChoiceDialog("Resolution", GameActivity.RESOLUTIONS.map { Choice(it.third, it.first) }, v.renderHeight, { open = null }) {
            change(v.copy(renderHeight = it))
        }
        "upscaler" -> ChoiceDialog("Game upscaler", MtlfxUpscaler.choices(false).map { Choice(it, MtlfxUpscaler.label(it)) },
            v.upscaler, { open = null }) { change(v.copy(upscaler = it)) }
        "spatial" -> ChoiceDialog("Screen upscaler", listOf(LiveSettings.SPATIAL_OFF, LiveSettings.SPATIAL_FSR1, LiveSettings.SPATIAL_SGSR1)
            .map { Choice(it, spatialLabel(it)) }, v.spatial, { open = null }) { change(v.copy(spatial = it)) }
        "aspect" -> ChoiceDialog("Screen shape", listOf(LiveSettings.ASPECT_16_9, LiveSettings.ASPECT_SCREEN, LiveSettings.ASPECT_21_9,
            LiveSettings.ASPECT_16_10, LiveSettings.ASPECT_4_3).map { Choice(it, aspectLabel(it)) }, v.aspect, { open = null }) {
            change(v.copy(aspect = it))
        }
        "fg" -> ChoiceDialog("Frame generation", listOf(0, 2, 3, -1).map { Choice(it, frameGenLabel(it)) }, v.frameGen, { open = null }) {
            change(v.copy(frameGen = it))
        }
        "fps" -> ChoiceDialog("Frame limit", FRAME_LIMITS.map { Choice(it, if (it == 0) "Off" else "$it fps") }, v.fpsLimit, { open = null }) {
            change(v.copy(fpsLimit = it))
        }
        "turbo" -> ChoiceDialog("GPU boost", listOf(LiveSettings.TURBO_OFF, LiveSettings.TURBO_MAX_CLOCK, LiveSettings.TURBO_KEEP_AWAKE)
            .map { Choice(it, turboLabel(it)) }, v.gpuTurbo, { open = null }) { change(v.copy(gpuTurbo = it)) }
        "pad" -> ChoiceDialog("Controller", com.K1rAQu.Machlator.PadMode.values().map { Choice(it.ordinal, padLabel(it)) },
            v.padMode.ordinal, { open = null }) { change(v.copy(padMode = com.K1rAQu.Machlator.PadMode.values()[it])) }
        "steam" -> ChoiceDialog("Steam", listOf(Choice(1, "Offline"), Choice(0, "Off")), if (v.steamOffline) 1 else 0, { open = null }) {
            change(v.copy(steamOffline = it == 1))
        }
        "hud" -> ChoiceDialog("HUD", listOf(LiveSettings.HUD_OFF, LiveSettings.HUD_FPS, LiveSettings.HUD_FULL)
            .map { Choice(it, hudLabel(it)) }, v.hud, { open = null }) { change(v.copy(hud = it)) }
    }
}

private fun padLabel(m: com.K1rAQu.Machlator.PadMode) = when (m) {
    com.K1rAQu.Machlator.PadMode.GAMEPAD -> "Direct"
    com.K1rAQu.Machlator.PadMode.MOUSE -> "Mouse & keys"
    else -> "Auto"
}

private fun spatialLabel(v: Int) = when (v) {
    LiveSettings.SPATIAL_FSR1 -> "FSR 1"
    LiveSettings.SPATIAL_SGSR1 -> "SGSR 1"
    else -> "Off"
}

private fun aspectLabel(v: Int) = when (v) {
    LiveSettings.ASPECT_SCREEN -> "Full screen"
    LiveSettings.ASPECT_21_9 -> "21:9"
    LiveSettings.ASPECT_16_10 -> "16:10"
    LiveSettings.ASPECT_4_3 -> "4:3"
    else -> "16:9"
}

private fun frameGenLabel(v: Int) = when (v) {
    2 -> "LSFG 2x"
    3 -> "LSFG 3x"
    -1 -> "FSR 3.1"
    else -> "Off"
}

private fun turboLabel(v: Int) = when (v) {
    LiveSettings.TURBO_MAX_CLOCK -> "Max clocks"
    LiveSettings.TURBO_KEEP_AWAKE -> "Keep awake"
    else -> "Off"
}

private fun hudLabel(v: Int) = when (v) {
    LiveSettings.HUD_FPS -> "FPS"
    LiveSettings.HUD_FULL -> "Full"
    else -> "Off"
}

@Composable
private fun Group(title: String) {
    Text(title.uppercase(), style = MaterialTheme.typography.labelMedium, color = MaterialTheme.colorScheme.primary,
        modifier = Modifier.padding(start = 16.dp, top = 18.dp, bottom = 4.dp))
}

@Composable
private fun SettingRow(label: String, value: String, onClick: () -> Unit) {
    Row(Modifier.fillMaxWidth().heightIn(min = 52.dp).clickable(onClick = onClick).padding(horizontal = 16.dp),
        verticalAlignment = Alignment.CenterVertically) {
        Text(label, style = MaterialTheme.typography.bodyLarge, modifier = Modifier.weight(1f))
        Spacer(Modifier.width(12.dp))
        Text(value, style = MaterialTheme.typography.bodyMedium, color = MaterialTheme.colorScheme.primary,
            maxLines = 1, overflow = TextOverflow.Ellipsis)
    }
}

@Composable
private fun SwitchRow(label: String, on: Boolean, onChange: (Boolean) -> Unit) {
    Row(Modifier.fillMaxWidth().heightIn(min = 52.dp).clickable { onChange(!on) }.padding(horizontal = 16.dp),
        verticalAlignment = Alignment.CenterVertically) {
        Text(label, style = MaterialTheme.typography.bodyLarge, modifier = Modifier.weight(1f))
        Switch(checked = on, onCheckedChange = onChange)
    }
}

@Composable
private fun ChoiceDialog(title: String, choices: List<Choice>, selected: Int, onDismiss: () -> Unit, onPick: (Int) -> Unit) {
    AlertDialog(
        onDismissRequest = onDismiss,
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close") } },
        title = { Text(title) },
        text = {
            Column(Modifier.verticalScroll(rememberScrollState())) {
                for (c in choices) {
                    Row(Modifier.fillMaxWidth().clickable { onPick(c.value); onDismiss() }.padding(vertical = 4.dp),
                        verticalAlignment = Alignment.CenterVertically) {
                        RadioButton(selected = c.value == selected, onClick = { onPick(c.value); onDismiss() })
                        Text(c.label, style = MaterialTheme.typography.bodyLarge)
                    }
                }
            }
        },
    )
}
