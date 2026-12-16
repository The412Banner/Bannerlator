package com.K1rAQu.Machlator

import java.io.File
import java.io.RandomAccessFile

/**
 * What the launcher reads from a macOS game on disk: the .app bundle's Info.plist, its icon, the architecture of its
 * executable, the engine and the store. Everything here only reads files, and uses no Android classes: the same code
 * runs in the PC test (tests/test_library) over the real bundles.
 */

/**
 * A Windows game shipped for the Mac inside a wrapper that runs Windows code (eON by Virtual Programming,
 * TransGaming's Cider, Wine / CrossOver / Wineskin): a second check beside the Mach-O one, because such a bundle can
 * hold an arm64 executable (the wrapper itself) while the game's own code is x86 Windows code Machlator cannot run.
 *
 * Read from a list of paths only (a store's file list, a bundle on disk), relative to the game's folder.
 *
 * Signs, each counted once however many files show it; strong = 2, weak = 1; a wrapper needs 3 points with at least
 * one strong sign, so no single sign decides:
 *  - eON, seen in The Witcher 2 (Mac, 2024, an eON port: its executable is a universal x86_64 + arm64 Mach-O):
 *    Contents/Resources/eonJitArm64.cache and eonJitIntel64.cache (strong), witcher2.vpfs beside the .app - Virtual
 *    Programming's packed file system (strong), Contents/Frameworks/libxed.dylib and libxed-ild.dylib - Intel's x86
 *    instruction decoder, what a translator of x86 code needs (weak);
 *  - eON (older ports, not seen here): a folder named "eon" (strong);
 *  - Cider: cider.dylib or Cider.framework, a "transgaming" folder (strong, each);
 *  - Wine and the products built on it: wineserver / wine / wine64 / *-preloader, a drive_c folder, Wineskin or
 *    wswine.bundle (strong, each); a "CrossOver" folder (weak);
 *  - Windows code inside the .app: an .exe (weak), three or more .dll (weak).
 */
object WrapperCheck {
    class Found(val kind: String, val evidence: List<String>) {
        fun describe(): String = "$kind (" + evidence.joinToString("; ") + ")"
    }

    private class Sign(val id: String, val kind: String, val strong: Boolean)

    private val EON_JIT = Regex("^eonjit.*\\.cache$")
    private val WINE_BINARIES = setOf("wineserver", "wine", "wine64", "wine-preloader", "wine64-preloader")

    private fun signOf(path: String): Sign? {
        val parts = path.replace('\\', '/').split('/').filter { it.isNotEmpty() }
        if (parts.isEmpty()) return null
        val name = parts.last().lowercase()
        if (name.startsWith("._")) return null  // an archiver's resource-fork shadow (__MACOSX), not a file of the game
        val dirs = parts.dropLast(1).map { it.lowercase() }
        val inApp = dirs.any { it.endsWith(".app") }
        return when {
            EON_JIT.matches(name) -> Sign("eon-jit", "eON", true)
            name.endsWith(".vpfs") -> Sign("vpfs", "eON", true)
            "eon" in dirs -> Sign("eon-dir", "eON", true)
            name == "libxed.dylib" || name == "libxed-ild.dylib" -> Sign("xed", "eON", false)
            name == "cider.dylib" || dirs.any { it == "cider.framework" } -> Sign("cider", "Cider", true)
            dirs.any { it.contains("transgaming") } || name.contains("transgaming") -> Sign("transgaming", "Cider", true)
            name in WINE_BINARIES -> Sign("wine-bin", "Wine", true)
            "drive_c" in dirs || name == "drive_c" -> Sign("drive_c", "Wine", true)
            dirs.any { it.contains("wineskin") || it == "wswine.bundle" } || name.startsWith("wineskin") -> Sign("wineskin", "Wine", true)
            dirs.any { it.contains("crossover") } -> Sign("crossover", "Wine", false)
            inApp && name.endsWith(".exe") -> Sign("exe", "", false)
            inApp && name.endsWith(".dll") -> Sign("dll", "", false)
            else -> null
        }
    }

    /** The wrapper the files show, or null. [paths] are relative to the game's folder (folders may be listed too). */
    fun check(paths: Iterable<String>): Found? {
        val seen = LinkedHashMap<String, MutableList<String>>()
        val kinds = HashMap<String, Sign>()
        for (p in paths) {
            val s = signOf(p) ?: continue
            kinds[s.id] = s
            val list = seen.getOrPut(s.id) { ArrayList() }
            if (list.size < 3) list += p
            else if (s.id == "dll") list += p  // the count of .dll matters
        }
        val dlls = seen["dll"]?.size ?: 0
        if (dlls in 1..2) { seen.remove("dll"); kinds.remove("dll") }
        var points = 0
        var strong = false
        for (s in kinds.values) { points += if (s.strong) 2 else 1; strong = strong || s.strong }
        if (points < 3 || !strong) return null
        val kind = kinds.values.filter { it.strong }.groupingBy { it.kind }.eachCount().maxByOrNull { it.value }?.key ?: "?"
        val evidence = seen.map { (id, files) ->
            if (id == "dll") "${files.size} .dll, e.g. ${files.first()}" else files.take(2).joinToString(", ")
        }
        return Found(kind, evidence)
    }

    /**
     * The files of a game on disk: everything inside [app] (at most [limit] entries) and the files right beside it in
     * [dataRoot] (where eON keeps its .vpfs), as paths relative to [dataRoot].
     */
    fun checkOnDisk(app: File, dataRoot: File, limit: Int = 6000): Found? {
        val out = ArrayList<String>()
        dataRoot.listFiles()?.forEach { if (!it.name.startsWith(".")) out += it.name }
        val base = app.name
        fun walk(dir: File, rel: String, depth: Int) {
            if (out.size > limit || depth > 8) return
            val children = dir.listFiles() ?: return
            for (c in children) {
                if (out.size > limit) return
                val r = "$rel/${c.name}"
                out += r
                if (c.isDirectory) walk(c, r, depth + 1)
            }
        }
        walk(app, base, 0)
        return check(out)
    }

    /** Why such a bundle cannot run, in English like every [MacBundle.problem]. */
    fun problemText(found: Found): String =
        "a Windows game in a ${found.kind} wrapper (eON, Cider or Wine): Machlator will not run it. Signs: ${found.evidence.joinToString("; ")}"
}

/** The best PNG of an .icns file. */
object Icns {
    /** An icon picture inside an .icns: a complete PNG file and its size in pixels. */
    class Picture(val png: ByteArray, val width: Int, val height: Int)

    private val PNG_SIGNATURE = byteArrayOf(0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)

    /**
     * An .icns is "icns" + total length, then chunks of type (4 chars) + length (big-endian, header included) + data.
     * The modern types (ic07 128, ic08 256, ic09 512, ic10 1024, ic11 32@2x, ic12 64@2x, ic13 256@2x, ic14 512@2x) hold
     * a PNG file as it is; older types (ic04, ic05: ARGB, is32 / il32: packed RGB) and JPEG 2000 payloads are skipped.
     * Returns the largest PNG whose longer side is at most [maxSide], or the smallest one when all are larger; null
     * when the file has no PNG picture.
     */
    fun bestPng(icns: ByteArray, maxSide: Int = 512): Picture? {
        if (icns.size < 16 || icns[0] != 'i'.code.toByte() || icns[1] != 'c'.code.toByte() ||
            icns[2] != 'n'.code.toByte() || icns[3] != 's'.code.toByte()) return null
        var best: Picture? = null
        var off = 8
        while (off + 8 <= icns.size) {
            val len = be32(icns, off + 4)
            if (len < 8 || off.toLong() + len > icns.size) break
            val body = off + 8
            val bodyLen = len - 8
            // PNG: signature, then the IHDR chunk (length, "IHDR", width, height).
            if (bodyLen >= 24 && PNG_SIGNATURE.indices.all { icns[body + it] == PNG_SIGNATURE[it] }) {
                val w = be32(icns, body + 16)
                val h = be32(icns, body + 20)
                if (w in 1..8192 && h in 1..8192) {
                    val side = maxOf(w, h)
                    val cur = best
                    val curSide = cur?.let { maxOf(it.width, it.height) } ?: 0
                    val better = when {
                        cur == null -> true
                        side <= maxSide -> curSide > maxSide || side > curSide
                        else -> curSide > maxSide && side < curSide
                    }
                    if (better) best = Picture(icns.copyOfRange(body, body + bodyLen), w, h)
                }
            }
            off += len
        }
        return best
    }

    private fun be32(b: ByteArray, o: Int): Int =
        ((b[o].toInt() and 0xFF) shl 24) or ((b[o + 1].toInt() and 0xFF) shl 16) or
            ((b[o + 2].toInt() and 0xFF) shl 8) or (b[o + 3].toInt() and 0xFF)
}

/** The CPU architectures of a Mach-O executable (thin or universal). */
object MachO {
    const val CPU_ARM64 = 0x0100000C
    const val CPU_X86_64 = 0x01000007

    /** [cpuTypes] is empty when the file is not a Mach-O executable or a universal binary. */
    class Info(val cpuTypes: List<Int>, val universal: Boolean) {
        val isMachO: Boolean get() = cpuTypes.isNotEmpty()
        val hasArm64: Boolean get() = CPU_ARM64 in cpuTypes

        fun describe(): String = when {
            !isMachO -> "not a Mach-O executable"
            else -> cpuTypes.joinToString(" + ") { cpuName(it) } + if (universal) " (universal)" else ""
        }
    }

    fun cpuName(cpu: Int): String = when (cpu) {
        CPU_ARM64 -> "arm64"
        CPU_X86_64 -> "x86_64"
        7 -> "i386"
        12 -> "arm"
        18 -> "ppc"
        0x0200000C -> "arm64_32"
        else -> "cpu 0x%x".format(cpu)
    }

    /**
     * Thin 64-bit file: magic 0xFEEDFACF (little-endian on disk), then the CPU type; a 32-bit one has 0xFEEDFACE, and
     * a PowerPC one the same number big-endian (old games: up to 0.3.97 they counted as "not a program", so their
     * player was not told that the game is for another processor). Universal file: magic 0xCAFEBABE
     * (32-bit slice table) or 0xCAFEBABF (64-bit), big-endian, a slice count and one record per slice starting with its
     * CPU type. Java class files share 0xCAFEBABE: there the "slice count" is a class file version (45 and up), so a
     * count above 30 is not taken for a universal binary.
     */
    fun probe(file: File): Info {
        val head = ByteArray(4096)
        val n = try {
            RandomAccessFile(file, "r").use { it.read(head) }
        } catch (_: Exception) {
            -1
        }
        return probe(head, n)
    }

    fun probe(head: ByteArray, length: Int): Info {
        if (length < 8) return Info(emptyList(), false)
        val be = be32(head, 0)
        val le = Integer.reverseBytes(be)
        if (le == 0xFEEDFACF.toInt() || le == 0xFEEDFACE.toInt()) return Info(listOf(Integer.reverseBytes(be32(head, 4))), false)
        if (be == 0xFEEDFACE.toInt()) return Info(listOf(be32(head, 4)), false)
        if (be == 0xCAFEBABE.toInt() || be == 0xCAFEBABF.toInt()) {
            val count = be32(head, 4)
            val record = if (be == 0xCAFEBABF.toInt()) 32 else 20
            if (count !in 1..30) return Info(emptyList(), false)
            val cpus = ArrayList<Int>()
            for (i in 0 until count) {
                val o = 8 + i * record
                if (o + 4 > length) break
                cpus += be32(head, o)
            }
            return Info(cpus, true)
        }
        return Info(emptyList(), false)
    }

    const val MH_EXECUTE = 2

    /**
     * The Mach-O file type (MH_EXECUTE, MH_DYLIB ...) of [file]'s arm64 code: the thin file's header, or the header of
     * a universal file's arm64 slice; null when there is no arm64 code or it cannot be read.
     */
    fun arm64FileType(file: File): Int? = try {
        RandomAccessFile(file, "r").use { f ->
            val head = ByteArray(4096)
            val n = f.read(head)
            val info = probe(head, n)
            if (!info.hasArm64) return null
            val sliceAt: Long = if (!info.universal) 0L else {
                val wide = be32(head, 0) == 0xCAFEBABF.toInt()
                val record = if (wide) 32 else 20
                val i = info.cpuTypes.indexOf(CPU_ARM64)
                val o = 8 + i * record + 8  // cputype, cpusubtype, then the slice's offset
                if (wide) (be32(head, o).toLong() shl 32) or (be32(head, o + 4).toLong() and 0xFFFFFFFFL)
                else be32(head, o).toLong() and 0xFFFFFFFFL
            }
            val h = ByteArray(16)
            f.seek(sliceAt)
            if (f.read(h) < 16 || Integer.reverseBytes(be32(h, 0)) != 0xFEEDFACF.toInt()) return null
            Integer.reverseBytes(be32(h, 12))
        }
    } catch (_: Exception) {
        null
    }

    private fun be32(b: ByteArray, o: Int): Int =
        ((b[o].toInt() and 0xFF) shl 24) or ((b[o + 1].toInt() and 0xFF) shl 16) or
            ((b[o + 2].toInt() and 0xFF) shl 8) or (b[o + 3].toInt() and 0xFF)
}

/** One game found on disk. Paths are absolute; [problem] says why the bundle cannot be used, when it cannot. */
class MacBundle(
    val appDir: File,
    /** CFBundleIdentifier; for a bundle without one, "noid." + the .app's name (so it still has a stable key). */
    val bundleId: String,
    /**
     * CFBundleDisplayName; else CFBundleName unless it only repeats the executable's name (Stray: both are
     * "Stray-Mac-Shipping", a build target, not a title); else the .app's name without the extension.
     */
    val name: String,
    val version: String,
    val executable: File?,
    val arch: MachO.Info,
    val iconFile: File?,
    val engine: String,
    val store: String,
    /** Where the game looks for its files: the folder that holds the .app (Cyberpunk keeps archive/ there). */
    val dataRoot: File,
    val problem: String?,
    /** Set when the files show a Windows game in a wrapper ([WrapperCheck]); [problem] then says so. */
    val wrapper: WrapperCheck.Found? = null,
    /** The bundle's launch script as read ([LaunchScript]) when the game is started through one; null otherwise. */
    val launch: LaunchScript.Parsed? = null,
    /** [problem] in Russian, for the launcher's Russian interface; null where only the English text exists. */
    val problemRu: String? = null,
    /** [problem] in Ukrainian, the same way. */
    val problemUk: String? = null,
)

object MacBundles {
    const val MAX_DEPTH = 4

    /**
     * Every *.app with Contents/Info.plist under [root], at most [maxDepth] levels below it ([root] itself may be the
     * .app). A bundle's own contents are not searched (a game's files are never listed), hidden folders and Android's
     * own folders are skipped. [cancelled] is polled between folders.
     */
    fun scan(root: File, maxDepth: Int = MAX_DEPTH, cancelled: () -> Boolean = { false }): List<MacBundle> {
        val out = ArrayList<MacBundle>()
        fun walk(dir: File, depth: Int) {
            if (cancelled()) return
            if (isAppDir(dir)) {
                inspect(dir)?.let { out += it }
                return
            }
            if (depth >= maxDepth) return
            val children = dir.listFiles() ?: return
            for (c in children.sortedBy { it.name.lowercase() }) {
                if (!c.isDirectory || c.name.startsWith(".")) continue
                if (depth == 0 && c.name.equals("Android", ignoreCase = true)) continue
                walk(c, depth + 1)
            }
        }
        walk(root, 0)
        return out
    }

    fun isAppDir(dir: File): Boolean =
        dir.isDirectory && dir.name.endsWith(".app", ignoreCase = true) && infoPlist(dir) != null

    private fun infoPlist(app: File): File? = child(child(app, "Contents"), "Info.plist")?.takeIf { it.isFile }

    /**
     * A file or folder of [dir] by name, the exact spelling first and then any case: the game was made for a
     * case-insensitive file system, and part of the phones' storage is case-sensitive.
     */
    fun child(dir: File?, name: String): File? {
        if (dir == null) return null
        val exact = File(dir, name)
        if (exact.exists()) return exact
        return dir.listFiles()?.firstOrNull { it.name.equals(name, ignoreCase = true) }
    }

    /**
     * Something of a bundle that can be started: [main] is the one Info.plist names; [helper] marks what looks like a
     * tool of the game rather than the game (a crash reporter, an updater), by its name.
     */
    class LaunchTarget(val file: File, val name: String, val main: Boolean, val helper: Boolean)

    private val HELPER_WORDS = listOf("crash", "report", "updat", "helper", "uninstall", "install", "setup", "diagnos", "bootstrap")

    /**
     * What of [app] can be started here: the arm64 executables in Contents/MacOS, and the executables of bundles
     * nested in it (Contents/MacOS, Helpers, Resources, Frameworks, SharedSupport). The one Info.plist names comes
     * first, tools last. One entry (or none) means there is nothing to choose.
     */
    fun launchTargets(app: File, knownMain: File? = null): List<LaunchTarget> {
        val contents = child(app, "Contents") ?: return emptyList()
        // [knownMain]: the bundle's main executable when the caller already has it (the library's entry). Without it
        // the bundle is inspected again, which for an Unreal game reads the whole executable for its engine version
        // (about a second for 200 MiB): the game's page did that on the UI thread each time it opened, up to 0.3.49.
        val mainExe = (knownMain?.takeIf { it.isFile } ?: inspect(app)?.executable)?.absoluteFile
        // A launcher that only starts the game's executable (exec) is not offered: the executable is, directly.
        val guideLauncher = (gameGuideLauncher(app) ?: stubLauncher(app))?.absoluteFile
        val out = LinkedHashMap<String, LaunchTarget>()
        fun add(f: File, name: String) {
            if (!f.isFile || out.containsKey(f.absolutePath) || f.absoluteFile == guideLauncher) return
            // Programs only: Contents/MacOS also holds libraries (Civilization VI: libtbb.dylib, GameCore_XP2.dll).
            if (f.absoluteFile == mainExe) {
                if (!runCatching { MachO.probe(f).hasArm64 }.getOrDefault(false)) return
            } else if (runCatching { MachO.arm64FileType(f) }.getOrNull() != MachO.MH_EXECUTE) return
            val lower = name.lowercase()
            out[f.absolutePath] = LaunchTarget(f.absoluteFile, name, f.absoluteFile == mainExe, HELPER_WORDS.any { lower.contains(it) })
        }
        // The game's executable may lie in a folder the search below does not know (Valheim: Contents/Game/valheim.app).
        mainExe?.let { add(it, it.name) }
        child(contents, "MacOS")?.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { if (it.isFile && !it.name.startsWith(".")) add(it, it.name) }
        for (dirName in listOf("MacOS", "Helpers", "Resources", "Frameworks", "SharedSupport")) {
            child(contents, dirName)?.listFiles()?.sortedBy { it.name.lowercase() }?.forEach { nested ->
                if (isAppDir(nested)) inspect(nested)?.let { b -> b.executable?.let { add(it, b.name) } }
            }
        }
        return out.values.sortedWith(compareBy({ !it.main }, { it.helper }, { it.name.lowercase() }))
    }

    /**
     * Aspyr's "Game Guide" launcher (Civilization VI 1.4.6, 2026-12-10): CFBundleExecutable (Civ6_Exe) is a launcher
     * window from a nib; its Play button (-[AppDelegate finishLaunch]) execv()s the executable Info.plist names under
     * GameGuide - SteamDefaultPlayExecutable for the Steam build, AppStorePlayExecutable otherwise - with the launcher's
     * own arguments, argv[0] replaced. Machlator is the launcher here, so that executable is the game's: the bundle-
     * relative path ("/Contents/MacOS/Civ6_Exe_Child"), when it exists and has arm64 code; null for any other bundle.
     */
    private fun gameGuidePlayExecutable(app: File, plist: Map<String, Any?>): File? {
        val guide = plist["GameGuide"] as? Map<*, *> ?: return null
        return listOf("SteamDefaultPlayExecutable", "AppStorePlayExecutable").asSequence()
            .mapNotNull { (guide[it] as? String)?.trim()?.takeIf { s -> s.isNotEmpty() } }
            .mapNotNull { rel ->
                rel.split('/').filter { it.isNotEmpty() && it != "." }
                    .fold(app as File?) { dir, part -> if (part == "..") null else child(dir, part) }
            }
            .firstOrNull { it.isFile && MachO.probe(it).hasArm64 }
    }

    /** The executable Info.plist names (CFBundleExecutable) when [app] has a Game Guide launcher that is not the game. */
    fun gameGuideLauncher(app: File): File? {
        val plist = infoPlist(app)?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() } ?: return null
        if (gameGuidePlayExecutable(app, plist) == null) return null
        val name = (plist["CFBundleExecutable"] as? String)?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        return child(child(child(app, "Contents"), "MacOS"), name)?.takeIf { it.isFile }
    }

    /** A program that does nothing but start another one is small (Valheim's: 81 KiB); a game's executable is not read. */
    private const val STUB_MAX_BYTES = 1L shl 20

    /** An import that starts a program, as the symbol table spells it. */
    private val STARTS_PROGRAM = Regex("\u0000_(?:execl|execle|execlp|execv|execve|execvp|posix_spawn|posix_spawnp)\u0000")

    /** "<...>X.app/Contents/MacOS/<name>" at the end of a C string; the name may be a format ("%s"). */
    private val APP_PROGRAM = Regex("([^/\u0000]+\\.app)/Contents/MacOS/([^/\u0000]+)\u0000", RegexOption.IGNORE_CASE)

    /**
     * A launcher in front of the game (Valheim on Steam, log 2026-12-10): CFBundleExecutable (Contents/MacOS/load, 81 KiB)
     * only clears the quarantine flags of Contents/Game and execl()s Contents/Game/valheim.app/Contents/MacOS/Valheim.
     * Returns that program: [launcher] is small, imports a call that starts programs and holds the path of one that
     * exists in a bundle nested in [app]; null for anything else. Tools (a crash reporter) do not count. A launcher
     * this does not see through still works: the runtime carries the exec out (game_runner.cpp).
     */
    private fun startedProgram(app: File, launcher: File): File? {
        if (launcher.length() !in 1L..STUB_MAX_BYTES || MachO.arm64FileType(launcher) != MachO.MH_EXECUTE) return null
        val text = runCatching { String(launcher.readBytes(), Charsets.ISO_8859_1) }.getOrNull() ?: return null
        if (!STARTS_PROGRAM.containsMatchIn(text)) return null
        val named = APP_PROGRAM.findAll(text).map { it.groupValues[1] to it.groupValues[2] }.distinct().toList()
        if (named.isEmpty()) return null
        val nested = nestedApps(app)
        for ((appName, exeName) in named) {
            val inner = nested.firstOrNull { appName.equals(it.name, ignoreCase = true) } ?: continue
            val exe = if ('%' in exeName) inspect(inner)?.executable
                else child(child(child(inner, "Contents"), "MacOS"), exeName)?.takeIf { it.isFile }
            if (exe != null && HELPER_WORDS.none { exe.name.lowercase().contains(it) }) return exe
        }
        return null
    }

    /** The bundles inside [app], one or two folders below Contents (Contents/Game/valheim.app); their own are not searched. */
    private fun nestedApps(app: File): List<File> {
        val out = ArrayList<File>()
        fun walk(dir: File, depth: Int) {
            for (c in dir.listFiles()?.sortedBy { it.name.lowercase() } ?: return) {
                if (!c.isDirectory || c.name.startsWith(".")) continue
                if (isAppDir(c)) out += c else if (depth < 2) walk(c, depth + 1)
            }
        }
        child(app, "Contents")?.let { walk(it, 0) }
        return out
    }

    /** The executable Info.plist names when it only starts the game, a program of a bundle nested in [app]. */
    private fun stubLauncher(app: File): File? {
        val plist = infoPlist(app)?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() } ?: return null
        val name = (plist["CFBundleExecutable"] as? String)?.trim()?.takeIf { it.isNotEmpty() } ?: return null
        val launcher = child(child(child(app, "Contents"), "MacOS"), name)?.takeIf { it.isFile } ?: return null
        return launcher.takeIf { startedProgram(app, it) != null }
    }

    /** Reads one bundle. Null only when [app] has no readable Info.plist dictionary at all. */
    fun inspect(app: File): MacBundle? {
        val plistFile = infoPlist(app) ?: return null
        val plist = try {
            Plist.parseDict(plistFile.readBytes())
        } catch (_: Exception) {
            return null
        }
        fun str(key: String): String? = (plist[key] as? String)?.trim()?.takeIf { it.isNotEmpty() }

        val appName = app.name.let { if (it.length > 4) it.dropLast(4) else it }
        val contents = child(app, "Contents")
        val exeName = str("CFBundleExecutable")
        val named = exeName?.let { child(child(contents, "MacOS"), it) }?.takeIf { it.isFile }
        // A launch script (CFBundleExecutable = Launch.sh, or a launcher.sh where Info.plist names no executable that
        // exists): read as data (LaunchScript), its start line names the real executable.
        val script = when {
            named != null && LaunchScript.isScript(named) -> named
            named == null -> sequenceOf(child(contents, "MacOS"), contents, app).filterNotNull()
                .flatMap { d -> LaunchScript.NAMES.asSequence().mapNotNull { child(d, it)?.takeIf { f -> f.isFile } } }.firstOrNull()
            else -> null
        }
        val launch = script?.let { runCatching { LaunchScript.parse(it) }.getOrNull() }
        val scriptExe = launch?.executable?.let { File(it) }?.let { e -> e.takeIf { it.isFile } ?: e.parentFile?.let { p -> child(p, e.name) }?.takeIf { it.isFile } }
        val guidePlay = if (script == null) gameGuidePlayExecutable(app, plist) else null
        val started = if (script == null && guidePlay == null && named != null) startedProgram(app, named) else null
        val exe = if (script != null) scriptExe else guidePlay ?: started ?: named
        // The bundle that holds the game: the engine and the store show in its files, not in the launcher's around it.
        val gameApp = started?.parentFile?.parentFile?.parentFile
        val gameContents = if (gameApp != null) child(gameApp, "Contents") else contents
        val gameInfo = if (gameApp == null) str("CFBundleGetInfoString") else infoPlist(gameApp)
            ?.let { runCatching { Plist.parseDict(it.readBytes()) }.getOrNull() }?.get("CFBundleGetInfoString") as? String
        val arch = exe?.let { MachO.probe(it) } ?: MachO.Info(emptyList(), false)
        val resources = child(contents, "Resources")
        val icon = str("CFBundleIconFile")?.let { n ->
            child(resources, n)?.takeIf { it.isFile } ?: child(resources, "$n.icns")?.takeIf { it.isFile }
        }
        val dataRoot = app.absoluteFile.parentFile ?: app
        // The second check beside the executable's: an arm64 executable may be a wrapper running Windows code.
        val wrapper = runCatching { WrapperCheck.checkOnDisk(app, dataRoot) }.getOrNull()
        val shownExe = exe?.name ?: exeName
        // English (the log, the tests) and Russian (the launcher's other language) side by side: this file knows no
        // interface language, the screen picks one. The wrapper's Russian text is the library entry's (shownProblem).
        val (problem, problemRu, problemUk) = when {
            script != null && launch == null -> Triple("the launch script ${script.name} could not be read",
                "скрипт запуска ${script.name} не удалось прочитать",
                "скрипт запуску ${script.name} не вдалося прочитати")
            script != null && launch?.executable == null -> Triple("the launch script ${script.name} starts no executable that could be found",
                "скрипт запуска ${script.name} не запускает ни одного исполняемого файла, который удалось найти",
                "скрипт запуску ${script.name} не запускає жодного виконуваного файлу, який вдалося знайти")
            script != null && exe == null -> Triple("the launch script ${script.name} starts ${launch?.executable?.substringAfterLast('/')}, which is missing",
                "скрипт запуска ${script.name} запускает ${launch?.executable?.substringAfterLast('/')}, но этого файла нет",
                "скрипт запуску ${script.name} запускає ${launch?.executable?.substringAfterLast('/')}, але цього файлу немає")
            exeName == null && script == null -> Triple("Info.plist names no executable (CFBundleExecutable)",
                "в Info.plist не указан исполняемый файл (CFBundleExecutable)",
                "в Info.plist не вказано виконуваний файл (CFBundleExecutable)")
            exe == null -> Triple("the executable Contents/MacOS/$exeName is missing",
                "нет исполняемого файла Contents/MacOS/$exeName",
                "немає виконуваного файлу Contents/MacOS/$exeName")
            !arch.isMachO -> Triple("$shownExe is not a Mach-O executable", "$shownExe — не исполняемый файл Mach-O",
                "$shownExe — не виконуваний файл Mach-O")
            !arch.hasArm64 -> Triple("the executable${if (script != null) " $shownExe (started by ${script.name})" else ""} is ${arch.describe()} only: an Apple Silicon (arm64) build is needed",
                "исполняемый файл${if (script != null) " $shownExe (его запускает ${script.name})" else ""} собран только под ${arch.describe()}: нужна сборка для Apple Silicon (arm64)",
                "виконуваний файл${if (script != null) " $shownExe (його запускає ${script.name})" else ""} зібрано лише під ${arch.describe()}: потрібна збірка для Apple Silicon (arm64)")
            wrapper != null -> Triple(WrapperCheck.problemText(wrapper), null, null)
            else -> Triple(null, null, null)
        }
        return MacBundle(
            appDir = app.absoluteFile,
            bundleId = str("CFBundleIdentifier") ?: "noid.$appName",
            name = str("CFBundleDisplayName") ?: str("CFBundleName")?.takeIf { it != exeName } ?: appName,
            version = str("CFBundleShortVersionString") ?: str("CFBundleVersion") ?: "",
            executable = exe,
            arch = arch,
            iconFile = icon,
            engine = detectEngine(app, gameContents, dataRoot, exe, gameInfo),
            store = detectStore(contents, dataRoot, str("CFBundleIdentifier") ?: "").ifEmpty {
                if (gameApp != null) detectStore(gameContents, dataRoot, "") else ""
            },
            dataRoot = dataRoot,
            problem = problem,
            wrapper = wrapper,
            launch = launch?.takeIf { exe != null },
            problemRu = problemRu,
            problemUk = problemUk,
        )
    }

    /**
     * UE4: Contents/UE4/ (Lies of P, Stray); the version from the branch name in the executable. REDengine: archive/,
     * engine/ and r6/ next to the .app (Cyberpunk 2077). Unity: Contents/Frameworks/UnityPlayer.dylib or
     * Contents/Resources/Data/globalgamemanagers (Disco Elysium); see [unityEngine]. "" when none is recognised.
     */
    private fun detectEngine(app: File, contents: File?, dataRoot: File, exe: File?, infoString: String?): String {
        if (child(contents, "UE4")?.isDirectory == true) {
            val v = exe?.let { ueVersion(it) }
            return if (v != null) "UE $v" else "UE4"
        }
        if (child(contents, "UE")?.isDirectory == true) return "UE5"
        if (listOf("archive", "engine", "r6").all { child(dataRoot, it)?.isDirectory == true }) return "REDengine 4"
        unityEngine(contents, infoString)?.let { return it }
        return ""
    }

    /**
     * "Unity 2020.3.12f1 (IL2CPP)" for a Unity player bundle, null for anything else. The version comes from
     * CFBundleGetInfoString ("Unity Player version 2020.3.12f1 (b3b2c6512326). ..."), which Unity writes into every Mac
     * player's Info.plist. The scripting backend: IL2CPP when Contents/Frameworks/GameAssembly.dylib is there (the C#
     * code is compiled ahead of time), Mono when Contents/Resources/Data/Managed is (C# compiled at run time).
     */
    fun unityEngine(contents: File?, infoString: String?): String? {
        val frameworks = child(contents, "Frameworks")
        val data = child(child(contents, "Resources"), "Data")
        val player = child(frameworks, "UnityPlayer.dylib")?.isFile == true
        val ggm = child(data, "globalgamemanagers")?.isFile == true
        if (!player && !ggm) return null
        val version = infoString?.let { Regex("Unity Player version (\\d+\\.\\d+\\.\\d+[a-z]\\d+)").find(it) }
            ?.groupValues?.get(1)
        val backend = when {
            child(frameworks, "GameAssembly.dylib")?.isFile == true -> "IL2CPP"
            child(data, "Managed")?.isDirectory == true -> "Mono"
            else -> null
        }
        return buildString {
            append("Unity")
            if (version != null) append(' ').append(version)
            if (backend != null) append(" (").append(backend).append(')')
        }
    }

    /**
     * The engine version of an Unreal game from its executable: the branch name "UE4+Release-4.27" (Stray: UTF-16) or
     * the build path ".../UE4/Release-4.27/Engine/Source/..." (Lies of P: ASCII). The file is read once in 1 MiB
     * blocks (a 200 MiB executable takes about a second on a phone); null when no such string is found.
     */
    fun ueVersion(exe: File): String? = try {
        RandomAccessFile(exe, "r").use { ueVersionIn(it) }
    } catch (_: Exception) {
        null
    }

    private fun ueVersionIn(f: RandomAccessFile): String? {
        val block = ByteArray(1 shl 20)
        val keep = 64  // bytes carried over to the next block: a string across the border is still found whole
        val needle = "Release-".toByteArray(Charsets.US_ASCII)
        val version = Regex("^(\\d\\.\\d{1,2})")
        var carry = 0
        while (true) {
            val n = f.read(block, carry, block.size - carry)
            if (n <= 0) return null
            val len = carry + n
            for (wide in intArrayOf(1, 2)) {
                var i = indexOf(block, len, needle, wide, 0)
                while (i >= 0) {
                    val before = readChars(block, len, i - 4 * wide, 4, wide)
                    val after = readChars(block, len, i + needle.size * wide, 6, wide)
                    val m = version.find(after)
                    if (m != null && before in UE_PREFIXES) return m.groupValues[1]
                    i = indexOf(block, len, needle, wide, i + wide)
                }
            }
            if (len <= keep) return null
            System.arraycopy(block, len - keep, block, 0, keep)
            carry = keep
        }
    }

    private val UE_PREFIXES = setOf("UE4+", "UE4/", "UE5+", "UE5/")

    /** [needle] in [hay] as ASCII ([wide] 1) or UTF-16LE ([wide] 2), from [from]; -1 when absent. */
    private fun indexOf(hay: ByteArray, len: Int, needle: ByteArray, wide: Int, from: Int): Int {
        val last = len - needle.size * wide
        var i = from
        outer@ while (i <= last) {
            for (k in needle.indices) {
                if (hay[i + k * wide] != needle[k] || (wide == 2 && hay[i + k * 2 + 1] != 0.toByte())) {
                    i++
                    continue@outer
                }
            }
            return i
        }
        return -1
    }

    /** [count] characters at [at], ASCII or UTF-16LE; '?' for anything that is not printable ASCII or lies outside. */
    private fun readChars(hay: ByteArray, len: Int, at: Int, count: Int, wide: Int): String {
        val sb = StringBuilder()
        for (k in 0 until count) {
            val o = at + k * wide
            if (o < 0 || o + wide > len) {
                sb.append('?')
                continue
            }
            val c = hay[o].toInt() and 0xFF
            sb.append(if ((wide == 2 && hay[o + 1] != 0.toByte()) || c < 0x20 || c > 0x7E) '?' else c.toChar())
        }
        return sb.toString()
    }

    /**
     * GOG: goggame-*.info next to the .app or GOG Galaxy's library among the bundle's frameworks (Cyberpunk 2077:
     * libGalaxy.dylib), or a bundle id ending in ".gog". Steam: steam_appid.txt or the Steam API library (Lies of P:
     * libsteam_api.dylib). App Store: Contents/_MASReceipt. "" when none of them is there (Stray).
     */
    private fun detectStore(contents: File?, dataRoot: File, bundleId: String): String {
        val frameworks = (child(contents, "Frameworks")?.listFiles()?.map { it.name.lowercase() }.orEmpty()) +
            (child(contents, "MacOS")?.listFiles()?.map { it.name.lowercase() }.orEmpty())
        val beside = dataRoot.listFiles()?.map { it.name.lowercase() }.orEmpty()
        return when {
            child(contents, "_MASReceipt") != null -> "App Store"
            beside.any { it.startsWith("goggame-") && it.endsWith(".info") } ||
                frameworks.any { it.startsWith("libgalaxy") } || bundleId.endsWith(".gog") -> "GOG"
            beside.contains("steam_appid.txt") || frameworks.any { it.startsWith("libsteam_api") } -> "Steam"
            else -> ""
        }
    }
}
