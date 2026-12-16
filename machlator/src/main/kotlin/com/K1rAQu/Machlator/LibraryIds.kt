package com.K1rAQu.Machlator

/**
 * The library's key of a game ([GameEntry.id]). It is the bundle's CFBundleIdentifier; a further bundle with the same
 * identifier that stays beside the first gets the identifier, [TAG] and the name of the folder that holds its .app
 * ("com.Hinterland.The-Long-Dark~episode5"). The game's settings, caches and saves are filed under the key, so each
 * such bundle has its own.
 *
 * Up to 0.3.58 the key was the identifier alone, and adding a bundle took every entry with that identifier out of the
 * list. The Long Dark from Steam with its WINTERMUTE add-on is three bundles in one folder, two of them with one
 * identifier (tld.app, the survival game, and tld_dlc/episode5/tld.app): the second took the place of the first, and
 * the survival game had no tile (issue 13, 2026-12-13). The same happened to a game that asked for another app of its
 * own with its identifier ([Relaunch]): the app it asked for took its tile.
 *
 * Android-free (tests/test_library runs it on the PC). Nothing here touches a game's files.
 */
object LibraryIds {
    /** Stands between the identifier and the folder's name. Not a character of a CFBundleIdentifier. */
    const val TAG = '~'

    /** The CFBundleIdentifier of the bundle a key stands for. */
    fun bundleIdOf(id: String): String = id.substringBefore(TAG)

    /** What of a library entry the decision needs. */
    class Rec(val id: String, val appDir: String)

    private fun norm(p: String): String = p.trimEnd('/')

    /** The name of the folder that holds the .app, in the characters a key keeps as a file name ([GameLibrary.safeId]). */
    fun tagOf(appDir: String): String {
        val folder = norm(appDir).substringBeforeLast('/', "").substringAfterLast('/')
        return folder.map { if (it.isLetterOrDigit() || it == '.' || it == '-' || it == '_') it else '_' }.joinToString("").ifEmpty { "2" }
    }

    /**
     * The key for the bundle [bundleId] at [appDir], added to a list that holds [entries]. An entry that has this key
     * already is the one the bundle replaces; no other entry goes.
     *
     * [beside]: the .app folders that belong with this one (the bundles of one installation, of one folder the player
     * chose, or the app that asked for this one). An entry of the same identifier at one of them stays, and the bundle
     * gets a key of its own. An entry of the same identifier anywhere else is the same game in another place (moved,
     * or a second copy): as before, the bundle takes its place and its key, so its settings and saves stay with it.
     */
    fun keyFor(entries: List<Rec>, bundleId: String, appDir: String, beside: Collection<String> = emptyList()): String {
        val path = norm(appDir)
        val same = entries.filter { bundleIdOf(it.id) == bundleId }
        same.firstOrNull { norm(it.appDir) == path }?.let { return it.id }
        val stay = beside.map { norm(it) }.toSet()
        val elsewhere = same.filter { norm(it.appDir) !in stay }
        val tagged = "$bundleId$TAG${tagOf(path)}"
        if (elsewhere.isNotEmpty()) {
            // Of several (a moved installation of several bundles): the one this bundle's own key names, then the plain one.
            return (elsewhere.firstOrNull { it.id == tagged } ?: elsewhere.firstOrNull { it.id == bundleId } ?: elsewhere.first()).id
        }
        if (same.none { it.id == bundleId }) return bundleId
        var id = tagged
        var n = 2
        while (entries.any { it.id == id }) id = "$tagged-${n++}"
        return id
    }

    /** What of a library entry [partsOf] needs: its key, its .app and the folder its installation made ("" for none). */
    class Tile(val id: String, val appDir: String, val installDir: String)

    /**
     * The entries that are further programs of a game and not games of their own, each with the key of its game:
     * the bundles in sub-folders of an installation whose folder holds exactly one bundle at its top. The Long Dark
     * from Steam is "tld.app" with "tld_dlc/episode5/tld.app" and "tld_dlc/wintermute/tld.app" under it: the game at
     * the top starts the other two from its own menu (and they start it), and Steam itself offers only "tld.app" to
     * start. The library showed three tiles for it up to 0.3.64.
     *
     * An installation with no bundle at its top (only an add-on was downloaded) or with several has no such entries:
     * every tile stays. Games the player added from a folder have no installation folder and are never parts.
     */
    fun partsOf(entries: List<Tile>): Map<String, String> {
        val out = HashMap<String, String>()
        for ((dir, group) in entries.filter { it.installDir.isNotEmpty() }.groupBy { norm(it.installDir) }) {
            if (group.size < 2) continue
            val top = group.filter { norm(it.appDir).substringBeforeLast('/', "") == dir }
            if (top.size != 1) continue
            for (e in group) if (e.id != top[0].id) out[e.id] = top[0].id
        }
        return out
    }
}
