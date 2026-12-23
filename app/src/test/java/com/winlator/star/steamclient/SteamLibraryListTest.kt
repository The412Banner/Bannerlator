package com.winlator.star.steamclient

import org.junit.Assert.assertEquals
import org.junit.Test

class SteamLibraryListTest {
    private fun lib(n: Int, path: String) =
        "\t\"$n\"\n\t{\n\t\t\"path\"\t\t\"$path\"\n\t\t\"label\"\t\t\"Games — E:\\\\Winlator\"\n\t\t\"apps\"\n\t\t{\n\t\t\t\"70\"\t\t\"564107850\"\n\t\t}\n\t}\n"
    private fun list(vararg libs: String) = "\"libraryfolders\"\n{\n" + libs.joinToString("") + "}\n"

    @Test fun aGoneLibraryLeavesAndTheRestAreNumberedInOrder() {
        val before = list(lib(0, "/root/.local/share/Steam"), lib(1, "/mnt/bannerlator-lib_a"), lib(2, "/mnt/bannerlator-sd"))
        val after = SteamLibrarySync.withoutLibraries(before) { it == "/mnt/bannerlator-lib_a" }
        assertEquals(list(lib(0, "/root/.local/share/Steam"), lib(1, "/mnt/bannerlator-sd")), after)
        assertEquals(before, SteamLibrarySync.withoutLibraries(before) { false })
    }
}
