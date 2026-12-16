package com.K1rAQu.Machlator

import android.content.ContentProvider
import android.content.ContentValues
import android.content.Context
import android.database.Cursor
import android.database.MatrixCursor
import android.net.Uri
import android.os.ParcelFileDescriptor
import android.provider.OpenableColumns
import java.io.File
import java.io.FileNotFoundException

class LogFileProvider : ContentProvider() {
    companion object {
        /**
         * "<package>.logs": the manifest declares the same string. It follows the package because the APK is also
         * built under a second package name (tools/build_apk.py, VARIANTS), and two installed apps cannot share a
         * provider authority.
         */
        fun authority(ctx: Context): String = ctx.packageName + ".logs"

        fun uriForLogFile(ctx: Context, file: File): Uri =
            Uri.Builder()
                .scheme("content")
                .authority(authority(ctx))
                .appendPath(file.name)
                .build()
    }

    private fun resolveSafeLogFile(uri: Uri): File {
        val ctx = context ?: throw FileNotFoundException("No context")
        val name = uri.lastPathSegment?.takeIf { !it.contains('/') && !it.contains("..") }
            ?: throw FileNotFoundException("Invalid log URI: $uri")

        val fallback = File(File(ctx.getExternalFilesDir(null) ?: ctx.filesDir, "logs"), name)
        // The launcher's own log (StoreLog) is only ever in the app's folder: no game's folder is looked at for it
        // (looking makes that game's logs folder when it is not there).
        if (StoreLog.isLogName(name)) {
            if (fallback.exists() && fallback.isFile) return fallback
            throw FileNotFoundException("Log not found: $name")
        }

        val primary = File(LogStorage.getLogsDir(ctx), name)
        if (primary.exists() && primary.isFile) return primary

        if (fallback.exists() && fallback.isFile) return fallback

        throw FileNotFoundException("Log not found: $name")
    }

    override fun onCreate(): Boolean = true

    override fun getType(uri: Uri): String = "text/plain"

    override fun openFile(uri: Uri, mode: String): ParcelFileDescriptor {
        val file = resolveSafeLogFile(uri)
        return ParcelFileDescriptor.open(file, ParcelFileDescriptor.MODE_READ_ONLY)
    }

    override fun query(
        uri: Uri,
        projection: Array<out String>?,
        selection: String?,
        selectionArgs: Array<out String>?,
        sortOrder: String?,
    ): Cursor {
        val file = resolveSafeLogFile(uri)
        val cols = projection ?: arrayOf(OpenableColumns.DISPLAY_NAME, OpenableColumns.SIZE)
        val cursor = MatrixCursor(cols, 1)
        val row = Array<Any?>(cols.size) { i ->
            when (cols[i]) {
                OpenableColumns.DISPLAY_NAME -> file.name
                OpenableColumns.SIZE -> file.length()
                else -> null
            }
        }
        cursor.addRow(row)
        return cursor
    }

    override fun insert(uri: Uri, values: ContentValues?): Uri? = null
    override fun delete(uri: Uri, selection: String?, selectionArgs: Array<out String>?): Int = 0
    override fun update(
        uri: Uri,
        values: ContentValues?,
        selection: String?,
        selectionArgs: Array<out String>?,
    ): Int = 0
}
