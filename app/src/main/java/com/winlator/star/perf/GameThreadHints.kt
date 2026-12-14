package com.winlator.star.perf

import android.content.Context
import android.os.Build
import android.os.PerformanceHintManager
import android.os.PowerManager
import android.os.Process
import android.system.Os
import android.system.OsConstants
import android.util.Log
import com.winlator.star.deviceinfo.SocNames
import java.io.File
import kotlin.math.abs

/**
 * Game thread hints: every second, find the game's busiest threads (at most two) and put them in an
 * Android performance hint session (ADPF), reporting them as behind their frame target. The system's
 * power manager then raises their CPU clocks instead of lowering them, which some phones (Samsung) do
 * for apps that never ask. Off again while the game holds the panel's rate (or a fraction of it) for
 * 10 s, in power saving, or at critical temperature. Snapdragon 8 Elite (as in DroidDeck) and
 * 8 Elite Extreme Gen 6 (SM8975, Red Magic 12 Pro: its clocks stay low on light loads without them).
 *
 * Ported from DroidDeck (GPL-3.0), session/GameThreadHints.kt: kmnkv1 (Droid-Deck/DroidDeck#682),
 * Tapuuk (#2608), xlulx (#2914). Bannerlator differences: the frame rate comes from the session
 * frame counter, and Windows Steam processes are skipped as well.
 */
object GameThreadHints {
    private const val TAG = "GameThreadHints"
    private const val TARGET_NS = 10_000_000L
    private const val REPORT_MS = 50L
    private const val SCAN_EVERY = 20
    private const val ENTER = 0.6
    // SM8975 (Red Magic 12 Pro): its game threads stay near 25-35 % of a core on light, latency-bound
    // loads while the phone lowers their clocks, so they join from 25 %.
    private const val ENTER_SM8975 = 0.25
    private const val LEAVE = 0.15
    private const val MAX_THREADS = 2
    private const val TOP_PROCESSES = 3
    private const val PACE_WINDOW_S = 3
    private const val PACE_LEAVE_S = 10
    private const val PACE_TOLERANCE = 0.08

    // /proc/<pid>/comm is cut to 15 characters ("steamwebhelper.exe" -> "steamwebhelper.").
    private val NOT_GAMES = setOf("steam", "steamwebhelper", "steam.exe", "steamwebhelper.", "steamservice.ex")
    private val SOCS = setOf("CQ8725S", "SM8750", "SM8750P", "SM8975")

    /** Game frame rate now (0 when unknown) and the panel's refresh rate in Hz (0 when unknown). */
    interface Pace {
        fun fps(): Float
        fun refreshHz(): Int
    }

    private var worker: Thread? = null

    @JvmStatic
    @Synchronized
    fun start(context: Context, pace: Pace): String {
        stop()
        if (!PerformanceSettings.gameThreadHints.value) return "game thread hints: off"
        if (Build.VERSION.SDK_INT < 31 || !supported(SocNames.model())) return "game thread hints: Snapdragon 8 Elite / 8 Elite Extreme Gen 6 only"
        val hm = context.getSystemService(PerformanceHintManager::class.java)
            ?: return "game thread hints: no PerformanceHintManager"
        val pm = context.getSystemService(PowerManager::class.java)
        worker = Thread({ run(hm, pm, pace) }, "game-thread-hints").apply { isDaemon = true; start() }
        return "game thread hints: watching"
    }

    @JvmStatic
    @Synchronized
    fun stop() {
        worker?.interrupt()
        worker = null
    }

    private fun run(hm: PerformanceHintManager, pm: PowerManager?, pace: Pace) {
        val enter = enterShare(SocNames.model())
        val scanner = Scanner()
        var session: PerformanceHintManager.Session? = null
        var boosted = emptySet<Int>()
        val rates = ArrayDeque<Double>()
        var pacedFor = 0
        var tick = 0
        try {
            while (!Thread.currentThread().isInterrupted) {
                if (tick++ % SCAN_EVERY == 0) {
                    val busy = scanner.sample()
                    rates.addLast(pace.fps().toDouble())
                    if (rates.size > PACE_WINDOW_S) rates.removeFirst()
                    val fps = rates.average()
                    val paced = rates.size >= PACE_WINDOW_S && holdsPace(fps, pace.refreshHz().toDouble())
                    pacedFor = if (paced) pacedFor + 1 else 0
                    val spare = pm != null && (pm.isPowerSaveMode || pm.currentThermalStatus >= PowerManager.THERMAL_STATUS_CRITICAL)
                    val next = when {
                        spare || pacedFor >= PACE_LEAVE_S -> emptySet()
                        paced -> pick(boosted, busy.filterKeys { it in boosted }, enter)
                        else -> pick(boosted, busy, enter)
                    }
                    if (next != boosted) {
                        session = update(hm, session, next)
                        boosted = if (session == null) emptySet() else next
                        Log.i(TAG, (if (session == null && next.isNotEmpty()) "no session for " else "boosting ") +
                            next.joinToString { "${readName("/proc/$it/comm")}/$it ${((busy[it] ?: 0.0) * 100).toInt()}%" }.ifEmpty { "nothing" } +
                            " (game ${fps.toInt()} fps${if (paced) ", holding pace" else ""})")
                    }
                }
                session?.reportActualWorkDuration(TARGET_NS * 3 / 2)
                Thread.sleep(REPORT_MS)
            }
        } catch (_: InterruptedException) {
        } catch (t: Throwable) {
            Log.w(TAG, "stopped", t)
        } finally {
            session?.close()
        }
    }

    private fun update(hm: PerformanceHintManager, session: PerformanceHintManager.Session?, tids: Set<Int>): PerformanceHintManager.Session? {
        session?.close()
        if (tids.isEmpty()) return null
        return try {
            hm.createHintSession(tids.toIntArray(), TARGET_NS)
        } catch (t: RuntimeException) {
            Log.w(TAG, "createHintSession", t)
            null
        }
    }

    internal fun supported(soc: String): Boolean = SocNames.normalizedModel(soc) in SOCS

    internal fun enterShare(soc: String): Double = if (SocNames.normalizedModel(soc) == "SM8975") ENTER_SM8975 else ENTER

    internal fun holdsPace(fps: Double, refreshHz: Double): Boolean =
        fps >= 10 && refreshHz > 0 && (1..4).any { k -> abs(fps - refreshHz / k) < PACE_TOLERANCE * refreshHz / k }

    internal fun pick(boosted: Set<Int>, busy: Map<Int, Double>, enter: Double = ENTER): Set<Int> =
        busy.entries
            .filter { (tid, share) -> share >= if (tid in boosted) LEAVE else enter }
            .sortedWith(compareByDescending<Map.Entry<Int, Double>> { it.key in boosted }.thenByDescending { it.value })
            .take(MAX_THREADS)
            .map { it.key }
            .toSet()

    internal fun isGame(comm: String): Boolean = comm !in NOT_GAMES

    private fun readName(path: String) = try { File(path).readText().trim() } catch (_: Exception) { "?" }

    private class Scanner {
        private val self = Process.myPid()
        private val hz = Os.sysconf(OsConstants._SC_CLK_TCK).toDouble()
        private var lastNs = 0L
        private var lastProcess = HashMap<Int, Long>()
        private var lastThread = HashMap<Int, Long>()
        private var lastBusy = HashMap<Int, Double>()

        fun sample(): Map<Int, Double> {
            val now = System.nanoTime()
            val seconds = (now - lastNs) / 1e9
            lastNs = now
            val process = HashMap<Int, Long>()
            File("/proc").list()?.forEach { entry ->
                val pid = entry.toIntOrNull() ?: return@forEach
                cpuTicks("/proc/$pid/stat")?.let { process[pid] = it }
            }
            val top = process.entries
                .map { (pid, ticks) -> pid to ticks - (lastProcess[pid] ?: ticks) }
                .filter { (pid, delta) -> delta > 0 && pid != self }
                .sortedByDescending { it.second }
                .asSequence()
                .filter { (pid, _) -> isGame(readName("/proc/$pid/comm")) }
                .take(TOP_PROCESSES)
                .toList()
            lastProcess = process
            val thread = HashMap<Int, Long>()
            val busy = HashMap<Int, Double>()
            for ((pid, _) in top) {
                File("/proc/$pid/task").list()?.forEach { entry ->
                    val tid = entry.toIntOrNull() ?: return@forEach
                    val ticks = cpuTicks("/proc/$pid/task/$tid/stat") ?: return@forEach
                    thread[tid] = ticks
                    lastThread[tid]?.let { before -> busy[tid] = ((ticks - before) / hz / seconds + (lastBusy[tid] ?: 0.0)) / 2 }
                }
            }
            lastThread = thread
            lastBusy = busy
            return busy
        }

        private fun cpuTicks(path: String): Long? = try {
            val line = File(path).readText()
            val fields = line.substring(line.lastIndexOf(')') + 2).split(' ')
            fields[11].toLong() + fields[12].toLong()
        } catch (_: Exception) {
            null
        }
    }
}
