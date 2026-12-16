package com.K1rAQu.Machlator

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.net.wifi.WifiManager
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import java.util.Locale

/**
 * EXPERIMENTAL (branch experimental/steam): keeps the downloads from the stores going while the launcher is not in
 * front or the screen is off. A foreground service of the "data sync" kind with a notification that shows the
 * download at work and lets it be paused; it holds the processor and Wi-Fi awake for as long as it lives, and it
 * lives only while a download is at work or waits its turn ([StoreJob]). The downloads themselves are not here: this
 * only tells the system that the process is doing something the player asked for.
 *
 * Android 15 and later give such a service six hours a day: when they run out ([onTimeout]) the download is paused
 * with that said, and continues from the same place when the player says so.
 */
class DownloadService : Service() {
    private val main = Handler(Looper.getMainLooper())
    private var wake: PowerManager.WakeLock? = null
    private var wifi: WifiManager.WifiLock? = null
    private var foreground = false
    private val tick = object : Runnable {
        override fun run() {
            if (!wanted()) { finish(); return }
            holdLocks(working())
            runCatching { (getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager).notify(NOTIFICATION_ID, build()) }
            main.postDelayed(this, 1000)
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        StoreLog.init(this)
        if (intent?.action == ACTION_PAUSE) {
            for (j in StoreJob.jobs) StoreJob.pause(this, j)
            // The worker ends the running one as paused; the tick then finds nothing wanted and stops the service.
        }
        try {
            L10n.load(this)
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            nm.createNotificationChannel(NotificationChannel(CHANNEL_ID, tr("Downloads", "Загрузки", "Завантаження"), NotificationManager.IMPORTANCE_LOW).apply { setShowBadge(false) })
            startForeground(NOTIFICATION_ID, build(), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
            foreground = true
        } catch (e: Exception) {
            // Not allowed here and now (started from the background, or the day's time is used up): the download goes on
            // for as long as the system lets the process live, as it did before this service existed.
            StoreLog.i(TAG, "startForeground refused: $e")
            stopSelf()
            return START_NOT_STICKY
        }
        holdLocks(working())
        main.removeCallbacks(tick)
        main.postDelayed(tick, 1000)
        // Not restarted after the process was killed: the downloads come back paused and wait for the player.
        return START_NOT_STICKY
    }

    /** Android 15+: the day's time for this kind of service has run out. The download is paused, not lost. */
    override fun onTimeout(startId: Int, fgsType: Int) {
        StoreLog.i(TAG, "the system's daily limit for background downloads is reached")
        StoreJob.pauseAll(this, tr("Android's daily limit for downloading in the background is reached. Open the launcher and continue: " +
            "with the launcher in front there is no limit.",
            "Исчерпан дневной лимит Android на загрузку в фоне. Откройте лаунчер и продолжите: при открытом лаунчере лимита нет.",
            "Вичерпано денний ліміт Android на завантаження у фоні. Відкрийте лаунчер і продовжте: при відкритому лаунчері " +
            "ліміту немає."))
        finish()
    }

    /**
     * The processor and Wi-Fi are held awake only while a download is at work; while downloads only wait (for Wi-Fi,
     * for the servers) the service stays, so the process lives to continue them, but lets the phone sleep.
     */
    private fun holdLocks(on: Boolean) {
        if (on && wake == null) runCatching {
            wake = (getSystemService(Context.POWER_SERVICE) as PowerManager).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "machlator:download").apply {
                setReferenceCounted(false)
                acquire(MAX_HOLD_MS)
            }
            @Suppress("DEPRECATION")
            wifi = (applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager).createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "machlator:download").apply {
                setReferenceCounted(false)
                acquire()
            }
        }.onFailure { StoreLog.i(TAG, "wake locks: $it") }
        if (!on && wake != null) {
            runCatching { wake?.release() }
            runCatching { wifi?.release() }
            wake = null; wifi = null
        }
    }

    private fun finish() {
        main.removeCallbacks(tick)
        runCatching { wake?.release() }
        runCatching { wifi?.release() }
        wake = null; wifi = null
        if (foreground) runCatching { stopForeground(STOP_FOREGROUND_REMOVE) }
        foreground = false
        stopSelf()
    }

    override fun onDestroy() {
        main.removeCallbacks(tick)
        runCatching { wake?.release() }
        runCatching { wifi?.release() }
        super.onDestroy()
    }

    private fun build(): Notification {
        val jobs = StoreJob.jobs
        val job = StoreJob.active ?: jobs.firstOrNull { it.state == StoreJob.State.QUEUED }
        val shown = job ?: jobs.firstOrNull { it.waitWifi || it.retryAt != 0L }
        val percent = ((job?.share ?: 0f) * 100).toInt()
        val waiting = jobs.count { it.state == StoreJob.State.QUEUED }
        val text = when {
            job == null -> jobs.firstOrNull { it.waitWifi }?.let { tr("Waiting for Wi‑Fi", "Ждёт Wi‑Fi", "Чекає Wi‑Fi") }
                ?: jobs.firstOrNull { it.retryAt != 0L }?.let { tr("Waiting for the store's servers", "Ждёт серверы магазина",
                    "Чекає сервери магазину") }
                ?: tr("Finishing…", "Завершаю…", "Завершую…")
            job.note != null -> job.note ?: ""
            job.state == StoreJob.State.PREPARING || job.state == StoreJob.State.QUEUED -> tr("Reading the file lists…", "Читаю списки файлов…",
                "Читаю списки файлів…")
            job.phase == StoreDownload.PHASE_VERIFY -> tr("Checking the files: $percent%", "Проверка файлов: $percent%", "Перевірка файлів: $percent%")
            job.phase == StoreDownload.PHASE_ADOPT -> tr("Checking already downloaded files: ${job.checkDone} of ${job.checkTotal}", "Проверяю уже скачанные файлы: ${job.checkDone} из ${job.checkTotal}",
                "Перевіряю вже завантажені файли: ${job.checkDone} із ${job.checkTotal}")
            else -> "$percent%" + (if (job.speed > 0) String.format(Locale.US, " · %.1f", job.speed / (1024.0 * 1024)) + tr(" MB/s", " МБ/с", " МБ/с") else "") +
                (if (waiting > 0 && job.state == StoreJob.State.RUNNING) tr(" · $waiting more waiting", " · в очереди ещё $waiting",
                    " · у черзі ще $waiting") else "")
        }
        val open = PendingIntent.getActivity(this, 0,
            Intent(this, LibraryActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP).putExtra(LibraryActivity.EXTRA_DOWNLOADS, true),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        val pause = PendingIntent.getService(this, 1, Intent(this, DownloadService::class.java).setAction(ACTION_PAUSE),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        return Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(shown?.name ?: "Machlator")
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setProgress(100, percent, job == null || job.total <= 0)
            .setContentIntent(open)
            .addAction(Notification.Action.Builder(null as android.graphics.drawable.Icon?, tr("Pause", "Пауза", "Пауза"), pause).build())
            .build()
    }

    companion object {
        private const val TAG = "MLR_STORE"
        private const val CHANNEL_ID = "machlator_downloads"
        private const val NOTIFICATION_ID = 2078
        private const val ACTION_PAUSE = "com.K1rAQu.Machlator.PAUSE_DOWNLOADS"
        private const val MAX_HOLD_MS = 12L * 60 * 60 * 1000

        /** Whether any download is at work or waits its turn. */
        fun working(): Boolean = StoreJob.jobs.any { it.state == StoreJob.State.RUNNING || it.state == StoreJob.State.PREPARING || it.state == StoreJob.State.QUEUED }

        /** Whether the service is needed: a download at work, or one that goes on by itself (after Wi-Fi, after the servers). */
        fun wanted(): Boolean = working() || StoreJob.jobs.any { it.state == StoreJob.State.PAUSED && (it.waitWifi || it.retryAt != 0L) }

        /** Called when the downloads change: starts the service when one is at work and it does not run yet. */
        fun sync(ctx: Context) {
            if (!wanted()) return  // a running service notices by itself and stops
            try {
                ctx.startForegroundService(Intent(ctx, DownloadService::class.java))
            } catch (e: Exception) {
                // From the background the system may refuse; the download itself is not affected.
                StoreLog.i(TAG, "the download service could not be started: $e")
            }
        }
    }
}
