package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * Bannerlator: the name and icon of a game inside a disk image, read before it is installed (its card shows them
 * while the image unpacks). Reads only the bundle's Info.plist and its icon file from the image; nothing is written.
 */
object BannerlatorPeek {
    class Info(val name: String?, val iconPng: ByteArray?)

    /** [bundlePath]: the .app's path on the image's volume ([DmgInstaller.Found.volumePath]). Null when unreadable. */
    fun info(ctx: Context, image: File, bundlePath: String): Info? = runCatching {
        DmgImage(image, ImageRoutes.open(ctx, image)).use { dmg ->
            val part = dmg.mainPartition()
            val fs = ImageFs.open { pos, buf, off, len -> dmg.read(part, pos, buf, off, len) }
            val items = fs.itemsUnder(bundlePath)
            fun bytes(rel: String): ByteArray? {
                val item = items.firstOrNull { it.path == rel && !it.isDir && !it.isSymlink } ?: return null
                if (item.size > 32L * 1024 * 1024) return null
                if (item.packed) return fs.unpack(item)
                val out = ByteArray(item.size.toInt())
                for ((partPos, len, fileOff) in fs.pieces(item)) dmg.read(part, partPos, out, fileOff.toInt(), len.toInt())
                return out
            }
            val plist = bytes("Contents/Info.plist")?.let { runCatching { Plist.parseDict(it) }.getOrNull() } ?: emptyMap()
            fun str(k: String) = (plist[k] as? String)?.trim()?.takeIf { it.isNotEmpty() }
            val exe = str("CFBundleExecutable")
            val appName = bundlePath.substringAfterLast('/').removeSuffix(".app")
            // As MacBundles names a game: the display name, else the bundle name unless it only repeats the program's.
            val name = str("CFBundleDisplayName") ?: str("CFBundleName")?.takeIf { it != exe && it != appName }
            val icon = str("CFBundleIconFile")?.let { n ->
                (bytes("Contents/Resources/$n") ?: bytes("Contents/Resources/$n.icns"))?.let { Icns.bestPng(it)?.png }
            }
            Info(name, icon)
        }
    }.getOrNull()
}
