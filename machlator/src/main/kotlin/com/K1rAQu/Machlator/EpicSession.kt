package com.K1rAQu.Machlator

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import java.io.ByteArrayOutputStream
import java.io.File
import java.net.HttpURLConnection
import java.net.URL
import java.net.URLEncoder
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.util.zip.Inflater

/**
 * EXPERIMENTAL (branch experimental/steam): the Epic Games Store as far as the launcher needs it - the account's games
 * that have a Mac build, the Mac build of one as files cut into chunks (the way Epic's own launcher installs it), and
 * the one-time code a game started from Epic is given to sign in with.
 *
 * No Android classes. Written for Machlator from the publicly described behaviour of Epic's web services and of its
 * build manifests (the binary "manifest" and "chunk" formats); no code of other clients was copied. NOT run against an
 * account by the author: the first sign-in is the test.
 *
 * Signing in is done on Epic's own page (the launcher shows it in a web view and never sees the password). That page
 * ends on an address whose text is a small JSON object with a one-time "authorizationCode", exchanged here for tokens.
 * Only the refresh token is kept on disk (with its expiry); the access token lives in memory.
 */
class EpicSession(private val log: (String) -> Unit = {}) {

    class Tokens(val access: String, val accessExpiresAt: Long, val refresh: String, val refreshExpiresAt: Long,
                 val accountId: String, val displayName: String)

    /** A game of the account. [image]: a wide picture of it; "" when the catalog gave none. */
    class Game(val appName: String, val namespace: String, val catalogItemId: String, val title: String, val image: String,
               /** The Mac build Epic offers now ("" when not known): a kept look at its processor is keyed by it. */
               val build: String = "",
               /** Whether Epic has a Mac build of it: [MAC_YES], [MAC_NO], or [MAC_UNKNOWN] (its manifest decides). */
               val mac: Int = MAC_YES) {
        val pictureUrl: String? get() = image.ifEmpty { null }

        /**
         * Where the list's picture is fetched from, in turn: Epic's image server made it small (the catalog names the
         * picture as uploaded, often 2560x1440 and megabytes), then the picture as it is.
         */
        val pictureUrls: List<String> get() = if (image.isEmpty()) emptyList() else listOfNotNull(EpicSession.smallPicture(image), image).distinct()
    }

    /** [retryAfterMs]: what the server's Retry-After asked for, 0 when it said nothing. [errorCode]: Epic's own. */
    class HttpError(val code: Int, url: String, val retryAfterMs: Long = 0, val errorCode: String = "") :
        Exception("HTTP $code from ${url.substringBefore('?')}" + if (errorCode.isNotEmpty()) " ($errorCode)" else "")

    // ---------------------------------------------------------------- HTTP and JSON

    internal fun request(url: String, bearer: String?, form: String? = null, basic: Boolean = false, limit: Int = 128 shl 20): ByteArray {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 15_000
        c.readTimeout = 60_000
        c.setRequestProperty("User-Agent", USER_AGENT)
        when {
            basic -> c.setRequestProperty("Authorization", "basic " + java.util.Base64.getEncoder()
                .encodeToString("$CLIENT_ID:$CLIENT_SECRET".toByteArray()))
            bearer != null -> c.setRequestProperty("Authorization", "bearer $bearer")
        }
        if (form != null) {
            c.requestMethod = "POST"
            c.doOutput = true
            c.setRequestProperty("Content-Type", "application/x-www-form-urlencoded")
            c.outputStream.use { it.write(form.toByteArray()) }
        }
        try {
            val code = c.responseCode
            if (code !in 200..299) {
                // Epic's errors are JSON with an "errorCode" (never the token itself); kept short for the log.
                val err = runCatching { c.errorStream?.use { String(it.readBytes().take(4096).toByteArray()) } }.getOrNull() ?: ""
                val epicCode = Regex("\"errorCode\"\\s*:\\s*\"([^\"]*)\"").find(err)?.groupValues?.get(1) ?: ""
                throw HttpError(code, url, (c.getHeaderField("Retry-After")?.trim()?.toLongOrNull() ?: 0L) * 1000, epicCode)
            }
            val out = ByteArrayOutputStream()
            c.inputStream.use { input ->
                val buf = ByteArray(64 * 1024)
                while (true) {
                    val n = input.read(buf)
                    if (n <= 0) break
                    out.write(buf, 0, n)
                    if (out.size() > limit) throw IllegalStateException("answer longer than $limit bytes from ${url.substringBefore('?')}")
                }
            }
            return out.toByteArray()
        } finally {
            c.disconnect()
        }
    }

    private fun json(bytes: ByteArray): JsonElement = Json.parseToJsonElement(String(bytes, Charsets.UTF_8))
    private fun obj(bytes: ByteArray): JsonObject = json(bytes) as? JsonObject ?: throw IllegalStateException("Epic's answer is not a JSON object")

    // ---------------------------------------------------------------- the account

    private fun tokensFrom(o: JsonObject): Tokens {
        val access = o.str("access_token")
        val refresh = o.str("refresh_token")
        if (access.isEmpty() || refresh.isEmpty()) throw IllegalStateException("Epic gave no tokens: keys ${o.keys}")
        val now = System.currentTimeMillis()
        return Tokens(access, now + (o.long("expires_in").takeIf { it > 0 } ?: 7200L) * 1000, refresh,
            now + (o.long("refresh_expires").takeIf { it > 0 } ?: (8 * 3600L)) * 1000, o.str("account_id"), o.str("displayName"))
    }

    /** Exchanges the one-time code of the sign-in page for tokens. */
    fun exchange(authorizationCode: String): Tokens = tokensFrom(obj(request(TOKEN_URL, null,
        "grant_type=authorization_code&code=${enc(authorizationCode)}&token_type=eg1", basic = true)))

    /** New tokens for the kept refresh token. Epic replaces the refresh token too: the new one must be kept. */
    fun refresh(refreshToken: String): Tokens = tokensFrom(obj(request(TOKEN_URL, null,
        "grant_type=refresh_token&refresh_token=${enc(refreshToken)}&token_type=eg1", basic = true)))

    /** Ends the session on Epic's side too (best effort: the kept token is deleted in any case). */
    fun revoke(t: Tokens) {
        runCatching {
            val c = URL("$SESSIONS_URL/${t.access}").openConnection() as HttpURLConnection
            c.requestMethod = "DELETE"
            c.setRequestProperty("User-Agent", USER_AGENT)
            c.setRequestProperty("Authorization", "bearer ${t.access}")
            c.connectTimeout = 10_000
            c.readTimeout = 10_000
            log("epic: sign-out: HTTP ${c.responseCode}")
            c.disconnect()
        }.onFailure { log("epic: sign-out on Epic's side: $it") }
    }

    /**
     * A one-time code a game started from here signs in to Epic with (-AUTH_PASSWORD with -AUTH_TYPE=exchangecode):
     * valid a few minutes and once. Needs the network.
     */
    fun exchangeCode(t: Tokens): String {
        val code = obj(request(EXCHANGE_URL, t.access)).str("code")
        if (code.isEmpty()) throw IllegalStateException("Epic gave no exchange code")
        return code
    }

    // ---------------------------------------------------------------- the library

    private class Record(val appName: String, val namespace: String, val catalogItemId: String)

    /** Everything the account owns (library records), every page. */
    private fun records(t: Tokens): List<Record> {
        val out = ArrayList<Record>()
        var cursor: String? = null
        var pages = 0
        do {
            val url = "$LIBRARY_URL?includeMetadata=true" + (cursor?.let { "&cursor=${enc(it)}" } ?: "")
            val o = obj(request(url, t.access))
            for (r in (o["records"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }) {
                val app = r.str("appName")
                val ns = r.str("namespace")
                // "ue": the Unreal Engine marketplace's assets, not games.
                if (app.isEmpty() || ns.isEmpty() || ns == "ue") continue
                out += Record(app, ns, r.str("catalogItemId"))
            }
            cursor = (o["responseMetadata"] as? JsonObject)?.str("nextCursor")?.takeIf { it.isNotEmpty() }
            pages++
        } while (cursor != null && pages < 200)
        return out
    }

    /**
     * The apps Epic's launcher list of Mac builds names for this account: app name -> build version. Only one of the
     * signs of a Mac build (0.1.79: the answer named none of 227 records, so the catalog's platforms are read too);
     * what the answer looked like is logged.
     */
    private fun macAssets(t: Tokens): Map<String, String> {
        val raw = runCatching { request(MAC_ASSETS_URL, t.access) }.onFailure { log("epic: Mac assets: $it") }.getOrNull() ?: return emptyMap()
        val el = runCatching { json(raw) }.onFailure { log("epic: Mac assets: not JSON (${raw.size} bytes)") }.getOrNull()
        val arr = el as? JsonArray ?: (el as? JsonObject)?.values?.firstOrNull { it is JsonArray } as? JsonArray
        val items = arr.orEmpty().mapNotNull { it as? JsonObject }
        val labels = items.groupingBy { it.str("labelName").ifEmpty { "-" } }.eachCount()
        log("epic: Mac assets: ${raw.size} bytes, " + (if (el is JsonArray) "an array" else "not an array (keys ${(el as? JsonObject)?.keys?.take(8)})") +
            " of ${items.size} entries; labels $labels; keys of the first ${items.firstOrNull()?.keys?.take(10)}")
        // Every label is taken: the request already asks for "Live", and a different name there must not empty the list.
        return items.filter { it.str("appName").isNotEmpty() }.associate { it.str("appName") to it.str("buildVersion") }
    }

    /**
     * [mac]: whether the catalog's release info names Mac among the item's platforms; null when it names no platform.
     * [imageTypes]: the types of the item's pictures (for the log); [imageType]: the one taken.
     */
    private class CatalogItem(val title: String, val image: String, val addOn: Boolean, val mac: Boolean?,
                              val imageTypes: List<String> = emptyList(), val imageType: String = "")

    /**
     * The list's picture of an item: a wide one of the kinds Epic uses for that ([IMAGE_WIDE]), then [IMAGE_SQUARE],
     * then a tall one ([IMAGE_TALL]), then any other that is not a logo (the widest by its own size, when Epic gives
     * one), and a logo last. Returns (type, address); ("", "") when the item has no picture.
     */
    private fun pickImage(images: List<JsonObject>): Pair<String, String> {
        val usable = images.filter { it.str("url").startsWith("http") }
        for (kind in IMAGE_WIDE + IMAGE_SQUARE + IMAGE_TALL)
            usable.firstOrNull { it.str("type").equals(kind, ignoreCase = true) }?.let { return kind to it.str("url") }
        fun aspect(o: JsonObject): Double { val w = o.long("width"); val h = o.long("height"); return if (w > 0 && h > 0) w.toDouble() / h else 0.0 }
        val (logos, others) = usable.partition { it.str("type").contains("logo", ignoreCase = true) }
        val any = others.maxByOrNull { aspect(it) } ?: logos.firstOrNull() ?: return "" to ""
        return any.str("type") to any.str("url")
    }

    /** Titles and pictures of a namespace's items from Epic's catalog. */
    private fun catalog(namespace: String, ids: Collection<String>, t: Tokens): Map<String, CatalogItem> {
        if (ids.isEmpty()) return emptyMap()
        val url = "$CATALOG_URL/namespace/${enc(namespace)}/bulk/items?" + ids.joinToString("&") { "id=${enc(it)}" } +
            "&includeDLCDetails=true&includeMainGameDetails=true&country=US&locale=en-US"
        val o = obj(request(url, t.access))
        return o.mapNotNull { (id, v) ->
            val item = v as? JsonObject ?: return@mapNotNull null
            val images = (item["keyImages"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }
            val (imageType, image) = pickImage(images)
            val categories = (item["categories"] as? JsonArray).orEmpty().mapNotNull { (it as? JsonObject)?.str("path") }
            val platforms = (item["releaseInfo"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }
                .flatMap { r -> (r["platform"] as? JsonArray).orEmpty().mapNotNull { (it as? JsonPrimitive)?.content } }
            id to CatalogItem(item.str("title").trim(), image, item["mainGameItem"] != null || categories.any { it.startsWith("addons") },
                if (platforms.isEmpty()) null else platforms.any { it.startsWith("Mac", ignoreCase = true) },
                images.map { it.str("type").ifEmpty { "?" } }, imageType)
        }.toMap()
    }

    /**
     * Every game of the account (add-ons left out), each with whether Epic has a Mac build of it, and how many games
     * the account has in all. A Mac build is known from the launcher's list of Mac builds or from the catalog's
     * platforms; a game neither says anything about is [MAC_UNKNOWN] (its manifest is looked at later).
     */
    fun library(t: Tokens): Pair<List<Game>, Int> {
        val all = records(t)
        val mac = macAssets(t)
        val byNs = all.groupBy { it.namespace }
        val items = java.util.concurrent.ConcurrentHashMap<String, Map<String, CatalogItem>>()
        val failed = java.util.concurrent.atomic.AtomicInteger(0)
        val pool = java.util.concurrent.Executors.newFixedThreadPool(6)
        try {
            byNs.map { (ns, recs) ->
                pool.submit {
                    runCatching { catalog(ns, recs.map { it.catalogItemId }.filter { it.isNotEmpty() }.distinct(), t) }
                        .onSuccess { items[ns] = it }
                        .onFailure { if (failed.incrementAndGet() <= 5) log("epic: catalog of $ns: $it") }
                }
            }.forEach { runCatching { it.get() } }
        } finally {
            pool.shutdown()
        }
        // A namespace whose catalog did not come (a limit, a dropped connection) is asked once more, one at a time:
        // without it its games would show the app's code name and no picture.
        val again = byNs.keys.filter { !items.containsKey(it) }
        if (again.isNotEmpty()) {
            var got = 0
            for (ns in again) {
                runCatching { Thread.sleep(250); catalog(ns, byNs.getValue(ns).map { it.catalogItemId }.filter { it.isNotEmpty() }.distinct(), t) }
                    .onSuccess { items[ns] = it; got++ }
                    .onFailure { log("epic: catalog of $ns, asked again: $it") }
            }
            log("epic: catalog asked again for ${again.size} namespaces, $got answered")
        }
        var out = ArrayList<Game>()
        var addOns = 0
        val taken = HashMap<String, Int>()
        val offered = HashMap<String, Int>()
        val noTitle = ArrayList<String>()
        val noImage = ArrayList<String>()
        for ((ns, recs) in byNs) {
            val cat = items[ns].orEmpty()
            for (r in recs) {
                val c = cat[r.catalogItemId]
                if (c?.addOn == true) { addOns++; continue }
                if (c == null || c.title.isEmpty()) noTitle += r.appName
                if (c == null || c.image.isEmpty()) noImage += r.appName
                if (c != null) {
                    taken.merge(c.imageType.ifEmpty { "none" }, 1, Int::plus)
                    for (k in c.imageTypes.distinct()) offered.merge(k, 1, Int::plus)
                }
                val state = when {
                    r.appName in mac || c?.mac == true -> MAC_YES
                    c?.mac == false -> MAC_NO
                    else -> MAC_UNKNOWN
                }
                out += Game(r.appName, r.namespace, r.catalogItemId, c?.title?.ifEmpty { null } ?: r.appName, c?.image ?: "", mac[r.appName] ?: "", state)
            }
        }
        // When no sign names Mac for any game, the signs themselves are not trusted (Epic's answers may have changed):
        // no game is ruled out, each one's manifest says.
        if (out.isNotEmpty() && out.none { it.mac == MAC_YES }) {
            log("epic: no sign of a Mac build for any game: every game's Mac manifest will be looked at")
            out = ArrayList(out.map { Game(it.appName, it.namespace, it.catalogItemId, it.title, it.image, it.build, MAC_UNKNOWN) })
        }
        val games = byNs.size
        log("epic: ${all.size} library records ($games namespaces, catalog not readable for ${failed.get()}), ${mac.size} in the Mac list, " +
            "$addOns add-ons left out; games: ${out.size}, Mac: ${out.count { it.mac == MAC_YES }}, no Mac: ${out.count { it.mac == MAC_NO }}, " +
            "not known: ${out.count { it.mac == MAC_UNKNOWN }}")
        log("epic: pictures: taken $taken; types the catalog named (games with each) $offered; " +
            "${noImage.size} games without a picture${if (noImage.isEmpty()) "" else " (" + noImage.take(12).joinToString() + ")"}, " +
            "${noTitle.size} without a title from the catalog (the app's name shown)${if (noTitle.isEmpty()) "" else " (" + noTitle.take(12).joinToString() + ")"}")
        return out to games
    }

    /** Epic has no Mac build of a game (its answer for the Mac platform named none). */
    class NoMacBuild(why: String) : IllegalStateException(why)

    // ---------------------------------------------------------------- the Mac build

    /** A file of the build: its pieces are slices of shared chunks. */
    class PartRef(val chunk: ChunkInfo, val offset: Int)

    /** A chunk of the build as the manifest lists it. */
    class ChunkInfo(val guid: String, val hash: Long, val sha1: ByteArray, val group: Int, val windowSize: Int, val fileSize: Long) {
        fun path(dir: String): String = "$dir/%02d/%016X_%s.chunk".format(group, hash, guid)
    }

    /** What the manifest says about the build besides its files. */
    class Meta(val featureLevel: Int, val appName: String, val buildVersion: String, val launchExe: String, val launchCommand: String)

    class Manifest(val meta: Meta, val chunks: Map<String, ChunkInfo>, val files: List<FileEntry>) {
        val chunkDir: String get() = when {
            meta.featureLevel >= 15 -> "ChunksV4"
            meta.featureLevel >= 6 -> "ChunksV3"
            meta.featureLevel >= 3 -> "ChunksV2"
            else -> "Chunks"
        }
    }

    class FileEntry(val path: String, val link: String, val sha1: ByteArray, val flags: Int, val parts: List<Triple<String, Int, Int>>) {
        val size: Long get() = parts.sumOf { it.third.toLong() }
        val executable: Boolean get() = flags and 4 != 0
    }

    /** A plan with what Epic needs to fetch its chunks: the servers (the manifest's addresses) and the chunks' list. */
    class Prepared(val plan: StoreDownload.Plan, val manifest: Manifest, val buildVersion: String, private val session: EpicSession,
                   private val bases: List<String>) : StoreDownload.Source {
        override val hashAlgorithm = "SHA-1"
        override val storeName: String get() = "Epic"
        override val servers: Int get() = bases.size.coerceAtLeast(1)
        override fun serverName(server: Int): String = bases.getOrNull(server)?.let { runCatching { URL(it).host }.getOrNull() } ?: "epic"
        override fun retryAfterMs(e: Throwable): Long =
            generateSequence(e) { it.cause }.take(10).filterIsInstance<HttpError>().firstOrNull()?.retryAfterMs ?: 0L

        // Small files share chunks: the last chunks fetched are kept, so that each is asked for about once.
        private val cache = object : LinkedHashMap<String, ByteArray>(64, 0.75f, true) {
            override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, ByteArray>?): Boolean = size > CACHE_CHUNKS
        }
        private val inFlight = HashMap<String, Any>()

        private fun chunk(info: ChunkInfo, server: Int): ByteArray {
            synchronized(cache) { cache[info.guid]?.let { return it } }
            val lock = synchronized(inFlight) { inFlight.getOrPut(info.guid) { Any() } }
            synchronized(lock) {
                synchronized(cache) { cache[info.guid]?.let { return it } }
                try {
                    val url = bases[server % bases.size] + "/" + info.path(manifest.chunkDir)
                    val raw = session.request(url, null, limit = (info.fileSize.toInt() + 4096).coerceAtLeast(64 shl 10) * 2)
                    val data = decodeChunk(raw, info)
                    synchronized(cache) { cache[info.guid] = data }
                    return data
                } finally {
                    synchronized(inFlight) { inFlight.remove(info.guid) }
                }
            }
        }

        override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int {
            val ref = chunk.ref as PartRef
            val data = chunk(ref.chunk, server)
            if (ref.offset + chunk.size > data.size) throw IllegalStateException("a part beyond its chunk (${ref.chunk.guid})")
            System.arraycopy(data, ref.offset, dest, 0, chunk.size)
            return chunk.size
        }
    }

    /**
     * Lays out the Mac build of [game]: reads where its manifest is (needs the account), the manifest itself, and
     * makes the download's plan. Throws with the reason when the game cannot be installed so.
     */
    fun plan(game: Game, dest: File, journalDir: File, t: Tokens, prep: StorePrep? = null): Prepared {
        val url = "$MANIFEST_URL/namespace/${enc(game.namespace)}/catalogItem/${enc(game.catalogItemId)}/app/${enc(game.appName)}/label/Live"
        val o = try { obj(request(url, t.access)) } catch (e: HttpError) {
            // Asked for a platform the game has no build of, Epic answers 404 (or 403 with an error code).
            if (e.code == 404) throw NoMacBuild("Epic has no Mac build of this game (HTTP 404)") else throw e
        }
        prep?.check()
        val element = (o["elements"] as? JsonArray)?.firstOrNull() as? JsonObject
            ?: throw NoMacBuild("Epic has no Mac build of this game (no elements in the answer)")
        val manifests = (element["manifests"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }
        if (manifests.isEmpty()) throw IllegalStateException("Epic named no manifest of the Mac build")
        val bases = ArrayList<String>()
        var bytes: ByteArray? = null
        var last: Throwable? = null
        for (m in manifests) {
            val uri = m.str("uri")
            if (uri.isEmpty()) continue
            bases += uri.substringBefore('?').substringBeforeLast('/')
            if (bytes != null) continue
            val query = (m["queryParams"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }
                .joinToString("&") { "${enc(it.str("name"))}=${enc(it.str("value"))}" }
            bytes = runCatching { request(if (query.isEmpty()) uri else "$uri${if ('?' in uri) '&' else '?'}$query", null) }
                .onFailure { last = it; log("epic: manifest from ${runCatching { URL(uri).host }.getOrNull()}: $it") }.getOrNull()
        }
        val raw = bytes ?: throw IllegalStateException("the manifest of the Mac build could not be read: ${last?.message}")
        val hash = element.str("hash")
        if (hash.isNotEmpty() && !hex(sha1(raw)).equals(hash, true)) log("epic: the manifest's SHA-1 is not the one Epic named ($hash); its own check follows")
        val manifest = parseManifest(raw)
        prep?.check()
        val byPath = LinkedHashMap<String, StoreDownload.Item>()
        val folders = LinkedHashSet<String>()
        val links = ArrayList<ImageFs.Item>()
        for (f in manifest.files) {
            val path = StoreDownload.cleanPath(f.path) ?: throw IllegalStateException("a path that leaves the folder: ${f.path}")
            var parent = path.substringBeforeLast('/', "")
            while (parent.isNotEmpty() && folders.add(parent)) parent = parent.substringBeforeLast('/', "")
            if (f.link.isNotEmpty()) {
                links += ImageFs.Item(path, false, true, 0, false, 0, Unit, linkTarget = f.link)
                continue
            }
            var at = 0L
            val parts = f.parts.map { (guid, offset, size) ->
                val info = manifest.chunks[guid] ?: throw IllegalStateException("${f.path}: a chunk the manifest does not list ($guid)")
                StoreDownload.Chunk(ByteArray(0), at, size, PartRef(info, offset)).also { at += size }
            }
            byPath[path] = StoreDownload.Item(path, at, f.sha1, game.appName, parts, f.executable)
        }
        val content = "epic ${game.namespace} ${game.appName} ${manifest.meta.buildVersion}"
        val plan = StoreDownload.layOut(game.title, dest, journalDir, byPath.values, folders, links, emptyList(), content)
        log("epic: plan for ${game.title} (${manifest.meta.buildVersion}, feature level ${manifest.meta.featureLevel}): ${plan.files.size} files, " +
            "${plan.bytes} bytes in ${manifest.chunks.size} chunks; launch \"${manifest.meta.launchExe}\"; servers: ${bases.mapNotNull { runCatching { URL(it).host }.getOrNull() }.distinct()}; " +
            "${plan.links.size} links as copies, ${plan.skippedLinks.size} links left out")
        return Prepared(plan, manifest, manifest.meta.buildVersion, this, bases.distinct())
    }

    companion object {
        // The identity of Epic's own launcher, as publicly documented for Epic's account service and used by every open
        // client of the store: Epic issues tokens for downloading and exchange codes only to it.
        const val CLIENT_ID = "34a02cf8f4414e29b15921876da36f9a"
        const val CLIENT_SECRET = "daafbccc737745039dffe53d94fc76cf"
        const val USER_AGENT = "UELauncher/11.0.1-14907503+++Portal+Release-Live Windows/10.0.19041.1.256.64bit"
        private const val ACCOUNT = "https://account-public-service-prod03.ol.epicgames.com/account/api/oauth"
        const val TOKEN_URL = "$ACCOUNT/token"
        const val EXCHANGE_URL = "$ACCOUNT/exchange"
        const val SESSIONS_URL = "$ACCOUNT/sessions/kill"
        const val LIBRARY_URL = "https://library-service.live.use1a.on.epicgames.com/library/api/public/items"
        const val MAC_ASSETS_URL = "https://launcher-public-service-prod06.ol.epicgames.com/launcher/api/public/assets/Mac?label=Live"
        const val MANIFEST_URL = "https://launcher-public-service-prod06.ol.epicgames.com/launcher/api/public/assets/v2/platform/Mac"
        const val CATALOG_URL = "https://catalog-public-service-prod06.ol.epicgames.com/catalog/api/shared"
        /** The address the sign-in page ends on; its text is JSON with "authorizationCode". */
        const val REDIRECT = "https://www.epicgames.com/id/api/redirect?clientId=$CLIENT_ID&responseType=code"
        /** Epic's sign-in page; after the sign-in it goes to [REDIRECT]. */
        val AUTH_URL = "https://www.epicgames.com/id/login?redirectUrl=${URLEncoder.encode(REDIRECT, "UTF-8")}"
        /** Kinds of pictures in the catalog: the list's pictures are wide, so the wide ones come first ([pickImage]). */
        private val IMAGE_WIDE = listOf("DieselGameBox", "OfferImageWide", "DieselStoreFrontWide", "DieselGameBoxWide", "Featured", "VaultClosed")
        private val IMAGE_SQUARE = listOf("Thumbnail", "DieselGameBoxSquare")
        private val IMAGE_TALL = listOf("DieselGameBoxTall", "OfferImageTall", "DieselStoreFrontTall", "CodeRedemption_340x440")

        /**
         * [url] made small by Epic's image server (the parameters its own store pages ask it with); null for an address
         * not on Epic's image servers or one that has a query already. Should the server ignore them, the picture comes
         * as it is and is made small here ([StoreArt]).
         */
        fun smallPicture(url: String): String? {
            if ('?' in url) return null
            val host = runCatching { URL(url).host.lowercase() }.getOrNull() ?: return null
            if (!(host.endsWith(".epicgames.com") || host.endsWith(".unrealengine.com"))) return null
            // Only the width: a tall picture keeps its shape (the tile crops it).
            return "$url?quality=medium&resize=1&w=480"
        }
        private const val CACHE_CHUNKS = 48
        const val MAC_NO = 0
        const val MAC_YES = 1
        const val MAC_UNKNOWN = 2
        private const val MANIFEST_MAGIC = 0x44BEC00C
        private const val CHUNK_MAGIC = 0xB1FE3AA2.toInt()

        private fun enc(s: String): String = URLEncoder.encode(s, "UTF-8")

        /** True for the address the sign-in page ends on (its text holds the code). */
        fun isRedirect(url: String?): Boolean = url != null && url.startsWith("https://www.epicgames.com/id/api/redirect")

        /** The one-time code in the text of the page at [REDIRECT]; null when there is none (not signed in yet). */
        fun codeFromPage(text: String): String? {
            val t = text.trim().let { if (it.startsWith("\"")) runCatching { (Json.parseToJsonElement(it) as JsonPrimitive).content }.getOrDefault(it) else it }
            return Regex("\"authorizationCode\"\\s*:\\s*\"([^\"]+)\"").find(t)?.groupValues?.get(1)
        }

        fun sha1(b: ByteArray): ByteArray = MessageDigest.getInstance("SHA-1").digest(b)
        fun hex(b: ByteArray): String = b.joinToString("") { "%02x".format(it) }

        private fun inflate(packed: ByteArray, off: Int, len: Int, size: Int): ByteArray {
            val inf = Inflater()
            try {
                inf.setInput(packed, off, len)
                val out = ByteArray(size)
                var n = 0
                while (n < size && !inf.finished()) {
                    val got = inf.inflate(out, n, size - n)
                    if (got == 0 && (inf.needsInput() || inf.needsDictionary())) break
                    n += got
                }
                if (n != size) throw IllegalStateException("packed data gave $n bytes, $size expected")
                return out
            } finally {
                inf.end()
            }
        }

        /** A chunk file: its header, then its data (zlib-packed when the header says so); checked against the manifest. */
        fun decodeChunk(raw: ByteArray, info: ChunkInfo): ByteArray {
            val b = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            if (raw.size < 41 || b.getInt(0) != CHUNK_MAGIC) throw IllegalStateException("not a chunk file (${raw.size} bytes)")
            val headerVersion = b.getInt(4)
            val headerSize = b.getInt(8)
            val compressed = b.getInt(12)
            val storedAs = raw[40].toInt() and 0xFF
            val size = if (headerVersion >= 3 && raw.size >= 66) b.getInt(62) else info.windowSize
            if (headerSize < 41 || headerSize.toLong() + compressed > raw.size) throw IllegalStateException("a chunk file cut short")
            if (storedAs and 2 != 0) throw IllegalStateException("an encrypted chunk")
            val data = if (storedAs and 1 != 0) inflate(raw, headerSize, compressed, size) else raw.copyOfRange(headerSize, headerSize + compressed)
            if (info.sha1.any { it != 0.toByte() } && !sha1(data).contentEquals(info.sha1)) throw StoreDownload.DamagedChunk("chunk ${info.guid} does not match its checksum")
            return data
        }

        /** Reads a manifest: the binary form Epic serves for current builds. */
        fun parseManifest(raw: ByteArray): Manifest {
            if (raw.isNotEmpty() && raw[0] == '{'.code.toByte()) throw IllegalStateException("a manifest in the old JSON form, which this version does not read")
            val h = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            if (raw.size < 41 || h.getInt(0) != MANIFEST_MAGIC) throw IllegalStateException("not an Epic manifest")
            val headerSize = h.getInt(4)
            val plainSize = h.getInt(8)
            val packedSize = h.getInt(12)
            val sha = raw.copyOfRange(16, 36)
            val storedAs = raw[36].toInt() and 0xFF
            if (storedAs and 2 != 0) throw IllegalStateException("an encrypted manifest")
            if (headerSize.toLong() + packedSize > raw.size) throw IllegalStateException("a manifest cut short")
            val body = if (storedAs and 1 != 0) inflate(raw, headerSize, packedSize, plainSize) else raw.copyOfRange(headerSize, headerSize + packedSize)
            if (!sha1(body).contentEquals(sha)) throw IllegalStateException("the manifest does not match its checksum")
            return Reader(body).manifest()
        }

        private class Reader(data: ByteArray) {
            val b: ByteBuffer = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
            fun u8() = b.get().toInt() and 0xFF
            fun u32() = b.int
            fun u64() = b.long
            fun bytes(n: Int) = ByteArray(n).also { b.get(it) }
            fun string(): String {
                val n = b.int
                return when {
                    n == 0 -> ""
                    n < 0 -> String(bytes(-n * 2), Charsets.UTF_16LE).trimEnd('\u0000')
                    else -> String(bytes(n), Charsets.UTF_8).trimEnd('\u0000')
                }
            }
            fun guid(): String = (0 until 4).joinToString("") { "%08X".format(b.int) }

            fun manifest(): Manifest {
                // Meta
                val metaStart = b.position()
                val metaSize = u32()
                val metaVersion = u8()
                val feature = u32()
                u8()            // is file data
                u32()           // app id
                val appName = string()
                val buildVersion = string()
                val launchExe = string()
                val launchCommand = string()
                repeat(u32()) { string() }  // prerequisite ids
                string(); string(); string()  // prerequisite name, path, arguments
                if (metaVersion >= 1) string()  // build id
                b.position(metaStart + metaSize)
                // Chunk list: every field as an array of its own, in chunk order.
                val cdlStart = b.position()
                val cdlSize = u32()
                u8()
                val n = u32()
                val guids = List(n) { guid() }
                val hashes = LongArray(n) { u64() }
                val shas = List(n) { bytes(20) }
                val groups = IntArray(n) { u8() }
                val windows = IntArray(n) { u32() }
                val sizes = LongArray(n) { u64() }
                b.position(cdlStart + cdlSize)
                val chunks = HashMap<String, ChunkInfo>(n * 2)
                for (i in 0 until n) chunks[guids[i]] = ChunkInfo(guids[i], hashes[i], shas[i], groups[i], windows[i], sizes[i])
                // File list, the same way.
                val fmlStart = b.position()
                val fmlSize = u32()
                u8()
                val count = u32()
                val names = List(count) { string() }
                val targets = List(count) { string() }
                val fileShas = List(count) { bytes(20) }
                val flags = IntArray(count) { u8() }
                repeat(count) { repeat(u32()) { string() } }  // install tags
                val parts = List(count) {
                    List(u32()) {
                        val start = b.position()
                        val partSize = u32()
                        val g = guid()
                        val offset = u32()
                        val size = u32()
                        b.position(start + partSize)
                        Triple(g, offset, size)
                    }
                }
                b.position(fmlStart + fmlSize)
                val files = List(count) { FileEntry(names[it], targets[it], fileShas[it], flags[it], parts[it]) }
                return Manifest(Meta(feature, appName, buildVersion, launchExe, launchCommand), chunks, files)
            }
        }

        private fun JsonObject.str(key: String): String = (this[key] as? JsonPrimitive)?.content ?: ""
        private fun JsonObject.long(key: String): Long = (this[key] as? JsonPrimitive)?.content?.toLongOrNull() ?: 0L
        private fun JsonArray?.orEmpty(): List<JsonElement> = this ?: emptyList()
    }
}
