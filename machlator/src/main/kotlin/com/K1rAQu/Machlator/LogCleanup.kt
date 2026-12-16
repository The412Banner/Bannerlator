package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * "Delete all logs" (launcher settings: every game's; a game's screen: that game's). Only what Machlator itself writes,
 * matched by name, and only directly inside a "logs" folder:
 *  - <game folder>/logs/ of each game: machlator_<stamp>.log, the shader dumps machlator_<stamp>_shaders/ (a run's
 *    crash_*.spv go there too) and the command file machlator_probe;
 *  - Android/data/<package>/files/logs/ (the logs when there is no all-files access, and the store's store_<date>.log).
 * Kept: the setting files the runtime reads from the same folder (machlator_game_args.txt, machlator_cvars.txt,
 * machlator_breadcrumbs_next_run), every file of another name, the games' files, saves and shader / pipeline caches.
 * While a game runs (the ":game" process) the log of each game's last start and its dump folder are skipped: one of
 * them is being written.
 */
object LogCleanup {
    class Item(val file: File, val bytes: Long, val files: Int)
    class Scan(val items: List<Item>, val skipped: List<File>) {
        val bytes: Long get() = items.sumOf { it.bytes }
        val files: Int get() = items.sumOf { it.files }
    }
    class Result(val files: Int, val bytes: Long, val failed: Int, val skipped: Int)

    private val LOG = Regex("machlator_\\d{8}_\\d{6}\\.log")
    private val DUMP = Regex("machlator_\\d{8}_\\d{6}_shaders")
    private val STORE = Regex("store_\\d{8}\\.log")
    private const val PROBE = "machlator_probe"

    /** The app's own log folder (no all-files access; the store's log). */
    private fun appLogsDir(ctx: Context): File = File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, LogStorage.LOG_SUBDIR)

    /** <game folder>/logs of a game, when it exists. Never created here. */
    private fun gameLogsDir(ctx: Context, e: GameEntry): File? =
        (if (e.isNet) LogStorage.netLogsDir(ctx, e)
         else e.dataRoot.takeIf { it.isNotEmpty() }?.let { File(it, LogStorage.LOG_SUBDIR) })?.takeIf { it.isDirectory }

    /** `game` = null: every game of the library and the app's own folder; otherwise that game's folder only. */
    fun scan(ctx: Context, game: GameEntry?, gameRunning: Boolean): Scan {
        val games = if (game != null) listOf(game) else GameLibrary.load(ctx)
        val dirs = LinkedHashSet<File>()
        games.mapNotNullTo(dirs) { gameLogsDir(ctx, it)?.canonicalFileOrSelf() }
        if (game == null) appLogsDir(ctx).takeIf { it.isDirectory }?.let { dirs += it.canonicalFileOrSelf() }

        // The log a running game writes: the last start's log of each game (its own settings remember it).
        val busy = HashSet<String>()
        if (gameRunning) {
            for (g in GameLibrary.load(ctx)) {
                val p = ctx.getSharedPreferences(GameLibrary.prefsName(g.id), Context.MODE_PRIVATE)
                    .getString(LogStorage.KEY_LAST_LOG, null) ?: continue
                val f = File(p).canonicalFileOrSelf()
                busy += f.path
                busy += File(f.parentFile, f.name.removeSuffix(".log") + "_shaders").path
            }
        }

        val items = ArrayList<Item>()
        val skipped = ArrayList<File>()
        for (d in dirs) {
            for (f in d.listFiles().orEmpty()) {
                val n = f.name
                val ours = when {
                    f.isFile -> LOG.matches(n) || n == PROBE || STORE.matches(n)
                    f.isDirectory -> DUMP.matches(n)
                    else -> false
                }
                if (!ours) continue
                if (f.canonicalFileOrSelf().path in busy) {
                    if (f.exists()) skipped += f
                    continue
                }
                if (f.isFile) {
                    items += Item(f, f.length(), 1)
                } else {
                    val inside = f.walkTopDown().filter { it.isFile }.toList()
                    items += Item(f, inside.sumOf { it.length() }, inside.size)
                }
            }
        }
        return Scan(items, skipped)
    }

    fun delete(ctx: Context, scan: Scan): Result {
        val appDir = appLogsDir(ctx).canonicalFileOrSelf()
        var files = 0
        var bytes = 0L
        var failed = 0
        for (it in scan.items) {
            if (it.file.isDirectory) {
                for (f in it.file.walkBottomUp()) {
                    val len = if (f.isFile) f.length() else 0L
                    val wasFile = f.isFile
                    if (f.delete()) {
                        if (wasFile) { files++; bytes += len }
                    } else failed++
                }
            } else {
                val len = it.file.length()
                if (it.file.delete()) { files++; bytes += len } else failed++
            }
        }
        // An emptied logs folder of a game goes too; one that still holds anything (another file, a setting) stays,
        // and so does the app's own (the store's log keeps writing there).
        scan.items.mapNotNull { it.file.parentFile?.canonicalFileOrSelf() }.toSet().forEach { d ->
            if (d != appDir && d.name == LogStorage.LOG_SUBDIR && d.listFiles()?.isEmpty() == true) d.delete()
        }
        return Result(files, bytes, failed, scan.skipped.size)
    }

    /**
     * The button's flow: counts off the UI thread, asks "Delete N files, X MB?", deletes off the UI thread, then
     * "Deleted N files, X MB freed" (and what was skipped). [onDone] runs on the UI thread after a deletion.
     */
    fun confirmAndDelete(activity: android.app.Activity, game: GameEntry?, gameRunning: Boolean, onDone: () -> Unit = {}) {
        val app = activity.applicationContext
        Thread {
            val scan = runCatching { scan(app, game, gameRunning) }.getOrElse { Scan(emptyList(), emptyList()) }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                val busyNote = if (scan.skipped.isEmpty()) "" else tr(
                    "\n\nThe game is running: the log being written (${scan.skipped.joinToString { it.name }}) stays.",
                    "\n\nИгра запущена: лог, который сейчас пишется (${scan.skipped.joinToString { it.name }}), останется.",
                    "\n\nГру запущено: лог, який зараз пишеться (${scan.skipped.joinToString { it.name }}), залишиться.")
                if (scan.items.isEmpty()) {
                    android.app.AlertDialog.Builder(activity)
                        .setTitle(tr("No logs to delete", "Удалять нечего", "Видаляти нічого"))
                        .setMessage(tr("Machlator's logs and shader dumps were not found.", "Логи и дампы шейдеров Machlator не найдены.",
                            "Логи й дампи шейдерів Machlator не знайдено.") + busyNote)
                        .setPositiveButton("OK", null)
                        .show()
                    return@runOnUiThread
                }
                val where = if (game != null) tr("of ${game.name}", "игры ${game.name}", "гри ${game.name}") else tr("of all games", "всех игр", "усіх ігор")
                android.app.AlertDialog.Builder(activity)
                    .setTitle(tr("Delete ", "Удалить ", "Видалити ") + filesText(scan.files) + ", " + sizeText(scan.bytes) + "?")
                    .setMessage(tr("Machlator's logs and shader dumps $where. The games' files, saves, settings and shader caches stay.",
                        "Логи и дампы шейдеров Machlator $where. Файлы игр, сохранения, настройки и кэши шейдеров не трогаются.",
                        "Логи й дампи шейдерів Machlator $where. Файли ігор, збереження, налаштування і кеші шейдерів не " +
                        "чіпаються.") + busyNote)
                    .setPositiveButton(tr("Yes", "Да", "Так")) { _, _ ->
                        Thread {
                            val r = delete(app, scan)
                            activity.runOnUiThread {
                                var msg = tr("Deleted: ", "Удалено: ", "Видалено: ") + filesText(r.files) + tr(", ${sizeText(r.bytes)} freed", ", освобождено ${sizeText(r.bytes)}",
                                    ", звільнено ${sizeText(r.bytes)}")
                                if (r.failed > 0) msg += tr(" · ${r.failed} not deleted", " · не удалось удалить: ${r.failed}",
                                    " · не вдалося видалити: ${r.failed}")
                                if (r.skipped > 0) msg += tr(" · the running game's log kept", " · лог запущенной игры оставлен",
                                    " · лог запущеної гри залишено")
                                android.widget.Toast.makeText(activity, msg, android.widget.Toast.LENGTH_LONG).show()
                                if (!activity.isFinishing && !activity.isDestroyed) onDone()
                            }
                        }.start()
                    }
                    .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                    .show()
            }
        }.start()
    }

    private fun File.canonicalFileOrSelf(): File = runCatching { canonicalFile }.getOrDefault(absoluteFile)
}
