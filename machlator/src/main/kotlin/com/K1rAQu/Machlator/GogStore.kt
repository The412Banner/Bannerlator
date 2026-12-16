package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * EXPERIMENTAL (branch experimental/steam): everything of the GOG store that outlives a screen - the tokens, the
 * cached list of the account's games - and its part of installing a game. The Store tab draws this state.
 *
 * NOT run against an account by the author: the parts that need one (signing in, the list, the chunks) follow the
 * community's description of GOG's API. What was checked on a PC is in tests/test_steam (GogTest.kt).
 *
 * Kept on disk: the tokens GOG issued (private settings "machlator_gog"; the password is typed on GOG's own page and
 * never reaches the launcher) and the list of games (files/store/gog_library.tsv).
 */
object GogStore {
    enum class Auth { SIGNED_OUT, WEB, BUSY, SIGNED_IN }

    class Prepared(val game: GogSession.Game, val gog: GogSession.Prepared, val exe: StoreDownload.Executable?,
                   val wrapper: WrapperCheck.Found?, val room: Long, val free: Long, val remaining: Long) {
        val plan: StoreDownload.Plan get() = gog.plan
    }

    @Volatile var auth = Auth.SIGNED_OUT; private set
    @Volatile var error: String? = null
    @Volatile var account: String? = null; private set
    /** Every game of the account; which of them have a Mac build that runs here says [stateOf]. */
    @Volatile var games: List<GogSession.Game> = emptyList(); private set
    /** The kept list is of a launcher up to 0.3.18, which left out the games GOG does not mark for Mac: read again. */
    @Volatile var outdated = false; private set
    @Volatile var gamesOnAccount = 0; private set
    @Volatile var updatedAt = 0L; private set
    @Volatile var refreshing = false; private set
    @Volatile var onChange: (() -> Unit)? = null

    private val session = GogSession(::log)
    private var tokens: GogSession.Tokens? = null
    private var owned: Set<String> = emptySet()
    private var loaded = false
    private val logLines = ArrayList<String>()

    private fun log(line: String) {
        StoreLog.i("MLR_GOG", line)
        synchronized(logLines) { logLines += line; if (logLines.size > 40) logLines.removeAt(0) }
    }
    fun recentLog(): String = synchronized(logLines) { logLines.joinToString("\n") }

    private fun changed() { onChange?.invoke() }
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("machlator_gog", Context.MODE_PRIVATE)
    private fun libraryFile(ctx: Context) = File(File(ctx.filesDir, "store").apply { mkdirs() }, "gog_library.tsv")
    private fun clean(s: String) = s.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ')

    @Synchronized
    fun load(ctx: Context) {
        if (loaded) return
        loaded = true
        StoreJob.register("gog", preparer)
        readArch(ctx)
        val p = prefs(ctx)
        val refresh = p.getString("refresh", null)
        if (refresh != null) {
            tokens = GogSession.Tokens(p.getString("access", "") ?: "", refresh, p.getLong("expires", 0L), p.getString("user", "") ?: "")
            account = p.getString("name", null)
            auth = Auth.SIGNED_IN
        }
        runCatching {
            val f = libraryFile(ctx)
            if (!f.isFile) return
            val lines = f.readLines()
            val head = lines.firstOrNull()?.split('\t') ?: return
            if (head.size < 4 || head[0] !in setOf(LIBRARY_HEAD, LIBRARY_HEAD_MAC_ONLY) || head[1] != (tokens?.userId ?: "")) return
            outdated = head[0] == LIBRARY_HEAD_MAC_ONLY
            games = lines.drop(1).mapNotNull { val q = it.split('\t'); if (q.size < 3) null else GogSession.Game(q[0], q[1], q.getOrNull(3) != "0", q[2]) }
            updatedAt = head[2].toLongOrNull() ?: 0L
            gamesOnAccount = head[3].toIntOrNull() ?: 0
        }.onFailure { log("library cache: $it") }
    }

    private fun save(ctx: Context, t: GogSession.Tokens) {
        tokens = t
        prefs(ctx).edit().putString("access", t.access).putString("refresh", t.refresh).putLong("expires", t.expiresAt).putString("user", t.userId).apply()
    }

    /** Tokens that are good for a while yet; GOG's access token lives about an hour and is renewed here. */
    private fun valid(ctx: Context): GogSession.Tokens = synchronized(renewLock) { validNow(ctx) }

    /** Held during a renewal (network): not the object's own monitor, which [load] takes on the UI thread. */
    private val renewLock = Any()

    private fun validNow(ctx: Context): GogSession.Tokens {
        val t = tokens ?: throw IllegalStateException(tr("Not signed in to GOG", "Нет входа в GOG", "Немає входу в GOG"))
        if (t.access.isNotEmpty() && t.expiresAt - System.currentTimeMillis() > 5 * 60_000) return t
        return try {
            session.refresh(t).also { if (tokens === t) save(ctx, it) }  // signed out meanwhile: not kept
        } catch (e: GogSession.HttpError) {
            if (e.code == 400 || e.code == 401) {
                // The kept token no longer works: a new sign-in is needed.
                prefs(ctx).edit().clear().apply()
                tokens = null
                auth = Auth.SIGNED_OUT
            }
            throw IllegalStateException(tr("GOG did not renew the sign-in: ", "GOG не продлил вход: ", "GOG не продовжив вхід: ") + e.message)
        }
    }

    private fun worker(name: String, work: () -> Unit) {
        Thread({ try { work() } catch (e: Throwable) { log("$name: $e") } }, "mlr-gog-$name").start()
    }

    /** The tab shows GOG's sign-in page. */
    fun beginWeb() { auth = Auth.WEB; error = null; changed() }

    /** Counts sign-ins given up: what GOG answers to one of them is not kept. */
    @Volatile private var generation = 0

    fun cancelSignIn() { if (auth == Auth.WEB || auth == Auth.BUSY) { generation++; auth = Auth.SIGNED_OUT; changed() } }

    /** The sign-in page ended with a one-time [code]: it is exchanged for tokens, then the list is read. */
    fun finishSignIn(ctx: Context, code: String) {
        val app = ctx.applicationContext
        if (auth == Auth.BUSY) return
        auth = Auth.BUSY; error = null
        val gen = ++generation
        changed()
        worker("signin") {
            try {
                val t = session.exchange(code)
                if (gen != generation) { log("sign-in: given up meanwhile, not kept"); return@worker }
                if (tokens?.userId != t.userId) { games = emptyList(); updatedAt = 0; gamesOnAccount = 0 }
                save(app, t)
                account = null
                auth = Auth.SIGNED_IN
                changed()
                refresh(app)
            } catch (e: Throwable) {
                log("sign-in: $e")
                if (gen != generation) return@worker
                auth = Auth.SIGNED_OUT
                error = e.message ?: e.toString()
                changed()
            }
        }
    }

    fun signOut(ctx: Context) {
        prefs(ctx).edit().clear().apply()
        libraryFile(ctx).delete()
        tokens = null; account = null; games = emptyList(); updatedAt = 0; gamesOnAccount = 0; owned = emptySet()
        auth = Auth.SIGNED_OUT; error = null
        changed()
    }

    /** Reads the account's list of games again from GOG and replaces the cached one. */
    fun refresh(ctx: Context) {
        val app = ctx.applicationContext
        if (refreshing || auth != Auth.SIGNED_IN) return
        refreshing = true; error = null
        changed()
        worker("library") {
            try {
                val t = valid(app)
                if (account == null) runCatching {
                    Regex("\"username\"\\s*:\\s*\"([^\"]*)\"").find(String(session.http("https://embed.gog.com/userData.json", t.access)))?.groupValues?.get(1)
                }.getOrNull()?.takeIf { it.isNotEmpty() }?.let { account = it; prefs(app).edit().putString("name", it).apply() }
                val all = session.library(t)
                owned = runCatching { session.owned(t) }.onFailure { log("owned: $it") }.getOrDefault(emptySet())
                games = all.sortedBy { it.title.lowercase() }
                outdated = false
                gamesOnAccount = all.size
                updatedAt = System.currentTimeMillis()
                val sb = StringBuilder("$LIBRARY_HEAD\t${t.userId}\t$updatedAt\t$gamesOnAccount\n")
                for (g in games) sb.append(clean(g.id)).append('\t').append(clean(g.title)).append('\t').append(clean(g.image)).append(if (g.mac) "\t1\n" else "\t0\n")
                val tmp = File(libraryFile(app).path + ".tmp")
                tmp.writeText(sb.toString())
                tmp.renameTo(libraryFile(app))
                // Games installed from here are named in the library as GOG names them now.
                if (GameLibrary.applyStoreTitles(app)) StoreJob.onLibraryChanged?.invoke()
            } catch (e: Throwable) {
                log("library: $e")
                error = e.message ?: e.toString()
            } finally {
                refreshing = false
                changed()
            }
            checkProcessors(app, askAgain = true)
        }
    }

    // ---------------------------------------------------------------- the processor, read from the games' files

    /**
     * A kept look at a game's Mac build: the build it was read from ("none" when GOG has no build its client installs),
     * the processor ([SteamSession.MAC_ARM], [SteamSession.MAC_INTEL], [SteamStore.NO_EXECUTABLE]), and the wrapper
     * its file list shows ("" for none). GOG declares no processor: this is the only source. [notes] and [rule] as in
     * [SteamStore.Checked].
     */
    class Checked(val key: String, val result: Int, val wrapper: String, val evidence: String, val notes: String = "", val rule: Int = 1)

    private val verified = java.util.concurrent.ConcurrentHashMap<String, Checked>()
    /** Games whose look failed in this run of the app, with the error: listed as not checked. */
    private val failures = java.util.concurrent.ConcurrentHashMap<String, String>()
    @Volatile var archTotal = 0; private set
    @Volatile var archDone = 0; private set
    @Volatile var archRunning = false; private set
    @Volatile private var archStop = false
    @Volatile var onArch: (() -> Unit)? = null

    private fun archFile(ctx: Context) = File(File(ctx.filesDir, "store").apply { mkdirs() }, "gog_processor.tsv")

    private fun readArch(ctx: Context) {
        runCatching {
            val f = archFile(ctx)
            if (f.isFile) for (line in f.readLines()) {
                val p = line.split('\t')
                if (p.size < 3) continue
                val c = Checked(p[1], p[2].toInt(), p.getOrNull(3) ?: "", p.getOrNull(4) ?: "", p.getOrNull(5) ?: "", p.getOrNull(6)?.toIntOrNull() ?: 1)
                // "Nothing found" of the older rules may have been a failed request: not believed ("none": no build at all).
                if (c.rule >= StoreListing.RULE || c.result != StoreListing.NOTHING || c.key == "none") verified[p[0]] = c
            }
        }.onFailure { log("processor cache: $it") }
    }

    private fun remember(ctx: Context, g: GogSession.Game, key: String, look: StoreDownload.Look) =
        remember(ctx, g, key, look.result, look.wrapper, look.reason, look.notes)

    private fun remember(ctx: Context, g: GogSession.Game, key: String, result: Int, wrapper: WrapperCheck.Found?, reason: String = "", notes: String = "") {
        failures.remove(g.id)
        verified[g.id] = Checked(key, result, wrapper?.kind ?: "", clean(wrapper?.evidence?.joinToString("; ") ?: reason), notes, StoreListing.RULE)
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

    fun verifiedProcessor(g: GogSession.Game): Int? = verified[g.id]?.result
    fun wrapperOf(g: GogSession.Game): String? = verified[g.id]?.wrapper?.takeIf { it.isNotEmpty() }

    fun notesOf(g: GogSession.Game): String = verified[g.id]?.notes.orEmpty()

    /**
     * How the game stands on this phone ([StoreListing.state]); null for a game that is not one for the Mac: GOG does
     * not mark it, and no Mac build was found (the list holds every game of the account).
     */
    fun stateOf(g: GogSession.Game): StoreListing.State? {
        val c = verified[g.id]
        if (!g.mac && (c == null || c.key == "none")) return null
        if (c?.key == "none") return StoreListing.State.NO_FILES
        return StoreListing.state(c?.result, c?.wrapper.orEmpty(), c?.evidence.orEmpty(), false, failures.containsKey(g.id))
    }

    private fun installable(g: GogSession.Game): GogSession.Installable = session.installable(g, games.mapTo(HashSet()) { it.id })

    /**
     * For every game of the list: the id of its current Mac build is read (one small request), and where it differs
     * from the kept one, the build's file lists and the first chunk of the executable Info.plist names. A few games at
     * a time; nothing is written to the games' folders; a failure of the network is not kept.
     *
     * GOG's own mark for Mac is not trusted ([GogSession.Game]): every game is asked about, the marked ones first. A
     * game not marked and found without a Mac build is asked about again only with [askAgain] (the list was read anew).
     */
    fun checkProcessors(ctx: Context, askAgain: Boolean = false) {
        val app = ctx.applicationContext
        val todo = games.filter { it.mac || askAgain || verified[it.id]?.key != "none" }.sortedBy { !it.mac }
        if (archRunning || todo.isEmpty() || auth != Auth.SIGNED_IN) return
        archRunning = true; archStop = false; archTotal = todo.size; archDone = 0
        onArch?.invoke()
        worker("processor") {
            val started = System.nanoTime()
            val next = java.util.concurrent.atomic.AtomicInteger(0)
            val failed = java.util.concurrent.atomic.AtomicInteger(0)
            val looked = java.util.concurrent.atomic.AtomicInteger(0)
            val shownAt = java.util.concurrent.atomic.AtomicLong(0)
            try {
                if (owned.isEmpty()) owned = runCatching { session.owned(valid(app)) }.getOrDefault(emptySet())
                val threads = (1..PARALLEL).map { n ->
                    Thread({
                        while (!archStop) {
                            val g = todo.getOrNull(next.getAndIncrement()) ?: break
                            try {
                                val from = installable(g)
                                val key = from.build?.id ?: "none"
                                val known = verified[g.id]
                                // A game without a Mac build has nothing to look at: only a new build is news.
                                if (known == null || known.key != key || (key != "none" && StoreListing.toCheck(known.result, known.rule, askAgain))) {
                                    looked.incrementAndGet()
                                    if (key == "none") {
                                        remember(app, g, key, SteamStore.NO_EXECUTABLE, null)
                                        if (g.mac) log("processor: ${g.id} ${g.title}: no Mac build GOG's client installs")
                                    } else {
                                        if (!g.mac) log("processor: ${g.id} ${g.title}: GOG does not mark it for Mac, but has the Mac build ${from.build?.version}")
                                        val gog = session.plan(from.product, g.title, File(app.cacheDir, "gog_probe"), File(app.cacheDir, "gog_probe.journal"), owned) { valid(app) }
                                        val look = StoreDownload(gog, ::log).look(gog.plan)
                                        remember(app, g, key, look)
                                        log("processor: ${g.id} ${g.title}: ${look.describe()}")
                                    }
                                }
                            } catch (e: Throwable) {
                                failures[g.id] = e.message ?: e.toString()
                                failed.incrementAndGet()
                                log("processor: ${g.id} ${g.title}: could not be read: ${e.message ?: e}")
                            }
                            synchronized(verified) { archDone++ }
                            // The whole list is drawn anew at each call: a few times a second is enough.
                            val now = System.nanoTime() / 1_000_000
                            val last = shownAt.get()
                            if (now - last >= 300 && shownAt.compareAndSet(last, now)) onArch?.invoke()
                        }
                    }, "mlr-gog-processor-$n").apply { start() }
                }
                threads.forEach { it.join() }
            } finally {
                archRunning = false
                log("processor: ${todo.size} GOG games, ${looked.get()} read anew in ${(System.nanoTime() - started) / 1_000_000} ms, " +
                    "${failed.get()} not readable now; Mac games: " +
                    todo.mapNotNull { stateOf(it) }.groupingBy { it }.eachCount().entries.sortedBy { it.key }.joinToString(", ") { "${it.value} ${it.key}" })
                onArch?.invoke()
            }
        }
    }

    fun stopProcessorCheck() { archStop = true }

    // ---------------------------------------------------------------- installing

    private val prepareLocks = java.util.concurrent.ConcurrentHashMap<String, Any>()

    private fun prepareNow(app: Context, game: GogSession.Game, dest: File, prep: StorePrep?, adopt: Boolean): Prepared =
        synchronized(prepareLocks.getOrPut(game.id) { Any() }) {
            prep?.check()
            valid(app)
            // Without the list of what the account owns the plan would leave the add-ons out and the game would be
            // installed without them: a failure here ends the preparation with its reason.
            if (owned.isEmpty()) owned = session.owned(valid(app))
            prep?.stage(StorePrep.Stage.FILE_LISTS)
            val gog = session.plan(installable(game).product, game.title, dest,
                StoreJob.journalDir(app, "gog", game.id), owned, prep) { valid(app) }
            prep?.stage(StorePrep.Stage.PROCESSOR)
            val down = StoreDownload(gog, ::log)
            // Null: GOG's servers did not give the executable; that is said in the dialog and not kept.
            val look = runCatching { down.look(gog.plan) }.onFailure { log("executable: $it") }.getOrNull()
            val exe = look?.exe
            val wrapper = gog.plan.wrapper
            if (look != null) { log("prepare: ${game.title}: ${look.describe()}"); remember(app, game, gog.build.id, look); onArch?.invoke() }
            if (adopt) {
                prep?.stage(StorePrep.Stage.EXISTING)
                val (finished, _) = down.adoptExisting(gog.plan, { d, t -> prep?.progress(d, t) }, { prep?.cancelled == true })
                if (!finished) prep?.check()
            }
            prep?.stage(StorePrep.Stage.ROOM)
            val journal = down.readJournal(gog.plan)
            val p = Prepared(game, gog, exe, wrapper, down.roomNeeded(gog.plan, journal), DmgInstallUi.freeBytes(gog.plan.dest), down.remaining(gog.plan, journal))
            prep?.finish("${game.title} prepared")
            p
        }

    /** Reads the game's Mac build, looks at its executable and at what the folder holds. [done] runs on a worker thread; not after a cancel. */
    fun prepare(ctx: Context, game: GogSession.Game, parent: File, prep: StorePrep, done: (Prepared?, String?) -> Unit) {
        val app = ctx.applicationContext
        worker("prepare") {
            val p = try { prepareNow(app, game, StoreJob.destFor(app, "gog", game.id, parent, game.title, "GOG ${game.id}"), prep, adopt = true) } catch (e: StorePrep.Cancelled) {
                log("prepare: ${game.title}: cancelled by the player")
                return@worker
            } catch (e: Throwable) {
                log("prepare: $e")
                if (!prep.cancelled) done(null, e.message ?: e.toString())
                return@worker
            }
            if (!prep.cancelled) done(p, null) else log("prepare: ${game.title}: cancelled by the player")
        }
    }

    fun start(ctx: Context, p: Prepared) = StoreJob.enqueue(ctx, "gog", p.game.id, p.plan, p.gog, p.remaining)

    /** For a download kept from before: the build is read again, then it goes on from what is on disk. */
    private val preparer = StoreJob.Preparer { ctx, job, done ->
        val game = games.firstOrNull { it.id == job.id }
        if (game == null) done(null, null, tr("The game is no longer in the list: refresh the library", "Игры уже нет в списке: обновите список",
            "Гри вже немає у списку: оновіть список"))
        else worker("resume") {
            try {
                val p = prepareNow(ctx.applicationContext, game, File(job.dest), job.prep, adopt = false)
                done(p.plan, p.gog, null)  // the room is asked for by StoreDownload.run, after its look at the folder
            } catch (e: StorePrep.Cancelled) {
                log("resume: stopped by the player")
                done(null, null, "stopped")
            } catch (e: Throwable) {
                log("resume: $e")
                done(null, null, e.message ?: e.toString())
            }
        }
    }

    private const val PARALLEL = 3
    private const val LIBRARY_HEAD = "machlator-gog-library 2"
    private const val LIBRARY_HEAD_MAC_ONLY = "machlator-gog-library 1"
}
