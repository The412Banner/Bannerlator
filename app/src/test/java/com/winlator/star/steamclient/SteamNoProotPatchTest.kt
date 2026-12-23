package com.winlator.star.steamclient

import org.junit.Assert.assertEquals
import org.junit.Test
import java.nio.ByteBuffer
import java.nio.ByteOrder

class SteamNoProotPatchTest {
    private fun elf(vararg code: Long): ByteArray {
        val b = ByteBuffer.allocate(128 + code.size * 4).order(ByteOrder.LITTLE_ENDIAN)
        b.put(byteArrayOf(0x7f, 'E'.code.toByte(), 'L'.code.toByte(), 'F'.code.toByte(), 2, 1))
        b.putShort(18, 183); b.putLong(32, 64); b.putShort(54, 56); b.putShort(56, 1)
        b.putInt(64, 1); b.putInt(68, 5); b.putLong(72, 128); b.putLong(96, code.size * 4L)
        code.forEachIndexed { i, w -> b.putInt(128 + i * 4, w.toInt()) }
        return b.array()
    }
    private fun word(data: ByteArray, i: Int) = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN).getInt(128 + i * 4).toLong() and 0xffffffffL

    @Test fun blockedCallsAnswerThemselvesOnce() {
        // set_robust_list, clone3 followed by the new thread's exit (x8 set again), an unrelated call
        val data = elf(0xd2800c68, 0xd4000001, 0xd2803668, 0xd4000001, 0xd2800ba8, 0xd4000001)
        assertEquals(2, SteamNoProot.patch(data))
        assertEquals(0xd503201f, word(data, 1))
        assertEquals(0x928004a0, word(data, 3))
        assertEquals(0xd4000001, word(data, 5))
        assertEquals(0, SteamNoProot.patch(data))
    }

    @Test fun terminalRequestsGetTheirOlderForm() {
        val data = elf(0x52800000L or (0x542aL shl 5) or 1, 0x72a00000L or (0x802cL shl 5) or 1)
        assertEquals(1, SteamNoProot.patch(data))
        assertEquals(0x52800000L or (0x5401L shl 5) or 1, word(data, 0))
        assertEquals(0xd503201f, word(data, 1))
    }
}
