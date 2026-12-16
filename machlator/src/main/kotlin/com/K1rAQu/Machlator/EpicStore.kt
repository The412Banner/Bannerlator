package com.K1rAQu.Machlator

import android.content.Context
import org.json.JSONObject
import java.io.File
import java.io.RandomAccessFile

/**
 * EXPERIMENTAL (branch experimental/steam): everything of the Epic Games Store that outlives a screen - the sign-in,
 * the cached list of the account's Mac games, the look at each game's processor - and its part of installing and of
 * starting a game. The Store tab draws this state.
 *
 * NOT run against an account by the author (see [EpicSession]).
 *
 * Kept on disk, in the app's own storage:
 *   files/store/epic_auth.json       the refresh token Epic issued (with its expiry, the account's id and name); never
 *                                    the password, which is typed on Epic's own page. Read from the file every time:
 *                                    the ":game" process renews it too (Epic replaces the refresh token on each renewal).
 *   files/store/epic_library.tsv     the list of games
 *   files/store/epic_processor.tsv   what each game's Mac build was found to be built for
 *   files/store/epic_installed.tsv   games this store installed: folder, app, namespace (for starting them signed in)
 */
object EpicStore {
    enum class Auth { SIGNED_OUT, WEB, BUSY, SIGNED_IN }

    class Prepared(val game: EpicSession.Game, val epic: EpicSession.Prepared, val exe: StoreDownload.Executable?,
                   val wrapper: WrapperCheck.Found?, val room: Long, val free: Long, val remaining: Long) {
        val plan: StoreDownload.Plan get() = epic.plan
    }

    @Volatile var auth = Auth.SIGNED_OUT; private set
    @Volatile var error: String? = null
    @Volatile var account: String? = null; private set
    @Volatile var games: List<EpicSession.Game> = emptyList(); private set
    @Volatile var gamesOnAccount = 0; private set
    @Volatile var updatedAt = 0L; private set
    @Volatile var refreshing = false; private set
    @Volatile var onChange: (() -> Unit)? = null

    private val session = EpicSession(::log)
    private var loaded = false
    private val logLines = ArrayList<String>()
    /** The access token of this process; the refresh token is in [authFile]. */
    @Volatile private var access: EpicSession.Tokens? = null

    private fun log(line: String) {
        StoreLog.i("MLR_EPIC", line)
        synchronized(logLines) { logLines += line; if (logLines.size > 40) logLines.removeAt(0) }
    }
    fun recentLog(): String = synchronized(logLines) { logLines.joinToString("\n") }

    private fun changed() { onChange?.invoke() }
    private fun storeDir(ctx: Context) = File(ctx.filesDir, "store").apply { mkdirs() }
    private fun authFile(ctx: Context) = File(storeDir(ctx), "epic_auth.json")
    private fun libraryFile(ctx: Context) = File(storeDir(ctx), "epic_library.tsv")
    private fun installedFile(ctx: Context) = File(storeDir(ctx), "epic_installed.tsv")
    private fun clean(s: String) = s.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ')

    private fun writeAtomically(f: File, text: String) {
        val tmp = File(f.path + ".tmp")
        tmp.writeText(text)
        if (!tmp.renameTo(f)) { f.delete(); tmp.renameTo(f) }
    }

    // ---------------------------------------------------------------- the kept sign-in (both processes)

    private class Kept(val refresh: String, val refreshExpiresAt: Long, val accountId: String, val name: String)

    private fun readKept(ctx: Context): Kept? = runCatching {
        val f = authFile(ctx)
        if (!f.isFile) return null
        val o = JSONObject(f.readText())
        Kept(o.getString("refresh"), o.optLong("refreshExpiresAt"), o.optString("accountId"), o.optString("name"))
    }.onFailure { log("kept sign-in: $it") }.getOrNull()

    private fun keep(ctx: Context, t: EpicSession.Tokens) {
        access = t
        writeAtomically(authFile(ctx), JSONObject().put("refresh", t.refresh).put("refreshExpiresAt", t.refreshExpiresAt)
            .put("accountId", t.accountId).put("name", t.displayName).toString())
    }

    /** Renewals of the two processes one at a time: each uses (and replaces) the refresh token the other may just have replaced. */
    private fun <T> locked(ctx: Context, work: () -> T): T =
        RandomAccessFile(File(storeDir(ctx), "epic_auth.lock"), "rw").use { raf ->
            val lock = raf.channel.lock()
            try { work() } finally { lock.release() }
        }

    /** Tokens good for a while yet; renewed from the kept refresh token when needed. */
    private fun valid(ctx: Context): EpicSession.Tokens = synchronized(renewLock) { validNow(ctx) }

    /** Held during a renewal (network): not the object's own monitor, which [load] takes on the UI thread. */
    private val renewLock = Any()

    private fun validNow(ctx: Context): EpicSession.Tokens {
        access?.let { if (it.accessExpiresAt - System.currentTimeMillis() > 5 * 60_000) return it }
        return locked(ctx) {
            val kept = readKept(ctx) ?: throw IllegalStateException(tr("Not signed in to Epic", "Нет входа в Epic", "Немає входу в Epic"))
            try {
                session.refresh(kept.refresh).also { keep(ctx, it) }
            } catch (e: EpicSession.HttpError) {
                if (e.code == 400 || e.code == 401) {
                    // The kept token no longer works (expired or replaced): a new sign-in is needed.
                    authFile(ctx).delete()
                    access = null
                    auth = Auth.SIGNED_OUT
                    changed()
                }
                throw IllegalStateException(tr("Epic did not renew the sign-in: ", "Epic не продлил вход: ", "Epic не продовжив вхід: ") + e.message)
            }
        }
    }

    // ---------------------------------------------------------------- the launcher's state

    @Synchronized
    fun load(ctx: Context) {
        if (loaded) return
        loaded = true
        StoreJob.register("epic", preparer)
        readArch(ctx)
        val kept = readKept(ctx)
        if (kept != null) {
            account = kept.name.ifEmpty { null }
            auth = Auth.SIGNED_IN
        }
        runCatching {
            val f = libraryFile(ctx)
            if (!f.isFile) return
            val lines = f.readLines()
            val head = lines.firstOrNull()?.split('\t') ?: return
            // Version 1 (0.1.79) kept only games the Mac list named, which was none: read again.
            if (head.size < 4 || head[0] != LIBRARY_HEAD || head[1] != (kept?.accountId ?: "")) return
            games = lines.drop(1).mapNotNull { val q = it.split('\t'); if (q.size < 7) null else
                EpicSession.Game(q[0], q[1], q[2], q[3], q[4], q[5], q[6].toIntOrNull() ?: EpicSession.MAC_UNKNOWN) }
            updatedAt = head[2].toLongOrNull() ?: 0L
            gamesOnAccount = head[3].toIntOrNull() ?: 0
        }.onFailure { log("library cache: $it") }
    }

    private fun worker(name: String, work: () -> Unit) {
        Thread({ try { work() } catch (e: Throwable) { log("$name: $e") } }, "mlr-epic-$name").start()
    }

    /** The tab shows Epic's sign-in page. */
    fun beginWeb() { auth = Auth.WEB; error = null; changed() }

    /** Counts sign-ins given up: what Epic answers to one of them is not kept. */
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
                val before = readKept(app)?.accountId
                if (before != t.accountId) { games = emptyList(); updatedAt = 0; gamesOnAccount = 0 }
                locked(app) { keep(app, t) }
                account = t.displayName.ifEmpty { null }
                auth = Auth.SIGNED_IN
                log("signed in (account ${t.accountId.take(6)}…)")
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
        val app = ctx.applicationContext
        val t = access
        authFile(app).delete()
        libraryFile(app).delete()
        access = null; account = null; games = emptyList(); updatedAt = 0; gamesOnAccount = 0
        auth = Auth.SIGNED_OUT; error = null
        changed()
        if (t != null) worker("signout") { session.revoke(t) }
    }

    /** Reads the account's list of games again from Epic and replaces the cached one. */
    fun refresh(ctx: Context) {
        val app = ctx.applicationContext
        if (refreshing || auth != Auth.SIGNED_IN) return
        refreshing = true; error = null
        changed()
        worker("library") {
            try {
                val t = valid(app)
                val (fresh, total) = session.library(t)
                // A game whose catalog did not come this time keeps the title and picture it had (not its code name).
                val before = games.associateBy { it.appName }
                val list = fresh.map { g ->
                    val old = before[g.appName] ?: return@map g
                    val title = if (g.title == g.appName && old.title != old.appName) old.title else g.title
                    val image = g.image.ifEmpty { old.image }
                    if (title == g.title && image == g.image) g else EpicSession.Game(g.appName, g.namespace, g.catalogItemId, title, image, g.build, g.mac)
                }
                games = list.sortedBy { it.title.lowercase() }
                gamesOnAccount = total
                updatedAt = System.currentTimeMillis()
                val sb = StringBuilder("$LIBRARY_HEAD\t${t.accountId}\t$updatedAt\t$gamesOnAccount\n")
                for (g in games) sb.append(clean(g.appName)).append('\t').append(clean(g.namespace)).append('\t').append(clean(g.catalogItemId))
                    .append('\t').append(clean(g.title)).append('\t').append(clean(g.image)).append('\t').append(clean(g.build))
                    .append('\t').append(g.mac).append('\n')
                writeAtomically(libraryFile(app), sb.toString())
                // Games installed from here are named in the library as the catalog names them now.
                if (GameLibrary.applyStoreTitles(app)) StoreJob.onLibraryChanged?.invoke()
            } catch (e: Throwable) {
                log("library: $e")
                error = e.message ?: e.toString()
            } finally {
                refreshing = false
                changed()
            }
            checkProcessors(app, again = true)
        }
    }

    // ---------------------------------------------------------------- the processor, read from the games' files

    /** A kept look at a game's Mac build: the build, the processor ([SteamSession.MAC_ARM] ...), the wrapper ("" for none). */
    class Checked(val key: String, val result: Int, val wrapper: String, val evidence: String = "", val notes: String = "", val rule: Int = 1)

    private val verified = java.util.concurrent.ConcurrentHashMap<String, Checked>()
    /** Games whose look failed in this run of the app, with the error: listed as not checked. */
    private val failures = java.util.concurrent.ConcurrentHashMap<String, String>()
    @Volatile var archTotal = 0; private set
    @Volatile var archDone = 0; private set
    @Volatile var archRunning = false; private set
    @Volatile private var archStop = false
    @Volatile var onArch: (() -> Unit)? = null

    private fun archFile(ctx: Context) = File(storeDir(ctx), "epic_processor.tsv")

    private fun readArch(ctx: Context) {
        runCatching {
            val f = archFile(ctx)
            if (f.isFile) for (line in f.readLines()) {
                val p = line.split('\t')
                if (p.size < 3) continue
                val c = Checked(p[1], p[2].toInt(), p.getOrNull(3) ?: "", p.getOrNull(4) ?: "", p.getOrNull(5) ?: "", p.getOrNull(6)?.toIntOrNull() ?: 1)
                // "Nothing found" of the older rules may have been a failed request: not believed.
                if (c.rule >= StoreListing.RULE || c.result != StoreListing.NOTHING) verified[p[0]] = c
            }
        }.onFailure { log("processor cache: $it") }
    }

    private fun remember(ctx: Context, g: EpicSession.Game, key: String, look: StoreDownload.Look) =
        remember(ctx, g, key, look.result, look.wrapper, look.reason, look.notes)

    private fun remember(ctx: Context, g: EpicSession.Game, key: String, result: Int, wrapper: WrapperCheck.Found?, reason: String = "", notes: String = "") {
        failures.remove(g.appName)
        verified[g.appName] = Checked(key, result, wrapper?.kind ?: "", clean(wrapper?.evidence?.joinToString("; ") ?: reason), notes, StoreListing.RULE)
        synchronized(verified) {
            runCatching {
                writeAtomically(archFile(ctx), verified.entries.joinToString("") { (id, c) ->
                    "$id\t${c.key}\t${c.result}\t${c.wrapper}\t${c.evidence}\t${c.notes}\t${c.rule}\n"
                })
            }
        }
    }

    fun verifiedProcessor(g: EpicSession.Game): Int? = verified[g.appName]?.result
    fun wrapperOf(g: EpicSession.Game): String? = verified[g.appName]?.wrapper?.takeIf { it.isNotEmpty() }

    fun notesOf(g: EpicSession.Game): String = verified[g.appName]?.notes.orEmpty()

    /**
     * How the game stands on this phone ([StoreListing.state]); null for a game that is not one for the Mac (the list
     * holds every game of the account): Epic says so, or gave no Mac build of it.
     */
    fun stateOf(g: EpicSession.Game): StoreListing.State? {
        val c = verified[g.appName]
        if (g.mac == EpicSession.MAC_NO || c?.result == StoreListing.NO_MAC || (c == null && g.mac == EpicSession.MAC_UNKNOWN)) return null
        return StoreListing.state(c?.result, c?.wrapper.orEmpty(), c?.evidence.orEmpty(), false, failures.containsKey(g.appName))
    }

    /**
     * For every game whose current build was not looked at yet: its manifest, then Info.plist and the first piece of
     * the executable it names. A few games at a time; nothing is written to the games' folders. [again]: the list was
     * read anew, so whatever is not settled is tried once more ([StoreListing.toCheck]).
     */
    fun checkProcessors(ctx: Context, again: Boolean = false) {
        val app = ctx.applicationContext
        // Games Epic's signs say have no Mac build are not looked at (shown only with all games, as such).
        val todo = games.filter { it.mac != EpicSession.MAC_NO }
        if (archRunning || todo.isEmpty() || auth != Auth.SIGNED_IN) return
        archRunning = true; archStop = false; archTotal = todo.size; archDone = 0
        onArch?.invoke()
        worker("processor") {
            val started = System.nanoTime()
            val next = java.util.concurrent.atomic.AtomicInteger(0)
            val failed = java.util.concurrent.atomic.AtomicInteger(0)
            val looked = java.util.concurrent.atomic.AtomicInteger(0)
            try {
                val threads = (1..PARALLEL).map { n ->
                    Thread({
                        while (!archStop) {
                            val g = todo.getOrNull(next.getAndIncrement()) ?: break
                            try {
                                val known = verified[g.appName]
                                // Without a build version from Epic a kept look stays until the list is read again
                                // with one (reading 200 manifests at each start of the app would be wasted).
                                if (known == null || (g.build.isNotEmpty() && known.key != g.build) || StoreListing.toCheck(known.result, known.rule, again)) {
                                    looked.incrementAndGet()
                                    val epic = session.plan(g, File(app.cacheDir, "epic_probe"), File(app.cacheDir, "epic_probe.journal"), valid(app))
                                    val look = StoreDownload(epic, ::log).look(epic.plan)
                                    remember(app, g, epic.buildVersion, look)
                                    log("processor: ${g.appName} ${g.title}: ${look.describe()}")
                                }
                            } catch (e: EpicSession.NoMacBuild) {
                                remember(app, g, g.build, SteamStore.NO_MAC_BUILD, null)
                                log("processor: ${g.appName} ${g.title}: ${e.message}")
                            } catch (e: Throwable) {
                                failures[g.appName] = e.message ?: e.toString()
                                failed.incrementAndGet()
                                log("processor: ${g.appName} ${g.title}: could not be read: ${e.message ?: e}")
                            }
                            synchronized(verified) { archDone++ }
                            onArch?.invoke()
                        }
                    }, "mlr-epic-processor-$n").apply { start() }
                }
                threads.forEach { it.join() }
            } finally {
                archRunning = false
                log("processor: ${todo.size} Epic games, ${looked.get()} read anew in ${(System.nanoTime() - started) / 1_000_000} ms, " +
                    "${failed.get()} not readable now; Mac games: " +
                    todo.mapNotNull { stateOf(it) }.groupingBy { it }.eachCount().entries.sortedBy { it.key }.joinToString(", ") { "${it.value} ${it.key}" })
                onArch?.invoke()
            }
        }
    }

    fun stopProcessorCheck() { archStop = true }

    // ---------------------------------------------------------------- installing

    private val prepareLocks = java.util.concurrent.ConcurrentHashMap<String, Any>()

    private fun prepareNow(app: Context, game: EpicSession.Game, dest: File, prep: StorePrep?, adopt: Boolean): Prepared =
        synchronized(prepareLocks.getOrPut(game.appName) { Any() }) {
            prep?.check()
            val t = valid(app)
            prep?.stage(StorePrep.Stage.FILE_LISTS)
            val epic = session.plan(game, dest,
                StoreJob.journalDir(app, "epic", game.appName), t, prep)
            prep?.stage(StorePrep.Stage.PROCESSOR)
            val down = StoreDownload(epic, ::log)
            // Null: Epic's servers did not give the executable; that is said in the dialog and not kept.
            val look = runCatching { down.look(epic.plan) }.onFailure { log("executable: $it") }.getOrNull()
            val exe = look?.exe
            val wrapper = epic.plan.wrapper
            if (look != null) { log("prepare: ${game.title}: ${look.describe()}"); remember(app, game, epic.buildVersion, look); onArch?.invoke() }
            if (adopt) {
                prep?.stage(StorePrep.Stage.EXISTING)
                val (finished, _) = down.adoptExisting(epic.plan, { d, tt -> prep?.progress(d, tt) }, { prep?.cancelled == true })
                if (!finished) prep?.check()
            }
            prep?.stage(StorePrep.Stage.ROOM)
            val journal = down.readJournal(epic.plan)
            val p = Prepared(game, epic, exe, wrapper, down.roomNeeded(epic.plan, journal), DmgInstallUi.freeBytes(epic.plan.dest), down.remaining(epic.plan, journal))
            prep?.finish("${game.title} prepared")
            p
        }

    /** Reads the game's Mac build, looks at its executable and at what the folder holds. [done] runs on a worker thread; not after a cancel. */
    fun prepare(ctx: Context, game: EpicSession.Game, parent: File, prep: StorePrep, done: (Prepared?, String?) -> Unit) {
        val app = ctx.applicationContext
        worker("prepare") {
            val p = try { prepareNow(app, game, StoreJob.destFor(app, "epic", game.appName, parent, game.title, "Epic ${game.appName}"), prep, adopt = true) } catch (e: StorePrep.Cancelled) {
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

    fun start(ctx: Context, p: Prepared) {
        rememberInstall(ctx, p.plan.dest, p.game)
        StoreJob.enqueue(ctx, "epic", p.game.appName, p.plan, p.epic, p.remaining)
    }

    /** For a download kept from before: the build is read again, then it goes on from what is on disk. */
    private val preparer = StoreJob.Preparer { ctx, job, done ->
        val game = games.firstOrNull { it.appName == job.id }
        if (game == null) done(null, null, tr("The game is no longer in the list: refresh the library", "Игры уже нет в списке: обновите список",
            "Гри вже немає у списку: оновіть список"))
        else worker("resume") {
            try {
                val p = prepareNow(ctx.applicationContext, game, File(job.dest), job.prep, adopt = false)
                // The room is asked for by StoreDownload.run, after its look at the folder.
                rememberInstall(ctx, p.plan.dest, game)
                done(p.plan, p.epic, null)
            } catch (e: StorePrep.Cancelled) {
                log("resume: stopped by the player")
                done(null, null, "stopped")
            } catch (e: Throwable) {
                log("resume: $e")
                done(null, null, e.message ?: e.toString())
            }
        }
    }

    // ---------------------------------------------------------------- starting a game signed in

    /** What a game installed from Epic needs to start signed in: its app and namespace. */
    class Installed(val folder: String, val appName: String, val namespace: String)

    private fun rememberInstall(ctx: Context, folder: File, game: EpicSession.Game) {
        synchronized(this) {
            val path = folder.absolutePath
            val rest = installedList(ctx).filter { it.folder != path }
            writeAtomically(installedFile(ctx), (rest + Installed(path, game.appName, game.namespace))
                .joinToString("") { "${clean(it.folder)}\t${clean(it.appName)}\t${clean(it.namespace)}\n" })
        }
    }

    private fun installedList(ctx: Context): List<Installed> = runCatching {
        installedFile(ctx).takeIf { it.isFile }?.readLines()?.mapNotNull { val p = it.split('\t'); if (p.size < 3) null else Installed(p[0], p[1], p[2]) }
    }.getOrNull() ?: emptyList()

    /** The Epic app a game's bundle belongs to, when this store installed it (the bundle is inside the folder it made). */
    fun installedFor(ctx: Context, appDir: String): Installed? {
        val a = File(appDir).absolutePath
        return installedList(ctx).firstOrNull { a == it.folder || a.startsWith(it.folder.trimEnd('/') + "/") }
    }

    /**
     * The arguments Epic's launcher gives a game it starts: a fresh one-time code to sign in with, and who and what.
     * Runs on a worker thread of the ":game" process (network). No ownership check is faked: the game asks Epic itself.
     */
    fun launchArguments(ctx: Context, inst: Installed): List<String> {
        val t = valid(ctx.applicationContext)
        val code = session.exchangeCode(t)
        val locale = java.util.Locale.getDefault().toLanguageTag().ifEmpty { "en-US" }
        log("launch: ${inst.appName}: exchange code issued")
        return listOf(
            "-AUTH_LOGIN=unused",
            "-AUTH_PASSWORD=$code",
            "-AUTH_TYPE=exchangecode",
            "-epicapp=${inst.appName}",
            "-epicenv=Prod",
            "-EpicPortal",
            "-epicusername=${t.displayName}",
            "-epicuserid=${t.accountId}",
            "-epiclocale=$locale",
            "-epicsandboxid=${inst.namespace}",
        )
    }

    private const val PARALLEL = 3
    private const val LIBRARY_HEAD = "machlator-epic-library 2"
}
