package com.winlator.star.steamclient

import android.content.Context
import android.os.Environment
import com.winlator.star.contents.Downloader
import com.winlator.star.linux.LinuxRuntimeInstaller
import org.json.JSONObject
import android.util.Log
import java.io.File

/**
 * Gets Valve's Linux Steam running for [SteamClientActivity].
 *
 * Steam runs in a small Linux base of its own (files/steamfs: glibc, the hidden X display's
 * libraries and the few dozen other libraries Steam opens, about 40 MB to download), started
 * directly ([SteamNoProot]), or through proot where that does not work. It is not the app's full Linux runtime: that one is a desktop system twenty times
 * the size, and this screen opens under a tenth of it. The base comes from the app's catalog and
 * Steam itself from Valve's servers ([SteamInstaller]), both on first use. The bridge library, the
 * OpenGL stand-in, the hidden display and the start script ride in the apk (assets/linuxfs) and are
 * copied in before every start, so a fix in one reaches an installed base.
 */
object SteamRuntime {
    private const val DIR = "steamfs"
    private const val SESSION_LOG = "root/steamclient-session.log"
    private const val VERSION_FILE = ".version"
    private const val CHECKED_FILE = ".checked"
    private const val HOST = "opt/android-host"
    const val CATALOG_URL = "https://raw.githubusercontent.com/The412Banner/winlator-contents/main/steamfs.json"
    /** Starts Steam through proot while this file is there (for comparing the two). */
    private const val USE_PROOT = "Bannerlator/steamclient-proot"
    /** Written when a start without proot failed: this version of the app keeps to proot from then on. */
    private const val PROOT_ONLY = ".proot-only"
    /** A base archive placed here is installed instead of the catalog's (for trying a new base before it is published). */
    private const val DEV_ARCHIVE = "Bannerlator/steamfs-dev.tar.zst"
    private val STAGED = listOf(
        Triple("linuxfs/libblsteamhook.so", "usr/local/lib/libblsteamhook.so", false),
        Triple("linuxfs/libblsession.so", "usr/local/lib/libblsession.so", false),
        Triple("linuxfs/libddnatv-hook.so", SteamNoProot.HOOK, false),
        Triple("linuxfs/libGL.so.1", "usr/lib/libGL.so.1", false),
        Triple("linuxfs/usr/bin/Xvfb", "usr/bin/Xvfb", true),
        Triple("linuxfs/usr/local/bin/bannerlator-steamclient", "usr/local/bin/bannerlator-steamclient", true),
    )

    fun guestRoot(context: Context): File = File(context.filesDir, DIR)
    fun sessionLog(context: Context) = File(guestRoot(context), SESSION_LOG)

    private fun baseInstalled(root: File) =
        File(root, "$HOST/proot").isFile && File(root, "$HOST/loader").isFile && File(root, "usr/lib/libc.so.6").isFile && File(root, VERSION_FILE).isFile

    /** Blocking; call off the main thread. Returns null when ready, or what went wrong. */
    fun prepare(context: Context, status: (String) -> Unit): String? {
        try {
            val root = guestRoot(context)
            installBase(context, root, status)?.let { return it }
            for ((asset, dest, exec) in STAGED) {
                val out = File(root, dest)
                try {
                    context.assets.open(asset).use { input ->
                        out.parentFile?.mkdirs()
                        val tmp = File(out.path + ".new")
                        tmp.outputStream().use { input.copyTo(it) }
                        tmp.setReadable(true, false)
                        if (exec) tmp.setExecutable(true, false)
                        if (!tmp.renameTo(out)) { out.delete(); tmp.renameTo(out) }
                    }
                } catch (e: java.io.FileNotFoundException) {
                    if (!out.isFile) return "This build of the app does not carry the Steam client parts ($asset)."
                }
            }
            val uid = android.os.Process.myUid()
            File(root, "etc").mkdirs()
            File(root, "etc/passwd").writeText("root:x:$uid:$uid:root:/root:/bin/bash\n")
            File(root, "etc/group").writeText("root:x:$uid:\n")
            File(root, "etc/ld.so.preload").writeText("/usr/local/lib/libblsession.so\n")
            File(context.cacheDir, "shm").apply { deleteRecursively(); mkdirs() }
            for (d in listOf("tmp", "root", "proc", "sys", "dev", "run", "var/lib/xkb", "etc/bannerlator/empty", "etc/bannerlator/proc")) File(root, d).mkdirs()
            SteamInstaller.ensure(context, root, status)?.let { return it }
            if (wantsNoProot(context, root)) try {
                SteamNoProot.prepare(root, File(root, VERSION_FILE).readText())
            } catch (e: Exception) {
                Log.w("BLSteam", "no-proot preparation failed", e)
                keepToProot(context)
            }
            sessionLog(context).delete()
            return null
        } catch (e: Exception) {
            return "Setting up Steam failed: ${e.message}"
        }
    }

    /** Whether the running session was started without proot. */
    @Volatile var noProot = false
        private set

    private fun wantsNoProot(context: Context, root: File): Boolean {
        val downloads = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS)
        if (!SteamNoProot.available(root) || File(downloads, USE_PROOT).exists()) return false
        return try { File(root, PROOT_ONLY).readText() != appVersion(context) } catch (e: Exception) { true }
    }

    /** Another app version may carry a fix, so it tries again. */
    private fun appVersion(context: Context) = try {
        context.packageManager.getPackageInfo(context.packageName, 0).lastUpdateTime.toString()
    } catch (e: Exception) { "" }

    fun keepToProot(context: Context) {
        try { File(guestRoot(context), PROOT_ONLY).writeText(appVersion(context)) } catch (e: Exception) { }
    }

    /**
     * Installs the base, or replaces it when the catalog names another build (looked up at most once
     * a day). /root - Steam, its login and settings - is kept across a replacement. With a base in
     * place, an unreachable catalog is not an error.
     */
    private fun installBase(context: Context, root: File, status: (String) -> Unit): String? {
        val have = try { File(root, VERSION_FILE).readText().trim() } catch (e: Exception) { "" }
        val installed = baseInstalled(root)
        val dev = File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), DEV_ARCHIVE)
        var version: String; var url: String? = null; var sha = ""
        if (dev.isFile) {
            version = "dev-${dev.length()}-${dev.lastModified()}"
        } else {
            val checked = File(root, CHECKED_FILE)
            if (installed && System.currentTimeMillis() - checked.lastModified() in 0 until 24L * 3600 * 1000) return null
            val json = try { JSONObject(java.net.URL(CATALOG_URL).readText()) } catch (e: Exception) { null }
            if (json == null) return if (installed) null else "Could not reach the download list for the Steam base."
            version = json.optString("version"); url = json.optString("url"); sha = json.optString("sha256")
            if (version.isEmpty() || url.isEmpty() || sha.isEmpty()) return if (installed) null else "The download list for the Steam base is incomplete."
            if (installed) try { checked.writeText("") ; checked.setLastModified(System.currentTimeMillis()) } catch (e: Exception) { }
        }
        if (installed && have == version) return null
        stopAll(context)
        val archive = if (url == null) dev else File(context.cacheDir, "steamfs.tar.zst")
        try {
            if (url != null) {
                status("Getting the Steam base…")
                if (!Downloader.downloadFile(url, archive, true) { f -> status("Getting the Steam base" + if (f >= 0) " ${(f * 100).toInt()}%" else "…") })
                    return if (installed) null else "The Steam base could not be downloaded."
                if (!sha.equals(LinuxRuntimeInstaller.sha256(archive), true)) { archive.delete(); return if (installed) null else "The Steam base download was damaged. Try again." }
            }
            status("Unpacking the Steam base…")
            val staging = File(root.parentFile, "$DIR.new"); val old = File(root.parentFile, "$DIR.old")
            staging.deleteRecursively(); old.deleteRecursively()
            if (!staging.mkdirs() || !LinuxRuntimeInstaller.extract(archive, staging, null)) { staging.deleteRecursively(); return if (installed) null else "The Steam base could not be unpacked." }
            File(staging, VERSION_FILE).writeText(version)
            val home = File(root, "root")
            if (home.isDirectory) { File(staging, "root").deleteRecursively(); if (!home.renameTo(File(staging, "root"))) { staging.deleteRecursively(); return if (installed) null else "The Steam base could not be put in place." } }
            if (root.exists() && !root.renameTo(old)) {
                File(staging, "root").takeIf { home.exists().not() && it.isDirectory && root.isDirectory }?.renameTo(home)
                staging.deleteRecursively(); return if (installed) null else "The Steam base could not be put in place."
            }
            if (!staging.renameTo(root)) { if (old.isDirectory) old.renameTo(root); return "The Steam base could not be put in place." }
            old.deleteRecursively()
            return if (baseInstalled(root)) null else "The Steam base is incomplete."
        } finally {
            if (url != null) archive.delete()
        }
    }

    /**
     * Ends every process of a Steam client session (Steam, its helpers, the hidden display). They run
     * under the app's own user, so they are found by command line and ended directly; ending only the
     * starter would leave them running in the background.
     */
    fun stopAll(context: Context) {
        SteamNames.stop()
        val root = guestRoot(context)
        val found = ArrayList<Int>()
        File("/proc").listFiles()?.forEach { d ->
            val pid = d.name.toIntOrNull() ?: return@forEach
            if (pid == android.os.Process.myPid()) return@forEach
            try {
                val cmd = File(d, "cmdline").readBytes().toString(Charsets.UTF_8).replace('\u0000', ' ')
                if (cmd.startsWith("Xvfb :77 ") || cmd.contains("/Steam/steamrtarm64/") || cmd.contains("bannerlator-steamclient") ||
                    SteamNoProot.owns(root, pid)) found.add(pid)
            } catch (_: Exception) {}
        }
        found.forEach { try { android.os.Process.sendSignal(it, 15) } catch (_: Exception) {} }
        if (found.isEmpty()) return
        for (i in 0 until 20) {
            if (found.none { File("/proc/$it").exists() }) return
            try { Thread.sleep(100) } catch (_: InterruptedException) { break }
        }
        found.forEach { try { android.os.Process.killProcess(it) } catch (_: Exception) {} }
        try { Thread.sleep(200) } catch (_: InterruptedException) {}
    }

    /** What the last start put in the client's library (see [SteamLibrarySync]). */
    @Volatile var library: SteamLibrarySync.Result? = null

    fun start(context: Context, port: Int, log: (String) -> Unit = {}): Process {
        stopAll(context)
        val root = guestRoot(context)
        val lib = SteamLibrarySync.sync(context, root, log)
        library = lib
        val runtimeDir = File(context.cacheDir, "steamclient-rt").apply { mkdirs() }
        val guest = listOf(
            "/usr/bin/env", "-i",
            "HOME=/root", "USER=root", "LOGNAME=root", "PATH=/usr/local/bin:/usr/bin:/bin", "LANG=C.UTF-8", "TERM=dumb",
            "XDG_DATA_HOME=/root/.local/share", "TMPDIR=/tmp",
            "BL_LIBRARY_SPACE=" + com.winlator.star.linux.LinuxSteamLibrary.GUEST_ROOT_SD,
            "BLSTEAM_PORT=$port", "BLSTEAM_LOG=/root/steamclient-bridge.log", "BLSTEAM_CRASHLOG=1",
            "/bin/bash", "/usr/local/bin/bannerlator-steamclient",
        )
        noProot = wantsNoProot(context, root)
        log(if (noProot) "starting without proot" else "starting through proot")
        val host = File(root, HOST)
        val uid = android.os.Process.myUid()
        val cmd = ArrayList<String>()
        cmd += listOf(File(host, "proot").path, "--kill-on-exit", "-i", "$uid:$uid", "-r", root.path, "-w", "/root")
        val binds = ArrayList<String>()
        fun bind(spec: String) { cmd += "-b"; cmd += spec; binds += spec }
        bind("/dev"); bind("/proc"); bind("/sys")
        bind("/dev/urandom:/dev/random"); bind("/proc/self/fd:/dev/fd")
        bind("/proc/self/fd/0:/dev/stdin"); bind("/proc/self/fd/1:/dev/stdout"); bind("/proc/self/fd/2:/dev/stderr")
        bind(File(root, "etc/bannerlator/empty").path + ":/sys/fs/selinux")
        bind(context.cacheDir.path); bind(runtimeDir.path)
        Environment.getExternalStorageDirectory().takeIf { it.isDirectory }?.let { bind(it.path) }
        bind(File(context.cacheDir, "shm").apply { mkdirs() }.path + ":/dev/shm")
        // Android denies apps these; glibc and Steam read them at start. An empty PCI list is the true
        // answer from in here, and keeps libpci from ending the process that asks.
        val fakeProc = File(root, "etc/bannerlator/proc").apply { mkdirs() }
        try { File(fakeProc, "pci_devices").createNewFile() } catch (e: Exception) { }
        for ((name, path) in listOf("stat" to "/proc/stat", "version" to "/proc/version", "loadavg" to "/proc/loadavg", "uptime" to "/proc/uptime",
            "vmstat" to "/proc/vmstat", "pci_devices" to "/proc/bus/pci/devices", "cap_last_cap" to "/proc/sys/kernel/cap_last_cap",
            "overflowuid" to "/proc/sys/kernel/overflowuid", "overflowgid" to "/proc/sys/kernel/overflowgid")) {
            val fake = File(fakeProc, name)
            if (fake.isFile && !File(path).canRead()) bind(fake.path + ":" + path)
        }
        lib.binds.forEach { bind(it) }
        if (noProot) return startDirect(context, root, guest, binds)
        cmd += guest
        val pb = ProcessBuilder(cmd).directory(root).redirectErrorStream(true)
        pb.environment().apply {
            put("PROOT_LOADER", File(host, "loader").path)
            put("PROOT_TMP_DIR", context.cacheDir.path)
            put("LD_LIBRARY_PATH", host.path)
        }
        pb.redirectOutput(File(context.cacheDir, "steamclient-proot.log"))
        return pb.start()
    }

    private fun startDirect(context: Context, root: File, guest: List<String>, binds: List<String>): Process {
        // The library leaves Android's /dev, /proc and /sys alone by itself and puts /dev/shm in the base's
        // tmp/shm. Naming /dev here would send /dev/shm to Android, which has none.
        val own = setOf("/dev", "/proc", "/sys", "/dev/random", "/dev/fd", "/dev/stdin", "/dev/stdout", "/dev/stderr", "/dev/shm")
        val mounts = binds.filter { it.substringAfter(':') !in own }
        val split = guest.indexOf("/bin/bash")
        val program = listOf("/usr/bin/bash") + guest.drop(split + 1)
        SteamNames.start(root)
        val pb = ProcessBuilder(SteamNoProot.command(root, program)).directory(File(root, "root")).redirectErrorStream(true)
        pb.environment().apply {
            clear()
            guest.subList(2, split).forEach { put(it.substringBefore('='), it.substringAfter('=')) }
            putAll(SteamNoProot.environment(root, program.first(), mounts))
        }
        pb.redirectOutput(File(context.cacheDir, "steamclient-proot.log"))
        return pb.start()
    }

    /** The newest progress line of the session script ("== STEP hh:mm:ss text"), for the status text. */
    fun lastStep(context: Context): String? = try {
        sessionLog(context).takeIf { it.isFile }?.readLines()?.lastOrNull { it.startsWith("== ") }
            ?.removePrefix("== STEP ")?.removePrefix("== ")?.replace(Regex("^\\d\\d:\\d\\d:\\d\\d "), "")
    } catch (e: Exception) { null }
}
