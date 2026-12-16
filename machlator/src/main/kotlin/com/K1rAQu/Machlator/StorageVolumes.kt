package com.K1rAQu.Machlator

import android.content.Context
import android.os.storage.StorageManager
import android.system.ErrnoException
import android.system.Os
import android.system.OsConstants
import java.io.File

/** Finds the path of what was chosen in the system's picker by trying the places it may be at ([StoragePaths]). */
object StorageVolumes {
    /** [path]: where it can be read (and written, when any place allows that); null when nowhere. [report]: what was tried. */
    class Found(val path: String?, val report: String)

    fun resolve(ctx: Context, docId: String, folder: Boolean): Found {
        val volumes = runCatching { ctx.getSystemService(StorageManager::class.java).storageVolumes }.getOrDefault(emptyList())
        val mounted = volumes.mapNotNull { v -> v.uuid?.let { id -> v.directory?.let { id to it.path } } }
        val readable = ArrayList<String>()
        val report = ArrayList<String>()
        var writable: String? = null
        for (p in StoragePaths.candidates(docId, mounted)) {
            val why = unreadable(p, folder)
            if (why != null) { report += "$p: $why"; continue }
            readable += p
            if (writes(p)) { writable = p; report += "$p: ok"; break }
            report += "$p: read only"
        }
        val path = writable ?: readable.firstOrNull()
        StoreLog.init(ctx)
        StoreLog.i("MLR_STORE", "storage: $docId -> ${path ?: "no path"} (${report.joinToString("; ")}); volumes: " +
            volumes.joinToString { "${it.uuid ?: "primary"} ${it.state} ${it.directory}" })
        return Found(path, report.joinToString("\n"))
    }

    /** Null when [path] can be read as a folder / a file, else the system's reason. */
    private fun unreadable(path: String, folder: Boolean): String? = try {
        val st = Os.stat(path)
        when {
            folder != OsConstants.S_ISDIR(st.st_mode) -> if (folder) "not a folder" else "not a file"
            folder && File(path).list() == null -> "cannot be listed"
            !folder && !File(path).canRead() -> "cannot be read"
            else -> null
        }
    } catch (e: ErrnoException) {
        "${OsConstants.errnoName(e.errno)} (${Os.strerror(e.errno)})"
    }

    private fun writes(path: String): Boolean = runCatching { Os.access(path, OsConstants.W_OK) }.getOrDefault(false)

    /** Whether the volume of [dir] is mounted for reading only. */
    fun readOnly(dir: File): Boolean = runCatching { Os.statvfs(dir.path).f_flag and 1L /* ST_RDONLY */ != 0L }.getOrDefault(false)
}
