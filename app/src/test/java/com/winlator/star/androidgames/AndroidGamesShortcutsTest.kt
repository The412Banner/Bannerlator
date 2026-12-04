package com.winlator.star.androidgames

import com.winlator.star.androidgames.AndroidGames.StaticIntentSpec
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * Which `<intent>` of a static shortcut is used (the last one, and only when it names the app itself), and
 * the other pure rules of app shortcuts.
 */
class AndroidGamesShortcutsTest {

    private val pkg = "com.example.game"

    private fun own(action: String) = StaticIntentSpec(action, null, null, null)

    private fun other(action: String) = StaticIntentSpec(action, "com.other.app", null, null)

    @Test fun oneIntent_isThatIntent() {
        val only = own("android.intent.action.VIEW")
        assertEquals(only, AndroidGames.pickStaticIntent(listOf(only), pkg))
    }

    @Test fun twoIntentsBothOwnApp_isTheLast() {
        val first = own("first")
        val last = StaticIntentSpec("last", pkg, ".Last", null)
        assertEquals(last, AndroidGames.pickStaticIntent(listOf(first, last), pkg))
    }

    @Test fun lastIntentOtherApp_isNull() {
        assertNull(AndroidGames.pickStaticIntent(listOf(own("first"), other("last")), pkg))
    }

    @Test fun firstOtherAppButLastOwn_isTheLast() {
        val last = own("last")
        assertEquals(last, AndroidGames.pickStaticIntent(listOf(other("first"), last), pkg))
    }

    @Test fun noIntents_isNull() {
        assertNull(AndroidGames.pickStaticIntent(emptyList(), pkg))
    }

    @Test fun latestByKey_oneRowPerKey_keepsFirstPlace_latestWins() {
        val items = listOf("a" to "old", "b" to "x", "a" to "new")
        assertEquals(listOf("a" to "new", "b" to "x"), AndroidGames.latestByKey(items) { it.first })
        assertEquals(listOf("a" to "1", "b" to "2"), AndroidGames.latestByKey(listOf("a" to "1", "b" to "2")) { it.first })
    }

    @Test fun clearGrantFlags_clearsTheFourGrants_keepsOthers() {
        val newTask = 0x10000000
        val grants = 0x1 or 0x2 or 0x40 or 0x80
        assertEquals(newTask, AndroidGames.clearGrantFlags(newTask or grants))
        assertEquals(0, AndroidGames.clearGrantFlags(0x1 or 0x80))
        assertEquals(newTask, AndroidGames.clearGrantFlags(newTask))
    }

    @Test fun mayStart_needsAnExportedActivity() {
        assertTrue(AndroidGames.mayStart(true, null) { false })
        assertTrue(AndroidGames.mayStart(true, "") { false })
        assertFalse(AndroidGames.mayStart(false, null) { true })
    }

    @Test fun mayStart_needsThePermissionTheActivityAsksFor() {
        val asked = "com.example.game.permission.LAUNCH"
        assertTrue(AndroidGames.mayStart(true, asked) { it == asked })
        assertFalse(AndroidGames.mayStart(true, asked) { false })
        assertFalse(AndroidGames.mayStart(false, asked) { true })
    }

    private val ownPkg = "com.example.bl"

    @Test fun isOwnProviderUri_ownAuthorities_includingUserIdForm() {
        assertTrue(AndroidGames.isOwnProviderUri("content://com.example.bl.core.WinlatorFilesProvider/some/file", ownPkg))
        assertTrue(AndroidGames.isOwnProviderUri("content://com.example.bl.tileprovider/x", ownPkg))
        assertTrue(AndroidGames.isOwnProviderUri("content://0@com.example.bl.core.WinlatorFilesProvider/x", ownPkg))
        assertTrue(AndroidGames.isOwnProviderUri("CONTENT://COM.EXAMPLE.BL.core.x/y", ownPkg))
        assertTrue(AndroidGames.isOwnProviderUri("content://com.example.bl", ownPkg))
    }

    @Test fun isOwnProviderUri_foreignOrOtherUris_notOwn() {
        assertFalse(AndroidGames.isOwnProviderUri("content://com.other.app.provider/x", ownPkg))
        assertFalse(AndroidGames.isOwnProviderUri("content://10@com.other.app.provider/x", ownPkg))
        assertFalse(AndroidGames.isOwnProviderUri("content://com.example.bl2.provider/x", ownPkg))
        assertFalse(AndroidGames.isOwnProviderUri("file:///sdcard/Download/x", ownPkg))
        assertFalse(AndroidGames.isOwnProviderUri(null, ownPkg))
        assertFalse(AndroidGames.isOwnProviderUri("", ownPkg))
    }
}
