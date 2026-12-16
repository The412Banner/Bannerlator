package com.K1rAQu.Machlator

/**
 * The game's own graphics switches, grouped into presets that run from "off" to "ultra".
 *
 * Every switch is one of the engine's config variables (group + name, listed from the binary by tools/cvar_scan.py);
 * the runtime finds it in the game's registry and writes its value while the game runs
 * (MachlatorJni.nativeGameVarSet). The last level of every group is always "ultra": no override at all, the game
 * decides. A lower level overrides the variables it names and gives the rest of the group back to the game.
 *
 * After the user tried everything on the phone (0.1.109-0.1.120) only shadows, anti-aliasing and the population
 * slider were kept. Fog, lighting, reflections, post-processing and world detail came back in 0.1.127 at their
 * request, this time with levels cut by measurement: every group and the single fog / lighting variables were
 * switched off for 20 s each in a still city scene (1280x720, system driver, GPU 61 ms per frame; the table is in
 * docs/game-cvars.md). The milliseconds in the hints are from that one scene. Any other variable can still be tried
 * through the runtime's command file.
 */
object GameGraphics {
    const val BOOL = 1
    const val FLOAT = 3
    /** The game profiles that have groups here (= the profile ids of runtime/profiles). */
    const val PROFILE_CP2077 = "cp2077"
    const val PROFILE_PALWORLD = "palworld"
    private const val FT = "Developer/FeatureToggles"
    private const val SH = "Rendering/Shadows"

    /** One override: [mode] 0 = [value] itself, 1 = the game's own value multiplied by [value]. */
    class Op(val group: String, val name: String, val type: Int, val mode: Int, val value: Float)

    /**
     * One level of a group. [key] (the English label) is what LiveSettings saves, so a saved choice survives a change
     * of the interface language; [ru] is the Russian label, also accepted when read back (builds before 0.1.207 saved
     * the Russian one).
     */
    class Level(val key: String, private val ru: String, private val hintEn: String, private val hintRu: String,
                val ops: List<Op>, private val uk: String = "", private val hintUk: String = "") {
        val label: String get() = tr(key, ru, uk.ifEmpty { key })
        val hint: String get() = tr(hintEn, hintRu, hintUk.ifEmpty { hintEn })
        fun matches(saved: String): Boolean = saved == key || saved == ru
    }

    class Group(val id: String, private val titleEn: String, private val titleRu: String, val levels: List<Level>,
                private val titleUk: String = "", val profile: String = PROFILE_CP2077) {
        val title: String get() = tr(titleEn, titleRu, titleUk.ifEmpty { titleEn })
        val ultra: Int get() = levels.lastIndex
        /** Every variable some level of the group touches. */
        val vars: List<Op> by lazy { levels.flatMap { it.ops }.distinctBy { it.group + "/" + it.name } }
    }

    private fun off(vararg names: String) = names.map { Op(FT, it, BOOL, 0, 0f) }
    private fun on(vararg names: String) = names.map { Op(FT, it, BOOL, 0, 1f) }
    private fun scale(group: String, factor: Float, vararg names: String) = names.map { Op(group, it, FLOAT, 1, factor) }
    private fun mipBias(bias: Float) = listOf(
        Op("Editor/MipBias", "EnableCustomMipBias", BOOL, 0, 1f),
        Op("Editor/MipBias", "ForceCustomMipBias", FLOAT, 0, bias),
    )

    private val cascadeRanges = arrayOf(
        "CascadeRange0", "CascadeRange1", "CascadeRange2", "CascadeRange3",
        "CascadeRangeAtNight0", "CascadeRangeAtNight1", "CascadeRangeAtNight2", "CascadeRangeAtNight3",
    )
    private val cascadeMeshSizes = arrayOf(
        "CascadesHeuristicMinMeshSizeInCascade0", "CascadesHeuristicMinMeshSizeInCascade1",
        "CascadesHeuristicMinMeshSizeInCascade2", "CascadesHeuristicMinMeshSizeInCascade3",
    )
    private val ULTRA = Level("ULTRA", "УЛЬТРА", "as the game set it", "как задала игра", emptyList(),
                uk = "УЛЬТРА", hintUk = "як задала гра")

    val groups: List<Group> = listOf(
        Group("shadows", "Shadows", "Тени", listOf(
            Level("OFF", "ВЫКЛ", "no shadows: sun, lamps, distant, contact",
                "без теней: солнце, лампы, дальние, контактные",
                off("CascadeShadows", "LocalShadows", "DistantShadows", "ContactShadows"),
                uk = "ВИМК", hintUk = "без тіней: сонце, лампи, далекі, контактні"),
            Level("LOW", "НИЗКО", "sun only: cascades half as far, small objects cast none, no filtering",
                "только солнце: каскады вдвое ближе, мелкие объекты тени не дают, без фильтра",
                off("LocalShadows", "DistantShadows", "ContactShadows") + on("MacUseUnfilteredShadows") +
                    scale(SH, 0.5f, *cascadeRanges) + scale(SH, 3f, *cascadeMeshSizes),
                uk = "НИЗЬКО", hintUk = "лише сонце: каскади вдвічі ближче, дрібні об'єкти тіні не дають, без фільтра"),
            Level("MEDIUM", "СРЕДНЕ", "sun and lamps: cascades at 3/4 range, no distant or contact shadows",
                "солнце и лампы: каскады на 3/4 дальности, без дальних и контактных",
                off("DistantShadows", "ContactShadows") +
                    scale(SH, 0.75f, *cascadeRanges) + scale(SH, 2f, *cascadeMeshSizes),
                uk = "СЕРЕДНЬО", hintUk = "сонце й лампи: каскади на 3/4 дальності, без далеких і контактних"),
            Level("HIGH", "ВЫСОКО", "everything but contact shadows", "всё, кроме контактных теней",
                off("ContactShadows"),
                uk = "ВИСОКО", hintUk = "усе, крім контактних тіней"),
            ULTRA,
        ), titleUk = "Тіні"),
        // The game's variables hold one anti-aliasing switch (TAA): the binary has an FXAA render node
        // (CRenderNode_ApplyFXAA) but no variable that selects it. The middle level drops the game's sharpening pass
        // (CAS) that follows TAA. It was removed in 0.1.111 because it made no visible difference on the phone, and
        // came back at the user's request once the passes were measured (docs/optimization-audit-3.md): the CAS
        // dispatch costs about 0.3 ms of GPU time per frame at 720p, the TAA pass about 0.4 ms. Both flags are read
        // every frame by the function that builds the frame's feature mask (docs/game-cvars.md), so a write while
        // the game runs takes effect.
        Group("aa", "Anti-aliasing", "Сглаживание", listOf(
            Level("OFF", "ВЫКЛ", "no TAA and no sharpening: fastest, but with jaggies and shimmering fine detail",
                "без TAA и резкости: быстрее всего, но с лесенками и мерцанием мелких деталей",
                off("Antialiasing", "ConstrastAdaptiveSharpening"),
                uk = "ВИМК", hintUk = "без TAA і різкості: найшвидше, але зі сходинками й мерехтінням дрібних деталей"),
            Level("TAA NO CAS", "TAA БЕЗ CAS", "TAA without the game's sharpening pass: about −0.3 ms of GPU time " +
                "per frame at 720p; sharpening is left to the upscaler",
                "TAA без прохода резкости игры: около −0,3 мс GPU на кадр при 720p; резкость остаётся за апскейлером",
                off("ConstrastAdaptiveSharpening"),
                uk = "TAA БЕЗ CAS", hintUk = "TAA без проходу різкості гри: близько −0,3 мс GPU на кадр при 720p; різкість залишається за апскейлером"),
            Level("TAA", "TAA", "the game's temporal anti-aliasing and its sharpening (its variables offer no other mode)",
                "временное сглаживание игры и её резкость (другого режима среди её переменных нет)",
                emptyList(),
                uk = "TAA", hintUk = "часове згладжування гри та її різкість (іншого режиму серед її змінних немає)"),
        ), titleUk = "Згладжування"),
        // The groups below are ordered by what switching them off saved in the measured scene.
        Group("fog", "Fog and clouds", "Туман и облака", listOf(
            Level("OFF", "ВЫКЛ", "no fog or clouds at all: about −6.7 ms of GPU time per frame",
                "без тумана и облаков вообще: около −6,7 мс GPU на кадр",
                off("VolumetricFog", "DistantVolFog", "VolumetricClouds", "DistantFog"),
                uk = "ВИМК", hintUk = "без туману й хмар узагалі: близько −6,7 мс GPU на кадр"),
            Level("LOW", "НИЗКО", "only the simple distant fog (it costs nothing): about −6.5 ms",
                "только простой дальний туман (он бесплатный): около −6,5 мс",
                off("VolumetricFog", "DistantVolFog", "VolumetricClouds"),
                uk = "НИЗЬКО", hintUk = "лише простий далекий туман (він безкоштовний): близько −6,5 мс"),
            Level("MEDIUM", "СРЕДНЕ", "no volumetric fog, clouds stay: about −4.3 ms",
                "без объёмного тумана, облака остаются: около −4,3 мс", off("VolumetricFog"),
                uk = "СЕРЕДНЬО", hintUk = "без об'ємного туману, хмари залишаються: близько −4,3 мс"),
            ULTRA,
        ), titleUk = "Туман і хмари"),
        Group("lighting", "Lighting", "Освещение", listOf(
            Level("OFF", "ВЫКЛ", "no ambient occlusion and no bounced light, a flat image: about −4.7 ms",
                "без затенения в углах и без отражённого света, картинка плоская: около −4,7 мс",
                off("SSAO", "DistantGI", "GlobalIllumination"),
                uk = "ВИМК", hintUk = "без затінення в кутах і без відбитого світла, картинка пласка: близько −4,7 мс"),
            Level("LOW", "НИЗКО", "no ambient occlusion (SSAO) and no distant bounced light: about −3.2 ms",
                "без затенения в углах (SSAO) и дальнего отражённого света: около −3,2 мс",
                off("SSAO", "DistantGI"),
                uk = "НИЗЬКО", hintUk = "без затінення в кутах (SSAO) і далекого відбитого світла: близько −3,2 мс"),
            Level("MEDIUM", "СРЕДНЕ", "no ambient occlusion (SSAO): about −2.7 ms",
                "без затенения в углах (SSAO): около −2,7 мс", off("SSAO"),
                uk = "СЕРЕДНЬО", hintUk = "без затінення в кутах (SSAO): близько −2,7 мс"),
            ULTRA,
        ), titleUk = "Освітлення"),
        Group("post", "Post-processing", "Постобработка", listOf(
            Level("OFF", "ВЫКЛ", "no bloom, blur, flares, grain or distortion: about −1.2 ms",
                "без свечения, размытия, бликов, зерна и искажений: около −1,2 мс",
                off("Bloom", "DepthOfField", "MotionBlur", "ChromaticAberration", "FilmGrain", "Vignette",
                    "ImageBasedFlares", "Distortion", "ScreenSpaceHeatHaze", "ScreenSpaceRain"),
                uk = "ВИМК", hintUk = "без світіння, розмиття, відблисків, зерна й спотворень: близько −1,2 мс"),
            ULTRA,
        ), titleUk = "Постобробка"),
        Group("reflections", "Reflections", "Отражения", listOf(
            Level("OFF", "ВЫКЛ", "no screen-space reflections: about −1 ms (can be more on wet streets)",
                "без экранных отражений: около −1 мс (на мокрых улицах может быть больше)",
                off("ScreenSpaceReflection", "ScreenSpacePlanarReflection"),
                uk = "ВИМК", hintUk = "без екранних відбиттів: близько −1 мс (на мокрих вулицях може бути більше)"),
            ULTRA,
        ), titleUk = "Відбиття"),
        // Texture mip bias of the frame (docs/game-cvars.md, function 0x1046271ac): with the game's upscaler on it is
        // log2(render width / output width) - 1, clamped to [-3, 0], e.g. -2 with FSR "Performance": textures are
        // read from finer mips than the output resolution needs, one level finer even than the output's own. With
        // Editor/MipBias/EnableCustomMipBias the frame uses ForceCustomMipBias instead (read every frame, so the
        // level applies live). Coarser mips mean fewer texture bytes read per pixel and better cache hits; on a phone
        // screen the difference in sharpness is small. Unmeasured (2026-12-04): fps / picture to be checked.
        Group("mipbias", "Texture sharpness", "Резкость текстур", listOf(
            Level("+1", "+1", "textures one mip level coarser than the screen needs: least memory traffic, " +
                "visibly softer up close",
                "текстуры на уровень грубее, чем нужно экрану: меньше всего чтений памяти, вблизи заметно мягче",
                mipBias(1f),
                uk = "+1", hintUk = "текстури на рівень грубіші, ніж потрібно екрану: найменше читань пам'яті, зблизька помітно м'якше"),
            Level("+0.5", "+0,5", "half a mip level coarser: a little softer",
                "на полуровня грубее: чуть мягче", mipBias(0.5f),
                uk = "+0,5", hintUk = "на пів рівня грубіше: трохи м'якше"),
            Level("0", "0", "mips that fit the screen: without the extra sharpening the game adds with its " +
                "upscaler (up to 2-3 levels finer); no change without an upscaler",
                "мипы по экрану: без лишней резкости, которую игра добавляет с апскейлером (до 2–3 уровней " +
                    "мельче); без апскейлера ничего не меняет",
                mipBias(0f),
                uk = "0", hintUk = "міпи за екраном: без зайвої різкості, яку гра додає з апскейлером (до 2–3 рівнів дрібніше); без апскейлера нічого не змінює"),
            Level("GAME", "ИГРА", "as the game set it", "как задала игра", emptyList(),
                uk = "ГРА", hintUk = "як задала гра"),
        ), titleUk = "Різкість текстур"),
        Group("world", "World detail", "Детали мира", listOf(
            Level("OFF", "ВЫКЛ", "no hair, decals or weather: about −0.9 ms in an empty scene",
                "без волос, декалей и погоды: около −0,9 мс в пустой сцене",
                off("Hair", "DynamicDecals", "RainMap", "Weather", "RuntimeTangentUpdate"),
                uk = "ВИМК", hintUk = "без волосся, декалей і погоди: близько −0,9 мс у порожній сцені"),
            ULTRA,
        ), titleUk = "Деталі світу"),
    ) + palworldGroups()

    /** The groups of one game: only they are shown and applied while it runs. */
    fun groupsFor(profileId: String): List<Group> = groups.filter { it.profile == profileId }

    fun group(id: String): Group? = groups.firstOrNull { it.id == id }

    // ---- Palworld (user, 2026-12-10: view distance and LOD levels that change while the game runs) -----------------
    // Unreal console variables, sent by the profile through the game's own console command function (group "ue":
    // the variable's name, the value itself), and the profile's cap on the loading range of the far world pieces
    // (group "pal", "far_range_cm"; 0 = the game's own ranges). The engine has no "back to the game's value" for a
    // console variable, so every level names its values and the last level, "GAME", sends nothing: chosen at start
    // the game keeps its own values; chosen in the middle of a run it takes effect at the next start (the far pieces
    // are the exception: their cap is lifted at once).
    private fun ue(name: String, value: Float) = Op("ue", name, FLOAT, 0, value)
    private fun farRange(km: Int) = listOf(Op("pal", "far_range_cm", FLOAT, 0, km * 100000f))
    // A getter: `groups` above is built before the properties declared here get their values.
    private val PAL_GAME get() = Level("GAME", "ИГРА", "as the game set it (after a lower level: from the next start)",
        "как задала игра (после более низкого уровня: со следующего запуска)", emptyList(),
        uk = "ГРА", hintUk = "як задала гра (після нижчого рівня: з наступного запуску)")

    private fun palworldGroups(): List<Group> = listOf(
        Group("pal_view", "View distance", "Дальность видимости", listOf(
            Level("30 %", "30 %", "objects disappear at 30 % of their distance", "объекты пропадают на 30 % своей дальности",
                listOf(ue("r.ViewDistanceScale", 0.3f)), hintUk = "об'єкти зникають на 30 % своєї дальності"),
            Level("50 %", "50 %", "objects disappear at half their distance", "объекты пропадают на половине своей дальности",
                listOf(ue("r.ViewDistanceScale", 0.5f)), hintUk = "об'єкти зникають на половині своєї дальності"),
            Level("65 %", "65 %", "what the game gives handhelds", "как игра ставит портативным консолям",
                listOf(ue("r.ViewDistanceScale", 0.65f)), hintUk = "як гра ставить портативним консолям"),
            Level("80 %", "80 %", "a little closer than full", "чуть ближе полной",
                listOf(ue("r.ViewDistanceScale", 0.8f)), hintUk = "трохи ближче за повну"),
            Level("100 %", "100 %", "full distance", "полная дальность",
                listOf(ue("r.ViewDistanceScale", 1f)), hintUk = "повна дальність"),
            PAL_GAME,
        ), titleUk = "Дальність видимості", profile = PROFILE_PALWORLD),
        Group("pal_far", "Far world pieces", "Дальние куски мира", listOf(
            Level("1 KM", "1 КМ", "far rocks, towers and islands load within 1 km (the game: up to 12 km)",
                "дальние скалы, башни и острова грузятся в пределах 1 км (игра: до 12 км)", farRange(1),
                uk = "1 КМ", hintUk = "далекі скелі, вежі й острови вантажаться в межах 1 км (гра: до 12 км)"),
            Level("2 KM", "2 КМ", "within 2 km", "в пределах 2 км", farRange(2), uk = "2 КМ", hintUk = "у межах 2 км"),
            Level("4 KM", "4 КМ", "within 4 km", "в пределах 4 км", farRange(4), uk = "4 КМ", hintUk = "у межах 4 км"),
            Level("8 KM", "8 КМ", "within 8 km", "в пределах 8 км", farRange(8), uk = "8 КМ", hintUk = "у межах 8 км"),
            Level("GAME", "ИГРА", "as the game set it: up to 12 km", "как задала игра: до 12 км",
                listOf(Op("pal", "far_range_cm", FLOAT, 0, 0f)), uk = "ГРА", hintUk = "як задала гра: до 12 км"),
        ), titleUk = "Далекі шматки світу", profile = PROFILE_PALWORLD),
        Group("pal_lod", "Mesh detail (LOD)", "Детализация мешей (LOD)", listOf(
            Level("LOWEST", "МИНИМУМ", "simple models four times closer, characters one level simpler",
                "простые модели вчетверо ближе, персонажи на уровень проще",
                listOf(ue("r.StaticMeshLODDistanceScale", 4f), ue("r.SkeletalMeshLODBias", 1f)),
                uk = "МІНІМУМ", hintUk = "прості моделі вчетверо ближче, персонажі на рівень простіші"),
            Level("LOW", "НИЗКО", "simple models twice closer (what the game gives handhelds)",
                "простые модели вдвое ближе (как игра ставит портативным консолям)",
                listOf(ue("r.StaticMeshLODDistanceScale", 2f), ue("r.SkeletalMeshLODBias", 0f)),
                uk = "НИЗЬКО", hintUk = "прості моделі вдвічі ближче (як гра ставить портативним консолям)"),
            Level("MEDIUM", "СРЕДНЕ", "simple models one and a half times closer", "простые модели в полтора раза ближе",
                listOf(ue("r.StaticMeshLODDistanceScale", 1.5f), ue("r.SkeletalMeshLODBias", 0f)),
                uk = "СЕРЕДНЬО", hintUk = "прості моделі в півтора раза ближче"),
            Level("FULL", "ПОЛНАЯ", "the models' own distances", "собственные дальности моделей",
                listOf(ue("r.StaticMeshLODDistanceScale", 1f), ue("r.SkeletalMeshLODBias", 0f)),
                uk = "ПОВНА", hintUk = "власні дальності моделей"),
            PAL_GAME,
        ), titleUk = "Деталізація мешів (LOD)", profile = PROFILE_PALWORLD),
        Group("pal_foliage", "Foliage", "Листва", listOf(
            Level("LOWEST", "МИНИМУМ", "grass and bushes simplify at 40 % of the distance, small ones are not drawn",
                "трава и кусты упрощаются на 40 % дальности, мелкие не рисуются",
                listOf(ue("foliage.LODDistanceScale", 0.4f), ue("foliage.MinimumScreenSize", 0.2f)),
                uk = "МІНІМУМ", hintUk = "трава й кущі спрощуються на 40 % дальності, дрібні не малюються"),
            Level("LOW", "НИЗКО", "60 % of the distance, small plants cut as on handhelds",
                "60 % дальности, мелкая растительность отсекается как на портативных консолях",
                listOf(ue("foliage.LODDistanceScale", 0.6f), ue("foliage.MinimumScreenSize", 0.1f)),
                uk = "НИЗЬКО", hintUk = "60 % дальності, дрібна рослинність відсікається як на портативних консолях"),
            Level("MEDIUM", "СРЕДНЕ", "80 % of the distance", "80 % дальности",
                listOf(ue("foliage.LODDistanceScale", 0.8f), ue("foliage.MinimumScreenSize", 0.02f)),
                uk = "СЕРЕДНЬО", hintUk = "80 % дальності"),
            Level("FULL", "ПОЛНАЯ", "full distance, every plant drawn", "полная дальность, рисуется всё",
                listOf(ue("foliage.LODDistanceScale", 1f), ue("foliage.MinimumScreenSize", 0.000005f)),
                uk = "ПОВНА", hintUk = "повна дальність, малюється все"),
            PAL_GAME,
        ), titleUk = "Листя", profile = PROFILE_PALWORLD),
    )

    // ---- population: a slider instead of an on / off group --------------------------------------------------

    /**
     * Crowd and traffic at [percent] of what the game spawns (LiveSettings.population). 0 switches pedestrians and
     * vehicles off outright; 100 gives everything back to the game. In between the two variables that look like
     * amounts are scaled: the share of parked cars (0.8 in the game) and SpawnLimit (1 in the game). What SpawnLimit
     * does in this build has not been established, so the in-between positions are an experiment.
     */
    fun applyPopulation(percent: Int): Boolean {
        if (!MachlatorJni.nativeGameVarsReady()) return false
        val p = percent.coerceIn(0, 100)
        fun toggle(name: String, off: Boolean) {
            if (off) MachlatorJni.nativeGameVarSet("Crowd", name, BOOL, 0, 0f)
            else MachlatorJni.nativeGameVarReset("Crowd", name)
        }
        toggle("EnablePedestrians", p == 0)
        toggle("EnableVehicles", p == 0)
        for (name in listOf("BaseParkedCarProbability", "SpawnLimit")) {
            if (p == 100) MachlatorJni.nativeGameVarReset("Crowd", name)
            else MachlatorJni.nativeGameVarSet("Crowd", name, FLOAT, 1, p / 100f)
        }
        return true
    }

    /**
     * Makes [level] of [group] current in the running game. Returns the number of variables the game did not have
     * (0 = everything applied); -1 while the game has not created its config system yet.
     */
    fun apply(group: Group, level: Int): Int {
        if (!MachlatorJni.nativeGameVarsReady()) return -1
        val lv = group.levels[level.coerceIn(0, group.ultra)]
        val wanted = lv.ops.associateBy { it.group + "/" + it.name }
        var missing = 0
        for (v in group.vars) {
            val op = wanted[v.group + "/" + v.name]
            if (op == null) MachlatorJni.nativeGameVarReset(v.group, v.name)
            else if (!MachlatorJni.nativeGameVarSet(op.group, op.name, op.type, op.mode, op.value)) missing++
        }
        return missing
    }

    /**
     * Applies the saved level of every group of the running game ([profileId]). False while the game is not ready
     * for it; true at once for a game without groups.
     */
    fun applyAll(live: LiveSettings, profileId: String): Boolean {
        val mine = groupsFor(profileId)
        if (mine.isEmpty()) return true
        if (!MachlatorJni.nativeGameVarsReady()) return false
        for (g in mine) {
            val level = live.gfxLevel(g)
            if (level != g.ultra) apply(g, level)
        }
        if (profileId == PROFILE_CP2077 && live.population != 100) applyPopulation(live.population)
        return true
    }
}
