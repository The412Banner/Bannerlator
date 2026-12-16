package com.K1rAQu.Machlator

import android.content.Context
import android.database.Cursor
import android.database.MatrixCursor
import android.os.CancellationSignal
import android.os.Handler
import android.os.Looper
import android.os.ParcelFileDescriptor
import android.os.StatFs
import android.provider.DocumentsContract
import android.provider.DocumentsContract.Document
import android.provider.DocumentsContract.Root
import android.provider.DocumentsProvider
import android.webkit.MimeTypeMap
import java.io.File
import java.io.FileNotFoundException
import java.util.Locale

/**
 * The games' saves in the system's Files app (2026-12-08): a root "Machlator" with one folder per game of the
 * library, each showing that game's HOME (files/games/<id>/data/home: ~/Library/Application Support, ~/Documents and
 * the like of the macOS game). Files can be copied out and in, created, renamed and deleted there.
 *
 * What may be named and what is hidden is decided in [SavesTree] (no caches, logs, keychain, cookies or token files;
 * nothing outside a HOME; no links out of it). While the game process runs, writes are refused: the running game
 * would overwrite a changed file or read a half-copied one.
 */
class SavesDocumentsProvider : DocumentsProvider() {
    companion object {
        /** "<package>.saves": the manifest declares the same (tools/build_apk.py rewrites it for another package). */
        fun authority(ctx: Context): String = ctx.packageName + ".saves"

        /**
         * The Files app shows the free space of the volume under the root (0.2.27): a summary would replace that line
         * ("Game saves" stood there up to 0.2.26), so there is none. The numbers are those of the volume of the games'
         * HOME folders (files/games); [notifyRoots] makes the Files app read them again after saves change.
         */
        private val ROOT_COLS = arrayOf(Root.COLUMN_ROOT_ID, Root.COLUMN_FLAGS, Root.COLUMN_ICON, Root.COLUMN_TITLE,
            Root.COLUMN_DOCUMENT_ID, Root.COLUMN_AVAILABLE_BYTES, Root.COLUMN_CAPACITY_BYTES)

        /** Free and total bytes of the volume that holds [dir] (the nearest existing folder up from it). */
        fun volumeSpace(dir: File): Pair<Long, Long> {
            var d: File? = dir
            while (d != null && !d.exists()) d = d.parentFile
            val at = d ?: return 0L to 0L
            return runCatching { StatFs(at.path).let { it.availableBytes to it.totalBytes } }
                .getOrDefault(at.usableSpace to at.totalSpace)
        }

        /** The root's numbers changed (saves imported, restored or deleted; a game removed). */
        fun notifyRoots(ctx: Context) {
            runCatching { ctx.contentResolver.notifyChange(DocumentsContract.buildRootsUri(authority(ctx)), null, 0) }
        }
        private val DOC_COLS = arrayOf(Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME, Document.COLUMN_MIME_TYPE,
            Document.COLUMN_FLAGS, Document.COLUMN_SIZE, Document.COLUMN_LAST_MODIFIED)
    }

    private lateinit var appCtx: Context
    private val gamesDir get() = File(appCtx.filesDir, "games")

    override fun onCreate(): Boolean {
        appCtx = context!!.applicationContext
        L10n.load(appCtx)
        return true
    }

    private fun auth() = authority(appCtx)

    /** The launcher's label: "Machlator", or the one of a variant installed beside it ("Machlator LD"). */
    private fun appName(): String = appCtx.applicationInfo.loadLabel(appCtx.packageManager).toString()

    override fun queryRoots(projection: Array<out String>?): Cursor {
        val c = MatrixCursor(projection ?: ROOT_COLS)
        val (free, total) = volumeSpace(gamesDir)
        // MatrixCursor.RowBuilder.add(column, value) ignores columns the projection does not ask for.
        c.newRow()
            .add(Root.COLUMN_ROOT_ID, SavesTree.ROOT_ID)
            .add(Root.COLUMN_FLAGS, Root.FLAG_SUPPORTS_CREATE or Root.FLAG_SUPPORTS_IS_CHILD or Root.FLAG_LOCAL_ONLY)
            .add(Root.COLUMN_ICON, appCtx.applicationInfo.icon)
            .add(Root.COLUMN_TITLE, appName())
            .add(Root.COLUMN_DOCUMENT_ID, SavesTree.ROOT_ID)
            .add(Root.COLUMN_AVAILABLE_BYTES, free)
            .add(Root.COLUMN_CAPACITY_BYTES, total)
        return c
    }

    /** The games of the library, by folder key (bundle id made safe) -> the name shown. */
    private fun games(): Map<String, String> =
        GameLibrary.load(appCtx).associate { GameLibrary.safeId(it.id) to it.name.ifBlank { it.id } }

    private fun node(docId: String): SavesTree.Node {
        val n = SavesTree.resolve(gamesDir, docId) ?: throw FileNotFoundException("No such document: $docId")
        if (n.key !in games()) throw FileNotFoundException("No such game: ${n.key}")
        return n
    }

    private fun mimeOf(f: File): String {
        if (f.isDirectory) return Document.MIME_TYPE_DIR
        val ext = f.name.substringAfterLast('.', "").lowercase(Locale.ROOT)
        return MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext) ?: "application/octet-stream"
    }

    private fun addRoot(c: MatrixCursor) {
        c.newRow()
            .add(Document.COLUMN_DOCUMENT_ID, SavesTree.ROOT_ID)
            .add(Document.COLUMN_DISPLAY_NAME, appName())
            .add(Document.COLUMN_MIME_TYPE, Document.MIME_TYPE_DIR)
            .add(Document.COLUMN_FLAGS, 0)
            .add(Document.COLUMN_SIZE, null)
            .add(Document.COLUMN_LAST_MODIFIED, null)
    }

    private fun addNode(c: MatrixCursor, n: SavesTree.Node, title: String?) {
        val dir = n.isGameFolder || n.file.isDirectory
        var flags = if (dir) Document.FLAG_DIR_SUPPORTS_CREATE else Document.FLAG_SUPPORTS_WRITE
        if (!n.isGameFolder) flags = flags or Document.FLAG_SUPPORTS_DELETE or Document.FLAG_SUPPORTS_RENAME
        c.newRow()
            .add(Document.COLUMN_DOCUMENT_ID, n.id)
            .add(Document.COLUMN_DISPLAY_NAME, if (n.isGameFolder) title ?: n.key else n.file.name)
            .add(Document.COLUMN_MIME_TYPE, if (dir) Document.MIME_TYPE_DIR else mimeOf(n.file))
            .add(Document.COLUMN_FLAGS, flags)
            .add(Document.COLUMN_SIZE, if (dir) null else n.file.length())
            .add(Document.COLUMN_LAST_MODIFIED, n.file.lastModified().takeIf { it > 0 })
    }

    override fun queryDocument(documentId: String, projection: Array<out String>?): Cursor {
        val c = MatrixCursor(projection ?: DOC_COLS)
        if (documentId == SavesTree.ROOT_ID) {
            addRoot(c)
        } else {
            val n = node(documentId)
            if (!n.isGameFolder && !n.file.exists()) throw FileNotFoundException("No such document: $documentId")
            addNode(c, n, games()[n.key])
        }
        return c
    }

    override fun queryChildDocuments(parentDocumentId: String, projection: Array<out String>?, sortOrder: String?): Cursor {
        val c = MatrixCursor(projection ?: DOC_COLS)
        if (parentDocumentId == SavesTree.ROOT_ID) {
            for ((key, title) in games().entries.sortedBy { it.value.lowercase() }) {
                SavesTree.resolve(gamesDir, key)?.let { addNode(c, it, title) }
            }
        } else {
            val n = node(parentDocumentId)
            if (n.isGameFolder) n.file.mkdirs()
            for (child in SavesTree.children(n)) addNode(c, child, null)
        }
        c.setNotificationUri(appCtx.contentResolver, DocumentsContract.buildChildDocumentsUri(auth(), parentDocumentId))
        return c
    }

    override fun isChildDocument(parentDocumentId: String, documentId: String): Boolean =
        SavesTree.isChild(parentDocumentId, documentId)

    /** Writes are refused while the game process runs (its files would change under it). */
    private fun ensureGameStopped() {
        if (SavesUi.gameRunning(appCtx)) {
            throw IllegalStateException(tr("Close the game first: files cannot be changed while it runs",
                "Сначала закройте игру: пока она запущена, файлы менять нельзя",
                "Спочатку закрийте гру: поки її запущено, файли змінювати не можна"))
        }
    }

    private fun notifyChildren(parentId: String) {
        appCtx.contentResolver.notifyChange(DocumentsContract.buildChildDocumentsUri(auth(), parentId), null, 0)
        notifyRoots(appCtx)  // the free space changed too
    }

    override fun openDocument(documentId: String, mode: String, signal: CancellationSignal?): ParcelFileDescriptor {
        val n = node(documentId)
        if (n.isGameFolder || n.file.isDirectory) throw FileNotFoundException("A folder: $documentId")
        val writing = mode.any { it == 'w' || it == 'a' || it == 't' }
        if (!writing) return ParcelFileDescriptor.open(n.file, ParcelFileDescriptor.MODE_READ_ONLY)
        ensureGameStopped()
        val parent = SavesTree.parentId(documentId)
        return ParcelFileDescriptor.open(n.file, ParcelFileDescriptor.parseMode(mode), Handler(Looper.getMainLooper())) {
            notifyChildren(parent)
        }
    }

    override fun createDocument(parentDocumentId: String, mimeType: String, displayName: String): String {
        val parent = node(parentDocumentId)
        if (!(parent.isGameFolder || parent.file.isDirectory)) throw FileNotFoundException("Not a folder: $parentDocumentId")
        ensureGameStopped()
        if (!SavesTree.validName(displayName)) throw IllegalArgumentException("Bad name: $displayName")
        parent.file.mkdirs()
        val dir = mimeType == Document.MIME_TYPE_DIR
        val name = SavesTree.freeName(parent.file, displayName)
        val rel = if (parent.rel.isEmpty()) name else "${parent.rel}/$name"
        if (SavesTree.isHidden(rel, dir)) {
            throw IllegalArgumentException(tr("This name is reserved for caches, logs or sign-in data: $name",
                "Это имя занято под кэши, логи или данные входа: $name",
                "Цю назву зайнято під кеші, логи або дані входу: $name"))
        }
        val id = SavesTree.childId(parentDocumentId, name)
        val n = SavesTree.resolve(gamesDir, id) ?: throw FileNotFoundException("Bad name: $name")
        val ok = if (dir) n.file.mkdir() else n.file.createNewFile()
        if (!ok) throw FileNotFoundException("Cannot create $name")
        notifyChildren(parentDocumentId)
        return id
    }

    override fun deleteDocument(documentId: String) {
        val n = node(documentId)
        if (n.isGameFolder) throw UnsupportedOperationException("The game's folder itself is not deleted")
        ensureGameStopped()
        val gone = SavesTree.deleteVisible(n)
        notifyChildren(SavesTree.parentId(documentId))
        if (!gone && !n.file.isDirectory) throw FileNotFoundException("Cannot delete ${n.file.name}")
    }

    override fun renameDocument(documentId: String, displayName: String): String {
        val n = node(documentId)
        if (n.isGameFolder) throw UnsupportedOperationException("The game's folder is not renamed")
        ensureGameStopped()
        if (!SavesTree.validName(displayName)) throw IllegalArgumentException("Bad name: $displayName")
        val parentId = SavesTree.parentId(documentId)
        val newId = SavesTree.childId(parentId, displayName)
        if (newId == documentId) return documentId
        val dir = n.file.isDirectory
        val to = SavesTree.resolve(gamesDir, newId)
        if (to == null || SavesTree.isHidden(to.rel, dir)) {
            throw IllegalArgumentException(tr("This name is reserved for caches, logs or sign-in data: $displayName",
                "Это имя занято под кэши, логи или данные входа: $displayName",
                "Цю назву зайнято під кеші, логи або дані входу: $displayName"))
        }
        if (to.file.exists()) throw IllegalStateException(tr("Already exists: $displayName", "Уже есть: $displayName", "Уже є: $displayName"))
        if (dir && SavesTree.containsHidden(n)) {
            throw IllegalStateException(tr("This folder holds caches or sign-in data and is not renamed",
                "В этой папке лежат кэши или данные входа, её не переименовать",
                "У цій папці лежать кеші або дані входу, її не перейменувати"))
        }
        if (!n.file.renameTo(to.file)) throw FileNotFoundException("Cannot rename ${n.file.name}")
        notifyChildren(parentId)
        return newId
    }
}
