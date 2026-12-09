package com.winlator.star.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

class D3DGearHookTest {

    @Test fun theCrew2ExeMatches() {
        assertTrue(D3DGearHook.appliesTo("G:\\Winlator\\Games\\The Crew 2\\TheCrew2.exe"))
        assertTrue(D3DGearHook.appliesTo("C:\\Program Files (x86)\\Ubisoft\\The Crew 2\\THECREW2.EXE"))
        assertTrue(D3DGearHook.appliesTo("\"D:\\Games\\The Crew 2\\TheCrew2.exe\""))
        assertTrue(D3DGearHook.appliesTo("/storage/7B7F-E3AA/Winlator/Games/The Crew 2/TheCrew2.exe"))
        assertTrue(D3DGearHook.appliesTo("G:\\Winlator\\Games\\The Crew 2\\TheCrew2.exe -TC2LBBE2"))
        assertTrue(D3DGearHook.appliesTo("thecrew2.exe"))
    }

    @Test fun battlEyeLauncherMatches() {
        assertTrue(D3DGearHook.appliesTo("G:\\Games\\The Crew 2\\TheCrew2_BE.exe"))
    }

    @Test fun otherGamesDoNot() {
        assertFalse(D3DGearHook.appliesTo("G:\\Games\\Other\\game.exe"))
        assertFalse(D3DGearHook.appliesTo("G:\\Games\\The Crew 2\\TheCrew2Launcher.exe"))
        assertFalse(D3DGearHook.appliesTo("G:\\Games\\The Crew Motorfest\\TheCrewMotorfest.exe"))
        assertFalse(D3DGearHook.appliesTo(""))
        assertFalse(D3DGearHook.appliesTo(null))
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
        val o = D3DGearHook.overrides("d3dgear64=d")
        assertEquals("d3dgear64=d", o.value)
        assertTrue(o.kept)
        val native = D3DGearHook.overrides("xinput1_3=b;D3DGear64.dll=n,b")
        assertEquals("xinput1_3=b;D3DGear64.dll=n,b", native.value)
        assertTrue(native.kept)
    }
}
