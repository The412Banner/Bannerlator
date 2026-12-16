package com.K1rAQu.Machlator

import java.util.Locale

/**
 * Numbers as the launcher's texts show them, in one place so that every screen says the same thing the same way.
 * No Android classes: only [tr] and the language.
 */

/**
 * A size for the player: "12.4 GB", "830 MB", "64 KB" (binary units, named as the phone's own screens name them).
 * Whole megabytes and kilobytes, one decimal for gigabytes.
 */
fun sizeText(bytes: Long): String {
    val b = bytes.coerceAtLeast(0)
    return when {
        b >= 1L shl 30 -> String.format(Locale.US, tr("%.1f GB", "%.1f ГБ", "%.1f ГБ"), b / 1073741824.0)
        b >= 1L shl 20 -> tr("${b shr 20} MB", "${b shr 20} МБ", "${b shr 20} МБ")
        else -> tr("${b shr 10} KB", "${b shr 10} КБ", "${b shr 10} КБ")
    }
}

/** The form of a counted noun in Russian and Ukrainian: 1 файл, 2 файла, 5 файлов (11–14 take the last form). */
fun ruForm(n: Int, one: String, few: String, many: String): String {
    val m10 = Math.floorMod(n, 10)
    val m100 = Math.floorMod(n, 100)
    return when {
        m10 == 1 && m100 != 11 -> one
        m10 in 2..4 && m100 !in 12..14 -> few
        else -> many
    }
}

/**
 * "[n] [noun]" with the noun in the form the number asks for, in the interface language. Ukrainian counts like
 * Russian (one / few / many); without its forms the English ones show.
 */
fun countText(n: Int, enOne: String, enMany: String, ruOne: String, ruFew: String, ruMany: String,
              ukOne: String? = null, ukFew: String? = null, ukMany: String? = null): String = when {
    L10n.russian -> "$n ${ruForm(n, ruOne, ruFew, ruMany)}"
    L10n.ukrainian && ukOne != null && ukFew != null && ukMany != null -> "$n ${ruForm(n, ukOne, ukFew, ukMany)}"
    else -> "$n ${if (n == 1) enOne else enMany}"
}

/** [n] files, in the interface language. */
fun filesText(n: Int): String = countText(n, "file", "files", "файл", "файла", "файлов", "файл", "файли", "файлів")
