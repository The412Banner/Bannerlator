package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.util.LruCache

/**
 * The games' icons as bitmaps, decoded once. The library rebuilds its cards on every return to the screen and at every
 * change of a download or a deletion, and each card decoded its icon's PNG (512 px and more, taken from the game's
 * .icns) on the UI thread again: a dozen games cost a visible pause each time. A decoded icon is kept here until its
 * file changes (another size or date: the game was updated and its icon read again) or memory is wanted for newer ones.
 */
object GameIcons {
    private class Entry(val stamp: Long, val bitmap: Bitmap)

    // By decoded size: about two dozen 512 px icons, or half a dozen of 1024 px.
    private val cache = object : LruCache<String, Entry>(24 shl 20) {
        override fun sizeOf(key: String, value: Entry): Int = value.bitmap.allocationByteCount
    }

    /** The icon of the game [id], or null when it has none (the caller draws the first letter of the name). */
    fun get(ctx: Context, id: String): Bitmap? {
        val f = GameLibrary.iconFile(ctx, id)
        if (!f.isFile) {
            cache.remove(f.path)
            return null
        }
        val stamp = f.lastModified() * 31 + f.length()
        cache.get(f.path)?.let { if (it.stamp == stamp) return it.bitmap }
        val bmp = runCatching { BitmapFactory.decodeFile(f.absolutePath) }.getOrNull() ?: return null
        cache.put(f.path, Entry(stamp, bmp))
        return bmp
    }
}
