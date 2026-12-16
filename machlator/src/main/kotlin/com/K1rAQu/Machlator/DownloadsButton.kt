package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.app.Dialog
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.graphics.drawable.ColorDrawable
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.view.WindowManager
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import java.util.Locale

/**
 * EXPERIMENTAL (branch experimental/steam): the launcher's downloads from the stores. A round button floats at the
 * right edge of the library screen while there is a download (running, waiting its turn, paused, stopped by an
 * error, or just finished); it shows how far all of them are together, and opens a window with each download, its
 * progress and its own actions. The downloads themselves live in [StoreJob].
 */
class DownloadsButton(private val activity: Activity, private val ui: UiKit, private val onStateChange: () -> Unit) {
    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun gb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024 * 1024)) + tr(" GB", " ГБ", " ГБ")
    private fun mb(bytes: Long): String = String.format(Locale.US, "%.1f", bytes / (1024.0 * 1024)) + tr(" MB", " МБ", " МБ")

    val view: View = Ring().apply {
        visibility = View.GONE
        elevation = dp(6).toFloat()
        contentDescription = tr("Downloads", "Загрузки", "Завантаження")
        setOnClickListener { open() }
    }
    val size: Int get() = dp(60)

    // ---- where the button sits: against the right or the left edge of the screen, at a height the player chose by
    // dragging it. A short touch opens the window; a drag only moves the button. Kept between starts.
    private val prefs = activity.getSharedPreferences(LogStorage.PREFS_NAME, android.content.Context.MODE_PRIVATE)
    private var left = prefs.getBoolean(KEY_LEFT, false)
    private var height = prefs.getFloat(KEY_HEIGHT, 0.78f)  // 0 = top of the room it may take, 1 = bottom
    private var room = android.graphics.Rect()             // the part of the screen it may take (clear of bars and cut-outs)

    /** The screen's part the button may sit in, in the parent's pixels; called when the insets are known or change. */
    fun setRoom(l: Int, t: Int, r: Int, b: Int) {
        room.set(l, t, r, b)
        view.post { settle(false) }
    }

    private fun edgeX(): Float = if (left) (room.left + dp(EDGE)).toFloat() else (room.right - size - dp(EDGE)).toFloat()
    private fun span(): Int = (room.height() - size).coerceAtLeast(1)

    private fun settle(animate: Boolean) {
        if (room.isEmpty) return
        val y = room.top + height.coerceIn(0f, 1f) * span()
        if (animate) view.animate().x(edgeX()).y(y).setDuration(160).start() else { view.x = edgeX(); view.y = y }
    }

    init {
        val slop = android.view.ViewConfiguration.get(activity).scaledTouchSlop
        var downX = 0f
        var downY = 0f
        var startX = 0f
        var startY = 0f
        var dragging = false
        view.setOnTouchListener { v, e ->
            when (e.actionMasked) {
                android.view.MotionEvent.ACTION_DOWN -> {
                    downX = e.rawX; downY = e.rawY; startX = v.x; startY = v.y; dragging = false
                    v.animate().cancel()
                    true
                }
                android.view.MotionEvent.ACTION_MOVE -> {
                    val dx = e.rawX - downX
                    val dy = e.rawY - downY
                    if (!dragging && (kotlin.math.abs(dx) > slop || kotlin.math.abs(dy) > slop)) dragging = true
                    if (dragging && !room.isEmpty) {
                        v.x = (startX + dx).coerceIn(room.left.toFloat(), (room.right - size).toFloat())
                        v.y = (startY + dy).coerceIn(room.top.toFloat(), (room.bottom - size).toFloat())
                    }
                    true
                }
                android.view.MotionEvent.ACTION_UP -> {
                    if (dragging) {
                        // Let go: it goes to the nearer edge and stays at the height it was left at.
                        left = v.x + size / 2f < room.exactCenterX()
                        height = ((v.y - room.top) / span()).coerceIn(0f, 1f)
                        prefs.edit().putBoolean(KEY_LEFT, left).putFloat(KEY_HEIGHT, height).apply()
                        settle(true)
                    } else v.performClick()
                    true
                }
                android.view.MotionEvent.ACTION_CANCEL -> { settle(true); true }
                else -> false
            }
        }
    }

    private var dialog: Dialog? = null
    private var dialogBody: LinearLayout? = null
    private var shownSet = ""  // which downloads the window was last built for, and in which states

    private fun alive() = !activity.isFinishing && !activity.isDestroyed

    /** Called on the UI thread when a download came, went, changed its state or advanced (the library's cards). */
    var onJobs: (() -> Unit)? = null

    fun attach() {
        StoreJob.load(activity)
        StoreJob.onChange = { activity.runOnUiThread { if (alive()) { refresh(); fillDialog(); onStateChange(); onJobs?.invoke() } } }
        StoreJob.onProgress = { activity.runOnUiThread { if (alive()) { refresh(); fillDialog(); onJobs?.invoke() } } }
        refresh()
    }

    /** The store's pictures of the game a download brings (empty when the store list is not loaded). */
    fun artUrls(job: StoreJob.Job): List<String> = when (job.store) {
        "steam" -> listOfNotNull(SteamStore.games.firstOrNull { it.appId.toString() == job.id }?.pictureUrl)
        "gog" -> listOfNotNull(GogStore.games.firstOrNull { it.id == job.id }?.pictureUrl)
        "epic" -> EpicStore.games.firstOrNull { it.appName == job.id }?.pictureUrls.orEmpty()
        else -> emptyList()
    }

    /** One line on where a download is, for its card in the library. */
    fun shortStatus(job: StoreJob.Job): String {
        val percent = "${(job.share * 100).toInt()}%"
        val amount = if (job.total > 0) "${gb(job.done)} / ${gb(job.total)} · $percent" else ""
        if (job.discarding) return tr("Cancelling…", "Отмена…", "Скасування…")
        if (job.stopping) return tr("Pausing…", "Ставится на паузу…", "Ставиться на паузу…")
        return when (job.state) {
            StoreJob.State.QUEUED -> tr("Waiting its turn", "В очереди", "У черзі")
            StoreJob.State.PREPARING -> tr("Preparing…", "Подготовка…", "Підготовка…")
            StoreJob.State.RUNNING -> when (job.phase) {
                StoreDownload.PHASE_VERIFY -> tr("Checking files · ", "Проверка файлов · ", "Перевірка файлів · ") + percent
                StoreDownload.PHASE_ADOPT -> tr("Checking downloaded files", "Проверка скачанного", "Перевірка завантаженого")
                else -> tr("Installing · ", "Установка · ", "Встановлення · ") + amount.ifEmpty { percent }
            }
            StoreJob.State.PAUSED -> when {
                job.waitWifi -> tr("Waiting for Wi‑Fi", "Ждёт Wi‑Fi", "Чекає Wi‑Fi")
                job.retryAt != 0L -> tr("Waiting for the store", "Ждёт магазин", "Чекає магазин")
                else -> tr("Paused", "На паузе", "На паузі") + if (amount.isEmpty()) "" else " · $amount"
            }
            StoreJob.State.FAILED -> tr("Stopped", "Остановлена", "Зупинено")
        }
    }

    /** Pause or go on, from a card. While a pause or a cancel is under way a tap does nothing (the card says so). */
    fun toggle(job: StoreJob.Job) {
        when (DownloadControl.tap(StoreJob.phaseOf(job.state), job.stopping, job.discarding)) {
            DownloadControl.Tap.PAUSE -> StoreJob.pause(activity, job)
            DownloadControl.Tap.RESUME ->
                StoreNet.gate(activity, job.name, go = { StoreJob.resume(activity, job) }, waitForWifi = { StoreJob.resume(activity, job) })
            DownloadControl.Tap.NONE -> {}
        }
    }

    /**
     * Cancel from a card: the same choices as the downloads window. A download at work stops at its next chunk and
     * is then removed with what it downloaded; the card says "Cancelling…" at once.
     */
    fun cancel(job: StoreJob.Job) {
        when (DownloadControl.cross(StoreJob.phaseOf(job.state), job.discarding)) {
            DownloadControl.Cross.NONE -> return
            DownloadControl.Cross.DISCARD_NOW -> { askDiscard(job); return }
            DownloadControl.Cross.STOP_THEN_DISCARD -> {}
        }
        AlertDialog.Builder(activity)
            .setTitle(tr("Cancel the installation?", "Отменить установку?", "Скасувати встановлення?"))
            .setMessage(tr("${job.name}\n\nThe download stops, and the files it downloaded are deleted:\n${job.dest}",
                "${job.name}\n\nЗагрузка остановится, а скачанные ею файлы будут удалены:\n${job.dest}",
                "${job.name}\n\nЗавантаження зупиниться, а завантажені ним файли буде видалено:\n${job.dest}"))
            .setPositiveButton(tr("Cancel and delete", "Отменить и удалить", "Скасувати й видалити")) { _, _ -> StoreJob.cancel(activity, job) }
            .setNegativeButton(tr("Keep downloading", "Продолжить загрузку", "Продовжити завантаження"), null).show()
    }
    fun detach() {
        StoreJob.onChange = null
        StoreJob.onProgress = null
        dialog?.dismiss()
    }

    /** All the downloads together: bytes on disk of bytes in all. */
    private fun share(): Float {
        val jobs = StoreJob.jobs
        val total = jobs.sumOf { it.total }
        return if (total > 0) (jobs.sumOf { it.done }.toDouble() / total).coerceIn(0.0, 1.0).toFloat() else 0f
    }

    fun refresh() {
        val jobs = StoreJob.jobs
        view.visibility = if (jobs.isNotEmpty() || StoreJob.notice != null) View.VISIBLE else View.GONE
        view.invalidate()
        // The screen stays on while a download runs and the launcher is in front.
        if (StoreJob.active != null || DmgInstallJob.running) activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else activity.window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
    }

    /** The round button: a ring that fills with the downloads, the percentage inside. */
    private inner class Ring : View(activity) {
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val arc = RectF()
        private val icon = IconDrawable(Icon.DOWNLOAD, Ui.ON_ACCENT)
        override fun onDraw(canvas: Canvas) {
            val s = minOf(width, height).toFloat()
            val jobs = StoreJob.jobs
            val working = StoreJob.active != null || jobs.any { it.state == StoreJob.State.QUEUED }
            val failed = jobs.any { it.state == StoreJob.State.FAILED }
            val quiet = jobs.isNotEmpty() && !working && !failed  // everything paused
            paint.style = Paint.Style.FILL
            paint.color = when {
                failed && !working -> Ui.DANGER
                quiet -> Ui.SURFACE_HI
                else -> Ui.ACCENT
            }
            canvas.drawCircle(s / 2, s / 2, s / 2, paint)
            val stroke = s * 0.075f
            paint.style = Paint.Style.STROKE
            paint.strokeWidth = stroke
            paint.strokeCap = Paint.Cap.ROUND
            arc.set(stroke, stroke, s - stroke, s - stroke)
            paint.color = Ui.alpha(Ui.ON_ACCENT, 0x40)
            canvas.drawArc(arc, 0f, 360f, false, paint)
            paint.color = Ui.ON_ACCENT
            if (jobs.isNotEmpty()) canvas.drawArc(arc, -90f, 360f * share(), false, paint)
            if (jobs.isEmpty() || jobs.sumOf { it.total } <= 0) {
                val pad = (s * 0.3f).toInt()
                icon.setColor(Ui.ON_ACCENT)
                icon.setBounds(pad, pad, s.toInt() - pad, s.toInt() - pad)
                icon.draw(canvas)
            } else {
                paint.style = Paint.Style.FILL
                paint.color = if (quiet) Ui.TEXT else Ui.ON_ACCENT
                paint.textAlign = Paint.Align.CENTER
                paint.textSize = s * 0.27f
                paint.typeface = Ui.MEDIUM
                canvas.drawText("${(share() * 100).toInt()}%", s / 2, s / 2 - (paint.descent() + paint.ascent()) / 2, paint)
            }
        }
    }

    // ---------------------------------------------------------------- the window

    private class Row(val job: StoreJob.Job, val status: TextView, val bar: Bar)
    private var rows: List<Row> = emptyList()

    fun open() {
        if (dialog?.isShowing == true) return
        val body = ui.panel()
        dialogBody = body
        shownSet = ""
        dialog = Dialog(activity).apply {
            requestWindowFeature(android.view.Window.FEATURE_NO_TITLE)
            setContentView(FrameLayout(activity).apply {
                setPadding(dp(16), dp(16), dp(16), dp(16))
                addView(ScrollView(activity).apply { addView(body) },
                    FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
            })
            window?.apply {
                setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
                val w = minOf(activity.resources.displayMetrics.widthPixels, dp(480))
                setLayout(w, ViewGroup.LayoutParams.WRAP_CONTENT)
                setGravity(Gravity.CENTER)
            }
            setOnDismissListener { dialogBody = null; dialog = null; rows = emptyList() }
            show()
        }
        fillDialog()
    }

    /**
     * Draws the window. The rows are built anew only when a download came, went or changed its state; between such
     * changes only the numbers in them move, so that a press on an icon is not lost to a redraw.
     */
    private fun fillDialog() {
        val p = dialogBody ?: return
        val jobs = StoreJob.jobs
        val set = jobs.joinToString("|") { "${it.store}_${it.id}:${it.state}:${it.error ?: ""}:${it.pauseNote ?: ""}:${it.waitWifi}:${it.retryAt}:${it.stopping}:${it.discarding}" } + "#" + (StoreJob.notice ?: "")
        if (set == shownSet) { for (r in rows) update(r); return }
        shownSet = set
        p.removeAllViews()
        p.addView(ui.header("", tr("Downloads", "Загрузки", "Завантаження")))
        StoreJob.notice?.let { p.addView(ui.body(it, Ui.TEXT, 13.5f).apply { setPadding(0, 0, 0, dp(6)) }) }
        if (jobs.isEmpty() && StoreJob.notice == null) p.addView(ui.body(tr("Nothing is being downloaded.", "Сейчас ничего не загружается.",
            "Зараз нічого не завантажується."), Ui.MUTED, 13.5f))
        val built = ArrayList<Row>()
        for ((n, job) in jobs.withIndex()) {
            if (n > 0 || StoreJob.notice != null) p.addView(ui.divider(), LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)).apply { topMargin = dp(12); bottomMargin = dp(12) })
            built += row(p, job)
        }
        rows = built
        if (jobs.size > 1) p.addView(ui.body(tr("Downloads go one after another: one runs, the rest wait their turn.",
            "Загрузки идут по очереди: одна качается, остальные ждут.",
            "Завантаження йдуть по черзі: одне качається, решта чекають."), Ui.DIM, 12f).apply { setPadding(0, dp(10), 0, 0) })
        if (StoreJob.active != null) p.addView(ui.body(tr("The download goes on with the launcher in the background and the screen off (see the notification). " +
            "If the app is closed altogether it stops, and continues from the same place after “continue”.",
            "Загрузка идёт и при свёрнутом лаунчере, и при погашенном экране (см. уведомление). Если приложение закрыть совсем, она " +
                "остановится и после «продолжить» пойдёт с того же места.",
            "Завантаження триває і при згорнутому лаунчері, і при вимкненому екрані (див. сповіщення). Якщо застосунок " +
            "закрити зовсім, воно зупиниться і після «продовжити» піде з того самого місця."), Ui.DIM, 12f).apply { setPadding(0, dp(6), 0, 0) })
        p.addView(ui.ghost(tr("Close", "Закрыть", "Закрити"), Ui.MUTED) {
            if (StoreJob.jobs.isEmpty()) { StoreJob.notice = null; refresh() }
            dialog?.dismiss()
        }, ui.full(View(activity), 14))
    }

    /** One download: its picture and name, its own icons at the right (pause or continue, remove), status, bar. */
    private fun row(p: LinearLayout, job: StoreJob.Job): Row {
        val title = TextView(activity).apply {
            text = job.name
            setTextColor(Ui.TEXT)
            textSize = 15f
            typeface = Ui.MEDIUM
            maxLines = 2
            ellipsize = android.text.TextUtils.TruncateAt.END
        }
        val art = artUrls(job)
        val head = LinearLayout(activity).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        head.addView(StoreArt.view(activity, "${job.store}_${job.id}", art, dp(StoreTab.ART_W), dp(StoreTab.ART_H), dp(8).toFloat()),
            LinearLayout.LayoutParams(dp(StoreTab.ART_W), dp(StoreTab.ART_H)).apply { rightMargin = dp(12) })
        head.addView(title, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        val icon = LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) }
        when (job.state) {
            StoreJob.State.RUNNING, StoreJob.State.PREPARING, StoreJob.State.QUEUED ->
                if (!job.discarding) {
                    if (!job.stopping) head.addView(ui.iconButton(Icon.PAUSE, Ui.TEXT) { StoreJob.pause(activity, job) }.apply { contentDescription = tr("Pause", "Пауза",
                        "Пауза") }, icon)
                    head.addView(ui.iconButton(Icon.CLOSE, Ui.DANGER) { cancel(job) }.apply { contentDescription = tr("Cancel", "Отменить",
                        "Скасувати") },
                        LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) })
                }
            StoreJob.State.PAUSED, StoreJob.State.FAILED -> {
                head.addView(ui.iconButton(Icon.PLAY, Ui.ACCENT) {
                    // On a mobile or metered network that is not allowed the player is asked first; waiting is resuming too
                    // (the download then waits for Wi-Fi by itself).
                    StoreNet.gate(activity, job.name, go = { StoreJob.resume(activity, job) }, waitForWifi = { StoreJob.resume(activity, job) })
                }.apply { contentDescription = tr("Continue", "Продолжить", "Продовжити") }, icon)
                head.addView(ui.iconButton(Icon.TRASH, Ui.DANGER) { askDiscard(job) }.apply { contentDescription = tr("Remove", "Удалить", "Видалити") },
                    LinearLayout.LayoutParams(dp(44), dp(44)).apply { leftMargin = dp(8) })
            }
        }
        p.addView(head)
        val status = ui.body("", Ui.MUTED, 12.5f).apply { setTextIsSelectable(job.state == StoreJob.State.FAILED) }
        p.addView(status)
        val bar = Bar()
        p.addView(bar, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(6)).apply { topMargin = dp(10) })
        return Row(job, status, bar).also { update(it) }
    }

    private fun update(r: Row) {
        val job = r.job
        val total = job.total
        val done = job.done
        val percent = "${(job.share * 100).toInt()}%"
        val amount = if (total > 0) "${gb(done)} / ${gb(total)} · $percent" else ""
        r.status.text = if (job.discarding) tr("Cancelling…", "Отмена…", "Скасування…") else if (job.stopping) tr("Pausing…", "Ставится на паузу…",
            "Ставиться на паузу…") else when (job.state) {
            StoreJob.State.QUEUED -> tr("Waiting its turn", "В очереди", "У черзі") + if (amount.isEmpty()) "" else " · $amount"
            StoreJob.State.PREPARING -> tr("Reading the file lists…", "Читаю списки файлов…", "Читаю списки файлів…")
            StoreJob.State.RUNNING -> when (job.phase) {
                StoreDownload.PHASE_VERIFY -> tr("Checking the files: ", "Проверка файлов: ", "Перевірка файлів: ") + percent
                StoreDownload.PHASE_ADOPT -> tr("Checking already downloaded files: ${job.checkDone} of ${job.checkTotal}",
                    "Проверяю уже скачанные файлы: ${job.checkDone} из ${job.checkTotal}",
                    "Перевіряю вже завантажені файли: ${job.checkDone} із ${job.checkTotal}")
                else -> amount + (job.note?.let { "\n$it" } ?: ((if (job.speed > 0) " · ${mb(job.speed)}" + tr("/s", "/с", "/с") else "") + eta(job)))
            }
            StoreJob.State.PAUSED -> when {
                job.waitWifi -> tr("Waiting for Wi‑Fi", "Ждёт Wi‑Fi", "Чекає Wi‑Fi") + (if (amount.isEmpty()) "" else " · $amount")
                job.retryAt != 0L -> tr("Waiting for the store's servers; tries again at ", "Ждёт серверы магазина; снова попробует в ",
                    "Чекає сервери магазину; знову спробує о ") +
                    java.text.SimpleDateFormat("HH:mm", Locale.getDefault()).format(java.util.Date(job.retryAt)) + (if (amount.isEmpty()) "" else " · $amount")
                else -> tr("Paused", "На паузе", "На паузі") + (if (amount.isEmpty()) "" else " · $amount") + (job.pauseNote?.let { "\n$it" } ?: "")
            }
            StoreJob.State.FAILED -> tr("Stopped: ", "Остановлена: ", "Зупинено: ") + (job.error ?: "?")
        }
        r.status.setTextColor(if (job.state == StoreJob.State.FAILED) Ui.DANGER else Ui.MUTED)
        r.bar.share = job.share
        r.bar.visibility = if (total > 0) View.VISIBLE else View.GONE
        r.bar.invalidate()
    }

    private fun eta(job: StoreJob.Job): String {
        val left = job.total - job.done
        if (job.speed <= 0 || left <= 0) return ""
        val min = left / job.speed / 60
        return " · " + if (min >= 60) tr("${min / 60} h ${min % 60} min left", "осталось ${min / 60} ч ${min % 60} мин",
            "залишилося ${min / 60} год ${min % 60} хв") else tr("${min + 1} min left", "осталось ${min + 1} мин",
            "залишилося ${min + 1} хв")
    }

    fun askDiscard(job: StoreJob.Job) {
        // A record whose folder holds a game of the library: only the record can go. The game is removed from Games.
        if (StoreJob.holdsInstalledGame(activity, job)) {
            AlertDialog.Builder(activity)
                .setTitle(tr("Remove from the list?", "Убрать из списка?", "Прибрати зі списку?"))
                .setMessage(tr("${job.name}\n\nThe game in this folder is installed and stays as it is; only this record of a download is removed:\n${job.dest}",
                    "${job.name}\n\nИгра в этой папке установлена и остаётся как есть; убирается только эта запись о загрузке:\n${job.dest}",
                    "${job.name}\n\nГру в цій папці встановлено, і вона залишається як є; прибирається лише цей запис про " +
                    "завантаження:\n${job.dest}"))
                .setPositiveButton(tr("Remove the record", "Убрать запись", "Прибрати запис")) { _, _ -> StoreJob.discard(activity, job, deleteFiles = false) }
                .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null).show()
            return
        }
        AlertDialog.Builder(activity)
            .setTitle(tr("Remove the download?", "Удалить загрузку?", "Видалити завантаження?"))
            .setMessage(tr("${job.name}\n\n“Remove and delete” deletes the files this download brought into:\n${job.dest}\n" +
                "(the whole folder when the download made it; other files in it are not touched)\n\n" +
                "“Remove, keep the files” only takes the download off this list.",
                "${job.name}\n\n«Убрать и удалить» удаляет файлы, скачанные этой загрузкой, в папке:\n${job.dest}\n" +
                    "(всю папку, если её создала загрузка; другие файлы в ней не трогаются)\n\n" +
                    "«Убрать, файлы оставить» только снимает загрузку из этого списка.",
                "${job.name}\n\n«Прибрати й видалити» видаляє файли, завантажені цим завантаженням, у " +
                "папці:\n${job.dest}\n(усю папку, якщо її створило завантаження; інші файли в ній не " +
                "чіпаються)\n\n«Прибрати, файли залишити» лише знімає завантаження з цього списку."))
            .setPositiveButton(tr("Remove and delete", "Убрать и удалить", "Прибрати й видалити")) { _, _ -> StoreJob.discard(activity, job, deleteFiles = true) }
            .setNeutralButton(tr("Remove, keep the files", "Убрать, файлы оставить", "Прибрати, файли залишити")) { _, _ -> StoreJob.discard(activity, job, deleteFiles = false) }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null).show()
    }
    private companion object {
        const val KEY_LEFT = "downloads_button_left"
        const val KEY_HEIGHT = "downloads_button_height"
        const val EDGE = 4  // dp between the button and the edge it sticks to
    }

    /** A thin progress bar in the launcher's colours. */
    private inner class Bar : View(activity) {
        var share = 0f
        private val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val rect = RectF()
        override fun onDraw(canvas: Canvas) {
            val r = height / 2f
            rect.set(0f, 0f, width.toFloat(), height.toFloat())
            paint.color = Ui.SURFACE_HI
            canvas.drawRoundRect(rect, r, r, paint)
            rect.right = (width * share).coerceAtLeast(if (share > 0f) height.toFloat() else 0f)
            paint.color = Ui.ACCENT
            canvas.drawRoundRect(rect, r, r, paint)
        }
    }
}
