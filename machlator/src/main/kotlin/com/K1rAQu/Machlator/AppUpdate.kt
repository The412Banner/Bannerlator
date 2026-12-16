package com.K1rAQu.Machlator

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.pm.PackageInfo
import android.content.pm.PackageInstaller
import android.content.pm.PackageManager
import android.os.SystemClock
import android.util.Log
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.net.HttpURLConnection
import java.net.URL

/**
 * The launcher's own update (Settings, "Version and updates"): asks GitHub for the newest release of the chosen channel
 * (releases only, or test builds too: GitHub's pre-releases), downloads its APK, checks it (GitHub's SHA-256, this
 * app's package name and signing key, a newer version) and hands it to Android's package installer, which asks the
 * player. Nothing is downloaded or installed without a tap; the only request made without one is the check when the
 * settings are opened, at most once an hour.
 */
object AppUpdate {
    private const val TAG = "MLR_Update"
    private const val LATEST = "https://api.github.com/repos/${AppRelease.REPO}/releases/latest"
    /** The newest releases of every kind (GitHub's /releases/latest never names a pre-release). */
    private const val ALL = "https://api.github.com/repos/${AppRelease.REPO}/releases?per_page=30"
    const val RELEASES_PAGE = "https://github.com/${AppRelease.REPO}/releases"
    private const val STALE_MS = 3600_000L
    private const val KEY_TEST_BUILDS = "update_test_builds"

    enum class State { IDLE, CHECKING, DOWNLOADING, VERIFYING, INSTALLING }

    @Volatile var state = State.IDLE; private set
    /** The latest release GitHub named (null before the first answer). */
    @Volatile var latest: AppRelease? = null; private set
    @Volatile var error: String? = null; private set
    /** 0..1 of the download. */
    @Volatile var share = 0f; private set
    /** The checked APK of [latest], waiting for the installer. */
    @Volatile private var apk: File? = null
    @Volatile private var checkedAt = 0L
    /** Wall-clock time of the last answer from GitHub (0 before the first), for "checked at" on the page. */
    @Volatile var checkedWall = 0L; private set
    /** The settings page while it is on the screen; called on any thread. */
    @Volatile var onChange: (() -> Unit)? = null

    val ready: Boolean get() = apk != null

    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    /** Whether test builds (GitHub's pre-releases) are offered too. Off by default. */
    fun testBuilds(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_TEST_BUILDS, false)

    /**
     * Turns test builds on or off and asks GitHub again for the channel's newest release. False (nothing changed) while
     * a check, a download or an installation is at work: what it works on belongs to the other channel.
     */
    @Synchronized
    fun setTestBuilds(ctx: Context, on: Boolean): Boolean {
        if (state != State.IDLE) return false
        if (testBuilds(ctx) == on) return true
        prefs(ctx).edit().putBoolean(KEY_TEST_BUILDS, on).apply()
        Log.i(TAG, "test builds ${if (on) "on" else "off"}")
        // The answer and any download were of the other channel; check() empties the folder of a release it no longer names.
        latest = null
        apk = null
        error = null
        checkedAt = 0L
        check(ctx)
        return true
    }

    fun installed(ctx: Context): String =
        runCatching { ctx.packageManager.getPackageInfo(ctx.packageName, 0).versionName }.getOrNull() ?: "?"

    /** Which APK of a release is this copy's, by its package name ([AppRelease.VARIANTS]); null when none is. */
    // Bannerlator: never inside the host app. Its package names (com.tencent.ig, com.ludashi.benchmark) are also
    // Machlator variants, and Bannerlator updates itself.
    private fun variant(ctx: Context): String? = if (BannerlatorHost.EMBEDDED) null else AppRelease.VARIANTS[ctx.packageName]

    /** Whether the releases are for this copy of the app at all. */
    fun supported(ctx: Context): Boolean = variant(ctx) != null

    fun available(ctx: Context): Boolean = latest?.let { AppRelease.newer(it.version, installed(ctx)) } ?: false

    private fun dir(ctx: Context) = File(ctx.cacheDir, "update")

    private fun set(s: State) {
        state = s
        onChange?.invoke()
    }

    /** Takes the one place for work; false when something is at work already. */
    @Synchronized
    private fun begin(s: State): Boolean {
        if (state != State.IDLE) return false
        error = null
        state = s
        return true
    }

    /** Runs [block] on a worker; [after] follows a block that did not fail, when the place for work is free again. */
    private fun work(s: State, what: String, after: () -> Unit = {}, block: () -> Unit) {
        if (!begin(s)) return
        onChange?.invoke()
        Thread({
            var ok = false
            try {
                block()
                ok = true
            } catch (e: Throwable) {
                Log.w(TAG, "$what: $e")
                error = if (e is java.net.UnknownHostException) tr("no connection to GitHub", "нет связи с GitHub", "немає зв'язку з GitHub")
                    else e.message ?: e.toString()
            }
            set(State.IDLE)
            if (ok) after()
        }, "mlr-update").start()
    }

    private fun open(url: String): HttpURLConnection {
        val c = URL(url).openConnection() as HttpURLConnection
        c.connectTimeout = 15000
        c.readTimeout = 30000
        c.setRequestProperty("User-Agent", "Machlator")
        return c
    }

    /** The check made by opening the settings: not again within an hour of the last answer. */
    fun checkIfStale(ctx: Context) {
        if (!supported(ctx) || (checkedAt != 0L && SystemClock.elapsedRealtime() - checkedAt < STALE_MS)) return
        check(ctx)
    }

    fun check(ctx: Context) {
        val app = ctx.applicationContext
        val tests = testBuilds(app)
        work(State.CHECKING, "check") {
            val c = open(if (tests) ALL else LATEST)
            c.setRequestProperty("Accept", "application/vnd.github+json")
            val text = try {
                when (val code = c.responseCode) {
                    200 -> c.inputStream.bufferedReader().use { it.readText() }
                    403, 429 -> throw IllegalStateException(tr("GitHub takes no more requests for now, try again later",
                        "GitHub временно не принимает запросы, попробуйте позже", "GitHub тимчасово не приймає запити, спробуйте пізніше"))
                    else -> throw IllegalStateException("GitHub: HTTP $code")
                }
            } finally {
                c.disconnect()
            }
            val objects = if (tests) JSONArray(text).let { a -> (0 until a.length()).map { a.getJSONObject(it) } }
                else listOf(JSONObject(text))
            val listed = objects.map { o ->
                val list = o.optJSONArray("assets") ?: JSONArray()
                val assets = (0 until list.length()).map { list.getJSONObject(it) }.map {
                    AppRelease.Asset(it.optString("name"), it.optString("browser_download_url"), it.optLong("size"), it.optString("digest"))
                }
                AppRelease.Listed(o.optString("tag_name"), assets, o.optBoolean("prerelease"), o.optBoolean("draft"),
                    o.optString("published_at"), o.optString("body"))
            }
            val r = AppRelease.pick(listed, tests, variant(app) ?: "") ?: throw IllegalStateException(
                tr("the latest release has no APK this app can check", "в последнем релизе нет APK, который можно проверить",
                    "в останньому релізі немає APK, який можна перевірити"))
            if (testBuilds(app) != tests) return@work  // the channel was changed while GitHub answered: its own check follows
            if (r.sha256 != latest?.sha256) {
                // Another release than the one downloaded, or the first answer: what lies there is of an older update.
                apk = null
                dir(app).deleteRecursively()
            }
            latest = r
            checkedAt = SystemClock.elapsedRealtime()
            checkedWall = System.currentTimeMillis()
            Log.i(TAG, "latest ${if (r.prerelease) "test build" else "release"} ${r.version} (${r.size} bytes), " +
                "test builds ${if (tests) "on" else "off"}, installed ${installed(app)}")
        }
    }

    /** Downloads and checks the latest release; [then] runs (on the worker) when the APK is ready to be installed. */
    fun download(ctx: Context, then: () -> Unit) {
        val app = ctx.applicationContext
        val r = latest ?: return
        share = 0f
        work(State.DOWNLOADING, "download", after = then) {
            val d = dir(app)
            d.deleteRecursively()
            if (!d.mkdirs()) throw IllegalStateException("cannot make $d")
            val part = File(d, "update.part")
            try {
                val c = open(r.url)
                try {
                    if (c.responseCode != 200) throw IllegalStateException("GitHub: HTTP ${c.responseCode}")
                    c.inputStream.use { input ->
                        part.outputStream().use { out ->
                            val buf = ByteArray(1 shl 16)
                            var done = 0L
                            var told = 0L
                            while (true) {
                                val n = input.read(buf)
                                if (n < 0) break
                                out.write(buf, 0, n)
                                done += n
                                if (done > r.size) throw IllegalStateException("more data than GitHub announced")
                                if (done - told > (256 shl 10)) {
                                    told = done
                                    share = done.toFloat() / r.size
                                    onChange?.invoke()
                                }
                            }
                        }
                    }
                } finally {
                    c.disconnect()
                }
                set(State.VERIFYING)
                verify(app, part, r)
                val f = File(d, "Machlator-${r.version}.apk")
                if (!part.renameTo(f)) throw IllegalStateException("cannot write $f")
                apk = f
                Log.i(TAG, "release ${r.version} downloaded and checked")
            } finally {
                part.delete()
            }
        }
    }

    private fun signers(p: PackageInfo?): Set<String> =
        p?.signingInfo?.apkContentsSigners.orEmpty().map { it.toCharsString() }.toSet()

    private fun verify(ctx: Context, f: File, r: AppRelease) {
        if (f.length() != r.size || SteamRuntimePackage.sha256(f) != r.sha256) throw IllegalStateException(
            tr("the download is damaged (its checksum differs from GitHub's)", "загрузка повреждена (контрольная сумма не совпала с GitHub)",
                "завантаження пошкоджене (контрольна сума не збіглася з GitHub)"))
        val pm = ctx.packageManager
        val theirs = pm.getPackageArchiveInfo(f.path, PackageManager.GET_SIGNING_CERTIFICATES)
        val ours = pm.getPackageInfo(ctx.packageName, PackageManager.GET_SIGNING_CERTIFICATES)
        if (theirs == null || theirs.packageName != ctx.packageName) throw IllegalStateException(
            tr("the file is not a Machlator APK", "файл не является APK Machlator", "файл не є APK Machlator"))
        if (signers(theirs).isEmpty() || signers(theirs) != signers(ours)) throw IllegalStateException(
            tr("the release is signed with another key than this copy: Android would refuse it",
                "релиз подписан другим ключом, чем эта копия: Android его не установит",
                "реліз підписаний іншим ключем, ніж ця копія: Android його не встановить"))
        if (theirs.longVersionCode <= ours.longVersionCode) throw IllegalStateException(
            tr("the release is not newer than this copy", "релиз не новее этой копии", "реліз не новіший за цю копію"))
    }

    /** Gives the downloaded APK to Android, which shows its own question; the app is closed by the installation. */
    fun install(ctx: Context) {
        val app = ctx.applicationContext
        val f = apk ?: return
        if (!begin(State.INSTALLING)) return
        onChange?.invoke()
        Thread({
            try {
                val pi = app.packageManager.packageInstaller
                // Sessions of earlier tries that the player left unanswered.
                for (s in pi.mySessions) runCatching { pi.abandonSession(s.sessionId) }
                val params = PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL)
                params.setAppPackageName(app.packageName)
                params.setSize(f.length())
                val id = pi.createSession(params)
                pi.openSession(id).use { s ->
                    s.openWrite("machlator.apk", 0, f.length()).use { out ->
                        f.inputStream().use { it.copyTo(out) }
                        s.fsync(out)
                    }
                    val done = PendingIntent.getBroadcast(app, id, Intent(app, AppUpdateReceiver::class.java),
                        PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE)  // the installer adds its extras
                    s.commit(done.intentSender)
                }
            } catch (e: Throwable) {
                Log.w(TAG, "install: $e")
                if (!f.isFile) apk = null  // the system emptied the cache: download again
                error = e.message ?: e.toString()
                set(State.IDLE)
            }
        }, "mlr-update").start()
    }

    /** The installer's answer ([AppUpdateReceiver]). */
    fun onInstaller(ctx: Context, intent: Intent) {
        val status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE)
        Log.i(TAG, "installer: status $status, ${intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE)}")
        when (status) {
            PackageInstaller.STATUS_PENDING_USER_ACTION -> {
                @Suppress("DEPRECATION")
                val ask = intent.getParcelableExtra<Intent>(Intent.EXTRA_INTENT)
                if (ask != null) runCatching { ctx.startActivity(ask.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)) }
                    .onFailure { error = it.message ?: it.toString() }
            }
            PackageInstaller.STATUS_SUCCESS, PackageInstaller.STATUS_FAILURE_ABORTED -> {}  // the player said no: the button stays
            else -> error = tr("Android did not install the update: ", "Android не установил обновление: ", "Android не встановив оновлення: ") +
                (intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE) ?: "$status")
        }
        // The question is Android's from here on; it can also be left without an answer, so the button works again.
        set(State.IDLE)
    }
}

/** Receives the package installer's answers for [AppUpdate.install]. */
class AppUpdateReceiver : BroadcastReceiver() {
    override fun onReceive(context: Context, intent: Intent) = AppUpdate.onInstaller(context, intent)
}
