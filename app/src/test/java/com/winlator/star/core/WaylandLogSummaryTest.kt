package com.winlator.star.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class WaylandLogSummaryTest {
    @Test fun onlyGraphicsVariablesAndNoCredentials() {
        val lines = WaylandLogSummary.environment(mapOf(
            "vblank_mode" to "0", "DXVK_HUD" to "fps", "XODUS_BRIDGE_KEY" to "k1", "XODUS_XSTS_PLAYFAB" to "k2", "STEAM_TOKEN" to "k3",
            "WINE_AUTH_TOKEN" to "k4", "HOME" to "/x", "BANNER_WSI_AHB" to "1", "TU_DEBUG" to null))
        assertEquals(listOf("environment: BANNER_WSI_AHB=1 DXVK_HUD=fps vblank_mode=0"), lines)
    }

    @Test fun longListsFitTheLogLine() {
        val env = (1..60).associate { "DXVK_TEST_$it" to "v".repeat(40) } + ("WINEDLLOVERRIDES" to "x".repeat(5000))
        val lines = WaylandLogSummary.environment(env)
        assertTrue(lines.size > 1)
        lines.forEach { assertTrue(it.length < 1000) }
        assertEquals(61, lines.sumOf { it.split(' ').size - 1 })
    }

    @Test fun emptyPartsAreLeftOut() {
        assertEquals("game: Balatro · store xbox", WaylandLogSummary.line("game", "Balatro", null, "", "store xbox"))
        assertNull(WaylandLogSummary.line("game", null, " "))
        assertFalse(WaylandLogSummary.shown("PATH"))
    }
}
