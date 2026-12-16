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
import java.util.zip.Inflater

/**
 * EXPERIMENTAL (branch experimental/steam): GOG as far as the launcher needs it - the account's games, and the Mac
 * build of one as files cut into chunks (the way the GOG Galaxy client installs a game, not the .pkg installers).
 *
 * No Android classes. What needs no account is read from GOG's public addresses and is what the PC test covers: the
 * list of a game's Mac builds, a build's description and its file lists. What needs the account - the list of owned
 * games and the addresses the chunks are served from - was written from the description of GOG's API kept by its
 * community (gogapidocs) and the open clients that use it, and has NOT been run against an account by the author.
 *
 * Signing in is done on GOG's own page (the launcher shows it in a web view and never sees the password); that page
 * hands back a one-time code, which is exchanged here for the tokens the launcher keeps.
 */
class GogSession(private val log: (String) -> Unit = {}) {

    class Tokens(val access: String, val refresh: String, val expiresAt: Long, val userId: String)

    /**
     * A game of the account. [mac]: GOG's list marks it as working on a Mac. Only a hint: Cyberpunk 2077 (1423049311)
     * is marked Windows only, while GOG has five Mac builds of it (2026-12-11; the mark is on the pack it is sold in).
     * Whether there is a Mac build is asked of [builds].
     */
    class Game(val id: String, val title: String, val mac: Boolean, val image: String) {
        /** GOG's small cover of the game; null when the list gave none. */
        val pictureUrl: String? get() = if (image.isEmpty()) null else (if (image.startsWith("//")) "https:$image" else image) + "_196.jpg"
    }

    class Build(val id: String, val version: String, val link: String, val branch: String?, val generation: Int)

    /** A plan with what GOG needs to fetch its chunks: where each product's files are served from. */
    class Prepared(val plan: StoreDownload.Plan, val build: Build, val product: String, private val session: GogSession, private val tokens: () -> Tokens)
        : StoreDownload.Source {
        override val hashAlgorithm = "MD5"
        override val storeName: String get() = "GOG"
        /** A series of failures: the addresses (and the tokens in them) are asked for again at the next chunk. */
        override fun recover(): Boolean {
            synchronized(links) { links.clear() }
            return true
        }
        override fun retryAfterMs(e: Throwable): Long =
            generateSequence(e) { it.cause }.take(10).filterIsInstance<HttpError>().firstOrNull()?.retryAfterMs ?: 0L
        private val links = HashMap<String, List<Endpoint>>()
        // Until the first chunk is asked for the number of servers is not known; one is always there.
        override val servers: Int get() = synchronized(links) { links.values.maxOfOrNull { it.size } ?: 1 }
        override fun serverName(server: Int): String = synchronized(links) { links.values.firstOrNull()?.getOrNull(server)?.name } ?: "gog"

        private fun endpoints(product: String, fresh: Boolean): List<Endpoint> = synchronized(links) {
            if (fresh) links.remove(product)
            links.getOrPut(product) { session.secureLink(product, tokens()) }
        }

        override fun fetch(item: StoreDownload.Item, chunk: StoreDownload.Chunk, server: Int, dest: ByteArray): Int {
            val ref = chunk.ref as ChunkRef
            var last: Exception? = null
            for (attempt in 0..1) {
                val list = endpoints(item.group, fresh = attempt == 1)
                if (list.isEmpty()) throw IllegalStateException("GOG named no server for product ${item.group}")
                val url = list[server % list.size].urlFor(ref.compressedMd5)
                try {
                    return session.chunk(url, dest)
                } catch (e: HttpError) {
                    last = e
                    // The address carries a token that runs out: asked for again once, then the error stands.
                    if (e.code != 401 && e.code != 403) throw e
                }
            }
            throw last ?: IllegalStateException("no data")
        }
    }

    /** GETs a chunk and unpacks it into [dest] as it arrives: nothing of it is held in memory beside [dest]. */
    fun chunk(url: String, dest: ByteArray): Int {
        val c = open(url, null)
        try {
            return c.inputStream.use { inflate(it, dest) }
        } finally {
            c.disconnect()
        }
    }

    class ChunkRef(val compressedMd5: String, val compressedSize: Int)

    class Endpoint(val name: String, private val format: String, private val parameters: Map<String, String>) {
        /** The address of a chunk: the endpoint's pattern with its parameters, the chunk's place added to the path. */
        fun urlFor(compressedMd5: String): String {
            var url = format
            for ((k, v) in parameters) {
                val value = if (k == "path") "$v/${compressedMd5.substring(0, 2)}/${compressedMd5.substring(2, 4)}/$compressedMd5" else v
                url = url.replace("{$k}", value)
            }
            return url
        }
    }

    /** [retryAfterMs]: what the server's Retry-After asked for (seconds given), 0 when it said nothing. */
    class HttpError(val code: Int, url: String, val retryAfterMs: Long = 0) : Exception("HTTP $code from ${url.substringBefore('?')}")

    // ---------------------------------------------------------------- HTTP and JSON

    /** GETs [url]; [bearer] is the access token for the addresses that need the account. Throws [HttpError]. */
    fun http(url: String, bearer: String?, limit: Int = 64 shl 20): ByteArray {
        val c = open(url, bearer)
        try {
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

    /** A connection whose answer is 200 and waits to be read. Throws [HttpError] for any other. */
    private fun open(url: String, bearer: String?): HttpURLConnection {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 15_000
        c.readTimeout = 60_000
        c.setRequestProperty("User-Agent", "Machlator")
        if (bearer != null) c.setRequestProperty("Authorization", "Bearer $bearer")
        try {
            val code = c.responseCode
            if (code != 200) throw HttpError(code, url, (c.getHeaderField("Retry-After")?.trim()?.toLongOrNull() ?: 0L) * 1000)
            return c
        } catch (e: Throwable) {
            c.disconnect()
            throw e
        }
    }

    private fun json(bytes: ByteArray): JsonObject = Json.parseToJsonElement(String(bytes, Charsets.UTF_8)) as JsonObject

    /** A build's description and its file lists are JSON, usually packed with zlib. */
    private fun meta(url: String): JsonObject {
        val raw = http(url, null)
        val text = if (raw.isNotEmpty() && raw[0] == '{'.code.toByte()) raw else {
            val inf = Inflater()
            try {  // end() also when the data is damaged (DataFormatException): the native z_stream is freed
                inf.setInput(raw)
                val out = ByteArrayOutputStream()
                val buf = ByteArray(64 * 1024)
                while (!inf.finished()) {
                    val n = inf.inflate(buf)
                    if (n == 0 && (inf.needsInput() || inf.needsDictionary())) break
                    out.write(buf, 0, n)
                }
                out.toByteArray()
            } finally {
                inf.end()
            }
        }
        return json(text)
    }

    // ---------------------------------------------------------------- the account

    private fun tokensFrom(o: JsonObject): Tokens {
        val access = o.str("access_token")
        val refresh = o.str("refresh_token")
        if (access.isEmpty() || refresh.isEmpty()) throw IllegalStateException("GOG gave no tokens: keys ${o.keys}")
        return Tokens(access, refresh, System.currentTimeMillis() + (o.long("expires_in").takeIf { it > 0 } ?: 3600L) * 1000, o.str("user_id"))
    }

    /** Exchanges the one-time code of the sign-in page for tokens. */
    fun exchange(code: String): Tokens = tokensFrom(json(http(
        "$TOKEN_URL?client_id=$CLIENT_ID&client_secret=$CLIENT_SECRET&grant_type=authorization_code&code=${enc(code)}&redirect_uri=${enc(REDIRECT)}", null)))

    /** New tokens for old ones; GOG's access token lives about an hour. */
    fun refresh(t: Tokens): Tokens = tokensFrom(json(http(
        "$TOKEN_URL?client_id=$CLIENT_ID&client_secret=$CLIENT_SECRET&grant_type=refresh_token&refresh_token=${enc(t.refresh)}", null)))

    /** The account's games, every page of GOG's list. */
    fun library(t: Tokens): List<Game> {
        val out = ArrayList<Game>()
        var page = 1
        var pages = 1
        while (page <= pages && page <= 200) {
            val o = json(http("https://embed.gog.com/account/getFilteredProducts?mediaType=1&page=$page", t.access))
            pages = o.long("totalPages").toInt().coerceAtLeast(1)
            val products = o["products"] as? JsonArray
            if (products == null) { log("gog: the list has no \"products\": keys ${o.keys}"); break }
            for (p in products) {
                val g = p as? JsonObject ?: continue
                val works = g["worksOn"] as? JsonObject
                if (works == null && out.isEmpty()) log("gog: a product without \"worksOn\": keys ${g.keys}")
                out += Game(g.str("id"), g.str("title"), (works?.get("Mac") as? JsonPrimitive)?.content == "true", g.str("image"))
            }
            page++
        }
        log("gog: ${out.size} games in the list, ${out.count { it.mac }} marked for Mac")
        return out
    }

    /** The ids of everything the account owns (games and add-ons). */
    fun owned(t: Tokens): Set<String> {
        val o = json(http("https://embed.gog.com/user/data/games", t.access))
        return (o["owned"] as? JsonArray)?.mapNotNull { (it as? JsonPrimitive)?.content }?.toSet() ?: emptySet()
    }

    internal fun secureLink(product: String, t: Tokens): List<Endpoint> {
        val o = json(http("https://content-system.gog.com/products/$product/secure_link?_version=2&generation=2&path=/", t.access))
        val urls = o["urls"] as? JsonArray ?: throw IllegalStateException("GOG's answer has no \"urls\": keys ${o.keys}")
        val list = urls.mapNotNull { it as? JsonObject }.sortedBy { it.long("priority") }.mapNotNull { u ->
            val params = (u["parameters"] as? JsonObject)?.mapValues { (_, v) -> (v as? JsonPrimitive)?.content ?: v.toString() } ?: return@mapNotNull null
            val format = u.str("url_format")
            if (format.isEmpty() || "path" !in params) null else Endpoint(u.str("endpoint_name"), format, params)
        }
        log("gog: ${list.size} servers for product $product: ${list.joinToString { it.name }}")
        return list
    }

    // ---------------------------------------------------------------- a game's Mac build (public)

    /** The Mac builds GOG has of a product, the newest first; empty when it has none in this form. */
    fun builds(product: String): List<Build> {
        val o = try {
            json(http("https://content-system.gog.com/products/$product/os/osx/builds?generation=2", null))
        } catch (e: HttpError) {
            if (e.code == 404) return emptyList() else throw e
        }
        return (o["items"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }.map {
            Build(it.str("build_id"), it.str("version_name"), it.str("link"), (it["branch"] as? JsonPrimitive)?.takeIf { b -> b.isString }?.content,
                it.long("generation").toInt())
        }
    }

    /** The build the store gives by default: the newest public one of generation 2 (a build on a branch is a beta). */
    fun publicBuild(all: List<Build>): Build? = all.firstOrNull { it.branch == null && it.generation == 2 }

    /** The product whose files are installed for a game of the list, and its Mac build; [build] is null when there is none. */
    class Installable(val product: String, val build: Build?)

    /**
     * Where the Mac build of [g] is: its own, or, for a pack GOG marks for Mac that has no files of its own
     * ("Cyberpunk 2077", 2093619782), that of the one game in it that has a Mac build. A pack with several such games,
     * or whose game is in the account's list itself ([listed]), is left without one.
     */
    fun installable(g: Game, listed: Set<String>): Installable {
        publicBuild(builds(g.id))?.let { return Installable(g.id, it) }
        if (!g.mac) return Installable(g.id, null)
        val found = includedGames(g.id).mapNotNull { id -> publicBuild(builds(id))?.let { Installable(id, it) } }
        val one = found.singleOrNull()?.takeIf { it.product !in listed } ?: return Installable(g.id, null)
        log("gog: ${g.id} ${g.title} is a pack: its game ${one.product} has the Mac build ${one.build?.version}")
        return one
    }

    /** The products a pack is made of (public); empty for a game. */
    fun includedGames(product: String): List<String> {
        val o = try {
            json(http("https://api.gog.com/v2/games/$product", null))
        } catch (e: HttpError) {
            if (e.code == 404) return emptyList() else throw e
        }
        return ((o["_links"] as? JsonObject)?.get("includesGames") as? JsonArray).orEmpty()
            .mapNotNull { (it as? JsonObject)?.str("href")?.let { h -> Regex("/games/(\\d+)").find(h)?.groupValues?.get(1) } }.distinct()
    }

    /**
     * Lays out the newest public Mac build of [product] ([publicBuild]): its English and all-language parts, and those of add-ons the
     * account owns ([owned]). Needs no account itself. Throws with the reason when the game cannot be installed so.
     */
    fun plan(product: String, title: String, dest: File, journalDir: File, owned: Set<String>, prep: StorePrep? = null,
             tokens: () -> Tokens): Prepared {
        val all = builds(product)
        prep?.check()
        val newest = publicBuild(all)
            ?: throw IllegalStateException(if (all.isEmpty()) "GOG has no Mac build of this game in the form its client installs (only an installer package, or none)"
            else "GOG has no public Mac build of generation 2 of this game (${all.size} other builds)")
        // Always the newest (user, 2026-12-11: the launcher is general, what a store gives now must run; up to 0.3.26
        // Cyberpunk 2077 was held at 2.5_macOS_v2 for a file list that no longer exists).
        val build = newest
        val m = meta(build.link)
        val base = build.link.substringBefore("/meta/")
        if (m.long("version") != 2L || base == build.link) throw IllegalStateException("a build description this code does not know: version ${m["version"]}, ${build.link}")
        val byPath = LinkedHashMap<String, StoreDownload.Item>()
        val folders = LinkedHashSet<String>()
        val linkItems = ArrayList<ImageFs.Item>()
        val notes = ArrayList<String>()
        val used = ArrayList<String>()
        val wanted = ArrayList<Pair<String, String>>()  // (owner, manifest hash)
        for (d in (m["depots"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }) {
            val languages = (d["languages"] as? JsonArray).orEmpty().mapNotNull { (it as? JsonPrimitive)?.content }
            val owner = d.str("productId")
            val hash = d.str("manifest")
            when {
                !(languages.any { it == "*" || it.equals("en-US", true) || it.equals("en", true) }) -> { if (languages.size == 1) notes += "language pack (${languages[0]})"; continue }
                owner != product && owner !in owned -> { notes += "add-on $owner (not owned)"; continue }
                hash.length < 4 -> { log("gog: a depot without a manifest: $d"); continue }
            }
            used += hash
            wanted += owner to hash
        }
        // The depots' file lists are asked for together (a few at a time): one after another they added up.
        val started = System.nanoTime()
        prep?.progress(0, wanted.size.toLong())
        val got = java.util.concurrent.atomic.AtomicInteger(0)
        val pool = java.util.concurrent.Executors.newFixedThreadPool(wanted.size.coerceIn(1, 4)) { r -> Thread(r, "mlr-gog-meta").apply { isDaemon = true } }
        val metas = try {
            wanted.map { (_, hash) ->
                pool.submit<JsonObject> {
                    meta("$base/meta/${hash.substring(0, 2)}/${hash.substring(2, 4)}/$hash").also { prep?.progress(got.incrementAndGet().toLong(), wanted.size.toLong()) }
                }
            }.map { f -> awaitOrCancel(f, prep) }
        } finally {
            pool.shutdownNow()
        }
        log("gog: ${wanted.size} file lists read in ${(System.nanoTime() - started) / 1_000_000} ms")
        for ((index, pair) in wanted.withIndex()) {
            val owner = pair.first
            val dm = metas[index]
            val items = ((dm["depot"] as? JsonObject)?.get("items") as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }
            for (i in items) {
                val path = StoreDownload.cleanPath(i.str("path")) ?: throw IllegalStateException("a path that leaves the folder: ${i.str("path")}")
                when (val type = i.str("type")) {
                    "DepotDirectory" -> folders += path
                    "DepotLink" -> linkItems += ImageFs.Item(path, false, true, 0, false, 0, Unit, linkTarget = i.str("target"))
                    "DepotFile" -> {
                        var at = 0L
                        val chunks = (i["chunks"] as? JsonArray).orEmpty().mapNotNull { it as? JsonObject }.map { c ->
                            val size = c.long("size").toInt()
                            // A damaged manifest is refused here, with the file's name, instead of failing later on
                            // substring() of a short hash or on a zero-length download.
                            val cmd5 = c.str("compressedMd5")
                            if (cmd5.length != 32 || c.long("compressedSize") !in 1..Int.MAX_VALUE.toLong() || size < 0) {
                                throw IllegalStateException("a damaged chunk record in the manifest of $path")
                            }
                            StoreDownload.Chunk(hex(c.str("md5")), at, size, ChunkRef(c.str("compressedMd5"), c.long("compressedSize").toInt())).also { at += size }
                        }
                        // GOG gives a file's own MD5 only when it has several chunks; with one chunk it is the chunk's.
                        val whole = i.str("md5").takeIf { it.isNotEmpty() }?.let { hex(it) } ?: chunks.singleOrNull()?.id ?: ByteArray(0)
                        val flags = (i["flags"] as? JsonArray).orEmpty().mapNotNull { (it as? JsonPrimitive)?.content }
                        byPath[path] = StoreDownload.Item(path, at, whole, owner, chunks, "executable" in flags)
                    }
                    else -> log("gog: an item of an unknown type \"$type\" is left out: $path")
                }
            }
        }
        val content = "gog $product ${build.id} " + used.joinToString(",")
        val plan = StoreDownload.layOut(title, dest, journalDir, byPath.values, folders, linkItems, notes.distinct(), content)
        log("gog: plan for $title (${build.version}): ${plan.files.size} files, ${plan.bytes} bytes; left out: ${notes.distinct()}; " +
            "${plan.links.size} links as copies, ${plan.skippedLinks.size} links left out")
        return Prepared(plan, build, product, this, tokens)
    }

    companion object {
        // The identity of GOG's own client, as published in the community's description of GOG's API and used by
        // every open client of GOG: GOG issues tokens for downloading only to it.
        const val CLIENT_ID = "46899977096215655"
        const val CLIENT_SECRET = "9d85c43b1482497dbbce61f6e4aa173a433796eeae2ca8c5f6129f2dc4de46d9"
        const val REDIRECT = "https://embed.gog.com/on_login_success?origin=client"
        const val TOKEN_URL = "https://auth.gog.com/token"
        /** GOG's sign-in page; when the player has signed in it goes to [REDIRECT] with "code=..." added. */
        val AUTH_URL = "https://auth.gog.com/auth?client_id=$CLIENT_ID&redirect_uri=${enc(REDIRECT)}&response_type=code&layout=client2"

        private fun enc(s: String): String = URLEncoder.encode(s, "UTF-8")

        /** The result of [f]; throws [StorePrep.Cancelled] as soon as [prep] is cancelled, and the task's own error as it is. */
        fun <T> awaitOrCancel(f: java.util.concurrent.Future<T>, prep: StorePrep?): T {
            while (true) {
                if (prep != null && prep.cancelled) { f.cancel(true); prep.check() }
                try {
                    return f.get(200, java.util.concurrent.TimeUnit.MILLISECONDS)
                } catch (_: java.util.concurrent.TimeoutException) {
                } catch (e: java.util.concurrent.ExecutionException) {
                    throw e.cause ?: e
                }
            }
        }

        /** The one-time code in the address the sign-in page ends on; null for any other address. */
        fun codeFrom(url: String): String? {
            if (!url.startsWith("https://embed.gog.com/on_login_success")) return null
            return Regex("[?&]code=([^&#]+)").find(url)?.groupValues?.get(1)
        }

        private fun hex(s: String): ByteArray {
            if (s.length % 2 != 0 || s.any { Character.digit(it, 16) < 0 }) throw IllegalStateException("not a checksum: $s")
            return ByteArray(s.length / 2) { ((Character.digit(s[2 * it], 16) shl 4) or Character.digit(s[2 * it + 1], 16)).toByte() }
        }

        /** Unpacks a zlib stream into [dest]; returns the length. Throws when it does not fit or is cut short. */
        fun inflate(packed: ByteArray, dest: ByteArray): Int = inflate(packed.inputStream(), dest)

        /** The same, read from [input] piece by piece: the packed data is never in memory as a whole. */
        fun inflate(input: java.io.InputStream, dest: ByteArray): Int {
            val inf = Inflater()
            try {
                val piece = ByteArray(64 * 1024)
                val beyond = ByteArray(1)  // a full [dest]: the stream's end (its checksum) is still read, with no room for more data
                var n = 0
                while (!inf.finished()) {
                    if (inf.needsInput()) {
                        val got = input.read(piece)
                        if (got < 0) throw java.io.EOFException("the chunk's data is cut short")
                        inf.setInput(piece, 0, got)
                    }
                    val got = if (n < dest.size) inf.inflate(dest, n, dest.size - n) else inf.inflate(beyond)
                    if (got > 0 && n == dest.size) throw StoreDownload.DamagedChunk("the chunk is longer than ${dest.size} bytes")
                    n += got
                    if (got == 0 && inf.needsDictionary()) throw StoreDownload.DamagedChunk("the chunk wants a dictionary")
                }
                return n
            } catch (e: java.util.zip.DataFormatException) {
                throw StoreDownload.DamagedChunk("the chunk cannot be unpacked: ${e.message}")
            } finally {
                inf.end()
            }
        }

        private fun JsonObject.str(key: String): String = (this[key] as? JsonPrimitive)?.content ?: ""
        private fun JsonObject.long(key: String): Long = (this[key] as? JsonPrimitive)?.content?.toLongOrNull() ?: 0L
        private fun JsonArray?.orEmpty(): List<JsonElement> = this ?: emptyList()
    }
}
