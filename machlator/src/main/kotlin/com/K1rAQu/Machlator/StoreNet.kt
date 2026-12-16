package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.net.NetworkCapabilities

/**
 * EXPERIMENTAL (branch experimental/steam): which network the downloads from the stores may use. A mobile network
 * (TRANSPORT_CELLULAR) or any metered one (no NET_CAPABILITY_NOT_METERED: a phone's hotspot, a capped Wi-Fi) is used
 * only when the player allowed it (launcher settings, off by default). Otherwise a download waits for Wi-Fi: it is
 * paused - the journal keeps what is on disk - and goes on by itself when such a network is there ([StoreJob.networkChanged]).
 */
object StoreNet {
    private const val KEY_ALLOW_MOBILE = "store_allow_mobile_data"
    @Volatile private var watching = false
    @Volatile private var lastSeen = ""

    private fun log(line: String) = StoreLog.i("MLR_STORE", line)
    private fun prefs(ctx: Context) = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE)

    fun allowMobile(ctx: Context): Boolean = prefs(ctx).getBoolean(KEY_ALLOW_MOBILE, false)

    fun setAllowMobile(ctx: Context, on: Boolean) {
        prefs(ctx).edit().putBoolean(KEY_ALLOW_MOBILE, on).apply()
        log("network: downloading over a mobile or metered network ${if (on) "allowed" else "not allowed"} by the player")
        StoreJob.networkChanged(ctx)
    }

    /** Whether the network in use is mobile or metered; null when there is no network with internet. */
    fun metered(ctx: Context): Boolean? {
        val cm = ctx.getSystemService(ConnectivityManager::class.java) ?: return null
        val n = cm.activeNetwork ?: return null
        val c = cm.getNetworkCapabilities(n) ?: return null
        return meteredOf(c)
    }

    private fun meteredOf(c: NetworkCapabilities): Boolean? {
        if (!c.hasCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)) return null
        return c.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) || !c.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)
    }

    /** A download may not start or go on now: the network is mobile or metered and the player did not allow that. */
    fun blocked(ctx: Context): Boolean = metered(ctx) == true && !allowMobile(ctx)

    private fun describe(c: NetworkCapabilities?): String {
        if (c == null) return "none"
        val kind = listOfNotNull(
            "wifi".takeIf { c.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) },
            "cellular".takeIf { c.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) },
            "ethernet".takeIf { c.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) },
            "vpn".takeIf { c.hasTransport(NetworkCapabilities.TRANSPORT_VPN) },
        ).joinToString("+").ifEmpty { "other" }
        return "$kind, ${if (c.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_METERED)) "not metered" else "metered"}"
    }

    /** Follows the default network for as long as the process lives (registered once). */
    fun watch(ctx: Context) {
        if (watching) return
        val app = ctx.applicationContext
        val cm = app.getSystemService(ConnectivityManager::class.java) ?: return
        watching = true
        runCatching {
            cm.registerDefaultNetworkCallback(object : ConnectivityManager.NetworkCallback() {
                override fun onCapabilitiesChanged(network: Network, caps: NetworkCapabilities) = seen(app, describe(caps))
                override fun onLost(network: Network) = seen(app, describe(null))
            })
        }.onFailure { watching = false; log("network: cannot follow the network: $it") }
    }

    private fun seen(app: Context, what: String) {
        // Capabilities are told again for small changes (signal strength): only a change of kind is acted on.
        if (what == lastSeen) return
        lastSeen = what
        log("network: now $what; downloads over mobile or metered networks ${if (allowMobile(app)) "allowed" else "not allowed"}")
        StoreJob.networkChanged(app)
    }

    /**
     * Before a download is started or continued: on a mobile or metered network that is not allowed, the player is
     * asked - allow it and go on at once, wait for Wi-Fi, or cancel. [go] runs at once when nothing needs asking.
     */
    fun gate(activity: Activity, title: String, go: () -> Unit, waitForWifi: () -> Unit) {
        if (!blocked(activity)) { go(); return }
        log("network: \"$title\" asked for on a mobile or metered network; the player is asked")
        AlertDialog.Builder(activity)
            .setTitle(title)
            .setMessage(tr("The phone is on a mobile or metered network (a hotspot counts too), and downloading over it is off. " +
                "A game can take many gigabytes of your data plan.",
                "Телефон в мобильной или лимитной сети (точка доступа тоже считается), а загрузка через неё выключена. " +
                    "Игра может занять много гигабайт трафика.",
                "Телефон у мобільній або лімітній мережі (точка доступу теж рахується), а завантаження через неї вимкнено. " +
                "Гра може забрати багато гігабайтів трафіку."))
            .setCancelable(false)
            .setPositiveButton(tr("Allow and download", "Разрешить и скачать", "Дозволити й завантажити")) { _, _ ->
                setAllowMobile(activity, true)
                go()
            }
            .setNeutralButton(tr("Wait for Wi‑Fi", "Ждать Wi‑Fi", "Чекати Wi‑Fi")) { _, _ ->
                log("network: \"$title\" waits for Wi-Fi")
                waitForWifi()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }
}
