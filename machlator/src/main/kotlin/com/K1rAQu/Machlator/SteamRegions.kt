package com.K1rAQu.Machlator

import java.util.Locale

/**
 * Steam's own list of download regions, with names a player can read. Android-free (PC test:
 * tests/test_library/run_store_logic_test.py).
 *
 * Where the list comes from: the description (appinfo) of app 7, the Steam client itself, holds "client_cell_list":
 * each download region (cell id) with a "loc_name" such as "de_frankfurt", "ru_moscow", "us_seattle" or "iceland" -
 * the list the desktop client's "Download region" setting shows (libsteamclient reads the same key: "GetCellList - no
 * client_cell_list in appinfo yet"). 0.2.18 showed bare cell numbers with server host names instead.
 */
object SteamRegions {
    class Region(val cell: Int, val token: String) {
        /** "Germany – Frankfurt", "Россия – Moscow", "Iceland". */
        fun name(russian: Boolean): String = display(token, russian)

        /** The same in the language [lang] ("en", "ru", "uk"). */
        fun nameIn(lang: String): String = display(token, lang)
    }

    /** Reads "client_cell_list" out of app 7's description as text (VDF). Empty when it is not there. */
    fun parse(appInfoText: String): List<Region> {
        val at = appInfoText.indexOf("\"client_cell_list\"")
        if (at < 0) return emptyList()
        val open = appInfoText.indexOf('{', at)
        if (open < 0) return emptyList()
        // The block ends where its braces balance.
        var depth = 0
        var end = appInfoText.length
        for (i in open until appInfoText.length) {
            when (appInfoText[i]) {
                '{' -> depth++
                '}' -> { depth--; if (depth == 0) { end = i; break } }
            }
        }
        val block = appInfoText.substring(open, end)
        val entry = Regex("\"(\\d+)\"\\s*\\{[^{}]*?\"loc_name\"\\s*\"([^\"]+)\"[^{}]*\\}")
        return entry.findAll(block).mapNotNull { m ->
            val cell = m.groupValues[1].toIntOrNull() ?: return@mapNotNull null
            if (cell <= 0) null else Region(cell, m.groupValues[2].trim().lowercase())
        }.distinctBy { it.cell }.toList()
    }

    /** Kept in the settings as "cell:token;cell:token". */
    fun encode(list: List<Region>): String = list.joinToString(";") { "${it.cell}:${it.token}" }

    fun decode(s: String): List<Region> = s.split(';').mapNotNull { e ->
        val c = e.substringBefore(':').toIntOrNull() ?: return@mapNotNull null
        val t = e.substringAfter(':', "")
        if (c <= 0 || t.isEmpty()) null else Region(c, t)
    }

    /** The list as the picker shows it: by name, the cell the logon gave marked by the caller. */
    fun sorted(list: List<Region>, russian: Boolean): List<Region> = sortedIn(list, if (russian) "ru" else "en")

    fun sortedIn(list: List<Region>, lang: String): List<Region> =
        list.sortedWith(compareBy({ it.nameIn(lang).lowercase(locale(lang)) }, { it.cell }))

    private fun locale(lang: String): Locale = if (lang == "ru" || lang == "uk") Locale.forLanguageTag(lang) else Locale.ENGLISH

    // Country codes in the tokens that are not ISO 3166 ones, or tokens whose country Valve wrote wrongly.
    private val COUNTRY_FIX = mapOf("uk" to "GB", "ua_dubai" to "AE", "in_jakarta" to "ID")

    // Tokens that name a country (or an area) without a city.
    private val WHOLE = mapOf(
        "iceland" to "IS", "israel" to "IL", "singapore" to "SG", "cambodia" to "KH", "vietnam" to "VN", "belgium" to "BE",
        "switzerland" to "CH", "luxembourg" to "LU", "panama" to "PA", "puerto_rico" to "PR", "kazakhstan" to "KZ",
        "mongolia" to "MN", "venezuela" to "VE", "ecuador" to "EC", "bolivia" to "BO", "belarus" to "BY", "portugal" to "PT",
        "bulgaria" to "BG", "croatia" to "HR", "lithuania" to "LT", "kuwait" to "KW", "maritius" to "MU", "mauritius" to "MU",
        "reunion" to "RE", "guam" to "GU", "tw_taiwan" to "TW")

    // English, Russian, Ukrainian.
    private val AREAS = mapOf(
        "caucasus" to Triple("Caucasus", "Кавказ", "Кавказ"),
        "central_asia" to Triple("Central Asia", "Центральная Азия", "Центральна Азія"),
        "pacific_islands" to Triple("Pacific Islands", "Острова Тихого океана", "Острови Тихого океану"),
        "canary_islands" to Triple("Spain – Canary Islands", "Испания – Канарские острова", "Іспанія – Канарські острови"))

    private val CITY = mapOf(
        "newyork" to "New York", "sanjose" to "San Jose", "sao_paulo" to "São Paulo", "hongkong" to "Hong Kong",
        "la" to "Los Angeles", "dc" to "Washington, D.C.", "kualalumpur" to "Kuala Lumpur", "sandiego" to "San Diego",
        "stlouis" to "St. Louis", "mexicocity" to "Mexico City", "buenosaires" to "Buenos Aires", "capetown" to "Cape Town",
        "stpetersburg" to "St. Petersburg", "portoalegre" to "Porto Alegre", "rio" to "Rio de Janeiro",
        "belohorizonte" to "Belo Horizonte", "campogrande" to "Campo Grande", "xian" to "Xi'an", "goteborg" to "Göteborg",
        "kiev" to "Kyiv", "dusseldorf" to "Düsseldorf", "malmo" to "Malmö", "zurich" to "Zürich")

    private fun country(code: String, lang: String): String {
        if (code == "US") return if (lang == "en") "US" else "США"
        if (code == "GB") return when (lang) { "ru" -> "Великобритания"; "uk" -> "Велика Британія"; else -> "UK" }
        // A code that is not a well-formed region ("XX1") has no name: it shows as it is.
        val name = runCatching { Locale.Builder().setRegion(code).build().getDisplayCountry(locale(lang)) }
            .getOrDefault("")
        return if (name.isEmpty() || name == code) code else name
    }

    private fun titled(s: String) = s.split('_').filter { it.isNotEmpty() }
        .joinToString(" ") { w -> w.replaceFirstChar { it.uppercaseChar() } }

    fun display(token: String, russian: Boolean): String = display(token, if (russian) "ru" else "en")

    fun display(token: String, lang: String): String {
        AREAS[token]?.let { return when (lang) { "ru" -> it.second; "uk" -> it.third; else -> it.first } }
        WHOLE[token]?.let { return country(it, lang) }
        val m = Regex("^([a-z]{2})_(.+)$").find(token) ?: return titled(token)
        val code = COUNTRY_FIX[token] ?: COUNTRY_FIX[m.groupValues[1]] ?: m.groupValues[1].uppercase()
        val city = CITY[m.groupValues[2]] ?: titled(m.groupValues[2])
        return "${country(code, lang)} – $city"
    }
}
