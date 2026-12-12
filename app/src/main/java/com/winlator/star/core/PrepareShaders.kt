package com.winlator.star.core

import android.content.Context
import android.util.Log
import com.winlator.star.XServerDisplayActivity
import com.winlator.star.container.Shortcut
import com.winlator.star.xenvironment.ImageFs
import com.winlator.star.xenvironment.ImageFsInstaller
import java.io.File
import java.io.RandomAccessFile
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch

/**
 * The game page's Prepare shaders. While a game plays with its shader cache on, Valve's Fossilize layer records its
 * pipelines into the game's cache folder (prepare/record*.foz) and the launch saves its driver env
 * (prepare/launch-env.txt, XServerDisplayActivity.writeGameCachePrepareEnv). fossilize-replay then compiles those
 * pipelines again with the same driver setup, so the game's shader cache is warm before it starts. Same idea as
 * DroidDeck's Prepare shaders (building on @Oldair13's work in Droid-Deck/DroidDeck#3043).
 *
 * A different driver pick than the recorded launch ("Driver changed") needs that driver's env, which only a launch
 * builds exactly; the tile says so instead of compiling for the wrong driver.
 */
object PrepareShaders {
    private const val TAG = "PrepareShaders"

    sealed class State {
        /** Nothing recorded yet: the game has to be played once with its shader cache on. */
        object NotRecorded : State()
        /** Shader cache or Fossilize not available for this game. */
        object Unavailable : State()
        /** Recorded with the current driver; [pipelines] = files recorded, [preparedAt] = last finished run or 0. */
        data class Recorded(val files: Int, val preparedAt: Long, val preparedSeconds: Long) : State()
        /** The game's driver pick changed since the recorded launch. */
        object DriverChanged : State()
    }

    /** A running Prepare: done / total pipelines (total 0 = not known yet). */
    data class Progress(val done: Int, val total: Int, val startedAt: Long)

    private val running = AtomicReference<Pair<String, ProcessHolder>?>(null)

    fun dirOf(s: Shortcut): File =
        File(s.container.rootDir, ".cache/bl-shader-cache/" + XServerDisplayActivity.gameCacheKey(s) + "/prepare")

    private fun recordings(dir: File): List<File> =
        dir.listFiles { f -> f.isFile && f.name.startsWith("record") && f.name.endsWith(".foz") }?.sortedBy { it.name } ?: emptyList()

    fun state(context: Context, s: Shortcut): State {
        if (s.getExtra("shaderCache") == "0") return State.Unavailable
        val imageFs = ImageFs.find(context)
        if (!ImageFsInstaller.fossilizeReady(imageFs)) return State.Unavailable
        val dir = dirOf(s)
        val recs = recordings(dir)
        val env = File(dir, "launch-env.txt")
        if (recs.isEmpty() || !env.isFile) return State.NotRecorded
        val recordedDriver = env.readLines().firstOrNull { it.startsWith("#driver=") }?.removePrefix("#driver=")
        if (recordedDriver != XServerDisplayActivity.gameCacheDriverIdentity(s, s.container)) return State.DriverChanged
        val done = File(dir, "prepared.txt").takeIf { it.isFile }?.readLines().orEmpty()
            .takeIf { l -> l.firstOrNull { it.startsWith("#driver=") }?.removePrefix("#driver=") == recordedDriver }.orEmpty()
        val at = done.firstOrNull { it.startsWith("at=") }?.removePrefix("at=")?.toLongOrNull() ?: 0L
        val secs = done.firstOrNull { it.startsWith("seconds=") }?.removePrefix("seconds=")?.toLongOrNull() ?: 0L
        val newest = recs.maxOf { it.lastModified() }
        return State.Recorded(recs.size, if (at >= newest) at else 0L, secs)
    }

    private fun flagOf(s: Shortcut) = File(dirOf(s), "next-start")

    /** After a driver change: compile at the game's next start, where the launch has that driver's exact setup. */
    fun markForNextStart(s: Shortcut, on: Boolean) {
        val f = flagOf(s)
        if (on) runCatching { f.parentFile?.mkdirs(); f.writeText("1") } else f.delete()
    }

    fun markedForNextStart(s: Shortcut): Boolean = flagOf(s).isFile

    fun isRunning(s: Shortcut): Boolean = running.get()?.first == s.file.path

    fun cancel() { running.getAndSet(null)?.second?.process?.destroy() }

    /** What the game page shows while a Prepare runs (path of the game's .desktop file -> progress), or after it ended. */
    data class Job(val progress: Progress, val error: String? = null, val finished: Boolean = false)

    private val _jobs = MutableStateFlow<Map<String, Job>>(emptyMap())
    val jobs: StateFlow<Map<String, Job>> = _jobs
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

    /** Starts a Prepare in the background (it goes on when the page is left); progress arrives in [jobs]. */
    fun start(context: Context, s: Shortcut) {
        val key = s.file.path
        if (running.get() != null) return
        val app = context.applicationContext
        _jobs.value = _jobs.value + (key to Job(Progress(0, 0, System.currentTimeMillis())))
        scope.launch {
            val err = try { run(app, s) { p -> _jobs.value = _jobs.value + (key to Job(p)) } } catch (e: Exception) { e.message ?: "Failed." }
            val last = _jobs.value[key]?.progress ?: Progress(0, 0, System.currentTimeMillis())
            _jobs.value = _jobs.value + (key to Job(last, err, finished = true))
        }
    }

    /** Graphics, compute and ray tracing pipeline counts (unique hashes) over the recordings: the .foz stream format
     *  (16-byte magic, then per entry a 40-char hex name whose chars 8..24 are the tag, a 16-byte header starting with
     *  the payload size, the payload). */
    fun countPipelines(files: List<File>): IntArray {
        val seen = Array(3) { HashSet<String>() }
        for (f in files) runCatching {
            RandomAccessFile(f, "r").use { raf ->
                val len = raf.length()
                var off = 16L
                val name = ByteArray(40)
                val hdr = ByteArray(16)
                while (off + 56 <= len) {
                    raf.seek(off); raf.readFully(name); raf.readFully(hdr)
                    val size = (hdr[0].toLong() and 0xff) or ((hdr[1].toLong() and 0xff) shl 8) or
                            ((hdr[2].toLong() and 0xff) shl 16) or ((hdr[3].toLong() and 0xff) shl 24)
                    if (off + 56 + size > len) break
                    val tag = String(name, 8, 16).toLongOrNull(16)?.toInt() ?: -1
                    val idx = when (tag) { 6 -> 0; 7 -> 1; 9 -> 2; else -> -1 }
                    if (idx >= 0) seen[idx].add(String(name, 24, 16))
                    off += 56 + size
                }
            }
        }
        return IntArray(3) { seen[it].size }
    }

    /**
     * Compiles the recorded pipelines with the recorded launch's driver env, in chunks (fossilize-replay's pipeline
     * ranges) so the tile can show progress. Blocks; returns null when it finished, else why not.
     */
    fun run(context: Context, s: Shortcut, onProgress: (Progress) -> Unit): String? {
        val imageFs = ImageFs.find(context)
        val dir = dirOf(s)
        val recs = recordings(dir)
        val envFile = File(dir, "launch-env.txt")
        if (recs.isEmpty() || !envFile.isFile) return "Play the game once first."
        val replay = File(imageFs.binDir, "fossilize-replay")
        if (!replay.canExecute()) return "Prepare shaders is not installed."
        val env = LinkedHashMap<String, String>()
        envFile.readLines().filter { it.isNotBlank() && !it.startsWith("#") }.forEach { line ->
            val eq = line.indexOf('=')
            if (eq > 0) env[line.substring(0, eq)] = line.substring(eq + 1)
        }
        // Wayland: winewayland turns BANNER_WAYLAND_VK_ICD into VK_ICD_FILENAMES inside the game; do the same here.
        env["BANNER_WAYLAND_VK_ICD"]?.takeIf { it.isNotEmpty() }?.let { env["VK_ICD_FILENAMES"] = it }
        // The same shader cache folder, through this game's container (the launch path goes through the home link).
        env["MESA_SHADER_CACHE_DIR"] = dir.parentFile!!.absolutePath
        // The guest library path as the launch set it (saved with the env): without it the replay would load Android's
        // own Vulkan loader and compile for the system driver. Older saves have none: the imagefs libraries then.
        env["LD_LIBRARY_PATH"] = env["LD_LIBRARY_PATH"]?.takeIf { it.isNotEmpty() }
            ?: (imageFs.libDir.absolutePath + ":/system/lib64")
        env.putIfAbsent("HOME", File(imageFs.rootDir, "home/xuser").absolutePath)
        env.putIfAbsent("TMPDIR", context.cacheDir.absolutePath)
        env.remove(ImageFsInstaller.FOSSILIZE_ENABLE_ENV)
        env.remove("FOSSILIZE_DUMP_PATH")
        env.remove("VK_INSTANCE_LAYERS")
        val counts = countPipelines(recs)
        val total = counts.sum()
        if (total == 0) return "Nothing recorded to prepare yet."
        val chunks = (total / 200).coerceIn(1, 25)
        val threads = Runtime.getRuntime().availableProcessors().coerceIn(1, 6)
        val started = System.currentTimeMillis()
        Log.i(TAG, "prepare " + s.name + ": " + recs.size + " recordings, " + counts.joinToString("/") + " pipelines, " +
                chunks + " chunks, " + threads + " threads, ICD " + env["VK_ICD_FILENAMES"])
        onProgress(Progress(0, total, started))
        val token = Any()
        if (!running.compareAndSet(null, s.file.path to ProcessHolder.idle(token))) return "Another game is preparing."
        try {
            var done = 0
            for (c in 0 until chunks) {
                fun range(n: Int) = listOf((n.toLong() * c / chunks).toString(), (n.toLong() * (c + 1) / chunks).toString())
                val cmd = mutableListOf(replay.absolutePath, "--num-threads", threads.toString()) +
                        listOf("--graphics-pipeline-range") + range(counts[0]) +
                        listOf("--compute-pipeline-range") + range(counts[1]) +
                        listOf("--raytracing-pipeline-range") + range(counts[2]) + recs.map { it.absolutePath }
                val pb = ProcessBuilder(cmd).redirectErrorStream(true).directory(dir)
                pb.environment().clear()
                pb.environment().putAll(env)
                val proc = try { pb.start() } catch (e: Exception) { return "Could not start: " + e.message }
                val cur = running.get()
                if (cur == null || cur.second.token !== token) { proc.destroy(); return "Cancelled." }
                running.set(s.file.path to ProcessHolder(token, proc))
                val tail = ArrayDeque<String>()
                proc.inputStream.bufferedReader().forEachLine { line -> tail.addLast(line); if (tail.size > 12) tail.removeFirst() }
                val rc = proc.waitFor()
                if (running.get()?.second?.token !== token) return "Cancelled."
                if (rc != 0) {
                    Log.w(TAG, "fossilize-replay chunk " + (c + 1) + "/" + chunks + " exited " + rc + ": " + tail.joinToString(" | "))
                    return "Stopped (code $rc)."
                }
                done = (0 until 3).sumOf { (counts[it].toLong() * (c + 1) / chunks).toInt() }
                onProgress(Progress(done, total, started))
            }
            val secs = (System.currentTimeMillis() - started) / 1000
            val driver = envFile.readLines().firstOrNull { it.startsWith("#driver=") } ?: "#driver="
            File(dir, "prepared.txt").writeText("at=" + System.currentTimeMillis() + "\nseconds=" + secs + "\npipelines=" + total + "\n" + driver + "\n")
            Log.i(TAG, "prepared " + s.name + ": " + total + " pipelines in " + secs + " s")
            return null
        } finally {
            running.getAndUpdate { if (it?.second?.token === token) null else it }
        }
    }

    /** The running Prepare's current fossilize-replay (null between chunks), tied to its run by [token]. */
    class ProcessHolder(val token: Any, val process: Process?) {
        companion object { fun idle(token: Any) = ProcessHolder(token, null) }
    }
}
