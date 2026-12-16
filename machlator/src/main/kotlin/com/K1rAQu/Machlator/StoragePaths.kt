package com.K1rAQu.Machlator

import java.io.File

/**
 * Storage volumes as paths, without Android classes (tests/test_library/run_storage_paths_test.py); what the phone
 * itself says about its volumes is asked in [StorageVolumes].
 *
 * Where a volume's files are (AOSP vold, StorageManagerService):
 *  - the phone's own storage: /storage/emulated/<user>;
 *  - a memory card, "visible to apps": /storage/<id>;
 *  - a USB drive, as a rule not "visible": only where it is mounted, /mnt/media_rw/<id>. An app with all-files access
 *    is in the external_storage group, which may read and write there.
 * <id> is the file system's own: "1A2B-3C4D" for FAT and exFAT, 16 digits without a dash for NTFS (user report,
 * 2026-12-10: B8D8101ED80FDA10, refused until then because only the first form was known), a whole UUID for ext4/f2fs.
 */
object StoragePaths {
    const val USB_ROOT = "/mnt/media_rw"
    /** Starts the message of a download whose drive is not connected ([StoreDownload], put in words by [StoreJob]). */
    const val NOT_CONNECTED = "the drive is not connected: "

    private val VOLUME_ID = Regex("[0-9A-Za-z][0-9A-Za-z_-]*")

    /** "<volume>:<path inside>" of a document id, or null when it is not of that form or its path climbs out ("..") . */
    fun split(docId: String): Pair<String, String>? {
        val colon = docId.indexOf(':')
        if (colon <= 0) return null
        val rest = docId.substring(colon + 1)
        if (rest.split('/').any { it == ".." }) return null
        return docId.substring(0, colon) to rest
    }

    /**
     * The paths the document [docId] may have, the likeliest first. [mounted]: the folders of the phone's volumes by
     * id, as the system gives them. Nothing is looked at here: which of them works is found out by trying.
     */
    fun candidates(docId: String, mounted: List<Pair<String, String>>): List<String> {
        val (volume, rest) = split(docId) ?: return emptyList()
        if (volume == "raw") return if (rest.startsWith("/")) listOf(rest) else emptyList()
        val roots = when {
            volume == "primary" -> listOf("/storage/emulated/0")
            !VOLUME_ID.matches(volume) -> return emptyList()
            else -> mounted.filter { it.first.equals(volume, ignoreCase = true) }.map { it.second } +
                "/storage/$volume" + "$USB_ROOT/$volume"
        }
        return roots.map { "${it.trimEnd('/')}/${rest.trim('/')}".trimEnd('/') }.distinct()
    }

    /** The volume a path lies on: /storage/emulated/<user>, /storage/<id> or /mnt/media_rw/<id>; null elsewhere. */
    fun volumeRoot(path: String): String? {
        Regex("^/storage/emulated/\\d+(?=/|$)").find(path)?.let { return it.value }
        Regex("^/storage/[^/]+(?=/|$)").find(path)?.let { return it.value.takeIf { v -> v != "/storage/self" && v != "/storage/emulated" } }
        return Regex("^$USB_ROOT/[^/]+(?=/|$)").find(path)?.value
    }

    /**
     * How the system mounted the volume of [path] (device, mount point, file system and the start of its options, from
     * /proc/mounts), for the log: which driver reads and writes a USB drive (NTFS on a phone may be one of several) is
     * not known otherwise. "unknown" where it cannot be read (the PC tests).
     */
    fun mountsOf(path: String): String = runCatching {
        val id = volumeRoot(path)?.substringAfterLast('/') ?: return@runCatching "unknown"
        File("/proc/mounts").readLines().filter { line -> line.split(' ').getOrNull(1)?.endsWith("/$id") == true }
            .take(4).joinToString(" | ") { line -> line.split(' ').let { p -> "${p[0]} ${p[1]} ${p.getOrNull(2)} ${p.getOrNull(3)?.take(120)}" } }
            .ifEmpty { "not listed" }
    }.getOrDefault("unknown")

    /**
     * The same file where the system mounted the volume itself (/mnt/media_rw/<id>), for a path that goes through the
     * layer over shared storage (/storage/<id>); null for any other path.
     */
    fun mountPath(path: String): String? {
        val root = volumeRoot(path) ?: return null
        if (!root.startsWith("/storage/") || root.startsWith("/storage/emulated/")) return null
        return USB_ROOT + "/" + root.removePrefix("/storage/") + path.removePrefix(root)
    }

    /** Whether [path] lies on a volume that can be taken out (a memory card, a USB drive). */
    fun removable(path: String): Boolean = volumeRoot(path)?.startsWith("/storage/emulated/") == false

    /**
     * The volume of [path] when it can be taken out and is not there now; null when it is there or cannot be taken
     * out. A mount point may be left behind empty and closed: a volume whose top folder cannot be listed is not there.
     */
    fun missingVolume(path: String, listable: (String) -> Boolean = { File(it).list() != null }): String? =
        if (removable(path)) volumeRoot(path)?.takeIf { !listable(it) } else null
}
