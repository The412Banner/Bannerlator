package com.winlator.star.steamclient

import android.content.Context
import android.os.Environment
import com.winlator.star.linux.LinuxRuntime
import com.winlator.star.linux.LinuxRuntimeInstaller
import java.io.File

/**
 * Gets Valve's Linux Steam running for [SteamClientActivity] inside the app's Linux runtime
 * (linux/LinuxRuntime: glibc rootfs + proot). Everything is fetched on first use: the runtime
 * from the app's catalog, Steam itself from Valve's servers by the runtime's own
 * bannerlator-steam-install. The bridge library, the hidden X display and the start script ride
 * in the apk (assets/linuxfs) and are copied into the runtime before every start.
 */
object SteamRuntime {
    private const val SESSION_LOG = "root/steamclient-session.log"
    private val STAGED = listOf(
        Triple("linuxfs/libblsteamhook.so", "usr/local/lib/libblsteamhook.so", false),
        Triple("linuxfs/usr/bin/Xvfb", "usr/bin/Xvfb", true),
        Triple("linuxfs/usr/local/bin/bannerlator-steamclient", "usr/local/bin/bannerlator-steamclient", true),
        Triple("linuxfs/usr/local/bin/bannerlator-steam-install", "usr/local/bin/bannerlator-steam-install", true),
    )

    fun guestRoot(context: Context): File = LinuxRuntime.rootDir(context)
    fun sessionLog(context: Context) = File(guestRoot(context), SESSION_LOG)

    /** Blocking; call off the main thread. Returns null when ready, or what went wrong. */
    fun prepare(context: Context, status: (String) -> Unit): String? {
        try {
            LinuxRuntimeInstaller.recoverInterruptedSwap(context)
            if (!LinuxRuntime.isInstalled(context)) {
                status("Getting the Linux runtime…")
                val release = LinuxRuntimeInstaller.fetchRelease() ?: return "Could not reach the download list for the Linux runtime."
                val ok = LinuxRuntimeInstaller.install(context, release) { stage, pct ->
                    status("Linux runtime: $stage" + if (pct in 0..100) " $pct%" else "")
                }
                if (!ok || !LinuxRuntime.isInstalled(context)) return "The Linux runtime could not be installed."
            }
            val root = guestRoot(context)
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
            LinuxRuntime.writeAccounts(context)
            File(context.cacheDir, "shm").apply { deleteRecursively(); mkdirs() }
            File(root, "tmp").mkdirs()
            sessionLog(context).delete()
            return null
        } catch (e: Exception) {
            return "Setting up Steam failed: ${e.message}"
        }
    }

    /**
     * Ends every process of a Steam client session (Steam, its helpers, the hidden display). They run
     * under the app's own user, so they are found by command line and ended directly; ending only the
     * starter would leave them running in the background.
     */
    fun stopAll() {
        val found = ArrayList<Int>()
        File("/proc").listFiles()?.forEach { d ->
            val pid = d.name.toIntOrNull() ?: return@forEach
            if (pid == android.os.Process.myPid()) return@forEach
            try {
                val cmd = File(d, "cmdline").readBytes().toString(Charsets.UTF_8).replace('\u0000', ' ')
                if (cmd.startsWith("Xvfb :77 ") || cmd.contains("/Steam/steamrtarm64/") || cmd.contains("bannerlator-steamclient")) found.add(pid)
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

    fun start(context: Context, port: Int): Process {
        stopAll()
        val root = guestRoot(context)
        val runtimeDir = File(context.cacheDir, "steamclient-rt").apply { mkdirs() }
        val guest = listOf(
            "/usr/bin/env", "-i",
            "HOME=/root", "USER=root", "LOGNAME=root", "PATH=/usr/local/bin:/usr/bin:/bin", "LANG=C.UTF-8", "TERM=dumb",
            "XDG_DATA_HOME=/root/.local/share", "TMPDIR=/tmp",
            "BLSTEAM_PORT=$port", "BLSTEAM_LOG=/root/steamclient-bridge.log", "BLSTEAM_CRASHLOG=1",
            "/bin/bash", "/usr/local/bin/bannerlator-steamclient",
        )
        val cmd = LinuxRuntime.command(context, null, runtimeDir, Environment.getExternalStorageDirectory(), null, guest)
        val pb = ProcessBuilder(cmd).directory(root).redirectErrorStream(true)
        pb.environment().apply {
            put("PROOT_LOADER", LinuxRuntime.prootLoader(context).path)
            put("PROOT_TMP_DIR", context.cacheDir.path)
            put("LD_LIBRARY_PATH", LinuxRuntime.prootLibraryPath(context))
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
