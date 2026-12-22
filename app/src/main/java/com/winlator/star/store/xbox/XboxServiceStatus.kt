package com.winlator.star.store.xbox

import android.content.Context
import android.os.SystemClock
import java.net.HttpURLConnection
import java.net.URL
import java.util.concurrent.FutureTask
import java.util.concurrent.TimeUnit

/**
 * Is Xbox sign-in down at Microsoft? A game that cannot reach the sign-in servers waits for them on a black
 * screen, so the launch asks first. "Down" needs both: a sign-in server that does not answer, and Microsoft's
 * own status feed listing sign-in as impacted. Anything else (no internet, a blocked host, a slow answer) is
 * not reported as an outage and the launch goes on as before.
 */
object XboxServiceStatus {
    /** The first two servers a game's sign-in talks to. Any HTTP answer below 500 means the server is up. */
    private val SERVERS = listOf(
        "https://title.mgt.xboxlive.com/titles/default/endpoints?type=1",
        "https://device.auth.xboxlive.com/",
    )
    /** The feed behind support.xbox.com's status page. */
    private const val FEED = "https://xnotify.xboxlive.com/servicestatusv6/US/en-US"
    private const val LIMIT_MS = 9_000L
    private const val REQUEST_MS = 7_000

    class Check internal constructor(private val app: Context) {
        private val end = SystemClock.elapsedRealtime() + LIMIT_MS
        private val servers = SERVERS.map { url -> start { answers(url) } }
        private val feed = start { read(FEED) }

        /** Blocks until the servers have answered, at most [LIMIT_MS] from the start of the check. */
        fun signInDown(): Boolean {
            val up = servers.map { result(it) == true }
            if (up.all { it }) return false
            val impacted = result(feed)?.let { signInImpacted(it) }
            XboxDiag.log(app, "sign-in servers: " + up.joinToString("/") { if (it) "ok" else "no answer" } +
                ", Microsoft's status: " + when (impacted) { true -> "sign-in impacted"; false -> "sign-in ok"; null -> "not read" })
            return impacted == true
        }

        private fun <T> result(task: FutureTask<T>): T? =
            runCatching { task.get((end - SystemClock.elapsedRealtime()).coerceAtLeast(0), TimeUnit.MILLISECONDS) }.getOrNull()
    }

    fun begin(app: Context): Check = Check(app)

    /** Whether the feed lists "Sign-in" (Account & profile) with a problem; null when it is not the status feed. */
    internal fun signInImpacted(xml: String): Boolean? {
        if (!xml.contains("<ServiceStatus")) return null
        val signIn = Regex("<Scenario>(?:(?!</Scenario>).)*?<Name>Sign-in</Name>", RegexOption.DOT_MATCHES_ALL).find(xml)?.value ?: return null
        val state = Regex("<Status><Name>([^<]*)</Name>").find(signIn)?.groupValues?.get(1) ?: return null
        return !state.equals("None", ignoreCase = true)
    }

    private fun <T> start(work: () -> T): FutureTask<T> =
        FutureTask(work).also { Thread(it, "xbox-status").apply { isDaemon = true; start() } }

    private fun open(url: String): HttpURLConnection = (URL(url).openConnection() as HttpURLConnection).apply {
        connectTimeout = REQUEST_MS; readTimeout = REQUEST_MS; useCaches = false
    }

    private fun answers(url: String): Boolean {
        val connection = open(url)
        return try { connection.responseCode in 100..499 } catch (e: java.io.IOException) { false } finally { connection.disconnect() }
    }

    private fun read(url: String): String? {
        val connection = open(url)
        return try {
            if (connection.responseCode != 200) null
            else String(connection.inputStream.use { it.readBytes() }, Charsets.UTF_8)
        } catch (e: java.io.IOException) { null } finally { connection.disconnect() }
    }
}
