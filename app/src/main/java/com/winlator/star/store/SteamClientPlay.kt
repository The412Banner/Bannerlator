package com.winlator.star.store

import java.io.File

/** What the Steam client screen needs from the store to start a game the client itself installed. */
object SteamClientPlay {
    /** The game's most likely Windows executable under [dir], or null when the folder holds none. */
    fun bestExe(dir: File, gameName: String): File? {
        val found = ArrayList<File>()
        AmazonLaunchHelper.collectExe(dir, found)
        val lower = gameName.lowercase()
        return found.maxByOrNull { AmazonLaunchHelper.scoreExe(it, lower) }
    }
}
