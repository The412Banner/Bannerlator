package com.winlator.star.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class D3DGearHookTest {

    @get:Rule val tmp = TemporaryFolder()

    @Test fun findsTheDllBesideTheGame() {
        val game = tmp.newFolder("The Crew 2")
        game.resolve("TheCrew2.exe").writeText("x")
        game.resolve("d3dgear64.dll").writeText("x")
        assertEquals("d3dgear64.dll", D3DGearHook.find(listOf(game))?.name)
    }

    @Test fun nameMatchIgnoresCase() {
        val game = tmp.newFolder("game")
        game.resolve("D3DGear64.DLL").writeText("x")
        assertEquals("D3DGear64.DLL", D3DGearHook.find(listOf(game))?.name)
    }

    @Test fun noDllNoFolderNothingFound() {
        val game = tmp.newFolder("other")
        game.resolve("game.exe").writeText("x")
        game.resolve("d3dgear64.dll.bak").writeText("x")
        game.resolve("d3dgear64.dll").mkdir()
        assertNull(D3DGearHook.find(listOf(game)))
        assertNull(D3DGearHook.find(emptyList()))
        assertNull(D3DGearHook.find(null))
        assertNull(D3DGearHook.find(listOf(tmp.root.resolve("missing"))))
    }

    @Test fun emptyOverridesGetTheEntry() {
        val o = D3DGearHook.overrides("")
        assertEquals("d3dgear64=d", o.value)
        assertFalse(o.kept)
        assertEquals("d3dgear64=d", D3DGearHook.overrides(null).value)
    }

    @Test fun entryIsAppendedToOtherOverrides() {
        assertEquals("dinput,dinput8=n,b;d3dgear64=d", D3DGearHook.overrides("dinput,dinput8=n,b").value)
        assertEquals("version=n,b;d3dgear64=d", D3DGearHook.overrides("version=n,b;").value)
    }

    @Test fun usersOwnEntryIsKept() {
        val mine = "d3dgear64=d"
        val o = D3DGearHook.overrides(mine)
        assertEquals(mine, o.value)
        assertTrue(o.kept)
        val native = D3DGearHook.overrides("xinput1_3=b;D3DGear64.dll=n,b")
        assertEquals("xinput1_3=b;D3DGear64.dll=n,b", native.value)
        assertTrue(native.kept)
    }
}
