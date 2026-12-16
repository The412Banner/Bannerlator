package com.K1rAQu.Machlator

import android.content.Context
import java.util.Locale

/**
 * Interface language of the launcher and the in-game panel: English, Ukrainian or Russian, chosen in the launcher
 * ("Language" on the Settings tab). Until the player chooses, it follows the phone's language (Ukrainian or Russian
 * where the phone speaks one of them, English everywhere else). Texts are written where they are used, as
 * tr("English", "Русский", "Українська"): one place to read all of them, no resource ids to keep in step.
 *
 * Each process (launcher, ":game") calls [load] when it starts; the in-game panel is built after that, so it shows
 * the language the launcher had when the game was started.
 */
object L10n {
    const val EN = "en"
    const val RU = "ru"
    const val UK = "uk"
    private const val KEY_LANGUAGE = "ui_language"

    /** The languages as the setting lists them: code and the language's own name. */
    val LANGUAGES: List<Pair<String, String>> = listOf(EN to "English", UK to "Українська", RU to "Русский")

    @Volatile
    var language: String = EN
        private set

    val russian: Boolean get() = language == RU
    val ukrainian: Boolean get() = language == UK

    /** The language for a phone whose player has not chosen one. */
    private fun ofSystem(): String = when (Locale.getDefault().language) {
        "uk" -> UK
        "ru" -> RU
        else -> EN
    }

    fun load(ctx: Context) {
        val saved = ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_LANGUAGE, null)
        language = saved?.takeIf { code -> LANGUAGES.any { it.first == code } } ?: ofSystem()
    }

    fun set(ctx: Context, code: String) {
        if (LANGUAGES.none { it.first == code }) return
        language = code
        ctx.getSharedPreferences(LogStorage.PREFS_NAME, Context.MODE_PRIVATE).edit().putString(KEY_LANGUAGE, code).apply()
    }
}

/**
 * The text in the interface language. [uk] may be left out where a text has no Ukrainian yet (it then shows in
 * English): the launcher's own screens have all three.
 */
fun tr(en: String, ru: String, uk: String? = null): String = when (L10n.language) {
    L10n.RU -> ru
    L10n.UK -> uk ?: en
    else -> en
}
