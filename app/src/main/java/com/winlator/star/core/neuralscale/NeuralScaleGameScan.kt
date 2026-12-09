// The upscaler's Auto mode: does the game ship its own DLSS / XeSS / FSR files (the ones the bridges replace)?
package com.winlator.star.core.neuralscale

import java.io.File
import java.util.ArrayDeque
import java.util.Locale

internal object NeuralScaleGameScan {
    /** What the game folder has. [names] = the files found (lower case), for the session log. */
    class Found(val dlss: Boolean, val xess: Boolean, val fsr: Boolean, val names: List<String>) {
        val any: Boolean get() = dlss || xess || fsr
    }

    val NONE = Found(false, false, false, emptyList())

    private val DLSS = setOf("nvngx_dlss.dll")
    private val XESS = setOf("libxess.dll")
    private val FSR = setOf(
        "ffx_fsr3upscaler_x64.dll", "ffx_fsr2_api_x64.dll", "amd_fidelityfx_vk.dll", "amd_fidelityfx_dx12.dll",
        "amd_fidelityfx_upscaler_vk.dll", "amd_fidelityfx_upscaler_dx12.dll", "amd_fidelityfx_loader_dx12.dll",
    )

    /** Folders with game data only (no DLLs), skipped to keep the walk short. */
    private val SKIP = setOf(
        "content", "resources", "source", "shaders", "intermediate", "config", "saved", "paks", "movies",
        "localization", "docs", "cache", "archive", "streamingassets", "videos", "audio", "sound", "music",
    )

    private const val EXE_DEPTH = 3
    private const val PLUGIN_DEPTH = 7
    private const val MAX_DIRS = 800
    private const val BUDGET_NS = 1_500_000_000L

    /**
     * Looks in the EXE folders (and their subfolders, a few levels: Unity keeps plugins in <Game>_Data/Plugins) and, for
     * an Unreal game (EXE in <Game>/Binaries/Win64), in <Game>/Plugins and <root>/Engine/Plugins. Stops after [MAX_DIRS]
     * folders or 1.5 s (game folders on the SD card or a NAS). Never throws.
     */
    fun scan(exeDirs: List<File>): Found {
        if (exeDirs.isEmpty()) return NONE
        val roots = ArrayList<Pair<File, Int>>()
        for (d in exeDirs) {
            roots.add(d to EXE_DEPTH)
            val bin = d.parentFile
            val game = bin?.parentFile
            if (d.name.equals("Win64", true) && bin != null && bin.name.equals("Binaries", true) && game != null) {
                roots.add(File(game, "Plugins") to PLUGIN_DEPTH)
                game.parentFile?.let { roots.add(File(it, "Engine/Plugins") to PLUGIN_DEPTH) }
            }
        }
        val found = LinkedHashSet<String>()
        val seen = HashSet<String>()
        val start = System.nanoTime()
        var dirs = 0
        try {
            for ((root, maxDepth) in roots) {
                val queue = ArrayDeque<Pair<File, Int>>()
                queue.add(root to 0)
                while (queue.isNotEmpty()) {
                    if (dirs >= MAX_DIRS || System.nanoTime() - start > BUDGET_NS) return result(found)
                    val (dir, depth) = queue.poll() ?: break
                    val key = runCatching { dir.canonicalPath }.getOrDefault(dir.absolutePath)
                    if (!seen.add(key)) continue
                    dirs++
                    val files = dir.listFiles() ?: continue
                    for (f in files) {
                        val n = f.name.lowercase(Locale.ROOT)
                        if (f.isDirectory) {
                            if (depth < maxDepth && n !in SKIP) queue.add(f to depth + 1)
                        } else if (n in DLSS || n in XESS || n in FSR) {
                            found.add(n)
                        }
                    }
                }
            }
        } catch (t: Throwable) {
            // A folder that cannot be read: what was found so far.
        }
        return result(found)
    }

    private fun result(names: Set<String>): Found =
        if (names.isEmpty()) NONE
        else Found(names.any { it in DLSS }, names.any { it in XESS }, names.any { it in FSR }, names.toList())
}
