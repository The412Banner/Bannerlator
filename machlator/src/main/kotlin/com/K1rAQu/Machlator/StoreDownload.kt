package com.K1rAQu.Machlator

import java.io.File
import java.io.RandomAccessFile
import java.nio.ByteBuffer
import java.nio.channels.FileChannel
import java.security.MessageDigest
import java.util.concurrent.ConcurrentHashMap
import java.util.concurrent.DelayQueue
import java.util.concurrent.Delayed
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * What a preparation of a download (file lists, the executable, what is already on disk, the room) is doing, for the
 * window that shows it; [cancel] works from any thread and is honoured between steps. Each stage's duration is logged
 * when the next one begins, and the whole at [finish]. No Android classes.
 */
class StorePrep(private val log: (String) -> Unit = {}) {
    enum class Stage { CONNECT, FILE_LISTS, PROCESSOR, EXISTING, ROOM }

    class Cancelled : RuntimeException("the preparation was cancelled")

    @Volatile var stage = Stage.CONNECT; private set
    @Volatile var done = 0L; private set
    @Volatile var total = 0L; private set
    @Volatile var cancelled = false; private set
    /** Called on any thread when the stage or its numbers changed. */
    @Volatile var onChange: (() -> Unit)? = null
    private val start = System.nanoTime()
    private var since = start

    @Synchronized
    fun stage(s: Stage, total: Long = 0) {
        check()
        val now = System.nanoTime()
        log("prepare: ${stage.name.lowercase()} took ${(now - since) / 1_000_000} ms")
        since = now
        stage = s; done = 0; this.total = total
        onChange?.invoke()
    }

    fun progress(done: Long, total: Long = this.total) {
        this.done = done; this.total = total
        onChange?.invoke()
    }

    fun cancel() { cancelled = true; onChange?.invoke() }

    /** Throws [Cancelled] once the player cancelled. */
    fun check() { if (cancelled) throw Cancelled() }

    @Synchronized
    fun finish(what: String) {
        val now = System.nanoTime()
        log("prepare: ${stage.name.lowercase()} took ${(now - since) / 1_000_000} ms; $what in ${(now - start) / 1_000_000} ms in all")
        since = now
    }
}

/**
 * EXPERIMENTAL (branch experimental/steam): downloads a game a store gives as files cut into chunks (Steam, GOG).
 *
 * No Android classes and nothing of one store: a store lays the files out as a [Plan] and gives the chunks through a
 * [Source]. What happens here:
 *  - the look before the download: the main executable's first chunk, to say which processor the build is for;
 *  - the download: chunks in parallel, each checked against its checksum before it is written; a journal of the
 *    chunks that are safely on disk (data first, then the record), so a stop, a crash or a closed app costs at most
 *    the last seconds; then every file's checksum against the store's list, and the links of the bundle made as copies.
 *  - a server that does not answer, answers 5xx / 429, or the network blinking does not end the download: the chunk
 *    goes back in the line with a growing wait and is asked of another server; the others go on meanwhile. Only an
 *    error that does not pass (a refusal that stays after the server list was read again, data that never matches,
 *    no room) or 30 minutes without a single chunk end it.
 * A store's protection of an executable is not looked for and never removed.
 */
class StoreDownload(private val source: Source, private val log: (String) -> Unit = {}) {

    /** Where chunks come from. */
    interface Source {
        /** The digest a chunk's [Chunk.id] and a file's [Item.hash] are made with: "SHA-1" (Steam) or "MD5" (GOG). */
        val hashAlgorithm: String
        /** How many servers there are to turn to; [fetch] gets a number below it. May change after [recover]. */
        val servers: Int
        fun serverName(server: Int): String
        /** Puts the chunk's data, decrypted and unpacked, into [dest] and returns its length. Throws when it cannot. */
        fun fetch(item: Item, chunk: Chunk, server: Int, dest: ByteArray): Int
        /** The store's name for the player ("Steam", "GOG"). */
        val storeName: String get() = "?"
        /**
         * Asked after a series of failures: reads the list of servers (and what lets them be used) again. True when it
         * got a usable list. Called from one worker at a time, at most once a minute.
         */
        fun recover(): Boolean = false
        /** How long the server asked to wait before the next request (Retry-After), in ms; 0 when it said nothing. */
        fun retryAfterMs(e: Throwable): Long = 0
    }

    /** A piece of a file: [id] is the digest of its [size] bytes, [ref] whatever the store needs to ask for it. */
    class Chunk(val id: ByteArray, val offset: Long, val size: Int, val ref: Any?)

    /** A file: [hash] is the digest of the whole file (empty when the store gives none), [group] the store's depot. */
    class Item(val path: String, val size: Long, val hash: ByteArray, val group: String, val chunks: List<Chunk>, val executable: Boolean)

    class Plan(
        val name: String, val dest: File, val journalDir: File,
        val files: List<Item>, val folders: List<String>,
        val links: List<BundleLinks.Link>, val skippedLinks: List<String>, val linkBytes: Long,
        /** What of the game is not downloaded, and why (language packs, add-ons, parts not owned). */
        val leftOut: List<String>,
        /** Names the exact content (the store's depots and versions). A journal of other content is not continued. */
        val content: String,
    ) {
        val bytes: Long get() = files.sumOf { it.size }
        /**
         * The bundles the store's own launcher starts, as paths inside [dest] with what it calls them (Steam's launch
         * options); empty when the store says nothing. Used to name the tiles when the folder holds several .app bundles
         * (The Long Dark from Steam: the game and WINTERMUTE, 2026-12-12).
         */
        @Volatile var launchApps: List<Pair<String, String>> = emptyList()
        /**
         * The store's ids of the add-ons whose files this plan holds (Steam: the app ids of the DLC whose depots are
         * part of it); empty when the store has no such notion. Kept when the installation is done: a game asks its
         * store whether an add-on is installed, and the store's client on the phone installed nothing (The Long Dark
         * offered to download WINTERMUTE, which was on the disk, 2026-12-13).
         */
        @Volatile var addOnIds: List<String> = emptyList()
        /** The wrapper of a Windows game (eON, Cider, Wine) the file list shows; null for none. Read once. */
        val wrapper: WrapperCheck.Found? by lazy { WrapperCheck.check(files.map { it.path } + folders) }
        /** The online services whose libraries the game carries ([StoreListing.notes]). */
        val notes: String by lazy { StoreListing.notes(files.map { it.path }) }
    }

    class Executable(val path: String, val info: MachO.Info)

    /**
     * Bytes of chunks held in memory at a time. GOG's chunks are up to 20 MB: up to 0.3.20 eight workers each held one
     * packed (twice while it grew) and unpacked, more than the 256 MB heap of a phone has (user, 2026-12-11: the
     * download stopped every few seconds with "Failed to allocate a 10337760 byte allocation").
     */
    @Volatile var memory: Long = Runtime.getRuntime().maxMemory() / 4

    /** The share of [limit] the chunks under way take; one chunk is always let through, however large. */
    private class Room(private var limit: Long) {
        private val lock = java.util.concurrent.locks.ReentrantLock()
        private val freed = lock.newCondition()
        private var used = 0L

        /** Waits until [n] bytes fit; false when [stop] said so first. */
        fun take(n: Long, stop: () -> Boolean): Boolean {
            lock.lock()
            try {
                while (used > 0 && used + n > limit) {
                    if (stop()) return false
                    freed.await(200, TimeUnit.MILLISECONDS)
                }
                used += n
                return true
            } finally { lock.unlock() }
        }
        fun give(n: Long) { lock.lock(); try { used -= n; freed.signalAll() } finally { lock.unlock() } }
        /** The memory did run out: half of it from now on. */
        fun shrink(): Long { lock.lock(); try { limit = (limit / 2).coerceAtLeast(1); return limit } finally { lock.unlock() } }
    }

    /** UNREACHABLE: the servers gave nothing for [OUTAGE_MS]; what is on disk is kept, a later run continues. */
    enum class Outcome { DONE, PAUSED, UNREACHABLE }

    /** What holds the download up while the servers do not answer: shown instead of the speed. */
    class Status(val retryInSec: Int, val reason: String)

    /** Called from the download's thread about every two seconds: a [Status] while chunks are failing, null when they are not. */
    @Volatile var onStatus: ((Status?) -> Unit)? = null

    /** One file of the plan whole in memory (small ones only: Info.plist). Null when it is larger than [max]. */
    private fun fetch(plan: Plan, item: Item, max: Int = 4 shl 20): ByteArray? {
        if (item.size > max) return null
        val out = ByteArray(item.size.toInt())
        for (c in item.chunks) {
            val buf = ByteArray(c.size)
            fetchAnyServer(item, c, buf)
            System.arraycopy(buf, 0, out, c.offset.toInt(), buf.size)
        }
        return out
    }

    /** A chunk for the look before the download: the servers in turn, a few times, before the error stands. */
    private fun fetchAnyServer(item: Item, c: Chunk, buf: ByteArray): Int {
        var last: Throwable? = null
        val n = source.servers.coerceAtLeast(1)
        for (attempt in 0 until minOf(4, n + 1)) {
            // A server that answers 503 does so for a moment: the next try waits a little longer each time.
            if (attempt > 0) Thread.sleep(RETRY_LOOK_MS * attempt)
            try {
                return source.fetch(item, c, attempt % n, buf)
            } catch (e: Exception) {
                last = e
                log("download: ${item.path}: ${source.serverName(attempt % n)}: $e")
            }
        }
        throw last ?: IllegalStateException("no server")
    }

    /**
     * What a look at a game's files before the download found: [result] is [StoreListing.ARM64], [StoreListing.INTEL_ONLY]
     * or [StoreListing.NOTHING] with the [reason]; [exe] the program it was read from.
     */
    class Look(val result: Int, val reason: String, val exe: Executable?, val wrapper: WrapperCheck.Found?, val notes: String) {
        fun describe(): String = (exe?.let { "${it.path}: ${it.info.describe()}" } ?: reason) +
            (if (exe != null && reason.isNotEmpty()) "; $reason" else "") +
            (if (wrapper != null) "; a Windows game in a wrapper: ${wrapper.describe()}" else "") +
            (if (notes.isNotEmpty()) "; carries $notes" else "")
    }

    /**
     * [mainExecutable] as a result that can be kept. Throws when the store's servers did not give what was asked for:
     * such a failure says nothing about the game (up to 0.3.97 a 503 for Info.plist was kept as "no executable", and
     * RoboCop: Rogue City, an arm64 game, stayed out of the list until its next update).
     */
    fun look(plan: Plan): Look {
        val exe = mainExecutable(plan)
        val result = when {
            exe == null || !exe.info.isMachO -> StoreListing.NOTHING
            exe.info.hasArm64 -> StoreListing.ARM64
            else -> StoreListing.INTEL_ONLY
        }
        val why = if (result != StoreListing.NOTHING) emptyList() else listOf(when {
            exe != null -> "${exe.path} is not a program for the Mac"
            StoreListing.bundles(plan.files.map { it.path }, emptyList()).isEmpty() -> StoreListing.REASON_NO_APP
            else -> "no executable found in the .app"
        }) + plan.leftOut.filter { "not owned" in it }
        return Look(result, why.joinToString("; "), exe, plan.wrapper, plan.notes)
    }

    /**
     * The main executable of the game and the processors it is built for, read from its first chunk before anything
     * else is downloaded (Info.plist names it; only that one chunk of it is fetched). Where the game has several
     * bundles ([StoreListing.bundles]), one with arm64 code wins. Null when the plan holds no .app with an executable
     * (the reason is logged); an error of the servers is thrown.
     */
    fun mainExecutable(plan: Plan): Executable? {
        // Names in any case: the game was made for a file system that does not tell them apart.
        val byPath = plan.files.associateBy { it.path.lowercase() }
        val apps = StoreListing.bundles(plan.files.map { it.path }, plan.launchApps.map { it.first })
        if (apps.isEmpty()) { log("download: no .app/Contents/Info.plist among the files"); return null }
        var best: Executable? = null
        for (app in apps.take(MAX_BUNDLES)) {
            val e = executableOf(plan, app, byPath) ?: continue
            if (e.info.hasArm64) return e
            val b = best
            if (b == null || (!b.info.isMachO && e.info.isMachO)) best = e
        }
        return best
    }

    /** The program the bundle [app] starts; where that is a launch script, the program the script starts. */
    private fun executableOf(plan: Plan, app: String, byPath: Map<String, Item>): Executable? {
        val plist = byPath["$app/Contents/Info.plist".lowercase()] ?: return null
        val bytes = fetch(plan, plist)
        val name = bytes?.let { b -> runCatching { (Plist.parseDict(b)["CFBundleExecutable"] as? String)?.trim() }
            .onFailure { log("download: Info.plist of $app: $it") }.getOrNull() }?.takeIf { it.isNotEmpty() }
        val dir = "$app/Contents/MacOS/"
        val programs = plan.files.filter { it.path.startsWith(dir, ignoreCase = true) && it.chunks.isNotEmpty() }
        val main = name?.let { byPath[(dir + it).lowercase()] }?.takeIf { it.chunks.isNotEmpty() }
            ?: programs.firstOrNull { it.path.substringAfterLast('/').lowercase() in LaunchScript.NAMES }
            ?: programs.filter { it.executable }.maxByOrNull { it.size }
        if (main == null) { log("download: no executable found in $app (CFBundleExecutable=$name)"); return null }
        val first = probe(main)
        if (first.info.isMachO) return first
        // A script (run.sh, Launch.sh, or one named like the game): its start line names the program, read as data.
        val text = if (main.size <= MAX_SCRIPT) runCatching { fetch(plan, main)?.let { String(it) } }.getOrNull() else null
        if (text != null && text.startsWith("#!")) {
            val started = runCatching { LaunchScript.parse(text, "/game/${main.path}").executable }.getOrNull()
                ?.removePrefix("/game/")?.let { byPath[it.lowercase()] }?.takeIf { it.chunks.isNotEmpty() && it !== main }
            if (started != null) probe(started).let { if (it.info.isMachO) return it }
        }
        // Nothing the script says in so many words: the largest programs beside it.
        for (p in programs.filter { it !== main && it.executable && it.size >= MIN_PROGRAM && LIBRARY.none { e -> it.path.endsWith(e, ignoreCase = true) } }
            .sortedByDescending { it.size }.take(2)) probe(p).let { if (it.info.isMachO) return it }
        return first
    }

    /** The processors of one file of the plan, from its first chunk. */
    private fun probe(item: Item): Executable {
        val first = item.chunks.first()
        val buf = ByteArray(first.size)
        val n = fetchAnyServer(item, first, buf)
        val info = MachO.probe(buf, n)
        log("download: ${item.path}: ${if (info.isMachO) info.describe() else "not a Mach-O file"}")
        return Executable(item.path, info)
    }

    // ---------------------------------------------------------------- the journal

    /**
     * Chunks known to be on disk (file index shl 32 or chunk index) and files whose whole checksum was checked.
     * [valid]: the file is of this plan and folder. [adopted]: what the folder held before was already looked at.
     */
    class Journal(val chunks: MutableSet<Long>, val verified: MutableSet<Int>, var valid: Boolean = false, var adopted: Boolean = false) {
        /**
         * CRC-32 of what was written for a chunk the store gives no digest of (Epic: a slice of a shared chunk, which
         * the source checked whole before it was cut). The check at the end compares the file with it, so that it can
         * tell a chunk the drive does not give back as written from one that was fetched wrong, and name the chunks
         * to fetch again; without it a file of 465 such pieces could only be fetched whole.
         */
        val written: MutableMap<Long, Int> = ConcurrentHashMap()
    }

    private fun journalFile(plan: Plan) = File(plan.journalDir, "journal.txt")
    private fun header(plan: Plan) = "$MAGIC\t${plan.content}\t${plan.dest.absolutePath}"

    fun readJournal(plan: Plan): Journal {
        val j = Journal(ConcurrentHashMap.newKeySet(), ConcurrentHashMap.newKeySet())
        val f = journalFile(plan)
        if (!f.isFile) return j
        val lines = f.readLines()
        if (lines.firstOrNull() != header(plan)) {
            log("download: the journal is of other content or another folder: starting over")
            return j
        }
        j.valid = true
        for (line in lines.drop(1)) {
            val p = line.split('\t')
            // A torn last line (the app was killed while writing it) is simply not counted.
            when {
                p.size == 3 && p[0] == "c" -> { val a = p[1].toIntOrNull(); val b = p[2].toIntOrNull(); if (a != null && b != null) j.chunks += key(a, b) }
                // With the CRC-32 of what was written (since 0.3.57; an older version of this app does not count such
                // a line and fetches the chunk again).
                p.size == 4 && p[0] == "c" -> {
                    val a = p[1].toIntOrNull(); val b = p[2].toIntOrNull(); val crc = p[3].toLongOrNull(16)
                    if (a != null && b != null && crc != null) { j.chunks += key(a, b); j.written[key(a, b)] = crc.toInt() }
                }
                p.size == 2 && p[0] == "v" -> p[1].toIntOrNull()?.let { j.verified += it }
                p.size == 3 && p[0] == "x" -> { val a = p[1].toIntOrNull(); val b = p[2].toIntOrNull(); if (a != null && b != null) { j.chunks -= key(a, b); j.written.remove(key(a, b)) } }
                p.size == 2 && p[0] == "u" -> p[1].toIntOrNull()?.let { j.verified -= it }
                p.size == 1 && p[0] == "a" -> j.adopted = true
            }
        }
        // A journal of an older version of this app has no "a": one with records was written by a download, which
        // starts only after the look at the folder.
        if (j.chunks.isNotEmpty() || j.verified.isNotEmpty()) j.adopted = true
        return j
    }

    /** Bytes of the plan that are not on disk yet according to the journal. */
    fun remaining(plan: Plan, journal: Journal = readJournal(plan)): Long {
        var left = 0L
        plan.files.forEachIndexed { fi, f -> f.chunks.forEachIndexed { ci, c -> if (key(fi, ci) !in journal.chunks) left += c.size } }
        return left
    }

    /**
     * Free bytes the destination must have for the rest of the download: the missing data, the copies made for links, a
     * margin. Data written over what a file already holds (an installed game being repaired) takes no new room.
     */
    fun roomNeeded(plan: Plan, journal: Journal = readJournal(plan)): Long {
        val there = plan.dest.isDirectory
        var need = 0L
        plan.files.forEachIndexed { fi, f ->
            var missing = 0L
            f.chunks.forEachIndexed { ci, c -> if (key(fi, ci) !in journal.chunks) missing += c.size }
            if (missing > 0) need += if (there) minOf(missing, (f.size - File(plan.dest, f.path).length()).coerceAtLeast(0)) else missing
        }
        return need + plan.linkBytes + MARGIN
    }

    /** Opens the journal for writing: a new one when there is none of this plan, a torn last line closed. */
    private fun openJournal(plan: Plan, journal: Journal): File {
        plan.journalDir.mkdirs()
        val jf = journalFile(plan)
        if (!journal.valid) {
            jf.writeText(header(plan) + "\n")
            journal.chunks.clear(); journal.verified.clear(); journal.written.clear(); journal.adopted = false
            journal.valid = true
        } else if (jf.length() > 0 && RandomAccessFile(jf, "r").use { it.seek(it.length() - 1); it.read() } != '\n'.code) {
            // A last line torn by a kill: closed here, so that the next record does not run into it and get lost with it.
            java.io.FileOutputStream(jf, true).use { it.write('\n'.code) }
        }
        return jf
    }

    /**
     * Takes back what the journal says of data that is no longer there: of files that are gone, and of chunks behind
     * the end of a file (the player deleted the folder or a file of it while the
     * download was paused). A file not yet complete is shorter than it will be ([downloadMissing]): its chunks in front
     * of its end stay. One that is longer (of another version of the game, not cut to its length yet) keeps its chunks
     * and is checked again. Without this [downloadMissing] would skip the recorded chunks and, where the file was also
     * recorded as checked, never look at it again: the game would be installed with holes in its files. Written to the
     * journal before anything is created in the folder, so that a kill in between cannot bring the old records back.
     */
    private fun dropVanished(plan: Plan, journal: Journal, jf: File) {
        if (journal.chunks.isEmpty() && journal.verified.isEmpty()) return
        val lines = StringBuilder()
        var files = 0
        for ((fi, f) in plan.files.withIndex()) {
            val recorded = f.chunks.indices.filter { key(fi, it) in journal.chunks }
            val checked = fi in journal.verified
            if (recorded.isEmpty() && !checked) continue
            val length = File(plan.dest, f.path).let { if (it.isFile) it.length() else -1L }
            if (length == f.size) continue
            val lost = recorded.filter { f.chunks[it].offset + f.chunks[it].size > length }
            if (lost.isEmpty() && !checked) continue
            files++
            for (ci in lost) { lines.append("x\t$fi\t$ci\n"); journal.chunks -= key(fi, ci); journal.written.remove(key(fi, ci)) }
            if (checked) { lines.append("u\t$fi\n"); journal.verified -= fi }
        }
        if (files == 0) return
        log("download: $files files the journal knew are gone from ${plan.dest} or of another length: downloaded again")
        java.io.FileOutputStream(jf, true).use { it.write(lines.toString().toByteArray()); it.fd.sync() }
    }

    /**
     * Before a download, in its preparation: what the destination already holds of these files is looked at once
     * (every chunk of a file whose data matches its checksum is recorded as downloaded), so the
     * download does not fetch it again and the room asked for is what is really missing. Nothing is looked at, and
     * nothing written, when the folder does not exist yet (a clean install) or this was done before. [progress] gets
     * (files looked at, files to look at). Returns the journal; false in [first] when [stop] said so (what was found
     * so far is kept in the journal, a later look goes on with the rest).
     */
    fun adoptExisting(plan: Plan, progress: (Long, Long) -> Unit = { _, _ -> }, stop: () -> Boolean = { false }): Pair<Boolean, Journal> {
        // An unplugged drive looks like a folder whose files are all gone: what the journal knows of them must stay.
        StoragePaths.missingVolume(plan.dest.path)?.let { throw IllegalStateException(StoragePaths.NOT_CONNECTED + it) }
        val journal = readJournal(plan)
        if (journal.adopted && plan.dest.isDirectory) {
            dropVanished(plan, journal, openJournal(plan, journal))
            return true to journal
        }
        if (!plan.dest.isDirectory) {
            // A journal of a folder that is gone says nothing true any more.
            if (journal.valid) { journalFile(plan).delete(); return true to Journal(ConcurrentHashMap.newKeySet(), ConcurrentHashMap.newKeySet()) }
            return true to journal
        }
        val jf = openJournal(plan, journal)
        val finished = adopt(plan, journal, jf, { d, t -> progress(d, t) }, stop)
        return finished to journal
    }

    // ---------------------------------------------------------------- the download

    /**
     * Downloads what is missing and checks the result. [progress] gets (bytes on disk, bytes in all, phase);
     * [stop] is asked between chunks. Returns PAUSED when [stop] said so, UNREACHABLE after [OUTAGE_MS] without a
     * chunk; throws with the reason when the download cannot go on (no room, a chunk refused for good, data that does
     * not match after a second attempt).
     */
    /** True when a stop means "throw the download away": [run] then ends at once instead of finishing the chunks under way. */
    @Volatile var hurry: () -> Boolean = { false }

    /**
     * Whether the destination is written as a removable drive, which is slower than the network (see downloadMissing):
     * null = told by its path ([StoragePaths.removable]). The PC test sets it, having no such path.
     */
    @Volatile var removableDrive: Boolean? = null
    /** On a removable drive: how many bytes may be written and not yet forced to it before the workers wait. */
    @Volatile var unsyncedMax: Long = UNSYNCED_MAX

    /** Chunks written by the [run] under way: what the check at its end knows the drive was given moments ago. */
    private val writtenThisRun: MutableSet<Long> = ConcurrentHashMap.newKeySet()

    fun run(plan: Plan, threads: Int, progress: (Long, Long, Int) -> Unit, stop: () -> Boolean): Outcome {
        if (source.servers < 1) throw IllegalStateException("no content server")
        // An unplugged drive looks like a folder whose files are all gone: what the journal knows of them must stay.
        StoragePaths.missingVolume(plan.dest.path)?.let { throw IllegalStateException(StoragePaths.NOT_CONNECTED + it) }
        restoreAside(plan)  // files of a folder an earlier run was cut off setting aside go back first
        val journal = readJournal(plan)
        val jf = openJournal(plan, journal)
        dropVanished(plan, journal, jf)
        if (!journal.adopted) {
            // No look at the folder yet (a first run, or the journal was lost or is of an older version of this app):
            // what the folder already holds of these files is looked at, so that it is not downloaded a second time.
            if (!adopt(plan, journal, jf, { d, t -> progress(d, t, PHASE_ADOPT) }, stop)) return Outcome.PAUSED
        }
        val need = roomNeeded(plan, journal)
        plan.dest.mkdirs()
        val free = plan.dest.usableSpace
        if (remaining(plan, journal) > 0 && free < need) {
            // A drive taken out since the look above answers 0 free bytes (user's log, 2026-12-13: "not enough room:
            // 25926165955 bytes needed, 0 free" for a drive that had been unplugged): said as what it is.
            StoragePaths.missingVolume(plan.dest.path)?.let { throw IllegalStateException(StoragePaths.NOT_CONNECTED + it) }
            throw IllegalStateException("not enough room: $need bytes needed, $free free (the folder is there: ${plan.dest.isDirectory})")
        }
        for (d in plan.folders) {
            if (stop()) return Outcome.PAUSED
            File(plan.dest, d).mkdirs()
        }

        val total = plan.bytes
        val remade = HashSet<String>()
        writtenThisRun.clear()
        for (round in 1..2) {
            var outcome: Outcome
            while (true) {
                try {
                    outcome = downloadMissing(plan, threads, journal, jf, total, progress, stop)
                    break
                } catch (e: Unwritable) {
                    // A file the drive would not open: made anew by going round the damaged entry ([remake]). What
                    // the journal knew of the file is taken back, and the run goes on with its chunks among the
                    // missing ones. Not twice for one file, and not for file after file: then the drive itself is at
                    // fault. A drive that is gone is said to be that.
                    val cause = e.cause ?: e
                    StoragePaths.missingVolume(plan.dest.path)?.let { throw IllegalStateException(StoragePaths.NOT_CONNECTED + it, cause) }
                    if (!remade.add(e.path) || remade.size > REMADE_LIMIT || !remake(plan, plan.files[e.fi], cause)) {
                        throw IllegalStateException("${e.path} could not be written: $cause", cause)
                    }
                    dropVanished(plan, journal, jf)
                }
            }
            when (outcome) {
                Outcome.PAUSED -> return Outcome.PAUSED
                Outcome.UNREACHABLE -> return Outcome.UNREACHABLE
                Outcome.DONE -> {}
            }
            val v = verifyFiles(plan, journal, jf, total, progress, stop) ?: return Outcome.PAUSED
            if (v.bad == 0) break
            // Chunks that were checked, written in this very run, and now read back different: the drive (its file
            // system, its cable, the drive itself) does not hold what is written to it. Fetching them again helps
            // when it happened to a few; when it happened to a large share of what was written, a second download of
            // the same size ends the same way (user's log, 2026-12-13: 12018 of 12447 chunks of Disco Elysium on a
            // USB SSD, then 11788 again after 10 GB more), so the run ends after the first one and says why.
            val hopeless = v.driveNow >= DRIVE_FAIL_MIN && v.driveNow * 4L >= v.writtenNow
            if (round == 2 || hopeless) {
                if (v.driveNow > 0) {
                    throw IllegalStateException("$DRIVE_UNRELIABLE${v.driveNow} of ${v.writtenNow} chunks written in this run read back " +
                        "different, in ${v.driveFiles} files (check ${round} of 2); ${v.bad} files do not match in all")
                }
                throw IllegalStateException("${v.bad} files do not match the store's list after a second download")
            }
            log("download: ${v.bad} files did not match; their bad chunks are downloaded again")
        }
        val unmade = BundleLinks.materialize(plan.dest, plan.links)
        if (unmade.isNotEmpty()) throw IllegalStateException("links that could not be made as copies: ${unmade.take(5)}")
        java.io.FileOutputStream(jf, true).use { it.write("done\n".toByteArray()); it.fd.sync() }
        return Outcome.DONE
    }

    /**
     * Takes over what is already in the folder: every chunk not yet in the journal, of an existing file (one whose
     * download was not finished is shorter, one of another version of the game may be longer), whose data matches its checksum is recorded as downloaded. [progress] gets (files looked at, files to
     * look at). Ends with "a" in the journal; returns false when [stop] said so (what was found so far is kept).
     */
    private fun adopt(plan: Plan, journal: Journal, jf: File, progress: (Long, Long) -> Unit, stop: () -> Boolean): Boolean {
        val started = System.nanoTime()
        // Looking at every file of a large game (48025 for Project Zomboid) on shared storage takes minutes: a pause
        // is honoured here too, and the card shows how far the look got (0.2.18 showed nothing and did not pause).
        val present = ArrayList<IndexedValue<Item>>()
        if (plan.dest.isDirectory) {
            val all = plan.files.size.toLong()
            for ((fi, f) in plan.files.withIndex()) {
                if (fi % 64 == 0) {
                    if (stop()) return false
                    progress(fi.toLong(), all)
                }
                if (f.size > 0 && f.chunks.indices.any { key(fi, it) !in journal.chunks } &&
                    File(plan.dest, f.path).let { it.isFile && it.length() >= 1 }) present += IndexedValue(fi, f)
            }
        }
        if (present.isNotEmpty()) {
            val bytes = present.sumOf { File(plan.dest, it.value.path).length() }
            log("download: ${present.size} of ${plan.files.size} files are already in the folder: checking them ($bytes bytes)")
            val md = MessageDigest.getInstance(source.hashAlgorithm)
            var buf = ByteArray(1 shl 20)
            var found = 0
            var foundBytes = 0L
            progress(0, present.size.toLong())
            for ((n, entry) in present.withIndex()) {
                val (fi, f) = entry
                val good = ArrayList<Int>()
                val length = File(plan.dest, f.path).length()
                // Pieces without digests of their own (Epic): the whole file against its checksum, all or nothing.
                if (length == f.size && f.chunks.all { it.id.isEmpty() } && f.hash.isNotEmpty()) {
                    md.reset()
                    File(plan.dest, f.path).inputStream().use { input ->
                        while (true) {
                            if (stop()) return false
                            val r = input.read(buf)
                            if (r <= 0) break
                            md.update(buf, 0, r)
                        }
                    }
                    if (md.digest().contentEquals(f.hash)) {
                        for (ci in f.chunks.indices) if (key(fi, ci) !in journal.chunks) { good += ci; foundBytes += f.chunks[ci].size }
                    }
                }
                if (good.isEmpty()) RandomAccessFile(File(plan.dest, f.path), "r").use { raf ->
                    for ((ci, c) in f.chunks.withIndex()) {
                        if (stop()) return false
                        if (key(fi, ci) in journal.chunks || c.id.isEmpty()) continue  // no digest of its own: not adoptable
                        if (c.offset + c.size > length) break  // the file ends before it
                        if (buf.size < c.size) buf = ByteArray(c.size)
                        raf.seek(c.offset)
                        raf.readFully(buf, 0, c.size)
                        md.reset()
                        md.update(buf, 0, c.size)
                        if (md.digest().contentEquals(c.id)) { good += ci; foundBytes += c.size }
                    }
                }
                if (good.isNotEmpty()) {
                    java.io.FileOutputStream(jf, true).use { out ->
                        out.write(good.joinToString("") { "c\t$fi\t$it\n" }.toByteArray())
                        out.fd.sync()
                    }
                    for (ci in good) journal.chunks += key(fi, ci)
                    found += good.size
                }
                progress(n + 1L, present.size.toLong())
            }
            log("download: $found chunks ($foundBytes bytes) were already there and are not downloaded again " +
                "(${(System.nanoTime() - started) / 1_000_000} ms)")
        }
        java.io.FileOutputStream(jf, true).use { it.write("a\n".toByteArray()); it.fd.sync() }
        journal.adopted = true
        return true
    }

    /** A chunk waiting its turn; after a failure it waits [at] out before it is asked for again. */
    private class Task(val fi: Int, val ci: Int, val order: Int) : Delayed {
        @Volatile var at = 0L  // System.nanoTime() from which it may be asked for
        var temporary = 0      // failures that pass (a busy server, the network)
        var refused = 0        // refusals (401/403/404/410) and errors of no known kind
        var damaged = 0        // data that did not match its checksum
        override fun getDelay(unit: TimeUnit): Long = unit.convert(at - System.nanoTime(), TimeUnit.NANOSECONDS)
        // Those ready at the same time go in the order of the files: each file grows from its start to its end.
        override fun compareTo(other: Delayed): Int { val o = other as Task; return if (at != o.at) at.compareTo(o.at) else order.compareTo(o.order) }
    }

    private fun downloadMissing(plan: Plan, threads: Int, journal: Journal, jf: File, total: Long,
                                progress: (Long, Long, Int) -> Unit, stop: () -> Boolean): Outcome {
        val onDisk = AtomicLong(total - remaining(plan, journal))
        progress(onDisk.get(), total, PHASE_DOWNLOAD)
        val channels = ConcurrentHashMap<Int, FileChannel>()
        val leftInFile = HashMap<Int, AtomicInteger>()
        val queue = DelayQueue<Task>()
        var count = 0
        val started = System.nanoTime()
        for ((fi, f) in plan.files.withIndex()) {
            if (fi % 64 == 0 && stop()) return Outcome.PAUSED
            val file = File(plan.dest, f.path)
            val missing = f.chunks.indices.filter { key(fi, it) !in journal.chunks }
            val length = if (file.isFile) file.length() else -1L
            if (missing.isEmpty() && length == f.size) continue
            if (length < 0) file.parentFile?.mkdirs()
            // A file is never given its full length ahead of its data. Up to 0.3.15 every file was, before the first
            // chunk: nothing on the phone's own storage, which keeps holes, but a USB drive (exFAT, NTFS) may fill the
            // whole length with zeros then - the size of the game written at 0%, deaf to a pause (user, 2026-12-10).
            if (length > f.size || f.size == 0L) RandomAccessFile(file, "rw").use { it.setLength(f.size) }
            if (missing.isNotEmpty()) {
                leftInFile[fi] = AtomicInteger(missing.size)
                for (ci in missing) { queue += Task(fi, ci, count); count++ }
            }
        }
        log("download: ${plan.files.size} files looked through in ${(System.nanoTime() - started) / 1_000_000} ms, into ${plan.dest}")
        if (count == 0) return Outcome.DONE
        val workers = threads.coerceIn(1, 16)
        log("download: $count chunks to download, $workers at a time, ${source.servers} servers, at most $PER_SERVER at a time from one server")

        val pending = ArrayList<Long>()      // written, not yet known to be on disk
        val toClose = ArrayList<Int>()
        val failure = AtomicReference<Throwable?>(null)
        val serverTurn = AtomicInteger(0)
        val written = AtomicInteger(0)
        val lastSuccess = AtomicLong(System.nanoTime())
        val failStreak = AtomicInteger(0)
        val lastTrouble = AtomicReference<String?>(null)
        val restUntil = ConcurrentHashMap<Int, Long>()       // server -> nanoTime until which it is left alone
        val serverFails = ConcurrentHashMap<Int, AtomicInteger>()
        val inFlight = ConcurrentHashMap<Int, AtomicInteger>()
        val lastRecover = AtomicLong(0L)
        val recovering = Any()
        val room = Room(memory)
        val outOfMemory = AtomicInteger(0)   // in a row
        val unreachable = java.util.concurrent.atomic.AtomicBoolean(false)
        // A drive that can be taken out (a USB drive, a memory card) is as a rule slower than the network, and what
        // is written to it first lands in the phone's memory: with nothing holding the workers back, gigabytes waited
        // there to be written. The bar then ran ahead of the drive, and the force to disk in [commit] took minutes, in
        // which the numbers stood still and a pause or a cancel was not heard, since both wait for that force (user,
        // 2026-12-10 and 2026-12-13). On such a drive the workers wait while more than [UNSYNCED_MAX] bytes are
        // written and not yet forced, and the force comes more often: each one is then short, the bar shows what the
        // drive really holds, and a pause takes a moment. The phone's own storage is written as before.
        val slowDrive = removableDrive ?: StoragePaths.removable(plan.dest.path)
        val aheadMax = unsyncedMax
        val commitMs = if (slowDrive) COMMIT_SLOW_MS else COMMIT_MS
        val unsynced = AtomicLong(0L)
        if (slowDrive) log("download: ${plan.dest} is on a removable drive: at most ${aheadMax shr 20} MiB written ahead of the force to disk; mounted as: ${StoragePaths.mountsOf(plan.dest.path)}")
        val crcs = ConcurrentHashMap<Long, Int>()  // of chunks without a digest of their own, until they are recorded

        fun channel(fi: Int): FileChannel = channels.computeIfAbsent(fi) {
            val file = File(plan.dest, plan.files[fi].path)
            fault?.invoke("open", file)?.let { throw it }
            RandomAccessFile(file, "rw").channel
        }
        // Data first, then the journal: a chunk is recorded only after the file that holds it was forced to disk.
        fun commit() {
            val batch: List<Long>
            val closing: List<Int>
            synchronized(pending) {
                batch = ArrayList(pending); pending.clear()
                closing = ArrayList(toClose); toClose.clear()
            }
            if (batch.isEmpty() && closing.isEmpty()) return
            val began = System.nanoTime()
            for (fi in batch.map { (it ushr 32).toInt() }.toSet()) channels[fi]?.force(false)
            if (batch.isNotEmpty()) {
                java.io.FileOutputStream(jf, true).use { out ->
                    out.write(batch.joinToString("") {
                        val crc = crcs[it]
                        "c\t${(it ushr 32).toInt()}\t${(it and 0xFFFFFFFFL).toInt()}" + (if (crc != null) "\t%08x".format(crc) else "") + "\n"
                    }.toByteArray())
                    out.fd.sync()
                }
                for (k in batch) crcs.remove(k)?.let { journal.written[k] = it }
                journal.chunks += batch
                val bytes = batch.sumOf { plan.files[(it ushr 32).toInt()].chunks[(it and 0xFFFFFFFFL).toInt()].size.toLong() }
                unsynced.addAndGet(-bytes)
                // A force that takes long is the drive (or its file system) being slow: said in the log, so that a
                // report of a download that crawls shows where the time went.
                val ms = (System.nanoTime() - began) / 1_000_000
                if (ms >= SLOW_FORCE_MS) log("download: forcing ${bytes shr 10} KiB of ${batch.size} chunks to disk took $ms ms")
            }
            for (fi in closing) channels.remove(fi)?.close()
        }

        /** The next server in turn that is not resting and not already asked by [PER_SERVER] workers; any when all are. */
        fun pickServer(): Int {
            val n = source.servers.coerceAtLeast(1)
            val now = System.nanoTime()
            repeat(n) {
                val s = (serverTurn.getAndIncrement() and Int.MAX_VALUE) % n
                if ((restUntil[s] ?: 0L) <= now && (inFlight[s]?.get() ?: 0) < PER_SERVER) return s
            }
            return (serverTurn.getAndIncrement() and Int.MAX_VALUE) % n
        }

        /** After a series of failures: the store reads its servers again; at most once a minute, one worker at a time. */
        fun recover(why: String) {
            synchronized(recovering) {
                val now = System.nanoTime()
                if (now - lastRecover.get() < RECOVER_GAP_NS) return
                lastRecover.set(now)
                log("download: $why: asking ${source.storeName} for its servers again")
                val ok = runCatching { source.recover() }.onFailure { log("download: the servers could not be read again: $it") }.getOrDefault(false)
                if (ok) {
                    restUntil.clear(); serverFails.clear(); inFlight.clear()
                    log("download: ${source.servers} servers now")
                }
            }
        }

        /** No memory for a chunk: it is asked for again a little later, with fewer of them held at a time. */
        fun memoryOut(t: Task, e: OutOfMemoryError) {
            val n = outOfMemory.incrementAndGet()
            if (n >= MEMORY_LIMIT) { failure.compareAndSet(null, e); return }
            log("download: no memory for a chunk of ${plan.files[t.fi].chunks[t.ci].size} bytes ($n in a row): at most ${room.shrink()} bytes at a time now: ${e.message}")
            t.at = System.nanoTime() + 1_000_000_000L
            queue += t
        }

        /** One chunk: asked for, checked, written; or put back in the line. */
        fun one(t: Task, sha: MessageDigest) {
            val f = plan.files[t.fi]
            val c = f.chunks[t.ci]
            val server = pickServer()
            val busy = inFlight.computeIfAbsent(server) { AtomicInteger() }
            busy.incrementAndGet()
            val buf: ByteArray
            try {
                buf = ByteArray(c.size)
                val n = source.fetch(f, c, server, buf)
                if (n != c.size) throw DamagedChunk("chunk of $n bytes, ${c.size} expected")
                // An empty id: the store has no digest of this piece (Epic: a slice of a shared chunk the
                // source checked whole); the file's own checksum is compared at the end.
                if (c.id.isNotEmpty() && !sha.digest(buf).contentEquals(c.id)) throw DamagedChunk("chunk does not match its checksum")
            } catch (e: Throwable) {
                busy.decrementAndGet()
                if (e is OutOfMemoryError) { memoryOut(t, e); return }
                if (e is Error) { failure.compareAndSet(null, e); return }
                // Stopped meanwhile (a cancelled download interrupts its chunks, see [hurry]): not a server's failure.
                if (stop()) return
                val why = trouble(e)
                val streak = failStreak.incrementAndGet()
                lastTrouble.set(why.reason)
                val sf = serverFails.computeIfAbsent(server) { AtomicInteger() }.incrementAndGet()
                val now = System.nanoTime()
                log("download: chunk ${t.ci} of ${f.path} from ${source.serverName(server)}: $e " +
                    "(temporary ${why.temporary}, chunk tries ${t.temporary + t.refused + t.damaged + 1}, failures in a row $streak)")
                // The server rests a while, longer each time it failed in a row.
                restUntil[server] = now + minOf(SERVER_REST_NS shl (sf - 1).coerceAtMost(5), SERVER_REST_MAX_NS)
                val waitMs: Long = when {
                    e is DamagedChunk -> {
                        t.damaged++
                        if (t.damaged >= DAMAGED_LIMIT) {
                            failure.compareAndSet(null, IllegalStateException("${f.path}: chunk ${t.ci} did not match its checksum $DAMAGED_LIMIT times: $e"))
                            return
                        }
                        1000L
                    }
                    why.temporary -> {
                        t.temporary++
                        // The first failure: another server at once; then 5 s, doubling, up to 3 min, with jitter.
                        val base = if (t.temporary == 1) 1000L else minOf(BACKOFF_FIRST_MS shl (t.temporary - 2).coerceAtMost(6), BACKOFF_MAX_MS)
                        maxOf(jitter(base), source.retryAfterMs(e).coerceAtMost(BACKOFF_MAX_MS * 2))
                    }
                    else -> {
                        t.refused++
                        if (t.refused == REFUSED_RECOVER) recover("chunk ${t.ci} of ${f.path} refused ${t.refused} times (${why.reason})")
                        if (t.refused >= REFUSED_LIMIT) {
                            failure.compareAndSet(null, IllegalStateException("${f.path}: a chunk the servers refuse (${why.reason}) also after their list was read again: $e"))
                            return
                        }
                        jitter(minOf(BACKOFF_FIRST_MS shl (t.refused - 1).coerceAtMost(4), BACKOFF_MAX_MS))
                    }
                }
                if (streak >= maxOf(8, source.servers) && streak % maxOf(8, source.servers) == 0) recover("$streak failures in a row")
                t.at = System.nanoTime() + waitMs * 1_000_000L
                queue += t
                return
            }
            busy.decrementAndGet()
            // Writing is not a server's failure: an error here (no room, storage gone) ends the run.
            val ch = try {
                channel(t.fi)
            } catch (e: OutOfMemoryError) {
                memoryOut(t, e)
                return
            } catch (e: Throwable) {
                // The file cannot even be opened: the run ends, and [run] makes the file anew where the drive lets it ([remake]).
                failure.compareAndSet(null, Unwritable(t.fi, f.path, e))
                return
            }
            try {
                val bb = ByteBuffer.wrap(buf)
                var at = c.offset
                // In pieces: the system copies what one call is given into a buffer of that length, kept for the thread.
                while (at < c.offset + c.size) {
                    bb.limit(minOf(c.size, bb.position() + WRITE_PIECE))
                    at += ch.write(bb, at)
                }
            } catch (e: OutOfMemoryError) {
                memoryOut(t, e)
                return
            } catch (e: Throwable) {
                // A drive pulled out in the middle of a write says so in its own words, not as a file that failed. An
                // input/output error of the drive for this file is treated like a file that does not open ([remake]).
                failure.compareAndSet(null, StoragePaths.missingVolume(plan.dest.path)?.let { IllegalStateException(StoragePaths.NOT_CONNECTED + it, e) }
                    ?: if (e.toString().contains("EIO")) Unwritable(t.fi, f.path, e) else IllegalStateException("${f.path} could not be written: $e", e))
                return
            }
            if (c.id.isEmpty()) crcs[key(t.fi, t.ci)] = java.util.zip.CRC32().apply { update(buf) }.value.toInt()
            writtenThisRun += key(t.fi, t.ci)
            onDisk.addAndGet(buf.size.toLong())
            unsynced.addAndGet(buf.size.toLong())
            written.incrementAndGet()
            lastSuccess.set(System.nanoTime())
            failStreak.set(0)
            outOfMemory.set(0)
            serverFails[server]?.set(0)
            synchronized(pending) {
                pending += key(t.fi, t.ci)
                if (leftInFile.getValue(t.fi).decrementAndGet() == 0) toClose += t.fi
            }
        }

        var hurried = false
        val pool = Executors.newFixedThreadPool(workers) { r -> Thread(r, "mlr-store-dl").apply { isDaemon = true } }
        val futures = (1..workers).map {
            pool.submit {
                val sha = MessageDigest.getInstance(source.hashAlgorithm)
                while (failure.get() == null && !stop() && !unreachable.get() && written.get() < count) {
                    val t = queue.poll(500, TimeUnit.MILLISECONDS)
                    if (t == null) {
                        // Nothing ready: every chunk left waits out a failure. A long silence ends the run.
                        if (System.nanoTime() - lastSuccess.get() > OUTAGE_NS && failStreak.get() > 0) unreachable.set(true)
                        continue
                    }
                    val size = plan.files[t.fi].chunks[t.ci].size.toLong()
                    // A removable drive that is behind: no more is fetched until what is written has reached it.
                    var held = false
                    while (slowDrive && unsynced.get() > aheadMax && failure.get() == null && !stop() && !unreachable.get()) {
                        held = true
                        Thread.sleep(50)
                    }
                    if (held) lastSuccess.set(System.nanoTime())  // the wait was for the drive, not for a server
                    // The run is ending (a stop, a failure): the chunk stays out of the journal and is asked for next time.
                    if (failure.get() != null || stop() || unreachable.get()) continue
                    if (!room.take(size) { failure.get() != null || stop() || unreachable.get() }) continue
                    try { one(t, sha) } finally { room.give(size) }
                }
            }
        }
        pool.shutdown()
        try {
            while (!pool.awaitTermination(if (hurried) 200L else commitMs, TimeUnit.MILLISECONDS)) {
                // A download that is being thrown away does not wait for the chunks on their way (each may take up to
                // two minutes on a stalled connection): their threads are interrupted.
                if (!hurried && hurry()) {
                    hurried = true
                    pool.shutdownNow()
                    continue
                }
                commit()
                progress(onDisk.get(), total, PHASE_DOWNLOAD)
                // While no chunk came for a while and chunks wait out failures, the player reads why, not a speed of 0.
                val quiet = System.nanoTime() - lastSuccess.get() > QUIET_NS
                val reason = lastTrouble.get()
                onStatus?.invoke(if (quiet && reason != null && failStreak.get() > 0)
                    Status(((queue.peek()?.getDelay(TimeUnit.SECONDS) ?: 0L).coerceAtLeast(0L)).toInt(), reason) else null)
            }
            for (w in futures) w.get()
        } catch (e: Throwable) {
            // The journal could not be written, or a file not be forced to disk: the workers are ended before this
            // returns, or they would go on writing into a folder a later run (or a removal) already works with.
            failure.compareAndSet(null, e)
            pool.shutdownNow()
            runCatching { pool.awaitTermination(30, TimeUnit.SECONDS) }
            throw e
        } finally {
            runCatching { commit() }.onFailure { failure.compareAndSet(null, it) }
            for (ch in channels.values) runCatching { ch.close() }
            channels.clear()
            onStatus?.invoke(null)
        }
        progress(onDisk.get(), total, PHASE_DOWNLOAD)
        failure.get()?.let { throw it }
        if (written.get() == count) return Outcome.DONE
        if (unreachable.get() && !stop()) {
            log("download: no chunk for ${OUTAGE_NS / 60_000_000_000L} minutes (${lastTrouble.get()}): waiting for the servers")
            return Outcome.UNREACHABLE
        }
        return Outcome.PAUSED
    }

    /** Data that does not match its checksum (a source may throw it for a chunk it checks itself). */
    class DamagedChunk(why: String) : java.io.IOException(why)

    /** The drive would not open file [fi] of the plan for writing (or failed a write with an input/output error): [run] tries to [remake] it. */
    private class Unwritable(val fi: Int, val path: String, cause: Throwable) : RuntimeException("$path could not be written: $cause", cause)

    /**
     * For the PC test only: asked before a file is opened for writing ("open"), removed ("delete"), moved ("rename":
     * the file or folder that moves) or made anew ("create"); what it returns is thrown or counts as a refusal, as a
     * drive with a damaged entry would give it. A real drive's damage cannot be made on a PC.
     */
    @Volatile var fault: ((String, File) -> java.io.IOException?)? = null

    /** Files and folders this run set aside under [ASIDE_DIR] because the drive would neither open nor remove them. */
    @Volatile var setAside = 0; private set

    private fun refused(op: String, f: File): Boolean = fault?.invoke(op, f) != null
    private fun delete(f: File): Boolean = !refused("delete", f) && f.delete()
    private fun move(from: File, to: File): Boolean = !refused("rename", from) && from.renameTo(to)
    private fun makeEmpty(f: File): Throwable? = fault?.invoke("create", f)
        ?: runCatching { f.parentFile?.mkdirs(); RandomAccessFile(f, "rw").use { } }.exceptionOrNull()

    private fun asideRoot(plan: Plan) = File(plan.dest, ASIDE_DIR)
    private fun asidePending(plan: Plan) = File(plan.journalDir, "aside_pending.txt")

    /**
     * Makes a file the drive refuses writable again; true when it is there anew, empty, to be downloaded from its start.
     * Called between runs of [downloadMissing]: no worker is at work and no file of the plan is open.
     *
     * User's logs, 2026-12-13 (Disco Elysium from Epic onto an NTFS SSD, 113 chunks of 9949 left): "open failed: EIO
     * (I/O error)" for one .bundle file at every "continue", and with 0.3.51, which removed such a file and made it
     * anew, still the error: the drive let the file be neither removed nor made. An input/output error at open is the
     * drive's file system refusing one entry (a record left damaged by a drive pulled out or a write cut off), not the
     * network and not the store; only a check of the drive on a computer mends the entry itself. The download does not
     * have to wait for that (user, 2026-12-13: download such a file again instead of stopping), so it goes round the
     * entry, each step tried only when the one before it was refused:
     *  1. the file is removed and made anew;
     *  2. the file is moved aside (into [ASIDE_DIR] at the top of the download's folder) and made anew;
     *  3. its folder is set aside: the folder's other files move into a new folder, the old folder (now holding only
     *     the refused entry) moves to [ASIDE_DIR], the new one takes its name, and the file is made there. Every other
     *     file keeps its path, so the journal stays true for them.
     * What each step met goes to the log. When none works the folder is put back as it was and the error stands.
     */
    private fun remake(plan: Plan, f: Item, e: Throwable): Boolean {
        val file = File(plan.dest, f.path)
        val dir = file.parentFile
        fun ask(what: () -> Any?): String = runCatching { what().toString() }.getOrElse { it.toString() }
        log("download: ${f.path} cannot be written: $e; exists ${ask { file.exists() }}, a file ${ask { file.isFile }}, " +
            "a folder ${ask { file.isDirectory }}, ${ask { file.length() }} bytes of ${f.size}, readable ${ask { file.canRead() }}, " +
            "writable ${ask { file.canWrite() }}; its folder: listed ${ask { dir?.list()?.size }}, names it ${ask { dir?.list()?.contains(file.name) }}, " +
            "writable ${ask { dir?.canWrite() }}; free on the drive ${ask { plan.dest.usableSpace }}")

        // 1. Removed and made anew.
        val deleted = delete(file)
        if (!file.exists() || deleted) {
            val made = makeEmpty(file)
            if (made == null) { log("download: ${f.path}: removed and made anew: it is downloaded again"); return true }
            log("download: ${f.path}: removed $deleted, but not made anew ($made)")
        } else {
            log("download: ${f.path}: the drive does not let it be removed")
        }

        // 2. Moved aside and made anew.
        val root = asideRoot(plan)
        val stamp = System.currentTimeMillis().toString(36)
        if (file.exists() && (root.isDirectory || root.mkdirs())) {
            val aside = File(root, "$stamp-${file.name}")
            if (move(file, aside)) {
                val made = makeEmpty(file)
                if (made == null) {
                    setAside++
                    log("download: ${f.path}: moved aside to $aside and made anew: it is downloaded again")
                    return true
                }
                log("download: ${f.path}: moved aside to $aside, but not made anew ($made)")
            } else {
                log("download: ${f.path}: the drive does not let it be moved either")
            }
        }

        // 3. Its folder set aside.
        if (dir == null || dir.absolutePath == plan.dest.absolutePath || !dir.absolutePath.startsWith(plan.dest.absolutePath + File.separator)) {
            log("download: ${f.path}: it lies at the top of the download's folder, which cannot be set aside")
            return false
        }
        val names = dir.list()
        if (names == null) { log("download: ${f.path}: its folder cannot be listed"); return false }
        val fresh = File(dir.parentFile, dir.name + NEW_SUFFIX)
        if (fresh.exists() && fresh.list()?.isNotEmpty() != false) { log("download: ${f.path}: $fresh is in the way"); return false }
        if (!fresh.isDirectory && !fresh.mkdirs()) { log("download: ${f.path}: $fresh could not be made"); return false }
        // Kept until the folder has its name again: a run that is cut off in between puts the files back ([restoreAside]).
        runCatching { plan.journalDir.mkdirs(); asidePending(plan).writeText(dir.absolutePath + "\n" + fresh.absolutePath + "\n") }
        val moved = ArrayList<String>()
        fun back(why: String): Boolean {
            log("download: ${f.path}: $why: its folder is put back as it was")
            for (n in moved.asReversed()) if (!move(File(fresh, n), File(dir, n))) log("download: $n could not be put back into $dir")
            if (fresh.list()?.isEmpty() == true) fresh.delete()
            asidePending(plan).delete()
            return false
        }
        for (n in names) {
            if (n.equals(file.name, ignoreCase = true)) continue
            if (!move(File(dir, n), File(fresh, n))) return back("$n could not be moved out of its folder")
            moved += n
        }
        val aside = File(root, "$stamp-${dir.name}")
        val away = (root.isDirectory || root.mkdirs()) && move(dir, aside) || move(dir, File(dir.parentFile, "${dir.name}$DAMAGED_SUFFIX$stamp"))
        if (!away) return back("the folder itself could not be moved aside")
        if (!move(fresh, dir)) {
            // The name is free and the new folder does not take it: the old folder comes back under it.
            if (!move(aside, dir)) move(File(dir.parentFile, "${dir.name}$DAMAGED_SUFFIX$stamp"), dir)
            return back("the new folder could not take the folder's name")
        }
        asidePending(plan).delete()
        val made = makeEmpty(file)
        if (made != null) { log("download: ${f.path}: its folder was set aside, but the file is not made in the new one ($made)"); return false }
        setAside++
        log("download: ${f.path}: its folder was set aside with the entry the drive refuses (${moved.size} other entries kept their paths) and the file made anew: it is downloaded again")
        return true
    }

    /**
     * A run that was cut off while a folder was being set aside ([remake], step 3) left that folder's files in the new
     * folder beside it: they go back, so that the journal is true again.
     */
    private fun restoreAside(plan: Plan) {
        val pending = asidePending(plan)
        if (!pending.isFile) return
        val lines = runCatching { pending.readLines() }.getOrDefault(emptyList())
        val dir = lines.getOrNull(0)?.takeIf { it.isNotEmpty() }?.let { File(it) }
        val fresh = lines.getOrNull(1)?.takeIf { it.isNotEmpty() }?.let { File(it) }
        if (dir != null && fresh != null && fresh.isDirectory) {
            // The old folder went aside and the new one did not get its name yet: it takes it now.
            if (!dir.exists() && fresh.renameTo(dir)) {
                log("download: a folder left half set aside took its name: $dir")
            } else {
                var n = 0
                for (name in fresh.list().orEmpty()) if (!File(dir, name).exists() && File(fresh, name).renameTo(File(dir, name))) n++
                if (fresh.list()?.isEmpty() == true) fresh.delete()
                log("download: a folder left half set aside: $n entries put back into $dir")
            }
        }
        pending.delete()
    }

    /**
     * What the check of the files found. [bad]: files that do not match. [driveChunks] in [driveFiles] files: chunks
     * that are not what was written (their own digest, or the CRC-32 the journal kept), of which [driveNow] were
     * written in this very run, out of [writtenNow] such chunks looked at. [storeFiles]: files whose every chunk reads
     * back as written and whose whole checksum still differs from the store's.
     */
    class Verdict(val bad: Int, val driveChunks: Int, val driveFiles: Int, val driveNow: Int, val writtenNow: Int, val storeFiles: Int)

    /**
     * For the log, about a chunk the drive does not give back as written: whether a second read gives the same bytes
     * (a drive that keeps wrong data) or others (a drive, cable or port that reads unreliably), and how much of it is
     * zeros (data that never arrived looks like that; another file's data or damaged data does not).
     */
    private fun describeChunk(file: File, c: Chunk, first: Int?, written: Int?): String = runCatching {
        val bytes = ByteArray(c.size)
        RandomAccessFile(file, "r").use { it.seek(c.offset); it.readFully(bytes) }
        val again = java.util.zip.CRC32().apply { update(bytes) }.value.toInt()
        val second = when {
            written != null && again == written -> "a second read gives what was written (the first read was wrong)"
            c.id.isNotEmpty() && MessageDigest.getInstance(source.hashAlgorithm).digest(bytes).contentEquals(c.id) ->
                "a second read gives the right data (the first read was wrong)"
            first == null -> "a second read is wrong too"
            again == first -> "a second read gives the same wrong bytes"
            else -> "a second read gives other wrong bytes"
        }
        var zeroBlocks = 0
        var blocks = 0
        var at = 0
        while (at < bytes.size) {
            val end = minOf(at + 4096, bytes.size)
            var zero = true
            for (i in at until end) if (bytes[i] != 0.toByte()) { zero = false; break }
            if (zero) zeroBlocks++
            blocks++
            at = end
        }
        "$second; $zeroBlocks of its $blocks blocks of 4 KiB are all zeros"
    }.getOrElse { "a second read failed: $it" }

    /**
     * Checks every file not yet checked against its checksum, and names the chunks to fetch again: those that are not
     * what was written (the drive's doing: each chunk was checked before it was written), or the whole file when every
     * chunk is as written and the file still differs. Returns what it found, null when stopped.
     */
    private fun verifyFiles(plan: Plan, journal: Journal, jf: File, total: Long, progress: (Long, Long, Int) -> Unit, stop: () -> Boolean): Verdict? {
        // A stop during the download leaves chunks missing: then there is nothing to verify yet.
        if (remaining(plan, journal) > 0) return null
        var checked = plan.files.withIndex().filter { it.index in journal.verified }.sumOf { it.value.size }
        var bad = 0
        var driveChunks = 0
        var driveFiles = 0
        var driveNow = 0
        var writtenNow = 0
        var storeFiles = 0
        var described = 0
        val buf = ByteArray(1 shl 20)
        val sha = MessageDigest.getInstance(source.hashAlgorithm)
        val chunkSha = MessageDigest.getInstance(source.hashAlgorithm)
        val crc = java.util.zip.CRC32()
        plan.files.forEachIndexed { fi, f ->
            if (fi in journal.verified) return@forEachIndexed
            if (stop()) return null
            val file = File(plan.dest, f.path)
            val there = file.isFile && file.length() == f.size
            var ok = there
            val wrong = ArrayList<Int>()        // not what was written
            val firstRead = HashMap<Int, Int>() // of those without a digest of their own: the CRC-32 that was read
            val unknown = ArrayList<Int>()      // no digest of their own and no record of what was written
            if (ok) {
                // One pass gives the checksum of the file and a check of each chunk, so a mismatch names the chunks to
                // fetch again: a chunk with a digest of its own (Steam, GOG) against that, one without (Epic) against
                // the CRC-32 of what was written.
                sha.reset()
                file.inputStream().use { input ->
                    for ((ci, c) in f.chunks.withIndex()) {
                        val own = c.id.isNotEmpty()
                        if (own) chunkSha.reset() else crc.reset()
                        var left = c.size
                        while (left > 0) {
                            val n = input.read(buf, 0, minOf(buf.size, left))
                            if (n <= 0) break
                            sha.update(buf, 0, n)
                            if (own) chunkSha.update(buf, 0, n) else crc.update(buf, 0, n)
                            left -= n
                        }
                        val k = key(fi, ci)
                        val was = journal.written[k]
                        val differs = when {
                            left != 0 -> true
                            own -> !chunkSha.digest().contentEquals(c.id)
                            was == null -> { unknown += ci; false }
                            else -> (was != crc.value.toInt()).also { if (it) firstRead[ci] = crc.value.toInt() }
                        }
                        if (k in writtenThisRun && (own || was != null)) writtenNow++
                        if (differs) {
                            wrong += ci
                            if (k in writtenThisRun) driveNow++
                        }
                    }
                }
                val whole = sha.digest()
                // An empty file, and a file the store lists without a hash, have nothing more to compare than the chunks.
                ok = wrong.isEmpty() && (f.hash.isEmpty() || f.hash.all { it == 0.toByte() } || whole.contentEquals(f.hash))
            }
            if (ok) {
                java.io.FileOutputStream(jf, true).use { it.write("v\t$fi\n".toByteArray()) }
                journal.verified += fi
            } else {
                bad++
                val redo: List<Int>
                val why: String
                when {
                    !there -> { redo = f.chunks.indices.toList(); why = "it is not there at its length" }
                    wrong.isNotEmpty() -> {
                        // What reads back as written is right (it was checked before it was written): only the rest.
                        redo = (wrong + unknown).sorted()
                        driveChunks += wrong.size
                        driveFiles++
                        why = "${wrong.size} are not what was written to the drive"
                    }
                    unknown.isNotEmpty() -> { redo = unknown; why = "the others read back as written" }
                    else -> {
                        redo = f.chunks.indices.toList()
                        storeFiles++
                        why = "every chunk reads back as written, the whole file differs from the store's checksum"
                    }
                }
                log("download: ${f.path} does not match (${redo.size} of ${f.chunks.size} chunks to fetch again: $why)")
                for (ci in wrong) {
                    if (described >= DESCRIBED_CHUNKS) break
                    described++
                    val c = f.chunks[ci]
                    log("download: ${f.path}: chunk $ci (${c.size} bytes at ${c.offset}) is not what was written: " +
                        describeChunk(file, c, firstRead[ci], journal.written[key(fi, ci)]))
                }
                java.io.FileOutputStream(jf, true).use { out ->
                    out.write(redo.joinToString("") { "x\t$fi\t$it\n" }.toByteArray())
                    out.fd.sync()
                }
                for (ci in redo) { journal.chunks -= key(fi, ci); journal.written.remove(key(fi, ci)) }
            }
            checked += f.size
            progress(checked, total, PHASE_VERIFY)
        }
        if (bad > 0) {
            log("download: the check found $bad files that do not match: $driveChunks chunks in $driveFiles files are not what was " +
                "written to the drive ($driveNow of the $writtenNow chunks written in this run), $storeFiles files read back as " +
                "written and differ from the store's checksum")
        }
        return Verdict(bad, driveChunks, driveFiles, driveNow, writtenNow, storeFiles)
    }

    companion object {
        const val MAGIC = "machlator-store-download 1"
        /** The look before a download ([look]): how long a failed request waits, and how far it goes. */
        private const val RETRY_LOOK_MS = 400L
        private const val MAX_BUNDLES = 4
        private const val MAX_SCRIPT = 64L shl 10
        private const val MIN_PROGRAM = 16L shl 10
        private val LIBRARY = listOf(".dylib", ".so", ".dll", ".bundle")
        const val PHASE_DOWNLOAD = 0
        const val PHASE_VERIFY = 1
        /** Looking at files that were in the folder before this run: its progress counts those files only. */
        const val PHASE_ADOPT = 2
        const val MARGIN = 256L shl 20
        const val COMMIT_MS = 2000L
        /** On a removable drive: how often what was written is forced to it, and how much may wait for that. */
        const val COMMIT_SLOW_MS = 250L
        const val UNSYNCED_MAX = 64L shl 20
        /** A force to disk that took this long is written to the log. */
        const val SLOW_FORCE_MS = 3000L
        /** Files of one run that may be made anew because the drive would not open them ([remake]). */
        const val REMADE_LIMIT = 8
        /**
         * Starts the message of a download that ends because the drive gives back other data than was written to it
         * in the same run (put in words by [StoreJob]): fetching again cannot mend that.
         */
        const val DRIVE_UNRELIABLE = "the drive does not hold what was written to it: "
        /** This many chunks written in a run and read back different, when they are a quarter of those written: no second download. */
        const val DRIVE_FAIL_MIN = 16
        /** Chunks that read back different whose look is written to the log, per check. */
        const val DESCRIBED_CHUNKS = 8
        /** At the top of a download's folder: what the drive would neither open nor remove, moved out of the game's way. */
        const val ASIDE_DIR = ".machlator-damaged"
        /** Beside a folder that is being set aside: the new folder its other files move into, until it takes the name. */
        const val NEW_SUFFIX = ".machlator-new"
        /** A folder set aside where it stands, when it could not be moved to [ASIDE_DIR]: its name, this and a stamp. */
        const val DAMAGED_SUFFIX = ".machlator-damaged-"
        /** Workers asking one server at the same time: 8 workers over Steam's ~20 servers rarely meet this. */
        const val PER_SERVER = 2
        const val BACKOFF_FIRST_MS = 5_000L
        const val BACKOFF_MAX_MS = 180_000L
        const val SERVER_REST_NS = 10_000_000_000L
        const val SERVER_REST_MAX_NS = 300_000_000_000L
        const val RECOVER_GAP_NS = 60_000_000_000L
        /** No chunk at all for this long: the run ends as UNREACHABLE (kept, continued later). */
        const val OUTAGE_NS = 30L * 60 * 1_000_000_000L
        const val OUTAGE_MS = OUTAGE_NS / 1_000_000L
        /** No chunk for this long while chunks fail: the player is told why. */
        const val QUIET_NS = 8_000_000_000L
        const val REFUSED_RECOVER = 3
        const val REFUSED_LIMIT = 8
        const val DAMAGED_LIMIT = 6
        /** This many times in a row without memory for a chunk, one at a time by then: the run ends. */
        const val MEMORY_LIMIT = 40
        const val WRITE_PIECE = 256 * 1024

        fun key(file: Int, chunk: Int): Long = (file.toLong() shl 32) or (chunk.toLong() and 0xFFFFFFFFL)

        private fun jitter(ms: Long): Long = (ms * (0.75 + Math.random() * 0.5)).toLong()

        /** What kind of failure an exception of a fetch is: [temporary] ones pass by waiting; [reason] is short. */
        class Trouble(val temporary: Boolean, val status: Int, val reason: String)

        private val STATUS = Regex("(?:does not indicate success:?|HTTP)\\s*(\\d{3})")

        fun trouble(e: Throwable): Trouble {
            val chain = generateSequence(e) { it.cause }.take(10).toList()
            var status = 0
            for (x in chain) STATUS.find(x.message ?: "")?.let { status = it.groupValues[1].toInt() }
            if (status != 0) {
                val temporary = status == 408 || status == 429 || status >= 500
                return Trouble(temporary, status, "HTTP $status")
            }
            val net = chain.firstOrNull { it is java.io.IOException || it is java.util.concurrent.TimeoutException }
            if (net != null) {
                val reason = when (net) {
                    is java.net.SocketTimeoutException, is java.util.concurrent.TimeoutException -> "timeout"
                    is java.net.UnknownHostException -> "no name lookup"
                    is java.net.ConnectException -> "no connection"
                    else -> net.javaClass.simpleName
                }
                return Trouble(true, 0, reason)
            }
            return Trouble(false, 0, e.javaClass.simpleName)
        }

        /**
         * Checks a store's file list and makes the plan of it: every chunk in its place, no two names that differ only
         * in case, the links resolved. [files] hold paths already passed through [cleanPath]; [linkItems] are the
         * store's symbolic links. Throws with the reason when the list cannot be installed.
         */
        fun layOut(name: String, dest: File, journalDir: File, files: Collection<Item>, folders: Collection<String>,
                   linkItems: List<ImageFs.Item>, leftOut: List<String>, content: String): Plan {
            if (files.isEmpty()) throw IllegalStateException("no files to download for $name: ${leftOut.joinToString("; ")}")
            // The phone's shared storage does not tell upper from lower case: two such names would be one file.
            val seen = HashMap<String, String>()
            for (f in files) seen.put(f.path.lowercase(), f.path)?.let { throw IllegalStateException("two files differ only in case: $it and ${f.path}") }
            for (f in files) {
                var end = 0L
                for (c in f.chunks) {
                    if (c.offset != end) throw IllegalStateException("${f.path}: chunks do not cover the file (at $end)")
                    end += c.size
                }
                if (end != f.size) throw IllegalStateException("${f.path}: chunks hold $end bytes of ${f.size}")
            }
            val tree = folders.map { ImageFs.Item(it, true, false, 0, false, 0, Unit) } +
                files.map { ImageFs.Item(it.path, false, false, it.size, false, 0, Unit) } + linkItems
            val resolved = BundleLinks.resolve(tree)
            return Plan(name, dest, journalDir, files.toList(), folders.toList(), resolved.links, resolved.skipped, resolved.bytes, leftOut, content)
        }

        /**
         * Whether the folder of a download holds a game that is in the library ([installedAppDirs]: the .app folders
         * of the library's games). Such a folder is never deleted with a download's record.
         */
        fun holdsInstalled(dest: String, installedAppDirs: Collection<String>): Boolean {
            val folder = File(dest).absolutePath.trimEnd('/', '\\')
            return installedAppDirs.any { app ->
                val a = File(app).absolutePath
                a == folder || a.startsWith(folder + File.separator) || a.startsWith("$folder/")
            }
        }

        /** A store's file name as a path inside the destination, or null when it would leave it. */
        fun cleanPath(name: String): String? {
            val parts = name.replace('\\', '/').split('/').filter { it.isNotEmpty() && it != "." }
            if (parts.isEmpty() || parts.any { it == ".." || it.contains('\u0000') }) return null
            if (name.startsWith("/") || name.startsWith("\\") || (name.length > 1 && name[1] == ':')) return null
            return parts.joinToString("/")
        }
    }
}
