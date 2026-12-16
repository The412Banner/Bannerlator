package com.K1rAQu.Machlator

import android.content.Context
import android.util.Log
import java.io.File
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale

/**
 * The launcher's own log: the stores' and the downloads' lines (MLR_STEAM, MLR_GOG, MLR_STORE), to logcat and to
 * Android/data/<package>/files/logs/store_<date>.log, which adb can read without root. The launcher's settings share
 * these files (LauncherLogUi): a file manager on the phone is not let into that folder.
 *
 * Why the file (0.1.58): a failed Frostpunk 2 download of 2026-12-06 left nothing to read. On the OPPO phone logcat's
 * main buffer is 256 KiB, and the system's own lines pushed the store's out within two minutes.
 */
object StoreLog {
    @Volatile private var dir: File? = null
    private val lock = Any()
    private val day = SimpleDateFormat("yyyyMMdd", Locale.US)
    private val time = SimpleDateFormat("HH:mm:ss.SSS", Locale.US)
    private const val MAX_BYTES = 8L shl 20  // a day's file stops growing here
    private const val KEEP_FILES = 7
    private val NAME = Regex("store_\\d{8}\\.log")

    /** Whether [name] is a file of this log (LogFileProvider finds such a file in this log's folder). */
    fun isLogName(name: String): Boolean = NAME.matches(name)

    /** Any context; the first call picks the folder and drops files older than the last [KEEP_FILES]. */
    fun init(ctx: Context) {
        if (dir != null) return
        val app = ctx.applicationContext ?: ctx
        val d = runCatching { app.getExternalFilesDir("logs") }.getOrNull() ?: return
        synchronized(lock) {
            if (dir != null) return
            dir = d
            runCatching {
                d.listFiles { f -> f.name.startsWith("store_") && f.name.endsWith(".log") }
                    ?.sortedByDescending { it.name }?.drop(KEEP_FILES)?.forEach { it.delete() }
            }
        }
        // What a report needs to be read (a game's log names the same in its first lines): written at each start of a
        // process, and as the first line of every new file ([i]). Up to 0.3.49 this log named neither the version nor
        // the phone.
        val version = runCatching {
            app.packageManager.getPackageInfo(app.packageName, 0).let { "${it.versionName} (${it.longVersionCode})" }
        }.getOrDefault("?")
        val process = runCatching { android.app.Application.getProcessName() }.getOrDefault("?")
        val about = "=== Machlator $version: ${android.os.Build.MANUFACTURER} ${android.os.Build.MODEL}, ${SocNames.brand()}, " +
            "Android ${android.os.Build.VERSION.RELEASE} (API ${android.os.Build.VERSION.SDK_INT}) ==="
        header = about
        i(HEADER_TAG, "$about process $process started")
    }

    /** The line that opens a file: the version and the phone; null until [init]. */
    @Volatile private var header: String? = null
    private const val HEADER_TAG = "MLR_APP"

    /** The files of this log, the newest first (one a day); empty when nothing was written or there is no folder. */
    fun files(ctx: Context): List<File> {
        init(ctx)
        val d = dir ?: return emptyList()
        return runCatching { d.listFiles { f -> f.isFile && NAME.matches(f.name) }?.sortedByDescending { it.name } }.getOrNull().orEmpty()
    }

    fun i(tag: String, line: String) {
        Log.i(tag, line)
        val d = dir ?: return
        synchronized(lock) {
            runCatching {
                val now = Date()
                val f = File(d, "store_${day.format(now)}.log")
                val size = f.length()
                // A new file (a new day, or the logs were deleted in the settings) opens with the version and the phone.
                val first = if (size == 0L && tag != HEADER_TAG) header?.let { "${time.format(now)} $HEADER_TAG $it\n" }.orEmpty() else ""
                if (size < MAX_BYTES) f.appendText("$first${time.format(now)} $tag ${line}\n")
            }
        }
    }
}
