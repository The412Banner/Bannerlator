package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.os.Build
import android.os.Handler
import android.os.Looper
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * "Add game → From a PC over the local network": the PCs running Machlator Host (tools/machlator_host.py) on this
 * network, pairing with one (the phone shows a code, the PC's console asks for it), the games in the folders that PC
 * shares, and adding one: its folder is mirrored into files/games/<id>/netcache/tree (names, sizes, and the few files
 * the library reads), so the library reads the bundle exactly like one on the phone ([MacBundles.inspect]). The game's
 * files stay on the PC; the PC is only read.
 */
class NetAddUi(private val activity: Activity, private val ui: UiKit, private val onAdded: () -> Unit) {
    private val ctx = activity.applicationContext
    private val main = Handler(Looper.getMainLooper())
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()

    private lateinit var dialog: Dialog
    private val page = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
    @Volatile private var closed = false
    @Volatile private var pairHandle = 0

    fun show() {
        dialog = Dialog(activity).apply {
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(ScrollView(activity).apply {
                addView(FrameLayout(activity).apply {
                    setPadding(dp(16), dp(16), dp(16), dp(16))
                    addView(ui.panel().apply { addView(page) },
                        FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
                })
            })
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                setLayout(minOf(activity.resources.displayMetrics.widthPixels, dp(560)), ViewGroup.LayoutParams.WRAP_CONTENT)
                setGravity(Gravity.CENTER)
            }
            setCanceledOnTouchOutside(false)
            setOnDismissListener {
                closed = true
                val h = pairHandle
                if (h > 0) {
                    pairHandle = 0
                    Thread { MachlatorJni.nativeNetPairCancel(h) }.start()
                }
            }
            show()
        }
        showHosts()
    }

    private fun onUi(block: () -> Unit) = main.post { if (!closed && !activity.isFinishing && !activity.isDestroyed) block() }

    private fun title(text: String, sub: String = "") {
        page.addView(LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            addView(ImageView(activity).apply {
                setImageDrawable(IconDrawable(Icon.NETWORK, Ui.ACCENT))
                setPadding(dp(8), dp(8), dp(8), dp(8))
                background = RoundDrawable(Ui.ACCENT_SOFT, 0, 0f, dp(20).toFloat())
            }, LinearLayout.LayoutParams(dp(40), dp(40)))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(12), 0, 0, 0)
                addView(TextView(activity).apply {
                    this.text = text
                    setTextColor(Ui.TEXT); textSize = 18f; typeface = Ui.BOLD
                })
                if (sub.isNotEmpty()) addView(TextView(activity).apply {
                    this.text = sub
                    setTextColor(Ui.MUTED); textSize = 12.5f
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        })
    }

    /** A tappable row: a title, a line under it, an optional tag on the right. */
    private fun row(name: String, line: String, tag: String = "", onLong: (() -> Unit)? = null, onTap: () -> Unit): View =
        LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            background = RoundDrawable(Ui.SURFACE_HI, 0, 0f, dp(14).toFloat())
            setPadding(dp(14), dp(11), dp(14), dp(11))
            addView(LinearLayout(activity).apply {
                orientation = LinearLayout.VERTICAL
                addView(TextView(activity).apply {
                    text = name
                    setTextColor(Ui.TEXT); textSize = 14.5f; typeface = Ui.MEDIUM
                    maxLines = 2; ellipsize = android.text.TextUtils.TruncateAt.END
                })
                if (line.isNotEmpty()) addView(TextView(activity).apply {
                    text = line
                    setTextColor(Ui.MUTED); textSize = 12f
                    maxLines = 2; ellipsize = android.text.TextUtils.TruncateAt.MIDDLE
                })
            }, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            if (tag.isNotEmpty()) addView(ui.pill(tag, Ui.ACCENT))
            setOnClickListener { onTap() }
            if (onLong != null) setOnLongClickListener { onLong(); true }
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = dp(6) }
        }

    private fun buttons(vararg items: Pair<String, () -> Unit>) {
        val r = LinearLayout(activity).apply { orientation = LinearLayout.HORIZONTAL }
        items.forEachIndexed { i, (text, act) ->
            r.addView(ui.ghost(text, if (i == items.lastIndex) Ui.ACCENT else Ui.MUTED) { act() },
                LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply { if (i > 0) leftMargin = dp(8) })
        }
        page.addView(r, ui.full(View(activity), 16))
    }

    // ---------------------------------------------------------------- the PCs

    private fun showHosts() {
        page.removeAllViews()
        title(tr("Games from a PC", "Игры с ПК", "Ігри з ПК"), tr("over the local network", "по локальной сети", "локальною мережею"))
        page.addView(ui.body(tr("On the PC, run Machlator Host with the folder of your Mac games:\n" +
            "python tools\\machlator_host.py \"D:\\Games\"\nThe games stay on the PC and are only read; the phone keeps " +
            "a cache of what was played.",
            "На ПК запустите Machlator Host с папкой Mac-игр:\npython tools\\machlator_host.py \"D:\\Games\"\n" +
                "Игры остаются на ПК и только читаются; на телефоне хранится кэш того, во что играли.",
            "На ПК запустіть Machlator Host із папкою Mac-ігор:\npython tools\\machlator_host.py \"D:\\Games\"\nІгри " +
            "залишаються на ПК і лише читаються; на телефоні зберігається кеш того, у що грали."), Ui.MUTED, 12.5f)
            .apply { setTextIsSelectable(true); setPadding(0, dp(12), 0, 0) })
        if (!NetHosts.onLocalNetwork(ctx)) {
            page.addView(ui.body(tr("The phone is not on Wi-Fi: PCs on the home network cannot be found.",
                "Телефон не в Wi-Fi: ПК домашней сети не найти.",
                "Телефон не у Wi-Fi: ПК домашньої мережі не знайти."), Ui.WARN, 12.5f))
        }

        val paired = NetHosts.load(ctx)
        if (paired.isNotEmpty()) {
            page.addView(ui.label(tr("Paired PCs", "Сопряжённые ПК", "Спарені ПК"), top = 14))
            for (h in paired) {
                page.addView(row(h.name.ifEmpty { h.id }, "${h.addr}:${h.port}",
                    onLong = { forget(h) }) { showBrowse(h) })
            }
        }

        page.addView(ui.label(tr("On this network", "В этой сети", "У цій мережі"), top = 14))
        val found = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        val status = ui.body(tr("Searching…", "Поиск…", "Пошук…"), Ui.DIM, 12.5f)
        page.addView(found)
        page.addView(status)

        val addr = ui.input("", mono = false).apply { hint = tr("PC address, e.g. 192.168.1.20", "Адрес ПК, например 192.168.1.20",
            "Адреса ПК, наприклад 192.168.1.20") }
        page.addView(addr, ui.full(View(activity), 10))

        fun search(direct: String) {
            status.text = tr("Searching…", "Поиск…", "Пошук…")
            status.visibility = View.VISIBLE
            found.removeAllViews()
            Thread({
                val list = runCatching { NetHosts.discover(1500, direct) }.getOrDefault(emptyList())
                onUi {
                    found.removeAllViews()
                    val pairedIds = NetHosts.load(ctx).associateBy { it.id }
                    for (f in list) {
                        val known = pairedIds[f.id]
                        found.addView(row(f.name.ifEmpty { f.id }, "${f.addr}:${f.port}",
                            if (known != null) tr("paired", "сопряжён", "спарено") else "") {
                            if (known != null) {
                                val now = known.copy(addr = f.addr, port = f.port)
                                if (now != known) NetHosts.put(ctx, now)
                                showBrowse(now)
                            } else {
                                showPairing(f)
                            }
                        })
                    }
                    status.text = if (list.isEmpty()) tr("No PC answered. Is Machlator Host running? Enter its address " +
                        "below if the network drops broadcasts.", "Ни один ПК не ответил. Запущен ли Machlator Host? Если " +
                        "сеть не пропускает широковещательные запросы, введите адрес ниже.",
                            "Жоден ПК не відповів. Чи запущено Machlator Host? Якщо мережа не пропускає широкомовні " +
                            "запити, введіть адресу нижче.") else ""
                    status.visibility = if (list.isEmpty()) View.VISIBLE else View.GONE
                }
            }, "mlr-net-discover").start()
        }

        page.addView(NetHosts.cacheSizeBlock(activity, ui), ui.full(View(activity), 14))

        buttons(
            tr("Close", "Закрыть", "Закрити") to { dialog.dismiss() },
            tr("By address", "По адресу", "За адресою") to {
                val a = addr.text.toString().trim()
                if (a.isEmpty()) Toast.makeText(activity, tr("Enter the PC's address", "Введите адрес ПК", "Введіть адресу ПК"), Toast.LENGTH_SHORT).show()
                else search(a)
            },
            tr("Search again", "Искать снова", "Шукати знову") to { search(addr.text.toString().trim()) },
        )
        search("")
    }

    private fun forget(h: NetHost) {
        val games = GameLibrary.load(ctx).filter { it.netHost == h.id }
        AlertDialog.Builder(activity)
            .setTitle(tr("Forget ${h.name}?", "Забыть ${h.name}?", "Забути ${h.name}?"))
            .setMessage(if (games.isEmpty()) tr("The phone will have to be paired with this PC again.",
                "Телефон придётся сопрягать с этим ПК заново.",
                "Телефон доведеться спаровувати з цим ПК заново.")
            else tr("Its games stay in the library but will not start until the PC is paired again: ",
                "Его игры останутся в библиотеке, но не запустятся, пока ПК не будет сопряжён снова: ",
                "Його ігри залишаться в бібліотеці, але не запустяться, доки ПК не буде спарено знову: ") +
                games.joinToString { it.name })
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .setPositiveButton(tr("Forget", "Забыть", "Забути")) { _, _ ->
                NetHosts.forget(ctx, h.id)
                showHosts()
            }
            .show()
    }

    // ---------------------------------------------------------------- pairing

    private fun showPairing(f: FoundHost) {
        page.removeAllViews()
        title(tr("Pairing", "Сопряжение", "Спарювання"), f.name.ifEmpty { f.addr })
        val code = TextView(activity).apply {
            text = "…"
            setTextColor(Ui.TEXT); textSize = 40f; typeface = Ui.BOLD
            gravity = Gravity.CENTER
            letterSpacing = 0.12f
            setPadding(0, dp(18), 0, dp(6))
        }
        page.addView(code)
        val info = ui.body(tr("Connecting…", "Подключение…", "Підключення…"), Ui.MUTED, 13f).apply { gravity = Gravity.CENTER }
        page.addView(info)
        buttons(tr("Cancel", "Отмена", "Скасувати") to {
            val h = pairHandle
            pairHandle = 0
            if (h > 0) Thread { MachlatorJni.nativeNetPairCancel(h) }.start()
            showHosts()
        })

        Thread({
            val phone = listOf(Build.MANUFACTURER, Build.MODEL).filter { it.isNotBlank() }.joinToString(" ")
            val begin = MachlatorJni.nativeNetPairBegin(f.addr, f.port, phone).split('\t')
            if (begin.firstOrNull() != "ok" || begin.size < 5) {
                val why = NetHosts.reason(begin.drop(1).joinToString("\t"))
                onUi { info.text = why; info.setTextColor(Ui.DANGER); code.text = "" }
                return@Thread
            }
            val handle = begin[1].toIntOrNull() ?: 0
            val hostId = begin[3]
            val hostName = begin[4].ifEmpty { f.name }
            pairHandle = handle
            if (closed) {
                MachlatorJni.nativeNetPairCancel(handle)
                return@Thread
            }
            val digits = begin[2]
            onUi {
                code.text = if (digits.length == 6) digits.substring(0, 3) + " " + digits.substring(3) else digits
                info.text = tr("Type this code in the Machlator Host window on $hostName. The code is the proof that " +
                    "this phone talks to that PC and nobody in between.",
                    "Введите этот код в окне Machlator Host на $hostName. Код подтверждает, что телефон говорит " +
                        "именно с этим ПК, без посредников.",
                    "Введіть цей код у вікні Machlator Host на $hostName. Код підтверджує, що телефон говорить саме з цим " +
                    "ПК, без посередників.")
            }
            val fin = MachlatorJni.nativeNetPairFinish(handle, 180_000).split('\t')
            if (pairHandle == handle) pairHandle = 0
            if (closed) return@Thread
            if (fin.firstOrNull() != "ok" || fin.size < 3) {
                val why = NetHosts.reason(fin.drop(1).joinToString("\t"))
                onUi { info.text = why; info.setTextColor(Ui.DANGER); code.text = "" }
                return@Thread
            }
            val host = NetHost(hostId, hostName, f.addr, f.port, fin[1], fin[2])
            NetHosts.put(ctx, host)
            onUi {
                Toast.makeText(activity, tr("Paired with $hostName", "Сопряжено с $hostName", "Спарено з $hostName"), Toast.LENGTH_SHORT).show()
                showBrowse(host)
            }
        }, "mlr-net-pair").start()
    }

    // ---------------------------------------------------------------- the PC's games

    private class RemoteApp(val root: String, val path: String) {
        val appName: String get() = path.substringAfterLast('/')
        /** The game folder: the one holding the .app ("" = the shared folder itself). */
        val base: String get() = if (path.contains('/')) path.substringBeforeLast('/') else ""
        val shownName: String get() = appName.removeSuffix(".app").removeSuffix(".APP")
    }

    private fun showBrowse(h: NetHost) {
        page.removeAllViews()
        title(h.name.ifEmpty { h.id }, "${h.addr}:${h.port}")
        val status = ui.body(tr("Reading the PC's folders…", "Чтение папок ПК…", "Читання папок ПК…"), Ui.DIM, 12.5f)
        page.addView(status)
        val list = LinearLayout(activity).apply { orientation = LinearLayout.VERTICAL }
        page.addView(list)
        buttons(tr("Back", "Назад", "Назад") to { showHosts() })

        Thread({
            val (host, why) = NetHosts.reach(ctx, h)
            val text = if (why.isEmpty()) MachlatorJni.nativeNetBrowse(host.addr, host.port, host.clientId, host.keyHex)
                       else "err\t"
            onUi {
                if (why.isNotEmpty() || !text.startsWith("ok")) {
                    status.text = if (why.isNotEmpty()) why else NetHosts.reason(text.substringAfter('\t'))
                    status.setTextColor(Ui.DANGER)
                    return@onUi
                }
                val lines = text.lines().drop(1).map { it.split('\t') }
                val roots = lines.filter { it.size >= 2 && it[0] == "root" }.map { it[1] }
                val apps = lines.filter { it.size >= 3 && it[0] == "app" }.map { RemoteApp(it[1], it[2]) }
                val inLibrary = GameLibrary.load(ctx).filter { it.netHost == host.id }
                    .map { it.netRoot + "/" + (if (it.netBase.isEmpty()) "" else it.netBase + "/") + File(it.appDir).name }.toSet()
                status.text = when {
                    roots.isEmpty() -> tr("The PC shares no folder.", "ПК не открывает ни одной папки.", "ПК не відкриває жодної папки.")
                    apps.isEmpty() -> tr("No .app found in the shared folders (four levels deep): ",
                        "В открытых папках не найдено ни одной .app (до четырёх уровней вглубь): ",
                        "У відкритих папках не знайдено жодної .app (до чотирьох рівнів углиб): ") + roots.joinToString()
                    else -> tr("Tap a game to add it. Only Apple Silicon (arm64) builds can run.",
                        "Нажмите на игру, чтобы добавить её. Запустятся только сборки для Apple Silicon (arm64).",
                        "Натисніть на гру, щоб додати її. Запустяться лише збірки для Apple Silicon (arm64).")
                }
                for (r in roots) {
                    val mine = apps.filter { it.root == r }
                    if (mine.isEmpty()) continue
                    list.addView(ui.label(r, top = 12))
                    for (a in mine.sortedBy { it.shownName.lowercase() }) {
                        val added = (a.root + "/" + a.path) in inLibrary
                        list.addView(row(a.shownName, a.path, if (added) tr("in library", "в библиотеке", "у бібліотеці") else "") {
                            addGame(host, a)
                        })
                    }
                }
            }
        }, "mlr-net-browse").start()
    }

    // ---------------------------------------------------------------- adding

    private fun addGame(h: NetHost, a: RemoteApp) {
        page.removeAllViews()
        title(a.shownName, a.root + "/" + a.path)
        val info = ui.body(tr("Reading the game's Info.plist…", "Чтение Info.plist игры…", "Читання Info.plist гри…"), Ui.MUTED, 13f)
        page.addView(info)
        val progress = android.widget.ProgressBar(activity, null, android.R.attr.progressBarStyleHorizontal).apply {
            max = 1000
            progressTintList = android.content.res.ColorStateList.valueOf(Ui.ACCENT)
        }
        page.addView(progress, ui.full(View(activity), 10))
        buttons(tr("Back", "Назад", "Назад") to { showBrowse(h) })

        Thread({
            fun fail(msg: String) = onUi {
                info.text = msg
                info.setTextColor(Ui.DANGER)
                progress.visibility = View.GONE
            }
            val plistBytes = MachlatorJni.nativeNetReadFile(h.addr, h.port, h.clientId, h.keyHex, a.root,
                a.path + "/Contents/Info.plist", 4 shl 20)
            if (plistBytes == null) {
                fail(tr("The game's Contents/Info.plist could not be read from the PC.",
                    "Не удалось прочитать Contents/Info.plist игры с ПК.",
                    "Не вдалося прочитати Contents/Info.plist гри з ПК."))
                return@Thread
            }
            val plist = runCatching { Plist.parseDict(plistBytes) }.getOrNull()
            val bundleId = (plist?.get("CFBundleIdentifier") as? String)?.trim()?.takeIf { it.isNotEmpty() }
                ?: ("noid." + a.shownName)
            val existing = GameLibrary.find(ctx, bundleId)
            if (existing != null && !existing.isNet) {
                fail(tr("${existing.name} is already in the library from the phone's storage (same bundle id). Remove it " +
                    "there first to play the PC's copy.", "${existing.name} уже есть в библиотеке с памяти телефона " +
                    "(тот же bundle id). Чтобы играть копией с ПК, сначала уберите ту.",
                        "${existing.name} уже є в бібліотеці з пам'яті телефона (той самий bundle id). Щоб грати копією з " +
                        "ПК, спочатку приберіть ту."))
                return@Thread
            }
            val gameDir = GameLibrary.gameDir(ctx, bundleId)
            onUi { info.text = tr("Mirroring the game folder and fetching the executable…", "Зеркалирование папки игры и загрузка исполняемого файла…",
                "Дзеркалювання папки гри і завантаження виконуваного файлу…") }
            // Progress of the bundle files the library reads (the executable is the large one).
            val poll = object : Runnable {
                val p = LongArray(2)
                override fun run() {
                    if (closed) return
                    MachlatorJni.nativeNetSyncProgress(p)
                    if (p[1] > 0) progress.progress = (p[0] * 1000 / p[1]).toInt().coerceIn(0, 1000)
                    main.postDelayed(this, 300L)
                }
            }
            main.post(poll)
            val err = MachlatorJni.nativeNetSyncGame(h.addr, h.port, h.clientId, h.keyHex, a.root, a.base,
                gameDir.absolutePath, a.appName)
            main.removeCallbacks(poll)
            if (err.isNotEmpty()) {
                fail(NetHosts.reason(err))
                return@Thread
            }
            val app = File(GameLibrary.netTreeDir(ctx, bundleId), a.appName)
            val bundle = runCatching { MacBundles.inspect(app) }.getOrNull()
            if (bundle == null) {
                fail(tr("The bundle could not be read after mirroring it.", "Бандл не удалось прочитать после зеркалирования.",
                    "Бандл не вдалося прочитати після дзеркалювання."))
                return@Thread
            }
            if (bundle.bundleId != bundleId) {
                fail(tr("The bundle id changed while it was read; try again.", "Bundle id изменился при чтении; попробуйте снова.",
                    "Bundle id змінився під час читання; спробуйте знову."))
                return@Thread
            }
            val entry = GameLibrary.addNet(ctx, bundle, h.id, a.root, a.base)
            onUi {
                progress.progress = 1000
                if (bundle.problem != null) {
                    info.text = tr("Added, but it will not run: ", "Добавлена, но не запустится: ", "Додано, але вона не запуститься: ") + entry.shownProblem()
                    info.setTextColor(Ui.WARN)
                } else {
                    info.text = tr("Added. Its files are fetched from the PC while it runs; the first start reads more.",
                        "Добавлена. Файлы подгружаются с ПК во время игры; первый запуск читает больше.",
                        "Додано. Файли підвантажуються з ПК під час гри; перший запуск читає більше.")
                    info.setTextColor(Ui.OK)
                }
                onAdded()
            }
        }, "mlr-net-add").start()
    }
}
