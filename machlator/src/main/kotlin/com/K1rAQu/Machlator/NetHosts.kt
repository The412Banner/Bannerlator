package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.SystemClock
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * A PC paired with this phone (Machlator Host, tools/machlator_host.py): its id and name as it announces them, where it
 * was last found, and what the pairing gave this phone: a client id and a 32-byte key (hex). The key never leaves the
 * phone; requests are signed with keys derived from it (runtime/vfs/net_client.cpp).
 */
data class NetHost(
    val id: String,
    val name: String,
    val addr: String,
    val port: Int,
    val clientId: String,
    val keyHex: String,
) {
    fun toJson(): JSONObject = JSONObject().put("id", id).put("name", name).put("addr", addr).put("port", port)
        .put("clientId", clientId).put("key", keyHex)

    companion object {
        fun fromJson(o: JSONObject) = NetHost(o.getString("id"), o.optString("name"), o.getString("addr"),
            o.optInt("port", DEFAULT_PORT), o.getString("clientId"), o.getString("key"))

        const val DEFAULT_PORT = 47632
    }
}

/** A PC that answered the discovery broadcast (not necessarily paired). */
data class FoundHost(val id: String, val name: String, val addr: String, val port: Int)

/**
 * The paired PCs (files/net_hosts.json, the app's private storage: the keys stay there) and what the launcher does with
 * them: discovery, the check before a start, the cache size setting, the network check, and the player's words for
 * the runtime's error codes. All blocking calls belong off the UI thread.
 */
object NetHosts {
    private const val KEY_CACHE_MB = "net_cache_mb"
    /** The cache size choices, MiB; 0 = automatic (the default). */
    val CACHE_OPTIONS_MB = listOf(0, 4096, 8192, 16384, 32768)
    const val CACHE_AUTO = 0
    // Mirrors runtime/vfs/net_cache.hpp (net_cache_limit_for): what "automatic" gives and what always stays free.
    private const val AUTO_MIN = 4L shl 30
    private const val AUTO_MAX = 32L shl 30
    const val RESERVE = 3L shl 30
    /** Below this much free space the launcher warns: the cache (and the game's own files) has little room. */
    const val LOW_SPACE = 10L shl 30

    private fun file(ctx: Context) = File(ctx.filesDir, "net_hosts.json")

    @Synchronized
    fun load(ctx: Context): List<NetHost> = try {
        val f = file(ctx)
        if (!f.isFile) emptyList() else {
            val arr = JSONArray(f.readText())
            (0 until arr.length()).map { NetHost.fromJson(arr.getJSONObject(it)) }
        }
    } catch (_: Exception) {
        emptyList()
    }

    @Synchronized
    private fun save(ctx: Context, hosts: List<NetHost>) {
        val tmp = File(ctx.filesDir, "net_hosts.json.tmp")
        tmp.writeText(JSONArray(hosts.map { it.toJson() }).toString(1))
        tmp.renameTo(file(ctx))
    }

    fun find(ctx: Context, id: String): NetHost? = load(ctx).firstOrNull { it.id == id }

    @Synchronized
    fun put(ctx: Context, h: NetHost) = save(ctx, load(ctx).filter { it.id != h.id } + h)

    @Synchronized
    fun forget(ctx: Context, id: String) = save(ctx, load(ctx).filter { it.id != id })

    /**
     * The block cache of one game from a PC, MiB; 0 = automatic (the launcher's setting, the same for all such games;
     * the runtime caps any value so that [RESERVE] stays free). An older choice (2–8 GB slider) is kept as it was.
     */
    fun cacheLimitMb(ctx: Context): Int =
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getInt(KEY_CACHE_MB, CACHE_AUTO)
            .let { if (it <= 0) CACHE_AUTO else it.coerceIn(1024, 65536) }

    fun setCacheLimitMb(ctx: Context, mb: Int) {
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit()
            .putInt(KEY_CACHE_MB, if (mb <= 0) CACHE_AUTO else mb.coerceIn(1024, 65536)).apply()
    }

    /** Free bytes where the caches live (the app's internal storage). */
    fun freeBytes(ctx: Context): Long = runCatching { android.os.StatFs(ctx.filesDir.path).availableBytes }.getOrDefault(0L)

    /** The limit a game will get now, as the runtime computes it ([cacheHeld]: what its cache already holds). */
    fun effectiveLimit(choiceMb: Int, free: Long, cacheHeld: Long = 0L): Long {
        val want = if (choiceMb <= 0) ((cacheHeld + free) / 2).coerceIn(AUTO_MIN, AUTO_MAX) else choiceMb.toLong() shl 20
        val room = cacheHeld + (free - RESERVE).coerceAtLeast(0L)
        return minOf(want, room).coerceAtLeast(1L shl 30)
    }

    /** The cache size block of the launcher (game screen and "Games from a PC"): choices, what they mean, a warning. */
    fun cacheSizeBlock(ctx: Context, ui: UiKit): android.view.View {
        val box = android.widget.LinearLayout(ctx).apply { orientation = android.widget.LinearLayout.VERTICAL }
        box.addView(ui.label(tr("Cache on the phone, per game", "Кэш на телефоне, на одну игру", "Кеш на телефоні, на одну гру"), top = 4))
        val note = ui.body("", Ui.DIM, 11.5f)
        val warn = ui.body("", Ui.WARN, 12f)
        fun gb(b: Long) = String.format(java.util.Locale.US, tr("%.1f GB", "%.1f ГБ", "%.1f ГБ"), b / 1073741824.0)
        fun refresh(choice: Int) {
            val free = freeBytes(ctx)
            val eff = effectiveLimit(choice, free)
            note.text = (if (choice <= 0) tr("Automatic: half of the free space, 4 to 32 GB. ", "Авто: половина свободного " +
                "места, от 4 до 32 ГБ. ",
                "Авто: половина вільного місця, від 4 до 32 ГБ. ") else "") +
                tr("Now: up to ${gb(eff)} (free on the phone ${gb(free)}). The cache is ordinary files in the app's " +
                    "storage: it takes only what was read, up to this size, and leaves ${gb(RESERVE)} free in any case. " +
                    "When full, the parts read longest ago make room; a larger cache means fewer reads from the PC.",
                    "Сейчас: до ${gb(eff)} (свободно на телефоне ${gb(free)}). Кэш — обычные файлы в памяти " +
                        "приложения: занимает только прочитанное, до этого размера, и в любом случае оставляет " +
                        "${gb(RESERVE)} свободными. При заполнении место освобождают давно прочитанные части; чем " +
                        "больше кэш, тем реже чтение с ПК.",
                    "Зараз: до ${gb(eff)} (вільно на телефоні ${gb(free)}). Кеш — звичайні файли в пам'яті застосунку: " +
                    "займає лише прочитане, до цього розміру, і в будь-якому разі залишає ${gb(RESERVE)} вільними. Коли " +
                    "він заповнюється, місце звільняють давно прочитані частини; що більший кеш, то рідше читання з ПК.")
            val wanted = if (choice <= 0) 0L else choice.toLong() shl 20
            warn.text = when {
                free < LOW_SPACE -> tr("Little free space (${gb(free)}): the cache stays small and the game will read " +
                    "from the PC more often. Free some space on the phone.", "Мало свободного места (${gb(free)}): кэш " +
                    "останется маленьким, и игра будет чаще читать с ПК. Освободите место на телефоне.",
                        "Мало вільного місця (${gb(free)}): кеш залишиться малим, і гра частіше читатиме з ПК. Звільніть " +
                        "місце на телефоні.")
                wanted > 0 && eff < wanted -> tr("${gb(wanted)} do not fit the free space: the game gets ${gb(eff)}.",
                    "${gb(wanted)} не помещаются в свободное место: игра получит ${gb(eff)}.",
                    "${gb(wanted)} не вміщаються у вільне місце: гра отримає ${gb(eff)}.")
                else -> ""
            }
            warn.visibility = if (warn.text.isEmpty()) android.view.View.GONE else android.view.View.VISIBLE
        }
        val current = cacheLimitMb(ctx)
        val labels = CACHE_OPTIONS_MB.map { if (it <= 0) tr("Auto", "Авто", "Авто") else "${it / 1024}" + tr(" GB", " ГБ", " ГБ") }
        // An older value off the list (the 2–8 GB slider) shows as the nearest choice until another is picked.
        val sel = CACHE_OPTIONS_MB.indexOf(current).takeIf { it >= 0 }
            ?: CACHE_OPTIONS_MB.indices.drop(1).minByOrNull { kotlin.math.abs(CACHE_OPTIONS_MB[it] - current) } ?: 0
        val (seg, _) = ui.segmented(labels, sel) { i ->
            setCacheLimitMb(ctx, CACHE_OPTIONS_MB[i])
            refresh(CACHE_OPTIONS_MB[i])
        }
        box.addView(seg)
        box.addView(note)
        box.addView(warn)
        refresh(current)
        return box
    }

    /** True on Wi-Fi or Ethernet, false on mobile data or without a network. */
    fun onLocalNetwork(ctx: Context): Boolean {
        val cm = ctx.getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return false
        val caps = cm.getNetworkCapabilities(cm.activeNetwork) ?: return false
        return caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ||
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET)
    }

    /** PCs on the network ([direct]: an address to ask as well). Blocks for about [timeoutMs]. */
    fun discover(timeoutMs: Int = 1500, direct: String = ""): List<FoundHost> =
        MachlatorJni.nativeNetDiscover(timeoutMs, direct).lines().mapNotNull { line ->
            val p = line.split('\t')
            if (p.size < 4) null else FoundHost(p[0], p[1], p[2], p[3].toIntOrNull() ?: NetHost.DEFAULT_PORT)
        }

    /**
     * The paired PC answers: "" (and the host as it is now; its address is updated when it moved, found again by its
     * id), or the reason in the player's words.
     */
    fun reach(ctx: Context, h: NetHost): Pair<NetHost, String> {
        val first = MachlatorJni.nativeNetCheck(h.addr, h.port, h.clientId, h.keyHex)
        if (first.isEmpty()) return h to ""
        if (!first.startsWith("unreachable")) return h to reason(first)
        // The PC may have another address now (DHCP): look for it by its id.
        val moved = discover(1500).firstOrNull { it.id == h.id && (it.addr != h.addr || it.port != h.port) }
            ?: return h to reason(first)
        val updated = h.copy(addr = moved.addr, port = moved.port, name = moved.name.ifEmpty { h.name })
        val again = MachlatorJni.nativeNetCheck(updated.addr, updated.port, updated.clientId, updated.keyHex)
        if (again.isEmpty()) {
            put(ctx, updated)
            return updated to ""
        }
        return updated to reason(again)
    }

    /** The runtime's "code: detail" text (net_client.cpp) in the player's words, the detail kept for the log. */
    fun reason(err: String): String {
        val code = err.substringBefore(':').trim()
        val detail = err.substringAfter(':', "").trim()
        val text = when (code) {
            "unreachable" -> tr("The PC does not answer. Is Machlator Host running on it, and are the phone and the PC " +
                "on the same Wi-Fi network? A firewall on the PC may also block it (TCP 47632, UDP 47631).",
                "ПК не отвечает. Запущен ли на нём Machlator Host и в одной ли сети Wi-Fi телефон и ПК? Его может " +
                    "блокировать и брандмауэр ПК (TCP 47632, UDP 47631).",
                "ПК не відповідає. Чи запущено на ньому Machlator Host і чи в одній мережі Wi-Fi телефон і ПК? Його може " +
                "блокувати й брандмауер ПК (TCP 47632, UDP 47631).")
            "unknown_phone", "auth_failed" -> tr("The PC does not recognise this phone any more. Pair again.",
                "ПК больше не узнаёт этот телефон. Выполните сопряжение заново.",
                "ПК більше не впізнає цей телефон. Виконайте спарювання заново.")
            "refused" -> tr("The code was not confirmed on the PC.", "Код не подтверждён на ПК.", "Код не підтверджено на ПК.")
            "timeout" -> tr("No answer from the PC in time: the code was not typed there.",
                "ПК не ответил вовремя: код на нём не был введён.",
                "ПК не відповів вчасно: код на ньому не було введено.")
            "version" -> tr("Machlator Host on the PC and this app are of different versions. Update both.",
                "Machlator Host на ПК и это приложение разных версий. Обновите оба.",
                "Machlator Host на ПК і цей застосунок різних версій. Оновіть обидва.")
            "no_root" -> tr("The PC no longer shares the folder this game is in.",
                "ПК больше не открывает папку, в которой лежит эта игра.",
                "ПК більше не відкриває папку, в якій лежить ця гра.")
            "bad_reply" -> tr("Something else answered at this address, not Machlator Host.",
                "По этому адресу отвечает что-то другое, а не Machlator Host.",
                "За цією адресою відповідає щось інше, а не Machlator Host.")
            "cancelled" -> tr("Cancelled.", "Отменено.", "Скасовано.")
            else -> tr("The PC reported an error.", "ПК сообщил об ошибке.", "ПК повідомив про помилку.")
        }
        return if (detail.isEmpty()) text else "$text\n($detail)"
    }

    /**
     * Before a game from a PC starts: a warning on mobile data (the player may go on), then the PC must answer.
     * [onReady] runs on the UI thread when it does; a failure is shown and nothing starts.
     */
    fun prepareStart(activity: Activity, game: GameEntry, onReady: () -> Unit) {
        val host = find(activity, game.netHost)
        if (host == null) {
            AlertDialog.Builder(activity)
                .setTitle(tr("The PC is not paired", "ПК не сопряжён", "ПК не спарено"))
                .setMessage(tr("This game lives on a PC this phone is no longer paired with. Remove the game and add " +
                    "it again from the PC.", "Эта игра лежит на ПК, с которым телефон больше не сопряжён. Уберите " +
                    "игру и добавьте её с ПК снова.",
                        "Ця гра лежить на ПК, з яким телефон більше не спарено. Приберіть гру й додайте її з ПК знову."))
                .setPositiveButton("OK", null)
                .show()
            return
        }
        val check = {
            val wait = AlertDialog.Builder(activity)
                .setTitle(game.name)
                .setMessage(tr("Connecting to ${host.name}…", "Подключение к ${host.name}…", "Підключення до ${host.name}…"))
                .setCancelable(false)
                .show()
            Thread({
                val (_, why) = reach(activity.applicationContext, host)
                activity.runOnUiThread {
                    if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                    wait.dismiss()
                    if (why.isEmpty()) {
                        onReady()
                    } else {
                        AlertDialog.Builder(activity)
                            .setTitle(tr("${host.name} cannot be reached", "${host.name} недоступен", "${host.name} недоступний"))
                            .setMessage(why)
                            .setPositiveButton("OK", null)
                            .show()
                    }
                }
            }, "mlr-net-check").start()
        }
        if (onLocalNetwork(activity)) {
            check()
        } else {
            AlertDialog.Builder(activity)
                .setTitle(tr("Not on Wi-Fi", "Нет Wi-Fi", "Немає Wi-Fi"))
                .setMessage(tr("A game from a PC is meant for Wi-Fi or Ethernet. Over mobile data the PC is usually " +
                    "out of reach, and the game's files would go through your data plan.",
                    "Игра с ПК рассчитана на Wi-Fi или Ethernet. Через мобильную сеть ПК обычно недоступен, а файлы " +
                        "игры пошли бы через мобильный трафик.",
                    "Гра з ПК розрахована на Wi-Fi або Ethernet. Через мобільну мережу ПК зазвичай недоступний, а файли " +
                    "гри пішли б через мобільний трафік."))
                .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                .setPositiveButton(tr("Try anyway", "Всё равно попробовать", "Усе одно спробувати")) { _, _ -> check() }
                .show()
        }
    }

    /** When the last [prepareStart] succeeded for a game (a start right after needs no second check). */
    @Volatile var readyAt: Long = 0L
    @Volatile var readyFor: String = ""
    fun recentlyReady(id: String): Boolean = readyFor == id && SystemClock.elapsedRealtime() - readyAt < 60_000L
    fun markReady(id: String) {
        readyFor = id
        readyAt = SystemClock.elapsedRealtime()
    }
}
