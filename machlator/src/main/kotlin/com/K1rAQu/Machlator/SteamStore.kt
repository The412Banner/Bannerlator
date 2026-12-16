package com.K1rAQu.Machlator

import android.content.Context
import `in`.dragonbra.javasteam.steam.cdn.Server
import org.bouncycastle.jce.provider.BouncyCastleProvider
import java.io.File
import java.security.Security
import java.util.concurrent.CompletableFuture
import java.util.concurrent.TimeUnit

/**
 * EXPERIMENTAL (branch experimental/steam): everything of the Steam store that outlives a screen - the session, the
 * sign-in in progress, the cached list of the account's Mac games, and the one download that may be running. The
 * Store tab (StoreTab.kt) draws this state and calls its actions; a rotated or reopened screen finds it as it was.
 *
 * Kept on disk: the account's name and the refresh token Steam issued (private settings "machlator_steam"; never the
 * password), the list of games (files/store/steam_library.tsv), the download in progress (files/store/steam_download.tsv
 * and the downloader's journal beside it).
 */
object SteamStore {
    enum class Auth { SIGNED_OUT, BUSY, WAIT_APP, NEED_CODE, QR, SIGNED_IN }

    class Prepared(val game: SteamSession.Game, val steam: SteamDownload.Prepared, val exe: StoreDownload.Executable?,
                   /** The wrapper of a Windows game the file list shows (eON, Cider, Wine); null for none. */
                   val wrapper: WrapperCheck.Found?,
                   val room: Long, val free: Long,
                   /** Bytes not on disk yet (all of them for a new download). */ val remaining: Long) {
        val plan: StoreDownload.Plan get() = steam.plan
    }

    // ---- sign-in and library
    @Volatile var auth = Auth.SIGNED_OUT; private set
    @Volatile var busyText = ""; private set
    @Volatile var error: String? = null
    @Volatile var qrUrl: String? = null; private set
    /** While [auth] is NEED_CODE: "" for the Steam app's code, else the masked address a code was mailed to. */
    @Volatile var codeMailedTo = ""; private set
    @Volatile var codeWasWrong = false; private set
    @Volatile var account: String? = null; private set
    @Volatile var games: List<SteamSession.Game> = emptyList(); private set
    /** The add-ons (DLC) the account owns for those games, as Steam describes them. */
    @Volatile var addOns: List<SteamSession.Game> = emptyList(); private set
    @Volatile var gamesOnAccount = 0; private set
    @Volatile var updatedAt = 0L; private set
    @Volatile var refreshing = false; private set

    /** Called on any thread when what the tab shows changed. */
    @Volatile var onChange: (() -> Unit)? = null

    private var session: SteamSession? = null
    private var sessionReady = false
    private var codeAnswer: CompletableFuture<String?>? = null
    @Volatile private var generation = 0
    private var loaded = false
    private val logLines = ArrayList<String>()

    private fun log(line: String) {
        StoreLog.i("MLR_STEAM", line)
        synchronized(logLines) { logLines += line; if (logLines.size > 40) logLines.removeAt(0) }
    }
    fun recentLog(): String = synchronized(logLines) { logLines.joinToString("\n") }

    private fun changed() { onChange?.invoke() }
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE)
    private fun dir(ctx: Context) = File(ctx.filesDir, "store").apply { mkdirs() }
    private fun libraryFile(ctx: Context) = File(dir(ctx), "steam_library.tsv")

    /** Reads what was kept on disk; cheap, safe to call on every opening of the tab. */
    @Synchronized
    fun load(ctx: Context) {
        if (loaded) return
        loaded = true
        // Android's own "BC" provider is a cut-down one; JavaSteam needs the full Bouncy Castle under that name.
        runCatching {
            if (Security.getProvider("BC")?.javaClass != BouncyCastleProvider::class.java) {
                Security.removeProvider("BC")
                Security.addProvider(BouncyCastleProvider())
            }
        }.onFailure { log("security provider: $it") }
        val p = prefs(ctx)
        account = p.getString("account", null)
        if (account != null && p.getString("token", null) != null) auth = Auth.SIGNED_IN
        readLibrary(ctx)
        readArch(ctx)
        StoreJob.register("steam", preparer)
    }

    // ---------------------------------------------------------------- the cached list

    private fun clean(s: String) = s.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ')

    /**
     * Version 6 (0.3.98): the launch options of each game, and the games that say "Mac" but have no Mac files. A list
     * of version 5 is used as it is and read from Steam again at the next opening of the tab ([outdated]).
     */
    private const val LIBRARY_MAGIC = "machlator-steam-library 6"
    private const val LIBRARY_MAGIC_5 = "machlator-steam-library 5"

    /** The kept list is of an older version of the launcher: it is read anew when the tab opens. */
    @Volatile var outdated = false; private set

    /** A launch option in one field of the list: its three parts with "|" between them. */
    private fun packed(l: SteamSession.Launch) = listOf(l.app, l.description, l.type).joinToString("|") { clean(it).replace('|', ' ').replace(';', ' ') }

    private fun writeLibrary(ctx: Context) {
        val sb = StringBuilder("$LIBRARY_MAGIC\t${clean(account ?: "")}\t$updatedAt\t$gamesOnAccount\n")
        for (g in games + addOns) {
            sb.append(g.appId).append('\t').append(clean(g.name)).append('\t').append(clean(g.osExtended)).append('\t').append(clean(g.osList)).append('\t')
            sb.append(g.depots.joinToString(";") { d -> listOf(d.id, d.os, d.arch, d.bytes, d.language, d.manifestId, d.dlcAppId, d.fromAppId).joinToString("|") })
            sb.append('\t').append(clean(g.picture)).append('\t').append(clean(g.type)).append('\t').append(g.parent)
            sb.append('\t').append(g.macLaunch.joinToString(";") { packed(it) }).append('\n')
        }
        val tmp = File(libraryFile(ctx).path + ".tmp")
        tmp.writeText(sb.toString())
        tmp.renameTo(libraryFile(ctx))
    }

    private fun readLibrary(ctx: Context) {
        runCatching {
            val f = libraryFile(ctx)
            if (!f.isFile) return
            val lines = f.readLines()
            val head = lines.firstOrNull()?.split('\t') ?: return
            if (head.size < 4 || head[0] !in setOf(LIBRARY_MAGIC, LIBRARY_MAGIC_5) || head[1] != (account ?: "")) return
            outdated = head[0] != LIBRARY_MAGIC
            val list = ArrayList<SteamSession.Game>()
            for (line in lines.drop(1)) {
                val p = line.split('\t')
                if (p.size < 5) continue
                val depots = p[4].split(';').filter { it.isNotEmpty() }.mapNotNull { d ->
                    val q = d.split('|')
                    if (q.size < 8) null else SteamSession.Depot(q[0].toInt(), q[1], q[2], q[3].toLong(), q[4], q[5].toLong(), q[6].toInt(), q[7].toInt())
                }
                val launch = p.getOrNull(8).orEmpty().split(';').mapNotNull { e ->
                    val q = e.split('|')
                    if (q.size < 3 || q[0].isEmpty()) null else SteamSession.Launch(q[0], q[1], q[2])
                }
                list += SteamSession.Game(p[0].toInt(), p[1], p.getOrNull(6) ?: "Game", p[3], depots, p[2], p.getOrNull(5) ?: "", p.getOrNull(7)?.toIntOrNull() ?: 0, launch)
            }
            games = list.filter { it.isGame }
            addOns = list.filter { it.isAddOn }
            updatedAt = head[2].toLongOrNull() ?: 0L
            gamesOnAccount = head[3].toIntOrNull() ?: 0
        }.onFailure { log("library cache: $it") }
    }

    // ---------------------------------------------------------------- the session

    /** A session that is connected and logged on with the kept token. Throws with the reason when that fails. */
    private fun session(ctx: Context): SteamSession = synchronized(logonLock) { sessionNow(ctx) }

    /** Held while Steam is connected to and logged on to (seconds, with a bad network minutes): not the object's own
     *  monitor, which [load] takes on the UI thread when the tab opens. */
    private val logonLock = Any()

    private fun sessionNow(ctx: Context): SteamSession {
        session?.let { if (sessionReady && it.alive) return it }
        val p = prefs(ctx)
        val name = p.getString("account", null)
        val token = p.getString("token", null)
        if (name == null || token == null) throw IllegalStateException(tr("Not signed in to Steam", "Нет входа в Steam", "Немає входу в Steam"))
        val s = connect()
        val r = s.logOn(name, token)
        if (r != "OK") {
            if (r == "InvalidPassword" || r == "AccessDenied" || r == "Expired" || r == "InvalidSignature") {
                // The token no longer works (signed out everywhere, or expired): a new sign-in is needed.
                p.edit().remove("token").apply()
                auth = Auth.SIGNED_OUT
            }
            throw IllegalStateException(tr("Steam refused the logon: ", "Steam отказал во входе: ", "Steam відмовив у вході: ") + r)
        }
        sessionReady = true
        readRegionNames(ctx.applicationContext, s)
        return s
    }

    /** Steam's list of download regions with their names (app 7's "client_cell_list"), read once a week. */
    private fun readRegionNames(app: Context, s: SteamSession) {
        val st = settings(app)
        val fresh = System.currentTimeMillis() - st.getLong("cell_names_at", 0L) < 7L * 24 * 3600 * 1000
        if (fresh && !st.getString("cell_names", "").isNullOrEmpty()) return
        worker("regions") {
            val list = SteamRegions.parse(s.appInfoText(7))
            if (list.isEmpty()) { log("region: Steam's description of its client has no list of download regions"); return@worker }
            st.edit().putString("cell_names", SteamRegions.encode(list)).putLong("cell_names_at", System.currentTimeMillis()).apply()
            log("region: Steam's list of download regions read: ${list.size} regions")
        }
    }

    /** Steam's own download regions with names; empty until read once after a logon. */
    fun namedRegions(ctx: Context): List<SteamRegions.Region> = SteamRegions.decode(settings(ctx).getString("cell_names", "") ?: "")

    private fun connect(): SteamSession {
        session?.close()
        sessionReady = false
        val s = SteamSession(::log)
        session = s
        if (!s.connect()) throw IllegalStateException(tr("No connection to Steam", "Нет связи со Steam", "Немає зв'язку зі Steam"))
        return s
    }

    private fun worker(name: String, work: () -> Unit) {
        Thread({
            try { work() } catch (e: Throwable) { log("$name: $e") }
        }, "mlr-steam-$name").start()
    }

    private fun device() = "Machlator (${android.os.Build.MODEL})"

    private fun signedIn(ctx: Context, s: SteamSession, signed: SteamSession.SignedIn, gen: Int) {
        if (gen != generation) return  // given up meanwhile: what Steam issued is not kept
        prefs(ctx).edit().putString("account", signed.account).putString("token", signed.refreshToken).apply()
        if (account != signed.account) { games = emptyList(); updatedAt = 0; gamesOnAccount = 0 }
        account = signed.account
        val r = s.logOn(signed.account, signed.refreshToken)
        if (r != "OK") throw IllegalStateException(tr("Steam refused the logon: ", "Steam отказал во входе: ", "Steam відмовив у вході: ") + r)
        sessionReady = true
        readRegionNames(ctx.applicationContext, s)
        if (gen != generation) return
        auth = Auth.SIGNED_IN
        error = null
        changed()
        refresh(ctx)
    }

    private fun failSignIn(gen: Int, why: String) {
        if (gen != generation) return
        auth = Auth.SIGNED_OUT
        error = why
        changed()
    }

    fun signInWithPassword(ctx: Context, name: String, password: String) {
        val app = ctx.applicationContext
        val gen = ++generation
        auth = Auth.BUSY; busyText = tr("Connecting to Steam…", "Соединение со Steam…", "З'єднання зі Steam…"); error = null
        changed()
        worker("signin") {
            try {
                val s = connect()
                val signed = s.signInWithPassword(device(), name, password,
                    askCode = { mailedTo, wrong ->
                        if (gen != generation) null else {
                            val answer = CompletableFuture<String?>()
                            codeAnswer = answer
                            codeMailedTo = mailedTo; codeWasWrong = wrong
                            auth = Auth.NEED_CODE
                            changed()
                            val code = runCatching { answer.get(10, TimeUnit.MINUTES) }.getOrNull()
                            if (gen == generation && code != null) { auth = Auth.BUSY; busyText = tr("Checking the code…", "Проверяю код…",
                                "Перевіряю код…"); changed() }
                            code
                        }
                    },
                    onWaitingForApp = { if (gen == generation) { auth = Auth.WAIT_APP; changed() } },
                ) ?: throw IllegalStateException(tr("Steam did not let in: ", "Steam не пустил: ", "Steam не пустив: ") + s.lastError)
                signedIn(app, s, signed, gen)
            } catch (e: Throwable) {
                log("sign-in: $e")
                failSignIn(gen, e.message ?: e.toString())
            }
        }
    }

    fun submitCode(code: String) { codeAnswer?.complete(code.trim().ifEmpty { null }) }

    fun signInWithQr(ctx: Context) {
        val app = ctx.applicationContext
        val gen = ++generation
        auth = Auth.BUSY; busyText = tr("Connecting to Steam…", "Соединение со Steam…", "З'єднання зі Steam…"); error = null; qrUrl = null
        changed()
        worker("qr") {
            try {
                val s = connect()
                val signed = s.signInWithQr(device()) { url ->
                    if (gen == generation) { qrUrl = url; auth = Auth.QR; changed() }
                } ?: throw IllegalStateException(tr("The sign-in was not confirmed", "Вход не был подтверждён", "Вхід не було підтверджено"))
                signedIn(app, s, signed, gen)
            } catch (e: Throwable) {
                log("QR sign-in: $e")
                failSignIn(gen, e.message ?: e.toString())
            }
        }
    }

    /** Gives a sign-in in progress up and goes back to the form. */
    fun cancelSignIn() {
        generation++
        codeAnswer?.complete(null)
        auth = Auth.SIGNED_OUT
        error = null
        val s = session
        session = null; sessionReady = false
        if (s != null) worker("close") { s.close() }
        changed()
    }

    fun signOut(ctx: Context) {
        generation++
        prefs(ctx).edit().clear().apply()
        SteamHost.signOut(ctx.applicationContext)
        libraryFile(ctx).delete()
        account = null; games = emptyList(); updatedAt = 0; gamesOnAccount = 0
        auth = Auth.SIGNED_OUT; error = null
        val s = session
        session = null; sessionReady = false
        if (s != null) worker("close") { s.close() }
        changed()
    }

    /** Reads the account's list of games again from Steam and replaces the cached one. */
    fun refresh(ctx: Context) {
        val app = ctx.applicationContext
        if (refreshing || auth != Auth.SIGNED_IN) return
        refreshing = true; error = null
        changed()
        worker("library") {
            try {
                val everything = session(app).ownedApps()
                val all = everything.filter { it.isGame }
                // Also those whose page says "Mac" and that have no Mac files: the long list says so.
                val mac = all.filter { it.hasMac || it.saysMac }.sortedBy { it.name.lowercase() }
                val macIds = mac.map { it.appId }.toSet()
                addOns = everything.filter { it.isAddOn && it.parent in macIds }.sortedBy { it.name.lowercase() }
                log("library: ${addOns.size} owned add-ons of those games, ${addOns.count { a -> mac.first { it.appId == a.parent }.let { g -> SteamDownload.addOnBytes(g, a) > 0 } }} with macOS files of their own")
                games = mac
                gamesOnAccount = all.size
                updatedAt = System.currentTimeMillis()
                outdated = false
                writeLibrary(app)
                // Games installed from here are named in the library as Steam names them now.
                if (GameLibrary.applyStoreTitles(app)) StoreJob.onLibraryChanged?.invoke()
                log("library: ${all.size} games, ${mac.size} for macOS (${mac.count { !it.hasMac }} of them without files), ${mac.count { it.macProcessor == SteamSession.MAC_ARM }} marked for Apple silicon, " +
                    "${mac.count { it.macProcessor == SteamSession.MAC_INTEL }} marked 64-bit only, ${mac.count { it.macProcessor == SteamSession.MAC_UNKNOWN }} unmarked")
                // A size Steam does not give is said out loud, with what the depots look like, so that the reason can be found.
                val sizeless = mac.filter { it.macBytes == 0L }
                log("library: ${sizeless.size} of ${mac.size} without a known size" + sizeless.take(12).joinToString("") { g ->
                    "\n   ${g.appId} ${g.name}: " + g.depots.joinToString(" ") { d -> "${d.id}[os=${d.os} lang=${d.language} dlc=${d.dlcAppId} from=${d.fromAppId} ${d.bytes}]" }
                })
            } catch (e: Throwable) {
                log("library: $e")
                error = e.message ?: e.toString()
            } finally {
                refreshing = false
                changed()
            }
            // Which of the games run here is read from their files in the background (kept by file list); what an
            // earlier look could not settle is tried again: the player asked for the list anew.
            checkProcessors(app, again = true)
        }
    }

    // ---------------------------------------------------------------- which games the stores' lists show

    /** Every Mac game of the account (with a mark on those that will not run), or only what runs on arm64 (the default). */
    fun showAll(ctx: Context): Boolean = settings(ctx).getBoolean("show_all_mac", false)

    fun setShowAll(ctx: Context, all: Boolean) {
        settings(ctx).edit().putBoolean("show_all_mac", all).apply()
        log("list: shown are ${if (all) "all Mac games" else "only the games that run on arm64"}")
    }

    // ---------------------------------------------------------------- the download region

    /** A download region Steam named in its answers: its cell id and the servers seen in it. */
    class Region(val cell: Int, val hosts: List<String>)

    /** Settings of the Steam part that are not the account's: kept when signing out. */
    private fun settings(ctx: Context) = ctx.getSharedPreferences("machlator_steam_settings", Context.MODE_PRIVATE)

    /** The chosen download region (cell id); 0: automatic, the one Steam gives at logon. */
    fun region(ctx: Context): Int = settings(ctx).getInt("cell", 0)

    /** The region Steam gave at the last logon; 0 when not known yet. */
    fun logonRegion(ctx: Context): Int = session?.logonCell?.takeIf { it != 0 } ?: settings(ctx).getInt("logon_cell", 0)

    fun setRegion(ctx: Context, cell: Int) {
        settings(ctx).edit().putInt("cell", cell).apply()
        log("region: download region set to ${if (cell == 0) "automatic" else "cell $cell"}")
    }

    /** The regions seen in Steam's lists of servers (each server says its cell), the logon's first. */
    fun regions(ctx: Context): List<Region> {
        val raw = settings(ctx).getString("cells", "") ?: ""
        val list = raw.split(';').mapNotNull { e ->
            val p = e.split(':')
            val cell = p.getOrNull(0)?.toIntOrNull() ?: return@mapNotNull null
            Region(cell, p.getOrNull(1).orEmpty().split(',').filter { it.isNotEmpty() })
        }
        val logon = logonRegion(ctx)
        return list.sortedWith(compareBy({ it.cell != logon }, { it.cell }))
    }

    private fun noteServers(ctx: Context, servers: List<Server>) {
        runCatching {
            val known = LinkedHashMap<Int, LinkedHashSet<String>>()
            for (r in regions(ctx)) known.getOrPut(r.cell) { LinkedHashSet() } += r.hosts
            for (s in servers) {
                val host = s.host ?: continue
                val set = known.getOrPut(s.cellId) { LinkedHashSet() }
                if (set.size < 6) set += host.substringBefore('.')
            }
            val e = settings(ctx).edit().putString("cells", known.entries.take(60).joinToString(";") { "${it.key}:${it.value.joinToString(",")}" })
            session?.logonCell?.takeIf { it != 0 }?.let { e.putInt("logon_cell", it) }
            e.apply()
        }
    }

    /**
     * The content servers to download from: of the chosen region, or Steam's own choice. [anyRegion]: after failures,
     * the automatic region's servers are added to the chosen one's, so a region that does not answer does not hold
     * the download up.
     */
    private fun servers(ctx: Context, s: SteamSession, anyRegion: Boolean = false): List<Server> {
        val cell = region(ctx)
        val chosen = s.contentServers(cellId = cell.takeIf { it > 0 })
        val list = if (anyRegion && cell > 0) (chosen + runCatching { s.contentServers() }.getOrDefault(emptyList())).distinctBy { it.host } else chosen
        noteServers(ctx, list)
        log("region: ${if (cell == 0) "automatic (logon cell ${s.logonCell})" else "cell $cell"}${if (anyRegion) " and any region" else ""}: " +
            "${list.size} servers: ${list.joinToString(" ") { "${it.host}[${it.cellId}]" }}")
        return list
    }

    /** For a download that keeps failing: a logged-on session and the servers of the chosen region and the automatic one. */
    private fun reconnect(ctx: Context): Pair<SteamSession, List<Server>> {
        val s = session(ctx)
        return s to servers(ctx, s, anyRegion = true)
    }

    private fun manifestCache(ctx: Context) = File(ctx.cacheDir, "steam_manifests")

    // ---------------------------------------------------------------- the processor, read from the games' files

    /** What a look at a game's executable found: [SteamSession.MAC_ARM], [SteamSession.MAC_INTEL], or [NO_EXECUTABLE]. */
    const val NO_EXECUTABLE = StoreListing.NOTHING

    /**
     * A kept result: the file lists it was read from, the processor, the wrapper the file list shows ("" for none), the
     * online services it carries ([StoreListing.notes]) and the rules it was made with ([StoreListing.RULE]).
     */
    class Checked(val key: String, val result: Int, val wrapper: String, val evidence: String, val notes: String = "", val rule: Int = 1)

    private val verified = java.util.concurrent.ConcurrentHashMap<Int, Checked>()  // app id -> result
    /** Games whose look failed in this run of the app (the network, Steam's servers), with the error: listed as not checked. */
    private val failures = java.util.concurrent.ConcurrentHashMap<Int, String>()
    @Volatile var archTotal = 0; private set
    @Volatile var archDone = 0; private set
    @Volatile var archRunning = false; private set
    @Volatile private var archStop = false
    /** Called on any thread after each game of a check: only the rows and the check's line need drawing again. */
    @Volatile var onArch: (() -> Unit)? = null

    private fun archFile(ctx: Context) = File(dir(ctx), "steam_processor.tsv")
    /** Names the file lists a result was read from (depot and manifest ids): after an update of the game it no longer applies. */
    private fun archKey(g: SteamSession.Game) = SteamDownload.depotsOf(g).first.joinToString(",") { "${it.depot.id}:${it.depot.manifestId}" }

    private fun readArch(ctx: Context) {
        runCatching {
            val f = archFile(ctx)
            if (f.isFile) for (line in f.readLines()) {
                val p = line.split('\t')
                if (p.size < 3) continue
                val c = Checked(p[1], p[2].toInt(), p.getOrNull(3) ?: "", p.getOrNull(4) ?: "", p.getOrNull(5) ?: "", p.getOrNull(6)?.toIntOrNull() ?: 1)
                // "Nothing found" of the older rules may have been a failed request: not believed.
                if (c.rule >= StoreListing.RULE || c.result != StoreListing.NOTHING) verified[p[0].toInt()] = c
            }
        }.onFailure { log("processor cache: $it") }
    }

    private fun checkedOf(g: SteamSession.Game): Checked? = verified[g.appId]?.takeIf { it.key == archKey(g) }

    /** The result of a look at the game's executable, when there was one and the game was not updated since; else null. */
    fun verifiedProcessor(g: SteamSession.Game): Int? = checkedOf(g)?.result

    /** The wrapper of a Windows game ("eON", "Cider", "Wine") the game's file list showed; null for none or not looked at. */
    fun wrapperOf(g: SteamSession.Game): String? = checkedOf(g)?.wrapper?.takeIf { it.isNotEmpty() }

    /** The processor of the Mac build: what its executable says when that was read, else what the publisher declared. */
    fun processorOf(g: SteamSession.Game): Int = when (verifiedProcessor(g)) {
        SteamSession.MAC_ARM -> SteamSession.MAC_ARM
        SteamSession.MAC_INTEL, NO_EXECUTABLE -> SteamSession.MAC_INTEL
        else -> g.macProcessor
    }

    /** A look found that the store has no Mac build of the game at all (Epic, which lists every game of the account). */
    const val NO_MAC_BUILD = StoreListing.NO_MAC

    /** Whether the publisher marked the game for Apple silicon. */
    fun declaredArm(g: SteamSession.Game): Boolean = g.macProcessor == SteamSession.MAC_ARM

    /** How the game stands on this phone: what its files say, else what is known without them ([StoreListing.state]). */
    fun stateOf(g: SteamSession.Game): StoreListing.State {
        if (!g.hasMac) return StoreListing.State.NO_FILES
        val c = checkedOf(g)
        return StoreListing.state(c?.result, c?.wrapper.orEmpty(), c?.evidence.orEmpty(), declaredArm(g), failures.containsKey(g.appId))
    }

    /** The online services the game carries libraries of ([StoreListing.notes]); "" when none or not looked at. */
    fun notesOf(g: SteamSession.Game): String = checkedOf(g)?.notes.orEmpty()

    private fun remember(ctx: Context, g: SteamSession.Game, result: Int, wrapper: WrapperCheck.Found?, reason: String, notes: String) {
        failures.remove(g.appId)
        verified[g.appId] = Checked(archKey(g), result, wrapper?.kind ?: "", clean(wrapper?.evidence?.joinToString("; ") ?: reason), notes, StoreListing.RULE)
        synchronized(verified) {
            runCatching {
                val tmp = File(archFile(ctx).path + ".tmp")
                tmp.writeText(verified.entries.joinToString("") { (id, c) ->
                    "$id\t${c.key}\t${c.result}\t${c.wrapper}\t${c.evidence}\t${c.notes}\t${c.rule}\n"
                })
                tmp.renameTo(archFile(ctx))
            }
        }
    }

    /** Keeps what a look found: the background check's, or an installation's, so that it is not read a second time. */
    private fun remember(ctx: Context, g: SteamSession.Game, look: StoreDownload.Look) =
        remember(ctx, g, look.result, look.wrapper, look.reason, look.notes)

    /** A plan's failure that says something about the game, not the network: kept like a result. */
    private fun definitive(e: Throwable): Boolean {
        val m = e.message ?: return false
        return m.contains("no macOS depot") || m.contains("no files to download") || m.contains("not owned") || m.contains("two files differ only in case")
    }

    /**
     * Reads, for every game of the list whose file lists were not looked at yet (or changed since), the file lists and
     * the first chunk of the executable Info.plist names, and keeps the processor and any wrapper (nothing is written
     * to the games' folders; the file lists are kept in the cache, so an installation later reads them from there).
     * [PARALLEL] games at a time; the games without the publisher's Apple silicon mark first. A failure of the network
     * is not kept: the game is listed as not checked and looked at again at the next reading of the list. [again]:
     * the list was read anew, so whatever is not settled is tried once more ([StoreListing.toCheck]).
     */
    fun checkProcessors(ctx: Context, again: Boolean = false) {
        val app = ctx.applicationContext
        val todo = games.filter { g -> g.hasMac && checkedOf(g).let { StoreListing.toCheck(it?.result, it?.rule ?: 0, again) } }
            .sortedBy { it.macProcessor == SteamSession.MAC_ARM }
        if (archRunning || todo.isEmpty() || auth != Auth.SIGNED_IN) return
        archRunning = true; archStop = false; archTotal = todo.size; archDone = 0
        onArch?.invoke()
        worker("processor") {
            val started = System.nanoTime()
            val next = java.util.concurrent.atomic.AtomicInteger(0)
            val failed = java.util.concurrent.atomic.AtomicInteger(0)
            try {
                val s = session(app)
                val servers = servers(app, s)
                if (servers.isEmpty()) throw IllegalStateException("no content server")
                val threads = (1..PARALLEL).map { n ->
                    Thread({
                        while (!archStop) {
                            val g = todo.getOrNull(next.getAndIncrement()) ?: break
                            try {
                                val steam = SteamDownload(session(app), ::log).plan(g, File(app.cacheDir, "steam_probe"), File(app.cacheDir, "steam_probe.journal"),
                                    servers, cacheDir = manifestCache(app))
                                val look = StoreDownload(steam, ::log).look(steam.plan)
                                remember(app, g, look)
                                log("processor: ${g.appId} ${g.name}: ${look.describe()}")
                            } catch (e: Throwable) {
                                if (definitive(e)) {
                                    remember(app, g, NO_EXECUTABLE, null, e.message ?: e.toString(), "")
                                    log("processor: ${g.appId} ${g.name}: nothing to run: ${e.message ?: e}")
                                } else {
                                    // A network error and the like: not kept, the game is looked at again next time.
                                    failures[g.appId] = e.message ?: e.toString()
                                    failed.incrementAndGet()
                                    log("processor: ${g.appId} ${g.name}: could not be read: ${e.message ?: e}")
                                }
                            }
                            synchronized(verified) { archDone++ }
                            onArch?.invoke()
                        }
                    }, "mlr-steam-processor-$n").apply { start() }
                }
                threads.forEach { it.join() }
            } catch (e: Throwable) {
                log("processor: the check could not start: ${e.message ?: e}")
            } finally {
                archRunning = false
                val mac = games
                val unmarked = mac.filter { it.macProcessor != SteamSession.MAC_ARM }
                log("processor: checked ${archDone} of ${todo.size} games in ${(System.nanoTime() - started) / 1_000_000} ms, ${failed.get()} not readable now; " +
                    "of ${mac.size} Mac games: ${mac.count { it.macProcessor == SteamSession.MAC_ARM }} marked for Apple silicon, " +
                    "${unmarked.count { verifiedProcessor(it) == SteamSession.MAC_ARM }} arm64 without the mark, " +
                    mac.groupingBy { stateOf(it) }.eachCount().entries.sortedBy { it.key }.joinToString(", ") { "${it.value} ${it.key}" })
                onArch?.invoke()
            }
        }
    }

    fun stopProcessorCheck() { archStop = true }

    // ---------------------------------------------------------------- installing

    /** The add-ons and the language the player chose for a game; kept, so that a continued download takes the same. */
    fun choiceFor(ctx: Context, game: SteamSession.Game): SteamDownload.Choice {
        val saved = prefs(ctx).getString("choice_${game.appId}", null) ?: return SteamDownload.Choice()
        val parts = saved.split('|')
        val ids = parts.getOrNull(1).orEmpty().split(',').mapNotNull { it.toIntOrNull() }.toSet()
        return SteamDownload.Choice(addOns.filter { it.parent == game.appId && it.appId in ids }, parts[0])
    }

    fun saveChoice(ctx: Context, game: SteamSession.Game, choice: SteamDownload.Choice) {
        prefs(ctx).edit().putString("choice_${game.appId}", choice.language + "|" + choice.addOns.joinToString(",") { it.appId.toString() }).apply()
    }

    /**
     * An installation of [appId] is done: the add-ons it holds are kept ([ids]: those whose depots were downloaded,
     * [StoreDownload.Plan.addOnIds]), with the owned add-ons that have no files of their own (part of the game's files,
     * installed with it). A game started with Steam is told this list ([installedAddOnIds]).
     */
    fun noteInstalledAddOns(ctx: Context, appId: String, ids: List<String>) {
        val id = appId.toIntOrNull() ?: return
        val game = games.firstOrNull { it.appId == id }
        val inGame = if (game == null) emptyList() else addOnsOf(game).filter { it.second == 0L }.map { it.first.appId.toString() }
        val all = (ids + inGame).distinct()
        prefs(ctx).edit().putString("installed_addons_$id", all.joinToString(",")).apply()
        log("install: add-ons of $appId on the phone: ${all.joinToString().ifEmpty { "none" }} (${ids.size} downloaded, ${inGame.size} in the game's own files)")
    }

    /**
     * The add-ons of [appId] the launcher installed: what the last installation kept; for a game installed before
     * 0.3.62, the add-ons the player chose for it (their download was that installation). Read in the game's process.
     */
    fun installedAddOnIds(ctx: Context, appId: Int): List<Int> {
        val p = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE)
        val kept = p.getString("installed_addons_$appId", null)
        val text = kept ?: p.getString("choice_$appId", null)?.split('|')?.getOrNull(1).orEmpty()
        return text.split(',').mapNotNull { it.trim().toIntOrNull() }.filter { it > 0 }.distinct()
    }

    /** The owned add-ons of [game], each with what it adds to a download (0: its content is part of the game). */
    fun addOnsOf(game: SteamSession.Game): List<Pair<SteamSession.Game, Long>> {
        return addOns.filter { it.parent == game.appId }.map { it to SteamDownload.addOnBytes(game, it) }
    }

    fun languagesOf(game: SteamSession.Game): List<String> = SteamDownload.languages(game, addOns.filter { it.parent == game.appId })

    /** One preparation of a game at a time: a new one waits until a cancelled one has let go of the journal. */
    private val prepareLocks = java.util.concurrent.ConcurrentHashMap<Int, Any>()

    /**
     * Reads the game's file lists, looks at its executable and its files, and - with [adopt] - at what the folder
     * already holds. [prep] shows each stage and can cancel between them ([StorePrep.Cancelled] is thrown).
     */
    private fun prepareNow(app: Context, game: SteamSession.Game, dest: File, prep: StorePrep?, adopt: Boolean): Prepared =
        synchronized(prepareLocks.getOrPut(game.appId) { Any() }) {
            prep?.check()
            val s = session(app)
            val servers = servers(app, s)
            if (servers.isEmpty()) throw IllegalStateException(tr("Steam named no content server", "Steam не назвал серверов с файлами",
                "Steam не назвав серверів із файлами"))
            prep?.stage(StorePrep.Stage.FILE_LISTS)
            val choice = choiceFor(app, game)
            val steam = SteamDownload(s, ::log).plan(game, dest,
                StoreJob.journalDir(app, "steam", game.appId.toString()), servers, choice = choice, cacheDir = manifestCache(app), prep = prep,
                reconnect = { reconnect(app) })
            prep?.stage(StorePrep.Stage.PROCESSOR)
            val down = StoreDownload(steam, ::log)
            val plan = steam.plan
            // Null: the servers did not give the executable; that is said in the dialog and not kept.
            val look = runCatching { down.look(plan) }.onFailure { log("executable: $it") }.getOrNull()
            val exe = look?.exe
            val wrapper = plan.wrapper
            if (look != null) log("prepare: ${game.name}: ${look.describe()}")
            // The kept result names the plain game's file lists: not a download with add-ons or a language pack.
            if (look != null && choice.addOns.isEmpty() && choice.language.isEmpty()) { remember(app, game, look); onArch?.invoke() }
            if (adopt) {
                prep?.stage(StorePrep.Stage.EXISTING)
                val (finished, _) = down.adoptExisting(plan, { d, t -> prep?.progress(d, t) }, { prep?.cancelled == true })
                if (!finished) prep?.check()
            }
            prep?.stage(StorePrep.Stage.ROOM)
            val journal = down.readJournal(plan)
            val p = Prepared(game, steam, exe, wrapper, down.roomNeeded(plan, journal), DmgInstallUi.freeBytes(plan.dest), down.remaining(plan, journal))
            prep?.finish("${game.name} prepared")
            p
        }

    /**
     * Reads the game's file lists, looks at its executable and at what the folder already holds (only the journal is
     * written, never the game's files). [done] gets the result or the reason it could not be made, on a worker
     * thread; nothing when [prep] was cancelled.
     */
    fun prepare(ctx: Context, game: SteamSession.Game, parent: File, prep: StorePrep, done: (Prepared?, String?) -> Unit) {
        val app = ctx.applicationContext
        worker("prepare") {
            val p = try { prepareNow(app, game, StoreJob.destFor(app, "steam", game.appId.toString(), parent, game.name, "Steam ${game.appId}"), prep, adopt = true) } catch (e: StorePrep.Cancelled) {
                log("prepare: ${game.name}: cancelled by the player")
                return@worker
            } catch (e: Throwable) {
                log("prepare: $e")
                if (definitive(e) && choiceFor(app, game).let { it.addOns.isEmpty() && it.language.isEmpty() }) {
                    remember(app, game, NO_EXECUTABLE, null, e.message ?: e.toString(), "")
                    onArch?.invoke()
                }
                if (!prep.cancelled) done(null, e.message ?: e.toString())
                return@worker
            }
            if (!prep.cancelled) done(p, null) else log("prepare: ${game.name}: cancelled by the player")
        }
    }

    fun start(ctx: Context, p: Prepared) = StoreJob.enqueue(ctx, "steam", p.game.appId.toString(), p.plan, p.steam, p.remaining)

    /** For a download kept from before: its file lists are read again, then it goes on from what is on disk. */
    private val preparer = StoreJob.Preparer { ctx, job, done ->
        val game = games.firstOrNull { it.appId.toString() == job.id }
        if (game == null) done(null, null, tr("The game is no longer in the list: refresh the library", "Игры уже нет в списке: обновите список",
            "Гри вже немає у списку: оновіть список"))
        else worker("resume") {
            try {
                val p = prepareNow(ctx.applicationContext, game, File(job.dest), job.prep, adopt = false)
                // No look at the room here: after an update of the game in the store the journal starts anew, and what
                // the folder holds is taken over only by StoreDownload.run, which then asks for what is really missing.
                done(p.plan, p.steam, null)
            } catch (e: StorePrep.Cancelled) {
                log("resume: stopped by the player")
                done(null, null, "stopped")
            } catch (e: Throwable) {
                log("resume: $e")
                done(null, null, e.message ?: e.toString())
            }
        }
    }

    /** Games whose processor is looked at together in the background. */
    private const val PARALLEL = 3
}
