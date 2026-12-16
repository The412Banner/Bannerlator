package com.K1rAQu.Machlator

import android.view.View
import android.widget.LinearLayout
import android.widget.TextView

/** Puts the rows of one OverlayItem into OverlayHost.units (OverlayRows). */
typealias OverlayBuilder = (OverlayHost, OverlayItem) -> Unit

/**
 * The pages of the in-game overlay. What a page holds and in what order is OverlayModel.items; here every block's id
 * finds the function that makes its rows. A block the model names and no page draws is written to the log by its id: it
 * would otherwise be a setting that silently went missing.
 *
 * A page is one block (user, 2026-12-10): one card holding every row of the section, no titles of its own (the rail
 * says which section is open); on a sheet wide enough (a tablet) the rows stand in two columns inside it.
 */
object OverlayPages {
    private val builders: Map<String, OverlayBuilder> =
        GamePage.builders + PicturePage.builders + PerformancePage.builders + ControlsPage.builders +
            GameGraphicsPage.builders + DebugPage.builders

    /** Fills [into] with the block of [section] from the settings as they are now; [widthPx]: the page's width. */
    fun build(h: OverlayHost, section: OverlaySection, into: LinearLayout, widthPx: Int) {
        into.removeAllViews()
        h.ticks.clear()
        // Every item's rows make one group; the groups stand on the page itself (user, 2026-12-10: no box around them),
        // a thin line between one group and the next.
        val groups = ArrayList<View>()
        for (item in OverlayModel.items(section, h.facts)) {
            val b = builders[item.id]
            if (b == null) {
                MachlatorJni.nativeLogLine("Overlay: no view for the block '${item.id}' of section $section")
                continue
            }
            h.units.clear()
            b(h, item)
            if (h.units.isEmpty()) continue
            groups += LinearLayout(h.activity).apply {
                orientation = LinearLayout.VERTICAL
                for (u in h.units) addView(u, fullWidth())
            }
        }
        h.units.clear()
        val block = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
        val density = h.activity.resources.displayMetrics.density
        val inner = widthPx
        val units = groups
        if (widthPx / density >= OverlayModel.TWO_COLUMNS_DP && units.size >= 2) {
            // Two columns, the order kept: the first rows to the left, the rest to the right, split where the heights
            // come closest to even.
            val gap = h.dp(20)
            val colW = (inner - gap) / 2
            val heights = units.map {
                it.measure(View.MeasureSpec.makeMeasureSpec(colW, View.MeasureSpec.EXACTLY),
                    View.MeasureSpec.makeMeasureSpec(0, View.MeasureSpec.UNSPECIFIED))
                if (it.visibility == View.GONE) 0 else it.measuredHeight
            }
            val total = heights.sum()
            var acc = 0
            var split = units.size - 1
            for (i in units.indices) {
                if (acc + heights[i] / 2 >= total / 2) { split = i.coerceAtLeast(1); break }
                acc += heights[i]
            }
            val left = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
            val right = LinearLayout(h.activity).apply { orientation = LinearLayout.VERTICAL }
            units.forEachIndexed { i, u -> addGroup(h, if (i < split) left else right, u) }
            block.addView(LinearLayout(h.activity).apply {
                orientation = LinearLayout.HORIZONTAL
                addView(left, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
                // A thin upright line between the columns too.
                addView(View(h.activity).apply { setBackgroundColor(Ui.LINE) },
                    LinearLayout.LayoutParams(h.dp(1), LinearLayout.LayoutParams.MATCH_PARENT).apply { leftMargin = gap / 2; rightMargin = gap / 2 })
                addView(right, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f))
            })
        } else {
            for (u in units) addGroup(h, block, u)
        }
        into.addView(block, LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT))
    }

    /** A group into a column: after the first one, a hairline with room above and below it. */
    private fun addGroup(h: OverlayHost, column: LinearLayout, group: View) {
        if (column.childCount > 0) {
            column.addView(View(h.activity).apply { setBackgroundColor(Ui.LINE) },
                LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, h.dp(1)).apply { topMargin = h.dp(8); bottomMargin = h.dp(8) })
        }
        column.addView(group, fullWidth())
    }

    private fun fullWidth() = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT)

    /** Every block id some page draws (the launcher-side self-check and the log line above use the same map). */
    val drawn: Set<String> get() = builders.keys
}

/** The "after a restart" mark of an item, "" when it applies at once. */
internal fun OverlayHost.tagOf(item: OverlayItem): String = OverlayModel.applyLabel(item.apply(facts))

/** The first page: the HUD over the game and how this panel behaves. */
internal object GamePage {
    val builders: Map<String, OverlayBuilder> = mapOf("hud_mode" to ::hudMode, "hud_place" to ::hudPlace, "panel" to ::panel)

    @Suppress("UNUSED_PARAMETER")
    private fun hudMode(h: OverlayHost, item: OverlayItem) {
        // One button that steps through the modes (user, 2026-12-10). The pipeline rows are switched on in Debug.
        h.cycleRow("HUD", tr("Compact: frames per second and the frame time. Detailed: also CPU, GPU and memory load and " +
            "temperatures.", "Компактный: кадры в секунду и время кадра. Подробный: ещё нагрузка CPU, GPU, памяти и " +
            "температуры.",
                "Компактний: кадри за секунду і час кадру. Докладний: ще навантаження CPU, GPU, пам'яті й температури."), LiveSettings.HUD_LABELS, h.live.hudMode.coerceIn(0, 2)) { i ->
            h.live.hudMode = i
            h.save()
            h.onHudChanged()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun hudPlace(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.selectRow(tr("HUD position", "Положение HUD", "Розташування HUD"), "", GameHud.POSITION_LABELS, live.hudPos.coerceIn(0, 5)) { i ->
            live.hudPos = i
            h.save()
            h.onHudChanged()
        }
        h.selectRow(tr("HUD text size", "Размер текста HUD", "Розмір тексту HUD"), "", LiveSettings.HUD_SCALE_LABELS,
            LiveSettings.HUD_SCALES.indexOf(live.hudScale).coerceAtLeast(0)) { i ->
            live.hudScale = LiveSettings.HUD_SCALES[i]
            h.save()
            h.onHudChanged()
        }
        h.sliderRow(tr("HUD opacity", "Непрозрачность HUD", "Непрозорість HUD"), "", 20, 100, live.hudOpacity, 5, { "$it %" },
            onChange = { v ->
                live.hudOpacity = v
                h.onHudChanged()
            },
            onDone = { h.save() })
    }

    @Suppress("UNUSED_PARAMETER")
    private fun panel(h: OverlayHost, item: OverlayItem) {
        val prefs = h.live.overlay
        h.switchRow(tr("Pause while this panel is open", "Пауза, пока открыта панель", "Пауза, поки відкрито панель"),
            tr("The game is told its window lost the focus; most games pause, some only mute the sound.",
                "Игре сообщается, что окно потеряло фокус: большинство игр встаёт на паузу, некоторые только глушат звук.",
                "Грі повідомляється, що вікно втратило фокус: більшість ігор стає на паузу, деякі лише глушать звук."),
            prefs.pauseOnOpen) { on ->
            prefs.pauseOnOpen = on
            h.save()
            h.onPanelPrefs()
        }
        h.selectRow(tr("Panel side", "Сторона панели", "Сторона панелі"), "", listOf(tr("Left", "Слева", "Ліворуч"), tr("Right", "Справа", "Праворуч")),
            if (prefs.leftSide) 0 else 1) { i ->
            prefs.leftSide = i == 0
            h.save()
            h.onPanelPrefs()
        }
    }
}

/** The on-screen controls: which layout, how it shows, how the camera and the gyroscope answer. */
internal object ControlsPage {
    val builders: Map<String, OverlayBuilder> = mapOf(
        "layout" to ::layout, "controls_show" to ::show, "pad_mode" to ::padMode, "look" to ::look, "haptics" to ::haptics,
        "gyro" to ::gyro)

    @Suppress("UNUSED_PARAMETER")
    private fun layout(h: OverlayHost, item: OverlayItem) {
        // The same block the launcher's game screen has; here it also opens the editor over the game.
        h.block(ControlProfilesBlock(h.activity, h.ui, h.controls, onChanged = { h.onPadChanged() }, onEdit = { h.onEditLayout() }).root)
    }

    @Suppress("UNUSED_PARAMETER")
    private fun show(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.switchRow(tr("On-screen controls", "Экранное управление", "Екранне керування"),
            tr("Off: only the service buttons stay on screen.", "Выкл: на экране остаются только служебные кнопки.",
                "Вимк: на екрані залишаються лише службові кнопки."),
            live.padEnabled) { on ->
            live.padEnabled = on
            h.save()
            h.onPadChanged()
        }
        h.selectRow(tr("Hide when not touched", "Скрывать без касаний", "Ховати без дотиків"),
            tr("Hidden controls keep working: the first touch presses and brings them back.",
                "Скрытые элементы работают: первое касание и нажимает, и возвращает их.",
                "Сховані елементи працюють: перший дотик і натискає, і повертає їх."),
            LiveSettings.AUTO_HIDE_LABELS, LiveSettings.AUTO_HIDE_SECONDS.indexOf(live.padAutoHideSec).coerceAtLeast(0)) { i ->
            live.padAutoHideSec = LiveSettings.AUTO_HIDE_SECONDS[i]
            h.save()
            h.onPadChanged()
        }
        h.sliderRow(tr("Opacity", "Непрозрачность", "Непрозорість"), "", 20, 100, live.padOpacity, 5, { "$it %" },
            onChange = { v ->
                live.padOpacity = v
                h.onPadChanged()
            },
            onDone = { h.save() })
        h.sliderRow(tr("Size of every control", "Размер всех элементов", "Розмір усіх елементів"),
            tr("Each control's own size is in the layout editor.", "Размер каждого элемента отдельно задаётся в редакторе раскладки.",
                "Розмір кожного елемента окремо задається в редакторі розкладки."),
            LiveSettings.PAD_SCALE_MIN, LiveSettings.PAD_SCALE_MAX, live.padScale, 5, { "$it %" },
            onChange = { v ->
                live.padScale = v
                h.onPadChanged()
            },
            onDone = { h.save() })
    }

    private fun padModeText(mode: PadMode, reads: Boolean): String = when {
        mode == PadMode.MOUSE -> tr("The gamepad moves the cursor and the camera and presses keys.",
            "Геймпад двигает курсор и камеру и нажимает клавиши.", "Геймпад рухає курсор і камеру та натискає клавіші.")
        reads -> tr("The game reads gamepads and gets yours as it is, the one on the screen too.",
            "Игра понимает геймпад и получает его как есть, экранный тоже.", "Гра розуміє геймпад і отримує його як є, екранний теж.")
        mode == PadMode.AUTO -> tr("The game does not read gamepads: yours works as a mouse and keys, the one on the screen too.",
            "Игра не понимает геймпад, поэтому он работает как мышь и клавиши, экранный тоже.",
            "Гра не розуміє геймпад, тому він працює як миша й клавіші, екранний теж.")
        else -> tr("The game does not read gamepads: it will not answer.", "Игра не понимает геймпад и отвечать на него не будет.",
            "Гра не розуміє геймпад і відповідати на нього не буде.")
    }

    private fun padSchemeText(scheme: PadScheme): String = when (scheme) {
        PadScheme.WASD -> tr("Left stick: W A S D. Right stick: the camera or the cursor.",
            "Левый стик: W A S D. Правый: камера или курсор.", "Лівий стік: W A S D. Правий: камера або курсор.")
        PadScheme.WALK -> tr("The figure walks where the left stick points: for games that are played with the mouse. Right stick: the cursor.",
            "Персонаж идёт туда, куда наклонён левый стик: для игр, где ходят мышью. Правый стик: курсор.",
            "Персонаж іде туди, куди нахилено лівий стік: для ігор, де ходять мишею. Правий стік: курсор.")
        PadScheme.MAP -> tr("Left stick: the arrow keys, they scroll the map. Right stick: the cursor.",
            "Левый стик: стрелки, они двигают карту. Правый: курсор.", "Лівий стік: стрілки, вони рухають карту. Правий: курсор.")
    }

    /** What a controller is in the game, and what its stick and buttons send as a mouse and keys (PadMouseLogic). */
    private fun padMode(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val reads = MachlatorJni.nativeGameReadsControllers()
        val extras = ArrayList<View>()
        lateinit var mode: OverlayRow
        lateinit var buttons: () -> Unit
        fun paint() {
            mode.sub(padModeText(live.padMode, reads), if (live.padMode == PadMode.GAMEPAD && !reads) Ui.WARN else Ui.MUTED)
            val mouse = PadRouter.asMouse(live.padMode, reads)
            extras.forEach { it.visibility = if (mouse) View.VISIBLE else View.GONE }
        }
        mode = h.selectRow(tr("Gamepad in the game", "Геймпад в игре", "Геймпад у грі"), "",
            listOf(tr("By itself", "Само", "Само"), tr("Gamepad", "Геймпад", "Геймпад"), tr("Mouse and keys", "Мышь и клавиши", "Миша й клавіші")),
            live.padMode.ordinal) { i ->
            live.padMode = PadMode.values()[i]
            h.save()
            h.onPadChanged()
            paint()
        }.row
        lateinit var scheme: OverlayRow
        scheme = h.selectRow(tr("Left stick", "Левый стик", "Лівий стік"), padSchemeText(live.padMap.scheme),
            listOf("W A S D", tr("Walks to it", "Идти за стиком", "Іти за стіком"), tr("Arrow keys", "Стрелки", "Стрілки")),
            live.padMap.scheme.ordinal) { i ->
            live.padMap.scheme = PadScheme.values()[i]
            h.save()
            h.onPadChanged()
            scheme.sub(padSchemeText(live.padMap.scheme))
            buttons()
        }.row
        extras += scheme.view
        extras += h.sliderRow(tr("Speed of the right stick", "Скорость правого стика", "Швидкість правого стіка"), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.padMouseSpeed, 10, { "$it %" },
            onChange = { v ->
                live.padMouseSpeed = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first.view
        val box = h.foldRow(item.id, tr("Gamepad buttons", "Кнопки геймпада", "Кнопки геймпада"))
        extras += h.units.last()
        buttons = padButtons(h, box)
        paint()
    }

    /** Every button of the controller with what it sends; a tap on one opens the choice under the list. Returns "draw again". */
    private fun padButtons(h: OverlayHost, into: LinearLayout): () -> Unit {
        val map = h.live.padMap
        val ui = h.ui
        val all = PadButtons.ALL
        var chosen = -1
        var type: ControlAction.Type? = null  // null: the button does nothing
        lateinit var draw: () -> Unit
        fun later() { into.post { draw() } }
        fun set(action: ControlAction?) {
            map.set(chosen, action)
            h.save()
            h.onPadChanged()
            later()
        }
        draw = {
            into.removeAllViews()
            into.addView(ui.chips(all.map { (b, name) -> name + "  " + (map.action(b)?.name ?: "—") }, 3, isOn = { all[it].first == chosen }) { i ->
                chosen = if (chosen == all[i].first) -1 else all[i].first
                type = map.action(chosen)?.type
                later()
            }.first)
            if (chosen >= 0) {
                val now = map.action(chosen)
                into.addView(ui.label(tr("What ${PadButtons.name(chosen)} sends", "Что отправляет ${PadButtons.name(chosen)}",
                    "Що надсилає ${PadButtons.name(chosen)}"), top = 12))
                val types = listOf(ControlAction.Type.KEY, ControlAction.Type.MOUSE, ControlAction.Type.WHEEL_UP, ControlAction.Type.WHEEL_DOWN, null)
                into.addView(ui.segmented(listOf(tr("Key", "Клавиша", "Клавіша"), tr("Mouse", "Мышь", "Миша"), tr("Wheel ↑", "Колесо ↑", "Колесо ↑"),
                    tr("Wheel ↓", "Колесо ↓", "Колесо ↓"), tr("Nothing", "Ничего", "Нічого")), types.indexOf(type)) { i ->
                    type = types[i]
                    when (val t = type) {
                        null -> set(null)
                        ControlAction.Type.WHEEL_UP, ControlAction.Type.WHEEL_DOWN -> set(ControlAction(t))
                        else -> later()
                    }
                }.first)
                when (type) {
                    ControlAction.Type.KEY -> into.addView(ui.chips(MacKeys.ALL.map { it.second }, 6,
                        isOn = { now?.type == ControlAction.Type.KEY && MacKeys.ALL[it].first == now.code }) { i -> set(ControlAction.key(MacKeys.ALL[i].first)) }.first,
                        ui.full(into, 10))
                    ControlAction.Type.MOUSE -> into.addView(ui.chips(listOf(0, 1, 2).map { ControlTemplates.mouseButtonName(it) }, 3,
                        isOn = { now?.type == ControlAction.Type.MOUSE && it == now.code }) { i -> set(ControlAction.mouse(i)) }.first, ui.full(into, 10))
                    else -> {}
                }
            }
            if (map.isChanged) into.addView(ui.ghost(tr("As they were", "Вернуть как было", "Повернути як було"), Ui.MUTED) {
                map.reset()
                chosen = -1
                h.save()
                h.onPadChanged()
                later()
            }, ui.full(into, 10))
        }
        draw()
        return draw
    }

    @Suppress("UNUSED_PARAMETER")
    private fun look(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        h.sliderRow(tr("Look sensitivity", "Чувствительность обзора", "Чутливість огляду"),
            tr("The camera swipe, the camera area, a fire button that aims, a mouse stick.",
                "Свайп обзора, зона камеры, кнопка огня с прицелом, стик мыши.",
                "Свайп огляду, зона камери, кнопка вогню з прицілом, стік миші."),
            LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.lookSens, 10, { "$it %" },
            onChange = { v ->
                live.lookSens = v
                h.onPadChanged()
            },
            onDone = { h.save() })
        val extras = ArrayList<OverlayRow>()
        fun paint() = extras.forEach { it.shown = live.pointerMouse }
        h.selectRow(tr("Cursor in menus and on the map", "Курсор в меню и на карте", "Курсор у меню й на мапі"),
            tr("Keyboard-and-mouse layouts. Touch: the cursor is under the finger. Mouse: the finger steers a pointer from any " +
                "place. A tap clicks, a tap and a touch right after it drag, a tap with a second finger is the right " +
                "button, two fingers turn the wheel; LMB and RMB on screen work too.",
                "Для раскладок «клавиатура и мышь». Тач: курсор под пальцем. Мышь: палец ведёт стрелку из любого места экрана. " +
                "Касание — клик, касание и сразу второе с движением — перетаскивание, касание вторым пальцем — правая " +
                "кнопка, два пальца — колесо; экранные ЛКМ и ПКМ тоже работают.",
                "Для розкладок «клавіатура і миша». Тач: курсор під пальцем. Миша: палець веде стрілку з будь-якого місця " +
                "екрана. Дотик — клік, дотик і одразу другий із рухом — перетягування, дотик другим пальцем — права " +
                "кнопка, два пальці — колесо; екранні ЛКМ і ПКМ теж працюють."),
            LiveSettings.POINTER_LABELS, if (live.pointerMouse) 1 else 0) { i ->
            live.pointerMouse = i == 1
            h.save()
            h.onPadChanged()
            paint()
        }
        extras += h.sliderRow(tr("Pointer speed", "Скорость стрелки", "Швидкість стрілки"), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.pointerSpeed, 10, { "$it %" },
            onChange = { v ->
                live.pointerSpeed = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first
        paint()
        if (KeyboardMouse.mousePresent()) {
            h.sliderRow(tr("Speed of the connected mouse", "Скорость подключённой мыши", "Швидкість під'єднаної миші"),
                tr("The camera and the cursor. Ctrl + Alt + M on the keyboard opens and closes these settings.",
                    "Камера и курсор. Ctrl + Alt + M на клавиатуре открывает и закрывает эти настройки.",
                    "Камера й курсор. Ctrl + Alt + M на клавіатурі відкриває й закриває ці налаштування."),
                LiveSettings.LOOK_SENS_MIN, LiveSettings.LOOK_SENS_MAX, live.mouseSpeed, 10, { "$it %" },
                onChange = { v ->
                    live.mouseSpeed = v
                    h.onPadChanged()
                },
                onDone = { h.save() })
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun haptics(h: OverlayHost, item: OverlayItem) {
        h.selectRow(tr("Vibration on a press", "Вибрация при нажатии", "Вібрація під час натискання"), "", LiveSettings.HAPTIC_LABELS,
            h.live.padHaptics.coerceIn(0, 2)) { i ->
            h.live.padHaptics = i
            h.save()
            h.onPadChanged()
        }
    }

    @Suppress("UNUSED_PARAMETER")
    private fun gyro(h: OverlayHost, item: OverlayItem) {
        val live = h.live
        val extras = ArrayList<OverlayRow>()
        fun paint() = extras.forEach { it.shown = live.gyroMode != 0 }
        h.selectRow(tr("Gyroscope aiming", "Прицеливание гироскопом", "Прицілювання гіроскопом"),
            tr("\"Marked buttons\": only while a button marked \"Gyroscope while it is on\" is held, the aim button for instance.",
                "«С кнопками»: только пока зажата кнопка с отметкой «Гироскоп, пока включена», например прицел.",
                "«З кнопками»: лише поки затиснуто кнопку з позначкою «Гіроскоп, поки увімкнена», наприклад приціл."),
            LiveSettings.GYRO_LABELS, live.gyroMode.coerceIn(0, 2)) { i ->
            live.gyroMode = i
            h.save()
            h.onPadChanged()
            paint()
        }
        extras += h.sliderRow(tr("Gyroscope speed", "Скорость гироскопа", "Швидкість гіроскопа"), "", LiveSettings.LOOK_SENS_MIN,
            LiveSettings.LOOK_SENS_MAX, live.gyroSens, 10, { "$it %" },
            onChange = { v ->
                live.gyroSens = v
                h.onPadChanged()
            },
            onDone = { h.save() }).first
        extras += h.switchRow(tr("Invert up / down", "Инверсия по вертикали", "Інверсія по вертикалі"), "", live.gyroInvertY) { on ->
            live.gyroInvertY = on
            h.save()
            h.onPadChanged()
        }.first
        extras += h.switchRow(tr("Invert left / right", "Инверсия по горизонтали", "Інверсія по горизонталі"), "", live.gyroInvertX) { on ->
            live.gyroInvertX = on
            h.save()
            h.onPadChanged()
        }.first
        paint()
    }
}

/** Service things, away from the settings a player needs. */
internal object DebugPage {
    val builders: Map<String, OverlayBuilder> = mapOf("hud_pipelines" to ::hudPipelines, "wait_for_shaders" to ::waitForShaders,
        "frame_probe" to ::frameProbe, "log_tail" to ::logTail, "run_info" to ::runInfo)

    private const val LOG_LINES = 14

    /** The pipeline rows of the detailed HUD (user, 2026-12-10: off unless asked for here). */
    @Suppress("UNUSED_PARAMETER")
    private fun hudPipelines(h: OverlayHost, item: OverlayItem) {
        h.switchRow(tr("Pipelines in the HUD", "Пайплайны в HUD", "Пайплайни в HUD"),
            tr("The detailed HUD also shows the pipeline compiler: built, waiting, compiling.",
                "Подробный HUD показывает ещё и сборку пайплайнов: собрано, в очереди, компилируется.",
                "Докладний HUD показує ще й збирання пайплайнів: зібрано, у черзі, компілюється."),
            h.live.hudPipelines) { on ->
            h.live.hudPipelines = on
            h.save()
            h.onHudChanged()
        }
    }

    /** Render pipelines as before 0.3.81 (LiveSettings.waitForShaders), to compare. */
    @Suppress("UNUSED_PARAMETER")
    private fun waitForShaders(h: OverlayHost, item: OverlayItem) {
        h.switchRow(tr("Wait for shader compiles", "Ждать сборки шейдеров", "Чекати збирання шейдерів"),
            tr("The frame stands still until what it draws is compiled. Off: it is compiled in the background and appears a moment later.",
                "Кадр стоит, пока не соберётся то, что он рисует. Выкл — собирается в фоне и появляется чуть позже.",
                "Кадр стоїть, доки не збереться те, що він малює. Вимк — збирається у фоні й з'являється трохи пізніше."),
            h.live.waitForShaders) { on ->
            h.live.waitForShaders = on
            MachlatorJni.nativeSetPipelinesNoWait(!on)
            h.save()
        }
    }

    /** What every render pass of one frame wrote (PROBE lines in the log), for a black or broken picture. */
    @Suppress("UNUSED_PARAMETER")
    private fun frameProbe(h: OverlayHost, item: OverlayItem) {
        val b = h.ui.ghost(tr("Probe", "Снять", "Зняти"), Ui.ACCENT) {
            val ok = h.onFrameProbe("panel")
            h.toast(if (ok) tr("The next frame is probed: PROBE / PROBETEX lines in the log", "Следующий кадр будет снят: строки PROBE / PROBETEX в логе",
                "Наступний кадр буде знято: рядки PROBE / PROBETEX у лозі")
            else tr("No probe: one is still pending, or the log folder is unknown", "Снимка не будет: предыдущий ещё не снят или папка логов неизвестна",
                "Знімка не буде: попередній ще не знято або папка логів невідома"))
            h.close()
        }
        h.row(tr("Frame probe", "Снимок кадра", "Знімок кадру"),
            tr("Writes what every pass of the next frame drew and read to the log (PROBE / PROBETEX lines), for a black or " +
                "broken picture. The panel closes; the picture stutters for a few seconds.",
                "Записывает в лог, что нарисовал и прочитал каждый проход следующего кадра (строки PROBE / PROBETEX): для " +
                "чёрной или сломанной картинки. Панель закроется, картинка на несколько секунд подтормозит.",
                "Записує в лог, що намалював і прочитав кожен прохід наступного кадру (рядки PROBE / PROBETEX): для чорної " +
                "чи зламаної картинки. Панель закриється, картинка на кілька секунд пригальмує."), b)
    }

    /** The last lines of the runtime log, refreshed while the block is open. */
    private fun logTail(h: OverlayHost, item: OverlayItem) {
        val c = h.foldRow(item.id, tr("Log: last lines", "Лог: последние строки", "Лог: останні рядки"))
        // A log is read line by line and compared by column: the one place of the overlay where the monospaced face belongs.
        val text = TextView(h.activity).apply {
            setTextColor(Ui.MUTED)
            textSize = 10.5f
            typeface = Ui.MONO
            setTextIsSelectable(false)
            background = RoundDrawable(Ui.BG_DEEP, Ui.LINE, h.dp(1).toFloat(), h.dp(10).toFloat())
            setPadding(h.dp(10), h.dp(8), h.dp(10), h.dp(8))
        }
        c.addView(text)
        if (h.facts.logPath.isNotEmpty()) {
            c.addView(h.ui.body(tr("File: ${h.facts.logPath}", "Файл: ${h.facts.logPath}", "Файл: ${h.facts.logPath}"), Ui.DIM, 12f))
        }
        h.ticks += {
            if (c.visibility == View.VISIBLE) text.text = MachlatorJni.nativeGetRecentLog(LOG_LINES).ifEmpty { tr("(nothing yet)", "(пока пусто)",
                "(поки порожньо)") }
        }
    }

    /** What this run was started with: the facts a report about a problem needs (the only place they are shown). */
    private fun runInfo(h: OverlayHost, item: OverlayItem) {
        val f = h.facts
        val c = h.foldRow(item.id, tr("This run", "Этот запуск", "Цей запуск"))
        fun row(key: String, value: String) = c.addView(h.ui.stat(key, value, Ui.TEXT))
        row("Machlator", f.version.ifEmpty { "?" })
        if (f.gameName.isNotEmpty()) row(tr("Game", "Игра", "Гра"), f.gameName)
        row(tr("Game profile", "Профиль игры", "Профіль гри"), f.profileId.ifEmpty { tr("none", "нет", "немає") })
        row(tr("Render size", "Размер рендера", "Розмір рендера"), OverlayModel.resolutionText(f.renderWidth, f.renderHeight))
        row(tr("Vulkan driver", "Драйвер Vulkan", "Драйвер Vulkan"), f.driver.ifEmpty { tr("system", "системный", "системний") })
        if (f.gameRamMb > 0) row(tr("Memory told to the game", "Память, сообщаемая игре", "Пам'ять, яку повідомлено грі"), tr("${f.gameRamMb / 1024} GB", "${f.gameRamMb / 1024} ГБ",
            "${f.gameRamMb / 1024} ГБ"))
        val mfx = listOfNotNull(
            when {
                f.mfxUpscaler -> tr("upscaler", "апскейлер", "апскейлер")
                f.mfxNamed -> tr("upscaler (in the files, never run)", "апскейлер (есть в файлах, не запускался)",
                    "апскейлер (є у файлах, не запускався)")
                else -> null
            },
            if (f.mfxFrameGen) tr("frame generation", "генерация кадров", "генерація кадрів") else null)
        row(tr("MetalFX in the game", "MetalFX в игре", "MetalFX у грі"), when {
            mfx.isNotEmpty() -> mfx.joinToString(", ")
            !f.mfxKnown -> tr("not searched yet", "ещё не проверено", "ще не перевірено")
            else -> tr("none", "нет", "немає")
        })
        row("LSFG", if (f.frameGenLaunched) tr("Lossless.dll handed over", "Lossless.dll передан", "Lossless.dll передано") else tr("no Lossless.dll", "нет Lossless.dll",
            "немає Lossless.dll"))
        if (f.warmupRun) row(tr("Kind of run", "Вид запуска", "Вид запуску"), tr("shader warm-up", "прогрев шейдеров", "прогрів шейдерів"))
    }
}
