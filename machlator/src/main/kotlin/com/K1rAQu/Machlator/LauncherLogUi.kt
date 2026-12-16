package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * The launcher's own log ([StoreLog]: the stores, downloads and installations, the drives it found) in the launcher's
 * settings: sent to another app, saved as a file, or its end copied, the way a game's log is on that game's Logs page
 * (user, 2026-12-13: asked for the log of a download, the player had no way to hand it over). The files lie in
 * Android/data/<package>/files/logs, where a file manager on the phone is not let in since Android 11.
 *
 * One file a day; the newest is the one acted on until another is chosen under "All logs".
 * [requestExport]: the screen asks the system where to save a file of that name and hands the answer to [exportTo].
 */
class LauncherLogUi(private val activity: Activity, private val ui: UiKit, private val requestExport: (String) -> Unit) {
    private companion object {
        /** Lines of the log's end that "Copy" takes (the same as a game's log page shows and copies). */
        const val TAIL_LINES = 150
    }

    private var selected: File? = null
    private var meta: TextView? = null

    /** The log acted on: the chosen day's while that file is there, else the newest; null when there is none. */
    private fun current(): File? {
        val files = StoreLog.files(activity)
        selected?.let { s -> files.firstOrNull { it.name == s.name }?.let { return it } }
        selected = null
        return files.firstOrNull()
    }

    /** Adds the block to [panel]: its caption, which file it is, the buttons, a line on what the log holds. */
    fun build(panel: LinearLayout) {
        panel.addView(ui.label(tr("Launcher log", "Лог лаунчера", "Лог лаунчера"), top = 0))
        meta = ui.body("", Ui.MUTED, 12.5f).apply { setPadding(0, 0, 0, 0) }
        panel.addView(meta)
        panel.addView(ui.row(
            ui.ghost(tr("Share", "Поделиться", "Поділитися"), Ui.ACCENT) { share() },
            ui.ghost(tr("To Downloads", "В Загрузки", "У Завантаження")) { export() },
        ))
        panel.addView(ui.row(
            ui.ghost(tr("All logs", "Все логи", "Усі логи")) { choose() },
            ui.ghost(tr("Copy", "Копировать", "Копіювати")) { copyTail() },
            gap = 6,
        ))
        panel.addView(ui.body(tr("What the launcher itself writes: the stores, downloads and installations, the drives it found. " +
            "One file a day, the last seven days are kept. Attach it when you report a problem with a download, a store or a drive; " +
            "a game's own log is on that game's Logs page.",
            "То, что пишет сам лаунчер: магазины, загрузки и установки, найденные накопители. Один файл в день, хранятся " +
                "последние семь дней. Прикладывайте его к сообщению о проблеме с загрузкой, магазином или накопителем; лог самой " +
                "игры — на вкладке «Логи» этой игры.",
            "Те, що пише сам лаунчер: магазини, завантаження і встановлення, знайдені накопичувачі. Один файл на день, " +
                "зберігаються останні сім днів. Додавайте його до повідомлення про проблему із завантаженням, магазином чи " +
                "накопичувачем; лог самої гри — на вкладці «Логи» цієї гри."), Ui.DIM, 12f))
        refresh()
    }

    /** Which file the buttons act on, and its size: read again (the log grows, "Delete all logs" removes it). */
    fun refresh() {
        val view = meta ?: return
        val f = current()
        view.text = if (f == null) tr("Nothing written yet.", "Пока ничего не записано.", "Поки нічого не записано.")
            else "${f.name} · ${sizeText(f.length())}"
    }

    private fun none() {
        Toast.makeText(activity, tr("The launcher has written no log yet", "Лаунчер ещё не записал ни одного лога",
            "Лаунчер ще не записав жодного лога"), Toast.LENGTH_SHORT).show()
    }

    private fun share() {
        val f = current() ?: return none()
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_STREAM, LogFileProvider.uriForLogFile(activity, f))
            putExtra(Intent.EXTRA_SUBJECT, "Machlator launcher log ${f.name}")
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        runCatching {
            activity.startActivity(Intent.createChooser(send, tr("Send log ${f.name}", "Отправить лог ${f.name}", "Надіслати лог ${f.name}")))
        }.onFailure {
            Toast.makeText(activity, tr("No app can take the file", "Нет приложения, которое примет файл", "Немає застосунку, який прийме файл"),
                Toast.LENGTH_LONG).show()
        }
    }

    private fun export() {
        val f = current() ?: return none()
        selected = f  // the answer comes later: the file asked about is the one saved
        requestExport(f.name)
    }

    /** The system's answer to [requestExport]: the chosen log is copied to [uri], off the UI thread. */
    fun exportTo(uri: Uri) {
        val f = current() ?: return none()
        val app = activity.applicationContext
        Thread({
            val ok = runCatching {
                app.contentResolver.openOutputStream(uri)?.use { out -> f.inputStream().use { it.copyTo(out) } } != null
            }.getOrDefault(false)
            activity.runOnUiThread {
                Toast.makeText(app, if (ok) tr("Log saved: ${f.name}", "Лог сохранён: ${f.name}", "Лог збережено: ${f.name}")
                    else tr("Could not write the file", "Не удалось записать файл", "Не вдалося записати файл"), Toast.LENGTH_SHORT).show()
            }
        }, "mlr-launcher-log-export").start()
    }

    private fun choose() {
        val files = StoreLog.files(activity)
        if (files.isEmpty()) return none()
        AlertDialog.Builder(activity)
            .setTitle(tr("Choose a log file", "Выберите лог-файл", "Виберіть лог-файл"))
            .setItems(files.map { "${it.name} (${sizeText(it.length())})" }.toTypedArray()) { _, which ->
                selected = files[which]
                refresh()
            }
            .show()
    }

    /** The last [TAIL_LINES] lines to the clipboard, for a message where a file cannot be attached. */
    private fun copyTail() {
        val f = current() ?: return none()
        Thread({
            val tail = java.util.ArrayDeque<String>()
            val ok = runCatching {
                f.bufferedReader().useLines { seq ->
                    for (line in seq) {
                        tail.addLast(line)
                        if (tail.size > TAIL_LINES) tail.removeFirst()
                    }
                }
            }.isSuccess
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                if (!ok || tail.isEmpty()) {
                    Toast.makeText(activity, tr("The log could not be read", "Не удалось прочитать лог", "Не вдалося прочитати лог"), Toast.LENGTH_SHORT).show()
                    return@runOnUiThread
                }
                val cm = activity.getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                cm.setPrimaryClip(ClipData.newPlainText("Machlator launcher log", tail.joinToString("\n")))
                Toast.makeText(activity, tr("Log tail copied (${tail.size} lines)", "Хвост лога скопирован (строк: ${tail.size})",
                    "Хвіст лога скопійовано (рядків: ${tail.size})"), Toast.LENGTH_SHORT).show()
            }
        }, "mlr-launcher-log-copy").start()
    }
}
