package com.winlator.star.store

import android.content.Context
import java.io.File

/** What the Steam client screen needs from the store to start a game the client itself installed. */
object SteamClientPlay {
    /**
     * The game's Windows executable under [dir], or null when the folder holds none. Ranked as the store ranks
     * a Steam install (name score, then the exes Steam's own launch entries run first); a tie goes to the exe
     * nearest the game folder, then the bigger one. Reads app-info when needed: worker thread only.
     */
    fun bestExe(ctx: Context, dir: File, gameName: String, appId: Int): File? {
        val found = ArrayList<File>()
        AmazonLaunchHelper.collectExe(dir, found)
        if (found.isEmpty()) return null
        val lower = gameName.lowercase()
        val root = dir.absolutePath.trimEnd('/')
        fun depth(f: File) = f.absolutePath.removePrefix(root).count { it == '/' }
        val sorted = found.sortedWith(
            compareByDescending<File> { AmazonLaunchHelper.scoreExe(it, lower) }.thenBy { depth(it) }.thenByDescending { it.length() },
        )
        val ranked = if (appId > 0) SteamLaunchEntries.rankCandidates(ctx, appId, dir, sorted) else sorted
        return ranked.firstOrNull()
    }
}
