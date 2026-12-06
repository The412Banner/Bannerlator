package com.winlator.star.core

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class BannerinDInputTest {

    @Test fun overridesAddBothNames() {
        val o = BannerinDInput.overrides("")
        assertEquals("dinput,dinput8=n,b", o.value)
        assertTrue(o.kept.isEmpty())
    }

    @Test fun overridesAppendToTheUsersEntries() {
        assertEquals("version=n,b;dinput,dinput8=n,b", BannerinDInput.overrides("version=n,b").value)
        assertEquals("version=n,b;dinput,dinput8=n,b", BannerinDInput.overrides("version=n,b;").value)
    }

    @Test fun aNameTheUserSetStaysTheirs() {
        // REFramework / "Prefer game-folder DLLs": dinput8=n,b already there, only dinput is added
        val o = BannerinDInput.overrides("DInput8.dll=n,b")
        assertEquals("DInput8.dll=n,b;dinput=n,b", o.value)
        assertEquals(listOf("dinput8"), o.kept)
        // grouped entry naming both: nothing added
        val both = BannerinDInput.overrides("dinput,dinput8=b")
        assertEquals("dinput,dinput8=b", both.value)
        assertEquals(listOf("dinput", "dinput8"), both.kept)
    }

    @Test fun envSwitchValues() {
        assertEquals("1", BannerinDInput.envValue("BANNERIN_DINPUT=1"))
        assertEquals("1", BannerinDInput.envValue("FOO=bar BANNERIN_DINPUT=on"))
        assertEquals("0", BannerinDInput.envValue("BANNERIN_DINPUT=false"))
        assertNull(BannerinDInput.envValue("BANNERIN_DINPUT=maybe"))
        assertNull(BannerinDInput.envValue("BANNERIN_XINPUT=1"))
        assertNull(BannerinDInput.envValue(null))
    }

    @Test fun controlBlockValues() {
        assertArrayEquals(intArrayOf(BannerinDInput.DINPUT_MODE_UNSET, 0), BannerinDInput.launchControl(null))
        assertEquals(BannerinDInput.DINPUT_MODE_DIRECT, BannerinDInput.liveMode(true))
        assertEquals(BannerinDInput.DINPUT_MODE_FORWARD, BannerinDInput.liveMode(false))
        // the values the DLL and core/src/layout.rs use (CTL_DINPUT_*, CTL_DI_FORWARD_AVAILABLE)
        assertEquals(1, BannerinDInput.DINPUT_MODE_DIRECT)
        assertEquals(2, BannerinDInput.DINPUT_MODE_FORWARD)
        assertEquals(1, BannerinDInput.DINPUT_FLAG_FORWARD_AVAILABLE)
    }

    @Test fun launchModeFollowsTheSetting() {
        // Direct DInput on: direct. DLLs there only for in-game switching: Wine's DirectInput (forward).
        assertArrayEquals(intArrayOf(BannerinDInput.DINPUT_MODE_DIRECT, BannerinDInput.DINPUT_FLAG_FORWARD_AVAILABLE),
            BannerinDInput.launchControl(BannerinDInput.Result(true, true, null, true, true)))
        assertArrayEquals(intArrayOf(BannerinDInput.DINPUT_MODE_FORWARD, BannerinDInput.DINPUT_FLAG_FORWARD_AVAILABLE),
            BannerinDInput.launchControl(BannerinDInput.Result(true, true, null, false, true)))
        // Direct DInput on without in-game switching: still direct, still live-switchable (Wine's copies are beside it)
        assertArrayEquals(intArrayOf(BannerinDInput.DINPUT_MODE_DIRECT, BannerinDInput.DINPUT_FLAG_FORWARD_AVAILABLE),
            BannerinDInput.launchControl(BannerinDInput.Result(true, true, null, true, false)))
        // not installed: nothing written
        assertArrayEquals(intArrayOf(BannerinDInput.DINPUT_MODE_UNSET, 0),
            BannerinDInput.launchControl(BannerinDInput.Result(true, false, "nothing installed", false, true)))
    }

    @Test fun neitherWantedLeavesAnUntouchedPrefixAlone() {
        val prefix = java.nio.file.Files.createTempDirectory("bdinput").toFile()
        try {
            val r = BannerinDInput.syncImpl(null, prefix, false, false, true, null)
            assertFalse(r.on)
            assertFalse(r.installed)
            assertFalse(r.directOn)
            assertFalse(r.switching)
            assertNull(r.detail)
        } finally {
            prefix.deleteRecursively()
        }
    }

    @Test fun wineCopyNames() {
        assertEquals("bannerin_wine_dinput8.dll", BannerinDInput.wineCopyFor("dinput8"))
        assertEquals("bannerin_wine_dinput.dll", BannerinDInput.wineCopyFor("dinput"))
    }
}
