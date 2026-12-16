package com.K1rAQu.Machlator

/**
 * A small QR code encoder (ISO/IEC 18004): bytes, error correction level L, versions 1 to 5 (up to 106 bytes), which
 * is all the sign-in address of the Steam screen needs. No Android classes: the PC test (tests/test_steam) draws the
 * result and reads it back with another program's decoder.
 */
object QrCode {
    private val DATA_CODEWORDS = intArrayOf(19, 34, 55, 80, 108)  // level L, versions 1..5 (one block each)
    private val EC_CODEWORDS = intArrayOf(7, 10, 15, 20, 26)

    /** The code as rows of modules (true = dark), without the quiet zone. Null when [text] is longer than 106 bytes. */
    fun encode(text: String): Array<BooleanArray>? {
        val bytes = text.toByteArray(Charsets.UTF_8)
        val version = (1..5).firstOrNull { bytes.size + 2 <= DATA_CODEWORDS[it - 1] } ?: return null
        val dataLen = DATA_CODEWORDS[version - 1]
        // Mode 0100 (bytes), an 8-bit count, the bytes, a terminator, padding to the block's size.
        val data = ByteArray(dataLen)
        var bit = 0
        fun put(value: Int, bits: Int) {
            for (i in bits - 1 downTo 0) {
                if ((value ushr i) and 1 != 0) data[bit ushr 3] = (data[bit ushr 3].toInt() or (0x80 ushr (bit and 7))).toByte()
                bit++
            }
        }
        put(4, 4)
        put(bytes.size, 8)
        for (b in bytes) put(b.toInt() and 0xFF, 8)
        bit = minOf(bit + 4, dataLen * 8)
        bit = (bit + 7) and 7.inv()
        var pad = 0xEC
        while (bit < dataLen * 8) {
            put(pad, 8)
            pad = pad xor (0xEC xor 0x11)
        }
        val codewords = data + reedSolomon(data, EC_CODEWORDS[version - 1])

        val size = 17 + 4 * version
        val dark = Array(size) { BooleanArray(size) }
        val fixed = Array(size) { BooleanArray(size) }  // modules of the patterns, which carry no data
        fun set(x: Int, y: Int, on: Boolean) {
            if (x in 0 until size && y in 0 until size) {
                dark[y][x] = on
                fixed[y][x] = true
            }
        }
        fun finder(cx: Int, cy: Int) {
            for (dy in -4..4) for (dx in -4..4) {
                val d = maxOf(kotlin.math.abs(dx), kotlin.math.abs(dy))
                set(cx + dx, cy + dy, d != 2 && d != 4)
            }
        }
        for (i in 0 until size) {
            set(6, i, i % 2 == 0)
            set(i, 6, i % 2 == 0)
        }
        finder(3, 3)
        finder(size - 4, 3)
        finder(3, size - 4)
        if (version >= 2) {
            val c = size - 7
            for (dy in -2..2) for (dx in -2..2) set(c + dx, c + dy, maxOf(kotlin.math.abs(dx), kotlin.math.abs(dy)) != 1)
        }
        fun format(mask: Int) {
            val d = (1 shl 3) or mask  // level L is 01
            var rem = d
            for (i in 0 until 10) rem = (rem shl 1) xor ((rem ushr 9) * 0x537)
            val bits = ((d shl 10) or rem) xor 0x5412
            fun b(i: Int) = (bits ushr i) and 1 != 0
            for (i in 0..5) set(8, i, b(i))
            set(8, 7, b(6)); set(8, 8, b(7)); set(7, 8, b(8))
            for (i in 9..14) set(14 - i, 8, b(i))
            for (i in 0..7) set(size - 1 - i, 8, b(i))
            for (i in 8..14) set(8, size - 15 + i, b(i))
            set(8, size - 8, true)
        }
        format(0)  // reserves the format modules before the data is laid out

        // The codewords, in the zigzag from the bottom right corner.
        var i = 0
        var right = size - 1
        while (right >= 1) {
            if (right == 6) right = 5
            for (vert in 0 until size) for (j in 0..1) {
                val x = right - j
                val upward = ((right + 1) and 2) == 0
                val y = if (upward) size - 1 - vert else vert
                if (!fixed[y][x] && i < codewords.size * 8) {
                    dark[y][x] = (codewords[i ushr 3].toInt() ushr (7 - (i and 7))) and 1 != 0
                    i++
                }
            }
            right -= 2
        }

        fun masked(mask: Int, x: Int, y: Int): Boolean = when (mask) {
            0 -> (x + y) % 2 == 0
            1 -> y % 2 == 0
            2 -> x % 3 == 0
            3 -> (x + y) % 3 == 0
            4 -> (x / 3 + y / 2) % 2 == 0
            5 -> x * y % 2 + x * y % 3 == 0
            6 -> (x * y % 2 + x * y % 3) % 2 == 0
            else -> ((x + y) % 2 + x * y % 3) % 2 == 0
        }
        fun apply(mask: Int) {
            for (y in 0 until size) for (x in 0 until size) if (!fixed[y][x] && masked(mask, x, y)) dark[y][x] = !dark[y][x]
        }
        // The mask that leaves the fewest long runs of one colour and the most even share of dark modules.
        fun penalty(): Int {
            var p = 0
            for (line in 0 until size) for (horizontal in listOf(true, false)) {
                var run = 0
                var last = false
                for (k in 0 until size) {
                    val v = if (horizontal) dark[line][k] else dark[k][line]
                    if (k > 0 && v == last) run++ else { if (run >= 5) p += run - 2; run = 1 }
                    last = v
                }
                if (run >= 5) p += run - 2
            }
            val share = dark.sumOf { row -> row.count { it } } * 100 / (size * size)
            return p + kotlin.math.abs(share - 50) / 5 * 10
        }
        var best = 0
        var bestPenalty = Int.MAX_VALUE
        for (mask in 0..7) {
            apply(mask)
            format(mask)
            val p = penalty()
            if (p < bestPenalty) { bestPenalty = p; best = mask }
            apply(mask)  // the same mask again takes it off
        }
        apply(best)
        format(best)
        return dark
    }

    /** The error correction bytes of [data]: the remainder of its division by the generator of [count] roots, GF(256). */
    private fun reedSolomon(data: ByteArray, count: Int): ByteArray {
        fun mul(a: Int, b: Int): Int {
            var z = 0
            for (i in 7 downTo 0) {
                z = (z shl 1) xor ((z ushr 7) * 0x11D)
                z = z xor (((b ushr i) and 1) * a)
            }
            return z
        }
        val gen = IntArray(count)
        gen[count - 1] = 1
        var root = 1
        for (i in 0 until count) {
            for (j in 0 until count) {
                gen[j] = mul(gen[j], root)
                if (j + 1 < count) gen[j] = gen[j] xor gen[j + 1]
            }
            root = mul(root, 2)
        }
        val rem = IntArray(count)
        for (b in data) {
            val factor = (b.toInt() and 0xFF) xor rem[0]
            System.arraycopy(rem, 1, rem, 0, count - 1)
            rem[count - 1] = 0
            for (j in 0 until count) rem[j] = rem[j] xor mul(gen[j], factor)
        }
        return ByteArray(count) { rem[it].toByte() }
    }
}
