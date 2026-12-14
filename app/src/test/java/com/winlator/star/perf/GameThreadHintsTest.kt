package com.winlator.star.perf

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

// Ported with GameThreadHints from DroidDeck (GPL-3.0), session/GameThreadHintsTest.kt.
class GameThreadHintsTest {
    @Test fun `hints run on the Snapdragon 8 Elite and 8 Elite Extreme Gen 6 only`() {
        assertTrue(GameThreadHints.supported("CQ8725S"))
        assertTrue(GameThreadHints.supported("SM8750"))
        assertTrue(GameThreadHints.supported("QTI SM8750"))
        assertTrue(GameThreadHints.supported("QTI SM8750P"))
        assertTrue(GameThreadHints.supported("SM8975"))
        assertFalse(GameThreadHints.supported("SM8650"))
        assertFalse(GameThreadHints.supported("SM8850"))
        assertFalse(GameThreadHints.supported(""))
    }

    @Test fun `on the SM8975 a thread joins from 25 percent`() {
        assertEquals(0.25, GameThreadHints.enterShare("SM8975"), 0.0)
        assertEquals(0.6, GameThreadHints.enterShare("SM8750"), 0.0)
        assertEquals(setOf(1), GameThreadHints.pick(emptySet(), mapOf(1 to 0.33), GameThreadHints.enterShare("SM8975")))
        assertEquals(emptySet<Int>(), GameThreadHints.pick(emptySet(), mapOf(1 to 0.33)))
    }

    @Test fun `a thread joins above 60 percent and leaves under 15`() {
        assertEquals(emptySet<Int>(), GameThreadHints.pick(emptySet(), mapOf(1 to 0.55)))
        assertEquals(setOf(1), GameThreadHints.pick(emptySet(), mapOf(1 to 0.68)))
        assertEquals(setOf(1), GameThreadHints.pick(setOf(1), mapOf(1 to 0.25)))
        assertEquals(emptySet<Int>(), GameThreadHints.pick(setOf(1), mapOf(1 to 0.1)))
    }

    @Test fun `at most two threads, the boosted ones kept before busier newcomers`() {
        val busy = mapOf(1 to 0.2, 2 to 0.9, 3 to 0.8, 4 to 0.7, 5 to 0.95)
        assertEquals(setOf(1, 5), GameThreadHints.pick(setOf(1), busy))
    }

    @Test fun `a thread gone from proc is dropped`() {
        assertEquals(setOf(2), GameThreadHints.pick(setOf(1, 2), mapOf(2 to 0.7)))
    }

    @Test fun `a game at the panel's rate or a fraction of it holds pace`() {
        assertTrue(GameThreadHints.holdsPace(119.0, 120.0))
        assertTrue(GameThreadHints.holdsPace(60.5, 120.0))
        assertTrue(GameThreadHints.holdsPace(30.0, 120.0))
        assertFalse(GameThreadHints.holdsPace(92.0, 120.0))
        assertFalse(GameThreadHints.holdsPace(105.0, 120.0))
        assertFalse(GameThreadHints.holdsPace(3.0, 120.0))
        assertFalse(GameThreadHints.holdsPace(60.0, 0.0))
    }

    @Test fun `Steam, Linux or Windows, is never boosted`() {
        assertFalse(GameThreadHints.isGame("steamwebhelper"))
        assertFalse(GameThreadHints.isGame("steamwebhelper."))
        assertFalse(GameThreadHints.isGame("steam.exe"))
        assertTrue(GameThreadHints.isGame("CONTROLResonant"))
    }
}
