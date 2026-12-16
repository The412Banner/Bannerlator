package com.K1rAQu.Machlator

import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.IBinder
import android.util.Log
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

/**
 * EXPERIMENTAL (branch experimental/steam): Steam for games that use Valve's Steamworks (their own libsteam_api).
 *
 *  - [SteamRuntime]: Valve's Steam client for Android, downloaded by the player from Valve's server after signing in
 *    to Steam in the launcher (never in the APK), checked against the SHA-256 Valve's manifest names, kept in
 *    files/steam/runtime/<version>/, updated and removed from the Steam settings window.
 *  - [SteamHostService] (process ":steam", libmlr_steamhost.so): that client signed in with the launcher's own Steam
 *    session. A crash there takes neither the launcher nor the game down.
 *  - [SteamHost]: starts and stops the host, reads its status, and readies it before a game started in "Steam" mode.
 *    The game process then loads the same client (runtime/frameworks/steam_bridge.cpp), which reaches the host on
 *    127.0.0.1. Whether the account owns the game is Steam's answer alone.
 */
object SteamRuntime {
    private const val TAG = "MLR_STEAM"
    fun root(ctx: Context) = File(ctx.filesDir, "steam")
    private fun runtimeDir(ctx: Context) = File(root(ctx), "runtime")
    private fun currentFile(ctx: Context) = File(runtimeDir(ctx), "current")

    /** The installed client's version, or null. */
    fun installedVersion(ctx: Context): String? {
        val v = runCatching { currentFile(ctx).readText().trim() }.getOrNull()?.takeIf { it.isNotEmpty() } ?: return null
        val dir = File(runtimeDir(ctx), v)
        return v.takeIf { SteamRuntimePackage.REQUIRED.all { File(dir, it).isFile } }
    }

    /** The folder of the installed client's libraries, or null. */
    fun libDir(ctx: Context): File? = installedVersion(ctx)?.let { File(runtimeDir(ctx), it) }

    @Volatile var busy: String? = null; private set
    @Volatile var lastError: String? = null; private set
    /** The newest package Valve's manifest named at the last look (null before one). */
    @Volatile var available: SteamRuntimePackage.Package? = null; private set
    @Volatile var progress = 0f; private set
    @Volatile var onChange: (() -> Unit)? = null

    private fun changed() { onChange?.invoke() }

    private fun fetchText(url: String): String {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 15000; c.readTimeout = 30000
        try {
            if (c.responseCode != 200) throw IllegalStateException("HTTP ${c.responseCode} for $url")
            return c.inputStream.bufferedReader().readText()
        } finally { c.disconnect() }
    }

    /** Reads Valve's manifest: what the newest client is. On a worker thread. */
    fun check(ctx: Context, then: (() -> Unit)? = null) {
        if (busy != null) return
        busy = tr("Looking at Valve's server…", "Смотрю сервер Valve…", "Дивлюся сервер Valve…"); lastError = null; changed()
        Thread({
            try {
                val p = SteamRuntimePackage.parse(fetchText(SteamRuntimePackage.CDN + SteamRuntimePackage.MANIFEST))
                    ?: throw IllegalStateException("Valve's manifest names no Android client")
                available = p
                Log.i(TAG, "steam runtime: Valve's manifest: client ${p.version}, ${p.size} bytes")
            } catch (e: Throwable) {
                lastError = e.message ?: e.toString()
                Log.w(TAG, "steam runtime: manifest: $e")
            }
            busy = null; changed()
            then?.invoke()
        }, "mlr-steam-runtime").start()
    }

    /** Downloads the newest client from Valve's server, checks it and unpacks it; the older one goes. */
    fun download(ctx: Context) {
        val app = ctx.applicationContext
        if (busy != null) return
        busy = tr("Downloading the Steam client from Valve…", "Скачиваю клиент Steam с сервера Valve…", "Завантажую клієнт Steam із сервера Valve…"); lastError = null; progress = 0f; changed()
        Thread({
            val zip = File(root(app), "download.zip")
            try {
                val p = available ?: SteamRuntimePackage.parse(fetchText(SteamRuntimePackage.CDN + SteamRuntimePackage.MANIFEST))
                    ?: throw IllegalStateException("Valve's manifest names no Android client")
                available = p
                root(app).mkdirs()
                val c = URL(p.url).openConnection() as HttpURLConnection
                c.connectTimeout = 15000; c.readTimeout = 60000
                try {
                    if (c.responseCode != 200) throw IllegalStateException("HTTP ${c.responseCode}")
                    c.inputStream.use { input ->
                        zip.outputStream().use { out ->
                            val buf = ByteArray(1 shl 16)
                            var done = 0L
                            var last = 0L
                            while (true) {
                                val n = input.read(buf)
                                if (n <= 0) break
                                out.write(buf, 0, n)
                                done += n
                                if (done > p.size) throw IllegalStateException("more data than the manifest says")
                                if (done - last > (256 shl 10)) { last = done; progress = done.toFloat() / p.size; changed() }
                            }
                        }
                    }
                } finally { c.disconnect() }
                busy = tr("Checking the download…", "Проверяю скачанное…", "Перевіряю завантажене…"); changed()
                if (!SteamRuntimePackage.verify(zip, p)) throw IllegalStateException("the download does not match Valve's checksum")
                val dir = File(runtimeDir(app), p.version)
                val names = SteamRuntimePackage.unpack(zip, dir)
                File(runtimeDir(app), "current.tmp").apply { writeText(p.version) }.renameTo(currentFile(app))
                runtimeDir(app).listFiles()?.filter { it.isDirectory && it.name != p.version }?.forEach { it.deleteRecursively() }
                Log.i(TAG, "steam runtime: client ${p.version} installed: ${names.joinToString()}")
            } catch (e: Throwable) {
                lastError = e.message ?: e.toString()
                Log.w(TAG, "steam runtime: download: $e")
            } finally {
                zip.delete()
            }
            busy = null; progress = 0f; changed()
        }, "mlr-steam-runtime").start()
    }

    fun remove(ctx: Context) {
        SteamHost.stop(ctx)
        runtimeDir(ctx).deleteRecursively()
        Log.i(TAG, "steam runtime: removed")
        changed()
    }
}

/** The JNI side of libmlr_steamhost.so (loaded in the ":steam" process only). */
object SteamHostJni {
    init { System.loadLibrary("mlr_steamhost") }
    @JvmStatic external fun run(libDir: String, home: String, caFile: String, account: String, token: String, steamId: Long,
                                appId: Int, statusPath: String, logPath: String): Int
    @JvmStatic external fun stop()
    @JvmStatic external fun setLog(logPath: String)
}

class SteamHostService : Service() {
    /** Nothing is called through it: the game's binding is what keeps this process alive (SteamHost.holdForGame). */
    private val binder = android.os.Binder()
    override fun onBind(intent: Intent?): IBinder = binder

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == SteamHost.ACTION_STOP) {
            if (worker?.isAlive == true) SteamHostJni.stop() else { stopSelf(); android.os.Process.killProcess(android.os.Process.myPid()) }
            return START_NOT_STICKY
        }
        if (worker?.isAlive == true) {
            // A game started while the host runs: from now on the host writes next to that game's log.
            intent?.getStringExtra(SteamHost.EXTRA_LOG_PATH)?.let { SteamHostJni.setLog(it) }
            return START_NOT_STICKY
        }
        val lib = intent?.getStringExtra(SteamHost.EXTRA_LIB_DIR) ?: return START_NOT_STICKY
        val account = intent.getStringExtra(SteamHost.EXTRA_ACCOUNT) ?: ""
        val token = intent.getStringExtra(SteamHost.EXTRA_TOKEN) ?: ""
        val steamId = intent.getLongExtra(SteamHost.EXTRA_STEAM_ID, 0L)
        val appId = intent.getIntExtra(SteamHost.EXTRA_APP_ID, 0)
        val log = intent.getStringExtra(SteamHost.EXTRA_LOG_PATH) ?: File(SteamHost.dir(this), "steam_host.log").path
        worker = Thread({
            val home = File(SteamRuntime.root(this), "home").apply { mkdirs() }
            val ca = File(home, "cacert.pem")
            runCatching { SteamHost.writeCaBundle(ca) }.onFailure { Log.w("MLR_STEAM", "steam host: CA bundle: $it") }
            val rc = runCatching {
                SteamHostJni.run(lib, home.path, ca.path, account, token, steamId, appId, SteamHost.statusFile(this).path, log)
            }.getOrElse { Log.e("MLR_STEAM", "steam host: $it"); -1 }
            Log.i("MLR_STEAM", "steam host ended: $rc")
            // The client cannot be unloaded: the process ends with it, and the next start is a fresh one.
            stopSelf()
            android.os.Process.killProcess(android.os.Process.myPid())
        }, "mlr-steam-host").apply { start() }
        return START_NOT_STICKY
    }

    private var worker: Thread? = null
}

object SteamHost {
    const val ACTION_STOP = "com.K1rAQu.Machlator.STEAM_HOST_STOP"
    const val EXTRA_LIB_DIR = "lib_dir"
    const val EXTRA_ACCOUNT = "account"
    const val EXTRA_TOKEN = "token"
    const val EXTRA_STEAM_ID = "steam_id"
    const val EXTRA_APP_ID = "app_id"
    const val EXTRA_LOG_PATH = "log_path"
    /** What the game process gets (GameActivity sets these before the runtime starts). */
    const val MASTER = "127.0.0.1:57343"
    const val SERVICE = "127.0.0.1:57344"

    fun dir(ctx: Context) = File(SteamRuntime.root(ctx), "host").apply { mkdirs() }
    fun statusFile(ctx: Context) = File(dir(ctx), "status")

    /** The host's status file as keys and values ("state": starting, signing_in, ready, login_failed, failed, stopped). */
    fun status(ctx: Context): Map<String, String> = runCatching {
        statusFile(ctx).readLines().mapNotNull { l -> l.indexOf('=').takeIf { it > 0 }?.let { l.substring(0, it) to l.substring(it + 1) } }.toMap()
    }.getOrDefault(emptyMap())

    /** Whether the host process lives (its pid in the status file is one of this app's processes). */
    fun alive(ctx: Context): Boolean {
        val pid = status(ctx)["pid"]?.toIntOrNull() ?: return false
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
        return am.runningAppProcesses?.any { it.pid == pid && it.processName.endsWith(":steam") } == true
    }

    fun ready(ctx: Context): Boolean = alive(ctx) && status(ctx)["state"] == "ready"

    /** A short line on the host for the launcher. */
    fun describe(ctx: Context): String {
        if (!alive(ctx)) return tr("Not running", "Не запущен", "Не запущено")
        val s = status(ctx)
        return when (s["state"]) {
            "starting" -> tr("Starting…", "Запускается…", "Запускається…")
            "signing_in" -> tr("Signing in to Steam…", "Вход в Steam…", "Вхід у Steam…")
            "ownership" -> tr("Signed in; asking Steam for the game's ticket…", "Вход выполнен; запрос билета игры у Steam…",
                "Вхід виконано; запит квитка гри в Steam…")
            "ready" -> tr("Signed in, ready for games", "Вход выполнен, готов для игр", "Вхід виконано, готовий для ігор")
            "reconnecting" -> tr("Connection lost, reconnecting…", "Связь потеряна, переподключение…", "Зв'язок втрачено, перепідключення…")
            "login_failed" -> tr("Steam refused the sign-in (${s["detail"]})", "Steam отказал во входе (${s["detail"]})",
                "Steam відмовив у вході (${s["detail"]})")
            "failed" -> tr("Failed: ${s["detail"]}", "Ошибка: ${s["detail"]}", "Помилка: ${s["detail"]}")
            "stopped" -> tr("Stopped", "Остановлен", "Зупинено")
            else -> s["state"] ?: "?"
        }
    }

    private fun credentials(ctx: Context): Pair<String, String>? {
        val p = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE)
        val a = p.getString("account", null) ?: return null
        val t = p.getString("token", null) ?: return null
        return a to t
    }

    fun signedIn(ctx: Context) = credentials(ctx) != null

    private const val KEY_AUTO_SIGN_IN = "auto_sign_in"

    /** Sign the host in when the app starts (user, 2026-12-10: on unless switched off in the Steam settings). */
    fun autoSignIn(ctx: Context): Boolean =
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).getBoolean(KEY_AUTO_SIGN_IN, true)

    fun setAutoSignIn(ctx: Context, on: Boolean) {
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).edit().putBoolean(KEY_AUTO_SIGN_IN, on).apply()
        Log.i("MLR_STEAM", "steam host: sign in when the app starts: $on")
    }

    /**
     * The app has started: with a Steam sign-in, a downloaded client and the switch on, the host signs in now, so a
     * game started with Steam finds it ready. Nothing when any of these is missing or the host already runs.
     */
    fun startWithApp(ctx: Context) {
        if (!autoSignIn(ctx) || !signedIn(ctx) || SteamRuntime.installedVersion(ctx) == null) return
        runCatching {
            if (alive(ctx)) return
            start(ctx, 0, null)?.let { Log.w("MLR_STEAM", "steam host: sign in with the app: $it") }
                ?: Log.i("MLR_STEAM", "steam host: signing in with the app")
        }.onFailure { Log.w("MLR_STEAM", "steam host: sign in with the app: $it") }
    }

    /**
     * The online status friends see while the host is signed in (chosen in the store): Steam's EPersonaState.
     * Kept in the launcher's Steam preferences and in the file "persona" next to the host's status, which the host
     * reads when it signs in and once a second after that (a change applies while a game runs).
     */
    class Persona(val state: Int, val en: String, val ru: String) { val label: String get() = tr(en, ru, en) }
    val PERSONAS = listOf(
        Persona(1, "Online", "В сети"),
        Persona(3, "Away", "Нет на месте"),
        Persona(2, "Do not disturb", "Не беспокоить"),
        Persona(7, "Invisible", "Невидимка"),
        Persona(0, "Offline", "Не в сети"),
    )
    private const val KEY_PERSONA = "persona_state"

    fun personaState(ctx: Context): Int {
        val v = ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).getInt(KEY_PERSONA, 1)
        return if (PERSONAS.any { it.state == v }) v else 1
    }

    fun persona(ctx: Context): Persona = PERSONAS.first { it.state == personaState(ctx) }

    fun setPersonaState(ctx: Context, state: Int) {
        if (PERSONAS.none { it.state == state }) return
        ctx.getSharedPreferences("machlator_steam", Context.MODE_PRIVATE).edit().putInt(KEY_PERSONA, state).apply()
        writePersonaFile(ctx, state)
        Log.i("MLR_STEAM", "steam host: online status $state")
    }

    private fun writePersonaFile(ctx: Context, state: Int) {
        runCatching {
            val f = File(dir(ctx), "persona")
            val tmp = File(dir(ctx), "persona.tmp")
            tmp.writeText(state.toString())
            if (!tmp.renameTo(f)) { f.delete(); tmp.renameTo(f) }
        }.onFailure { Log.w("MLR_STEAM", "steam host: persona file: $it") }
    }

    /**
     * Starts the host for [appId] (0: none in particular). Returns null when it was started (or already runs), else why
     * it cannot be: no client downloaded, not signed in to Steam.
     */
    fun start(ctx: Context, appId: Int, logPath: String?): String? {
        val lib = SteamRuntime.libDir(ctx) ?: return tr("The Steam client is not downloaded (Steam settings in the store).",
            "Клиент Steam не скачан (настройки Steam в магазине).",
            "Клієнт Steam не завантажено (налаштування Steam у магазині).")
        val (account, token) = credentials(ctx) ?: return tr("Not signed in to Steam.", "Нет входа в Steam.", "Немає входу в Steam.")
        val steamId = SteamRuntimePackage.jwtSubject(token)?.toLongOrNull() ?: 0L
        if (alive(ctx)) {
            // Started with the app (its log is in the app's private files): what it wrote so far goes next to the
            // game's log, and the host carries on writing there.
            if (logPath != null) {
                runCatching {
                    val own = File(dir(ctx), "steam_host.log")
                    if (own.isFile) {
                        val bytes = own.readBytes()
                        val keep = 64 * 1024
                        File(logPath).writeBytes(if (bytes.size > keep) bytes.copyOfRange(bytes.size - keep, bytes.size) else bytes)
                    }
                    ctx.startService(Intent(ctx, SteamHostService::class.java).putExtra(EXTRA_LOG_PATH, logPath))
                }.onFailure { Log.w("MLR_STEAM", "steam host: log next to the game's: $it") }
            }
            return null
        }
        statusFile(ctx).delete()
        writePersonaFile(ctx, personaState(ctx))
        ctx.startService(Intent(ctx, SteamHostService::class.java)
            .putExtra(EXTRA_LIB_DIR, lib.path).putExtra(EXTRA_ACCOUNT, account).putExtra(EXTRA_TOKEN, token)
            .putExtra(EXTRA_STEAM_ID, steamId).putExtra(EXTRA_APP_ID, appId).apply { logPath?.let { putExtra(EXTRA_LOG_PATH, it) } })
        Log.i("MLR_STEAM", "steam host: started for app $appId")
        return null
    }

    private var gameHold: android.content.ServiceConnection? = null

    /**
     * Called in the game's process once the host is ready: the host is then as important to the system as the game on
     * screen. A host that is only a started service is among the first processes the system ends or freezes when memory
     * runs short, and Valve's client inside the game answers a lost host by ending the game ("fatal stalled
     * cross-thread pipe (pipe is disconnected)": Civilization VI, 0.2.97, 2026-12-10, while a map was loading).
     * No BIND_AUTO_CREATE: a new host process could not take over the old one's pipe. [onLost] runs on the main thread.
     */
    @Synchronized
    fun holdForGame(ctx: Context, onLost: () -> Unit): Boolean {
        val app = ctx.applicationContext
        gameHold?.let { old -> runCatching { app.unbindService(old) } }
        val c = object : android.content.ServiceConnection {
            override fun onServiceConnected(name: android.content.ComponentName?, service: IBinder?) {}
            override fun onServiceDisconnected(name: android.content.ComponentName?) = onLost()
        }
        gameHold = c
        return runCatching {
            app.bindService(Intent(app, SteamHostService::class.java), c, Context.BIND_IMPORTANT or Context.BIND_ABOVE_CLIENT)
        }.onFailure { Log.w("MLR_STEAM", "steam host: hold for the game: $it") }.getOrDefault(false)
    }

    fun stop(ctx: Context) {
        if (!alive(ctx)) return
        runCatching { ctx.startService(Intent(ctx, SteamHostService::class.java).setAction(ACTION_STOP)) }
    }

    /** The player signed out of Steam: the host, signed in with the same account, goes too (also one still starting,
     *  whose status file does not name its process yet). */
    fun signOut(ctx: Context) {
        val am = ctx.getSystemService(Context.ACTIVITY_SERVICE) as android.app.ActivityManager
        val running = runCatching { am.runningAppProcesses?.any { it.processName.endsWith(":steam") } == true }.getOrDefault(false)
        if (!running && !alive(ctx)) return
        Log.i("MLR_STEAM", "steam host: signed out with the store")
        runCatching { ctx.startService(Intent(ctx, SteamHostService::class.java).setAction(ACTION_STOP)) }
            .onFailure { Log.w("MLR_STEAM", "steam host: stop at sign-out: $it") }
    }

    /**
     * Waits (off the UI thread) until the host is ready or has failed, at most [timeoutMs]. Returns null when ready,
     * else the host's own words on why not.
     */
    fun waitReady(ctx: Context, timeoutMs: Long, skipped: () -> Boolean = { false }, onStage: ((String) -> Unit)? = null): String? {
        val until = System.currentTimeMillis() + timeoutMs
        var seenAlive = false
        var last = ""
        while (System.currentTimeMillis() < until) {
            if (skipped()) return tr("Skipped.", "Пропущено.", "Пропущено.")
            val s = status(ctx)
            val alive = alive(ctx)
            if (alive) seenAlive = true
            when (s["state"]) {
                "ready" -> if (alive) return null
                "failed", "login_failed", "stopped" -> return describe(ctx)
            }
            if (seenAlive && !alive) return tr("The Steam host stopped.", "Хост Steam остановился.", "Хост Steam зупинився.")
            // The stage for the game's screen; the host process itself takes a moment to appear.
            val stage = if (!alive) tr("starting the Steam client…", "запуск клиента Steam…", "запуск клієнта Steam…") else describe(ctx)
            if (onStage != null) { onStage(stage); last = stage }
            Thread.sleep(300)
        }
        return tr("The Steam host did not get ready in time (last: $last).", "Хост Steam не успел подготовиться (последний этап: $last).",
            "Хост Steam не встиг підготуватися (останній етап: $last).")
    }

    /** The phone's trusted certificate authorities in one PEM file, for the client's HTTPS. */
    fun writeCaBundle(dest: File) {
        val dirs = listOf(File("/apex/com.android.conscrypt/cacerts"), File("/system/etc/security/cacerts"))
        val src = dirs.firstOrNull { it.isDirectory && (it.list()?.isNotEmpty() == true) } ?: return
        val tmp = File(dest.path + ".tmp")
        tmp.bufferedWriter().use { w ->
            for (f in src.listFiles().orEmpty().sortedBy { it.name }) {
                val text = runCatching { f.readText() }.getOrNull() ?: continue
                val a = text.indexOf("-----BEGIN CERTIFICATE-----")
                val b = text.indexOf("-----END CERTIFICATE-----")
                if (a >= 0 && b > a) { w.write(text.substring(a, b + 25)); w.write("\n") }
            }
        }
        tmp.renameTo(dest)
    }
}
