package com.K1rAQu.Machlator

import android.content.Context
import java.io.File

/**
 * EXPERIMENTAL (branch experimental/steam): the downloads from the stores. There may be several; they go one after
 * another (one runs with all the connections, the others wait their turn), each can be paused, continued or removed
 * on its own. They outlive the screens; the downloads window draws them.
 *
 * What is kept on disk (files/store/download.tsv, a line for each download, and each one's journal in
 * files/store/<store>_<id>/) is enough to continue after the app was closed or killed: the downloads come back
 * paused, and "continue" has the store read the game's file lists again, after which the journal - or, where it is
 * missing or of an older version of this app, a look at the files themselves - says what is already there.
 */
object StoreJob {
    enum class State { QUEUED, PREPARING, RUNNING, PAUSED, FAILED }

    class Job(val store: String, val id: String, val name: String, val dest: String) {
        @Volatile var state = State.PAUSED; internal set
        @Volatile var done = 0L; internal set
        @Volatile var total = 0L; internal set
        @Volatile var phase = StoreDownload.PHASE_DOWNLOAD; internal set
        @Volatile var error: String? = null; internal set
        @Volatile var speed = 0L; internal set  // bytes a second, over the last second
        @Volatile internal var stop = false
        /** The player cancelled it while it was at work: removed (with what it downloaded) as soon as its worker ends. */
        @Volatile var discarding = false; internal set
        /** A pause was asked and the worker has not ended yet. */
        val stopping: Boolean get() = stop && (state == State.RUNNING || state == State.PREPARING)
        /** Why a paused download was paused, when it was not the player who did it (the system's limit, a game started). */
        @Volatile var pauseNote: String? = null; internal set
        /** Paused because a game was started: continued when the player is back in the launcher. */
        @Volatile internal var afterGame = false
        /** What paused it passed (Wi-Fi is back, the game ended) before its worker had ended: it goes on as soon as that ends. */
        @Volatile internal var resumeOnEnd = false
        /** Waits for a network that is not mobile or metered ([StoreNet]): continued by itself when one is there. */
        @Volatile var waitWifi = false; internal set
        /** Paused after the servers did not answer for a long time: continued by itself at this time (System.currentTimeMillis). */
        @Volatile var retryAt = 0L; internal set
        /** While it runs: why no data comes, in words for the player (servers not answering); null when data comes. */
        @Volatile var note: String? = null; internal set
        /** While what the folder held before is looked at: files looked at, files to look at. */
        @Volatile var checkDone = 0L; internal set
        @Volatile var checkTotal = 0L; internal set
        // What the store prepared for this download; gone after a restart of the app, then asked for again.
        internal var plan: StoreDownload.Plan? = null
        internal var source: StoreDownload.Source? = null
        /** While the store reads the file lists again (PREPARING): what a pause or a cancel stops that reading with. */
        @Volatile internal var prep: StorePrep? = null
        val share: Float get() = if (total > 0) (done.toDouble() / total).coerceIn(0.0, 1.0).toFloat() else 0f
    }

    /** Reads a game's file lists again for a download that was kept: gives (plan, source) or the reason it cannot. */
    fun interface Preparer {
        fun prepare(ctx: Context, job: Job, done: (StoreDownload.Plan?, StoreDownload.Source?, String?) -> Unit)
    }

    @Volatile var jobs: List<Job> = emptyList(); private set

    /**
     * A cancelled download whose files are being deleted: the download itself is forgotten at once (so that it cannot
     * come back), but deleting gigabytes takes a while, and until 0.2.95 nothing on the screen said it was happening
     * (user, 2026-12-10). The library shows these as cards "Deleting…" until [done] of [total] files are gone.
     */
    class Cleanup(val key: String, val name: String, val dest: String) {
        @Volatile var done = 0; internal set
        @Volatile var total = 0; internal set
        val share: Float get() = if (total > 0) (done.toFloat() / total).coerceIn(0f, 1f) else 0f
    }
    @Volatile var cleanups: List<Cleanup> = emptyList(); private set
    /** What the player should read after a download ended (installed, or installed with a remark). */
    @Volatile var notice: String? = null

    /** Called on any thread: [onChange] when the set of downloads or a state changed, [onProgress] when only numbers did. */
    @Volatile var onChange: (() -> Unit)? = null
    @Volatile var onProgress: (() -> Unit)? = null
    @Volatile var onLibraryChanged: (() -> Unit)? = null

    private val preparers = HashMap<String, Preparer>()
    private var loaded = false

    const val THREADS = 8

    private fun log(line: String) { StoreLog.i("MLR_STORE", line) }
    private fun dir(ctx: Context) = File(ctx.filesDir, "store").apply { mkdirs() }
    private fun descriptor(ctx: Context) = File(dir(ctx), "download.tsv")
    fun journalDir(ctx: Context, store: String, id: String) = File(dir(ctx), "${store}_$id")
    private fun clean(s: String) = s.replace('\t', ' ').replace('\n', ' ').replace('\r', ' ')

    fun find(store: String, id: String): Job? = jobs.firstOrNull { it.store == store && it.id == id }
    val active: Job? get() = jobs.firstOrNull { it.state == State.RUNNING || it.state == State.PREPARING }

    fun register(store: String, preparer: Preparer) { synchronized(preparers) { preparers[store] = preparer } }

    @Synchronized
    fun load(ctx: Context) {
        if (loaded) return
        loaded = true
        StoreLog.init(ctx)
        StoreNet.watch(ctx.applicationContext)
        val list = ArrayList<Job>()
        fun add(store: String, id: String, name: String, dest: String, total: Long, done: Long) {
            if (id.isEmpty() || dest.isEmpty() || list.any { it.store == store && it.id == id }) return
            list += Job(store, id, name, dest).also { it.total = total; it.done = done.coerceAtMost(total) }
        }
        runCatching {
            val f = descriptor(ctx)
            if (f.isFile) for (line in f.readLines()) {
                val p = line.split('\t')
                if (p.size >= 4) add(p[0], p[1], p[2], p[3], p.getOrNull(4)?.toLongOrNull() ?: 0L, p.getOrNull(5)?.toLongOrNull() ?: 0L)
            }
        }.onFailure { log("downloads: $it") }
        // The record 0.1.37 kept of its one Steam download (id, name, folder, total, done): taken over, so that the
        // download is not lost with the update. Its journal is of an older form; the files themselves are looked at.
        runCatching {
            val old = File(dir(ctx), "steam_download.tsv")
            if (old.isFile) {
                val p = old.readText().trim().split('\t')
                if (p.size >= 3) add("steam", p[0], p[1], p[2], p.getOrNull(3)?.toLongOrNull() ?: 0L, p.getOrNull(4)?.toLongOrNull() ?: 0L)
                old.delete()
            }
        }.onFailure { log("downloads (0.1.37): $it") }
        // A record whose folder holds a game that is in the library is of a download that has ended since (0.1.44 took
        // over a record 0.1.37 had left behind, of a game 0.1.41 then installed): it is dropped, the game is not touched.
        val installed = installedAppDirs(ctx)
        // One whose journal has no "done" is under way: an installed game being repaired or getting its add-ons.
        fun unfinished(j: Job) = runCatching {
            File(journalDir(ctx, j.store, j.id), "journal.txt").let { it.isFile && it.readLines().lastOrNull() != "done" }
        }.getOrDefault(false)
        val stale = list.filter { StoreDownload.holdsInstalled(it.dest, installed) && !unfinished(it) }
        for (j in stale) {
            log("downloads: the record of ${j.store} ${j.id} is dropped, its folder holds an installed game: ${j.dest}")
            journalDir(ctx, j.store, j.id).deleteRecursively()
        }
        list.removeAll(stale)
        jobs = list
        if (list.isNotEmpty() || stale.isNotEmpty()) save(ctx)
        if (list.isNotEmpty()) log("downloads kept from before: ${list.joinToString { "${it.store} ${it.id}" }}")
    }

    /** Under the lock: the screens and the download's thread write the same file. */
    @Synchronized
    private fun save(ctx: Context) {
        runCatching {
            val f = descriptor(ctx)
            val all = jobs
            if (all.isEmpty()) { f.delete(); return }
            val tmp = File(f.path + ".tmp")
            tmp.writeText(all.joinToString("") { "${it.store}\t${it.id}\t${clean(it.name)}\t${it.dest}\t${it.total}\t${it.done}\n" })
            tmp.renameTo(f)
        }
    }

    /** Adds a download the store has just prepared (or takes the kept one of the same game) and lets it take its turn. */
    fun enqueue(ctx: Context, store: String, id: String, plan: StoreDownload.Plan, source: StoreDownload.Source, remaining: Long) {
        val app = ctx.applicationContext
        synchronized(this) {
            val old = find(store, id)
            if (old != null && (old.state == State.RUNNING || old.state == State.PREPARING)) return
            val job = if (old != null && old.dest == plan.dest.absolutePath) old else Job(store, id, plan.name, plan.dest.absolutePath)
            job.plan = plan; job.source = source
            job.total = plan.bytes; job.done = plan.bytes - remaining
            job.error = null; job.stop = false
            job.state = State.QUEUED
            jobs = jobs.filter { it !== old } + job
            save(app)
            markDest(app, job)
        }
        notice = null
        onChange?.invoke()
        pump(app)
        DownloadService.sync(app)
    }

    /**
     * A download asked for while it may not use the network ("wait for Wi-Fi"): kept with no plan yet; when it may go,
     * the store prepares it like a continued download (file lists, room) and it runs.
     */
    fun enqueueWaiting(ctx: Context, store: String, id: String, name: String, dest: File) {
        val app = ctx.applicationContext
        synchronized(this) {
            if (find(store, id) != null) return
            jobs = jobs + Job(store, id, name, dest.absolutePath).also { it.state = State.QUEUED }
            save(app)
        }
        log("download: $store $id ($name) queued to wait for Wi-Fi")
        onChange?.invoke()
        pump(app)
        DownloadService.sync(app)
    }

    /** Puts a paused or stopped download back in the line. */
    fun resume(ctx: Context, job: Job) {
        synchronized(this) {
            if (job.state != State.PAUSED && job.state != State.FAILED) return
            job.error = null; job.stop = false; job.resumeOnEnd = false; job.pauseNote = null; job.afterGame = false; job.waitWifi = false; job.retryAt = 0L
            // What the store prepared before the pause may hold a connection that is gone: it is asked for again.
            job.plan = null; job.source = null
            job.state = State.QUEUED
        }
        onChange?.invoke()
        pump(ctx.applicationContext)
        DownloadService.sync(ctx.applicationContext)
    }

    /**
     * What paused the download has passed: it goes on, at once or - its worker has not ended yet (a chunk under way may
     * take a minute) - when that worker ends. Until 0.3.8 such a download stayed paused for good.
     */
    private fun resumeWhenStopped(ctx: Context, job: Job) {
        synchronized(this) {
            if (job.stopping && !job.discarding) { job.resumeOnEnd = true; return }
        }
        if (job.state == State.PAUSED) resume(ctx, job)
    }

    fun phaseOf(s: State) = DownloadControl.Phase.valueOf(s.name)

    /**
     * The cross on a card: a download that is not at work is removed now with what it downloaded; one at work is
     * stopped and removed when its worker ends (the card says "Cancelling…" until then).
     */
    fun cancel(ctx: Context, job: Job) {
        val app = ctx.applicationContext
        val now: Boolean
        synchronized(this) {
            when (DownloadControl.cross(phaseOf(job.state), job.discarding)) {
                DownloadControl.Cross.NONE -> return
                DownloadControl.Cross.DISCARD_NOW -> now = true
                DownloadControl.Cross.STOP_THEN_DISCARD -> { job.discarding = true; job.stop = true; now = false }
            }
        }
        job.prep?.cancel()  // a download whose file lists are being read: that reading ends at its next step
        log("download: ${job.store} ${job.id}: cancel asked (${job.state}${if (now) ", removed now" else ", removed when its worker ends"})")
        if (now) discard(app, job, deleteFiles = true) else onChange?.invoke()
    }

    fun pause(ctx: Context, job: Job) {
        log("download: ${job.store} ${job.id}: pause asked (${job.state})")
        synchronized(this) {
            job.resumeOnEnd = false
            if (job.pauseNote == null) { job.waitWifi = false; job.retryAt = 0L }  // the player's own pause
            when (job.state) {
                State.RUNNING, State.PREPARING -> { job.stop = true; job.prep?.cancel() }  // the worker ends it as PAUSED
                State.QUEUED -> job.state = State.PAUSED
                // The player pauses one that waits to go on by itself (for Wi-Fi, for the servers): it no longer does.
                State.PAUSED -> if (job.waitWifi || job.retryAt != 0L) { job.waitWifi = false; job.retryAt = 0L; job.pauseNote = null } else return
                else -> return
            }
        }
        onChange?.invoke()
    }

    /** Pauses everything that is at work or waits, with [why] shown beside each (the system's doing, not the player's). */
    fun pauseAll(ctx: Context, why: String?) {
        for (j in jobs) if (j.state == State.RUNNING || j.state == State.PREPARING || j.state == State.QUEUED) {
            j.pauseNote = why
            pause(ctx, j)
        }
    }

    /**
     * A game is about to start: the downloads make way for it (the network, the disk and the memory are the game's),
     * and are marked to go on when the player is back in the launcher.
     */
    fun pauseForGame(ctx: Context) {
        for (j in jobs) if (j.state == State.RUNNING || j.state == State.PREPARING || j.state == State.QUEUED) {
            j.afterGame = true
            j.pauseNote = tr("Paused while a game runs; continues when you are back in the launcher.", "На паузе, пока запущена игра; продолжится, когда вернётесь в лаунчер.",
                "На паузі, поки запущено гру; продовжиться, коли повернетеся в лаунчер.")
            pause(ctx, j)
        }
    }

    /** The player is back in the launcher and no game runs: what [pauseForGame] paused goes on. */
    fun resumeAfterGame(ctx: Context) {
        for (j in jobs) if (j.afterGame) resumeWhenStopped(ctx, j)
    }

    private fun installedAppDirs(ctx: Context): List<String> = runCatching { GameLibrary.load(ctx).map { it.appDir } }.getOrDefault(emptyList())

    /** Whether the folder of [job] holds a game of the library: then removing the download never deletes files. */
    fun holdsInstalledGame(ctx: Context, job: Job): Boolean = StoreDownload.holdsInstalled(job.dest, installedAppDirs(ctx))

    /**
     * Forgets a download that is not at work. [deleteFiles]: also removes what was downloaded (the download's own
     * folder) - never when that folder holds a game of the library: an installed game is removed only from Games.
     */
    fun discard(ctx: Context, job: Job, deleteFiles: Boolean) {
        val app = ctx.applicationContext
        val delete = deleteFiles && !holdsInstalledGame(app, job)
        if (deleteFiles && !delete) log("download: the files of ${job.dest} are kept, the folder holds an installed game")
        synchronized(this) {
            if (job.state == State.RUNNING || job.state == State.PREPARING) return
            jobs = jobs.filter { it !== job }
            save(app)
        }
        // After a restart of the app the store's list is not loaded: the copy of it in the journal's folder is read.
        val kept = if (delete && job.plan == null) readPlanList(app, job) else null
        val which = if (delete) DownloadControl.filesToDelete(job.plan?.files?.map { it.path } ?: kept?.first, destCreated(app, job)) else emptyList()
        val folders = job.plan?.folders ?: kept?.second.orEmpty()
        if (delete && which != null && which.isEmpty() && job.done > 0 && File(job.dest).exists()) {
            log("download: ${job.dest} was there before the download and what the download put there is not known: nothing deleted")
            notice = tr("${job.name}: the folder ${job.dest} was there before the download, so its files were not deleted.",
                "${job.name}: папка ${job.dest} была до загрузки, поэтому её файлы не удалены.",
                "${job.name}: папка ${job.dest} була до завантаження, тому її файли не видалено.")
        }
        journalDir(app, job.store, job.id).deleteRecursively()
        job.discarding = false
        val cleanup = if (delete) Cleanup("${job.store}_${job.id}", job.name, job.dest) else null
        if (cleanup != null) synchronized(this) { cleanups = cleanups + cleanup }
        onChange?.invoke()
        if (cleanup != null) Thread({
            try {
                val dest = File(job.dest)
                var last = 0L
                fun tick() {
                    val now = System.nanoTime()
                    if (now - last > 300_000_000L) { last = now; onProgress?.invoke() }
                }
                if (which == null) {
                    // The folder is the download's own: everything in it goes, files first (they are what takes the
                    // time), counted so that the card's bar moves.
                    val files = dest.walkBottomUp().filter { it.isFile }.toList()
                    cleanup.total = files.size
                    var kept = 0
                    for (f in files) { if (!f.delete()) kept++; cleanup.done++; tick() }
                    dest.deleteRecursively()
                    // What the drive did not let go is said: the next download into this folder finds it there (user's
                    // log, 2026-12-13: "removed", and 428 files of 6 GB were in the folder at the next download).
                    val away = StoragePaths.missingVolume(job.dest)
                    log(when {
                        away != null -> "download: ${job.dest} was not removed: ${StoragePaths.NOT_CONNECTED}$away"
                        kept > 0 || dest.exists() -> "download: removed ${files.size - kept} of ${files.size} files of ${job.dest}; $kept files " +
                            "could not be removed, the folder is ${if (dest.exists()) "still there" else "gone"}"
                        else -> "download: removed ${job.dest} (${files.size} files)"
                    })
                } else {
                    cleanup.total = which.size
                    var n = 0
                    for (p in which) { if (File(dest, p).delete()) n++; cleanup.done++; tick() }
                    // Folders the download made that are now empty, deepest first; then the folder itself if empty.
                    for (d in folders.sortedByDescending { it.count { c -> c == '/' } }) File(dest, d).delete()
                    dest.list()?.let { if (it.isEmpty()) dest.delete() }
                    log("download: removed $n downloaded files of ${job.dest}; nothing else in the folder was touched")
                }
            } catch (e: Throwable) {
                log("download: removing the files of ${job.dest}: $e")
            } finally {
                synchronized(this) { cleanups = cleanups.filter { it !== cleanup } }
                onChange?.invoke()
                pump(app)  // a download of the same folder waited for this
                DownloadService.sync(app)
            }
        }, "mlr-store-discard").start()
        pump(app)
    }

    /** What a download waiting for Wi-Fi shows. */
    fun waitWifiNote(): String = tr("Waiting for Wi‑Fi: downloading over a mobile or metered network is off in Settings.",
        "Ждёт Wi‑Fi: загрузка через мобильную или лимитную сеть выключена в настройках.",
        "Чекає Wi‑Fi: завантаження через мобільну або лімітну мережу вимкнено в налаштуваннях.")

    /**
     * The network changed ([StoreNet] calls this on its own thread): on a mobile or metered network with that not
     * allowed, what runs or waits its turn is paused to wait for Wi-Fi; on another network what waited goes on.
     */
    fun networkChanged(ctx: Context) {
        val app = ctx.applicationContext
        val blocked = StoreNet.blocked(app)
        val online = StoreNet.metered(app) != null
        if (blocked) {
            for (j in jobs) if (j.state == State.RUNNING || j.state == State.PREPARING || j.state == State.QUEUED) {
                log("network: ${j.store} ${j.id} paused to wait for Wi-Fi (mobile or metered network, not allowed)")
                j.waitWifi = true
                j.pauseNote = waitWifiNote()
                pause(app, j)
            }
        } else if (online) {
            for (j in jobs) if (j.waitWifi && (j.state == State.PAUSED || j.stopping)) {
                log("network: ${j.store} ${j.id} continues (a network that may be used is there)")
                resumeWhenStopped(app, j)
            }
        }
        onChange?.invoke()
    }

    /** The servers did not answer for a long time: the download rests and goes on by itself later. */
    private fun scheduleRetry(app: Context, job: Job) {
        job.retryAt = System.currentTimeMillis() + RETRY_AFTER_OUTAGE_MS
        android.os.Handler(android.os.Looper.getMainLooper()).postDelayed({
            if (job.state == State.PAUSED && job.retryAt != 0L && jobs.any { it === job }) {
                log("download: ${job.store} ${job.id}: trying the servers again")
                resume(app, job)
            }
        }, RETRY_AFTER_OUTAGE_MS)
    }

    private const val RETRY_AFTER_OUTAGE_MS = 10L * 60 * 1000

    private fun storeName(job: Job) = when (job.store) { "steam" -> "Steam"; "gog" -> "GOG"; "epic" -> "Epic"; else -> job.store }

    private fun driveAway(): String = tr("The drive this game is downloaded to is not connected. Connect it and continue: what is downloaded stays.",
        "Накопитель, на который скачивается игра, не подключён. Подключите его и продолжите: скачанное останется.",
        "Накопичувач, на який завантажується гра, не підключено. Підключіть його та продовжіть: завантажене залишиться.")

    /** " (file: name.ext)" when the error [m] names the file that failed ("<path> could not be written: ..."), else "". */
    private fun fileOf(m: String): String {
        val name = m.substringBefore(" could not be written", "").substringAfterLast('/').trim()
        return if (name.isEmpty()) "" else tr(" (file: $name)", " (файл: $name)", " (файл: $name)")
    }

    /** A download's error in a few words for its card; the whole text is in the store log. */
    fun shortError(job: Job, e: Throwable): String {
        val m = e.message ?: e.toString()
        val shop = storeName(job)
        return when {
            m.contains(StoragePaths.NOT_CONNECTED) -> driveAway()
            m.contains("not enough room") || m.contains("ENOSPC") || m.contains("No space left") -> tr("Not enough free space on the storage.", "Не хватает свободного места в памяти.",
                "Не вистачає вільного місця в пам'яті.")
            e is OutOfMemoryError -> tr("The launcher ran out of memory. Close other apps and continue: what is downloaded stays.",
                "Лаунчеру не хватило памяти. Закройте другие приложения и продолжите: скачанное останется.",
                "Лаунчеру не вистачило пам'яті. Закрийте інші застосунки й продовжіть: завантажене залишиться.")
            // The drive's own answer for a file (errno EIO at open, write or sync): its file system, not the network or
            // the store. User's log, 2026-12-13: an NTFS SSD refused one file, and "could not be written to" told the
            // player nothing to act on. A single file like that is removed and downloaded again (StoreDownload.cannotOpen);
            // this is what is left when the drive does not let that be done either.
            m.contains("EIO (") -> tr("The drive reported an input/output error${fileOf(m)}. Its file system is probably damaged (a drive " +
                "unplugged without ejecting, a write cut short). Check the drive on a computer (in Windows: chkdsk with /f), then continue: " +
                "what is downloaded stays.",
                "Накопитель вернул ошибку ввода-вывода${fileOf(m)}. Скорее всего, повреждена его файловая система (накопитель вынули без " +
                    "«извлечения», запись оборвалась). Проверьте его на компьютере (в Windows: chkdsk с ключом /f) и продолжите: скачанное останется.",
                "Накопичувач повернув помилку введення-виведення${fileOf(m)}. Найімовірніше, пошкоджено його файлову систему (накопичувач " +
                    "витягли без «вилучення», запис обірвався). Перевірте його на комп'ютері (у Windows: chkdsk із ключем /f) і продовжіть: " +
                    "завантажене залишиться.")
            m.contains("EROFS (") -> tr("The drive is open for reading only: a phone opens it that way when its file system needs checking. " +
                "Check the drive on a computer, then continue: what is downloaded stays.",
                "Накопитель открыт только для чтения: телефон подключает его так, когда файловую систему нужно проверить. Проверьте " +
                    "накопитель на компьютере и продолжите: скачанное останется.",
                "Накопичувач відкрито лише для читання: телефон підключає його так, коли файлову систему треба перевірити. Перевірте " +
                    "накопичувач на комп'ютері й продовжіть: завантажене залишиться.")
            // What was written in this run reads back different (StoreDownload.verifyFiles; every chunk is checked
            // before it is written, so the data was right when it went to the drive). User's log, 2026-12-13: Disco
            // Elysium on a USB SSD whose file system had already refused a file, 12018 of 12447 chunks, and the same
            // again after a second download of 10 GB: "try again later" sent the player round in circles.
            m.contains(StoreDownload.DRIVE_UNRELIABLE) -> tr("The drive gives back other data than was written to it, so downloading " +
                "again will not help. Its file system is damaged, or the drive or its cable is faulty. Check the drive on a computer " +
                "(in Windows: chkdsk with /f) or format it, then continue; or download the game to the phone's memory.",
                "Накопитель возвращает не те данные, что на него записаны, поэтому повторная загрузка не поможет. Повреждена его " +
                    "файловая система либо неисправен сам накопитель или кабель. Проверьте накопитель на компьютере (в Windows: " +
                    "chkdsk с ключом /f) или отформатируйте его и продолжите; либо скачайте игру в память телефона.",
                "Накопичувач повертає не ті дані, що на нього записано, тому повторне завантаження не допоможе. Пошкоджено його " +
                    "файлову систему або несправний сам накопичувач чи кабель. Перевірте накопичувач на комп'ютері (у Windows: " +
                    "chkdsk із ключем /f) або відформатуйте його та продовжіть; або завантажте гру в пам'ять телефона.")
            m.contains("could not be written") -> tr("The game's folder could not be written to${fileOf(m)}.", "Не удалось записать в папку игры${fileOf(m)}.",
                "Не вдалося записати в папку гри${fileOf(m)}.")
            m.contains("refuse") -> tr("$shop's servers refuse part of the game's files, also after asking for them again. Try later or sign in again.",
                "Серверы $shop отказывают в части файлов игры, даже после повторного запроса. Попробуйте позже или войдите заново.",
                "Сервери $shop відмовляють у частині файлів гри, навіть після повторного запиту. Спробуйте пізніше або " +
                "увійдіть заново.")
            m.contains("checksum") || m.contains("do not match") -> tr("Downloaded data came damaged again and again; nothing damaged was kept. Try again later.",
                "Загруженные данные снова и снова приходили повреждёнными; повреждённое не сохранено. Попробуйте позже.",
                "Завантажені дані знову і знову приходили пошкодженими; пошкоджене не збережено. Спробуйте пізніше.")
            m.contains("no content server") -> tr("$shop named no server to download from.", "$shop не назвал серверов для загрузки.",
                "$shop не назвав серверів для завантаження.")
            else -> if (m.length > 160) m.take(157) + "…" else m
        }
    }

    private fun beingDeleted(dest: String): Boolean {
        val d = File(dest).absolutePath + File.separator
        return cleanups.any { val c = File(it.dest).absolutePath + File.separator; d.startsWith(c, true) || c.startsWith(d, true) }
    }

    /** Starts the next download in the line when none is at work. */
    private fun pump(app: Context) {
        val job: Job
        synchronized(this) {
            if (active != null) return
            if (jobs.none { it.state == State.QUEUED }) return
            // On a mobile or metered network that is not allowed nothing starts: what waits, waits for Wi-Fi.
            if (StoreNet.blocked(app)) {
                for (j in jobs) if (j.state == State.QUEUED) {
                    j.state = State.PAUSED; j.waitWifi = true; j.pauseNote = waitWifiNote()
                    log("network: ${j.store} ${j.id} waits for Wi-Fi (mobile or metered network, not allowed)")
                }
                job = jobs.first()
            } else {
                // A folder still being emptied (a cancelled download) is not written to: the deleting thread goes by
                // paths and would take the new download's files with it. Its end calls pump again.
                job = jobs.firstOrNull { it.state == State.QUEUED && !beingDeleted(it.dest) } ?: return
                job.state = State.PREPARING
            }
        }
        if (job.state != State.PREPARING) { save(app); onChange?.invoke(); return }
        onChange?.invoke()
        val plan = job.plan
        val source = job.source
        if (plan != null && source != null) { run(app, job, plan, source); return }
        val preparer = synchronized(preparers) { preparers[job.store] }
        if (preparer == null) { end(app, job, State.FAILED, "no store \"${job.store}\" to continue this download"); return }
        // A pause or a cancel ends the reading of the file lists at its next step (job.prep); until 0.2.95 both waited
        // for the whole of it.
        job.prep = StorePrep { log(it) }
        preparer.prepare(app, job) { p, s, why ->
            job.prep = null
            when {
                job.stop -> end(app, job, State.PAUSED, null)  // paused or cancelled meanwhile: not a failure
                p == null || s == null -> end(app, job, State.FAILED,
                    if (why?.contains(StoragePaths.NOT_CONNECTED) == true) driveAway() else why ?: "?")
                p.dest.absolutePath != job.dest -> end(app, job, State.FAILED, "the folder changed: ${p.dest} / ${job.dest}")
                else -> { job.plan = p; job.source = s; run(app, job, p, s) }
            }
        }
    }

    private fun end(app: Context, job: Job, state: State, error: String?) {
        val after: DownloadControl.After
        val goOn: Boolean
        synchronized(this) {
            goOn = job.resumeOnEnd && state == State.PAUSED
            job.resumeOnEnd = false
            job.error = error
            job.speed = 0
            job.note = null
            job.state = state
            after = DownloadControl.afterWorker(installed = jobs.none { it === job }, discarding = job.discarding)
        }
        if (after == DownloadControl.After.DISCARD) {
            log("download: ${job.store} ${job.id}: stopped, now removed as asked")
            discard(app, job, deleteFiles = true)
            return
        }
        save(app)
        if (goOn && jobs.any { it === job }) { resume(app, job); return }
        onChange?.invoke()
        pump(app)
    }

    /** Notes whether the download's folder is its own (made by it) before anything is written there. */
    private fun markDest(app: Context, job: Job) {
        val jd = journalDir(app, job.store, job.id)
        if (File(jd, DEST_CREATED).exists() || File(jd, DEST_EXISTED).exists()) return
        jd.mkdirs()
        runCatching { File(jd, if (File(job.dest).exists()) DEST_EXISTED else DEST_CREATED).writeText("1") }
    }

    private fun destCreated(app: Context, job: Job): Boolean? {
        val jd = journalDir(app, job.store, job.id)
        return when { File(jd, DEST_CREATED).exists() -> true; File(jd, DEST_EXISTED).exists() -> false; else -> null }
    }

    /** The files and folders of the store's list ("f" / "d" lines), for a removal after a restart ([discard]). */
    private fun writePlanList(app: Context, job: Job, plan: StoreDownload.Plan) {
        runCatching {
            val f = File(journalDir(app, job.store, job.id).apply { mkdirs() }, PLAN_LIST)
            val tmp = File(f.path + ".tmp")
            tmp.bufferedWriter().use { w ->
                for (x in plan.files) if ('\n' !in x.path) { w.write("f\t"); w.write(x.path); w.write("\n") }
                for (d in plan.folders) if ('\n' !in d) { w.write("d\t"); w.write(d); w.write("\n") }
            }
            tmp.renameTo(f)
        }.onFailure { log("download: ${job.store} ${job.id}: the list of files not kept: $it") }
    }

    private fun readPlanList(app: Context, job: Job): Pair<List<String>, List<String>>? = runCatching {
        val f = File(journalDir(app, job.store, job.id), PLAN_LIST)
        if (!f.isFile) return null
        val files = ArrayList<String>(); val folders = ArrayList<String>()
        f.forEachLine { l -> if (l.startsWith("f\t")) files += l.substring(2) else if (l.startsWith("d\t")) folders += l.substring(2) }
        files to folders
    }.getOrNull()

    private const val PLAN_LIST = "files.txt"
    private const val DEST_CREATED = "dest_created"
    private const val DEST_EXISTED = "dest_existed"

    private fun run(app: Context, job: Job, plan: StoreDownload.Plan, source: StoreDownload.Source) {
        markDest(app, job)
        writePlanList(app, job, plan)
        job.state = State.RUNNING
        job.total = plan.bytes
        onChange?.invoke()
        Thread({
            var state = State.PAUSED
            var error: String? = null
            try {
                val down = StoreDownload(source, ::log)
                down.hurry = { job.discarding }
                down.onStatus = { s ->
                    job.note = s?.let {
                        val shop = storeName(job)
                        if (it.retryInSec > 0) tr("$shop servers are not answering (${it.reason}); retrying in ${it.retryInSec} s",
                            "Серверы $shop не отвечают (${it.reason}); повтор через ${it.retryInSec} с",
                            "Сервери $shop не відповідають (${it.reason}); повтор через ${it.retryInSec} с")
                        else tr("$shop servers are not answering (${it.reason}); retrying", "Серверы $shop не отвечают (${it.reason}); повторяю",
                            "Сервери $shop не відповідають (${it.reason}); повторюю")
                    }
                    onProgress?.invoke()
                }
                var lastTick = System.nanoTime()
                var lastBytes = -1L
                var lastSave = lastTick
                val outcome = down.run(plan, THREADS, progress@{ d, t, ph ->
                    job.phase = ph
                    if (ph == StoreDownload.PHASE_ADOPT) { job.checkDone = d; job.checkTotal = t; onProgress?.invoke(); return@progress }
                    job.done = d; job.total = t
                    val now = System.nanoTime()
                    if (lastBytes < 0) lastBytes = d
                    if (now - lastTick >= 1_000_000_000L) {
                        job.speed = if (ph == StoreDownload.PHASE_DOWNLOAD) ((d - lastBytes) * 1_000_000_000L / (now - lastTick)).coerceAtLeast(0) else 0
                        lastTick = now; lastBytes = d
                    }
                    if (now - lastSave > 15_000_000_000L) { lastSave = now; save(app) }
                    onProgress?.invoke()
                }) { job.stop }
                if (outcome == StoreDownload.Outcome.UNREACHABLE) {
                    job.pauseNote = tr("${storeName(job)} servers have not answered for 30 minutes; the download tries again by itself in 10 minutes.",
                        "Серверы ${storeName(job)} не отвечают 30 минут; загрузка сама попробует снова через 10 минут.",
                        "Сервери ${storeName(job)} не відповідають 30 хвилин; завантаження саме спробує знову через 10 хвилин.")
                    scheduleRetry(app, job)
                    log("download: ${job.store} ${job.id}: the servers do not answer; trying again in ${RETRY_AFTER_OUTAGE_MS / 60000} min")
                }
                if (outcome == StoreDownload.Outcome.DONE) {
                    // The game goes into the library here, so that it is there even if no screen is open.
                    val all = runCatching { MacBundles.scan(plan.dest) }.getOrDefault(emptyList())
                    // A folder may hold several games: The Long Dark: WINTERMUTE from Steam holds its Episode 5 build
                    // (tld_dlc/episode5/tld.app) and the older build of episodes 1-4 (tld_dlc/wintermute/tld.app), with
                    // different versions (user, 2026-12-12). Every bundle stays; applyStoreTitles names each one by the
                    // store's title and the bundle's folder, so that the tiles can be told apart.
                    val found = all
                    val launch = plan.launchApps
                    fun rel(b: MacBundle) = b.appDir.absolutePath.removePrefix(plan.dest.absolutePath).trimStart('/')
                    if (all.size > 1) {
                        log("download: bundles in ${plan.dest}: ${all.joinToString { rel(it) + " " + it.version }}; launch options: " +
                            launch.joinToString { "${it.first} '${it.second}'" }.ifEmpty { "none" })
                    }
                    // Marked as installed by the store into a folder of its own: removing it offers to delete that folder.
                    // Named as the store names it ("Doki Doki Literature Club Plus!", not the bundle's "DDLC").
                    // Each bundle stays, also two with one bundle id (The Long Dark and its Episode 5 build): up to 0.3.58
                    // the second took the first one's tile (issue 13).
                    for (b in found) GameLibrary.add(app, b, job.store, plan.dest.absolutePath, if (found.size == 1) job.name else "",
                        storeAppId = job.id, beside = found.map { it.appDir })
                    GameLibrary.applyStoreTitles(app)
                    // What a game started with Steam is told about its add-ons (GameActivity.setSteamEnv).
                    if (job.store == "steam") runCatching { SteamStore.noteInstalledAddOns(app, job.id, plan.addOnIds) }
                        .onFailure { log("download: the add-ons of ${job.id} were not kept: $it") }
                    log("download: done, ${found.size} bundle(s) added to the library from ${plan.dest}")
                    notice = if (found.isEmpty()) tr("${plan.name}: downloaded, but no .app was found in ${plan.dest}; nothing was added to Games.",
                        "${plan.name}: загружено, но в ${plan.dest} не нашлось .app; в «Игры» ничего не добавлено.",
                        "${plan.name}: завантажено, але в ${plan.dest} не знайшлося .app; до «Ігор» нічого не додано.")
                    else tr("${plan.name} is installed and added to Games.", "${plan.name} установлена и добавлена в «Игры».",
                        "${plan.name} встановлено й додано до «Ігор».")
                    // The download went round entries the drive refused (StoreDownload.remake): the game is whole, but
                    // the drive is not, and the player should know before more is lost on it.
                    if (down.setAside > 0) notice += tr(
                        " The drive refused to open ${filesText(down.setAside)}: the damaged entries were moved to the folder " +
                            "${StoreDownload.ASIDE_DIR} in the game's folder and the files downloaded again. Check the drive on a computer when you can.",
                        " Накопитель отказался открыть ${filesText(down.setAside)}: повреждённые записи перенесены в папку " +
                            "${StoreDownload.ASIDE_DIR} в папке игры, а файлы скачаны заново. При случае проверьте накопитель на компьютере.",
                        " Накопичувач відмовився відкрити ${filesText(down.setAside)}: пошкоджені записи перенесено до папки " +
                            "${StoreDownload.ASIDE_DIR} у папці гри, а файли завантажено заново. За нагоди перевірте накопичувач на комп'ютері.")
                    // Its own record goes, and any other record of the same folder with it.
                    synchronized(this) { jobs = jobs.filter { it !== job && it.dest != job.dest } }
                    journalDir(app, job.store, job.id).deleteRecursively()
                    onLibraryChanged?.invoke()
                }
            } catch (e: Throwable) {
                log("download: ${job.store} ${job.id} stopped: $e")
                e.cause?.let { log("download: cause: $it") }
                state = State.FAILED
                error = shortError(job, e)
            }
            end(app, job, state, error)
        }, "mlr-store-download").start()
    }

    /** The folder a store's installed game really is in; null when it is not installed from that store. */
    private fun installedDir(ctx: Context, store: String, id: String): File? = runCatching { GameLibrary.load(ctx) }.getOrDefault(emptyList())
        .firstOrNull { it.installedBy == store && it.storeAppId == id && it.installDir.isNotEmpty() }
        ?.let { File(it.installDir) }?.takeIf { it.isDirectory }

    /** Where an installed game's folder stands: add-ons and repairs go there, not into the folder for new games. */
    fun installedParent(ctx: Context, store: String, id: String): File? = installedDir(ctx, store, id)?.parentFile

    /** The folder of a download inside [parent]: the installed game's own one when it is there (the store may name the
     *  game differently by now), else the one named after the game. */
    fun destFor(ctx: Context, store: String, id: String, parent: File, gameName: String, fallback: String): File =
        installedDir(ctx, store, id)?.takeIf { it.parentFile?.absolutePath == parent.absolutePath } ?: folderFor(parent, gameName, fallback)

    /** The folder a game is downloaded into, inside the folder for installed games. */
    fun folderFor(parent: File, gameName: String, fallback: String): File =
        File(parent, gameName.replace(Regex("[\\\\/:*?\"<>|\\u0000-\\u001f]"), " ").replace(Regex("\\s+"), " ").trim().trimEnd('.').ifEmpty { fallback })
}
