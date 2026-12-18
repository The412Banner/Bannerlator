package com.winlator.star.macgames

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.PowerManager
import android.util.Log
import com.K1rAQu.Machlator.DmgInstallJob
import com.K1rAQu.Machlator.DmgInstaller

/**
 * Keeps a Mac game's disk image install (Machlator's [DmgInstallJob]) going while Bannerlator is in the background,
 * with a notification that shows how far it is, a Pause button, and the end (installed, paused or stopped).
 */
class MacInstallService : Service() {
    companion object {
        private const val TAG = "MacInstallService"
        private const val CHANNEL_ID = "mac_install"
        private const val NOTIFICATION_ID = 9300
        private const val DONE_ID = 9301
        private const val ACTION_PAUSE = "com.winlator.star.macgames.PAUSE"
        private const val EXTRA_TITLE = "title"

        /** Starts the notification for the install that has just begun (or goes on), named [title]. */
        @JvmStatic
        fun start(ctx: Context, title: String) {
            val i = Intent(ctx, MacInstallService::class.java).putExtra(EXTRA_TITLE, title)
            try {
                if (Build.VERSION.SDK_INT >= 26) ctx.startForegroundService(i) else ctx.startService(i)
            } catch (e: Exception) {
                Log.w(TAG, "could not start the install notification", e)
            }
        }
    }

    private val handler = Handler(Looper.getMainLooper())
    private var title = ""
    private var wake: PowerManager.WakeLock? = null
    private var seenRunning = false

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        val nm = getSystemService(NotificationManager::class.java)
        if (Build.VERSION.SDK_INT >= 26 && nm.getNotificationChannel(CHANNEL_ID) == null) {
            nm.createNotificationChannel(NotificationChannel(CHANNEL_ID, "Mac game installs", NotificationManager.IMPORTANCE_LOW))
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (intent?.action == ACTION_PAUSE) {
            DmgInstallJob.requestPause()
            return START_NOT_STICKY
        }
        intent?.getStringExtra(EXTRA_TITLE)?.let { title = it }
        val n = build(-1, -1, "Starting")
        if (Build.VERSION.SDK_INT >= 29) startForeground(NOTIFICATION_ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC)
        else startForeground(NOTIFICATION_ID, n)
        if (wake == null) {
            wake = (getSystemService(Context.POWER_SERVICE) as PowerManager)
                .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "Bannerlator:MacInstall").apply { setReferenceCounted(false); acquire(12 * 60 * 60 * 1000L) }
        }
        handler.removeCallbacks(tick)
        handler.post(tick)
        return START_NOT_STICKY
    }

    private val tick = object : Runnable {
        override fun run() {
            val job = DmgInstallJob
            if (job.running) {
                seenRunning = true
                val checking = job.phase == DmgInstaller.PHASE_VERIFY
                val what = when {
                    job.pausing -> "Pausing…"
                    checking -> "Checking the disk image"
                    else -> "Unpacking"
                }
                val pct = if (job.total > 0) (job.done * 100 / job.total).toInt() else -1
                val detail = if (job.total > 0) "$what · ${MacAdd.gib(job.done)} of ${MacAdd.gib(job.total)}" else what
                getSystemService(NotificationManager::class.java).notify(NOTIFICATION_ID, build(pct, 100, detail))
                handler.postDelayed(this, 1000)
                return
            }
            // A start a moment before the job: wait for it a few seconds.
            if (!seenRunning) {
                seenRunning = true
                handler.postDelayed(this, 3000)
                return
            }
            // How it ended, read from what is on disk (the library and the job's journal), not from the job's last
            // message, which the Games screen may already have taken.
            val ctx = this@MacInstallService
            val dest = job.dest?.absolutePath
            Thread {
                val installed = dest != null && runCatching {
                    com.K1rAQu.Machlator.GameLibrary.load(ctx).any { it.appDir == dest }
                }.getOrDefault(false)
                val pending = runCatching { job.installer(ctx).pending() }.getOrNull() != null
                handler.post {
                    finishWith(when {
                        installed -> "Installed: ready to play"
                        pending -> "Paused or stopped. Play on its card goes on from where it stopped."
                        else -> "The install did not finish."
                    })
                }
            }.start()
        }
    }

    private fun finishWith(text: String) {
        val nm = getSystemService(NotificationManager::class.java)
        nm.notify(DONE_ID, Notification.Builder(this, CHANNEL_ID).setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setContentTitle(title).setContentText(text).setStyle(Notification.BigTextStyle().bigText(text))
            .setContentIntent(openApp()).setAutoCancel(true).build())
        stop()
    }

    private fun stop() {
        handler.removeCallbacks(tick)
        runCatching { wake?.release() }
        wake = null
        if (Build.VERSION.SDK_INT >= 24) stopForeground(STOP_FOREGROUND_REMOVE) else @Suppress("DEPRECATION") stopForeground(true)
        stopSelf()
    }

    private fun openApp(): PendingIntent? = packageManager.getLaunchIntentForPackage(packageName)?.let {
        PendingIntent.getActivity(this, 0, it, PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
    }

    private fun build(progress: Int, max: Int, text: String): Notification {
        val pause = PendingIntent.getService(this, 1, Intent(this, MacInstallService::class.java).setAction(ACTION_PAUSE),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT)
        return Notification.Builder(this, CHANNEL_ID)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentTitle("Installing ${title.ifEmpty { "a Mac game" }}")
            .setContentText(if (progress >= 0) "$progress % · $text" else text)
            .setProgress(if (max > 0) max else 0, progress.coerceAtLeast(0), progress < 0)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setContentIntent(openApp())
            .addAction(Notification.Action.Builder(null, "Pause", pause).build())
            .build()
    }

    override fun onDestroy() {
        handler.removeCallbacks(tick)
        runCatching { wake?.release() }
        super.onDestroy()
    }
}
