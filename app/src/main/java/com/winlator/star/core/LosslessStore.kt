package com.winlator.star.core

import android.content.Context
import android.util.Log
import androidx.preference.PreferenceManager
import java.io.File
import java.io.RandomAccessFile
import java.security.MessageDigest

/**
 * Keeps the app's copy of Lossless.dll (filesDir/lsfg-vk/Lossless.dll, what LSFG Native reads) in step with the user's
 * own Lossless Scaling from the in-app Steam store (app 993090), wherever the store installed it.
 *
 * [sync] runs at app start, after a store download or update of Lossless Scaling, when the Lossless.dll page opens and
 * before a game starts LSFG Native. A new or changed store copy is taken only after its shader chain has been built
 * into a cache of its own; if that fails the copy in use stays, so an update that changes the DLL cannot switch frame
 * generation off. A DLL the user picked by hand ("manual") is only replaced through Detect ([sync] with force).
 *
 * Nothing here touches [LsfgNative] (which loads the renderer library) unless there is a new copy to check.
 */
object LosslessStore {
    const val APP_ID = 993090
    private const val TAG = "LosslessStore"
    private const val DLL_NAME = "Lossless.dll"
    const val PREF_SOURCE = "lsfg_dll_source"          // "store" | "manual"
    private const val PREF_STAMP = "lsfg_store_stamp"   // the store copy last taken or matched: path|size|mtime
    private const val PREF_REFUSED = "lsfg_store_refused" // a store copy that failed the check: path|size|mtime
    private const val PREF_REFUSED_WHY = "lsfg_store_refused_status"
    private const val PREF_VERSION = "lsfg_dll_version"  // "size|mtime|version" of the app's copy
    private const val PREF_REMOVED = "lsfg_store_removed" // the store copy in place when the user removed the app's copy
    private const val PREF_KEPT = "lsfg_store_kept"       // path|size|mtime|version of a store copy passed over for the one in use

    /** KEPT_BETTER: the store copy runs the same frame generation but lacks the precompiled shaders the copy in use has. */
    enum class Result { NOT_FOUND, UNCHANGED, KEPT_MANUAL, KEPT_BETTER, TAKEN, REFUSED, FAILED }

    private val lock = Any()

    /** The app's copy, the one LSFG Native and the lsfg-vk layer read. */
    fun appDll(ctx: Context) = File(ctx.filesDir, "lsfg-vk/$DLL_NAME")

    private fun appCache(ctx: Context) = File(ctx.filesDir, "lsfg-native/shaders.cache")

    fun hasAppDll(ctx: Context): Boolean = appDll(ctx).let { it.isFile && it.length() > 0 }

    /**
     * The newest Lossless.dll a store install of Lossless Scaling left: the folder the store recorded for the app (Games
     * folder, SD card or the app's own library), then the app's own library as older builds used it.
     */
    fun findStoreDll(ctx: Context): File? {
        val found = ArrayList<File>()
        try {
            val row = com.winlator.star.store.SteamDatabase.getInstance(ctx).getGame(APP_ID)
            val dir = row?.installDir
            if (!dir.isNullOrBlank()) found += File(dir, DLL_NAME)
        } catch (t: Throwable) {
            Log.w(TAG, "store record not readable", t)
        }
        val legacy = File(ctx.filesDir, "imagefs/steam_games")
        if (legacy.isDirectory) {
            legacy.walkTopDown().maxDepth(6)
                .filter { it.isFile && it.name.equals(DLL_NAME, ignoreCase = true) }
                .forEach { found += it }
        }
        return found.filter { it.isFile && it.length() > 0 }.maxByOrNull { it.lastModified() }
    }

    private fun stampOf(f: File) = "${f.absolutePath}|${f.length()}|${f.lastModified()}"

    /** Does the user own Lossless Scaling on the signed-in Steam account (as far as the store has synced)? */
    fun owned(ctx: Context): Boolean = try {
        com.winlator.star.store.SteamDatabase.getInstance(ctx).getLicensedAppIds().contains(APP_ID)
    } catch (_: Throwable) {
        false
    }

    /** Opens Lossless Scaling's page in the in-app Steam store (Install / Buy is there). */
    fun openStorePage(ctx: Context) {
        val i = android.content.Intent(ctx, com.winlator.star.store.SteamGameDetailActivity::class.java)
            .putExtra(com.winlator.star.store.SteamGameDetailActivity.EXTRA_APP_ID, APP_ID)
        if (ctx !is android.app.Activity) i.addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
        ctx.startActivity(i)
    }

    /**
     * Bring the app's copy up to date with the store copy. Blocking (copies the DLL and may build the shader cache,
     * up to a minute on a first build): never on the main thread.
     *
     * @param force take the store copy even over a hand-picked DLL, and retry a copy that failed before (Detect).
     */
    fun sync(ctx: Context, force: Boolean = false): Result = synchronized(lock) {
        val app = ctx.applicationContext
        val prefs = PreferenceManager.getDefaultSharedPreferences(app)
        val dll = appDll(app)
        val have = hasAppDll(app)
        val source = prefs.getString(PREF_SOURCE, null)
        if (have && source == "manual" && !force) return Result.KEPT_MANUAL
        val src = findStoreDll(app) ?: return Result.NOT_FOUND
        val stamp = stampOf(src)
        if (have && stamp == prefs.getString(PREF_STAMP, null)) return Result.UNCHANGED
        if (!force && stamp == prefs.getString(PREF_REFUSED, null)) return Result.REFUSED
        if (!have && !force && stamp == prefs.getString(PREF_REMOVED, null)) return Result.NOT_FOUND
        try {
            if (have && sameContent(src, dll)) {
                prefs.edit().putString(PREF_STAMP, stamp).putString(PREF_SOURCE, "store").remove(PREF_REFUSED).apply()
                if (version(app) == null) rememberVersion(app)
                Log.i(TAG, "store copy $src is the one in use")
                return Result.UNCHANGED
            }
            // Lossless Scaling 3.2.x carries its own precompiled SPIR-V of the chain; 3.3 dropped it and keeps the same
            // DXBC chain (checked 12-19: all 25 modules byte-identical 3.2.2 vs 3.3). Keep the copy in use while the frame
            // generation is the same; a store copy with different shaders, or one with precompiled shaders, is taken. The
            // fingerprint includes the LSFG 4 shaders when a DLL has them, so 3.3 (which adds LSFG 4) is taken over 3.2.x.
            if (have && LsfgNative.hasPrecompiled(dll) && !LsfgNative.hasPrecompiled(src)) {
                val inUse = LsfgNative.chainFingerprint(dll)
                if (inUse != 0L && inUse == LsfgNative.chainFingerprint(src)) {
                    val v = readFileVersion(src) ?: "?"
                    prefs.edit().putString(PREF_STAMP, stamp).putString(PREF_KEPT, "$stamp|$v").remove(PREF_REFUSED).apply()
                    if (version(app) == null) rememberVersion(app)
                    Log.i(TAG, "store copy $src ($v) has the same frame generation without precompiled shaders; the copy in use (${version(app) ?: "?"}) stays")
                    return Result.KEPT_BETTER
                }
            }
            dll.parentFile?.mkdirs()
            val staged = File(dll.parentFile, "$DLL_NAME.new")
            src.inputStream().use { input -> staged.outputStream().use { input.copyTo(it) } }
            val cache = appCache(app)
            cache.parentFile?.mkdirs()
            val stagedCache = File(cache.parentFile, cache.name + ".new")
            val started = System.currentTimeMillis()
            val status = LsfgNative.buildCacheInto(staged, stagedCache)
            if (status != LsfgNative.STATUS_OK) {
                staged.delete()
                stagedCache.delete()
                prefs.edit().putString(PREF_REFUSED, stamp).putInt(PREF_REFUSED_WHY, status).apply()
                Log.w(TAG, "store copy $src not taken: ${LsfgNative.statusName(status)}" + if (have) " (the copy in use stays)" else "")
                return Result.REFUSED
            }
            if (!staged.renameTo(dll) || !stagedCache.renameTo(cache)) {
                staged.delete()
                stagedCache.delete()
                Log.e(TAG, "could not move the checked copy into place")
                return Result.FAILED
            }
            prefs.edit().putString(PREF_STAMP, stamp).putString(PREF_SOURCE, "store")
                .remove(PREF_REFUSED).remove(PREF_REMOVED).remove(PREF_KEPT).apply()
            rememberVersion(app)
            Log.i(TAG, "took $src (${src.length()} bytes, version ${version(app) ?: "?"}), shaders built in " +
                (System.currentTimeMillis() - started) + " ms")
            Result.TAKEN
        } catch (t: Throwable) {
            Log.e(TAG, "store copy $src not taken", t)
            Result.FAILED
        }
    }

    /** A store copy that could not be used and why ([LsfgNative] status), or null. Only while that copy is still the newest. */
    fun refusedStatus(ctx: Context): Int? {
        val prefs = PreferenceManager.getDefaultSharedPreferences(ctx)
        val refused = prefs.getString(PREF_REFUSED, null) ?: return null
        val src = findStoreDll(ctx) ?: return null
        return if (stampOf(src) == refused) prefs.getInt(PREF_REFUSED_WHY, -1) else null
    }

    /** The version of a newer store copy passed over for the one in use (same frame generation), or null. */
    fun keptOverVersion(ctx: Context): String? {
        val kept = PreferenceManager.getDefaultSharedPreferences(ctx).getString(PREF_KEPT, null) ?: return null
        val src = findStoreDll(ctx) ?: return null
        val stamp = stampOf(src)
        return if (kept.startsWith("$stamp|")) kept.substring(stamp.length + 1) else null
    }

    /** A hand-picked DLL was just copied in. */
    fun markManual(ctx: Context) {
        PreferenceManager.getDefaultSharedPreferences(ctx).edit().putString(PREF_SOURCE, "manual").remove(PREF_STAMP).remove(PREF_KEPT).apply()
    }

    /** The user removed the app's copy and its cache: the store copy there now is not taken back by itself. */
    fun forget(ctx: Context) {
        val removed = findStoreDll(ctx)?.let { stampOf(it) }
        val edit = PreferenceManager.getDefaultSharedPreferences(ctx).edit()
            .remove(PREF_SOURCE).remove(PREF_STAMP).remove(PREF_VERSION).remove(PREF_KEPT)
        if (removed != null) edit.putString(PREF_REMOVED, removed) else edit.remove(PREF_REMOVED)
        edit.apply()
    }

    /** The app's copy's file version (e.g. "3.3.0.0"), as last read; null when not read yet or not there. */
    fun version(ctx: Context): String? {
        val dll = appDll(ctx)
        if (!dll.isFile) return null
        val v = PreferenceManager.getDefaultSharedPreferences(ctx).getString(PREF_VERSION, null) ?: return null
        val parts = v.split('|')
        return if (parts.size == 3 && parts[0] == dll.length().toString() && parts[1] == dll.lastModified().toString()) parts[2] else null
    }

    /** Read and keep the app's copy's file version. Reads the whole DLL: not on the main thread. */
    fun rememberVersion(ctx: Context) {
        val dll = appDll(ctx)
        if (!dll.isFile) return
        val v = readFileVersion(dll) ?: return
        PreferenceManager.getDefaultSharedPreferences(ctx).edit()
            .putString(PREF_VERSION, "${dll.length()}|${dll.lastModified()}|$v").apply()
    }

    /** The FileVersion of a Windows DLL: the VS_FIXEDFILEINFO block of its version resource (signature 0xFEEF04BD). */
    internal fun readFileVersion(f: File): String? = try {
        val bytes = RandomAccessFile(f, "r").use { r -> ByteArray(r.length().toInt()).also { r.readFully(it) } }
        var at = -1
        var i = 0
        while (i + 16 <= bytes.size) {
            if (bytes[i] == 0xBD.toByte() && bytes[i + 1] == 0x04.toByte() && bytes[i + 2] == 0xEF.toByte() && bytes[i + 3] == 0xFE.toByte() &&
                bytes[i + 6] == 0x01.toByte() && bytes[i + 7] == 0x00.toByte()) { at = i; break }
            i++
        }
        if (at < 0) null else {
            fun u32(o: Int) = (bytes[o].toInt() and 0xff) or ((bytes[o + 1].toInt() and 0xff) shl 8) or
                ((bytes[o + 2].toInt() and 0xff) shl 16) or ((bytes[o + 3].toInt() and 0xff) shl 24)
            val ms = u32(at + 8)
            val ls = u32(at + 12)
            "${ms ushr 16}.${ms and 0xffff}.${ls ushr 16}.${ls and 0xffff}"
        }
    } catch (_: Throwable) {
        null
    }

    private fun sameContent(a: File, b: File): Boolean = a.length() == b.length() && sha256(a).contentEquals(sha256(b))

    private fun sha256(f: File): ByteArray {
        val md = MessageDigest.getInstance("SHA-256")
        f.inputStream().use { input ->
            val buf = ByteArray(1 shl 16)
            while (true) {
                val n = input.read(buf)
                if (n < 0) break
                md.update(buf, 0, n)
            }
        }
        return md.digest()
    }
}
