package com.K1rAQu.Machlator

/**
 * Which games a store tab shows as installed (0.2.17). An installation belongs to one store: the library entry says
 * which store put it there ([GameEntry.installedBy]), the store's id of the game ([GameEntry.storeAppId]) and the
 * folder it made ([GameEntry.installDir]). Until 0.2.16 a tab matched its rows by folder name only
 * (StoreJob.folderFor: the game's title), so a game installed from Steam showed as installed in the GOG and Epic tabs
 * as well, and a game the player added by hand into such a folder showed as installed in all of them.
 *
 * Android-free (tests/test_library runs it on the PC). Nothing here touches a game's files.
 */
object StoreInstalls {
    /** What of a library entry the check needs. */
    class Rec(val installedBy: String, val storeAppId: String, val installDir: String, val appDir: String)

    private fun norm(p: String): String = p.trimEnd('/')

    /**
     * Whether [store] ("steam", "gog", "epic") installed its game [appId], whose folder would be [folder]. An entry
     * that knows its store id matches by id only; an entry of that store from before 0.2.17 (no id yet) matches by its
     * installation folder.
     */
    fun isInstalled(entries: List<Rec>, store: String, appId: String, folder: String): Boolean {
        val f = norm(folder)
        return entries.any { e ->
            e.installedBy == store && when {
                e.storeAppId.isNotEmpty() -> e.storeAppId == appId
                else -> norm(e.installDir) == f || (e.installDir.isEmpty() && norm(e.appDir).startsWith("$f/"))
            }
        }
    }

    /**
     * Migration of entries from before 0.2.17: the store id of each entry of [store] that has none, found from the
     * store's list ([candidates]: its games' ids and the folders they would be installed into). Only a folder that
     * exactly one game of the list maps to gives an id; others stay without one (and keep matching by folder).
     * Returns index in [entries] -> id. The entries' files are not looked at or moved.
     */
    fun migrate(entries: List<Rec>, store: String, candidates: List<Pair<String, String>>): Map<Int, String> {
        val byFolder = candidates.groupBy({ norm(it.second) }, { it.first })
        val out = LinkedHashMap<Int, String>()
        entries.forEachIndexed { i, e ->
            if (e.installedBy != store || e.storeAppId.isNotEmpty() || e.installDir.isEmpty()) return@forEachIndexed
            val ids = byFolder[norm(e.installDir)]?.distinct() ?: return@forEachIndexed
            if (ids.size == 1) out[i] = ids[0]
        }
        return out
    }
}
