package com.winlator.star.ui

import android.annotation.SuppressLint
import android.util.Log
import android.view.KeyEvent
import android.webkit.WebResourceRequest
import android.webkit.WebView
import android.webkit.WebViewClient
import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.material.icons.Icons
import androidx.compose.material.icons.filled.Close
import androidx.compose.material3.Icon
import androidx.compose.material3.IconButton
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.SolidColor
import androidx.compose.ui.graphics.toArgb
import androidx.compose.ui.graphics.vector.ImageVector
import androidx.compose.ui.graphics.vector.addPathNodes
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextOverflow
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import androidx.compose.ui.viewinterop.AndroidView
import androidx.compose.ui.window.Dialog
import androidx.compose.ui.window.DialogProperties
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.ConcurrentHashMap

// ───── Steam community guides for the in-game Steam page ─────
// Read from Steam's public community pages, without a sign-in: while a SteamLite game runs the game's Steam holds the
// account and the app's own session is down. The list is the game's top-rated guides (first page); a guide is its
// sections, shown in the app's own dark page ([SteamGuideReader]).

/** The Steam logo as a one-colour icon (path from Simple Icons, CC0-1.0), tinted like the other menu icons. */
val SteamLogoIcon: ImageVector by lazy {
    ImageVector.Builder("Steam", 24.dp, 24.dp, 24f, 24f).addPath(
        addPathNodes(
            "M11.979 0C5.678 0 .511 4.86.022 11.037l6.432 2.658c.545-.371 1.203-.59 1.912-.59.063 0 .125.004.188.006l2.861-4.142V8.91" +
                "c0-2.495 2.028-4.524 4.524-4.524 2.494 0 4.524 2.031 4.524 4.527s-2.03 4.525-4.524 4.525h-.105l-4.076 2.911c0 .052.004.105" +
                ".004.159 0 1.875-1.515 3.396-3.39 3.396-1.635 0-3.016-1.173-3.331-2.727L.436 15.27C1.862 20.307 6.486 24 11.979 24c6.627 0 " +
                "11.999-5.373 11.999-12S18.605 0 11.979 0zM7.54 18.21l-1.473-.61c.262.543.714.999 1.314 1.25 1.297.539 2.793-.076 3.332-1.375" +
                ".263-.63.264-1.319.005-1.949s-.75-1.121-1.377-1.383c-.624-.26-1.29-.249-1.878-.03l1.523.63c.956.4 1.409 1.5 1.009 2.455-.397" +
                ".957-1.497 1.41-2.454 1.012H7.54zm11.415-9.303c0-1.662-1.353-3.015-3.015-3.015-1.665 0-3.015 1.353-3.015 3.015 0 1.665 1.35 " +
                "3.015 3.015 3.015 1.663 0 3.015-1.35 3.015-3.015zm-5.273-.005c0-1.252 1.013-2.266 2.265-2.266 1.249 0 2.266 1.014 2.266 " +
                "2.266 0 1.251-1.017 2.265-2.266 2.265-1.253 0-2.265-1.014-2.265-2.265z",
        ),
        fill = SolidColor(Color.Black),
    ).build()
}

/** One guide in the list: [stars] 0 = not rated yet (Steam shows no stars). */
data class SteamGuide(val id: String, val title: String, val author: String, val summary: String, val image: String, val stars: Int)

object SteamGuides {
    private const val TAG = "BH_STEAM_GUIDES"
    private val lists = ConcurrentHashMap<Int, List<SteamGuide>>()
    private val pages = ConcurrentHashMap<String, String>()

    fun cached(appId: Int): List<SteamGuide>? = lists[appId]

    /** The game's top-rated guides; null when Steam could not be read. Blocks: worker thread only. */
    fun list(appId: Int): List<SteamGuide>? {
        if (appId <= 0) return emptyList()
        lists[appId]?.let { return it }
        val html = get("https://steamcommunity.com/app/$appId/guides/?browsefilter=toprated&l=english") ?: return null
        return parseList(html).also { lists[appId] = it; Log.i(TAG, "app $appId: ${it.size} guide(s)") }
    }

    internal fun parseList(html: String): List<SteamGuide> {
        val out = ArrayList<SteamGuide>()
        val dot = setOf(RegexOption.DOT_MATCHES_ALL)
        for (b in html.split("class=\"workshopItemCollectionContainer\"").drop(1)) {
            val id = Regex("data-publishedfileid=\"(\\d+)\"").find(b)?.groupValues?.get(1) ?: continue
            if (out.any { it.id == id }) continue
            val title = text(Regex("class=\"workshopItemTitle\">(.*?)</div>", dot).find(b)?.groupValues?.get(1))
            if (title.isEmpty()) continue
            out += SteamGuide(
                id = id,
                title = title,
                author = text(Regex("class=\"workshopItemAuthorName\">(.*?)</span>", dot).find(b)?.groupValues?.get(1)),
                summary = text(Regex("class=\"workshopItemShortDesc\">(.*?)</div>", dot).find(b)?.groupValues?.get(1)),
                image = Regex("class=\"workshopItemPreviewImage\"\\s+src=\"([^\"]+)\"").find(b)?.groupValues?.get(1)?.replace("&amp;", "&").orEmpty(),
                stars = Regex("sharedfiles/(\\d)-star\\.png").find(b)?.groupValues?.get(1)?.toIntOrNull() ?: 0,
            )
        }
        return out
    }

    /** The guide as a whole page in the given colours; null when it could not be read. Blocks: worker thread only. */
    fun page(g: SteamGuide, background: Int, ink: Int, dim: Int, accent: Int): String? {
        val body = pages[g.id] ?: run {
            val html = get("https://steamcommunity.com/sharedfiles/filedetails/?id=${g.id}&l=english") ?: return null
            val start = html.indexOf("<div class=\"guide subSections\">")
            if (start < 0) return null
            val end = html.indexOf("<div id=\"-1\">", start).let { if (it < 0) html.length else it }
            val intro = Regex("class=\"guideTopDescription\"[^>]*>(.*?)</div>", setOf(RegexOption.DOT_MATCHES_ALL))
                .find(html)?.groupValues?.get(1).orEmpty()
            val sections = html.substring(start, end)
                .replace(Regex("<script.*?</script>", setOf(RegexOption.DOT_MATCHES_ALL, RegexOption.IGNORE_CASE)), "")
            ("<p class=\"intro\">$intro</p>$sections").also { pages[g.id] = it }
        }
        fun css(c: Int) = String.format("#%06X", c and 0xFFFFFF)
        return "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">" +
            "<style>body{background:${css(background)};color:${css(ink)};font-family:sans-serif;font-size:16px;line-height:1.55;" +
            "margin:0;padding:12px 22px 40px}h1{font-size:22px;margin:6px 0 2px}.by{color:${css(dim)};font-size:13px;margin-bottom:12px}" +
            ".intro{color:${css(dim)}}.subSectionTitle{font-size:19px;font-weight:700;margin:26px 0 8px;padding-bottom:6px;" +
            "border-bottom:1px solid ${css(dim)}55}img{max-width:100%;height:auto;float:none!important;display:block;margin:8px 0}" +
            "a{color:${css(accent)};text-decoration:none}iframe,object,embed{display:none}" +
            ".bb_h1,.bb_h2,.bb_h3{font-weight:700;margin:14px 0 6px}blockquote{border-left:3px solid ${css(dim)};margin:8px 0;padding-left:10px}" +
            "</style></head><body><h1>${escape(g.title)}</h1><div class=\"by\">${escape(g.author)}</div>$body</body></html>"
    }

    private fun get(url: String): String? = try {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 10_000; c.readTimeout = 20_000
        c.setRequestProperty("User-Agent", "Mozilla/5.0 (Linux; Android) AppleWebKit/537.36 (KHTML, like Gecko) Chrome Mobile")
        c.setRequestProperty("Accept-Language", "en")
        try {
            if (c.responseCode != 200) { Log.w(TAG, "HTTP ${c.responseCode} for $url"); null }
            else c.inputStream.use { it.readBytes().toString(Charsets.UTF_8) }
        } finally { c.disconnect() }
    } catch (e: Exception) {
        Log.w(TAG, "read failed: ${e.message}")
        null
    }

    private fun text(html: String?): String =
        if (html.isNullOrEmpty()) "" else android.text.Html.fromHtml(html, android.text.Html.FROM_HTML_MODE_LEGACY).toString()
            .replace('\u00a0', ' ').replace(Regex("\\s+"), " ").trim()

    private fun escape(s: String) = s.replace("&", "&amp;").replace("<", "&lt;").replace(">", "&gt;")
}

/** Star rating as text, "★★★★☆"; empty when Steam shows no rating yet. */
internal fun guideStars(stars: Int): String = if (stars <= 0) "" else "★".repeat(stars.coerceAtMost(5)) + "☆".repeat((5 - stars).coerceAtLeast(0))

/**
 * One guide to read over the game: the app's own dark page with the guide's text and pictures. The stick or the d-pad
 * scrolls it (the page has the focus), B or Back closes it, as does the close button for touch.
 */
@SuppressLint("SetJavaScriptEnabled")
@Composable
internal fun SteamGuideReader(guide: SteamGuide, onClose: () -> Unit) {
    val cs = MaterialTheme.colorScheme
    var html by remember(guide.id) { mutableStateOf<String?>(null) }
    var failed by remember(guide.id) { mutableStateOf(false) }
    val bg = cs.surface.toArgb(); val ink = cs.onSurface.toArgb(); val dim = cs.onSurfaceVariant.toArgb(); val accent = cs.primary.toArgb()
    LaunchedEffect(guide.id) {
        val page = withContext(Dispatchers.IO) { SteamGuides.page(guide, bg, ink, dim, accent) }
        if (page == null) failed = true else html = page
    }
    Dialog(onDismissRequest = onClose, properties = DialogProperties(usePlatformDefaultWidth = false)) {
        Column(Modifier.fillMaxSize().background(cs.surface)) {
            Row(Modifier.fillMaxWidth().padding(start = 20.dp, end = 8.dp, top = 6.dp, bottom = 2.dp), verticalAlignment = Alignment.CenterVertically) {
                Icon(SteamLogoIcon, contentDescription = null, tint = cs.onSurfaceVariant, modifier = Modifier.size(20.dp))
                Text(
                    guide.title, color = cs.onSurface, fontWeight = FontWeight.Bold, fontSize = 16.sp, maxLines = 1,
                    overflow = TextOverflow.Ellipsis, modifier = Modifier.weight(1f).padding(start = 10.dp),
                )
                IconButton(onClick = onClose) { Icon(Icons.Filled.Close, contentDescription = "Close", tint = cs.onSurface) }
            }
            Box(Modifier.fillMaxWidth().weight(1f), contentAlignment = Alignment.Center) {
                val page = html
                when {
                    failed -> Text("Steam could not be reached. Try again later.", color = cs.onSurfaceVariant, fontSize = 14.sp)
                    page == null -> Text("Loading the guide…", color = cs.onSurfaceVariant, fontSize = 14.sp)
                    else -> AndroidView(
                        modifier = Modifier.fillMaxSize(),
                        factory = { ctx ->
                            WebView(ctx).apply {
                                setBackgroundColor(bg)
                                settings.javaScriptEnabled = false
                                webViewClient = object : WebViewClient() {
                                    // A guide's links stay out: the reader shows the guide only.
                                    override fun shouldOverrideUrlLoading(view: WebView, request: WebResourceRequest) = true
                                }
                                isFocusable = true; isFocusableInTouchMode = true
                                // The stick and d-pad scroll the page (a page without links has nothing else to move to).
                                setOnKeyListener { v, code, ev ->
                                    if (ev.action != KeyEvent.ACTION_DOWN) return@setOnKeyListener false
                                    val step = (v.height * 0.4f).toInt()
                                    when (code) {
                                        KeyEvent.KEYCODE_DPAD_DOWN -> { if (v.canScrollVertically(1)) v.scrollBy(0, step); true }
                                        KeyEvent.KEYCODE_DPAD_UP -> { v.scrollBy(0, -minOf(step, v.scrollY)); true }
                                        KeyEvent.KEYCODE_BUTTON_R1, KeyEvent.KEYCODE_PAGE_DOWN -> { (v as WebView).pageDown(false); true }
                                        KeyEvent.KEYCODE_BUTTON_L1, KeyEvent.KEYCODE_PAGE_UP -> { (v as WebView).pageUp(false); true }
                                        KeyEvent.KEYCODE_BUTTON_B -> { onClose(); true }
                                        else -> false
                                    }
                                }
                                loadDataWithBaseURL("https://steamcommunity.com/", page, "text/html", "utf-8", null)
                                post { requestFocus() }
                            }
                        },
                    )
                }
            }
        }
    }
}

/** Reads the list for the page when [active]; null while loading, empty when the game has no guides. */
@Composable
internal fun rememberSteamGuides(appId: Int, active: Boolean): Pair<List<SteamGuide>?, Boolean> {
    var list by remember(appId) { mutableStateOf(SteamGuides.cached(appId)) }
    var failed by remember(appId) { mutableStateOf(false) }
    LaunchedEffect(appId, active) {
        if (!active || appId <= 0 || list != null) return@LaunchedEffect
        failed = false
        val got = withContext(Dispatchers.IO) { SteamGuides.list(appId) }
        if (got == null) failed = true else list = got
    }
    return list to failed
}
