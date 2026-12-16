package com.K1rAQu.Machlator

/**
 * Words of the ongoing "game running" notification (GameKeepAliveService), without Android classes so that a PC test
 * (tests/test_library/run_launcher_logic_test.py) can check them. The title is the running game's own name from the
 * library (its bundle's display name); nothing here names a particular game (0.2.26: Frostpunk 2 was shown as
 * "Cyberpunk 2077"). [t] is the UI's tr(en, ru, uk).
 */
object RunningGameNotice {
    /** Longest title shown; a longer name is cut with an ellipsis. */
    const val MAX_TITLE = 60
    const val APP_NAME = "Machlator"

    /** The game's name made fit for a notification title: control characters out, spaces collapsed, length capped. */
    fun cleanName(name: String?): String {
        val s = (name ?: "").map { if (it.isISOControl() || Character.isWhitespace(it)) ' ' else it }
            .joinToString("").trim().replace(Regex(" {2,}"), " ")
        return if (s.length <= MAX_TITLE) s else s.take(MAX_TITLE - 1).trimEnd() + "…"
    }

    /** Title: the game's name, or the app's when the name is unknown. */
    fun title(name: String?): String = cleanName(name).ifEmpty { APP_NAME }

    /** Second line: says the game runs in the app, or that "a game" runs when its name is unknown. */
    fun text(name: String?, t: (String, String, String) -> String): String =
        if (cleanName(name).isEmpty()) t("A game is running", "Игра запущена", "Гру запущено")
        else t("Running in $APP_NAME", "Запущена в $APP_NAME", "Запущено в $APP_NAME")
}
