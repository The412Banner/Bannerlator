package com.K1rAQu.Machlator

// The overlay's pages that tune the picture and the speed of the running game. Every change goes to the runtime at
// once (MachlatorJni.nativeSet*) and into LiveSettings; the line under a row's title says what the runtime does with
// the setting right now, and is refreshed twice a second while the panel is open (OverlayHost.ticks).

/**
 * What the player is told when the chosen FSR 3.1 frame generation cannot work (MachlatorJni.nativeGetFsrFgHint): the
 * game gives no motion vectors (its MetalFX upscaler is off; LSFG stands in when it can), or the vectors arrive and no
 * frame is made (a fault of ours: the log is needed). Null for code 0. The panel's status line and the game screen's
 * notice (GameActivity) say the same (user, 2026-12-09).
 */
internal object FsrFgHint {
    const val NONE = 0
    const val NO_VECTORS_LSFG = 1
    const val NO_VECTORS = 2
    const val NO_FRAMES = 3

    fun text(code: Int): String? = when (code) {
        NO_VECTORS_LSFG -> tr("FSR 3.1 frame generation needs the game's MetalFX upscaler: turn it on in the game's " +
            "graphics settings. LSFG makes the frames meanwhile.",
            "Генерации кадров FSR 3.1 нужен апскейлер MetalFX игры: включите его в настройках графики игры. " +
            "Пока кадры делает LSFG.",
            "Генерації кадрів FSR 3.1 потрібен апскейлер MetalFX гри: увімкніть його в налаштуваннях графіки гри. Поки " +
            "кадри робить LSFG.")
        NO_VECTORS -> tr("FSR 3.1 frame generation needs the game's MetalFX upscaler: turn it on in the game's " +
            "graphics settings. Until then no frames are added.",
            "Генерации кадров FSR 3.1 нужен апскейлер MetalFX игры: включите его в настройках графики игры. " +
            "Пока кадры не добавляются.",
            "Генерації кадрів FSR 3.1 потрібен апскейлер MetalFX гри: увімкніть його в налаштуваннях графіки гри. Поки " +
            "кадри не додаються.")
        NO_FRAMES -> tr("FSR 3.1 frame generation gets the game's motion vectors but makes no frames: this is a " +
            "Machlator fault, please send the log.",
            "Генерация кадров FSR 3.1 получает векторы движения игры, но кадры не строит: это ошибка Machlator, " +
            "пришлите, пожалуйста, лог.",
            "Генерація кадрів FSR 3.1 отримує вектори руху гри, але кадри не будує: це помилка Machlator, надішліть, будь " +
            "ласка, лог.")
        else -> null
    }
}

/** The picture: the upscaler, frame generation, the game's own frame generation, the frame limit, the screen's shape. */
internal object PicturePage {
    val builders: Map<String, OverlayBuilder> = mapOf(
        "upscaler" to ::upscaler, "frame_gen" to ::frameGen, "game_fg" to ::gameFg, "fps_limit" to ::fpsLimit,
        "screen_rate" to ::screenRate,
        "widescreen" to ::widescreen, "hdr" to ::hdr)

    /**
     * HDR output (user, 2026-12-12): off by default, switched here while the game runs. Off sends the swapchain back to
     * SDR at once; on gives HDR10 when the game asks for it, which a game may do only after it looks at the screen's
     * HDR again (its own HDR menu, or the next start).
     */
    @Suppress("UNUSED_PARAMETER")
    private fun hdr(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.switchRow(tr("HDR output", "Вывод HDR", "Виведення HDR"),
            tr("HDR10 on the screen when the game asks for it. If the picture turns grey or washed out, turn it off. " +
                "After turning it on, pick HDR in the game's settings again or restart the game.",
                "HDR10 на экране, когда игра его просит. Если картинка стала серой или блёклой — выключите. " +
                    "После включения заново выберите HDR в настройках игры или перезапустите её.",
                "HDR10 на екрані, коли гра його просить. Якщо картинка стала сірою або блідою — вимкніть. " +
                    "Після ввімкнення знову виберіть HDR у налаштуваннях гри або перезапустіть її."),
            live.hdrOutput) { on ->
            live.hdrOutput = on
            MachlatorJni.nativeSetHdrOutput(on && !h.facts.warmupRun)
            h.save()
        }
    }

    /** The upscaler select (user, 2026-12-10): MetalFX's implementation where the game runs it, else FSR 1 / SGSR 1. */
    private fun upscaler(h: OverlayHost, item: OverlayItem) {
        if (OverlayModel.spatialUpscalers(h.facts)) spatial(h) else metalFx(h, item)
    }

    /** The game's own MetalFX upscaler: which implementation runs it. */
    @Suppress("UNUSED_PARAMETER")
    private fun metalFx(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val st = IntArray(9)  // nativeGetMtlfxState: [0] active, [1] implementation, [2..5] sizes, [6..8] FSR 4
        // FSR 4 and its speed test are Debug-only (0.2.26).
        val debug = live.debugMode
        val choices = MtlfxUpscaler.choices(debug)
        fun chosen() = choices.indexOf(live.upscalerInUse()).coerceAtLeast(0)
        lateinit var row: OverlayRow
        fun fsr4Note(active: Boolean): String {
            if (!active || live.upscalerInUse() != MtlfxUpscaler.FSR4) return ""
            val us = st[7]
            val path = when (st[8] and 15) {
                1 -> "dot"
                2 -> "plain"
                else -> tr("calibrating", "калибровка", "калібрування")
            }
            return when (st[6]) {
                1 -> "\n" + tr("Network: $path", "Сеть: $path", "Мережа: $path") + (if (us > 0) ", $us " + tr("µs", "мкс", "мкс") else "") +
                    (if (st[8] and 16 != 0) tr(" (speed test)", " (тест скорости)", " (тест швидкості)") else "")
                2 -> "\n" + MachlatorJni.nativeGetFsr4Reason()
                else -> ""
            }
        }
        fun refresh() {
            MachlatorJni.nativeGetMtlfxState(st)
            val active = st[0] != 0
            val impl = st[1]
            val inUse = live.upscalerInUse()
            val implName = MtlfxUpscaler.label(impl)
            val wanted = MtlfxUpscaler.label(inUse)
            val sizes = "${st[2]}×${st[3]} → ${st[4]}×${st[5]}"
            val text = when {
                !active -> tr("Works when MetalFX is the upscaler chosen in the game's graphics menu; not in use now.",
                    "Работает, когда в графике игры выбран апскейлер MetalFX; сейчас не используется.",
                    "Працює, коли в графіці гри вибрано апскейлер MetalFX; зараз не використовується.")
                impl != inUse -> tr("Now: $implName ($wanted is not possible here, see the log), $sizes",
                    "Сейчас: $implName ($wanted здесь невозможен, см. лог), $sizes",
                    "Зараз: $implName ($wanted тут неможливий, див. лог), $sizes")
                else -> tr("Now: $implName, $sizes", "Сейчас: $implName, $sizes", "Зараз: $implName, $sizes")
            } + fsr4Note(active)
            row.sub(text, when {
                !active -> Ui.MUTED
                impl != inUse -> Ui.WARN
                else -> Ui.MUTED
            })
        }
        val select = h.selectRow(tr("Upscaler", "Апскейлер", "Апскейлер"), "", choices.map { MtlfxUpscaler.label(it) }, chosen(),
            enabled = { i -> choices[i] != MtlfxUpscaler.FSR4 || Components.fsr4Available(h.activity, live) },
            onDisabled = { h.toast(LiveSettings.FSR4_NEEDS_PACKAGE, long = true) }) { i ->
            live.mtlfxUpscaler = choices[i]
            MachlatorJni.nativeSetMtlfxUpscaler(choices[i])
            h.save()
            refresh()
        }
        row = select.row
        if (debug) {
            h.switchRow(tr("FSR 4 speed test", "Тест скорости FSR 4", "Тест швидкості FSR 4"),
                tr("The network runs with random weights; the picture stays FSR 3.1's.", "Сеть работает со случайными весами; картинка остаётся от FSR 3.1.",
                    "Мережа працює з випадковими вагами; картинка залишається від FSR 3.1."),
                live.fsr4Benchmark) { on ->
                live.fsr4Benchmark = on
                h.save()
                MachlatorJni.nativeSetFsr4(Components.fsr4Package(h.activity).takeIf { it.isFile }?.absolutePath ?: "", on)
                // FSR 4 may have become possible (or not): the options are drawn again.
                select.set(chosen())
            }
        }
        h.ticks += { refresh() }
    }

    /**
     * A game that does not run a MetalFX upscaler: the present-time AMD FSR 1 or Qualcomm SGSR 1, real spatial upscalers in the
     * runtime (metal_runtime_present.inl). The surface then gets the screen's own size and the frame (the render size)
     * is enlarged into it; with "off" the phone stretches it as before.
     */
    private fun spatial(h: OverlayHost) {
        val live = h.live
        val f = h.facts
        // The size the frame is enlarged to: the screen's pixels at the game's aspect (GameActivity.surfaceSize).
        val b = h.activity.windowManager.currentWindowMetrics.bounds
        val sw = maxOf(b.width(), b.height())
        val sh = minOf(b.width(), b.height())
        val gw = f.renderWidth.coerceAtLeast(1)
        val gh = f.renderHeight.coerceAtLeast(1)
        var ow = sw
        var oh = (sw.toLong() * gh / gw).toInt()
        if (oh > sh) {
            oh = sh
            ow = (sh.toLong() * gw / gh).toInt()
        }
        ow = ow and 1.inv()
        oh = oh and 1.inv()
        val enlarges = ow > gw && oh > gh
        lateinit var sharp: OverlayRow
        lateinit var row: OverlayRow
        // The game's files have a MetalFX upscaler, but it has never run: where the other choices are.
        val later = if (!f.mfxNamed) "" else "\n" + tr("FSR 3.1 and SGSR 2 come here once the game runs MetalFX: turn it on in " +
            "its graphics settings if it has it.",
            "FSR 3.1 и SGSR 2 появятся здесь, когда игра запустит MetalFX: включите его в её настройках графики, если он " +
                "там есть.",
            "FSR 3.1 і SGSR 2 з'являться тут, коли гра запустить MetalFX: увімкніть його в її налаштуваннях графіки, якщо " +
                "він там є.")
        // What the frames on the screen really went through, as the runtime tells it.
        val state = IntArray(7)
        fun now(): String {
            MachlatorJni.nativeGetPictureState(state)
            return OverlayModel.pictureLine(state)?.let { "\n" + it } ?: ""
        }
        fun paint() {
            val on = live.spatialUpscaler != LiveSettings.SPATIAL_OFF
            sharp.shown = on && enlarges
            row.sub(when {
                f.warmupRun -> tr("Not in the shader warm-up run.", "Не в прогреве шейдеров.", "Не в прогріві шейдерів.")
                !enlarges -> tr("The render size (${gw}×$gh) already fills the screen: nothing to enlarge.",
                    "Размер рендера (${gw}×$gh) уже не меньше экрана: увеличивать нечего.",
                    "Розмір рендера (${gw}×$gh) уже не менший за екран: збільшувати нічого.")
                !on -> tr("${gw}×$gh is stretched by the phone. FSR 1 and SGSR 1 enlarge it to ${ow}×$oh themselves: " +
                    "sharper edges, a little GPU time.",
                    "${gw}×$gh растягивает телефон. FSR 1 и SGSR 1 увеличивают его до ${ow}×$oh сами: края чётче, " +
                    "немного времени GPU.",
                    "${gw}×$gh розтягує телефон. FSR 1 і SGSR 1 збільшують його до ${ow}×$oh самі: краї чіткіші, трохи " +
                    "часу GPU.")
                live.spatialUpscaler == LiveSettings.SPATIAL_FSR1 ->
                    tr("${gw}×$gh → ${ow}×$oh: EASU edge-aware scaling, then RCAS sharpening.",
                        "${gw}×$gh → ${ow}×$oh: масштабирование EASU по краям, затем резкость RCAS.",
                        "${gw}×$gh → ${ow}×$oh: масштабування EASU по краях, потім різкість RCAS.")
                else -> tr("${gw}×$gh → ${ow}×$oh in one pass, made for phone GPUs.",
                    "${gw}×$gh → ${ow}×$oh за один проход, сделан для GPU телефонов.",
                    "${gw}×$gh → ${ow}×$oh за один прохід, зроблений для GPU телефонів.")
            } + now() + later)
        }
        row = h.selectRow(tr("Upscaler", "Апскейлер", "Апскейлер"), "", LiveSettings.SPATIAL_LABELS, live.spatialUpscaler,
            enabled = { i -> i == LiveSettings.SPATIAL_OFF || (enlarges && !f.warmupRun) },
            onDisabled = { h.toast(tr("Nothing to enlarge in this run", "В этом запуске увеличивать нечего", "У цьому запуску збільшувати нічого")) }) { i ->
            live.spatialUpscaler = i
            h.save()
            h.onUpscaler()
            paint()
        }.row
        sharp = h.sliderRow(tr("Sharpness", "Резкость", "Різкість"), "", 0, 100, live.spatialSharpness, 5, { "$it %" },
            onChange = { v ->
                live.spatialSharpness = v
                h.onUpscaler()
            },
            onDone = { h.save() }).first
        paint()
        h.ticks += { paint() }
    }

    /**
     * Frame generation (user, 2026-12-10): one select, off / LSFG / FSR 3.1. FSR 3.1 only for a game that runs a MetalFX
     * upscaler (it needs its motion vectors) and without a multiplier (it makes one frame per game frame); LSFG greyed
     * out without a Lossless.dll, its multiplier and settings shown only while it is chosen.
     */
    private fun frameGen(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val f = h.facts
        val choices = OverlayModel.frameGenChoices(f)
        val labels = choices.map {
            when (it) {
                FrameGenChoice.OFF -> tr("Off", "Выкл", "Вимк")
                FrameGenChoice.LSFG -> "LSFG"
                FrameGenChoice.FSR -> "FSR 3.1"
            }
        }
        if (f.warmupRun) {
            h.row(tr("Frame generation", "Генерация кадров", "Генерація кадрів"), tr("Unavailable in this run: the shader warm-up shows no game.",
                "Недоступна в этом запуске: прогрев шейдеров игру не показывает.",
                "Недоступна в цьому запуску: прогрів шейдерів гру не показує."), tag = h.tagOf(item))
            return
        }
        fun choice() = OverlayModel.frameGenChoice(live.frameGen, live.fgEngine == LiveSettings.FG_ENGINE_FSR, f)
        val lsfgRows = ArrayList<OverlayRow>()
        val fsrRows = ArrayList<OverlayRow>()
        fun paint() {
            val c = choice()
            lsfgRows.forEach { it.shown = c == FrameGenChoice.LSFG }
            fsrRows.forEach { it.shown = c == FrameGenChoice.FSR }
        }
        fun apply() {
            val engine = if (choice() == FrameGenChoice.FSR) LiveSettings.FG_ENGINE_FSR else LiveSettings.FG_ENGINE_LSFG
            MachlatorJni.nativeSetFrameGenEngine(engine)
            MachlatorJni.nativeSetFrameGen(live.frameGen, live.fgFlow, live.fgPerformance)
            MachlatorJni.nativeSetFsrUiFix(live.fsrUiHudless, live.fsrUiShader)
            h.save()
            paint()
        }
        val main = h.selectRow(tr("Frame generation", "Генерация кадров", "Генерація кадрів"), "", labels, choices.indexOf(choice()).coerceAtLeast(0),
            enabled = { i -> OverlayModel.frameGenEnabled(choices[i], f) },
            onDisabled = {
                h.toast(tr("LSFG needs a Lossless.dll chosen in the launcher (Components) before the game starts",
                    "Для LSFG нужен Lossless.dll, выбранный в лаунчере («Компоненты») до запуска игры",
                    "Для LSFG потрібен Lossless.dll, вибраний у лаунчері («Компоненти») до запуску гри"), long = true)
            }) { i ->
            when (choices[i]) {
                FrameGenChoice.OFF -> live.frameGen = 0
                FrameGenChoice.LSFG -> {
                    live.fgEngine = LiveSettings.FG_ENGINE_LSFG
                    live.frameGen = live.lsfgMultiplier
                }
                FrameGenChoice.FSR -> {
                    live.fgEngine = LiveSettings.FG_ENGINE_FSR
                    live.frameGen = 2  // one generated frame per game frame
                }
            }
            apply()
        }.row
        lsfgRows += h.selectRow(tr("LSFG multiplier", "Множитель LSFG", "Множник LSFG"), "", LiveSettings.LSFG_MULTIPLIERS.map { "×$it" },
            LiveSettings.LSFG_MULTIPLIERS.indexOf(live.lsfgMultiplier).coerceAtLeast(0)) { i ->
            live.lsfgMultiplier = LiveSettings.LSFG_MULTIPLIERS[i]
            if (choice() == FrameGenChoice.LSFG) live.frameGen = live.lsfgMultiplier
            apply()
        }.row
        lsfgRows += h.selectRow(tr("LSFG mode", "Режим LSFG", "Режим LSFG"), "", listOf(tr("Performance", "Скорость", "Швидкість"), tr("Quality", "Качество", "Якість")),
            if (live.fgPerformance) 0 else 1) { i ->
            live.fgPerformance = i == 0
            apply()
        }.row
        lsfgRows += h.selectRow(tr("Motion field resolution", "Разрешение поля движения", "Роздільність поля руху"),
            tr("Lower is faster; higher follows fine motion better.", "Ниже — быстрее, выше — точнее мелкое движение.",
                "Нижче — швидше, вище — точніший дрібний рух."),
            LiveSettings.FG_FLOW_VALUES.map { "$it %" }, LiveSettings.FG_FLOW_VALUES.indexOf(live.fgFlow).coerceAtLeast(0)) { i ->
            live.fgFlow = LiveSettings.FG_FLOW_VALUES[i]
            apply()
        }.row
        fsrRows += h.switchRow(tr("Auto-HUDLess", "Auto-HUDLess", "Auto-HUDLess"),
            tr("Captures the scene before the first interface pass: a steadier HUD.",
                "Снимок сцены до первого прохода интерфейса: HUD дрожит меньше.",
                "Знімок сцени до першого проходу інтерфейсу: HUD тремтить менше."), live.fsrUiHudless) { on ->
            live.fsrUiHudless = on
            apply()
        }.first
        fsrRows += h.switchRow(tr("Shader interface guard", "Шейдерная защита интерфейса", "Шейдерний захист інтерфейсу"),
            tr("Pins static HUD pixels over a moving background.", "Фиксирует статичные пиксели HUD поверх движущегося фона.",
                "Фіксує статичні пікселі HUD поверх рухомого тла."),
            live.fsrUiShader) { on ->
            live.fsrUiShader = on
            apply()
        }.first
        paint()
        h.ticks += {
            val c = choice()
            val st = when {
                c == FrameGenChoice.OFF -> tr("Frames between the game's own: smoother motion, one game frame more latency.",
                    "Кадры между кадрами игры: плавнее, но отклик позже на один кадр.",
                    "Кадри між кадрами гри: плавніше, але відгук пізніше на один кадр.")
                c == FrameGenChoice.FSR -> FsrFgHint.text(MachlatorJni.nativeGetFsrFgHint())?.let { "! $it" }
                    ?: MachlatorJni.nativeGetFrameGenStatus()
                else -> MachlatorJni.nativeGetFrameGenStatus()
            }
            main.sub(st.removePrefix("! "), if (st.startsWith("!")) Ui.DANGER else Ui.MUTED)
        }
    }

    /** The game's own frame generation (its "Frame Generation: MetalFX" setting): what makes the generated frame. */
    @Suppress("UNUSED_PARAMETER")
    private fun gameFg(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        lateinit var row: OverlayRow
        fun refresh() {
            val st = MachlatorJni.nativeGetGameFgStatus()
            // ". <engine>: <why>" = the chosen engine made no frame (game_fg_status_text, metal_runtime_mtlfx.inl).
            row.sub(st.ifEmpty { tr("Turned on in the game: Graphics → Frame Generation → MetalFX. Not active now.",
                "Включается в игре: Графика → Генерация кадров → MetalFX. Сейчас не работает.",
                "Вмикається в грі: Графіка → Генерація кадрів → MetalFX. Зараз не працює.") },
                if (st.contains(". LSFG:") || st.contains(". FSR 3.1:")) Ui.WARN else Ui.MUTED)
        }
        row = h.selectRow(tr("Game frame generation", "Генерация кадров игры", "Генерація кадрів гри"), "", LiveSettings.GAME_FG_LABELS,
            LiveSettings.gameFgIndex(live.gameFgEngine),
            enabled = { i -> LiveSettings.GAME_FG_CHOICES[i] != LiveSettings.GAME_FG_LSFG || h.facts.frameGenLaunched },
            onDisabled = {
                h.toast(tr("LSFG needs a Lossless.dll chosen in the launcher before the game starts",
                    "Для LSFG нужен Lossless.dll, выбранный в лаунчере до запуска игры",
                    "Для LSFG потрібен Lossless.dll, вибраний у лаунчері до запуску гри"), long = true)
            }) { i ->
            live.gameFgEngine = LiveSettings.GAME_FG_CHOICES[i]
            MachlatorJni.nativeSetGameFg(live.gameFgEngine)
            h.save()
            refresh()
        }.row
        h.ticks += { refresh() }
    }

    /** The frame limit: one slider, off or 10 to 120 in steps of 5 (user, 2026-12-10; the first page's copy is gone). */
    @Suppress("UNUSED_PARAMETER")
    private fun fpsLimit(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.sliderRow(tr("Frame limit", "Лимит кадров", "Ліміт кадрів"),
            tr("An even pace: less heat and stutter. With frame generation, a little below what the game holds steadily.",
                "Ровный темп: меньше нагрев и рывки. С генерацией кадров ставьте чуть ниже того, что игра держит стабильно.",
                "Рівний темп: менше нагріву й ривків. З генерацією кадрів ставте трохи нижче того, що гра тримає стабільно."),
            LiveSettings.FPS_SLIDER_OFF, LiveSettings.FPS_LIMIT_MAX, LiveSettings.fpsToSlider(live.fpsLimit), LiveSettings.FPS_STEP,
            { LiveSettings.fpsSliderText(it) },
            onChange = { pos ->
                live.fpsLimit = LiveSettings.fpsFromSlider(pos)
                MachlatorJni.nativeSetFpsLimit(live.fpsLimit)
            },
            onDone = { h.save() })
    }

    /** The screen rate the game is told, next to the limit (user, 2026-12-13: not found in the launcher alone). */
    private fun screenRate(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.selectRow(tr("Screen rate for the game", "Частота экрана для игры", "Частота екрана для гри"),
            tr("What the game takes for its screen's refresh rate. 60 Hz: less heat. With frame generation it is always 60 Hz.",
                "Какую частоту экрана видит игра. 60 Гц: меньше нагрев. С генерацией кадров всегда 60 Гц.",
                "Яку частоту екрана бачить гра. 60 Гц: менше нагріву. З генерацією кадрів завжди 60 Гц."),
            LiveSettings.SCREEN_RATE_LABELS, live.screenRate, tag = h.tagOf(item)) { i ->
            live.screenRate = i
            h.save()
        }
    }

    private fun widescreen(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.selectRow(tr("Aspect ratio", "Соотношение сторон", "Співвідношення сторін"),
            tr("The height stays, the width follows. Screen: the phone's or tablet's own shape, no black bars.",
                "Высота остаётся, ширина следует соотношению. «Экран»: пропорции телефона или планшета, без чёрных полос.",
                "Висота залишається, ширина йде за співвідношенням. «Екран»: пропорції телефона чи планшета, без чорних смуг."),
            LiveSettings.ASPECT_LABELS, live.aspectMode, tag = h.tagOf(item)) { i ->
            h.onAspect(i)
            live.aspectMode = i
            h.save()
            // The spatial upscaler's sizes follow the new shape.
            if (OverlayModel.spatialUpscalers(h.facts)) h.rebuild()
        }
    }
}

/** Speed and heat: the GPU's clock, Android's hints, latency, the thermal guard, the cores. */
internal object PerformancePage {
    val builders: Map<String, OverlayBuilder> = mapOf(
        "gpu_turbo" to ::gpuTurbo, "adpf" to ::adpf, "latency" to ::latency, "thermal" to ::thermal, "cpu_cores" to ::cpuCores)

    @Suppress("UNUSED_PARAMETER")
    private fun gpuTurbo(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        lateinit var sel: OverlaySelect
        sel = h.selectRow("GPU Turbo", tr("Max clock: the highest clock heat allows. Awake: the GPU never powers down. Both heat more.",
            "«Макс. частота»: самая высокая частота, какую позволяет нагрев. «Не спать»: GPU не выключается. Оба греют сильнее.",
            "«Макс. частота»: найвища частота, яку дозволяє нагрів. «Не спати»: GPU не вимикається. Обидва гріють сильніше."),
            LiveSettings.TURBO_LABELS, live.gpuTurbo) { i ->
            if (MachlatorJni.nativeSetGpuTurbo(i)) {
                live.gpuTurbo = i
                h.save()
            } else {
                h.toast(tr("The kernel refused the GPU Turbo request (see the log)", "Ядро отклонило запрос GPU Turbo (см. лог)",
                    "Ядро відхилило запит GPU Turbo (див. лог)"))
                // What is in effect after a refusal (gpu_turbo.cpp): a refused "awake" leaves the previous mode, a
                // refused "max clock" leaves the GPU without a request.
                if (i == LiveSettings.TURBO_MAX_CLOCK) {
                    live.gpuTurbo = LiveSettings.TURBO_OFF
                    h.save()
                }
                sel.set(live.gpuTurbo)
            }
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun adpf(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.selectRow(tr("Android performance hints", "Подсказки Android (ADPF)", "Підказки Android (ADPF)"),
            tr("Android lowers CPU clocks while the CPU keeps up with the GPU. Eco also asks it to save power.",
                "Android снижает частоты CPU, пока он успевает за GPU. «Эконом» ещё и просит беречь энергию.",
                "Android знижує частоти CPU, поки він встигає за GPU. «Економ» ще й просить берегти енергію."),
            LiveSettings.ADPF_LABELS, live.adpf) { i ->
            live.adpf = i
            MachlatorJni.nativeSetAdpf(i)
            h.save()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun latency(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.switchRow(tr("Low latency", "Низкая задержка", "Низька затримка"),
            tr("A faster response without frame generation; costs about 6 fps when the GPU is the limit.",
                "Отклик быстрее без генерации кадров; стоит около 6 fps, когда упор в GPU.",
                "Відгук швидший без генерації кадрів; коштує близько 6 fps, коли все впирається в GPU."),
            live.lowLatency) { on ->
            live.lowLatency = on
            MachlatorJni.nativeSetLowLatency(on)
            h.save()
        }
        h.switchRow(tr("Unlock the refresh-rate cap", "Снять лок частоты экрана", "Зняти лок частоти екрана"),
            tr("Frames go to the screen without waiting for its refresh (no vsync, no tearing).",
                "Кадры уходят на экран, не дожидаясь его обновления (без vsync, без разрывов).",
                "Кадри йдуть на екран, не чекаючи його оновлення (без vsync, без розривів)."),
            live.unlockRefresh) { on ->
            live.unlockRefresh = on
            MachlatorJni.nativeSetPresentUnlocked(on)
            h.save()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun thermal(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.switchRow(tr("Thermal guard", "Тепловая защита", "Тепловий захист"),
            tr("When the phone is about to overheat, the game is held to 30 fps until it cools down a little.",
                "Когда телефон близок к перегреву, игра держится на 30 fps, пока он немного не остынет.",
                "Коли телефон близький до перегріву, гра тримається на 30 fps, доки він трохи не охолоне."),
            live.thermalGuard) { on ->
            live.thermalGuard = on
            // The warm-up run never has the guard (GameActivity starts it the same way).
            MachlatorJni.nativeSetThermalGuard(on && !h.facts.warmupRun)
            h.save()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun cpuCores(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        lateinit var row: OverlayRow
        fun say(refused: Int) {
            if (refused > 0) row.sub(tr("${live.cpuSummary()}: the system refused some requests ($refused threads, see the log)",
                "${live.cpuSummary()}: система отклонила часть запросов ($refused потоков, см. лог)",
                "${live.cpuSummary()}: система відхилила частину запитів ($refused потоків, див. лог)"), Ui.WARN)
            else row.sub(tr("Available to the game: ${live.cpuSummary()}. Applies at once; the game sizes its thread pools to it at the next start.",
                "Игре доступны: ${live.cpuSummary()}. Действует сразу; число рабочих потоков игра подстроит при следующем запуске.",
                "Грі доступні: ${live.cpuSummary()}. Діє одразу; кількість робочих потоків гра підлаштує під час " +
                "наступного запуску."))
        }
        lateinit var repaint: () -> Unit
        fun apply() {
            val refused = MachlatorJni.nativeSetCpuAffinity(live.effectiveCpuMask())
            h.save()
            say(refused)
        }
        val all = h.ui.ghost(tr("All", "Все", "Усі"), Ui.ACCENT) {
            live.cpuMask = 0L
            apply()
            repaint()
        }
        row = h.row(tr("CPU cores for the game", "Ядра CPU для игры", "Ядра CPU для гри"), "", all)
        say(0)
        val (grid, rp) = h.ui.chips(LiveSettings.coreLabels(), 4, isOn = { live.coreEnabled(it) }) { i ->
            if (live.toggleCore(i)) apply()
            else h.toast(tr("At least one core must stay on", "Должно остаться хотя бы одно ядро", "Має залишитися хоча б одне ядро"))
        }
        repaint = rp
        h.block(grid)
    }
}

/**
 * The game engine's own switches, grouped into presets (GameGraphics): they change on the fly and are remembered.
 * Shown only for the game they were measured in (OverlayModel).
 */
internal object GameGraphicsPage {
    val builders: Map<String, OverlayBuilder> = mapOf("own_gamepad" to ::ownGamepad, "gfx_groups" to ::groups, "population" to ::population)

    /**
     * Path of Exile's own controller support (user, 2026-12-14: in its profile, off by default, switched while the game
     * runs). A version of the game that keeps it elsewhere does not allow it: the switch goes back and says so.
     */
    @Suppress("UNUSED_PARAMETER")
    private fun ownGamepad(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        lateinit var row: OverlayRow
        lateinit var switch: android.widget.Switch
        fun refused() = row.sub(LiveSettings.OWN_GAMEPAD_REFUSED, Ui.WARN)
        val made = h.switchRow(LiveSettings.OWN_GAMEPAD_TITLE, LiveSettings.OWN_GAMEPAD_TEXT, live.ownGamepad) { on ->
            val done = MachlatorJni.nativeSetGameGamepad(on)
            live.ownGamepad = on && done
            h.save()
            h.onPadChanged()
            if (on && !done) {
                switch.isChecked = false
                refused()
            } else if (on) {
                row.sub(LiveSettings.OWN_GAMEPAD_TEXT)
                h.toast(tr("Press any button on the gamepad in the game", "Нажмите в игре любую кнопку геймпада",
                    "Натисніть у грі будь-яку кнопку геймпада"))
            }
        }
        row = made.first
        switch = made.second
        // Saved as on, and this copy of the game did not allow it at its start (an update of the game).
        if (live.ownGamepad && !MachlatorJni.nativeGameReadsControllers()) refused()
    }

    @Suppress("UNUSED_PARAMETER")
    private fun groups(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        for (g in GameGraphics.groupsFor(h.facts.profileId)) {
            lateinit var row: OverlayRow
            row = h.selectRow(g.title, g.levels[live.gfxLevel(g)].hint,
                // The presets are stored by their names in capitals ("OFF", "ULTRA"); on screen they read like every other label.
                g.levels.map { OverlayModel.sentenceCase(it.label) }, live.gfxLevel(g)) { i ->
                live.setGfxLevel(g, i)
                h.save()
                val level = live.gfxLevel(g)
                val missing = GameGraphics.apply(g, level)
                val lv = g.levels[level]
                when {
                    missing < 0 -> row.sub(tr("${lv.hint}. Applies once the game has loaded.", "${lv.hint}. Применится, когда игра загрузится.",
                        "${lv.hint}. Застосується, коли гра завантажиться."))
                    missing > 0 -> row.sub(tr("${lv.hint}. The game did not let $missing variable(s) change (see the log).",
                        "${lv.hint}. $missing перем. игра не дала изменить (см. лог).",
                        "${lv.hint}. $missing змін. гра не дала змінити (див. лог)."), Ui.DANGER)
                    else -> row.sub(lv.hint)
                }
            }.row
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun population(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.sliderRow(tr("Crowds and traffic", "Толпа и транспорт", "Натовп і транспорт"),
            tr("Affects people and cars that spawn anew. 100 %: as the game set it.",
                "Действует на тех, кто появляется заново. 100 % — как задала игра.",
                "Діє на тих, хто з'являється заново. 100 % — як задала гра."),
            0, 100, live.population, 5, { if (it == 0) tr("off", "выкл", "вимк") else "$it %" },
            onChange = { v -> live.population = v },
            onDone = {
                h.save()
                GameGraphics.applyPopulation(live.population)
            })
    }
}
