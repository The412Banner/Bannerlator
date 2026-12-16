package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.Uri
import android.os.Environment
import android.os.StatFs
import android.provider.DocumentsContract
import android.view.WindowManager
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import java.io.File

/**
 * What installing from a disk image did, in the launcher's log (StoreLog). Up to 0.3.98 it wrote nothing of its own: a
 * player's log of 2026-12-15 ended at "storage: ... ok", and the error in the window was known from the window alone.
 */
internal object DmgLog {
    fun i(ctx: Context, line: String) {
        StoreLog.init(ctx)
        StoreLog.i("MLR_STORE", "dmg: $line")
    }

    /** An error with where it came from, and what the drives of [files] look like at that moment. */
    fun failed(ctx: Context, what: String, e: Throwable, vararg files: File) {
        val from = generateSequence(e) { it.cause }.take(4).joinToString("; caused by ") { c ->
            c.toString() + c.stackTrace.filter { it.className.startsWith("com.K1rAQu") }.take(5).joinToString("") { " < ${it.className.substringAfterLast('.')}.${it.methodName}:${it.lineNumber}" }
        }
        i(ctx, "$what failed (${DmgTrouble.of(e)}): $from")
        for (f in files) i(ctx, "   ${f.path}: ${place(f)}")
    }

    /** A file's size and its volume: free room, how it is mounted. */
    fun place(f: File): String = (if (f.isFile) "${f.length()} bytes" else if (f.isDirectory) "a folder" else "not there") +
        ", ${DmgInstallUi.freeBytes(f.parentFile ?: f) shr 20} MiB free, mounted: ${StoragePaths.mountsOf(f.path)}"

    /** The words for an error ([DmgTrouble]) and, below them, its own text. */
    fun words(e: Throwable): String {
        val said = when (DmgTrouble.of(e)) {
            DmgTrouble.DRIVE -> tr("The drive answered with an input/output error: it could not read or write the file. Check the cable and " +
                "the port; if it happens again, check the drive for errors on a computer.",
                "Накопитель ответил ошибкой ввода-вывода: он не смог прочитать или записать файл. Проверьте кабель и разъём; если " +
                    "повторится, проверьте диск на ошибки на компьютере.",
                "Накопичувач відповів помилкою введення-виведення: він не зміг прочитати або записати файл. Перевірте кабель і роз'єм; " +
                    "якщо повториться, перевірте диск на помилки на комп'ютері.")
            DmgTrouble.GONE -> tr("The file is not there any more: was the drive disconnected?", "Файл больше не доступен: накопитель отключился?",
                "Файл більше не доступний: накопичувач від'єднався?")
            DmgTrouble.REFUSED -> tr("The phone does not let the app read or write there. The drive may be connected for reading only.",
                "Телефон не даёт приложению читать или писать в этом месте. Возможно, накопитель подключён только для чтения.",
                "Телефон не дає застосунку читати або писати в цьому місці. Можливо, накопичувач підключено лише для читання.")
            DmgTrouble.ROOM -> tr("The room ran out where the game is being installed.", "Закончилось место там, куда ставится игра.",
                "Закінчилося місце там, куди встановлюється гра.")
            DmgTrouble.FILE_TOO_LARGE -> tr("The drive's file system cannot hold a file this large (FAT32 holds up to 4 GB). Format the drive as " +
                "exFAT or NTFS, or install into another folder.",
                "Файловая система накопителя не вмещает такой большой файл (в FAT32 предел 4 ГБ). Отформатируйте накопитель в exFAT или " +
                    "NTFS либо установите игру в другую папку.",
                "Файлова система накопичувача не вміщує такий великий файл (у FAT32 межа 4 ГБ). Відформатуйте накопичувач в exFAT або " +
                    "NTFS чи встановіть гру в іншу папку.")
            DmgTrouble.CUT_SHORT -> tr("This is not a .dmg image, or it was not copied whole: its end is missing. Compare its size with the " +
                "original and copy it again; take the drive out of the computer with \"Safely remove\".",
                "Это не образ .dmg, или он скопирован не до конца: в файле нет его последней части. Сравните размер с исходным файлом и " +
                    "скопируйте заново; от компьютера отключайте накопитель через «Безопасное извлечение».",
                "Це не образ .dmg, або його скопійовано не до кінця: у файлі немає його останньої частини. Порівняйте розмір із " +
                    "початковим файлом і скопіюйте заново; від комп'ютера від'єднуйте накопичувач через «Безпечне вилучення».")
            DmgTrouble.ENCRYPTED -> tr("The image is encrypted (a Mac asks for a password): such images are not supported.",
                "Образ зашифрован (на Mac он спрашивает пароль): такие не поддерживаются.",
                "Образ зашифровано (на Mac він запитує пароль): такі не підтримуються.")
            DmgTrouble.UNSUPPORTED -> tr("The image is whole, but this version cannot install it.", "Образ целый, но эта версия не умеет его ставить.",
                "Образ цілий, але ця версія не вміє його встановити.")
            DmgTrouble.DAMAGED -> tr("What was read from the image does not fit its own checksums. Usually the file was copied with errors or not " +
                "whole: copy it again (and take the drive out with \"Safely remove\"), or try the same image from the phone's storage.",
                "Прочитанное из образа не сходится с его же контрольными данными. Чаще всего файл скопирован с ошибками или не до конца: " +
                    "скопируйте его заново (и отключайте накопитель через «Безопасное извлечение») или попробуйте тот же образ из памяти телефона.",
                "Прочитане з образу не сходиться з його ж контрольними даними. Найчастіше файл скопійовано з помилками або не до кінця: " +
                    "скопіюйте його заново (і від'єднуйте накопичувач через «Безпечне вилучення») або спробуйте той самий образ із пам'яті телефона.")
            DmgTrouble.MEMORY -> tr("The app ran out of memory while reading the image. Close other apps and try again.",
                "Приложению не хватило оперативной памяти при чтении образа. Закройте другие приложения и попробуйте ещё раз.",
                "Застосунку не вистачило оперативної пам'яті під час читання образу. Закрийте інші застосунки й спробуйте ще раз.")
            DmgTrouble.OTHER -> ""
        }
        return listOf(said, e.message ?: e.toString()).filter { it.isNotEmpty() }.joinToString("\n\n")
    }
}

/**
 * The one installation from a disk image that can run at a time, kept outside any screen: the library screen may be
 * left, rotated or rebuilt while the worker thread goes on, and shows the job again when it comes back. If the whole
 * process is ended, the journal (DmgInstaller) holds everything needed to continue: the library screen offers that.
 */
object DmgInstallJob {
    @Volatile var running = false
        private set
    @Volatile var done = 0L
        private set
    @Volatile var total = 0L
        private set
    @Volatile var name = ""
        private set
    /** DmgInstaller.PHASE_VERIFY while the image is being checked (nothing changed yet), then PHASE_UNPACK. */
    @Volatile var phase = DmgInstaller.PHASE_VERIFY
        private set
    /** What ended the last run, if it failed. Cleared when a new run starts or the message is shown. */
    @Volatile var error: String? = null
    /** Something the player should know about an installation that finished (links that could not be made). */
    @Volatile var notice: String? = null
    /** The game's folder of the last run that finished, until the library has taken it in. */
    @Volatile var finished: File? = null
    @Volatile private var stopRequested = false
    /** A pause was asked and the worker has not stopped yet. */
    val pausing: Boolean get() = running && stopRequested
    /** The .app the current (or last) run unpacks into. */
    @Volatile var dest: File? = null
        private set
    /** What the current (or last) run installs. */
    @Volatile var plan: DmgInstaller.Plan? = null
        private set
    /** The name of a cancelled installation while what it unpacked is being deleted; null otherwise. */
    @Volatile var discarding: String? = null

    /** Folders an installation from a disk image works on now or will continue in (a paused one's journal). */
    fun busyFolders(ctx: Context): List<File> {
        val out = ArrayList<File>()
        if (running) dest?.let { out += it }
        if (!running) runCatching { installer(ctx).pending() }.getOrNull()?.let { out += it.dest }
        return out
    }
    /** Called (on any thread) when anything above changes. */
    @Volatile var listener: (() -> Unit)? = null

    fun journalDir(ctx: Context): File = File(ctx.filesDir, "dmg_install")

    fun installer(ctx: Context): DmgInstaller = DmgInstaller(journalDir(ctx)) { ImageRoutes.open(ctx, it) }

    fun requestPause() {
        stopRequested = true
    }

    @Synchronized
    fun start(ctx: Context, plan: DmgInstaller.Plan) {
        if (running) return
        val app = ctx.applicationContext
        running = true
        stopRequested = false
        error = null
        notice = null
        name = plan.dest.name.removeSuffix(".app")
        dest = plan.dest
        this.plan = plan
        done = 0
        total = 0
        Thread({
            val began = System.nanoTime()
            fun seconds() = (System.nanoTime() - began) / 1_000_000_000
            try {
                val installer = installer(app)
                DmgLog.i(app, "${if (installer.pending() == null) "installing" else "going on with"} ${plan.image.name} -> ${plan.dest.path}: " +
                    "${plan.files.size} files, ${plan.totalBytes} bytes, the image is ${if (plan.keepImage) "kept" else "used up"}" +
                    (if (plan.forward) ", from its start" else ""))
                DmgLog.i(app, "   image: ${DmgLog.place(plan.image)}")
                DmgLog.i(app, "   game: ${DmgLog.place(plan.dest)}")
                var last = 0L
                var noted = 0L
                var noticed = -1
                val outcome = installer.run(plan, { d, t ->
                    done = d
                    total = t
                    phase = installer.phase
                    val now = System.nanoTime()
                    // The phases, and where it stands every half minute: a run that only stands still is seen from that.
                    if (phase != noticed || now - noted > 30_000_000_000L) {
                        noticed = phase
                        noted = now
                        DmgLog.i(app, "${if (phase == DmgInstaller.PHASE_VERIFY) "checking the image" else "unpacking"}: ${d shr 20} of ${t shr 20} MiB, ${seconds()} s")
                    }
                    if (now - last > 300_000_000L) {
                        last = now
                        listener?.invoke()
                    }
                }) { stopRequested }
                DmgLog.i(app, "${plan.dest.name}: $outcome after ${seconds()} s" +
                    (installer.lastVerified?.let { v -> "; checksum of the image ${v.crc ?: "none"}, ${v.sealFiles} files match their publisher's hashes" } ?: ""))
                if (outcome == DmgInstaller.Outcome.DONE) {
                    if (installer.linksNotMade.isNotEmpty()) {
                        notice = tr("Installed, but ${installer.linksNotMade.size} link(s) inside the game could not be made as " +
                            "copies; the game may miss them:\n", "Установлено, но ссылок внутри игры, которые не удалось " +
                            "сделать копиями: ${installer.linksNotMade.size}. Игре их может не хватить:\n",
                                "Встановлено, але посилань усередині гри, які не вдалося зробити копіями: " +
                                "${installer.linksNotMade.size}. Грі їх може забракнути:\n") +
                            installer.linksNotMade.take(5).joinToString("\n")
                    }
                    // The game goes into the library here, so that it is there even if no screen is open.
                    val bundle = runCatching { MacBundles.inspect(plan.dest) }.getOrNull()
                    if (bundle != null) GameLibrary.add(app, bundle, "dmg", plan.dest.absoluteFile.parentFile?.absolutePath ?: "")
                    finished = plan.dest
                }
            } catch (e: Throwable) {
                DmgLog.failed(app, "installing ${plan.dest.name} after ${seconds()} s, at ${done shr 20} of ${total shr 20} MiB,", e, plan.image, plan.dest)
                error = DmgLog.words(e)
            } finally {
                running = false
                listener?.invoke()
            }
        }, "mlr-dmg-install").start()
        listener?.invoke()
    }
}

/** The library screen's part of installing from a disk image: choosing, confirming, the progress card. */
class DmgInstallUi(
    private val activity: Activity,
    private val ui: UiKit,
    /** Opens the system's folder picker and hands the chosen folder (as a path) to the callback. */
    private val pickFolder: (onPicked: (File) -> Unit) -> Unit,
    private val onLibraryChanged: () -> Unit,
) {
    companion object {
        private const val KEY_INSTALL_DIR = "install_dir"

        /** Where games are installed unless the player chose otherwise: <shared storage>/Games. */
        fun builtInInstallDir(): File = File(Environment.getExternalStorageDirectory(), "Games")

        /** The folder new games are installed into (launcher setting; each game gets a folder of its own inside). */
        fun defaultInstallDir(ctx: Context): File {
            val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_INSTALL_DIR, null)
            return if (saved.isNullOrBlank()) builtInInstallDir() else File(saved)
        }

        /** [dir] = null: back to the built-in folder. */
        fun setDefaultInstallDir(ctx: Context, dir: File?) {
            ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().apply {
                if (dir == null) remove(KEY_INSTALL_DIR) else putString(KEY_INSTALL_DIR, dir.absolutePath)
            }.apply()
        }

        /** Null when games can be installed into [dir] (it can be made and written to), else why not. */
        fun folderProblem(dir: File): String? {
            if (StoragePaths.missingVolume(dir.path) != null) return driveAway()
            if (StorageVolumes.readOnly(dir)) return tr("the drive is connected for reading only. With NTFS this happens when Windows did " +
                "not let go of it: in Windows use \"Safely remove\", or check the drive for errors, and connect it again",
                "накопитель подключён только для чтения. С NTFS так бывает, если Windows его не отпустила: в Windows выберите " +
                    "«Безопасное извлечение» или проверьте диск на ошибки и подключите снова",
                "накопичувач підключено лише для читання. З NTFS так буває, якщо Windows його не відпустила: у Windows виберіть " +
                    "«Безпечне вилучення» або перевірте диск на помилки й підключіть знову")
            if (!dir.isDirectory && !dir.mkdirs()) return tr("the folder cannot be created", "папку не удаётся создать", "папку не вдається створити")
            val probe = File(dir, ".machlator_write_test")
            return try {
                probe.writeText("x")
                probe.delete()
                null
            } catch (e: Exception) {
                tr("the app cannot write there", "приложение не может туда писать", "застосунок не може туди писати") +
                    (e.message?.let { " ($it)" } ?: "")
            }
        }

        fun driveAway(): String = tr("the drive is not connected", "накопитель не подключён", "накопичувач не підключено")

        /**
         * The storage volume a path lies on ([StoragePaths.volumeRoot]): an image is only used up
         * in place when the game is unpacked onto the same volume; onto another one the game needs its full size there.
         */
        fun volumeOf(f: File): String {
            val p = f.absolutePath.let { if (it == "/sdcard" || it.startsWith("/sdcard/")) "/storage/emulated/0" + it.removePrefix("/sdcard") else it }
            return StoragePaths.volumeRoot(p) ?: ("/" + p.trimStart('/').substringBefore('/'))
        }

        /** Free bytes on the volume of [dir] (asked of its nearest folder that exists). */
        fun freeBytes(dir: File): Long {
            if (StoragePaths.missingVolume(dir.path) != null) return 0L
            var d: File? = dir
            while (d != null && !d.exists()) d = d.parentFile
            return runCatching { StatFs((d ?: Environment.getExternalStorageDirectory()).path).availableBytes }.getOrDefault(0L)
        }
    }

    private fun dp(v: Int): Int = (v * activity.resources.displayMetrics.density).toInt()
    private fun installer() = DmgInstallJob.installer(activity)
    private fun mib(bytes: Long): String =
        if (bytes >= 1024L * 1024 * 1024) String.format(java.util.Locale.US, tr("%.1f GB", "%.1f ГБ", "%.1f ГБ"), bytes / 1073741824.0)
        else tr("${bytes / (1024 * 1024)} MB", "${bytes / (1024 * 1024)} МБ", "${bytes / (1024 * 1024)} МБ")

    /**
     * A document picked in the system's file picker -> its path, when it lies in storage that has paths
     * ("primary:Download/Game.dmg"). The image must be a real file: it is cut while it is unpacked.
     */
    fun documentPath(uri: Uri): String? {
        if (uri.scheme == "file") return uri.path
        val id = runCatching { DocumentsContract.getDocumentId(uri) }.getOrNull()
        if (id != null) {
            val colon = id.indexOf(':')
            if (colon > 0) {
                val volume = id.substring(0, colon)
                val rest = id.substring(colon + 1)
                when {
                    volume == "primary" -> return "/storage/emulated/0/$rest"
                    volume == "raw" -> return rest
                    // A memory card or a USB drive: no other provider names its files "<volume>:<path>".
                    uri.authority == "com.android.externalstorage.documents" ->
                        StorageVolumes.resolve(activity, id, folder = false).path?.let { return it }
                    // "Downloads", "Recent" and the media categories (user report, 2026-12-09:
                    // com.android.providers.media.documents/document/document:352442, and the Downloads
                    // provider's "msf:<id>"): the id is the file's row in MediaStore, whose DATA column is its path
                    // (readable with all-files access).
                    rest.all { it.isDigit() } && rest.isNotEmpty() -> mediaStorePath(rest.toLong())?.let { return it }
                }
            } else if (id.isNotEmpty() && id.all { it.isDigit() }) {
                // An older Downloads provider: a plain number; the provider itself may answer _data.
                queryData(uri)?.let { return it }
            }
        }
        return queryData(uri)
    }

    private fun mediaStorePath(rowId: Long): String? = runCatching {
        val files = android.provider.MediaStore.Files.getContentUri("external")
        activity.contentResolver.query(files, arrayOf(android.provider.MediaStore.MediaColumns.DATA),
            "${android.provider.BaseColumns._ID}=?", arrayOf(rowId.toString()), null)?.use { c ->
            if (c.moveToFirst()) c.getString(0) else null
        }
    }.getOrNull()?.takeIf { it.isNotEmpty() && File(it).isFile }

    private fun queryData(uri: Uri): String? = runCatching {
        activity.contentResolver.query(uri, arrayOf("_data"), null, null, null)?.use { c ->
            if (c.moveToFirst() && c.columnCount > 0) c.getString(0) else null
        }
    }.getOrNull()?.takeIf { it.isNotEmpty() && File(it).isFile }

    /** Reads the image (off the UI thread) and asks how to install what it holds. */
    fun offer(image: File) {
        if (DmgInstallJob.running || installer().pending() != null) {
            DmgLog.i(activity, "${image.name} not opened: another installation is not finished")
            Toast.makeText(activity, tr("Another installation is not finished yet", "Другая установка ещё не закончена",
                "Інше встановлення ще не завершено"), Toast.LENGTH_LONG).show()
            return
        }
        val wait = AlertDialog.Builder(activity)
            .setTitle(tr("Reading the image", "Читаю образ", "Читаю образ"))
            .setMessage(image.name)
            .setCancelable(false)
            .show()
        Thread {
            DmgLog.i(activity, "reading ${image.path}: ${DmgLog.place(image)}")
            val began = System.nanoTime()
            val found = runCatching { installer().bundlesIn(image) }
            found.onSuccess { l -> DmgLog.i(activity, "it holds ${l.joinToString { "${it.name} (${it.fileSystem}, ${it.files} files, ${it.bytes} bytes, " +
                "${it.foreignCpu?.let { c -> "only $c" } ?: "arm64"})" }.ifEmpty { "no .app" }}, read in ${(System.nanoTime() - began) / 1_000_000} ms") }
                .onFailure { DmgLog.failed(activity, "reading", it, image) }
            activity.runOnUiThread {
                if (wait.isShowing) wait.dismiss()
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                val list = found.getOrNull()
                when {
                    list == null -> problem(tr("This image cannot be installed", "Этот образ установить нельзя", "Цей образ встановити не можна"),
                        found.exceptionOrNull()?.let { DmgLog.words(it) } ?: "?")
                    list.isEmpty() -> problem(tr("No game in the image", "В образе нет игры", "В образі немає гри"),
                        tr("${image.name} holds no .app folder with Contents/Info.plist.",
                            "В ${image.name} нет папки .app с Contents/Info.plist.",
                            "У ${image.name} немає папки .app із Contents/Info.plist."))
                    list.size == 1 -> chosen(image, list[0])
                    else -> AlertDialog.Builder(activity)
                        .setTitle(tr("Which one to install?", "Что установить?", "Що встановити?"))
                        .setItems(list.map { "${it.name} · ${mib(it.bytes)}" }.toTypedArray()) { _, i -> chosen(image, list[i]) }
                        .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                        .show()
                }
            }
        }.start()
    }

    /**
     * Before anything is asked about the installation: a game with no arm64 program cannot run here, and installing it
     * would use its image up for nothing.
     */
    private fun chosen(image: File, found: DmgInstaller.Found) {
        val cpu = found.foreignCpu ?: return confirm(image, found)
        AlertDialog.Builder(activity)
            .setTitle(tr("This game will not run", "Эта игра не запустится", "Ця гра не запуститься"))
            .setMessage(tr("${found.name} in this image is built for $cpu only (Macs with Intel processors). Machlator runs games built " +
                "for Apple Silicon (arm64). The image has not been changed.",
                "${found.name} в этом образе собрана только под $cpu (Mac с процессорами Intel). Machlator запускает игры, собранные " +
                    "для Apple Silicon (arm64). Образ не изменён.",
                "${found.name} у цьому образі зібрано лише під $cpu (Mac із процесорами Intel). Machlator запускає ігри, зібрані " +
                "для Apple Silicon (arm64). Образ не змінено."))
            .setPositiveButton("OK", null)
            .setNeutralButton(tr("Install anyway", "Всё равно установить", "Усе одно встановити")) { _, _ -> confirm(image, found) }
            .show()
    }

    private fun problem(title: String, text: String) {
        DmgLog.i(activity, "shown: $title: ${text.replace('\n', ' ')}")
        AlertDialog.Builder(activity).setTitle(title).setMessage(text).setPositiveButton("OK", null).show()
    }

    /**
     * Asks where and how to install. [into] = the folder games go into, chosen for this installation; null = the
     * launcher's default (Settings). The game gets a folder of its own inside: <folder>/<Name>/<Name>.app, so that its
     * logs, written beside the .app, do not mix with another game's.
     */
    private fun confirm(image: File, found: DmgInstaller.Found, into: File? = null) {
        val title = found.name.removeSuffix(".app")
        val base = into ?: defaultInstallDir(activity)
        val destParent = File(base, title)
        val dest = File(destParent, found.name)
        val elsewhere = { pickFolder { chosen -> confirm(image, found, chosen) } }
        if (dest.exists()) {
            AlertDialog.Builder(activity)
                .setTitle(tr("Already there", "Уже есть", "Уже є"))
                .setMessage(tr("${dest.absolutePath} exists. Remove it first, add it to the library with \"Folder with a game\", " +
                    "or install into another folder.", "${dest.absolutePath} уже существует. Удалите её, добавьте в библиотеку через " +
                    "«Папка с игрой» или установите в другую папку.",
                        "${dest.absolutePath} уже існує. Видаліть її, додайте до бібліотеки через «Папка з грою» або " +
                        "встановіть в іншу папку."))
                .setPositiveButton("OK", null)
                .setNeutralButton(tr("Another folder…", "Другая папка…", "Інша папка…")) { _, _ -> elsewhere() }
                .show()
            return
        }
        // An image is used up in place: that saves room only when the game lands on the image's own volume. Onto
        // another volume (a memory card) the game needs its full size there, whatever happens to the image.
        val sameVolume = volumeOf(image) == volumeOf(base)
        val free = freeBytes(base)
        val keepNeeds = found.bytes + 256L * 1024 * 1024
        // Using the image up frees the image's own size and no more: a compressed image holds a game larger than
        // itself, and the difference has to be free (DmgInstaller.consumingRoom works out the exact figure).
        val consumeNeeds = if (sameVolume && found.consumeRoom >= 0) found.consumeRoom else keepNeeds
        // An APFS image is not used up until reading APFS has been proven on a real image (DmgInstaller).
        val keepOnly = found.fileSystem == "APFS" && !DmgInstaller.APFS_CONSUMING_VERIFIED

        val pad = dp(24)
        val content = LinearLayout(activity).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(pad, dp(8), pad, 0)
        }
        content.addView(TextView(activity).apply {
            text = tr("Where: ${dest.absolutePath}\nFree there: ${mib(free)}", "Куда: ${dest.absolutePath}\nСвободно там: ${mib(free)}",
                "Куди: ${dest.absolutePath}\nВільно там: ${mib(free)}")
            textSize = 13.5f
            setLineSpacing(0f, 1.15f)
            setTextIsSelectable(true)
        })
        fun note(text: String, color: Int? = null) = content.addView(TextView(activity).apply {
            this.text = text
            textSize = 12.5f
            setLineSpacing(0f, 1.15f)
            setPadding(0, dp(8), 0, 0)
            if (color != null) setTextColor(color)
        })
        // Links inside the game: shared storage has none, so each becomes a copy of what it points at.
        if (found.links > 0) {
            note(tr("Links inside the game: ${found.links}. The phone's storage has no links, so each is installed as a copy of " +
                "what it points at (counted in the size above).",
                "Ссылок внутри игры: ${found.links}. В памяти телефона ссылок нет, поэтому каждая ставится копией того, на что " +
                    "указывает (это учтено в размере выше).",
                "Посилань усередині гри: ${found.links}. У пам'яті телефона посилань немає, тому кожне ставиться копією " +
                "того, на що вказує (це враховано в розмірі вище)."))
        }
        if (found.skipped.isNotEmpty()) {
            note(tr("${found.skipped.size} link(s) cannot be followed and will be left out; the game may miss them:\n",
                "Ссылок, по которым нельзя пройти: ${found.skipped.size}. Они будут пропущены, игре их может не хватить:\n",
                "Посилань, якими не можна пройти: ${found.skipped.size}. Їх буде пропущено, грі їх може забракнути:\n") +
                found.skipped.take(5).joinToString("\n") + (if (found.skipped.size > 5) "\n…" else ""), Ui.WARN)
        }
        var mode = if (keepOnly || (free >= keepNeeds && free - keepNeeds > 8L * 1024 * 1024 * 1024)) 1 else 0
        if (keepOnly) {
            content.addView(TextView(activity).apply {
                text = tr("This image holds an APFS volume. Reading APFS is new, so the image is kept untouched: the game needs " +
                    "${mib(keepNeeds)} free. If the game does not start afterwards, the image is still there.",
                    "В этом образе том APFS. Чтение APFS новое, поэтому образ не трогается: игре нужно ${mib(keepNeeds)} " +
                        "свободного места. Если игра потом не запустится, образ останется цел.",
                    "У цьому образі том APFS. Читання APFS нове, тому образ не чіпається: грі потрібно ${mib(keepNeeds)} " +
                    "вільного місця. Якщо гра потім не запуститься, образ залишиться цілим.")
                textSize = 13f
                setLineSpacing(0f, 1.15f)
                setPadding(0, dp(12), 0, 0)
            })
        } else {
            val group = android.widget.RadioGroup(activity).apply { setPadding(0, dp(10), 0, 0) }
            val labels = listOf(
                tr("Use the image up while unpacking (needs ${mib(consumeNeeds)} free)", "Расходовать образ по мере распаковки (нужно ${mib(consumeNeeds)} свободно)",
                    "Витрачати образ у міру розпакування (потрібно ${mib(consumeNeeds)} вільно)"),
                tr("Keep the image (needs ${mib(keepNeeds)} free)", "Оставить образ (нужно ${mib(keepNeeds)} свободно)",
                    "Залишити образ (потрібно ${mib(keepNeeds)} вільно)"),
            )
            labels.forEachIndexed { i, label ->
                group.addView(android.widget.RadioButton(activity).apply {
                    id = 1000 + i
                    text = label
                    textSize = 13.5f
                })
            }
            group.check(1000 + mode)
            group.setOnCheckedChangeListener { _, id -> mode = id - 1000 }
            content.addView(group)
            if (sameVolume && found.bytes > found.imageBytes + 512L * 1024 * 1024) {
                note(tr("The image is compressed: the game (${mib(found.bytes)}) is larger than the image (${mib(found.imageBytes)}). " +
                    "Using the image up frees only the image's size, so the difference must be free.",
                    "Образ сжат: игра (${mib(found.bytes)}) больше образа (${mib(found.imageBytes)}). Расходование освобождает " +
                        "только размер самого образа, поэтому разница должна быть свободна.",
                    "Образ стиснуто: гра (${mib(found.bytes)}) більша за образ (${mib(found.imageBytes)}). Витрачання " +
                    "звільняє лише розмір самого образу, тому різниця має бути вільна."))
            }
            // What stands between "use the image up" and a lost image: the check made before the first cut.
            if (found.sealed) {
                note(tr("Before an image is used up it is checked whole: against its own checksum, and every file against the " +
                    "hashes its publisher signed. If anything differs, nothing is changed.",
                    "Перед расходованием образ проверяется целиком: по своей контрольной сумме, а каждый файл — по хешам, " +
                        "подписанным издателем. Если что-то не сходится, ничего не меняется.",
                    "Перед витрачанням образ перевіряється повністю: за своєю контрольною сумою, а кожен файл — за хешами, " +
                    "підписаними видавцем. Якщо щось не сходиться, нічого не змінюється."))
            } else {
                note(tr("This game carries no publisher's signature. Before the image is used up it is checked against its own " +
                    "checksum only: that the files will be laid out right cannot be checked beforehand. If the image is hard " +
                    "to get again, keep it.",
                    "У этой игры нет подписи издателя. Перед расходованием образ проверяется только по своей контрольной " +
                        "сумме: правильность раскладки файлов заранее проверить нечем. Если образ трудно достать заново — " +
                        "оставьте его.",
                    "У цієї гри немає підпису видавця. Перед витрачанням образ перевіряється лише за своєю контрольною " +
                    "сумою: правильність розкладки файлів заздалегідь перевірити нічим. Якщо образ важко дістати знову — " +
                    "залиште його."), Ui.WARN)
            }
            if (!sameVolume) {
                content.addView(TextView(activity).apply {
                    text = tr("The image and the game's folder are on different storage: the game needs its full size where it is " +
                        "installed; using the image up only frees room where the image lies.",
                        "Образ и папка игры на разных накопителях: место под всю игру нужно там, куда она ставится; расходование " +
                            "образа освобождает место только там, где лежит образ.",
                        "Образ і папка гри на різних накопичувачах: місце під усю гру потрібне там, куди вона ставиться; " +
                        "витрачання образу звільняє місце лише там, де лежить образ.")
                    textSize = 12.5f
                    setLineSpacing(0f, 1.15f)
                    setPadding(0, dp(8), 0, 0)
                })
            }
        }
        AlertDialog.Builder(activity)
            .setTitle(tr("Install $title (${mib(found.bytes)})?", "Установить $title (${mib(found.bytes)})?",
                "Встановити $title (${mib(found.bytes)})?"))
            .setView(content)
            .setNeutralButton(tr("Another folder…", "Другая папка…", "Інша папка…")) { _, _ -> elsewhere() }
            .setPositiveButton(tr("Install", "Установить", "Встановити")) { _, _ ->
                val need = if (mode == 0) consumeNeeds else keepNeeds
                val why = folderProblem(base)
                if (why != null) {
                    problem(tr("This folder cannot be used", "Эту папку использовать нельзя", "Цю папку використати не можна"), "${base.absolutePath}: $why")
                } else if (free < need) {
                    problem(tr("Not enough room", "Не хватает места", "Не вистачає місця"), tr("Free: ${mib(free)}, needed: ${mib(need)}. Choose " +
                        "another folder with \"Another folder…\", or free some room.", "Свободно: ${mib(free)}, нужно: ${mib(need)}. " +
                        "Выберите другую папку кнопкой «Другая папка…» или освободите место.",
                            "Вільно: ${mib(free)}, потрібно: ${mib(need)}. Виберіть іншу папку кнопкою «Інша папка…» або " +
                            "звільніть місце."))
                } else if (mode == 0) {
                    AlertDialog.Builder(activity)
                        .setTitle(tr("The image will be destroyed", "Образ будет уничтожен", "Образ буде знищено"))
                        .setMessage(tr("${image.name} is cut down while the game is unpacked and is gone at the end. It cannot " +
                            "be used for anything else from the first minute on. The installation can be paused, and it " +
                            "continues after the app or the phone restarts; but it cannot be undone: cancelling it later " +
                            "deletes both the unpacked part and what is left of the image.\n\nGame: ${dest.absolutePath}",
                            "${image.name} укорачивается по мере распаковки игры и в конце исчезает. Уже с первой минуты " +
                                "использовать его для чего-то ещё нельзя. Установку можно поставить на паузу, она продолжится и " +
                                "после перезапуска приложения или телефона; но отменить её нельзя: отмена позже удалит и " +
                                "распакованную часть, и остаток образа.\n\nИгра: ${dest.absolutePath}",
                            "${image.name} вкорочується в міру розпакування гри і в кінці зникає. Уже з першої хвилини " +
                            "використати його для чогось іще не можна. Встановлення можна поставити на паузу, воно " +
                            "продовжиться і після перезапуску застосунку чи телефона; але скасувати його не можна: " +
                            "скасування пізніше видалить і розпаковану частину, і залишок образу.\n\nГра: ${dest.absolutePath}"))
                        .setPositiveButton(tr("Install", "Установить", "Встановити")) { _, _ -> begin(image, found, destParent, keep = false) }
                        .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
                        .show()
                } else {
                    begin(image, found, destParent, keep = true)
                }
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    private fun begin(image: File, found: DmgInstaller.Found, destParent: File, keep: Boolean) {
        Thread {
            val plan = runCatching {
                destParent.mkdirs()
                installer().plan(image, found.volumePath, destParent, keep)
            }.onFailure { DmgLog.failed(activity, "laying the installation of ${found.name} out", it, image, destParent) }
            activity.runOnUiThread {
                val p = plan.getOrNull()
                if (p == null) {
                    problem(tr("This image cannot be installed", "Этот образ установить нельзя", "Цей образ встановити не можна"), plan.exceptionOrNull()?.let { DmgLog.words(it) } ?: "?")
                } else {
                    DmgInstallJob.start(activity, p)
                    // No service keeps this work alive: said once, where the card used to say it all the time.
                    Toast.makeText(activity, tr("Keep the app open while it installs: closed, the installation pauses and continues later.",
                        "Не закрывайте приложение, пока идёт установка: иначе она встанет на паузу и продолжится позже.",
                        "Не закривайте застосунок, доки триває встановлення: інакше воно стане на паузу й продовжиться пізніше."),
                        Toast.LENGTH_LONG).show()
                    onLibraryChanged()
                }
            }
        }.start()
    }

    // ---------------------------------------------------------------- the installation among the library's games

    /**
     * The installation as the library lists it (user, 2026-12-10: a card among the games, like an installation from a
     * store or a deletion; up to 0.2.95 it was a panel of its own above the list). [running]: at work now; otherwise it
     * waits to be continued ([failed]: it stopped on an error). [removing]: cancelled, its files are being deleted.
     */
    class Item(val key: String, val name: String, val running: Boolean, val failed: Boolean, val removing: Boolean,
               val plan: DmgInstaller.Plan?, val done: Long, val total: Long)

    // The journal of a paused installation lists every file of the game: it is read once, not at every repaint.
    private var pausedStamp = -1L
    private var pausedItem: Item? = null

    /** The installation at work, waiting or being cancelled; null when there is none. */
    fun item(): Item? {
        val job = DmgInstallJob
        job.discarding?.let { return Item("dmg:discard", it, running = false, failed = false, removing = true, plan = null, done = 0, total = 0) }
        if (job.running) {
            pausedStamp = -1L
            return Item("dmg:" + (job.dest?.path ?: job.name), job.name, running = true, failed = false, removing = false,
                plan = job.plan, done = job.done, total = job.total)
        }
        val dir = DmgInstallJob.journalDir(activity)
        val stamp = if (dir.isDirectory) dir.lastModified() * 31 + (dir.list()?.size ?: 0) else 0L
        if (stamp != pausedStamp) {
            pausedStamp = stamp
            val p = runCatching { installer().pending() }.getOrNull()
            pausedItem = if (p == null) null else {
                val (d, t) = runCatching { installer().imageProgress(p) }.getOrDefault(0L to 0L)
                Item("dmg:" + p.dest.path, p.dest.name.removeSuffix(".app"), running = false, failed = false, removing = false, plan = p, done = d, total = t)
            }
        }
        val paused = pausedItem ?: return null
        return if (job.error == null) paused
        else Item(paused.key, paused.name, running = false, failed = true, removing = false, plan = paused.plan, done = paused.done, total = paused.total)
    }

    /** What decides how the card looks (the library rebuilds its list when this changes). */
    fun signature(i: Item): String = "${i.key}:${i.running}:${i.failed}:${i.removing}:${DmgInstallJob.pausing}"

    fun share(i: Item): Float {
        val d = if (i.running) DmgInstallJob.done else i.done
        val t = if (i.running) DmgInstallJob.total else i.total
        return if (t > 0) (d.toDouble() / t).coerceIn(0.0, 1.0).toFloat() else 0f
    }

    /** The line under the name: what is being done and how far it is. */
    fun status(i: Item): String {
        val job = DmgInstallJob
        val d = if (i.running) job.done else i.done
        val t = if (i.running) job.total else i.total
        val percent = if (t > 0) " · ${d * 100 / t}%" else ""
        return when {
            i.removing -> tr("Cancelling: deleting what was unpacked…", "Отмена: удаление распакованного…", "Скасування: видалення розпакованого…")
            job.pausing -> tr("Pausing…", "Ставится на паузу…", "Ставиться на паузу…")
            i.running && job.phase == DmgInstaller.PHASE_VERIFY -> tr("Checking the image", "Проверка образа", "Перевірка образу") + percent
            i.running -> tr("Installing", "Установка", "Встановлення") + if (t > 0) " · ${mib(d)} / ${mib(t)}$percent" else ""
            i.failed -> tr("Stopped: tap for details", "Остановлена: нажмите", "Зупинено: натисніть")
            else -> tr("Paused", "На паузе", "На паузі") + percent
        }
    }

    /** A tap on the card: pause what runs, continue what waits, show why what stopped did. */
    fun tapped(i: Item) {
        val plan = i.plan
        when {
            i.removing || DmgInstallJob.pausing -> {}
            i.running -> {
                DmgInstallJob.requestPause()
                onLibraryChanged()
            }
            i.failed && plan != null -> showStopped(plan)
            plan != null -> resume(plan)
        }
    }

    private fun resume(plan: DmgInstaller.Plan) {
        DmgInstallJob.error = null
        DmgInstallJob.start(activity, plan)
        onLibraryChanged()
    }

    private fun showStopped(plan: DmgInstaller.Plan) {
        AlertDialog.Builder(activity)
            .setTitle(tr("The installation stopped", "Установка остановилась", "Встановлення зупинилося"))
            .setMessage((DmgInstallJob.error ?: "") + "\n\n" + plan.dest.absolutePath)
            .setPositiveButton(tr("Continue", "Продолжить", "Продовжити")) { _, _ -> resume(plan) }
            .setNeutralButton(tr("Cancel the installation", "Отменить установку", "Скасувати встановлення")) { _, _ -> cancel(plan) }
            .setNegativeButton(tr("Close", "Закрыть", "Закрити"), null)
            .show()
    }

    /** The cross on the card: asks, then stops the installation (if it runs) and deletes what it unpacked. */
    fun cancel(i: Item) {
        i.plan?.let { cancel(it) }
    }

    private fun cancel(plan: DmgInstaller.Plan) {
        val cut = runCatching { installer().readState().cutStarted }.getOrDefault(false) && !plan.keepImage
        val name = plan.dest.name.removeSuffix(".app")
        AlertDialog.Builder(activity)
            .setTitle(tr("Cancel the installation?", "Отменить установку?", "Скасувати встановлення?"))
            .setMessage(if (cut) tr("The unpacked part of the game AND what is left of ${plan.image.name} will be deleted: " +
                "the image is already cut and cannot be used again.",
                "Будут удалены и распакованная часть игры, И остаток ${plan.image.name}: образ уже укорочен, использовать его снова нельзя.",
                "Буде видалено і розпаковану частину гри, І залишок ${plan.image.name}: образ уже вкорочено, використати його знову не можна.")
            else tr("The unpacked part of the game will be deleted. ${plan.image.name} stays as it is.",
                "Распакованная часть игры будет удалена. ${plan.image.name} останется как есть.",
                "Розпаковану частину гри буде видалено. ${plan.image.name} залишиться як є."))
            .setPositiveButton(tr("Cancel and delete", "Отменить и удалить", "Скасувати й видалити")) { _, _ ->
                // Red at once: the card says what is happening while the worker stops and the files go.
                DmgInstallJob.discarding = name
                DmgInstallJob.requestPause()
                onLibraryChanged()
                val app = activity.applicationContext
                Thread({
                    try {
                        while (DmgInstallJob.running) Thread.sleep(100)
                        DmgInstallJob.installer(app).abandon()
                        DmgInstallJob.error = null
                    } finally {
                        DmgInstallJob.discarding = null
                        DmgInstallJob.listener?.invoke()
                    }
                }, "mlr-dmg-cancel").start()
            }
            .setNegativeButton(tr("Keep installing", "Продолжить установку", "Продовжити встановлення"), null)
            .show()
    }

    /**
     * Called at every change of the installation: the screen stays on while it works, a finished one is taken into the
     * library, and an end that leaves no card to say it on (a failure with nothing to continue, a remark about a
     * finished installation) is said in a window, once.
     */
    fun settle() {
        val job = DmgInstallJob
        if (job.running || StoreJob.active != null) activity.window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        else activity.window.clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        job.finished?.let {
            job.finished = null
            val name = it.name.removeSuffix(".app")
            Toast.makeText(activity, tr("$name installed", "$name установлена", "$name встановлено"), Toast.LENGTH_LONG).show()
            activity.window.decorView.post { onLibraryChanged() }
        }
        if (job.running || job.discarding != null || activity.isFinishing || activity.isDestroyed) return
        val error = job.error
        val notice = job.notice
        if (error != null && item() == null) {
            job.error = null
            problem(tr("Installation failed", "Установка не удалась", "Встановлення не вдалося"), error)
        } else if (error == null && notice != null) {
            job.notice = null
            problem(tr("Installed with a remark", "Установлено с замечанием", "Встановлено із зауваженням"), notice)
        }
    }
}
