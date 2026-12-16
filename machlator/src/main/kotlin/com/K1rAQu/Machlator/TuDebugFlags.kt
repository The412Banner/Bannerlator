package com.K1rAQu.Machlator

/**
 * Mesa Turnip TU_DEBUG flags. Names are taken verbatim from tu_debug_options[] in
 * mesa/src/freedreno/vulkan/tu_util.cc (Mesa main, fetched 2026-11-24). Turnip parses the variable with
 * parse_debug_string(), so names an older Turnip build does not know are ignored. Proprietary Qualcomm
 * drivers ignore TU_DEBUG entirely.
 *
 * Descriptions are short paraphrases of what the flag name controls; see Mesa's freedreno docs for details.
 * Each is given in English and Russian; [Flag.hint] / [Group.title] follow the interface language (L10n).
 */
object TuDebugFlags {
    data class Flag(val name: String, private val en: String, private val ru: String = en) {
        val hint: String get() = tr(en, ru, en)
    }

    data class Group(private val en: String, private val ru: String, val flags: List<Flag>) {
        val title: String get() = tr(en, ru, en)
    }

    val GROUPS = listOf(
        Group(
            "Rendering / compatibility", "Рендер / совместимость",
            listOf(
                Flag("sysmem", "Force rendering to system memory (no tiled GMEM)",
                    "Принудительный рендер в системную память (без тайлового GMEM)"),
                Flag("gmem", "Force tiled rendering through GMEM", "Принудительный тайловый рендер через GMEM"),
                Flag("nobin", "Disable the binning pass", "Отключить binning-проход"),
                Flag("forcebin", "Force the binning pass", "Принудительный binning-проход"),
                Flag("nobinmerging", "Do not merge bins", "Не объединять бины"),
                Flag("nocb", "Disable concurrent binning", "Отключить concurrent binning"),
                Flag("forcecb", "Force concurrent binning", "Принудительный concurrent binning"),
                Flag("noubwc", "Disable UBWC image compression", "Отключить UBWC-сжатие изображений"),
                Flag("nolrz", "Disable LRZ (early Z test)", "Отключить LRZ (ранний Z-тест)"),
                Flag("nolrzfc", "Disable LRZ fast clear", "Отключить fast-clear для LRZ"),
                Flag("nomultipos", "Disable multi-position output", "Отключить multi-position вывод"),
                Flag("nofdm", "Disable the fragment density map", "Отключить fragment density map"),
                Flag("noconcurrentresolves", "Disable concurrent resolves", "Отключить параллельные resolve"),
                Flag("noconcurrentunresolves", "Disable concurrent unresolves", "Отключить параллельные unresolve"),
                Flag("3d_load", "Load attachments through the 3D path", "Загрузка вложений через 3D-путь"),
                Flag("unaligned_store", "Unaligned store mode", "Режим unaligned store"),
                Flag("rast_order", "Enable rasterization-order access", "Включить rasterization order доступ"),
                Flag("push_consts_per_stage", "Push constants per shader stage",
                    "Push-константы отдельно для каждой стадии"),
                Flag("dynamic", "Force dynamic state", "Принудительно динамическое состояние"),
                Flag("hiprio", "High GPU queue priority", "Высокий приоритет GPU-очереди"),
                Flag("computeroundrobin", "Round-robin for compute", "Round-robin для compute"),
                Flag("gmem_warmup", "GMEM warm-up", "GMEM warmup"),
                Flag("fdm", "Fragment density map (debugging)", "Fragment density map (отладка)"),
                Flag("fdmoffset", "Fragment density map offset (debugging)", "Fragment density map offset (отладка)"),
            ),
        ),
        Group(
            "Crash hunting (slow)", "Поиск падений (медленно)",
            listOf(
                Flag("flushall", "Flush caches after every command", "Сбрасывать кэши после каждой команды"),
                Flag("syncdraw", "Wait for the GPU after every draw", "Ждать GPU после каждого draw"),
                Flag("check_cmd_buffer_status", "Check command buffer status", "Проверять статус командных буферов"),
            ),
        ),
        Group(
            "Logs and dumps", "Логи и дампы",
            listOf(
                Flag("startup", "Driver initialisation log", "Лог инициализации драйвера"),
                Flag("perf", "Performance warnings", "Предупреждения о производительности"),
                Flag("perfc", "Performance counters", "Счётчики производительности"),
                Flag("perfcraw", "Raw performance counters", "Сырые счётчики производительности"),
                Flag("nir", "Dump shader NIR", "Дамп NIR шейдеров"),
                Flag("dumpas", "Dump shader assembly", "Дамп ассемблера шейдеров"),
                Flag("layout", "Image layout log", "Лог раскладки изображений"),
                Flag("bos", "Buffer object log", "Лог буферных объектов"),
                Flag("log_skip_gmem_ops", "Log skipped GMEM operations", "Лог пропущенных GMEM-операций"),
                Flag("rd", "Dump the command stream (RD)", "Дамп командного потока (RD)"),
                Flag("comm", "comm debugging", "Отладка comm"),
            ),
        ),
        // No longer in Mesa main's tu_debug_options[]: only Turnip builds on an older Mesa base / forks read them.
        Group(
            "Old Turnip builds", "Старые сборки Turnip",
            listOf(
                Flag("noconform", "Expose features that did not pass conformance (old builds)",
                    "Открывать возможности, не прошедшие conformance (старые сборки)"),
                Flag("deck_emu", "Steam Deck emulation (old builds)", "Эмуляция Steam Deck (старые сборки)"),
            ),
        ),
    )

    val ALL: List<Flag> = GROUPS.flatMap { it.flags }

    /**
     * TU_AUTOTUNE_ALGO values (tu_autotune::get_env_config in src/freedreno/vulkan/tu_autotune.cc): how Turnip picks
     * sysmem vs GMEM (tiled) rendering per render pass. "" = unset (driver default = bandwidth). Older Turnip builds
     * without the variable ignore it; unknown values make Turnip warn and keep its default.
     */
    val AUTOTUNE_ALGOS: List<Flag> = listOf(
        Flag("", "Driver default (bandwidth)", "По умолчанию драйвера (bandwidth)"),
        Flag("bandwidth", "Estimate memory traffic from the number of draws and attachments",
            "Оценка трафика памяти по числу draw и вложений"),
        Flag("profiled", "Time every pass on the GPU in both modes and pick the faster",
            "Замер времени GPU каждого пасса в обоих режимах, выбор быстрого"),
        Flag("profiled_imm", "Like profiled, but decide right after measuring",
            "Как profiled, но решение принимается сразу после замера"),
        Flag("prefer_sysmem", "Always sysmem until GMEM is clearly faster",
            "Всегда sysmem, пока GMEM не окажется явно быстрее"),
        Flag("prefer_gmem", "Always GMEM until sysmem is clearly faster",
            "Всегда GMEM, пока sysmem не окажется явно быстрее"),
    )

    fun autotuneLabel(value: String): String =
        AUTOTUNE_ALGOS.firstOrNull { it.name == value }?.let { if (it.name.isEmpty()) "default" else it.name } ?: value

    /**
     * IR3_SHADER_DEBUG values (shader_debug_options in src/freedreno/ir3/ir3_compiler.c) worth an A/B test. Unknown
     * names are ignored by Mesa. A non-empty value makes the runtime use its own pipeline cache file (cold compile on
     * the first launch), so binaries built without the flag are not reused.
     */
    val IR3_DEBUG_OPTIONS: List<Flag> = listOf(
        Flag("", "Not set (normal compilation)", "Не задано (обычная компиляция)"),
        Flag("nopreamble", "No preamble: uniform loads stay in the shader body (tests the cost of a draw)",
            "Без preamble: uniform-загрузки остаются в теле шейдера (тест стоимости draw)"),
        Flag("noearlypreamble", "Late preamble only, no early one", "Preamble только поздний, без раннего"),
        Flag("nodescprefetch", "No descriptor prefetch in the preamble", "Без предвыборки дескрипторов в preamble"),
    )

    fun ir3DebugLabel(value: String): String =
        IR3_DEBUG_OPTIONS.firstOrNull { it.name == value }
            ?.let { if (it.name.isEmpty()) tr("not set", "не задано", "не задано") else it.name } ?: value

    fun parse(value: String): Set<String> =
        value.split(',').map { it.trim() }.filter { it.isNotEmpty() }.toSet()

    /** Joins checked flags (table order) and free-form extra flags into the TU_DEBUG value. */
    fun join(checked: Set<String>, extra: String): String {
        val known = ALL.map { it.name }.filter { it in checked }
        val extras = parse(extra).filter { it !in known }
        return (known + extras).joinToString(",")
    }
}
