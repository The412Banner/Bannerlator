package com.K1rAQu.Machlator

import android.content.Context
import android.net.Uri
import org.json.JSONObject
import java.io.File
import java.io.IOException
import java.util.zip.ZipInputStream

/**
 * Custom Vulkan drivers installed from adrenotools-style .zip packages (meta.json + driver .so files).
 * Packages are unpacked into filesDir/drivers/<id>/; the runtime loads <dir>/<libraryName> through
 * its own hook (runtime/graphics/vulkan/vk_driver_loader.cpp, docs/custom_drivers.md).
 *
 * Supported layouts (checked against real packages): meta.json + .so at the archive root
 * (Turnip / Qualcomm packages), or a per-platform folder (android/meta.json next to linux/...).
 */
object DriverStore {
    const val SYSTEM_ID = ""
    private const val INSTALL_INFO = "mlr_install.json"
    private const val EM_AARCH64 = 183

    data class Driver(
        val id: String,
        val dir: File,
        val libraryName: String,
        val name: String,
        val description: String,
        val vendor: String,
        val author: String,
        val driverVersion: String,
        val minApi: Int,
        val sizeBytes: Long,
    ) {
        val isMesa: Boolean get() = vendor.contains("mesa", ignoreCase = true) ||
            libraryName.contains("freedreno", ignoreCase = true) || name.contains("turnip", ignoreCase = true)
    }

    fun root(ctx: Context): File = File(ctx.filesDir, "drivers").apply { mkdirs() }

    fun list(ctx: Context): List<Driver> =
        root(ctx).listFiles { f -> f.isDirectory && !f.name.startsWith(".") }
            ?.mapNotNull { read(it) }
            ?.sortedBy { it.name.lowercase() }
            .orEmpty()

    fun find(ctx: Context, id: String): Driver? =
        if (id.isEmpty()) null else File(root(ctx), id).takeIf { it.isDirectory }?.let { read(it) }

    fun delete(ctx: Context, id: String): Boolean {
        if (id.isEmpty() || id.contains('/') || id.startsWith(".")) return false
        return File(root(ctx), id).deleteRecursively()
    }

    private fun read(dir: File): Driver? {
        val info = File(dir, INSTALL_INFO)
        if (!info.isFile) return null
        return runCatching {
            val j = JSONObject(info.readText())
            Driver(
                id = dir.name,
                dir = dir,
                libraryName = j.getString("libraryName"),
                name = j.optString("name", dir.name),
                description = j.optString("description"),
                vendor = j.optString("vendor"),
                author = j.optString("author"),
                driverVersion = j.optString("driverVersion"),
                minApi = j.optInt("minApi", 0),
                sizeBytes = dir.walkTopDown().filter { it.isFile }.sumOf { it.length() },
            )
        }.getOrNull()
    }

    /** Unpacks a driver package. Throws IOException with a user-readable reason on failure. */
    fun install(ctx: Context, uri: Uri, displayName: String): Driver {
        // Pass 1: entry names + every meta.json (small) to decide which folder is the Android driver.
        val names = mutableListOf<String>()
        val metas = mutableMapOf<String, String>()
        openZip(ctx, uri).use { zin ->
            while (true) {
                val e = zin.nextEntry ?: break
                if (e.isDirectory) continue
                names += e.name
                if (e.name == "meta.json" || e.name.endsWith("/meta.json")) {
                    metas[e.name] = zin.readBytes().toString(Charsets.UTF_8)
                }
            }
        }
        if (names.isEmpty()) throw IOException(tr("the archive is empty or not a .zip", "архив пуст или это не .zip", "архів порожній або це не .zip"))

        fun notLinux(n: String) = !n.startsWith("linux/") && !n.contains("/linux/")
        val metaPath = metas.keys.filter(::notLinux).sortedWith(
            compareBy<String>({ if (it == "meta.json") 0 else if (it.contains("android")) 1 else 2 }, { it.length }),
        ).firstOrNull()
        val meta = metaPath?.let { runCatching { JSONObject(metas[it]!!) }.getOrNull() }
        val prefix: String = when {
            metaPath != null -> metaPath.removeSuffix("meta.json")
            else -> names.filter(::notLinux)
                .firstOrNull { it.endsWith(".so") && it.substringAfterLast('/').contains("vulkan") }
                ?.let { if (it.contains('/')) it.substringBeforeLast('/') + "/" else "" }
                ?: throw IOException(tr("no meta.json and no .so with \"vulkan\" in its name", "нет meta.json и нет .so с «vulkan» в имени",
                    "немає meta.json і немає .so з «vulkan» у назві"))
        }

        val baseName = (meta?.optString("name")?.takeIf { it.isNotBlank() } ?: displayName.removeSuffix(".zip"))
        val id = uniqueId(ctx, sanitize(baseName))
        val tmp = File(root(ctx), ".tmp_$id").apply { deleteRecursively(); mkdirs() }
        try {
            // Pass 2: extract the chosen folder (flattened to the driver dir), refusing path traversal.
            openZip(ctx, uri).use { zin ->
                val canonRoot = tmp.canonicalPath + File.separator
                while (true) {
                    val e = zin.nextEntry ?: break
                    if (e.isDirectory || !e.name.startsWith(prefix)) continue
                    val rel = e.name.removePrefix(prefix)
                    if (rel.isEmpty() || rel.startsWith("/") || rel.split('/').any { it == ".." }) {
                        throw IOException(tr("invalid path in the archive: ${e.name}", "недопустимый путь в архиве: ${e.name}",
                            "неприпустимий шлях в архіві: ${e.name}"))
                    }
                    val out = File(tmp, rel)
                    if (!out.canonicalPath.startsWith(canonRoot)) throw IOException(tr("invalid path: ${e.name}", "недопустимый путь: ${e.name}",
                        "неприпустимий шлях: ${e.name}"))
                    out.parentFile?.mkdirs()
                    out.outputStream().use { zin.copyTo(it) }
                }
            }
            val lib = meta?.optString("libraryName")?.takeIf { it.isNotBlank() }
                ?: tmp.listFiles()?.map { it.name }?.firstOrNull { it.endsWith(".so") && it.contains("vulkan") }
                ?: throw IOException(tr("driver library not found", "не найден файл драйвера", "не знайдено файл драйвера"))
            val libFile = File(tmp, lib)
            if (!libFile.isFile) throw IOException(tr("the package has no $lib (named in meta.json)", "в пакете нет $lib (указан в meta.json)",
                "у пакеті немає $lib (вказаний у meta.json)"))
            checkElf(libFile)

            val info = JSONObject().apply {
                put("libraryName", lib)
                put("name", baseName)
                put("description", meta?.optString("description").orEmpty())
                put("vendor", meta?.optString("vendor").orEmpty())
                put("author", meta?.optString("author").orEmpty())
                put("driverVersion", meta?.optString("driverVersion").orEmpty())
                put("minApi", meta?.optInt("minApi", 0) ?: 0)
                put("source", displayName)
                put("packageFolder", prefix)
            }
            File(tmp, INSTALL_INFO).writeText(info.toString(2))
            val dest = File(root(ctx), id)
            if (!tmp.renameTo(dest)) throw IOException(tr("could not move it to ${dest.absolutePath}", "не удалось переместить в ${dest.absolutePath}",
                "не вдалося перемістити до ${dest.absolutePath}"))
            return read(dest) ?: throw IOException(tr("could not read the installed driver", "не удалось прочитать установленный драйвер",
                "не вдалося прочитати встановлений драйвер"))
        } catch (t: Throwable) {
            tmp.deleteRecursively()
            throw t
        }
    }

    private fun openZip(ctx: Context, uri: Uri): ZipInputStream =
        ZipInputStream(ctx.contentResolver.openInputStream(uri) ?: throw IOException(tr("could not open the file", "не удалось открыть файл",
            "не вдалося відкрити файл")))

    private fun checkElf(f: File) {
        val h = ByteArray(20)
        f.inputStream().use { if (it.read(h) != h.size) throw IOException(tr("${f.name}: file too small", "${f.name}: файл слишком мал",
            "${f.name}: файл замалий")) }
        if (h[0] != 0x7F.toByte() || h[1] != 'E'.code.toByte() || h[2] != 'L'.code.toByte() || h[3] != 'F'.code.toByte()) {
            throw IOException(tr("${f.name}: not an ELF library", "${f.name}: не ELF-библиотека", "${f.name}: не ELF-бібліотека"))
        }
        if (h[4].toInt() != 2) throw IOException(tr("${f.name}: not a 64-bit library", "${f.name}: не 64-битная библиотека",
            "${f.name}: не 64-бітна бібліотека"))
        val machine = (h[18].toInt() and 0xFF) or ((h[19].toInt() and 0xFF) shl 8)
        if (machine != EM_AARCH64) throw IOException(tr("${f.name}: architecture $machine, AArch64 needed", "${f.name}: архитектура $machine, нужна AArch64",
            "${f.name}: архітектура $machine, потрібна AArch64"))
    }

    private fun sanitize(s: String): String =
        s.replace(Regex("[^A-Za-z0-9._-]+"), "_").trim('_', '.').take(48).ifEmpty { "driver" }

    private fun uniqueId(ctx: Context, base: String): String {
        var id = base
        var n = 2
        while (File(root(ctx), id).exists()) id = "${base}_${n++}"
        return id
    }
}
