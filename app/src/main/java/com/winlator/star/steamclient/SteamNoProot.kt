package com.winlator.star.steamclient

import android.system.Os
import android.util.Log
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.nio.file.FileVisitResult
import java.nio.file.Files
import java.nio.file.Path
import java.nio.file.SimpleFileVisitor
import java.nio.file.attribute.BasicFileAttributes

/**
 * Starts Steam's Linux base directly on Android, with no proot. The base's own loader runs the
 * program, and a preloaded library (native/steamclient/noproot, from DroidDeck) maps the base's
 * paths and answers the system calls Android blocks, from inside each process.
 *
 * The preparation follows DroidDeck's NativeGuest and ElfSeccompPatch. What it changes in the base
 * works under proot too, so a base prepared here can still be started the old way.
 */
internal object SteamNoProot {
    private const val TAG = "BLSteam"
    const val HOOK = "usr/lib/libddnatv-hook.so"
    private const val LOADER = "usr/lib/ld-linux-aarch64.so.1"
    private const val LINKS_DONE = "etc/bannerlator/links-relative"
    private val HOST_DIRS = listOf("/proc", "/dev", "/sys", "/sdcard", "/storage", "/data", "/system", "/vendor", "/apex")

    fun available(root: File) = File(root, HOOK).isFile && File(root, LOADER).exists()

    /** Makes [root] ready; [version] is the base's, so a new base is gone through again. */
    fun prepare(root: File, version: String) {
        val stamp = File(root, LINKS_DONE)
        if (!stamp.isFile || stamp.readText() != version) {
            relink(root)
            stamp.parentFile?.mkdirs()
            stamp.writeText(version)
        }
        for (f in listOf(LOADER, "usr/lib/libc.so.6")) patchFile(File(root, f))
        val nss = File(root, "etc/nsswitch.conf")
        val lines = if (nss.isFile) nss.readLines() else emptyList()
        val wanted = "hosts: files dns"
        if (wanted !in lines) nss.writeText((lines.filterNot { it.startsWith("hosts:") } + wanted).joinToString("\n", postfix = "\n"))
        File(root, "tmp/shm").apply { deleteRecursively(); mkdirs() }
    }

    /** The command line for [guest], whose first word is a program's path in the base. */
    fun command(root: File, guest: List<String>): List<String> {
        val program = File(root, guest.first().removePrefix("/"))
        return listOf(File(root, LOADER).path, "--library-path", File(root, "usr/lib").path, "--argv0", program.name, program.path) + guest.drop(1)
    }

    /** [binds] are proot's ("host:guest", or one path for both). */
    fun environment(root: File, program: String, binds: List<String>): Map<String, String> = mapOf(
        "DDNATV_ROOT" to root.path,
        "DDNATV_REAL_EXE" to File(root, program.removePrefix("/")).path,
        "DDNATV_BINDS" to binds.joinToString("|") { if (':' in it) it else "$it:$it" },
        "GCONV_PATH" to File(root, "usr/lib/gconv").path,
        "LD_PRELOAD" to File(root, HOOK).path,
    )

    /** Whether process [pid] was started from [root] this way; its children inherit the mark. */
    fun owns(root: File, pid: Int): Boolean = try {
        val mark = "DDNATV_ROOT=" + root.canonicalPath
        val plain = "DDNATV_ROOT=" + root.path
        File("/proc/$pid/environ").readBytes().toString(Charsets.ISO_8859_1).split('\u0000').any { it == mark || it == plain }
    } catch (e: Exception) { false }

    /** The kernel follows an absolute link on Android's own tree, so links inside the base are made relative. */
    private fun relink(root: File) {
        val top = root.toPath()
        val skip = listOf("proc", "sys", "dev", "tmp", "mnt", "root/.local/share/Steam/steamapps", "root/.local/share/Steam/appcache").map { top.resolve(it) }.toSet()
        Files.walkFileTree(top, object : SimpleFileVisitor<Path>() {
            override fun preVisitDirectory(dir: Path, attrs: BasicFileAttributes) =
                if (dir in skip) FileVisitResult.SKIP_SUBTREE else FileVisitResult.CONTINUE
            override fun visitFile(file: Path, attrs: BasicFileAttributes): FileVisitResult {
                if (attrs.isSymbolicLink) try {
                    val target = Files.readSymbolicLink(file).toString()
                    if (target.startsWith("/") && HOST_DIRS.none { target == it || target.startsWith("$it/") }) link(root, target, file.toFile())
                } catch (e: Exception) { Log.w(TAG, "link $file: $e") }
                return FileVisitResult.CONTINUE
            }
            override fun visitFileFailed(file: Path, e: java.io.IOException) = FileVisitResult.CONTINUE
        })
    }

    /** Links [at] to the base's path [guest], relatively. */
    fun link(root: File, guest: String, at: File) {
        val to = at.parentFile!!.toPath().relativize(File(root, guest.removePrefix("/")).toPath()).toString()
        if (try { Os.readlink(at.path) == to } catch (e: Exception) { false }) return
        val tmp = File(at.path + ".link")
        tmp.delete()
        Os.symlink(to, tmp.path)
        if (at.isDirectory && !Files.isSymbolicLink(at.toPath())) { tmp.delete(); return }
        Os.rename(tmp.path, at.path)
    }

    private const val SVC = 0xd4000001.toInt()
    private const val NOP = 0xd503201f.toInt()
    private const val ENOSYS = 0x928004a0.toInt()        // mov x0, #-38
    private const val SET_ROBUST_LIST = 0xd2800c68.toInt() // mov x8, #99
    private const val CLONE3 = 0xd2803668.toInt()        // mov x8, #435
    private const val RSEQ = 0xd28024a8.toInt()          // mov x8, #293
    private const val WINDOW = 16

    /**
     * Android ends a process for set_robust_list, rseq and clone3. The loader and libc make them
     * before the preloaded library is there to answer, so their call sites are changed to give the
     * answer themselves. Terminal requests get their older form, which Android allows.
     */
    fun patch(data: ByteArray): Int {
        if (data.size < 64 || data[0] != 0x7f.toByte() || data[1] != 'E'.code.toByte() || data[4].toInt() != 2) return 0
        val b = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        if (b.getShort(18).toInt() != 183) return 0
        val table = b.getLong(32).toInt(); val size = b.getShort(54).toInt(); val count = b.getShort(56).toInt()
        var changed = 0
        for (i in 0 until count) {
            val at = table + i * size
            if (at + 56 > data.size) break
            if (b.getInt(at) != 1 || b.getInt(at + 4) and 1 == 0) continue
            val from = b.getLong(at + 8).toInt()
            val end = minOf(data.size, from + b.getLong(at + 32).toInt()) and 3.inv()
            var pos = (from + 3) and 3.inv()
            while (pos + 4 <= end) {
                val answer = when (b.getInt(pos)) { SET_ROBUST_LIST -> NOP; CLONE3, RSEQ -> ENOSYS; else -> 0 }
                if (answer != 0) {
                    var next = pos + 4
                    while (next < minOf(end, pos + 4 + WINDOW * 4)) {
                        val word = b.getInt(next)
                        if (word == SVC) { b.putInt(next, answer); changed++; break }
                        if (word == ENOSYS || word and 0x1f == 8) break
                        next += 4
                    }
                } else if (terminalRequest(b, pos, end)) changed++
                pos += 4
            }
        }
        return changed
    }

    private fun terminalRequest(b: ByteBuffer, pos: Int, end: Int): Boolean {
        val movz = b.getInt(pos)
        val low = (movz ushr 5) and 0xffff
        if (movz and 0x7fe00000 != 0x52800000 || low !in 0x542a..0x542d) return false
        val reg = movz and 0x1f
        var next = pos + 4
        while (next < minOf(end, pos + 20)) {
            val movk = b.getInt(next)
            if (movk and 0x7fe00000 == 0x72a00000 && movk and 0x1f == reg) {
                val high = (movk ushr 5) and 0xffff
                val request = if (high == 0x802c && low == 0x542a) 0x5401 else if (high == 0x402c && low != 0x542a) 0x5402 + (low - 0x542b) else return false
                b.putInt(pos, (movz and 0x1f.inv() and (0xffff shl 5).inv()) or (request shl 5) or reg)
                b.putInt(next, NOP)
                return true
            }
            if (listOf(0, 5, 10, 16).any { (movk ushr it) and 0x1f == reg }) return false
            next += 4
        }
        return false
    }

    private fun patchFile(path: File) {
        val file = path.canonicalFile
        val data = file.readBytes()
        val changed = patch(data)
        if (changed == 0) return
        val tmp = File(file.path + ".new")
        tmp.writeBytes(data)
        tmp.setReadable(true, false); tmp.setExecutable(true, false)
        Os.rename(tmp.path, file.path)
        Log.i(TAG, "${file.name}: $changed call sites changed")
    }
}
