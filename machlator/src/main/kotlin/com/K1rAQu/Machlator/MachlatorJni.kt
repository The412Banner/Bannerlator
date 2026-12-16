package com.K1rAQu.Machlator

import android.content.Context
import android.view.Surface

object MachlatorJni {
    init {
        System.loadLibrary("machlator")
    }

    // --- The game's controller rumble (runtime/frameworks/core_haptics.cpp -> Rumble.kt) ---

    /** Called by the runtime's haptics mixer thread: each handle's motor 0..255 for durationMs, both 0 = stop. */
    @JvmStatic
    fun vibrate(left: Int, right: Int, durationMs: Int) = Rumble.play(left, right, durationMs)

    // Whether anything can vibrate (Rumble): the runtime's CoreHaptics sink is set only then.
    @JvmStatic
    external fun nativeSetVibrator(present: Boolean)

    // --- Links the game asks the system to open (-[NSWorkspace openURL:]) ---

    @Volatile private var urlContext: Context? = null

    /**
     * Before nativeRunGame: an http / https link the game opens goes to the phone's browser (the sign-in page of the
     * game's online service, its store or support page). The game moves to the background meanwhile, like any app.
     */
    fun attachUrlOpener(context: Context) {
        urlContext = context.applicationContext
        nativeSetUrlOpener(true)
    }

    /** Called by the runtime on a game thread. True: the system took the link. */
    @JvmStatic
    fun openUrl(url: String): Boolean {
        val ctx = urlContext ?: return false
        val uri = runCatching { android.net.Uri.parse(url) }.getOrNull() ?: return false
        if (uri.scheme != "https" && uri.scheme != "http") return false
        // On the main thread (0.2.34 started it on the game's thread and the start failed; the reason was not logged).
        val ok = java.util.concurrent.atomic.AtomicBoolean(false)
        val done = java.util.concurrent.CountDownLatch(1)
        android.os.Handler(android.os.Looper.getMainLooper()).post {
            try {
                ctx.startActivity(
                    android.content.Intent(android.content.Intent.ACTION_VIEW, uri)
                        .addCategory(android.content.Intent.CATEGORY_BROWSABLE)
                        .addFlags(android.content.Intent.FLAG_ACTIVITY_NEW_TASK)
                )
                ok.set(true)
            } catch (e: RuntimeException) {
                android.util.Log.w("MLR_FW", "openUrl: the browser was not started: $e")  // no browser, or refused
            } finally {
                done.countDown()
            }
        }
        done.await(3, java.util.concurrent.TimeUnit.SECONDS)
        return ok.get()
    }

    @JvmStatic
    external fun nativeSetUrlOpener(present: Boolean)

    // --- A window of AppKit controls the game shows before its picture (UiForms) ---

    /** Called by the runtime on the game's main thread: the form as JSON, "" when none is on screen. */
    @JvmStatic
    fun uiForm(json: String) = UiForms.uiForm(json)

    @JvmStatic
    external fun nativeSetUiFormSink(present: Boolean)

    /** What the player did in the form: see UiForms for the kinds. */
    @JvmStatic
    external fun nativeUiFormEvent(id: Int, kind: Int, text: String, number: Double)

    /** HostNet, while it reads an answer: how far the body has come ([handle]: the runtime's counter for the request). */
    @JvmStatic
    external fun nativeHttpProgress(handle: Long, received: Long, expected: Long)

    // --- Another app the game starts as it quits (posix_spawn / `open`: runtime spawn_prepare) ---

    @Volatile private var relaunchContext: Context? = null

    /** Before nativeRunGame: when the game ends after asking for another app, the launcher starts that app ([Relaunch]). */
    fun attachRelauncher(context: Context) {
        relaunchContext = context.applicationContext
        nativeSetRelaunchSink(true)
    }

    /** Called by the runtime on the thread that ends the game process, right before it ends. */
    @JvmStatic
    fun relaunch(requestFile: String) {
        val ctx = relaunchContext ?: return
        Relaunch.handOver(ctx, java.io.File(requestFile))
    }

    @JvmStatic
    external fun nativeSetRelaunchSink(present: Boolean)

    // Before nativeRunGame: the game's NSURLConnection requests and SecTrust checks go to HostNet (Android's network
    // and the phone's trusted authorities). false = the game has no network (every request fails "not connected").
    @JvmStatic
    external fun nativeSetHostNet(on: Boolean)

    @JvmStatic
    external fun nativeRunGame(
        surface: Surface?,
        width: Int,
        height: Int,
        gameRoot: String,
        dataDir: String,
        logPath: String,
        alarmSeconds: Int,
        debugLog: Boolean,
        shaderDebug: Boolean,
        // Only build the recorded PSO library into the pipeline cache; the game is not started.
        psoWarmupOnly: Boolean,
        // Custom Vulkan driver: directory + HAL file name; empty lib = system driver.
        vkDriverDir: String,
        vkDriverLib: String,
        // Mesa Turnip TU_DEBUG value (comma-separated flags), empty = unset.
        tuDebug: String,
        // GPU Turbo mode: LiveSettings.TURBO_OFF / TURBO_MAX_CLOCK / TURBO_KEEP_AWAKE.
        gpuTurbo: Int,
        // Normal launch: what is compiled before the game starts, LiveSettings.START_*.
        startupBuild: Int,
        // GPU profiling, driver shader statistics and ir3 dumps in the log.
        perfDiagnostics: Boolean,

        // Turnip TU_AUTOTUNE_ALGO (sysmem vs GMEM per render pass), empty = driver default.
        tuAutotuneAlgo: String,
        // Mesa ir3 IR3_SHADER_DEBUG flags (e.g. "nopreamble"), empty = unset; non-empty uses its own pipeline cache.
        ir3ShaderDebug: String,
        // Frame generation: the player's own Lossless.dll for LSFG (copied into the app's data by the launcher), empty
        // = frame generation unavailable in this run. frameGen: 0 = off, 2 = x2, 3 = x3 (changeable in the game).
        lsfgDll: String,
        frameGen: Int,
        fgFlowPercent: Int,
        fgPerformance: Boolean,
        // Refresh rate of the display the game is shown on (frame generation paces its frames to it).
        displayHz: Float,
        // Debug tab switches (debug mode only; 0 = none): the EXP_* bits and the reported CPU count in
        // EXP_CPU_COUNT_SHIFT.
        abFlags: Int,
        // Forensic GPU breadcrumbs for DEVICE_LOST hunting, every run (Debug tab switch; slower).
        gpuBreadcrumbs: Boolean,
        // Game profile of the runtime (runtime/game/game_profile.hpp): its id or the game's CFBundleIdentifier;
        // empty = no profile, the game runs on the core alone.
        profileId: String,
        // The game's .app folder and its executable (Contents/MacOS/<CFBundleExecutable>), as the library found them.
        appBundleDir: String,
        exePath: String,
        // CFBundleIdentifier of the game (GameEntry.bundleId; the entry's key may carry a tag after it).
        bundleId: String,
    ): Int

    /** The profile of Cyberpunk 2077 (runtime/profiles/cp2077): the launcher's game file check belongs to it. */
    const val PROFILE_CP2077 = "cp2077"

    // --- Games run from a PC over the local network (runtime/vfs, tools/machlator_host.py; NetHosts.kt) ---
    // A paired PC is passed as address, port, client id and key (hex). Results that may fail are "ok\t..." or
    // "err\t<reason>" text; the reason starts with a code word ("unreachable:", "auth_failed:" ...; NetHosts.reason).
    // Every call but nativeSetNetGame / nativeGetNetStats / nativeNetSyncProgress / nativeNetPairCancel blocks: off the
    // UI thread.

    /** Before nativeRunGame: the game of this process lives on that PC. cacheLimitMb: 0 = automatic, else 1024..65536 (capped to the free space). */
    @JvmStatic
    external fun nativeSetNetGame(addr: String, port: Int, clientId: String, keyHex: String, rootName: String,
                                  remoteBase: String, gameDir: String, cacheLimitMb: Long): Boolean

    /** Full HUD: [bytes fetched, blocks hit, blocks missed, blocks prefetched, cache used, cache limit, errors]. */
    @JvmStatic
    external fun nativeGetNetStats(out: LongArray): Boolean

    /** "id\tname\taddr\tport\tversion" lines of the PCs that answered; [direct]: an address to ask as well ("" = none). */
    @JvmStatic
    external fun nativeNetDiscover(timeoutMs: Int, direct: String): String

    /** "ok\t<handle>\t<code>\t<host id>\t<host name>" or "err\t<reason>". */
    @JvmStatic
    external fun nativeNetPairBegin(addr: String, port: Int, phoneName: String): String

    /** Waits for the code to be confirmed on the PC: "ok\t<client id>\t<key hex>" or "err\t<reason>". */
    @JvmStatic
    external fun nativeNetPairFinish(handle: Int, timeoutMs: Int): String

    @JvmStatic
    external fun nativeNetPairCancel(handle: Int)

    /** "" when the PC answers, else the reason. */
    @JvmStatic
    external fun nativeNetCheck(addr: String, port: Int, clientId: String, keyHex: String): String

    /** "ok\n" + "root\t<name>" / "app\t<root>\t<path of the .app in it>" lines, or "err\t<reason>". */
    @JvmStatic
    external fun nativeNetBrowse(addr: String, port: Int, clientId: String, keyHex: String): String

    /** A small file of the PC (at most maxBytes), null when it cannot be read. */
    @JvmStatic
    external fun nativeNetReadFile(addr: String, port: Int, clientId: String, keyHex: String, rootName: String,
                                   rel: String, maxBytes: Int): ByteArray?

    /** Mirrors the game folder into <gameDir>/netcache/tree and fetches what the library reads: "" or the reason. */
    @JvmStatic
    external fun nativeNetSyncGame(addr: String, port: Int, clientId: String, keyHex: String, rootName: String,
                                   remoteBase: String, gameDir: String, appRel: String): String

    /** [bytes done, bytes total] of the running nativeNetSyncGame. */
    @JvmStatic
    external fun nativeNetSyncProgress(out: LongArray)

    /** The runtime's profile id for a bundle id (CFBundleIdentifier); "" when no profile is built in. */
    @JvmStatic
    external fun nativeProfileForBundle(bundleId: String): String

    /**
     * Bits of nativeRunGame's abFlags (the Debug tab); must match RunnerConfig::kExp* (runtime/game/game_runner.hpp).
     * The old-code-path A/B switches and the one-off experiments were retired on 2026-12-08 (their bits are free
     * but not reused); DEBUG_FLAGS_KNOWN masks a saved value to what the Debug tab still offers.
     */
    const val EXP_OLD_THREAD_PLACEMENT = 0x1000  // threads on cores and clocks as before 0.3.72
    const val EXP_OLD_WAKES = 0x2000  // a semaphore signal wakes every sleeper itself, as before 0.3.72
    const val EXP_NO_UBO_CBUFFERS = 0x4000  // Qualcomm driver: constant buffers by address, no push-descriptor UBOs
    const val EXP_FREE_DISPLAY_LINK = 0x8000  // CVDisplayLink ticks from its own timer, not on the screen's refreshes
    const val EXP_UNCACHED_BUFFERS = 0x1000000  // Shared / Managed MTLBuffers in write-combined memory
    const val EXP_RELAXED_MATH = 0x2000000  // 16-bit float maths in every pixel shader where the runtime allows it
    const val EXP_CPU_PROFILE = 0x8000000  // which functions the CPU time goes to ("CPU profile" log lines)
    const val EXP_APPLE_DRAW_ORDER = 0x100000  // Unity: no sorting near to far, as on an Apple GPU (as before 0.3.75)
    const val EXP_RAM_8GB = 0x200000  // behave like an 8 GB phone (GPU memory balloon + 8 GB budgets)
    const val EXP_SYNC_FULL_BLIT = 0x400000  // full barrier after every blit / copy and at render pass begin
    const val EXP_ZERO_NEW_TEXTURES = 0x800000  // every new color texture cleared to zero
    const val EXP_BARRIERS_ALL = 0x4000000  // full barriers at render pass start / end, every dispatch and blit
    const val EXP_GAME_MOLTENVK = 0x10000000  // a game with MoltenVK in it draws through it and Metal, not straight
    const val EXP_ROBUST_BUFFER = 0x20000000  // Vulkan robustBufferAccess on
    const val EXP_DRAW_BOUNDS = 0x40000000  // CPU checks draws' vertex / index / indirect reads ("DRAW BOUNDS")
    const val EXP_RT_GPU_FAMILY = 0x80000000.toInt()  // supportsFamily Apple8 / Apple9 = yes while ray query is on
    const val EXP_CPU_COUNT_SHIFT = 16 // 4 bits: CPU count told to the game, 0 = the system's
    const val EXP_CPU_COUNT_MASK = 0xF shl EXP_CPU_COUNT_SHIFT
    const val DEBUG_FLAGS_KNOWN = EXP_RAM_8GB or EXP_SYNC_FULL_BLIT or EXP_ZERO_NEW_TEXTURES or EXP_BARRIERS_ALL or
        EXP_ROBUST_BUFFER or EXP_DRAW_BOUNDS or EXP_RT_GPU_FAMILY or EXP_CPU_COUNT_MASK or EXP_NO_UBO_CBUFFERS or
        EXP_FREE_DISPLAY_LINK or EXP_OLD_THREAD_PLACEMENT or EXP_OLD_WAKES or EXP_UNCACHED_BUFFERS or
        EXP_RELAXED_MATH or EXP_CPU_PROFILE or EXP_APPLE_DRAW_ORDER or EXP_GAME_MOLTENVK

    @JvmStatic
    external fun nativeGetPerfStats(outStats: LongArray)

    /**
     * Full-HUD "Pipelines" row. out (12): [0] graphics compiles running, [1] compute compiles running, [2] urgent queue,
     * [3] background queue, [4] done from the driver's cache, [5] compiled from scratch, [6] AIR->SPIR-V translations,
     * [7] waits of game threads, [8] their time in ns, [9] draws left out, [10] last compile time in 0.1 ms, [11] game
     * threads that stand still for a pipeline now; all other counts since start. Returns the last pipeline compiled from scratch ("gfx name" / "cs name", empty before one).
     */
    @JvmStatic
    external fun nativeGetPipelineStats(out: LongArray): String

    @JvmStatic
    external fun nativeGetRecentLog(maxLines: Int): String

    /** Debug "Frame probe": the next frame is probed into the log (false = a probe is already pending). */
    @JvmStatic
    external fun nativeRequestFrameProbe(label: String, logDir: String): Boolean

    // On-screen controller state -> virtual GCController. buttons: VirtualGamepadButton bits;
    // sticks -1..1 with +y up; triggers 0..1.
    @JvmStatic
    external fun nativeSetGamepadState(buttons: Int, lx: Float, ly: Float, rx: Float, ry: Float, lt: Float, rt: Float)

    /** The player has a controller (a real one, or the layout on the screen is a gamepad): some games look once, at their start. */
    @JvmStatic
    external fun nativeSetControllerPresent(present: Boolean)

    /** The game reads controllers, as far as it has shown; a game that does not gets a mouse and keys from them (PadRouter). */
    @JvmStatic
    external fun nativeGameReadsControllers(): Boolean

    /**
     * Profile setting "The game's own controller support" (Path of Exile): its Mac program contains it and does not offer
     * it. Before nativeRunGame and while the game runs; false: this copy of the game does not allow it.
     */
    @JvmStatic
    external fun nativeSetGameGamepad(on: Boolean): Boolean

    // Touch scheme -> the game's mouse and keyboard (AppKit events, docs/touch_controls.md).
    // Relative move in game view points, +dy = down (turns the camera while the game has locked the cursor).
    @JvmStatic
    external fun nativeMouseMove(dx: Float, dy: Float)

    // Cursor to a point of the game picture: 0..1, origin top-left.
    @JvmStatic
    external fun nativeMouseMoveTo(nx: Float, ny: Float)

    /**
     * The mouse mode's pointer at a point of the game picture (0..1, origin top-left) and how far the mouse itself went
     * ([dnx], [dny]: parts of the picture, + = right / down): at an edge the pointer stays and the mouse goes on.
     */
    @JvmStatic
    external fun nativeMousePointer(nx: Float, ny: Float, dnx: Float, dny: Float)

    /** Where the game itself put the free cursor since the last call (float bits: x high, y low), -1 = it did not. */
    @JvmStatic
    external fun nativeTakeCursorWarp(): Long

    // button: 0 left, 1 right, 2 middle, 3 and 4 the side buttons of a connected mouse.
    @JvmStatic
    external fun nativeMouseButton(button: Int, down: Boolean)

    // Wheel steps, +dy = scroll up.
    @JvmStatic
    external fun nativeMouseScroll(dx: Float, dy: Float)

    // macOS virtual key code (MacKeys); Shift / Control / Option are sent as modifier changes.
    @JvmStatic
    external fun nativeKey(macKeyCode: Int, down: Boolean)
    /**
     * A key of a connected keyboard (KeyboardMouse): [character] is what it types in the phone's layout for that keyboard
     * (a code point, 0 = the US layout's), [repeat] a "down" that comes because the key is held.
     */
    @JvmStatic
    external fun nativeHardwareKey(macKeyCode: Int, down: Boolean, character: Int, repeat: Boolean)
    /** Text from the Android keyboard (any script); the game gets one key press per character carrying it. */
    external fun nativeText(text: String)

    // 0 = unknown yet, 1 = cursor free (menus), 2 = cursor locked by the game (gameplay).
    @JvmStatic
    external fun nativeGetCursorMode(): Int

    /** The game hid the system pointer (it draws its own cursor, or wants none). */
    @JvmStatic
    external fun nativeIsCursorHidden(): Boolean

    /** The game's swapchain is HDR10 at the moment (the game turned HDR on and the platform accepted it). */
    @JvmStatic
    external fun nativeIsHdrOutput(): Boolean

    // Activity resumed / paused -> game window becomes / resigns key (the game mutes audio in background).
    @JvmStatic
    external fun nativeSetAppFocused(focused: Boolean)

    // Activity.onTrimMemory(level): the runtime gives back GPU memory it holds without using (returns at once).
    @JvmStatic
    external fun nativeTrimMemory(level: Int)

    // SurfaceView lifecycle while the game runs (app sent to background and back).
    @JvmStatic
    external fun nativeSurfaceLost()

    @JvmStatic
    external fun nativeSurfaceAvailable(surface: Surface)

    // The surface kept its window but got buffers of another size (widescreen switched in the game).
    @JvmStatic
    external fun nativeSurfaceResized(width: Int, height: Int)

    // --- In-game settings panel: changed while the game runs ---


    // What runs the game's MetalFX temporal upscaler: an id of MtlfxUpscaler. Before or while the game runs; the switch
    // restarts the upscaler's history.
    @JvmStatic
    external fun nativeSetMtlfxUpscaler(impl: Int)

    // The present-time spatial upscaler of a game without a MetalFX upscaler (LiveSettings.SPATIAL_*) and its sharpness
    // in percent. It runs while the game's frame is smaller than the surface (GameActivity gives the surface the
    // screen's own size while one is chosen). Before or while the game runs.
    @JvmStatic
    external fun nativeSetPresentUpscaler(mode: Int, sharpnessPct: Int)

    // What the last present really did. out (7): [0] what enlarged the frame (LiveSettings.SPATIAL_*), [1], [2] the game's
    // frame w, h (0 before the first one), [3], [4] its size in the surface, [5], [6] the size the game draws its 3D scene at
    // (0 when it cannot be told).
    @JvmStatic
    external fun nativeGetPictureState(out: IntArray)

    // FSR 4's network: path of the installed package ("" = none) and the benchmark mode (random weights, the picture
    // stays FSR 3.1's). Before or while the game runs.
    @JvmStatic
    external fun nativeSetFsr4(packagePath: String, benchmark: Boolean)

    // Why FSR 4 last fell back to FSR 3.1 ("" while it runs or was not asked for).
    @JvmStatic
    external fun nativeGetFsr4Reason(): String

    // out (6 or 9 ints): [0] 1 = the game used the MetalFX temporal upscaler in the last 2 s, [1] implementation that ran
    // (0 the runtime's simple passes, else an id of MtlfxUpscaler), [2..5] its frame w, h -> output w, h; [6] FSR 4 state (0 not running,
    // 1 the network runs, 2 fell back to FSR 3.1), [7] the network's GPU time in µs (0 = not measured yet), [8] conv
    // path (0 calibrating, 1 dot, 2 plain) + 16 with the benchmark's random weights.
    @JvmStatic
    external fun nativeGetMtlfxState(out: IntArray)

    // Adreno GPU Turbo (KGSL): LiveSettings.TURBO_OFF / TURBO_MAX_CLOCK / TURBO_KEEP_AWAKE; false = the kernel refused
    // (what is in effect then: the log's MLR_TURBO lines).
    @JvmStatic
    external fun nativeSetGpuTurbo(mode: Int): Boolean

    // Memory the game is told the machine has, MiB; 0 = the device's real RAM. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetReportedMemoryMb(mb: Int)

    // Game setting "Disable Discord SDK": true = a bundled Discord Social SDK is replaced by the runtime's offline stub.
    // Before nativeRunGame.
    @JvmStatic
    external fun nativeSetDiscordStub(on: Boolean)

    // Game setting "Steam DRM-free": true = the offline Steam API shim pretends SteamAPI_Init succeeded, so games that
    // refuse to start without Steam can run offline. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetSteamDrmFree(on: Boolean)

    // Game setting "HDR output" (off by default): true = an HDR10 window when the game asks for HDR and the phone can
    // show it; false = the game is told the screen is SDR, its PQ frames are tone-mapped to SDR. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetHdrOutput(on: Boolean)

    // Game setting "Mac's network address" (games from the Mac App Store): the en0 address of the Mac the game was
    // downloaded on ("aa:bb:cc:dd:ee:ff"), which the game's receipt check needs; "" = none. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetMacAddress(address: String)

    // Unreal games: console variables of the game's settings ("name=value" lines, e.g. "r.Nanite=0"; "" = none), which
    // the runtime puts under [SystemSettings] of the game's saved Engine.ini at start. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetUeCvars(lines: String)

    // Debug switch "Split large indexed draws" (runtime/graphics/metal/indexed_draw_split.hpp): SPLIT_DRAWS_AUTO /
    // _OFF / _ON. Before nativeRunGame.
    @JvmStatic
    external fun nativeSetIndexedDrawSplit(mode: Int)
    const val SPLIT_DRAWS_AUTO = 0
    const val SPLIT_DRAWS_OFF = 1
    const val SPLIT_DRAWS_ON = 2

    // The screen the game sees gets another size while it runs (widescreen switched in the panel). The game is
    // notified like a macOS app whose window was resized; whether it follows is up to the game.
    @JvmStatic
    external fun nativeSetDisplaySize(width: Int, height: Int)

    // Frame rate limit of the game: 0 = off, otherwise frames per second (5..240). May be called before the game starts.
    @JvmStatic
    external fun nativeSetFpsLimit(fps: Int)

    /** The refresh rate the game is told its screen has ([LiveSettings.toldScreenHz]); before [nativeRunGame]. */
    @JvmStatic
    external fun nativeSetGameScreenRate(hz: Float)

    /** Thermal guard (game settings, on by default); the marker machlator_no_thermal_guard turns it off as well. */
    external fun nativeSetThermalGuard(on: Boolean)
    /** Shader compiling: 0 fast, 1 balanced, 2 quiet (LiveSettings.compileMode); before nativeRunGame. */
    @JvmStatic
    external fun nativeSetCompileMode(mode: Int)
    /** The hottest CPU sensor in degrees C (every 2 s): background compiles slow down by it. */
    @JvmStatic
    external fun nativeSetCpuTemp(celsius: Float)

    // Low latency without frame generation (the next frame starts only as early as the GPU can begin it). Before or
    // while the game runs.
    @JvmStatic
    external fun nativeSetLowLatency(on: Boolean)

    // Render pipelines are built in the background and the frame does not wait for them
    // (gfx::metal::set_render_pipelines_no_wait). Off: LiveSettings.waitForShaders. Before or while the game runs.
    @JvmStatic
    external fun nativeSetPipelinesNoWait(on: Boolean)

    // Arguments the game's store gives a game it starts (Epic's sign-in code ...), for the next nativeRunGame only.
    external fun nativeSetStoreArgs(args: Array<String>)

    /** The bundle's launch script as [LaunchScript] read it: arguments, "KEY=VALUE" variables, working folder ("" = none). */
    @JvmStatic
    external fun nativeSetLaunchScript(args: Array<String>, vars: Array<String>, cwd: String)

    // Presents stop waiting for the display's refresh (swapchain MAILBOX instead of FIFO): lifts the cap the game's
    // FSR 3 frame generation gets from vsync (half the refresh rate in game frames). Before or while the game runs.
    @JvmStatic
    external fun nativeSetPresentUnlocked(on: Boolean)

    // The game's own frame generation (its "MetalFX" Frame Generation setting): engine 0 = auto (motion vectors, else
    // camera), 1 = camera, 2 = motion vectors, 3 = LSFG on the frame without the interface, 4 = AMD FSR 3.1 (built in).
    // Every generator interpolates (the frame between the previous and the real one, shown before it). Before or while
    // the game runs.
    @JvmStatic
    external fun nativeSetGameFg(engine: Int)

    // Which generator made the game's recent generated frames ("" before the game's frame generation ran).
    @JvmStatic
    external fun nativeGetGameFgStatus(): String

    // ADPF performance hint session for the game's frame threads: 0 = off, 1 = on, 2 = on + prefer power efficiency.
    // Before or while the game runs.
    @JvmStatic
    external fun nativeSetAdpf(mode: Int)

    // What the runtime does before the first frame: out[0] = stage (1 warm-up shaders, 2 warm-up pipelines,
    // 3 loading the game, 4 the game starts, 5 particle effects built ahead, 6 the shaders and pipelines the game would
    // stand still for), out[1] = done, out[2] = total. In the order 6, 5, 1, 2, 3, 4.
    external fun nativeGetStartupProgress(out: IntArray)

    // Ends stages 1 and 2: what is being compiled is finished, the game starts, the rest is compiled while it runs. In
    // another stage, or a second time, the call does nothing.
    external fun nativeSkipStartupCompiling()

    // The game's config variables (GameGraphics). type: 1 bool, 2 int, 3 float; mode: 0 = the value itself,
    // 1 = the game's own value multiplied by `value`. Set / Get return false while the variable is not available.
    /** One line into the runtime's log file (results of on-screen measurements). */
    external fun nativeLogLine(text: String)
    external fun nativeGameVarsReady(): Boolean
    external fun nativeGameVarSet(group: String, name: String, type: Int, mode: Int, value: Float): Boolean
    external fun nativeGameVarReset(group: String, name: String): Boolean
    external fun nativeGameVarGet(group: String, name: String, type: Int, out: FloatArray): Boolean

    // Frame generation (LSFG; it needs a Lossless.dll at launch): multiplier 0 = off, 2 = x2, 3 = x3; LSFG's flow field
    // resolution in percent (25..100); the mode (performance or quality chain).
    @JvmStatic
    external fun nativeSetFrameGen(multiplier: Int, flowPercent: Int, performance: Boolean)

    // Which engine makes those frames: 0 = LSFG, 1 = AMD FSR 3.1 (built in, no Lossless.dll; it works while the game
    // runs its MetalFX upscaler, makes one frame per game frame and treats x3 as x2). Before the game starts (the
    // swapchain is then sized for it) or while it runs.
    @JvmStatic
    external fun nativeSetFrameGenEngine(engine: Int)

    // UI stabilization switches for built-in FSR 3.1 frame generation at present (both off by default; toggled live
    // from the in-game overlay): Auto-HUDLess scene capture before the first UI Load pass, and shader-side UI guard.
    @JvmStatic
    external fun nativeSetFsrUiFix(hudless: Boolean, shaderGuard: Boolean)

    // The display switched its refresh rate while the game runs (Hz): frame pacing follows it. Any time.
    @JvmStatic
    external fun nativeSetDisplayRate(hz: Float)

    // The screen's HDR capabilities (Display.getHdrCapabilities), before nativeRunGame: bit (type - 1) per supported
    // HDR type, luminances in nits. Logged for now; the game still sees an SDR screen.
    @JvmStatic
    external fun nativeSetDisplayHdr(types: Int, maxNits: Float, maxAvgNits: Float, minNits: Float)

    // One line for the panel: what frame generation is doing or why it is not running ("!" first = a failure).
    @JvmStatic
    external fun nativeGetFrameGenStatus(): String

    // What the player should be told about FSR 3.1 frame generation: FSR_HINT_* in GameActivity (0 = nothing).
    @JvmStatic
    external fun nativeGetFsrFgHint(): Int

    // CPU cores the game may run on (bit i = core i), applied to every thread of the process; threads created later
    // inherit it. Returns how many threads the kernel refused (0 = applied to all), -1 for an empty mask.
    @JvmStatic
    external fun nativeSetCpuAffinity(mask: Long): Int

    // The SoC's marketing name (SocNames.brand()): the log's device line and the CPU name the game reads. Before
    // nativeRunGame.
    @JvmStatic
    external fun nativeSetSocName(name: String)

    // The player quits: asks the game to end as Cmd+Q does (it may save first); nativeQuitState() is 2 when it has.
    @JvmStatic
    external fun nativeRequestQuit()
    @JvmStatic
    external fun nativeQuitState(): Int

    // Orderly exit: saves the pipeline cache (if it gained entries) and flushes the log. Blocks while the cache is
    // written; call it off the UI thread, then end the process.
    @JvmStatic
    external fun nativeShutdown()
}
