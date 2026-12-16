package com.K1rAQu.Machlator

import android.app.Activity
import android.app.AlertDialog
import android.content.Context
import android.net.Uri
import android.provider.OpenableColumns
import android.widget.Toast
import java.io.File

/**
 * Components shared by every game, kept in the app's own storage: Vulkan driver packages ([DriverStore]) and the
 * player's Lossless.dll for LSFG frame generation. The launcher's Components tab installs and removes them; a game's
 * screen only chooses among what is installed.
 */
object Components {
    /** The player's own Lossless.dll, copied into the app's data (never part of the APK). */
    fun lsfgDll(ctx: Context): File = File(GameLibrary.sharedLsfgDir(ctx), "Lossless.dll")

    fun displayName(ctx: Context, uri: Uri): String {
        ctx.contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use { c ->
            if (c.moveToFirst()) c.getString(0)?.let { return it }
        }
        return uri.lastPathSegment?.substringAfterLast('/') ?: "file"
    }

    /** Unpacks an adrenotools driver package picked by the player; [then] runs on the UI thread after either outcome. */
    fun installDriver(activity: Activity, uri: Uri, then: (DriverStore.Driver?) -> Unit) {
        val name = displayName(activity, uri)
        val progress = AlertDialog.Builder(activity)
            .setTitle(tr("Installing the driver", "Установка драйвера", "Встановлення драйвера"))
            .setMessage(tr("Unpacking $name…", "Распаковка $name…", "Розпакування $name…"))
            .setCancelable(false)
            .show()
        Thread {
            val result = runCatching { DriverStore.install(activity, uri, name) }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                progress.dismiss()
                result.onSuccess { d ->
                    Toast.makeText(activity, tr("Installed: ${d.name}", "Установлен: ${d.name}", "Встановлено: ${d.name}"), Toast.LENGTH_LONG).show()
                    then(d)
                }.onFailure { e ->
                    AlertDialog.Builder(activity)
                        .setTitle(tr("Could not install", "Не удалось установить", "Не вдалося встановити"))
                        .setMessage("$name\n\n${e.message ?: e.javaClass.simpleName}")
                        .setPositiveButton("OK", null)
                        .show()
                    then(null)
                }
            }
        }.start()
    }

    fun confirmDeleteDriver(activity: Activity, d: DriverStore.Driver, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(tr("Delete the driver?", "Удалить драйвер?", "Видалити драйвер?"))
            .setMessage(tr("${d.name}\n\nThe driver's files will be deleted from the app's storage. Games that use it " +
                "go back to the system driver.",
                "${d.name}\n\nФайлы драйвера будут удалены из памяти приложения. Игры, которые его используют, " +
                    "вернутся на системный драйвер.",
                "${d.name}\n\nФайли драйвера буде видалено з пам'яті застосунку. Ігри, які його використовують, " +
                "повернуться на системний драйвер."))
            .setPositiveButton(tr("Delete", "Удалить", "Видалити")) { _, _ ->
                if (!DriverStore.delete(activity, d.id)) {
                    Toast.makeText(activity, tr("Could not delete", "Не удалось удалить", "Не вдалося видалити"), Toast.LENGTH_SHORT).show()
                }
                then()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    /** Copies the picked file into the app's data after checking that it is a Windows DLL; [then] on the UI thread. */
    fun installLsfgDll(activity: Activity, uri: Uri, then: () -> Unit) {
        val name = displayName(activity, uri)
        Thread {
            val result = runCatching {
                val dir = GameLibrary.sharedLsfgDir(activity).apply { mkdirs() }
                val tmp = File(dir, "Lossless.dll.tmp")
                activity.contentResolver.openInputStream(uri)?.use { input -> tmp.outputStream().use { input.copyTo(it) } }
                    ?: error(tr("the file cannot be opened", "файл не открывается", "файл не відкривається"))
                val head = ByteArray(2)
                tmp.inputStream().use { it.read(head) }
                if (tmp.length() < 64 * 1024 || head[0] != 'M'.code.toByte() || head[1] != 'Z'.code.toByte()) {
                    tmp.delete()
                    error(tr("this is not Lossless.dll (no MZ header, or the file is too small)",
                        "это не Lossless.dll (нет заголовка MZ или файл слишком мал)",
                        "це не Lossless.dll (немає заголовка MZ або файл замалий)"))
                }
                val target = lsfgDll(activity)
                target.delete()
                // The translated shaders belong to the previous file.
                File(dir, "shaders.cache").delete()
                if (!tmp.renameTo(target)) error(tr("could not save the file", "не удалось сохранить файл", "не вдалося зберегти файл"))
                target.length()
            }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                result.onSuccess { size ->
                    Toast.makeText(activity, tr("$name installed (${sizeText(size)})", "$name установлен (${sizeText(size)})",
                        "$name встановлено (${sizeText(size)})"),
                        Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    AlertDialog.Builder(activity).setTitle("Lossless.dll").setMessage("$name: ${e.message}")
                        .setPositiveButton("OK", null).show()
                }
                then()
            }
        }.start()
    }

    fun deleteLsfg(ctx: Context) {
        GameLibrary.sharedLsfgDir(ctx).deleteRecursively()
    }

    /** Asks first, like the drivers: the file is the player's own and has to be found again to bring LSFG back. */
    fun confirmDeleteLsfg(activity: Activity, then: () -> Unit) {
        AlertDialog.Builder(activity)
            .setTitle(tr("Delete Lossless.dll?", "Удалить Lossless.dll?", "Видалити Lossless.dll?"))
            .setMessage(tr("The file and the shaders translated from it will be deleted from the app's storage. LSFG frame " +
                "generation will be unavailable until the file is chosen again.",
                "Файл и переведённые из него шейдеры будут удалены из памяти приложения. Генерация кадров LSFG будет " +
                    "недоступна, пока файл не выбран снова.",
                "Файл і перекладені з нього шейдери буде видалено з пам'яті застосунку. Генерація кадрів LSFG буде " +
                "недоступна, доки файл не вибрано знову."))
            .setPositiveButton(tr("Delete", "Удалить", "Видалити")) { _, _ ->
                deleteLsfg(activity)
                then()
            }
            .setNegativeButton(tr("Cancel", "Отмена", "Скасувати"), null)
            .show()
    }

    /**
     * The FSR 4 network package (.mlrnn: weights in the format of runtime/graphics/nn/nn_vk.hpp) the player installed,
     * copied into the app's data. No weights ship with the app.
     */
    fun fsr4Package(ctx: Context): File = File(File(ctx.filesDir, "fsr4"), "fsr4.mlrnn")

    /** FSR 4 can be chosen: a package is installed or its speed test (random weights) is on. */
    fun fsr4Available(ctx: Context, live: LiveSettings): Boolean = live.fsr4Benchmark || fsr4Package(ctx).isFile

    /** The package's name from its header ("" when the file is not a package). */
    fun fsr4Name(f: File): String = runCatching {
        val head = ByteArray(FSR4_HEADER)
        f.inputStream().use { if (it.read(head) != FSR4_HEADER) return "" }
        if (!head.copyOfRange(0, 8).contentEquals(FSR4_MAGIC)) return ""
        val name = head.copyOfRange(20, 84)
        String(name, 0, name.indexOf(0).let { if (it < 0) name.size else it }, Charsets.UTF_8)
    }.getOrDefault("")

    private val FSR4_MAGIC = byteArrayOf('M'.code.toByte(), 'L'.code.toByte(), 'R'.code.toByte(), 'N'.code.toByte(),
        'N'.code.toByte(), '0'.code.toByte(), '1'.code.toByte(), 0)
    private const val FSR4_HEADER = 84  // magic 8, version / tensors / layers 12, name 64

    /**
     * Copies the picked .mlrnn into the app's data after checking its signature and version (the runtime checks the
     * rest when the game starts and writes the verdict to the log, MLR_FSR4); [then] on the UI thread.
     */
    fun installFsr4Package(activity: Activity, uri: Uri, then: () -> Unit) {
        val name = displayName(activity, uri)
        Thread {
            val result = runCatching {
                val target = fsr4Package(activity)
                val dir = target.parentFile!!.apply { mkdirs() }
                val tmp = File(dir, "fsr4.mlrnn.tmp")
                activity.contentResolver.openInputStream(uri)?.use { input -> tmp.outputStream().use { input.copyTo(it) } }
                    ?: error(tr("the file cannot be opened", "файл не открывается", "файл не відкривається"))
                val head = ByteArray(FSR4_HEADER)
                val n = tmp.inputStream().use { it.read(head) }
                val version = if (n == FSR4_HEADER) {
                    (head[8].toInt() and 0xFF) or ((head[9].toInt() and 0xFF) shl 8) or
                        ((head[10].toInt() and 0xFF) shl 16) or ((head[11].toInt() and 0xFF) shl 24)
                } else -1
                if (n != FSR4_HEADER || !head.copyOfRange(0, 8).contentEquals(FSR4_MAGIC)) {
                    tmp.delete()
                    error(tr("this is not an FSR 4 package (no MLRNN01 signature)", "это не пакет FSR 4 (нет подписи MLRNN01)",
                        "це не пакет FSR 4 (немає підпису MLRNN01)"))
                }
                if (version != 1) {
                    tmp.delete()
                    error(tr("package version $version is not supported (this build reads 1)",
                        "версия пакета $version не поддерживается (эта сборка читает 1)",
                        "версія пакета $version не підтримується (ця збірка читає 1)"))
                }
                target.delete()
                if (!tmp.renameTo(target)) error(tr("could not save the file", "не удалось сохранить файл", "не вдалося зберегти файл"))
                target.length()
            }
            activity.runOnUiThread {
                if (activity.isFinishing || activity.isDestroyed) return@runOnUiThread
                result.onSuccess { size ->
                    Toast.makeText(activity, tr("$name installed (${sizeText(size)})", "$name установлен (${sizeText(size)})",
                        "$name встановлено (${sizeText(size)})"),
                        Toast.LENGTH_LONG).show()
                }.onFailure { e ->
                    AlertDialog.Builder(activity).setTitle("FSR 4").setMessage("$name: ${e.message}")
                        .setPositiveButton("OK", null).show()
                }
                then()
            }
        }.start()
    }

    fun deleteFsr4Package(ctx: Context) {
        fsr4Package(ctx).delete()
    }
}
