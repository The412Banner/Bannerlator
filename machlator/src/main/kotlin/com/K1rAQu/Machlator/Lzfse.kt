package com.K1rAQu.Machlator

/**
 * Decoders of Apple's LZFSE and LZVN compression, for disk images whose chunks are packed with LZFSE (UDIF chunk type
 * 0x80000007) and for files stored with HFS+ compression types 7 / 8 (LZVN) and 11 / 12 (LZFSE). No Android classes.
 *
 * Written from the published description of the formats (the LZFSE stream is a sequence of blocks: "bvx-" stored,
 * "bvxn" LZVN, "bvx1" / "bvx2" LZFSE with its tables in full or packed, "bvx$" end). A decoder that is wrong produces
 * a game that does not run, so nothing here is trusted on its own: every block must yield exactly the number of bytes
 * its header promises, every reference must stay inside what was already written, and the installer checks a whole
 * image against the checksum stored in it before it changes anything (DmgImage.verifyChecksum).
 */
object Lzfse {
    class FormatException(message: String) : java.io.IOException(message)

    private const val MAGIC_END = 0x24787662      // "bvx$"
    private const val MAGIC_RAW = 0x2d787662      // "bvx-"
    private const val MAGIC_V1 = 0x31787662       // "bvx1"
    private const val MAGIC_V2 = 0x32787662       // "bvx2"
    private const val MAGIC_LZVN = 0x6e787662     // "bvxn"

    private const val L_SYMBOLS = 20
    private const val M_SYMBOLS = 20
    private const val D_SYMBOLS = 64
    private const val LIT_SYMBOLS = 256
    private const val L_STATES = 64
    private const val M_STATES = 64
    private const val D_STATES = 256
    private const val LIT_STATES = 1024

    private val L_EXTRA = intArrayOf(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 3, 5, 8)
    private val L_BASE = intArrayOf(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 20, 28, 60)
    private val M_EXTRA = intArrayOf(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 3, 5, 8, 11)
    private val M_BASE = intArrayOf(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 24, 56, 312)
    private val D_EXTRA = IntArray(D_SYMBOLS) { it / 4 }
    private val D_BASE = intArrayOf(
        0, 1, 2, 3, 4, 6, 8, 10, 12, 16, 20, 24, 28, 36, 44, 52, 60, 76, 92, 108, 124, 156, 188, 220, 252, 316, 380, 444, 508,
        636, 764, 892, 1020, 1276, 1532, 1788, 2044, 2556, 3068, 3580, 4092, 5116, 6140, 7164, 8188, 10236, 12284, 14332,
        16380, 20476, 24572, 28668, 32764, 40956, 49148, 57340, 65532, 81916, 98300, 114684, 131068, 163836, 196604, 229372)

    // The packed frequency tables of a "bvx2" header: a code of 2 to 14 bits per value, chosen by the low 5 bits.
    private val FREQ_NBITS = intArrayOf(2, 3, 2, 5, 2, 3, 2, 8, 2, 3, 2, 5, 2, 3, 2, 14, 2, 3, 2, 5, 2, 3, 2, 8, 2, 3, 2, 5, 2, 3, 2, 14)
    private val FREQ_VALUE = intArrayOf(0, 2, 1, 4, 0, 3, 1, -1, 0, 2, 1, 5, 0, 3, 1, -1, 0, 2, 1, 6, 0, 3, 1, -1, 0, 2, 1, 7, 0, 3, 1, -1)

    private fun u8(b: ByteArray, p: Int): Int = b[p].toInt() and 0xFF
    private fun le16(b: ByteArray, p: Int): Int = u8(b, p) or (u8(b, p + 1) shl 8)
    private fun le32(b: ByteArray, p: Int): Int = u8(b, p) or (u8(b, p + 1) shl 8) or (u8(b, p + 2) shl 16) or (u8(b, p + 3) shl 24)
    private fun le64(b: ByteArray, p: Int): Long = (le32(b, p).toLong() and 0xFFFFFFFFL) or (le32(b, p + 4).toLong() shl 32)

    /** Eight bytes at [p], little-endian; bytes outside [lo, hi) read as zero (the bit reader looks a little past its data). */
    private fun load64(b: ByteArray, p: Int, lo: Int, hi: Int): Long {
        if (p >= lo && p + 8 <= hi) return le64(b, p)
        var v = 0L
        for (i in 0 until 8) {
            val q = p + i
            if (q in lo until hi) v = v or ((b[q].toLong() and 0xFF) shl (8 * i))
        }
        return v
    }

    /**
     * Decodes an LZFSE stream ([srcLen] bytes of [src] from [srcOff]) into [dst] from [dstOff]; returns the number of
     * bytes written. Throws when the stream is damaged, is not LZFSE, or does not fit [dst].
     */
    fun decode(src: ByteArray, srcOff: Int, srcLen: Int, dst: ByteArray, dstOff: Int = 0): Int {
        var p = srcOff
        val end = srcOff + srcLen
        var d = dstOff
        while (true) {
            if (p + 4 > end) throw FormatException("LZFSE: the stream ends without its end mark")
            when (val magic = le32(src, p)) {
                MAGIC_END -> return d - dstOff
                MAGIC_RAW -> {
                    if (p + 8 > end) throw FormatException("LZFSE: stored block cut short")
                    val n = le32(src, p + 4)
                    if (n < 0 || p + 8 + n > end || d + n > dst.size) throw FormatException("LZFSE: stored block of $n bytes does not fit")
                    System.arraycopy(src, p + 8, dst, d, n)
                    p += 8 + n
                    d += n
                }
                MAGIC_LZVN -> {
                    if (p + 12 > end) throw FormatException("LZFSE: LZVN block cut short")
                    val raw = le32(src, p + 4)
                    val payload = le32(src, p + 8)
                    if (raw < 0 || payload < 0 || p + 12 + payload > end || d + raw > dst.size) throw FormatException("LZFSE: LZVN block does not fit")
                    val n = lzvn(src, p + 12, payload, dst, d, raw, dstOff)
                    if (n != raw) throw FormatException("LZFSE: LZVN block gave $n bytes instead of $raw")
                    p += 12 + payload
                    d += raw
                }
                // "bvx1" (the tables not packed) is what an encoder holds in memory; streams on disk carry "bvx2". Its
                // layout was not checked against a real stream, so it is refused rather than guessed.
                MAGIC_V1 -> throw FormatException("LZFSE: a block with unpacked tables (bvx1): not supported")
                MAGIC_V2 -> {
                    val used = block(src, p, end, magic == MAGIC_V2, dst, d, dstOff)
                    p += used.first
                    d += used.second
                }
                else -> throw FormatException("LZFSE: unknown block 0x" + Integer.toHexString(magic))
            }
        }
    }

    /** A decoder table of a finite-state entropy code: per state, bits to read, the symbol, and the next state's base. */
    private class LitTable(val k: ByteArray, val symbol: ByteArray, val delta: ShortArray)

    private class ValueTable(val totalBits: ByteArray, val valueBits: ByteArray, val delta: ShortArray, val base: IntArray)

    private fun litTable(freq: IntArray, at: Int, symbols: Int, states: Int): LitTable {
        val t = LitTable(ByteArray(states), ByteArray(states), ShortArray(states))
        val zStates = Integer.numberOfLeadingZeros(states)
        var e = 0
        for (s in 0 until symbols) {
            val f = freq[at + s]
            if (f == 0) continue
            if (e + f > states) throw FormatException("LZFSE: frequency table larger than its state count")
            val k = Integer.numberOfLeadingZeros(f) - zStates
            val j0 = ((2 * states) shr k) - f
            for (j in 0 until f) {
                if (j < j0) {
                    t.k[e] = k.toByte()
                    t.delta[e] = (((f + j) shl k) - states).toShort()
                } else {
                    t.k[e] = (k - 1).toByte()
                    t.delta[e] = ((j - j0) shl (k - 1)).toShort()
                }
                t.symbol[e] = s.toByte()
                e++
            }
        }
        return t
    }

    private fun valueTable(freq: IntArray, at: Int, symbols: Int, states: Int, extra: IntArray, base: IntArray): ValueTable {
        val t = ValueTable(ByteArray(states), ByteArray(states), ShortArray(states), IntArray(states))
        val zStates = Integer.numberOfLeadingZeros(states)
        var e = 0
        for (s in 0 until symbols) {
            val f = freq[at + s]
            if (f == 0) continue
            if (e + f > states) throw FormatException("LZFSE: frequency table larger than its state count")
            val k = Integer.numberOfLeadingZeros(f) - zStates
            val j0 = ((2 * states) shr k) - f
            for (j in 0 until f) {
                val kk = if (j < j0) k else k - 1
                t.totalBits[e] = (kk + extra[s]).toByte()
                t.valueBits[e] = extra[s].toByte()
                t.delta[e] = (if (j < j0) ((f + j) shl k) - states else (j - j0) shl (k - 1)).toShort()
                t.base[e] = base[s]
                e++
            }
        }
        return t
    }

    /**
     * The bit stream of an LZFSE block: read from the END of its bytes towards the start, through a 64-bit window.
     * [lo, hi) are the bounds of the readable bytes.
     */
    private class Bits(private val b: ByteArray, private val lo: Int, private val hi: Int, payloadEnd: Int, bits: Int) {
        private var p: Int
        private var accum: Long
        private var n: Int

        init {
            if (bits != 0) {
                p = payloadEnd - 8
                accum = load64(b, p, lo, hi)
                n = bits + 64
            } else {
                p = payloadEnd - 7
                accum = load64(b, p, lo, hi) and 0x00FFFFFFFFFFFFFFL
                n = bits + 56
            }
            if (n < 56 || n >= 64 || (accum ushr n) != 0L) throw FormatException("LZFSE: bit stream does not start cleanly")
        }

        /** Tops the window up to at least 56 bits. */
        fun flush() {
            val add = (63 - n) and -8
            if (add == 0) return
            p -= add shr 3
            val incoming = load64(b, p, lo, hi)
            accum = (accum shl add) or (incoming and ((1L shl add) - 1))
            n += add
        }

        fun pull(count: Int): Int {
            if (count == 0) return 0
            n -= count
            if (n < 0) throw FormatException("LZFSE: bit stream ran dry")
            val v = (accum ushr n).toInt()
            accum = accum and ((1L shl n) - 1)
            return v
        }
    }

    /** One "bvx1" / "bvx2" block at [p]; returns (bytes of the stream used, bytes written). */
    private fun block(src: ByteArray, p: Int, end: Int, v2: Boolean, dst: ByteArray, d0: Int, dstStart: Int): Pair<Int, Int> {
        val freq = IntArray(L_SYMBOLS + M_SYMBOLS + D_SYMBOLS + LIT_SYMBOLS)
        val nRaw: Int
        val nLiterals: Int
        val nMatches: Int
        val nLitPayload: Int
        val nLmdPayload: Int
        val litBits: Int
        val lmdBits: Int
        val litState = IntArray(4)
        val lState: Int
        val mState: Int
        val dState: Int
        val headerSize: Int
        if (v2) {
            if (p + 32 > end) throw FormatException("LZFSE: block header cut short")
            nRaw = le32(src, p + 4)
            val a = le64(src, p + 8)
            val b = le64(src, p + 16)
            val c = le64(src, p + 24)
            nLiterals = (a and 0xFFFFF).toInt()
            nLitPayload = ((a ushr 20) and 0xFFFFF).toInt()
            nMatches = ((a ushr 40) and 0xFFFFF).toInt()
            litBits = ((a ushr 60) and 7).toInt() - 7
            for (i in 0 until 4) litState[i] = ((b ushr (10 * i)) and 0x3FF).toInt()
            nLmdPayload = ((b ushr 40) and 0xFFFFF).toInt()
            lmdBits = ((b ushr 60) and 7).toInt() - 7
            headerSize = (c and 0xFFFFFFFFL).toInt()
            lState = ((c ushr 32) and 0x3FF).toInt()
            mState = ((c ushr 42) and 0x3FF).toInt()
            dState = ((c ushr 52) and 0x3FF).toInt()
            if (headerSize < 32 || p + headerSize > end) throw FormatException("LZFSE: block header size $headerSize")
            // The frequency tables, packed.
            var q = p + 32
            val qEnd = p + headerSize
            var accum = 0
            var bits = 0
            for (i in freq.indices) {
                while (q < qEnd && bits + 8 <= 32) {
                    accum = accum or (u8(src, q++) shl bits)
                    bits += 8
                }
                val low = accum and 31
                val n = FREQ_NBITS[low]
                if (n > bits) throw FormatException("LZFSE: frequency tables cut short")
                freq[i] = when (n) {
                    8 -> 8 + ((accum ushr 4) and 0xF)
                    14 -> 24 + ((accum ushr 4) and 0x3FF)
                    else -> FREQ_VALUE[low]
                }
                accum = accum ushr n
                bits -= n
            }
        } else {
            // "bvx1": the same fields and the tables, not packed.
            val fixed = 4 + 4 + 4 + 4 + 4 + 4 + 4 + 4 + 8 + 4 + 6 + 2 * freq.size
            if (p + fixed > end) throw FormatException("LZFSE: block header cut short")
            nRaw = le32(src, p + 4)
            nLiterals = le32(src, p + 12)
            nMatches = le32(src, p + 16)
            nLitPayload = le32(src, p + 20)
            nLmdPayload = le32(src, p + 24)
            litBits = le32(src, p + 28)
            for (i in 0 until 4) litState[i] = le16(src, p + 32 + 2 * i)
            lmdBits = le32(src, p + 40)
            lState = le16(src, p + 44)
            mState = le16(src, p + 46)
            dState = le16(src, p + 48)
            for (i in freq.indices) freq[i] = le16(src, p + 50 + 2 * i)
            headerSize = fixed
        }
        if (nRaw < 0 || d0 + nRaw > dst.size) throw FormatException("LZFSE: block of $nRaw bytes does not fit the output")
        if (nLiterals and 3 != 0 || litBits !in -7..0 || lmdBits !in -7..0) throw FormatException("LZFSE: block header damaged")
        val litStart = p + headerSize
        val lmdStart = litStart + nLitPayload
        val blockEnd = lmdStart + nLmdPayload
        if (nLitPayload < 0 || nLmdPayload < 0 || blockEnd > end) throw FormatException("LZFSE: block payload cut short")
        if (lState >= L_STATES || mState >= M_STATES || dState >= D_STATES || litState.any { it >= LIT_STATES }) {
            throw FormatException("LZFSE: block states out of range")
        }
        val lTab = valueTable(freq, 0, L_SYMBOLS, L_STATES, L_EXTRA, L_BASE)
        val mTab = valueTable(freq, L_SYMBOLS, M_SYMBOLS, M_STATES, M_EXTRA, M_BASE)
        val dTab = valueTable(freq, L_SYMBOLS + M_SYMBOLS, D_SYMBOLS, D_STATES, D_EXTRA, D_BASE)
        val litTab = litTable(freq, L_SYMBOLS + M_SYMBOLS + D_SYMBOLS, LIT_SYMBOLS, LIT_STATES)

        // The literals: four interleaved states over one bit stream.
        val literals = ByteArray(nLiterals)
        if (nLiterals > 0) {
            val bits = Bits(src, p, blockEnd, lmdStart, litBits)
            var s0 = litState[0]
            var s1 = litState[1]
            var s2 = litState[2]
            var s3 = litState[3]
            var i = 0
            while (i < nLiterals) {
                bits.flush()
                literals[i] = litTab.symbol[s0]; s0 = litTab.delta[s0] + bits.pull(litTab.k[s0].toInt())
                literals[i + 1] = litTab.symbol[s1]; s1 = litTab.delta[s1] + bits.pull(litTab.k[s1].toInt())
                literals[i + 2] = litTab.symbol[s2]; s2 = litTab.delta[s2] + bits.pull(litTab.k[s2].toInt())
                literals[i + 3] = litTab.symbol[s3]; s3 = litTab.delta[s3] + bits.pull(litTab.k[s3].toInt())
                if (s0 !in 0 until LIT_STATES || s1 !in 0 until LIT_STATES || s2 !in 0 until LIT_STATES || s3 !in 0 until LIT_STATES) {
                    throw FormatException("LZFSE: literal state out of range")
                }
                i += 4
            }
        }

        // The matches: (literal run, match length, distance) triples; distance 0 = the previous distance.
        var d = d0
        val dEnd = d0 + nRaw
        var lit = 0
        if (nMatches > 0) {
            val bits = Bits(src, p, blockEnd, blockEnd, lmdBits)
            var ls = lState
            var ms = mState
            var ds = dState
            var dist = 0
            for (m in 0 until nMatches) {
                bits.flush()
                var x = bits.pull(lTab.totalBits[ls].toInt())
                var vb = lTab.valueBits[ls].toInt()
                val runLen = lTab.base[ls] + (x and ((1 shl vb) - 1))
                ls = lTab.delta[ls] + (x ushr vb)
                x = bits.pull(mTab.totalBits[ms].toInt())
                vb = mTab.valueBits[ms].toInt()
                val matchLen = mTab.base[ms] + (x and ((1 shl vb) - 1))
                ms = mTab.delta[ms] + (x ushr vb)
                x = bits.pull(dTab.totalBits[ds].toInt())
                vb = dTab.valueBits[ds].toInt()
                val newDist = dTab.base[ds] + (x and ((1 shl vb) - 1))
                ds = dTab.delta[ds] + (x ushr vb)
                if (ls !in 0 until L_STATES || ms !in 0 until M_STATES || ds !in 0 until D_STATES) throw FormatException("LZFSE: match state out of range")
                if (newDist != 0) dist = newDist
                if (lit + runLen > nLiterals || d + runLen + matchLen > dEnd) throw FormatException("LZFSE: block overruns its size")
                System.arraycopy(literals, lit, dst, d, runLen)
                lit += runLen
                d += runLen
                if (matchLen > 0) {
                    if (dist <= 0 || d - dist < dstStart) throw FormatException("LZFSE: match reaches before the start of the data")
                    var from = d - dist
                    // Byte by byte: a match may overlap what it writes.
                    for (i in 0 until matchLen) dst[d++] = dst[from++]
                }
            }
        }
        if (d != dEnd) throw FormatException("LZFSE: block gave ${d - d0} bytes instead of $nRaw")
        return (blockEnd - p) to nRaw
    }

    /**
     * Decodes one LZVN stream ([srcLen] bytes from [srcOff]) into [dst] from [dstOff], at most [max] bytes; returns the
     * bytes written. [dstStart] is the first byte a match may refer to.
     */
    fun lzvn(src: ByteArray, srcOff: Int, srcLen: Int, dst: ByteArray, dstOff: Int, max: Int, dstStart: Int = dstOff): Int {
        var p = srcOff
        val end = srcOff + srcLen
        var d = dstOff
        val dEnd = dstOff + max
        var dist = 0
        fun need(n: Int) {
            if (p + n > end) throw FormatException("LZVN: the stream is cut short")
        }
        fun literals(n: Int) {
            if (n == 0) return
            need(n)
            if (d + n > dEnd) throw FormatException("LZVN: more data than expected")
            System.arraycopy(src, p, dst, d, n)
            p += n
            d += n
        }
        fun match(n: Int) {
            if (dist <= 0 || d - dist < dstStart) throw FormatException("LZVN: match reaches before the start of the data")
            if (d + n > dEnd) throw FormatException("LZVN: more data than expected")
            var from = d - dist
            for (i in 0 until n) dst[d++] = dst[from++]
        }
        while (true) {
            need(1)
            val op = u8(src, p)
            when {
                op >= 0xF0 -> {  // a match at the previous distance
                    if (op == 0xF0) { need(2); val n = u8(src, p + 1) + 16; p += 2; match(n) } else { p += 1; match(op and 0xF) }
                }
                op >= 0xE0 -> {  // literals only
                    if (op == 0xE0) { need(2); val n = u8(src, p + 1) + 16; p += 2; literals(n) } else { p += 1; literals(op and 0xF) }
                }
                op in 0x70..0x7F || op in 0xD0..0xDF -> throw FormatException("LZVN: undefined opcode 0x" + Integer.toHexString(op))
                op in 0xA0..0xBF -> {  // medium distance: 101LLMMM DDDDDDMM DDDDDDDD
                    need(3)
                    val b1 = u8(src, p + 1)
                    val b2 = u8(src, p + 2)
                    val l = (op shr 3) and 3
                    val m = (((op and 7) shl 2) or (b1 and 3)) + 3
                    dist = (b1 shr 2) or (b2 shl 6)
                    p += 3
                    literals(l)
                    match(m)
                }
                else -> {
                    val l = op shr 6
                    val m = ((op shr 3) and 7) + 3
                    when (op and 7) {
                        7 -> {  // large distance: LLMMM111 and a 16-bit distance
                            need(3)
                            dist = le16(src, p + 1)
                            p += 3
                            literals(l)
                            match(m)
                        }
                        6 -> when {
                            op == 0x06 -> return d - dstOff                      // end of stream
                            op == 0x0E || op == 0x16 -> p += 1                   // no operation
                            op < 0x40 -> throw FormatException("LZVN: undefined opcode 0x" + Integer.toHexString(op))
                            else -> {  // previous distance: LLMMM110
                                p += 1
                                literals(l)
                                match(m)
                            }
                        }
                        else -> {  // small distance: LLMMMDDD DDDDDDDD
                            need(2)
                            dist = ((op and 7) shl 8) or u8(src, p + 1)
                            p += 2
                            literals(l)
                            match(m)
                        }
                    }
                }
            }
        }
    }
}
