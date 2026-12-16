package com.K1rAQu.Machlator

import java.nio.charset.StandardCharsets

/**
 * Reader of Apple property lists, both forms a bundle's Info.plist comes in: XML and binary ("bplist00"). No Android
 * classes: the same code runs in the PC test (tests/test_library).
 *
 * Values: dict -> Map<String, Any?>, array -> List<Any?>, string -> String, integer -> Long, real -> Double,
 * true / false -> Boolean, data -> ByteArray, date -> String (XML text) or Double (binary: seconds since 2001-01-01).
 */
object Plist {
    class FormatException(message: String) : Exception(message)

    /** The top-level dictionary of an Info.plist. Throws [FormatException] when the bytes are not a plist dictionary. */
    fun parseDict(bytes: ByteArray): Map<String, Any?> {
        val top = if (isBinary(bytes)) Binary(bytes).parse() else Xml(decodeText(bytes)).parse()
        @Suppress("UNCHECKED_CAST")
        return top as? Map<String, Any?> ?: throw FormatException("the top-level object is not a dictionary")
    }

    fun isBinary(bytes: ByteArray): Boolean =
        bytes.size >= 8 && String(bytes, 0, 6, StandardCharsets.US_ASCII) == "bplist"

    private fun decodeText(bytes: ByteArray): String = when {
        bytes.size >= 3 && bytes[0] == 0xEF.toByte() && bytes[1] == 0xBB.toByte() && bytes[2] == 0xBF.toByte() ->
            String(bytes, 3, bytes.size - 3, StandardCharsets.UTF_8)
        bytes.size >= 2 && bytes[0] == 0xFF.toByte() && bytes[1] == 0xFE.toByte() ->
            String(bytes, 2, bytes.size - 2, StandardCharsets.UTF_16LE)
        bytes.size >= 2 && bytes[0] == 0xFE.toByte() && bytes[1] == 0xFF.toByte() ->
            String(bytes, 2, bytes.size - 2, StandardCharsets.UTF_16BE)
        else -> String(bytes, StandardCharsets.UTF_8)
    }

    // ------------------------------------------------------------------------------------------------ XML

    /** The plist subset of XML: <?xml?>, <!DOCTYPE>, comments, and the plist elements. Nothing is fetched. */
    private class Xml(private val s: String) {
        private var pos = 0

        fun parse(): Any? {
            val open = nextTag() ?: throw FormatException("no <plist> element")
            if (open.name != "plist") throw FormatException("<${open.name}> where <plist> was expected")
            val first = nextTag() ?: throw FormatException("empty <plist>")
            return value(first)
        }

        private class Tag(val name: String, val closing: Boolean, val selfClosing: Boolean)

        /** The next element tag; skips text, <?...?>, <!DOCTYPE ...> (with an internal subset) and comments. */
        private fun nextTag(): Tag? {
            while (true) {
                val lt = s.indexOf('<', pos)
                if (lt < 0) return null
                when {
                    s.startsWith("<!--", lt) -> {
                        val end = s.indexOf("-->", lt + 4)
                        if (end < 0) throw FormatException("comment without an end")
                        pos = end + 3
                    }
                    s.startsWith("<?", lt) -> {
                        val end = s.indexOf("?>", lt + 2)
                        if (end < 0) throw FormatException("processing instruction without an end")
                        pos = end + 2
                    }
                    s.startsWith("<!", lt) -> {
                        var depth = 0
                        var i = lt + 2
                        while (i < s.length) {
                            val c = s[i]
                            if (c == '[') depth++ else if (c == ']') depth-- else if (c == '>' && depth <= 0) break
                            i++
                        }
                        if (i >= s.length) throw FormatException("<!DOCTYPE> without an end")
                        pos = i + 1
                    }
                    else -> {
                        val gt = s.indexOf('>', lt + 1)
                        if (gt < 0) throw FormatException("tag without an end")
                        var body = s.substring(lt + 1, gt).trim()
                        val closing = body.startsWith("/")
                        if (closing) body = body.substring(1).trim()
                        val selfClosing = body.endsWith("/")
                        if (selfClosing) body = body.dropLast(1).trim()
                        val name = body.takeWhile { !it.isWhitespace() }
                        pos = gt + 1
                        return Tag(name, closing, selfClosing)
                    }
                }
            }
        }

        /** Text up to the closing tag of [name]; entities and CDATA sections resolved. */
        private fun text(name: String): String {
            val close = s.indexOf("</$name", pos)
            if (close < 0) throw FormatException("<$name> without an end")
            val raw = s.substring(pos, close)
            pos = close
            val end = nextTag()
            if (end == null || !end.closing || end.name != name) throw FormatException("<$name> not closed")
            return unescape(raw)
        }

        private fun unescape(raw: String): String {
            if (raw.indexOf('&') < 0 && raw.indexOf("<![CDATA[") < 0) return raw
            val out = StringBuilder(raw.length)
            var i = 0
            while (i < raw.length) {
                if (raw.startsWith("<![CDATA[", i)) {
                    val end = raw.indexOf("]]>", i + 9)
                    if (end < 0) throw FormatException("CDATA without an end")
                    out.append(raw, i + 9, end)
                    i = end + 3
                } else if (raw[i] == '&') {
                    val semi = raw.indexOf(';', i + 1)
                    val ent = if (semi > 0 && semi - i <= 10) raw.substring(i + 1, semi) else ""
                    val ch: String? = when {
                        ent == "amp" -> "&"
                        ent == "lt" -> "<"
                        ent == "gt" -> ">"
                        ent == "quot" -> "\""
                        ent == "apos" -> "'"
                        ent.startsWith("#x") || ent.startsWith("#X") ->
                            ent.substring(2).toIntOrNull(16)?.let { String(Character.toChars(it)) }
                        ent.startsWith("#") -> ent.substring(1).toIntOrNull()?.let { String(Character.toChars(it)) }
                        else -> null
                    }
                    if (ch != null) {
                        out.append(ch)
                        i = semi + 1
                    } else {
                        out.append('&')
                        i++
                    }
                } else {
                    out.append(raw[i])
                    i++
                }
            }
            return out.toString()
        }

        private fun value(tag: Tag): Any? {
            if (tag.closing) throw FormatException("</${tag.name}> where a value was expected")
            return when (tag.name) {
                "dict" -> {
                    val map = LinkedHashMap<String, Any?>()
                    if (tag.selfClosing) return map
                    while (true) {
                        val t = nextTag() ?: throw FormatException("<dict> without an end")
                        if (t.closing && t.name == "dict") return map
                        if (t.name != "key" || t.closing) throw FormatException("<${t.name}> where <key> was expected")
                        val key = if (t.selfClosing) "" else text("key")
                        val v = nextTag() ?: throw FormatException("key '$key' without a value")
                        map[key] = value(v)
                    }
                }
                "array" -> {
                    val list = ArrayList<Any?>()
                    if (tag.selfClosing) return list
                    while (true) {
                        val t = nextTag() ?: throw FormatException("<array> without an end")
                        if (t.closing && t.name == "array") return list
                        list += value(t)
                    }
                }
                "string" -> if (tag.selfClosing) "" else text("string")
                "integer" -> {
                    val t = text("integer").trim()
                    (if (t.startsWith("0x") || t.startsWith("0X")) t.substring(2).toLongOrNull(16) else t.toLongOrNull())
                        ?: throw FormatException("bad <integer> '$t'")
                }
                "real" -> text("real").trim().let { it.toDoubleOrNull() ?: throw FormatException("bad <real> '$it'") }
                "true" -> true.also { if (!tag.selfClosing) text("true") }
                "false" -> false.also { if (!tag.selfClosing) text("false") }
                "date" -> if (tag.selfClosing) "" else text("date").trim()
                "data" -> if (tag.selfClosing) ByteArray(0) else decodeBase64(text("data"))
                else -> throw FormatException("unknown plist element <${tag.name}>")
            }
        }

        private fun decodeBase64(text: String): ByteArray {
            val clean = text.filterNot { it.isWhitespace() }
            return try {
                java.util.Base64.getDecoder().decode(clean)
            } catch (e: IllegalArgumentException) {
                throw FormatException("bad <data>: ${e.message}")
            }
        }
    }

    // ------------------------------------------------------------------------------------------------ binary

    /**
     * bplist00: header "bplist00", objects, an offset table and a 32-byte trailer (offset size, object reference size,
     * object count, top object, offset table position; big-endian). Every offset and count is checked against the
     * file size, and nesting is limited, so a damaged file gives a [FormatException] instead of a loop or a crash.
     */
    private class Binary(private val b: ByteArray) {
        private var offsetSize = 0
        private var refSize = 0
        private var count = 0
        private var tablePos = 0

        fun parse(): Any? {
            if (b.size < 40) throw FormatException("binary plist too short (${b.size} bytes)")
            val t = b.size - 32
            offsetSize = b[t + 6].toInt() and 0xFF
            refSize = b[t + 7].toInt() and 0xFF
            val n = uint(t + 8, 8)
            val top = uint(t + 16, 8)
            val table = uint(t + 24, 8)
            if (offsetSize !in 1..8 || refSize !in 1..8) throw FormatException("bad binary plist trailer")
            if (n <= 0 || n > b.size || top < 0 || top >= n) throw FormatException("bad binary plist object count")
            if (table < 8 || table + n * offsetSize > t) throw FormatException("bad binary plist offset table")
            count = n.toInt()
            tablePos = table.toInt()
            return obj(top.toInt(), 0)
        }

        private fun uint(pos: Int, len: Int): Long {
            if (pos < 0 || len < 0 || pos + len > b.size) throw FormatException("binary plist: read past the end")
            var v = 0L
            for (i in 0 until len) v = (v shl 8) or (b[pos + i].toLong() and 0xFF)
            if (len == 8 && v < 0) throw FormatException("binary plist: value out of range")
            return v
        }

        private fun offsetOf(index: Int): Int {
            if (index < 0 || index >= count) throw FormatException("binary plist: object reference out of range")
            val off = uint(tablePos + index * offsetSize, offsetSize)
            if (off < 8 || off >= b.size - 32) throw FormatException("binary plist: object offset out of range")
            return off.toInt()
        }

        /** Length of a sized object: the marker's low nibble, or an integer object right after it when that is 0xF. */
        private fun sized(pos: Int, nibble: Int): Pair<Int, Int> {
            if (nibble != 0xF) return nibble to pos + 1
            val m = b.getOrNull(pos + 1)?.toInt()?.and(0xFF) ?: throw FormatException("binary plist: read past the end")
            if (m shr 4 != 0x1) throw FormatException("binary plist: bad length marker")
            val len = 1 shl (m and 0xF)
            val v = uint(pos + 2, len)
            if (v > b.size) throw FormatException("binary plist: length out of range")
            return v.toInt() to pos + 2 + len
        }

        private fun obj(index: Int, depth: Int): Any? {
            if (depth > 64) throw FormatException("binary plist: nested too deep")
            val pos = offsetOf(index)
            val marker = b[pos].toInt() and 0xFF
            val nibble = marker and 0xF
            return when (marker shr 4) {
                0x0 -> when (marker) {
                    0x00 -> null
                    0x08 -> false
                    0x09 -> true
                    else -> throw FormatException("binary plist: unknown marker 0x%02x".format(marker))
                }
                0x1 -> {
                    val len = 1 shl nibble
                    if (len > 16) throw FormatException("binary plist: integer of $len bytes")
                    // 16-byte integers: the low 8 bytes (no bundle key needs more)
                    if (len == 16) signed(pos + 9, 8) else if (len == 8) signed(pos + 1, 8) else uint(pos + 1, len)
                }
                0x2 -> when (nibble) {
                    2 -> java.lang.Float.intBitsToFloat(uint(pos + 1, 4).toInt()).toDouble()
                    3 -> java.lang.Double.longBitsToDouble(signed(pos + 1, 8))
                    else -> throw FormatException("binary plist: real of ${1 shl nibble} bytes")
                }
                0x3 -> java.lang.Double.longBitsToDouble(signed(pos + 1, 8))
                0x4 -> {
                    val (len, start) = sized(pos, nibble)
                    if (start + len > b.size) throw FormatException("binary plist: data past the end")
                    b.copyOfRange(start, start + len)
                }
                0x5 -> {
                    val (len, start) = sized(pos, nibble)
                    if (start + len > b.size) throw FormatException("binary plist: string past the end")
                    String(b, start, len, StandardCharsets.US_ASCII)
                }
                0x6 -> {
                    val (len, start) = sized(pos, nibble)
                    if (start + len.toLong() * 2 > b.size) throw FormatException("binary plist: string past the end")
                    String(b, start, len * 2, StandardCharsets.UTF_16BE)
                }
                0x8 -> uint(pos + 1, nibble + 1)
                0xA, 0xC -> {
                    val (len, start) = sized(pos, nibble)
                    if (start + len.toLong() * refSize > b.size) throw FormatException("binary plist: array past the end")
                    val list = ArrayList<Any?>(len)
                    for (i in 0 until len) list += obj(uint(start + i * refSize, refSize).toInt(), depth + 1)
                    list
                }
                0xD -> {
                    val (len, start) = sized(pos, nibble)
                    if (start + len.toLong() * refSize * 2 > b.size) throw FormatException("binary plist: dict past the end")
                    val map = LinkedHashMap<String, Any?>(len * 2)
                    for (i in 0 until len) {
                        val key = obj(uint(start + i * refSize, refSize).toInt(), depth + 1)
                        val value = obj(uint(start + (len + i) * refSize, refSize).toInt(), depth + 1)
                        map[key as? String ?: throw FormatException("binary plist: a dictionary key is not a string")] = value
                    }
                    map
                }
                else -> throw FormatException("binary plist: unknown marker 0x%02x".format(marker))
            }
        }

        private fun signed(pos: Int, len: Int): Long {
            if (pos < 0 || pos + len > b.size) throw FormatException("binary plist: read past the end")
            var v = 0L
            for (i in 0 until len) v = (v shl 8) or (b[pos + i].toLong() and 0xFF)
            return v
        }
    }
}
