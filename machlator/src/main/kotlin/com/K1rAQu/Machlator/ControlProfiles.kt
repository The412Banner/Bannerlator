package com.K1rAQu.Machlator

import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import java.io.File

/**
 * The file of a game's control layouts (files/games/<id>/controls.json). The layouts themselves, their text form and
 * the reading of older versions are ControlModel.kt (ControlProfiles, ControlProfile, ControlElement).
 *
 * The file is written by the game process (editor, in-game panel) and by the launcher; each side loads it when it
 * needs it and replaces it atomically (write + rename).
 */
object ControlStore {
    private fun file(ctx: Context): File = File(GameLibrary.currentDir(ctx), "controls.json")

    /**
     * The game's layouts; the first time, the two built-in ones: "Gamepad", and "Keyboard and mouse" from the template
     * of the game's profile when there is one (Cyberpunk 2077's touch scheme) or the general one.
     *
     * A file of an older version is read as it is (ControlMigration) and kept beside the new one as
     * controls.v<N>.json the first time it is replaced, so nothing a player made can be lost to a format change. A
     * file that cannot be read at all is kept as controls.broken.json before the built-in layouts take its place.
     */
    fun load(ctx: Context): ControlProfiles {
        val f = file(ctx)
        if (f.isFile) {
            val text = try { f.readText() } catch (_: Exception) { null }
            val read = text?.let { ControlProfiles.parse(it) }
            if (read != null) return read
            if (text != null && text.isNotBlank()) runCatching { File(f.parentFile, "controls.broken.json").writeText(text) }
        }
        // Builds before the layouts kept the choice "gamepad / touch" in the live settings.
        val touch = LiveSettings.load(ctx).controlScheme == LiveSettings.SCHEME_TOUCH
        return ControlProfiles.defaults(ControlTemplates.kbmTemplateFor(GameLibrary.current?.profileId ?: ""), touch)
    }

    fun save(ctx: Context, profiles: ControlProfiles) {
        val target = file(ctx)
        // The file this list was read from had another format: keep it once, under its version.
        if (profiles.loadedVersion != ControlProfiles.VERSION && target.isFile) {
            val backup = File(target.parentFile, "controls.v${profiles.loadedVersion}.json")
            if (!backup.exists()) runCatching { target.copyTo(backup) }
        }
        val tmp = File(target.parentFile, target.name + ".tmp")
        try {
            tmp.writeText(profiles.serialize())
            if (!tmp.renameTo(target)) {
                target.delete()
                tmp.renameTo(target)
            }
            profiles.loadedVersion = ControlProfiles.VERSION
        } catch (_: Exception) {
            tmp.delete()
        }
    }

    /** One layout as JSON text on the clipboard (to paste into another game, or to send to someone). */
    fun copyToClipboard(ctx: Context, profiles: ControlProfiles, p: ControlProfile) {
        val cm = ctx.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        cm.setPrimaryClip(ClipData.newPlainText("Machlator layout", profiles.exportText(p)))
    }

    /** The clipboard's text ("" when it holds none). */
    fun clipboardText(ctx: Context): String {
        val cm = ctx.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
        val clip = try { cm.primaryClip } catch (_: Exception) { null } ?: return ""
        if (clip.itemCount == 0) return ""
        return clip.getItemAt(0).coerceToText(ctx)?.toString() ?: ""
    }
}
