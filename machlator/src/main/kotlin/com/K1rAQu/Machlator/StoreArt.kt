package com.K1rAQu.Machlator

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Outline
import android.os.Handler
import android.os.Looper
import android.util.LruCache
import android.view.View
import android.view.ViewOutlineProvider
import android.widget.ImageView
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.Executors

/**
 * EXPERIMENTAL (branch experimental/steam): the stores' small pictures of games for the Store tab. A picture is
 * fetched once, when its row is first shown, cut down to the size it is shown at and kept so in the app's cache folder
 * (cache/store_art; the system may clear it, then it is fetched again) and in memory while the tab is in use. Nothing
 * of this is in the APK. A row whose picture is not there (yet, or at all) shows a plain tile in the launcher's
 * surface colour.
 *
 * A game may name several addresses: they are tried in turn (Epic: its picture made small by Epic's own image
 * server, then the picture as it is). A picture none of them gave is written to the store log once, and tried again
 * after [RETRY_MS].
 *
 * Up to 0.1.92 (Epic tab, most rows without a picture): Epic's catalog names the pictures as they were uploaded - often
 * 2560x1440 and a megabyte or more - and the old limit of 512 KiB turned every such one away without a word.
 */
object StoreArt {
    private val memory = LruCache<String, Bitmap>(160)
    /** Pictures that could not be had: when it was found (System.currentTimeMillis). */
    private val missing = ConcurrentHashMap<String, Long>()
    private val loading = ConcurrentHashMap.newKeySet<String>()
    private val waiting = ConcurrentHashMap<String, MutableList<ImageView>>()
    private val pool = Executors.newFixedThreadPool(3) { r -> Thread(r, "mlr-store-art").apply { isDaemon = true; priority = Thread.MIN_PRIORITY } }
    private val main = Handler(Looper.getMainLooper())

    /** A picture slot for [url] ([key] names it in the cache: store and game id). Null [url]: the plain tile stays. */
    fun view(ctx: Context, key: String, url: String?, widthPx: Int, heightPx: Int, radius: Float): ImageView =
        view(ctx, key, listOfNotNull(url), widthPx, heightPx, radius)

    /** A picture slot for the first of [urls] that gives a picture. Empty [urls]: the plain tile stays. */
    fun view(ctx: Context, key: String, urls: List<String>, widthPx: Int, heightPx: Int, radius: Float): ImageView =
        ImageView(ctx).apply {
            scaleType = ImageView.ScaleType.CENTER_CROP
            setBackgroundColor(Ui.SURFACE_HI)
            clipToOutline = true
            outlineProvider = object : ViewOutlineProvider() {
                override fun getOutline(view: View, outline: Outline) { outline.setRoundRect(0, 0, view.width, view.height, radius) }
            }
            minimumWidth = widthPx
            minimumHeight = heightPx
            if (urls.isNotEmpty()) {
                // The addresses are part of the name: a store that names another picture later gets that one.
                val name = key + "_" + Integer.toHexString(urls.first().hashCode())
                tag = name
                bind(this, name, urls, widthPx, heightPx)
            } else {
                tag = key
            }
        }

    private fun bind(view: ImageView, name: String, urls: List<String>, w: Int, h: Int) {
        memory.get(name)?.let { view.setImageBitmap(it); return }
        missing[name]?.let { if (System.currentTimeMillis() - it < RETRY_MS) return else missing.remove(name) }
        synchronized(waiting) { waiting.getOrPut(name) { ArrayList() } += view }
        if (!loading.add(name)) return
        val app = view.context.applicationContext
        pool.execute {
            val bmp = runCatching { load(app, name, urls, w, h) }
                .onFailure { StoreLog.i("MLR_STORE", "art: $name: $it") }.getOrNull()
            if (bmp != null) memory.put(name, bmp) else missing[name] = System.currentTimeMillis()
            loading -= name
            main.post {
                val views = synchronized(waiting) { waiting.remove(name) }.orEmpty()
                if (bmp != null) for (v in views) if (v.tag == name) v.setImageBitmap(bmp)
            }
        }
    }

    /** The address for the log: host and path, no query (pictures carry no tokens, but nothing of a query is written). */
    private fun shown(url: String): String = url.substringBefore('?').let { if (it.length > 120) "…" + it.takeLast(110) else it }

    private fun load(ctx: Context, name: String, urls: List<String>, w: Int, h: Int): Bitmap? {
        val dir = File(ctx.cacheDir, "store_art").apply { mkdirs() }
        val file = File(dir, name.replace(Regex("[^A-Za-z0-9_.-]"), "_") + ".img")
        if (file.isFile && file.length() > 0L) {
            decode(file.readBytes(), w, h)?.let { return it }
            file.delete()
        }
        val why = ArrayList<String>()
        for (url in urls) {
            val bytes = try { fetch(url) } catch (e: Exception) { why += "${shown(url)}: ${e.message ?: e}"; continue }
            val bmp = decode(bytes, w, h)
            if (bmp == null) { why += "${shown(url)}: not a picture (${bytes.size} bytes)"; continue }
            // Kept at the size it is shown at, not as the store serves it (Epic's run to megabytes).
            runCatching {
                val tmp = File(file.path + ".tmp")
                tmp.outputStream().use { bmp.compress(if (bmp.hasAlpha()) Bitmap.CompressFormat.PNG else Bitmap.CompressFormat.JPEG, 90, it) }
                if (!tmp.renameTo(file)) tmp.delete()
            }
            if (why.isNotEmpty()) StoreLog.i("MLR_STORE", "art: $name: from ${shown(url)} after ${why.size} failed: ${why.joinToString("; ")}")
            return bmp
        }
        StoreLog.i("MLR_STORE", "art: $name: no picture: ${why.joinToString("; ")}")
        return null
    }

    private fun fetch(url: String): ByteArray {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 10_000
        c.readTimeout = 15_000
        try {
            val code = c.responseCode
            if (code != 200) throw IllegalStateException("HTTP $code")
            if (c.contentLengthLong > MAX_BYTES) throw IllegalStateException("${c.contentLengthLong} bytes, more than ${MAX_BYTES shr 20} MiB")
            val out = java.io.ByteArrayOutputStream()
            c.inputStream.use { input ->
                val buf = ByteArray(16 * 1024)
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    out.write(buf, 0, n)
                    if (out.size() > MAX_BYTES) throw IllegalStateException("more than ${MAX_BYTES shr 20} MiB")
                }
            }
            return out.toByteArray()
        } finally {
            c.disconnect()
        }
    }

    /** Decoded at the smallest power-of-two step that is still at least [w] x [h] (a big picture is not held whole). */
    private fun decode(bytes: ByteArray, w: Int, h: Int): Bitmap? {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeByteArray(bytes, 0, bytes.size, bounds)
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
        var sample = 1
        while (bounds.outWidth / (sample * 2) >= w.coerceAtLeast(1) && bounds.outHeight / (sample * 2) >= h.coerceAtLeast(1)) sample *= 2
        return BitmapFactory.decodeByteArray(bytes, 0, bytes.size, BitmapFactory.Options().apply { inSampleSize = sample })
    }

    private const val MAX_BYTES = 8 shl 20
    private const val RETRY_MS = 10 * 60_000L
}
