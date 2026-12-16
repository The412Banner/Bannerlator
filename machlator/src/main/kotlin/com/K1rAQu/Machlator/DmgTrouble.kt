package com.K1rAQu.Machlator

/**
 * What stands behind an error of reading or installing a disk image, so that the launcher can say it in words the
 * player can act on (DmgInstallUi); the error's own text follows in the window and is written to the launcher's log.
 * No Android classes here (tests/test_dmg).
 */
enum class DmgTrouble {
    /** The drive answered a read or a write with an input/output error. */
    DRIVE,
    /** The file or the whole drive is not there any more. */
    GONE,
    /** The system does not let the app read or write there. */
    REFUSED,
    ROOM,
    /** The drive's file system cannot hold a file of this size (FAT32: 4 GB). */
    FILE_TOO_LARGE,
    /** Not a disk image, or its end is missing: the copy was cut short. */
    CUT_SHORT,
    ENCRYPTED,
    UNSUPPORTED,
    /** What was read does not fit its own checksums and tables. */
    DAMAGED,
    MEMORY,
    OTHER;

    companion object {
        private val DAMAGE = listOf("damaged", "unreadable", "cut short", "could not be unpacked", "checksum", "do not match", "no partition",
            "no blkx", "neither an HFS+ nor", "not an APFS container", "outside its node", "outside the resource fork", "instead of",
            "no valid container", "not in the", "missing from the object map", "no volume superblock", "has no volume", "EOFException", "records of ")

        fun of(e: Throwable): DmgTrouble {
            val chain = generateSequence(e) { it.cause }.take(8).toList()
            if (chain.any { it is OutOfMemoryError }) return MEMORY
            return of(chain.joinToString(" ") { "${it.javaClass.simpleName}: ${it.message.orEmpty()}" })
        }

        /** [m]: the error's class and text. Errors of the system are named by their number ("open failed: EIO (I/O error)"). */
        fun of(m: String): DmgTrouble = when {
            "ENOSPC" in m || "EDQUOT" in m -> ROOM
            "EFBIG" in m -> FILE_TOO_LARGE
            "EIO (" in m || "EREMOTEIO" in m || "EUCLEAN" in m || "EBADMSG" in m -> DRIVE
            listOf("ENOENT", "ENODEV", "ENXIO", "ENOTCONN", "ESTALE", " is gone").any { it in m } -> GONE
            listOf("EACCES", "EPERM", "EROFS", "cannot create").any { it in m } -> REFUSED
            "no UDIF trailer" in m || "not a disk image" in m || "the image ends before" in m -> CUT_SHORT
            "encrypted" in m -> ENCRYPTED
            // Before the damage: "... not supported" names a thing that is whole and unknown to this version.
            "not supported" in m || "with the image kept" in m || "differ only by upper and lower case" in m -> UNSUPPORTED
            DAMAGE.any { it in m } -> DAMAGED
            else -> OTHER
        }
    }
}
