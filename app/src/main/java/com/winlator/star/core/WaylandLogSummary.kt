package com.winlator.star.core

/**
 * The settings summary at the start of a Wayland session log ("setup" lines): app, device, game, container and
 * the environment the graphics side of the game gets. It has to be safe to share: only variables of known
 * graphics / translator families are written, never one whose name looks like a credential.
 */
object WaylandLogSummary {
    /** Log Manager switch, default on. */
    const val PREF = "enable_wayland_log"

    /** A session log line holds 1023 bytes; longer lists continue on the next line. */
    private const val LINE = 900

    private val FAMILIES = listOf("BANNER_", "MESA_", "TU_", "IR3_", "FD_", "ZINK_", "GALLIUM_", "DXVK_", "VKD3D_", "FEX_",
        "BOX64_", "WRAPPER_", "ADRENOTOOLS_", "WINE", "PROTON_", "VK_", "LSFG_", "WIN_FG_")
    private val NAMES = setOf("vblank_mode")
    private val CREDENTIAL = Regex("KEY|TOKEN|SECRET|PASS|AUTH|COOKIE|TICKET|ACCOUNT|USER", RegexOption.IGNORE_CASE)

    fun shown(name: String): Boolean =
        (name in NAMES || FAMILIES.any { name.startsWith(it) }) && !CREDENTIAL.containsMatchIn(name)

    /** "A=1 B=2 …" of the variables that may be shown, sorted, split into lines that fit. */
    @JvmStatic fun environment(env: Map<String, String?>): List<String> {
        val lines = ArrayList<String>()
        val line = StringBuilder()
        for ((name, value) in env.toSortedMap()) {
            if (!shown(name) || value == null) continue
            val item = "$name=" + value.replace('\n', ' ').let { if (it.length > LINE / 2) it.take(LINE / 2) + "…" else it }
            if (line.isNotEmpty() && line.length + item.length + 1 > LINE) { lines.add(line.toString()); line.setLength(0) }
            if (line.isNotEmpty()) line.append(' ')
            line.append(item)
        }
        if (line.isNotEmpty()) lines.add(line.toString())
        return lines.map { "environment: $it" }
    }

    /** "label: a · b" without the empty parts; null when nothing is left. */
    @JvmStatic fun line(label: String, vararg parts: String?): String? =
        parts.filter { !it.isNullOrBlank() }.joinToString(" · ") { it!!.trim() }.ifEmpty { null }?.let { "$label: $it" }
}
