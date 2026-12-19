package com.winlator.star.core

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Test
import java.io.File

/** The file version LosslessStore shows comes from the DLL's VS_FIXEDFILEINFO block (signature 0xFEEF04BD, version 1.0). */
class LosslessStoreTest {
    private fun fixedFileInfo(ms: Int, ls: Int): ByteArray {
        fun le(v: Int) = byteArrayOf(v.toByte(), (v ushr 8).toByte(), (v ushr 16).toByte(), (v ushr 24).toByte())
        return le(0xFEEF04BD.toInt()) + le(0x00010000) + le(ms) + le(ls)
    }

    private fun temp(bytes: ByteArray): File = File.createTempFile("lossless", ".dll").apply { deleteOnExit(); writeBytes(bytes) }

    @Test fun readsTheVersionWhereverTheBlockSits() {
        // 3.3.0.0 at an odd offset, after junk that is not a version block.
        val bytes = ByteArray(1001) { 7 } + fixedFileInfo((3 shl 16) or 3, 0) + ByteArray(64)
        assertEquals("3.3.0.0", LosslessStore.readFileVersion(temp(bytes)))
    }

    @Test fun skipsTheSignatureWithoutTheVersionWord() {
        val fake = fixedFileInfo((9 shl 16) or 9, 9).also { it[6] = 0x02 }
        val bytes = fake + fixedFileInfo((3 shl 16) or 1, (0 shl 16) or 2)
        assertEquals("3.1.0.2", LosslessStore.readFileVersion(temp(bytes)))
    }

    @Test fun noBlockMeansNoVersion() {
        assertNull(LosslessStore.readFileVersion(temp(ByteArray(4096))))
    }
}
