# Bannerlator Wayland compositor: map of the current C implementation

This document maps the embedded Wayland compositor that Bannerlator ships as `libbannerwayland.so`, so it can be rewritten in Rust as a drop-in replacement. It describes what the code does today, with a file:line reference for every fact. It was made by reading the source only; nothing was built, installed or run.

- Source revision: `b1d2fc6f5eefacdce7bc84d8e938aa6d1b862572` (worktree `/root/src/bl-wlrs`, branch `feat/wayland-rust` == `origin/main` at the time of reading, 2026-12-20). All line numbers are for this revision.
- Scope: `app/src/main/cpp/waylandcomp/` (own C sources, generated protocol glue, protocol XML, prebuilt libwayland-server, CMake, design docs), the frame-generation engines and effect shaders it pulls from `app/src/main/cpp/winlator/`, and every Java/Kotlin caller.
- Where something could not be settled from the code it says **UNCLEAR**; Appendix C collects all of them.

## 0. How to read this map

### 0.1 Abbreviations and line references

| Short form | Means |
|---|---|
| `src/` | `app/src/main/cpp/waylandcomp/src/` — a bare C file name such as `vk_loader.c:17` or `wl_color_mgmt.c:1276` is in this folder |
| `COMP` | `src/compositor.c` |
| `JNI` / `FGJNI` | `src/waylandcomp_jni.c` / `src/framegen_jni.c` |
| `VP` / `VPH` | `src/vk_present.c` / `src/vk_present.h` |
| `SC` / `SCH` | `src/sc_layer.c` / `src/sc_layer.h` |
| `AS` / `ASH` | `src/ahb_swapchain.c` / `src/ahb_swapchain.h` |
| `XML` (in P7) | `app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml` |
| `WCMAKE` | `app/src/main/cpp/waylandcomp/CMakeLists.txt` |
| `WL/` | `app/src/main/cpp/winlator/` (X11 renderer tree: shared shaders, lsfg/, winfg/, wfg/) |
| `JAVA/` | `app/src/main/java/com/winlator/star/` |
| `WC` | `JAVA/wayland/WaylandCompositor.java` (the only JNI class) |
| `WTI` / `WCS` | `JAVA/wayland/WaylandTextInput.java` / `JAVA/wayland/WaylandClipboardSync.java` |
| `XSDA` | `JAVA/XServerDisplayActivity.java` (the real host activity) |
| `GPLC` | `JAVA/xenvironment/components/GuestProgramLauncherComponent.java` |
| `core/X` | `JAVA/core/X` |

A bare `:NNN` means a line in the file the paragraph or table is about: in §1, §3.1-§3.12, §4.1-§4.3, §6.1-§6.6 that is `COMP` unless another file is named; in R1 `wl_color_mgmt.c`, R2 `wl_clipboard.c`, R3 `wl_text_input.c`, R4 `wl_toplevel_icon.c`, R5 `banner_ext.c` (unless named); in E1 `.c:`/`.h:` = `effects_chain.c/.h`, in E3.2-E3.3 `hdr_compose.c`, E3.6 `blend_pass.c`, E4 `.c:` = `framegen_bridge.c`; in the Java column of the §2 tables a bare `:NNN` is a `WC` line.

Sections numbered `n.m` are the overview; the blocks with IDs `P*` (present/output side), `E*` (effects, HDR encode, blend, frame generation), `R*` (extension protocols), `J*` (Java side, build) are detailed maps kept with their IDs, and the text cross-references them by ID (for example "P5.2", "J3").

"Compositor thread" / "comp" = the native thread `wl-compositor` that runs the libwayland event loop. "binder" = SurfaceFlinger's transaction-complete callback thread.

### 0.2 File inventory (`app/src/main/cpp/waylandcomp/`)

| File | Lines | Role |
|---|---|---|
| `src/compositor.c` | 4654 | Core server: session log, client bookkeeping, wl_surface/region/compositor, subsurfaces, viewporter, xdg-shell (toplevel + popup), banner_desktop_v1, zwp_linux_dmabuf_v1 + feedback, wp_presentation, wl_output, wl_seat + all input delivery, pointer constraints/relative pointer, focus/activation, scene building and route choice (copy / layer / HDR), buffer release pacing (FPS limiter), frames in flight, 10 s stats, test-input FIFO, `banner_wayland_run` entry |
| `src/vk_present.c` / `.h` | 2543 / 226 | Vulkan device on the chosen driver, swapchain on the ANativeWindow, dma-buf/AHB/shm imports, copy-path render + present, frame ring, scene/output mapping, helpers for the layer path (blits, effects pass) |
| `src/sc_layer.c` / `.h` | 1138 / 178 | SurfaceControl child layers (game + overlay): pools, transactions, fences, frame-rate vote, HDR dataspace/metadata/headroom |
| `src/ahb_swapchain.c` / `.h` | 503 / 103 | Server side of private `banner_ahb_v1` (zero-copy: the game's own AHardwareBuffers on the game layer) |
| `src/wl_color_mgmt.c` | 1301 | `wp_color_manager_v1` (HDR10), the HDR gate, HDR evidence/verdict logging |
| `src/banner_color.h` | 150 | `struct banner_color`, HDR enums, colour API |
| `src/effects_chain.c` / `.h` | 764 / 81 | Screen effects / upscalers (same SPIR-V as the X11 renderer) |
| `src/hdr_compose.c` / `.h`, `src/hdr_encode.frag`, `hdr_encode_frag.h` | 298 / 52, 129, 282 | HDR scene encode (PQ BT.2020 or tone-mapped sRGB) |
| `src/blend_pass.c` / `.h`, `blend.vert/.frag`, `blend_vert.h`, `blend_frag.h` | 318 / 31, 10/9, 55, 22 | Premultiplied-alpha composition of translucent surfaces |
| `src/framegen_bridge.c` / `.h` | 508 / 93 | Frame-generation state, ring, pacing guard |
| `src/framegen_engine.cpp` / `.h` | 286 / 71 | Facade over LSFG Native / Win-FG Native / WFG Native (app build only) |
| `src/framegen_engine_stub.c` | 41 | Stub used by the standalone build |
| `src/framegen_jni.c` | 66 | 8 frame-generation JNI exports |
| `src/waylandcomp_jni.c` | 770 | `JNI_OnLoad`, 59 JNI exports, all C->Java upcalls, compositor thread start |
| `src/wl_clipboard.c` | 625 | `wl_data_device_manager`, `zwlr_data_control_manager_v1`, `ext_data_control_manager_v1` |
| `src/wl_text_input.c` | 278 | `zwp_text_input_manager_v3` |
| `src/wl_toplevel_icon.c` | 36 | `xdg_toplevel_icon_manager_v1` stub |
| `src/banner_ext.c` / `.h` | 131 / 55 | Host (Java) -> compositor message queue; module contract |
| `src/driver_probe.c` / `.h` | 769 / 63 | Driver capability probe -> JSON |
| `src/vk_loader.c` / `.h` | 61 / 61 | adrenotools / system libvulkan loading, `g_vk` dispatch table |
| `src/vk_import.c` / `.h` | 167 / 13 | Early spike, **not compiled** (§5.3) |
| `generated/` | — | wayland-scanner 1.24.0 output, committed (13 `*-protocol.c` compiled + server headers; the two `*-client-protocol.h` are unused) (J7) |
| `protocols/*.xml` | — | 13 protocol XMLs incl. private `banner-ahb-v1.xml` (v3) and `banner-desktop-v1.xml` (v2) |
| `prebuilt/` | — | `lib/libwayland-server.so` 1.26.0 + headers (J7) |
| `CMakeLists.txt`, `standalone/CMakeLists.txt` | 110, 9 | Build (§8) |
| `WAYLAND_RUNTIME.md`, `ZERO_COPY_SPIKE.md`, `HDR_RECON.md` | 472, 309, 910 | Design/test notes. Partly stale against the code: WAYLAND_RUNTIME.md:261-263 says "banner_ahb_v1 version 2 advertised" (code: version 3, AS:499) and :26-28 still plans build-time protocol generation (J7); ZERO_COPY_SPIKE.md:248-254 quotes older pool log wording (P10). The code wins where they differ. |

### 0.3 Present in the tree but unused (do not port blindly)

- `src/vk_import.c` / `vk_import.h`: not in `add_library(bannerwayland ...)` (WCMAKE:7-38); `vk_import_dmabuf` has no caller (§5.3).
- `JAVA/WaylandDisplayActivity.kt`: early stand-alone host, registered in the manifest but never launched; passes `filesDir` (not `.wayland-rt`) as XDG_RUNTIME_DIR (J1).
- JNI with no Java caller: `nativeStart` (headless bring-up), `nativeHdrLastFrameAgeMs`, `nativeHdrOnScreen`, `nativeHdrOutput` (J2). They must still exist (they are declared `native`; a missing symbol only fails when called).
- C functions with no caller: `vkp_device_lost` (P1.2), `banner_text_input_active` (R3.3), `vkp_effects_destroy`, `hdrc_destroy` outside its own failure path (E6 #19); `vkp_render_plain` is internal only (P1.2).
- `generated/*-client-protocol.h` (J7); Win-FG `config.hpp` env readers (`load_config()` never called, E4.9).

## 1. Architecture

### 1.1 Threads

| Thread | Created by | What runs there |
|---|---|---|
| **Compositor thread** `"wl-compositor"` | `start_thread()` JNI:257-263 (detached pthread, `comp_thread` JNI:222-246) | `banner_wayland_run()`: the whole libwayland-server event loop (`wl_display_run`, COMP:4650) - every protocol request, input drain, vsync tick, render, present, buffer release, timers, host-queue drain. Named with `pthread_setname_np` so `ps -T`, logs and the drawer's Thread Priority Boost (PerfPriority matches thread names) find it; raised to nice **-8** (`COMPOSITOR_NICE` = THREAD_PRIORITY_URGENT_DISPLAY, the hwui RenderThread level) only if it is currently lower priority; never lowered (JNI:219-240). Logs `perf  compositor thread %d "wl-compositor": nice %d -> %d` or `... stays at nice %d, a higher priority was refused (%s)`. It attaches to the JVM on its first upcall and stays attached (JNI:106-120). "Every buffer release, frame callback and layer transaction of the session goes through this one thread" (JNI:225-228). |
| Android UI thread | app | `nativeVsync` (Choreographer), touch/pointer/key/scene input, settings; only writes pipes/globals. |
| Any app thread | app | settings, HDR samples, clipboard (`host_post` queue), log writers (`banner_log` is mutex-protected). |
| Probe caller | app: daemon thread `wayland-driver-probe`, joined with a 5 s watchdog (J1) | `nativeProbeDriver` runs the whole probe synchronously on the calling thread. |
| SurfaceFlinger binder thread | NDK | `ASurfaceTransaction_setOnComplete` callbacks (`on_complete`, SC:246-264): only touch layer pools/counters under `g_lock` and queue zero-copy releases into ahb_swapchain's pipe (`ahb_swapchain_layer_released`, AS:190-201), which the compositor thread drains (P6.7, P7.4). |
| (none) | engines | The frame-generation engines create no threads; all their work is recorded into the compositor's command buffer (E4.9). |

### 1.2 Startup sequence (native side)

1. Java (before start): settings setters (`nativeSetHideShell`, `nativeSetOutputRefreshRate`, `nativeSetOutputSize`, HDR request/display/SDR white, `nativeSetZeroCopy`, `nativeSetUbwc`, `nativeSetAsyncCopy`, `nativeSetZeroCopyClientFence`, `nativeSetAutoActivate`, `nativeSetNoRenderNode`, framegen, effects, scale mode) and, in the first `surfaceCreated`, `nativeSetSessionLogDir` - exact order and sources in J3/J4.
2. `nativeStartWithSurface(surface, xdgRuntimeDir, driverPath, libraryName, nativeLibDir)`: `setenv("XDG_RUNTIME_DIR")` (process-wide), `vk_present_set_driver`, `vk_present_set_window(ANativeWindow_fromSurface)`, start the thread.
3. Compositor thread, `banner_wayland_run` (COMP:4572-4654), in order: init lists -> `open_session_log()` -> **`vkp_ready()`** = Vulkan device bring-up on the chosen driver BEFORE the socket exists ("loading Turnip the first time can take many seconds, and it must not stall a client mid-handshake", :4579-4581; failure logs `renderer unavailable; clients will connect but nothing is drawn` and continues) -> `wl_display_create` -> unlink `$XDG_RUNTIME_DIR/wayland-0` and `wayland-0.lock` -> `wl_display_add_socket(display, "wayland-0")` (fixed name; `add_socket_auto` would drift to wayland-1 while the guest only looks for wayland-0, :4589-4598; failure -> return 1, thread exits) -> log `display  Wayland compositor listening on %s/wayland-0` -> client-created listener -> globals (§3.1) -> `banner_ext_init` (host queue + clipboard, text input, toplevel icon) -> `ahb_swapchain_init` (banner_ahb_v1) -> `banner_color_init` (HDR gate decided; `wp_color_manager_v1` only if open; must precede any zwp_linux_dmabuf_v1 bind because it widens the format table, :4625-4628) -> release timerfd -> `g_display = display` -> input pipe -> test-input FIFO -> 10 s stats timer -> `wl_display_run`.
4. First frame: vk_present.c calls `banner_on_first_frame()` once (vk_present.c:2204 in render_impl, vk_present.c:2246 `vkp_signal_first_frame`) -> Java `onFirstFramePresented()` (launch overlay dismiss). Re-armed by `nativeResetFirstFrame`.

`banner_get_display()` (COMP:4381) is NULL until step 3 sets `g_display`; JNI setters use it to tell "before start" from "live" (JNI:372, 607).

**Shutdown**: there is no stop JNI and no `wl_display_terminate` anywhere; `wl_display_run` does not return in practice, so the compositor lives until the process ends. A session ends by exiting the whole app process (`Runtime.exit(0)`, J3). Calling `nativeStart*` a second time in the same process would start a second thread that unlinks and re-binds `wayland-0`; Java never does this on the normal path (process exit between sessions), only a recreated activity instance could (J3 "Activity recreation"); the native outcome is UNCLEAR (untested). Clients that disconnect are cleaned up per client (`on_client_destroyed`).

### 1.3 Socket and environment the guest sees

- Socket: `$XDG_RUNTIME_DIR/wayland-0` (+ `wayland-0.lock`), where XDG_RUNTIME_DIR is the string Java passes (COMP:4593-4604). Clients must use `WAYLAND_DISPLAY=wayland-0` (comment COMP:4589-4591).
- Same dir also holds: `keymap.xkb` (written by the app, read on every `wl_seat.get_keyboard`, COMP:3282-3295) and the FIFO `test-input` (created by the compositor, COMP:4552-4564).
- Java passes `XDG_RUNTIME_DIR = <filesDir>/.wayland-rt` (not imagefs/tmp, which `setupXEnvironment` clears; J8) and gives the guest `WAYLAND_DISPLAY=wayland-0` + the same `XDG_RUNTIME_DIR` as a full host path (no proot bind; J3 "Guest environment").
- The compositor code reads only one environment variable itself: `XDG_RUNTIME_DIR` (COMP:3284, 4553, 4593; set process-wide by JNI:252), and one Android property: `debug.bannerlator.upscale.shaders` (`old` = fp32 upscaler shaders, effects_chain.c:515). The bundled WFG engine additionally reads `debug.winnative.wfg.engine` and the env vars `WFG_ENGINE`, `WFG_*` in the app process (E5.1). Every `BANNER_WAYLAND_*` switch is read by Java and pushed over JNI; there is no `BANNER_WAYLAND` mode switch (Wayland mode comes from `displayBackend` / runtime, J3).

### 1.4 The environment switches (as the code itself lists them, driver_probe.c:13-39)

Read by the app (XServerDisplayActivity, from container/shortcut env vars) and pushed over JNI:
- `BANNER_WAYLAND_ZERO_COPY=1|true` - zero-copy layer mode starting state (drawer flips it live); also exports `BANNER_WSI_AHB=1` into the guest.
- `BANNER_WAYLAND_UBWC=0|false|off` - do not advertise QCOM_COMPRESSED (default on).
- `BANNER_WAYLAND_ASYNC_COPY=0|false|off` - synchronous copy path (default async, 2 frames in flight).
- `BANNER_WAYLAND_ZC_CLIENT_FENCE=0|false|off` - ignore banner_ahb_v1 v3 render fences (default honour).
- `BANNER_WAYLAND_AUTO_ACTIVATE=0|false|off|click` - self-focused window activation (default winhandler bring-to-front; Wine sessions only).
- `BANNER_WAYLAND_NO_RENDER_NODE=1|true|on` - no DRM device in dma-buf feedback (debug).
- `BANNER_WAYLAND_HDR=1|true|on|force` - HDR10 request (force skips the display check).
- `BANNER_WAYLAND_HDR_SDR_NITS=<float>` - SDR white inside an HDR picture (default 203).
- `BANNER_WAYLAND_HDR_MAX_NITS` / `_MAX_AVG_NITS` / `_MIN_NITS` - written BY the app into the guest env.
- `BANNER_WAYLAND_VK_VARIANT=a7xx|a8xx|a8xx-perf|a8xx-gen8|a8xx-smxz|a8xx-white|a8xx-upstream` and `BANNER_WAYLAND_VK_ICD=<icd.json>` - app -> Proton contract for the game's Vulkan driver.
- `MESA_VK_WSI_PRESENT_MODE=fifo|mailbox|immediate|relaxed` - guest Mesa WSI present mode.

Read inside the game process (guest driver / Wayland adapter), not by the compositor: `BANNER_WSI_AHB=0`, `BANNER_WSI_AHB_LINEAR=1`, `BANNER_WSI_AHB_EXTRA_IMAGES=0..4` (default 2), `BANNER_WSI_NO_MODIFIERS=1`, `BANNER_WSI_NO_DMABUF_WAIT=1`, `BANNER_KGSL_POLL_FIX=0`, `TU_DEBUG`. "Not found anywhere in the app, the adapter or the Wayland Turnip tree: nothing else named BANNER_WAYLAND_*" (driver_probe.c:39). What Java actually exports into the guest: J3 "Guest environment".

### 1.5 Logs

**Session log file** (COMP:59-153):
- Path: `<dir>/wayland-YYYY-MM-DD_HH-MM-SS.log` where `<dir>` = `nativeSetSessionLogDir` value (the game's log folder `.../<game>/wayland/`), else (unset or `fopen` fails) `/storage/emulated/0/Download/Wayland-logs/` (created 0775; parent `Download` mkdir'd too). Opened once at thread start, line-buffered (`_IOLBF`). The name must match `wayland-\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2}\.log` exactly: the app's `LogRotation.isOurWaylandLog` / `pruneWaylandLogs` (app/src/main/java/com/winlator/star/core/LogRotation.java:29-56) and `LogInventory` (core/LogInventory.java:131-160) only touch that pattern in a folder named `wayland`.
- Header (COMP:135-144), verbatim:
  ```
  Bannerlator Wayland session
  ===========================
  Started   %Y-%m-%d %H:%M:%S
  Display   Wayland: Windows programs draw through the Bannerlator compositor.
            No X server is used for this session.
  Log       <path>

  Time          Area      Event
  ------------  --------  -----------------------------------------------------
  ```
- Line format (`banner_log`, :87-105): `"%02d:%02d:%02d.%03ld  %-9s %s\n"` = local wall-clock `HH:MM:SS.mmm`, two spaces, area left-justified to 9 chars, space, message (max 1023 chars). Lines logged before the file opens are buffered (max 32, `PRELOG_MAX`) and flushed right after the header in one critical section. Each line is mirrored to logcat as `I/BannerWayland: [<area>] <message>`.
- Areas used: `program`, `window`, `desktop`, `vulkan`, `color`, `dmabuf`, `layer`, `effects`, `framegen`, `pointer`, `touch`, `stats`, `perf`, `opengl`, `test`, `error`, `display`, plus whatever Java passes to `nativeLog` (`gpu`, `nvapi`, ...) and the other modules' areas (present/effects/protocol maps).
- Chatty events (window moves, popups, lock hints) are limited to 10 lines per second (`log_budget`, :156-163).

**The two 10 s lines** (`on_stats_timer`, COMP:4409-4490), written only when something happened; other tools and the PROGRESS_LOG device proofs read them, so keep the wording and field order:
- `stats  last 10 s: %u frames on screen (%.1f fps) | %u GPU frames from games | %u window redraws | %d windows open[ | %u zero-copy frames][ | %u layer frames][ | %u generated frames]` (:4428-4429). `frames on screen` includes generated frames; `GPU frames` = dmabuf commits; `window redraws` = shm commits; the zero-copy field appears while zero-copy is on or any happened.
- `perf  last 10 s: %u ticks, %u scenes, %u on screen (copy %u, zero-copy %u, layer copy %u) | render_scene %.2f/%.2f ms | base %u black kept, %u presented | acquire %.2f/%.2f ms | present %.2f/%.2f ms (%u) | fence wait %.2f/%.2f ms (%u, %u GPU release waits) | release %.2f/%.2f ms (%u, %u held) | %u pool drops | %u replaced unshown, %u refresh-paced | layer in flight max %d | present interval p99 %.2f ms, max %.2f ms | slot wait %.2f/%.2f ms (%u) | %u late frames, %d in flight | copy path async|sync | zero-copy fences: client %u, exported %u, none %u[, ignored %u]` (:4450-4469; avg/max pairs; present-interval p99 from a 0.25 ms histogram up to 128 ms, :1330-1364). "New fields at the end" rule (:4445).
- Then `banner_color_stats_tick()` (HDR evidence, HDR gate open only) and the one-shot `opengl  %s asked for GPU buffers but has drawn only software (shared-memory) frames: ... expect a black picture (main device %u:%u)` (:4483-4486).

**Lines tests/devs grep** (all `banner_log`): `program connected over Wayland: <exe> (pid N)`; `window opened/closed/focused/moved ...`; `vulkan <window> is presenting GPU frames through Wayland: WxH, format XXXX, <modifier>, (gralloc buffers: can go on the display layer without a copy | dma-buf: copied into the screen swapchain)` (:1022-1027); `vulkan ... on its own display layer only (gralloc buffers the compositor cannot import for the copy path)` (:1029-1031); `error could not import GPU frames from ...` (:1033); `dmabuf formats: ...` / `feedback ready: ...`; `display Wayland compositor listening on .../wayland-0`; the zero-copy pause/resume lines (§4.2); `touch ... gets touch|the pointer ...`; plus the present-side lines `layer  zero-copy: on at launch (BANNER_WAYLAND_ZERO_COPY=1: games present their own gralloc buffers on the display layer)` / `zero-copy: off at launch (the drawer's Zero-copy presentation switch turns it on live)` (ahb_swapchain.c:472-474), `layer  zero-copy switched on|off from the drawer: %d bound program(s) told to rebuild their swapchains...` (ahb_swapchain.c:466-470), `layer  zero-copy: presenting %s without a copy` (ahb_swapchain.c:257), `layer  zero-copy: banner_ahb_v1 version 3 advertised (...)` (ahb_swapchain.c:499-501) and the logcat-only `first client frame presented -> notified app` (JNI:103).

**Logcat-only** (tag `BannerWayland`, `WLOGI/WLOGE` COMP:56-57 and jni.c): `compositor thread starting/exited`, `output window bound (%p)`, `session log: %s`, `can't open session log %s: %s`, `keymap open failed: %s`, `%s import failed (...)`, `dmabuf feedback: memfd_create failed (...)`, `add_socket(wayland-0) failed in XDG_RUNTIME_DIR=%s (errno path/perms?)`, `wl_display_create failed`, `input pipe creation failed`, `renderer unavailable; ...`, every setter's confirmation line (`zero-copy layer mode %s%s`, `compressed (UBWC) game buffers %s`, `asynchronous copy path %s`, `activation of windows the compositor focuses: %s`, `debug: advertising no DRM device (main device 0:0)`, `scale mode %d alignment %d`, `fps limit %d`, `zero-copy client render fences %s`), `driver probe (%s): %s`, vk_loader's `adrenotools Turnip handle=...` / `no adrenotools driver -> system libvulkan ...`.

The Java side of the architecture follows: classes (J1), lifecycle as driven from Java (J3), what depends on native output (J6).

### J1. Java classes and their role

**WaylandCompositor** (`WC`) — the only JNI façade for libbannerwayland.so. `System.loadLibrary("bannerwayland")` in its static initializer (`WC:15-17`). Holds 67 `native` static methods (J2) and 10 static callback entry points the native side calls (J2b), each forwarding to a `volatile` static listener: first-frame Runnable (`WC:21-34`), `GameListener` (`WC:38-108`), `PointerLockListener` (`WC:111-128`), `ClipboardListener` (`WC:131-145`), `ClipboardRequestListener` (`WC:148-163`), `TextInputListener` (`WC:166-182`), `BringToFrontListener` (`WC:316-331`). Java-side helpers: `recentFrameIntervalMs()` (smoothed game-frame interval computed in `onGameFrame`, `WC:66-94`), UTF-8 wrappers `setClipboardText/setClipboardPending/textInputCommit/textInputPreedit/textInputDelete` (`WC:184-202`), `cursorSnapshot` (`WC:541-546`), `sendTouch` (`WC:556-560`), `sendPointerDelta` = scene input type 6 with ×256 (`WC:562-565`). Constants: `AUTO_ACTIVATE_OFF/BRING_TO_FRONT/CLICK = 0/1/2` (`WC:311-313`), `HDR_MODE_OFF/ON/FORCE = 0/1/2` (`WC:368`), `FG_ENGINE_LSFG/WINFG/WFG = 0/1/2` (`WC:503`), `CURSOR_BUF_INTS = 6+128*128` (`WC:546`), `TOUCH_DOWN/MOVE/UP/CANCEL = 0/1/2/3` (`WC:549`).

**WaylandTextInput** (`WTI`) — soft-keyboard IME bridge for zwp_text_input_v3. Implements `TextInputListener` (`WTI:43`). Nested `SurfaceInputView extends SurfaceView` (`WTI:47-64`) is THE compositor SurfaceView in a real session (`XSDA:11315-11317`); returns an `InputConnection` only in text mode (`WTI:52-63`). Text mode = compositor reported enabled AND caret rect w,h>0 (`WTI:92-94, 201-207`), or yserver "guest text" mode (`WTI:98-100`). Keyboard auto-show/hide policy (`WTI:254-275`), focus juggling so the SurfaceView is focusable only while IME is needed (`WTI:83-86, 185-198`). `GuestInputConnection` maps commit/preedit/delete to `WC.textInputCommit/Preedit/Delete` (`WTI:278-376`). `start()/stop()` register/unregister the listener (`WTI:157-167`). `acceptsText()` read by the XMB typer (`WTI:155`). Logs via `WC.nativeLog("keyboard", …)` (`WTI:243-246`).

**WaylandClipboardSync** (`WCS`) — Android clipboard ↔ guest selection, text only. `start()` registers `ClipboardListener`, `ClipboardRequestListener` and `OnPrimaryClipChangedListener`, then `refresh()` (`WCS:41-48`). `refresh()` reads only the clip *description* and calls `WC.setClipboardPending()` (`WCS:59-75`); actual text read only on `onClipboardRequest` (posted to main, answers `WC.setClipboardText`) (`WCS:77-83`). Guest text → `ClipboardManager.setPrimaryClip` with label "Wayland guest" (echo guard) on main (`WCS:27, 69, 103-113`).

**WaylandDisplayActivity** (app/src/main/java/com/winlator/star/WaylandDisplayActivity.kt) — early M4 stand-alone activity: plain `SurfaceView`, `nativeStartWithSurface(surface, filesDir, driverPath, libraryName, nativeLibraryDir)` on first `surfaceCreated`, `nativeSetSurface` afterwards / `null` on destroy (`WaylandDisplayActivity.kt:35-71`). Registered in the manifest (`app/src/main/AndroidManifest.xml:132-138`) but **no code launches it** (grep of app/src/main/java finds no reference outside its own file). Note it passes `filesDir` (not `.wayland-rt`) as XDG_RUNTIME_DIR (`WaylandDisplayActivity.kt:56`). Legacy; the real host is `XServerDisplayActivity`.

**WaylandDriverProbe** (`core/WaylandDriverProbe.java`) — Java half of `nativeProbeDriver`. `libPath()` resolves driver id → absolute .so (`:122-134`); `probe()` runs native on daemon Thread "wayland-driver-probe" with a 5 s join watchdog (`:197-248`, `WATCHDOG_MS` `:41`); refuses while a session is foreground (`:199`); caches per driver id + `BuildConfig.VERSION_CODE` (`:138-182`); `Report` parses the JSON keys `ok, error, device_name, driver_name, driver_version, sync_fd_fence, sync_fd_semaphore, drm_modifiers, ahb_export, global_priority{high_accepted,refusal}, kgsl_zero_timeout_bug, dmabuf_sync_file_ioctl, probe_ms` (`:66-87`); `zeroCopySafe() = ok && sync_fd_fence` (`:103-105`). `probeAsync` (`:254-265`).

**WaylandAdapterSettings** (`core/WaylandAdapterSettings.java`) — resolves the per-container/shortcut "Wayland adapter" keys (graphicsDriverConfig keys `waylandProfile/Present/AsyncCopy/ZeroCopy/ClientFence/Ubwc/Modifiers/KgslShim/Subgroups`, `:41-53`) into an `Effective` (`:114-156`) with precedence env > shortcut key > container key > profile/probe/GPU (`:192-269`). Auto profile uses cached probe; Adreno 8xx forces zero-copy on (`:227-228`, `isAdreno8xx` `:73-81`). `applyToGuestEnv()` writes guest env vars (`:296-308`). The compositor half (`nativeSetUbwc/AsyncCopy/ZeroCopyClientFence/ZeroCopy`) is pushed by XSDA (J4).

**WaylandAdapter** (`core/WaylandAdapter.java`) — installs the bundled bionic Vulkan wrapper (asset `wayland/adapter/libvulkan_wrapper.so`, `:40-45`) to `files/wayland_adapter/<sha12>/` with generated `icd.json` (`:68-121`); handed to the GAME via `BANNER_WAYLAND_VK_ICD`. Driver predicates used by the compositor driver resolve: `isProprietaryBlob` (`:181-189`), `isSystem` (`:192-194`), `unusableReason` (`:208-217`). Not loaded by the compositor.

**WaylandAio** (`core/WaylandAio.java`) — installs the bundled Banners-AIO Wayland Turnip (assets `wayland/aio/libvulkan_freedreno.so, libdrm.so, meta.json`, `:254-259`) to `files/wayland_aio/<sha12>/` + plain-slash `icd.json` (`:290-348`). Game side only.

**WaylandGameDriver** (`core/WaylandGameDriver.java`) — which Vulkan ICD the GAME uses on Wayland; resolves container/shortcut extra `waylandGameDriver` (`:160-164`) to `BANNER_WAYLAND_VK_ICD` or `BANNER_WAYLAND_VK_VARIANT` (`:44-45, 188-251`). Game side only; compositor never sees these.

**GuestWaylandTyper** (`core/GuestWaylandTyper.java`) — XMB on-screen keyboard typer for Wayland. Single-thread executor "guest-keys" (`:91-95`); text mode → `WC.textInputCommit` runs (`:132-136`), else US-layout ASCII → evdev strokes via `WC.nativeSendKey` with held-key tracking (`:38-75, 152-173`). HOLD_MS 14, GAP_MS 6, MAX_CHARS 2000 (`:23-25`). Created by `XSDA:2394-2399`.

**WineWaylandSupport** (`core/WineWaylandSupport.java`) — gate: a layer is Wayland-capable iff it has `lib/wine/{aarch64,x86_64}-unix/winewayland.so` AND `lib/libvulkan_freedreno_wayland.so` (`:296-309`); main wine never (`:228`). Per-layer cache, `invalidate()` (`:292-294`). `runsOnWayland(container|shortcut)` for UI cards (`:271-289`).

**WaylandHdr** (`display/WaylandHdr.java`) — the "HDR output (HDR10)" setting: extra `waylandHdr` (`:37`), shortcut "1"/"0"/"" over container (`:83-94`), `unavailableReason` (`:69-80`), `nits()` env formatting (`:97-105`).

**DisplayHdrInfo** (`display/DisplayHdrInfo.java`) — live per-display HDR capability read (`read()` `:175-225`), `liveHdrSdrRatio` (`:230-237`), `highestHdrSdrRatio` by reflection (`:241-249`), `logLine()` for the "display" session-log line (`:289-310`), `sameAs` change filter (`:313-317`). Feeds `nativeSetHdrDisplay`/`nativeLogDisplay`.

Other callers (one line each):
- `XSDA` — the real host: mode selection, `startWaylandCompositor` (`XSDA:11145-11646`), all setters, input, HDR sampler, drawer glue.
- `GPLC:106-108, 585-603, 1017-1023` — guest env (WAYLAND_DISPLAY, XDG_RUNTIME_DIR, LD_LIBRARY_PATH).
- `app/src/main/java/com/winlator/star/xenvironment/components/YServerComponent.java:189-205` — yserver as a Wayland client; waits for `wayland-0` to accept.
- `app/src/main/java/com/winlator/star/winhandler/WinHandler.java:673-706` — relative mouse → `sendPointerDelta` / scene input.
- `app/src/main/java/com/winlator/star/xserver/XServer.java:181-235` — `InputSink` (X input re-routed to compositor).
- `app/src/main/java/com/winlator/star/ui/XServerDrawerState.kt:74-154, 562-584, 634-654` — drawer flows + callbacks (`onWaylandZeroCopyToggle/Poll`, `onWaylandHdrOutputToggle`, `onWaylandGlSafeModeToggle`).
- `app/src/main/java/com/winlator/star/ui/XServerDrawer.kt:1746-1755`, `app/src/main/java/com/winlator/star/ui/deck/LabInGameEffects.kt:694-731` — call those callbacks; poll loop every 1 s.
- `app/src/main/java/com/winlator/star/perf/PerfPriority.kt:42-44` — boosts threads whose name contains "compositor" (native thread "wl-compositor").
- `app/src/main/java/com/winlator/star/core/PrepareShaders.kt:149-150` — maps `BANNER_WAYLAND_VK_ICD` → `VK_ICD_FILENAMES` (game side; no compositor).
- `app/src/main/java/com/winlator/star/container/Container.java:149-160, 563-576, 587-618, 656-662, 690-718` — constants/extras (FULLSCREEN_*, ALIGN_*, displayBackend, runtime, waylandGlSafeMode, waylandHdr, waylandGameDriver).
- `app/src/main/java/com/winlator/star/ui/screens/ContainerDetailScreen.kt:1696, 3381-3442`, `app/src/main/java/com/winlator/star/ui/deck/settings/GraphicsSettings.kt:1346-1362` — editors: probe cached/probe/forget on `Dispatchers.IO` under `graphicsProbeMutex`.
- `app/src/main/java/com/winlator/star/contents/WaylandGameDriverManager.java:46-48, 75, 199` — imported Wayland game ICDs (game side).
- Not compositor-related matches: `store/xbox/Xodus.kt:72` (XDG_RUNTIME_DIR of the Xbox helper), `contents/WrapperManager.java:148` (WAYLAND_DISPLAY in a system-key filter list).

---

### J3. Lifecycle as driven from Java

**Host activity.** `XServerDisplayActivity` (manifest `singleTask`, `sensorLandscape`, broad `configChanges` incl. orientation/screenSize/density/uiMode, `app/src/main/AndroidManifest.xml:123-130`; no `android:process`, so the compositor lives in the main app process). `WaylandDisplayActivity` exists but is never launched (J1).

**Mode selection** (`XSDA` onCreate):
1. Intent extra `wayland_mode` (`XSDA:3059`; set by `ui/screens/ContainersScreen.kt:242`, `ui/screens/ShortcutsScreen.kt:10075`, `ui/simple/LabContainers.kt:101`).
2. Else shortcut extra `displayBackend`, else `container.getDisplayBackend()` (extra `displayBackend`, default "x11") == "wayland" (`XSDA:3178-3182`, `container/Container.java:563-576`).
3. Runtime `gamescope` (shortcut extra `runtime` else container) forces Wayland (`XSDA:3184-3192`).
4. Windows Steam client (`steam.exe` shortcut) forced back to X11 unless the shortcut sets `displayBackend` (`XSDA:3196-3202`).
5. `BANNER_YSERVER` hosted → Wayland display + X11 guest (`yserverHosted`); record → not Wayland (`XSDA:3205-3220`, `requestedMode` at `XSDA:3207`). `guestWayland() = waylandMode && !yserverHosted` (`XSDA:1956-1958`).
6. Capability gate: non-gamescope, non-yserver Wayland needs `WineWaylandSupport.isWaylandCapable(wineInfo)`; else X11 + toast (`XSDA:3386-3395`).
There is **no `BANNER_WAYLAND` env switch** (git grep finds none).

**Startup order.**
- `onCreate` → `runnable` (run directly, or after the portrait flip, `XSDA:3845-3851`): `setupUI()` on UI (`XSDA:3776`), then launch worker: `setWineDisplayDriver()` (`XSDA:3806`), system files, …, `setupXEnvironment()` (`XSDA:3831`) which starts the guest.
- `setupUI`: `XServerDrawerState.setIsWaylandMode`, `setupWaylandDrawerGlue()` (`XSDA:13632-13633`); `nativeSetHideShell(true)` for shortcut launches (`XSDA:13882-13885`); `startWaylandCompositor(rootView)` (`XSDA:13892`); later `startHdrCapabilityReport()` (`XSDA:13923`); `nativeSetScaleMode` (`XSDA:14220`); `initInlineTabStates` → `initWaylandEffects` (`XSDA:14645-14646`).
- `startWaylandCompositor` (`XSDA:11145-11646`), in order: set first-frame, game, bring-to-front, pointer-lock listeners; `winHandler.setWaylandMouseRouting(true)` (`XSDA:11239`); X `InputSink` (`XSDA:11269-11301`); `nativeSetOutputRefreshRate` + `nativeSetOutputSize` (`XSDA:11305-11311`); create `SurfaceInputView` + overlay cursor ImageView + touch listener (`XSDA:11315-11412`); runtime dir `filesDir/.wayland-rt` (`XSDA:11418-11419`); copy asset `wayland/keymap.xkb` → `<rt>/keymap.xkb` (`XSDA:11422`, read natively at `app/src/main/cpp/waylandcomp/src/compositor.c:3282-3286`); resolve compositor driver (below); HDR request/display, zero-copy, UBWC, async copy, client fence, auto-activate, no-render-node setters (`XSDA:11502-11589`); add SurfaceHolder.Callback (`XSDA:11592-11611`); add views (`XSDA:11613-11614`); `WaylandClipboardSync.start()` (`XSDA:11617-11618`); `WaylandTextInput` (+yserver GuestText) `.start()` (`XSDA:11619-11645`).
- First `surfaceCreated`: `setWaylandSessionLogDir()` → `nativeStartWithSurface(...)` → `startWaylandVsync()` → `applySurfaceFrameRate(waylandSurfaceView, vrrVote)` (`XSDA:11593-11606`). Native then `setenv("XDG_RUNTIME_DIR")` in-process (`JNI:248-256`), binds the surface, starts the detached "wl-compositor" thread at nice -8 (`JNI:222-246, 258-264`), which loads the Vulkan driver first and only then creates the socket (`compositor.c:4578-4604`).
- **No synchronisation** between socket creation and the Wine guest start (launch worker races the SurfaceView); only `YServerComponent` waits up to 15 s for `wayland-0` to *accept a connect* (`YServerComponent.java:196-205, 315-326`). Preloader is force-closed 2 s after guest boot in Wayland mode regardless of first frame (`XSDA:13586-13595`).

**Guest environment** (Wine, `GPLC:585-603`, `waylandMode` set via `setWaylandMode(guestWayland())` `XSDA:12904`): `WAYLAND_DISPLAY=wayland-0`, `XDG_RUNTIME_DIR=<filesDir>/.wayland-rt` (full host path, no chroot/proot bind), `LD_LIBRARY_PATH=<winePath>/lib:<imagefs>/usr/lib:/system/lib64`, no `DISPLAY`. During the pre-session wineboot prefix update both vars are removed (`GPLC:1017-1023`). Linux/gamescope session: `XDG_RUNTIME_DIR=<filesDir>/.wayland-rt`, `XDG_SESSION_TYPE=wayland`, `WAYLAND_DISPLAY=wayland-0` (`XSDA:11976-11994`). yserver: same two vars in its process env (`YServerComponent.java:189-193`). Other guest vars from Java (read by adapter/Mesa/winewayland, not by the compositor): `BANNER_WSI_AHB=1` when zero-copy requested or HDR-forced (`XSDA:13068`); adapter settings env (`MESA_VK_WSI_PRESENT_MODE`, `BANNER_WAYLAND_ASYNC_COPY/ZERO_COPY/ZC_CLIENT_FENCE/UBWC`, `BANNER_WSI_NO_MODIFIERS`, `BANNER_KGSL_POLL_FIX`, `BANNER_WRAPPER_NO_SUBGROUPS`) via `applyToGuestEnv` (`XSDA:13058-13061`, `core/WaylandAdapterSettings.java:296-308`); `DXVK_HDR=1`, `BANNER_WAYLAND_HDR_MAX_NITS/_MAX_AVG_NITS/_MIN_NITS` (`XSDA:9747-9785`); `BANNER_WAYLAND_VK_ICD` / `BANNER_WAYLAND_VK_VARIANT` (`XSDA:15795-15796`, `core/WaylandGameDriver.java:239-251`); `ADRENOTOOLS_DRIVER_PATH/HOOKS_PATH/DRIVER_NAME` (`contents/AdrenotoolsManager.java:378-380`). The compositor itself reads only `XDG_RUNTIME_DIR` via `getenv` (only literal getenv in waylandcomp/src: `compositor.c:3284`); everything else arrives by JNI.

**Wine prefix ("desktop mode")** — `setWineDisplayDriver` (`XSDA:19122-19181`): `HKCU\Software\Wine\Drivers\Graphics=wayland`, `Software\Wine\Explorer\Desktop=shell`, `Explorer\Desktops\shell=<screenInfo>`; renames `winex11.drv` → `.bak` for aarch64/i386 (restored on X11 launches). Container Run (no shortcut) shows the explorer desktop; shortcut launches set `nativeSetHideShell(true)`. No other Java "desktop mode" switch exists; `banner_desktop_v1` is guest↔compositor only (Java consumes its `set_api` result via `onGameApi`, `XSDA:1414-1422`).

**Compositor driver selection** (`XSDA:11425-11495`): driver id = `GraphicsDriverConfigDialog.getVersion(shortcut graphicsDriverConfig ?: container's)`. Qualcomm proprietary blob → not used (fallback). Non-empty, non-"System" → `driverPath = files/contents/adrenotools/<id>/`, `libraryName = meta.json libraryName`. "System" on Mali, or on non-Mali outside a Linux-runtime session → system Vulkan (both null). Otherwise if libraryName empty → `LinuxSettings.defaultDrawDriver(this)` bundled Turnip. `nativeLibDir = applicationInfo.nativeLibraryDir` (adrenotools hook libs `libmain_hook.so`, … from `app/src/main/cpp/adrenotools/src/hook/CMakeLists.txt:1-27`). Game ICD selection is separate (WaylandGameDriver/Adapter/Aio, J1).

**Driver probe cache**: `files/wayland_probe/<driverId>.json` = `{app_version_code, driver_id, probed_at, report}`; invalid when `app_version_code != BuildConfig.VERSION_CODE`; `forget()` = editor "Re-check"; unusable-driver failures are cached, "System" and session-running are not (`core/WaylandDriverProbe.java:138-182, 197-214`). Read at launch by `waylandAdapterEffective()` (`XSDA:9643-9663`).

**Surface lifecycle**: `surfaceCreated` (first: start; later: `nativeSetSurface(newSurface)`, re-vote frame rate), `surfaceChanged` empty, `surfaceDestroyed` → `nativeSetSurface(null)` (`XSDA:11593-11611`). Pause/resume do not call the compositor: `onPause` → `suspendSessionForBackground` (guest SIGSTOP etc., `XSDA:4052-4075`), `onStop` releases the VRR vote via `routeVrrVote(0f)` → `nativeSetLayerFrameRate(0)` (`XSDA:8463-8466`); `onResume` calls `waylandClipboard.refresh()` (`XSDA:4002`) and `reapplyVrr()` (`XSDA:4014`). Surface destroy/create on background happens through Android only.

**Shutdown**: there is **no stop/teardown JNI**. `exit()` calls `nativeHdrSessionEnd()` early (`XSDA:6138-6141`); `onDestroy` stops vsync feed, HUD thread, clipboard, text input, HDR report (`XSDA:8336-8339, 8374`). The session ends the whole process: `finishSession()` → `AppUtils.restartApplication` → `Runtime.getRuntime().exit(0)` (`XSDA:6437-6456`, `core/AppUtils.java:72-78`); recents swipe → `Process.killProcess` (`core/GameSessionForegroundService.java:107-124`). Native `wl_display_run` never terminates (`compositor.c:4650-4653`; no `wl_display_terminate` in src).

**Activity recreation**: configChanges cover rotation/size, so no recreation in the normal case. If a new activity instance did run `startWaylandCompositor` in the same process, its fresh SurfaceHolder.Callback has `started=false` (`XSDA:11593`) and would call `nativeStartWithSurface` again → a second native thread/display. Native behaviour in that case: UNCLEAR (not exercised; normal path exits the process between sessions).

---

### J6. Logs and tests that depend on native output

- **Session log file name contract**: Java prunes and lists only `wayland-yyyy-MM-dd_HH-mm-ss.log` in `<game log dir>/wayland/` (`core/LogRotation.java:29-56`, regex `:31-32`; prune before start `XSDA:17741-17742`); Share-logs inventory picks up the `wayland/` folder (`core/LogInventory.java:131-140, 159, 207, 236, 268, 298, 321`). Fallback folder when `nativeSetSessionLogDir(null)`: `/storage/emulated/0/Download/Wayland-logs` (`compositor.c:63-65`, `WC:213-214`).
- **No Java, test or CI code reads or greps the compositor log content** (git grep for "zero-copy: on at launch", "presenting GPU frames", "first client frame", "Wayland compositor listening", "BannerWayland" outside app/src/main/cpp finds only comments and docs/mali-reports samples).
- **Socket readiness**: `YServerComponent.socketAccepts(<rt>/wayland-0)` connect probe, 15 s budget (`YServerComponent.java:199-205, 315-326`).
- **Thread-name dependency**: PerfPriority boosts threads with "compositor" in the name (`perf/PerfPriority.kt:42-44`) → native name "wl-compositor" (`JNI:229`).
- **Callback consumers**: first frame → preloader dismissal (`XSDA:11150-11160`) and Linux Steam restart re-arm (`XSDA:11826-11841`); `onGameFrame` → HUD fps counter, `sessionFps`, `BannerinWriter.onGameFrame()` pad pacing (`inputcontrols/BannerinWriter.java:242-252`), `recentFrameIntervalMs()` → Steam QAM chord timing (`XSDA:8678-8682`); `nativeFrameGenStats` → drawer readout; `nativeZeroCopyFrames/LastFrameAgeMs` → drawer status line; `nativeHdrState/ToneMapped/GateState` → Fusion HUD + drawer rows (`XSDA:10561-10576, 10777-10825`).
- **Tests** (app/src/test): `core/GuestWaylandTyperTest.kt` (pure mapping of `GuestWaylandTyper.resolve/evdevOf`, no native); `container/LayerLineTest.kt:54-55` (layer label strings only). No test loads libbannerwayland or touches `WaylandCompositor`.
- **CI**: `build-waylandcomp.yml` only prints `llvm-readelf -d … | grep NEEDED`, size and sha256 (`.github/workflows/build-waylandcomp.yml:36-44`); no assertions on output.

---


## 2. The JNI contract

All natives are `static` methods of `com.winlator.star.wayland.WaylandCompositor` (Java file `app/src/main/java/com/winlator/star/wayland/WaylandCompositor.java`, abbreviated **WC** below; in the tables a bare `:NNN` in the Java column is a WC line). The library is loaded once by its static initialiser: `System.loadLibrary("bannerwayland")` (WC:15-17); it is the only `loadLibrary("bannerwayland")` call site in the Java tree. C side: `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c` (**JNI**, 59 exports) and `.../src/framegen_jni.c` (**FGJNI**, 8 exports). A script compare of Java `native` declarations vs. C `Java_com_winlator_star_wayland_WaylandCompositor_*` symbols gives the same 67 names on both sides (no orphan on either side). No other C file in `app/src/main/cpp` exports a `Java_com_winlator_star_wayland_*` symbol.

Rules that hold for every entry unless the row says otherwise:
- Strings in are read with `GetStringUTFChars` and `strdup`ed (`dup_jstr`, JNI:273-279); `null` -> C `NULL`.
- Text that must survive emoji/NUL (clipboard, IME) crosses as **UTF-8 `byte[]`**, not `String` (JNI:687-700, WC:184-186).
- "Before start" = the value is read when the compositor thread / Vulkan device comes up; setting it later has no effect (stated in the C comment of that row). "Live" = any thread, any time, picked up on the compositor thread's next frame or queue drain.
- Setters that touch Wayland objects never do so on the caller's thread: they write a global (read on the compositor thread), or post to the host queue (`banner_ext.c` `host_post`, mutex + wake pipe, drained by `on_wake` on the compositor thread, banner_ext.c:34-54, 78-116), or write a 16-byte `struct input_msg` into the input pipe (COMP:649-651, 4334-4375).

### 2.1 Lifecycle / session

| Java declaration (WC.java) | C (line) | Arguments / meaning | Threading / timing | Effect, return |
|---|---|---|---|---|
| `public static native void nativeStart(String xdgRuntimeDir)` :211 | JNI:267 | headless start, "bring-up tests only" | any; starts thread | `setenv("XDG_RUNTIME_DIR", dir, 1)` (JNI:248-255) then `start_thread()` (JNI:257-263): detached pthread `comp_thread`. No window, no driver set (vk_present falls back to system libvulkan). |
| `public static native void nativeStartWithSurface(Surface surface, String xdgRuntimeDir, String driverPath, String libraryName, String nativeLibDir)` :221-223 | JNI:284 | `surface` = output SurfaceView Surface (may be null); `xdgRuntimeDir` = socket dir; `driverPath` = driver folder **with trailing slash** (vk_loader.c:82 appends `temp`), `libraryName` = .so file name, `nativeLibDir` = app native lib dir (adrenotools hook dir). All three null -> system libvulkan (WC:217-220) | any; starts the thread | `setenv XDG_RUNTIME_DIR`; `vk_present_set_driver(dp, ln, nl)`; if surface: `ANativeWindow_fromSurface` -> `vk_present_set_window(win)` (backend keeps the reference; released on `nativeSetSurface(null)`, JNI:295); logcat `output window bound (%p)`; `start_thread()`. |
| `public static native void nativeSetSessionLogDir(String dir)` :215 | JNI:303 | folder for the next session log (the game's log folder's `wayland/`); null/empty or unwritable -> `/storage/emulated/0/Download/Wayland-logs` | before `nativeStart*` | `banner_set_session_log_dir` (COMP:70-74, mutex `g_log_lock_dir`). |
| `public static native void nativeSetSurface(Surface surface)` :226 | JNI:678 | new output Surface, or null when the SurfaceView is destroyed | any (UI thread in practice) | `vk_present_set_window(ANativeWindow_fromSurface(..))` or `vk_present_set_window(NULL)`. The compositor thread applies the request at its next frame (`vkp_apply_window_request`, called from `on_vsync` COMP:3186 and before layer presents COMP:2981, 3064). |
| `public static native void nativeVsync(long frameTimeNanos)` :237 | JNI:356 | one Choreographer frame | UI thread, every refresh | `banner_wayland_vsync` writes input_msg type 5 (frame time split hi/lo) into the input pipe (COMP:4360-4365); compositor thread runs `on_vsync` (COMP:3174-3190). `frameTimeNanos` itself is unused (COMP:3182). |
| `public static native void nativeResetFirstFrame()` :250 | JNI:387 | re-arm the one-shot first-frame upcall (Linux session restarts Steam once and the loading screen goes back up, WC:248-249) | any | `vkp_reset_first_frame()`. (The C comment above it at JNI:385 belongs to `nativeZeroCopyFrames`, misplaced.) |
| `public static native String nativeProbeDriver(String libPath)` :301 | JNI:758 | full path of a driver .so; null/"" = system libvulkan | **off the UI thread** (up to ~2 s); independent of the running compositor | `banner_probe_driver` into an 8192-byte buffer (`BANNER_PROBE_JSON_CAP`, driver_probe.h:56) -> returns one JSON object (schema in §5.2). Malloc failure -> `{"ok":false,"error":"out of memory"}`. |

### 2.2 Input (all queued to the compositor thread through the input pipe; see §6)

| Java | C | Arguments | Notes |
|---|---|---|---|
| `public static native void nativeSendPointer(int action, int x, int y)` :230 | JNI:312 | action 0=down 1=move 2=up; x,y in INPUT_SPACE 0..1919 x 0..1079 over the whole output | UI thread (SurfaceView touch listener); msg type 0 |
| `private static native void nativeSendTouch(int action, int id, int x, int y)` :560 (wrapper `sendTouch` :556, constants `TOUCH_DOWN=0,MOVE=1,UP=2,CANCEL=3` :549) | JNI:320 | id = Android pointer id; x,y INPUT_SPACE | msg types 7/8/9/10 |
| `public static native void nativeSendKey(int evdev, int state)` :233 | JNI:342 | Linux evdev keycode (KEY_A=30), state 1 down 0 up | msg type 1 |
| `public static native void nativeSendSceneInput(int type, int a, int b)` :496 | JNI:349 | type 2 = absolute motion to scene a,b; 3 = evdev button a (BTN_LEFT=0x110...) pressed b=1/released b=0; 4 = a wheel steps (negative = up); 6 = relative motion a,b in **1/256 px** (Java `sendPointerDelta(dx,dy)` multiplies by 256, WC:562-565) | scene = virtual-desktop pixels, not INPUT_SPACE; type is written straight through as the input_msg type, so any other type value reaches the `default:` branch = INPUT_SPACE pointer (COMP:4326) |
| `private static native int nativeCursorSnapshot(int[] out)` :543 (wrapper `cursorSnapshot` :541, `CURSOR_BUF_INTS = 6 + 128*128` :546) | JNI:329 | `out` = `[serial, hidden, w, h, hotspotX, hotspotY, ARGB8888 pixels...]` | any thread (UI polls); returns ints written, 0 if `out` too small (COMP:623-637, under `g_cursor_lock`). App rebuilds its cursor overlay only when `out[0]` changes; `out[1]==1` = guest asked for no pointer. |

### 2.3 Settings (globals; "before start" unless noted)

| Java | C | Meaning | When read |
|---|---|---|---|
| `nativeSetHideShell(boolean)` :241 | JNI:362 | shortcut launches: don't draw explorer.exe's windows (desktop, taskbar, Start menu); they still route input | `g_hide_shell` read every scene (COMP:2958, 2962, 2769) |
| `nativeSetOutputRefreshRate(float hz)` :246 | JNI:446 | panel refresh for `wl_output` mode + presentation `refresh` | `g_output_refresh_mhz = (int)(hz*1000+0.5)`, hz<=1 -> 0 (=60 Hz); read at each wl_output bind (COMP:2578) and each feedback (COMP:1124-1128) |
| `nativeSetOutputSize(int w, int h)` :358 | JNI:452 | container screen size for the wl_output mode | `g_output_w/h` (<=0 -> 0 = 1920x1080) at each bind (COMP:2577) |
| `nativeSetZeroCopy(boolean on)` :261 | JNI:371 | layer (zero-copy) mode; launch default from `BANNER_WAYLAND_ZERO_COPY=1`, drawer switch live | **live**: if no display yet sets `g_zero_copy` directly; always posts `HOST_ZERO_COPY(on, live)` -> `ahb_swapchain_set_mode(on, live)` on the compositor thread (banner_ext.c:71-73, 104-106); logcat `zero-copy layer mode on/off[ (live)]` |
| `nativeZeroCopyFrames()` -> int :266 | JNI:393 | zero-copy frames in the LAST completed 10 s stats window | any; `g_zero_copy_last` (COMP:4407, 4415) |
| `nativeZeroCopyLastFrameAgeMs()` -> int :272 | JNI:381 | ms since a game frame last went on the layer without a copy, -1 never | any; `ahb_swapchain_last_frame_age_ms()` |
| `nativeSetUbwc(boolean)` :279 | JNI:401 | advertise `DRM_FORMAT_MOD_QCOM_COMPRESSED` on zwp_linux_dmabuf_v1 (default on; `BANNER_WAYLAND_UBWC=0` off) | `g_ubwc` (COMP:365), read when the format table is built at the first dmabuf bind (COMP:2377) |
| `nativeSetAsyncCopy(boolean)` :285 | JNI:411 | copy-path frame ring on (default) / synchronous (`BANNER_WAYLAND_ASYNC_COPY=0`) | `vkp_set_async_copy` (vk_present.c:1643), read at Vulkan device init |
| `nativeSetZeroCopyClientFence(boolean)` :292 | JNI:748 | honour render fences a banner_ahb_v1 v3 driver attaches (default on; `BANNER_WAYLAND_ZC_CLIENT_FENCE=0` ignore) | any time; `ahb_swapchain_set_client_fence` (ahb_swapchain.c:302) |
| `nativeSetAutoActivate(int mode)` :309 (constants `AUTO_ACTIVATE_OFF=0, _BRING_TO_FRONT=1, _CLICK=2` :311-313) | JNI:420 | how a self-focused window becomes Wine's foreground window | `g_auto_activate` (COMP:383), read in `activate_window` (COMP:3533-3546) |
| `nativeSetNoRenderNode(boolean)` :336 | JNI:429 | debug: name no DRM device in dma-buf feedback (`BANNER_WAYLAND_NO_RENDER_NODE=1`) | `g_no_render_node`, read when feedback is built (COMP:2452) |
| `nativeSetLayerFrameRate(float hz)` :345 | JNI:439 | mirror the app's panel refresh vote onto the game's SurfaceControl layer; 0 clears | live; `sc_layer_set_frame_rate` (no-op without `ASurfaceTransaction_setFrameRate`) |
| `nativeSetScaleMode(int fullscreenMode, int screenAlignment)` :455 | JNI:460 | `Container.FULLSCREEN_OFF/FIT/STRETCH/FILL/INTEGER` + `Container.ALIGN_CENTER/TOP/BOTTOM`; same arithmetic as `ViewTransformation` | live; `vk_present_set_scale_mode`; logcat `scale mode %d alignment %d` |
| `nativeSetFpsLimit(int fps)` :491 | JNI:671 | in-game FPS limiter, 0 = unlimited; paces wl_buffer.release | live; `g_fps_limit` (COMP:347, read in `release_buffer` COMP:504); logcat `fps limit %d` |
| `nativeSetUpscaler(int mode)` :466 | JNI:471 | 0=None 1=Linear 2=Nearest 3=SGSR 4=FSR 5=FSR Fit 6=Sharpen 7=NIS 8=SGSR HQ | live; `vkp_effects_set_scaling` (effects_chain.c, see §4) |
| `nativeSetUpscaleSharpness(int)` :469 | JNI:477 | 0..100 (RCAS lobe / SGSR edge / NIS) | live |
| `nativeSetCas(boolean, int)` :472 | JNI:483 | AMD CAS on/off + 0..100 | live |
| `nativeSetHdr(boolean)` :475 | JNI:489 | the "fake HDR" SDR effect (NOT HDR10 output) | live; `vkp_effects_set_hdr` (effects_chain.c:87) |
| `nativeSetDeband(boolean, int)` :478 | JNI:495 | deband on/off + 0..200 (100 = 1 LSB) | live |
| `nativeSetScreenEffects(float brightness, float contrast, float gamma, float saturation, boolean fxaa, boolean toon, boolean crt, boolean ntsc)` :483-484 | JNI:502 | slider units: b/c -100..100, gamma 0.5..3, saturation 0..200 %; 0/0/1/100 = neutral | live |
| `nativeSetLookName(String)` :487 | JNI:663 | name of the Look the controls match (null = Custom), log only | live |

### 2.4 Session-log writers (safe at any time; before the file exists lines are queued, up to 32)

| Java | C | Area column |
|---|---|---|
| `nativeLogDisplay(String)` :351 | JNI:511 | `display` |
| `nativeLogPerf(String)` :354 | JNI:520 | `perf` |
| `nativeLogColor(String)` :399 | JNI:581 | `color` |
| `nativeLog(String area, String message)` :405 | JNI:590 | `area`, empty/null -> `app` |

### 2.5 HDR10 output (all forward to `banner_color_*` in `wl_color_mgmt.c`; semantics in R1)

| Java | C | Arguments / return |
|---|---|---|
| `nativeSetHdrRequest(int mode, String source, boolean dxvkHdr, boolean zeroCopyForced)` :373 (`HDR_MODE_OFF=0, ON=1, FORCE=2` :368) | JNI:530 | before start; source = "container env"/"shortcut env"; `banner_color_set_request` |
| `nativeSetHdrDisplay(int displayId, String name, String formats, boolean hdr10, float maxLuminance, float maxAverageLuminance, float minLuminance, boolean hdrSdrRatioAvailable, float hdrSdrRatio, int apiLevel)` :377-379 | JNI:539 | before start and on every display change; `banner_color_set_display` |
| `nativeHdrSdrRatioSample(float ratio, boolean listener)` :383 | JNI:550 | any thread; ratio <0 = n/a |
| `nativeHdrLastFrameAgeMs()` -> int :386 | JNI:557 | -1 never |
| `nativeHdrGateState()` -> int :389 | JNI:563 | -1 undecided, 0 closed, 1 open |
| `nativeHdrSessionEnd()` :392 | JNI:569 | once; writes the `HDR on screen: ...` verdict line |
| `nativeHdrOnScreen()` -> boolean :396 | JNI:575 | PQ frames on screen in last 1.5 s (and ratio > 1 where reported) |
| `nativeSetHdrSdrWhite(float nits)` :409 | JNI:599 | before start; default 203 |
| `nativeSetHdrOutput(boolean on)` :415 | JNI:606 | live drawer switch: display up -> `banner_host_hdr_output` (queued); else `banner_color_set_output` directly |
| `nativeHdrOutput()` -> boolean :418 | JNI:612 | switch state |
| `nativeHdrToneMappedOnScreen()` -> boolean :421 | JNI:657 | tone-mapped HDR frame in last 1.5 s |
| `nativeHdrState()` -> int :427 | JNI:651 | 0 none, 1 HDR with headroom, 2 HDR without headroom for 5 s+ |
| `nativeHdrEnvSample(int thermalStatus, float thermalHeadroom, int brightness, int brightnessMode)` :434-435 | JNI:618 | NaN headroom -> -1 (JNI:620) |
| `nativeSetHdrHighestRatio(float)` :439 | JNI:626 | NaN -> -1 |
| `nativeHdrScreenHeadroom()` -> float :443 | JNI:632 | headroom the SCREEN surface should request (HDR10 swapchain path), 0 none |
| `nativeHdrScreenHeadroomWhy()` -> String :446 | JNI:637 | reason text (200-byte buffer) |
| `nativeHdrNoteHeadroomRequest(float)` :449 | JNI:645 | what the app asked: >0 ratio, 0 cleared, -1 impossible (<Android 15) |

### 2.6 Clipboard + IME (any thread; queued via `host_post`)

| Java (all `private static native`, public wrappers WC:189-202) | C | Effect |
|---|---|---|
| `nativeSetClipboardText(byte[] utf8)` :204 | JNI:704 | Android text becomes guest selection; empty/null clears (`HOST_CLIPBOARD`) |
| `nativeSetClipboardPending()` :205 | JNI:713 | offer "text available" without reading Android's clipboard; guest paste -> `onClipboardRequest` upcall (`HOST_CLIPBOARD_PENDING`) |
| `nativeTextInputCommit(byte[] utf8)` :206 | JNI:719 | only posted when len > 0 |
| `nativeTextInputPreedit(byte[] utf8, int cursorBegin, int cursorEnd)` :207 | JNI:728 | char indexes, -1 = end; Java passes the same value twice (WC:199) |
| `nativeTextInputDelete(int before, int after)` :208 | JNI:738 | IME deleted chars around caret |

### 2.7 Frame generation (FGJNI; every call only stores a value, read by the compositor thread on its next frame; safe before start)

| Java | C | Meaning |
|---|---|---|
| `nativeSetFrameGenEngine(int kind)` :506 (`FG_ENGINE_LSFG=0, FG_ENGINE_WINFG=1, FG_ENGINE_WFG=2` :503) | FGJNI:10 | `vkp_framegen_set_engine` |
| `nativeSetFrameGenArmed(boolean armed, int multiplier)` :510 | FGJNI:16 | multiplier 2..4 |
| `nativeSetLsfgCachePath(String)` :513 | FGJNI:23 | SPIR-V cache built from Lossless.dll (`LsfgNative.cacheFile`); null clears |
| `nativeSetFrameGenTuning(float flowScale, float refreshHz)` :516 | FGJNI:32 | flow 0.25-1.0, panel refresh (pacer ceiling) |
| `nativeSetWinFgTuning(int model, int perfPreset)` :519 | FGJNI:39 | model 3/4, preset 0..2 |
| `nativeFrameGenProblem()` -> int :524 | FGJNI:46 | -1 unknown (device not up), 0 fine, 1 driver lacks caps, 2 engine failed to start |
| `nativeFrameGenCapsReason()` -> String :525 | FGJNI:52 | "" when none |
| `nativeFrameGenStats()` -> float[6] :530 | FGJNI:59 | defaults `{0,0,0,0,-1,-1}` = {generations trusted, planned, real fps, presented fps, thermal (-1 none), GPU ms per generated frame (-1 unknown)} |

### 2.8 Upcalls C -> Java

`JNI_OnLoad` (JNI:57-87) caches a global ref to `com/winlator/star/wayland/WaylandCompositor` and these **static** method IDs. Four are optional: a missing method clears the pending exception and leaves the ID NULL (JNI:72, 74, 78, 83). Every upcall clears any Java exception after the call.

| Java static method (WC.java) | JNI sig | C caller (thread) | Fired when |
|---|---|---|---|
| `onFirstFramePresented()` :31 | `()V` | `banner_on_first_frame` JNI:92-104, called from vk_present.c:2204 (render_impl) and vk_present.c:2246 (`vkp_signal_first_frame`) - compositor thread | first client frame presented; one-shot until `nativeResetFirstFrame`. This one Attach/Detaches per call (JNI:96-102) and logs `first client frame presented -> notified app`. Java runs the registered `firstFrameListener` on that thread (WC:27-34). |
| `onGameSurface(String window, String gpuName)` :61 | `(Ljava/lang/String;Ljava/lang/String;)V` | COMP:1040 (new HUD window), COMP:1575 (`window=null,gpu=null`: HUD window destroyed) | a window started presenting GPU frames (HUD follows the latest) |
| `onGameFrame()` :83 | `()V` | COMP:1494 (in `surface_commit`) | one GPU frame per commit of the HUD window; Java keeps a smoothed interval (`recentFrameIntervalMs`, WC:75-94) |
| `onGameProgram(int pid, String program)` *optional* :105 | `(ILjava/lang/String;)V` | COMP:1043 | right after onGameSurface: client pid + exe name ("" when /proc gave none) |
| `onGameApi(String api)` *optional* :98 | `(Ljava/lang/String;)V` | COMP:1041, 2240 | API name from banner_desktop_v1.set_api ("dxvk-d3d11", "vkd3d", "vulkan", ...; "" unknown) |
| `onPointerLock(boolean locked, int x, int y)` :125 | `(ZII)V` | COMP:3624 (`sync_lock_notify`) | lock started (app switches to deltas = scene input type 6) / ended (x,y = pointer in scene coords) |
| `onClipboardText(byte[] utf8)` :142 | `([B)V` | wl_clipboard.c:232 via `banner_on_clipboard_text` JNI:175 | guest copied text |
| `onClipboardRequest()` *optional* :159 | `()V` | wl_clipboard.c:199 via JNI:188 | guest pastes the "pending" Android text; Java must answer `nativeSetClipboardText`; with no listener Java answers with an empty array itself (WC:162) |
| `onTextInput(boolean enabled, String program, int x, int y, int w, int h)` :179 | `(ZLjava/lang/String;IIII)V` | wl_text_input.c:92, :141 via JNI:209 | a program started/stopped accepting IME text; caret rect in scene px (all 0 = unknown) |
| `onBringToFront(String exe, long hwnd)` *optional* :328 | `(Ljava/lang/String;J)V` | COMP:3543 (`activate_window`) | compositor focused a window by itself and `g_auto_activate == BRING_TO_FRONT`: exe lower-case, hwnd 0 = unknown; Java only queues (winhandler.exe) |

Thread attachment: all upcalls except the first-frame one use `thread_env()` (JNI:108-120): a `__thread` JNIEnv; the compositor thread attaches once and stays attached; `comp_thread` detaches at exit (JNI:243-244).

Java call sites with arguments and threads (J2), and where each setting comes from (J4):

### J2. Native method declarations (all in `WC`, all `static`, implemented in libbannerwayland.so)

C symbols are `Java_com_winlator_star_wayland_WaylandCompositor_<name>` in `JNI` (59) and `FGJNI` (8); Java decl set == C export set (67 each, compared by name). No `RegisterNatives` (`JNI_OnLoad` only caches callbacks, `JNI:57-87`). minifyEnabled is false for both build types (`app/build.gradle:129,133`), so names are not obfuscated.

Thread names used below: **UI** = Android main thread; **CB** = callback/drawer lambdas from Compose (main thread); **launch** = the `Executors.newSingleThreadExecutor()` launch worker (`XSDA:3782`); **comp** = native "wl-compositor" thread (`JNI:229`).

#### Session / surface / log
| Java signature (WC line) | C impl | Call sites → args, thread |
|---|---|---|
| `public static native void nativeStart(String xdgRuntimeDir)` (211) | JNI:267 | **none** (headless bring-up only) |
| `public static native void nativeSetSessionLogDir(String dir)` (215) | JNI:303 | `XSDA:17743` via `setWaylandSessionLogDir()` (`XSDA:17738-17748`), arg = `LogLocation.resolveWaylandLogDir(this, gameName)` abs path (`core/LogLocation.java:119-128` = `<game log dir>/wayland`) or null; called inside first `surfaceCreated` right before start (`XSDA:11597`), UI |
| `public static native void nativeStartWithSurface(Surface surface, String xdgRuntimeDir, String driverPath, String libraryName, String nativeLibDir)` (221-223) | JNI:284 | `XSDA:11598-11599`: `h.getSurface()`, `getFilesDir()/.wayland-rt`, adrenotools driver dir (`files/contents/adrenotools/<id>/`, `contents/AdrenotoolsManager.java:105-107`) or null, `meta.json` libraryName or null, `getApplicationInfo().nativeLibraryDir`; first `surfaceCreated` of the session's SurfaceHolder.Callback, UI. Also `WaylandDisplayActivity.kt:55-58` (unused activity). |
| `public static native void nativeSetSurface(Surface surface)` (226) | JNI:678 | `XSDA:11602` (later `surfaceCreated`, new Surface), `XSDA:11610` (`surfaceDestroyed`, null), UI; `WaylandDisplayActivity.kt:61,70` |
| `public static native void nativeVsync(long frameTimeNanos)` (237) | JNI:356 | `XSDA:11670-11676` Choreographer `doFrame(frameTimeNanos)` every frame while `waylandVsyncRunning` (set in `startWaylandVsync`, `XSDA:11678-11682`, started right after start at `XSDA:11600`; cleared in onDestroy `XSDA:8336`), UI |
| `public static native void nativeResetFirstFrame()` (250) | JNI:387 | `XSDA:11839` Linux (gamescope) Steam restart, `runOnUiThread` from thread "LinuxLoadingScreen", UI |
| `public static native void nativeLogDisplay(String message)` (351) | JNI:511 | `XSDA:11052` `reportHdrCapability` (DisplayHdrInfo.logLine + " [why]"), UI/main-looper display listener |
| `public static native void nativeLogPerf(String message)` (354) | JNI:520 | `XSDA:19311` (`assignWaylandTaskAffinity`, UI via runOnUiThread), `XSDA:19337` (`detectBigCoreCpuListLogged`, thread of callers `XSDA:3353,17775,19356` — UNCLEAR) |
| `public static native void nativeLogColor(String message)` (399) | JNI:581 | `XSDA:9780` (`applyWaylandHdrEnv`, launch), `XSDA:10962,10970,10974` (`applyScreenHdrHeadroom`, main looper) |
| `public static native void nativeLog(String area, String message)` (405) | JNI:590 | `XSDA:9813` `logSessionLine(area,line)` (many callers incl. launch worker), `WTI:245` area "keyboard" (UI) |

#### Output / presentation settings
| Java signature (WC line) | C | Call sites |
|---|---|---|
| `nativeSetHideShell(boolean hide)` (241) | JNI:362 | `XSDA:13884` `true` when launched from a shortcut, in setupUI before `startWaylandCompositor` (`XSDA:13892`), UI |
| `nativeSetOutputRefreshRate(float hz)` (246) | JNI:446 | `XSDA:11305` `currentDisplayRefreshHz()` (highest panel mode, `XSDA:5049-5062`), UI, before start |
| `nativeSetOutputSize(int width, int height)` (358) | JNI:452 | `XSDA:11309-11310` `xServer.screenInfo.width/height` (container screen size), UI, before start |
| `nativeSetScaleMode(int fullscreenMode, int screenAlignment)` (455) | JNI:460 | `XSDA:14220` setupUI resolved values; `XSDA:14285` `applyFullscreenMode`; `XSDA:14304` `applyScreenAlignment` (drawer), UI |
| `nativeSetZeroCopy(boolean on)` (261) | JNI:371 | `XSDA:11545` launch value (UI, before start); `XSDA:10614` drawer live toggle (CB) |
| `nativeZeroCopyFrames()` → int (266) | JNI:393 | `XSDA:10687` poll lambda, called every 1 s from Compose `LaunchedEffect` (`ui/XServerDrawer.kt:1750-1755`, `ui/deck/LabInGameEffects.kt:705-711`), main |
| `nativeZeroCopyLastFrameAgeMs()` → int (272) | JNI:381 | `XSDA:10688` same poll; live if `0 <= age < 1500` (`XSDA:10689`) |
| `nativeSetUbwc(boolean on)` (279) | JNI:401 | `XSDA:11557` `!FALSE.equals(adapterCfg.ubwc)`, UI, before start |
| `nativeSetAsyncCopy(boolean on)` (285) | JNI:411 | `XSDA:11562` `!FALSE.equals(adapterCfg.asyncCopy)`, UI, before start |
| `nativeSetZeroCopyClientFence(boolean on)` (292) | JNI:748 | `XSDA:11567` `!FALSE.equals(adapterCfg.clientFence)`, UI, before start |
| `nativeSetAutoActivate(int mode)` (309) | JNI:420 | `XSDA:11579` from `BANNER_WAYLAND_AUTO_ACTIVATE` (OFF if gamescopeMode or 0/false/off; CLICK if "click"; else BRING_TO_FRONT) `XSDA:11573-11578`, UI |
| `nativeSetNoRenderNode(boolean on)` (336) | JNI:429 | `XSDA:11587` `BANNER_WAYLAND_NO_RENDER_NODE` 1/true/on, UI |
| `nativeSetLayerFrameRate(float hz)` (345) | JNI:439 | `XSDA:18643` `routeVrrVote(vrrRate)` (from `applyVrr`, and `routeVrrVote(0f)` at `XSDA:6045` and onStop `XSDA:8465`), UI |
| `nativeSetFpsLimit(int fps)` (491) | JNI:671 | `XSDA:18558` `Math.round(pacedLimitWithSlack(fps))` in `applyFpsLimit` (`XSDA:18535`); skipped when yserver hosted (`XSDA:18554-18556`); callers: drawer `onFpsLimitChange` (`XSDA:2799-2803`), `reapplyFpsLimit` (`XSDA:18525-18530`, many FG callers); launch-time caller not traced (UNCLEAR), UI |
| `nativeCursorSnapshot(int[] out)` → int, private (543) | JNI:329 | via `cursorSnapshot` from `waylandSyncGuestCursor` (`XSDA:2022-2045`), buffer `int[CURSOR_BUF_INTS]` (`XSDA:2015-2016`); called from `waylandCursorPoke`, UI |

#### Input
| Java signature (WC line) | C | Call sites |
|---|---|---|
| `nativeSendPointer(int action, int x, int y)` (230) | JNI:312 | `XSDA:11712` `updateWaylandCursor` (0 press/1 motion/2 release, output space ×1920/×1080 of view px); from the SurfaceView touch listener (UI). See J5 reachability note. |
| `nativeSendTouch(int action, int id, int x, int y)`, private (560) | JNI:320 | via `sendTouch`: `XSDA:11349-11350` (CANCEL before new gesture), `XSDA:11371-11372` (CANCEL), `XSDA:11701` `waylandSendFinger` (DOWN/MOVE/UP, pointer id, output space), UI |
| `nativeSendKey(int evdev, int state)` (233) | JNI:342 | `XSDA:16272-16277` dispatchKeyEvent (UI); `XSDA:11299` X InputSink `onKey` (X keycode−8, `xserver/XServer.java:233-236`; caller thread UNCLEAR); `core/GuestWaylandTyper.java:168,172` ("guest-keys" thread) |
| `nativeSendSceneInput(int type, int a, int b)` (496) | JNI:349 | `XSDA:11271` (type 2 move), `XSDA:11290-11294` (3 buttons 0x110/0x111/0x112, 4 wheel ±1) from X InputSink; `winhandler/WinHandler.java:684-695` (via `sendPointerDelta` type 6 ×256, buttons, wheel `-round(delta/120)`); thread = caller of `XServer.inject*` / `WinHandler.mouseEvent` (UI for touch; others UNCLEAR) |
| `nativeSetClipboardText(byte[] utf8)`, private (204) | JNI:704 | `WCS:81` (main, posted), fallback `WC:162` (comp thread, empty array when no listener) |
| `nativeSetClipboardPending()`, private (205) | JNI:713 | `WCS:74` from `refresh()` (start `XSDA:11618`, onResume `XSDA:4002`, onWindowFocusChanged `XSDA:9254`, primary-clip listener), main |
| `nativeTextInputCommit(byte[] utf8)`, private (206) | JNI:719 | `WTI:294, 316` (InputConnection, main), `core/GuestWaylandTyper.java:134` ("guest-keys") |
| `nativeTextInputPreedit(byte[] utf8, int cursorBegin, int cursorEnd)`, private (207) | JNI:728 | `WC:199` passes `cursor, cursor`; callers `WTI:303` (text, -1) and `WTI:318` ("", 0), main |
| `nativeTextInputDelete(int before, int after)`, private (208) | JNI:738 | `WTI:333`, main |

#### HDR10 output
| Java signature (WC line) | C | Call sites |
|---|---|---|
| `nativeSetHdrRequest(int mode, String source, boolean dxvkHdr, boolean zeroCopyForced)` (373) | JNI:530 | `XSDA:11540-11541` (mode from `resolvedWaylandHdrMode` `XSDA:9690-9702`, source from `waylandHdrSource` `XSDA:9705-9715`), UI, before start |
| `nativeSetHdrDisplay(int displayId, String name, String formats, boolean hdr10, float maxLuminance, float maxAverageLuminance, float minLuminance, boolean hdrSdrRatioAvailable, float hdrSdrRatio, int apiLevel)` (377-379) | JNI:539 | `XSDA:10588-10590` `pushWaylandHdrDisplay` — at launch `XSDA:11534` and on display change `XSDA:11053`; apiLevel = `Build.VERSION.SDK_INT` |
| `nativeSetHdrHighestRatio(float ratio)` (439) | JNI:626 | `XSDA:10591` (same function) |
| `nativeSetHdrSdrWhite(float nits)` (409) | JNI:599 | `XSDA:11526-11527` only if HDR possible and env `BANNER_WAYLAND_HDR_SDR_NITS` set |
| `nativeHdrSdrRatioSample(float ratio, boolean listener)` (383) | JNI:550 | `XSDA:10808` (1 s sampler, false), `XSDA:10845` (display ratio listener, true), main looper |
| `nativeHdrGateState()` → int (389) | JNI:563 | `XSDA:10783` sampler (-1 undecided / 0 closed → sampler stops / 1 open) |
| `nativeHdrState()` → int (427) | JNI:651 | `XSDA:10816` sampler |
| `nativeHdrToneMappedOnScreen()` → boolean (421) | JNI:657 | `XSDA:10818` sampler |
| `nativeHdrEnvSample(int thermalStatus, float thermalHeadroom, int brightness, int brightnessMode)` (434-435) | JNI:618 | `XSDA:11007` `pushHdrEvidence` (sampler, thermal listener, brightness observer; main looper) |
| `nativeHdrScreenHeadroom()` → float (443) | JNI:632 | `XSDA:10932` `applyScreenHdrHeadroom` (sampler) |
| `nativeHdrScreenHeadroomWhy()` → String (446) | JNI:637 | `XSDA:10969` |
| `nativeHdrNoteHeadroomRequest(float ratio)` (449) | JNI:645 | `XSDA:10961` (-1), `XSDA:10967` (applied value) |
| `nativeSetHdrOutput(boolean on)` (415) | JNI:606 | `XSDA:10673` drawer toggle (CB) |
| `nativeHdrSessionEnd()` (392) | JNI:569 | `XSDA:6140` in `exit()` (UI), `XSDA:10759` in `stopHdrCapabilityReport` from onDestroy `XSDA:8374` |
| `nativeHdrLastFrameAgeMs()` → int (386) | JNI:557 | **no Java caller** |
| `nativeHdrOnScreen()` → boolean (396) | JNI:575 | **no Java caller** |
| `nativeHdrOutput()` → boolean (418) | JNI:612 | **no Java caller** |

#### Screen effects
| Java signature (WC line) | C | Call sites (all UI/CB) |
|---|---|---|
| `nativeSetUpscaler(int mode)` (466) | JNI:471 | `XSDA:14564` (launch seed), `XSDA:14582` (drawer) |
| `nativeSetUpscaleSharpness(int sharpness)` (469) | JNI:477 | `XSDA:14565`, `XSDA:14587` |
| `nativeSetCas(boolean enabled, int sharpness)` (472) | JNI:483 | `XSDA:14566`, `XSDA:14591` |
| `nativeSetHdr(boolean enabled)` (475) | JNI:489 | `XSDA:14567`, `XSDA:14597` (fake-HDR effect, not HDR10) |
| `nativeSetDeband(boolean enabled, int strength)` (478) | JNI:495 | `XSDA:14568`, `XSDA:14601` |
| `nativeSetScreenEffects(float brightness, float contrast, float gamma, float saturation, boolean fxaa, boolean toon, boolean crt, boolean ntsc)` (483-484) | JNI:502 | `XSDA:14569` neutral `(0,0,1,100,false×4)`, `XSDA:14607` drawer |
| `nativeSetLookName(String name)` (487) | JNI:663 | `XSDA:14624-14625` `updateWaylandLookName` (null = Custom) |

#### Frame generation (`FGJNI`)
| Java signature (WC line) | C | Call sites |
|---|---|---|
| `nativeSetFrameGenEngine(int kind)` (506) | FGJNI:10 | `XSDA:4801-4804` in `applyWaylandFrameGen` (`XSDA:4794-4820`) |
| `nativeSetFrameGenArmed(boolean armed, int multiplier)` (510) | FGJNI:16 | `XSDA:4816` `(multiplier>=2, multiplier)` |
| `nativeSetLsfgCachePath(String path)` (513) | FGJNI:23 | `XSDA:4806-4807` `LsfgNative.cacheFile(this)` = `files/lsfg-native/shaders.cache` (`core/LsfgNative.java:59-61`) |
| `nativeSetFrameGenTuning(float flowScale, float refreshHz)` (516) | FGJNI:32 | `XSDA:4815` `(flowScale, currentDisplayRefreshHz())` |
| `nativeSetWinFgTuning(int model, int perfPreset)` (519) | FGJNI:39 | `XSDA:4810` WFG `(4, 1)`; `XSDA:4813` Win-FG `(model, 2)` (preset pinned) |
| `nativeFrameGenProblem()` → int (524) | FGJNI:46 | `XSDA:4617, 4684, 4842` (codes = `VulkanRenderer.FG_PROBLEM_*` -1/0/1/2, `renderer/vulkan/VulkanRenderer.java:1009-1010`) |
| `nativeFrameGenCapsReason()` → String (525) | FGJNI:52 | `XSDA:4619, 4686` |
| `nativeFrameGenStats()` → float[] (530) | FGJNI:59 | `XSDA:4853` stats tick (main looper handler `XSDA:4834`); reads `st[1..3]` (`XSDA:4855-4865`) |

`applyWaylandFrameGen` callers: `applyLsfgNative` (`XSDA:4455-4458`), `applyWfgNative` (`XSDA:4726-4729`), `applyWinFgNative` (`XSDA:4751-4754`), drawer toggle Wayland branch (`XSDA:2646-2653`); all main thread (LSFG cache is built on a worker then armed via `runOnUiThread`, `prepareLsfgNative`). Per `WC:499-501`, setters are value stores; called before the compositor thread exists at launch.

#### Driver probe
| `nativeProbeDriver(String libPath)` → String JSON (301) | JNI:758 | `core/WaylandDriverProbe.java:218` on daemon Thread "wayland-driver-probe", joined 5 s; `probe()` itself is called on `Dispatchers.IO` from the editors (`ui/screens/ContainerDetailScreen.kt:3389-3392`, `ui/deck/settings/GraphicsSettings.kt:1353-1355`) or from "wayland-driver-probe-async". Runs in the app process **without** a compositor session (refused while one is foreground, `core/WaylandDriverProbe.java:199`). |

#### J2b. Java methods native calls back (all `static void` on `WaylandCompositor`, looked up in `JNI_OnLoad` with `GetStaticMethodID`, `JNI:62-84`)

| Method (WC line) | JNI sig | Native caller | Java does |
|---|---|---|---|
| `onFirstFramePresented()` (31) | `()V` | `banner_on_first_frame` `JNI:92-104` (attaches/detaches itself) | runs `firstFrameListener`; XSDA's posts to UI: dismiss preloader after grace (0 ms gamescope / `LAUNCH_OVERLAY_GRACE_MS`), guarded by `winStarted` (`XSDA:11150-11160`) |
| `onGameSurface(String window, String gpuName)` (61) | `(Ljava/lang/String;Ljava/lang/String;)V` | `JNI:123-132` | HUD bind/unbind, GPU name, pad feed flag (`XSDA:11164-11202`) |
| `onGameFrame()` (83) | `()V` | `JNI:155-160` (every frame of HUD window) | updates `lastFrameNanos/frameIntervalNanos` (`WC:83-91`) then listener: `BannerinWriter.onGameFrame()`, `sessionFps.tick()`, `fpsCounter.tick()`, queue one HUD sample on "wayland-hud-sampler" (`XSDA:11203-11216`) |
| `onGameApi(String api)` (98) | `(Ljava/lang/String;)V` (optional: missing → cleared, `JNI:73-74`) | `JNI:145-152` | `waylandWineApi` for HUD API label (`XSDA:11217-11219`, consumed `XSDA:1446`) |
| `onGameProgram(int pid, String program)` (105) | `(ILjava/lang/String;)V` (optional, `JNI:70-72`) | `JNI:136-143` | `assignWaylandTaskAffinity` on UI unless yserver hosted (`XSDA:11220-11225`, `XSDA:19299-19323`) |
| `onPointerLock(boolean locked, int x, int y)` (125) | `(ZII)V` | `JNI:165-170` | `onWaylandPointerLock` on UI with uptime stamp (`XSDA:11263-11266`, `XSDA:2156-2189`) |
| `onClipboardText(byte[] utf8)` (142) | `([B)V` | `JNI:174-184` | decode UTF-8 → `WCS.onGuestClipboardText` (post main) |
| `onClipboardRequest()` (159) | `()V` (optional, `JNI:77-78`) | `JNI:188-193` | `WCS.onClipboardRequest` (post main → `setClipboardText`); no listener → `nativeSetClipboardText(new byte[0])` on comp thread (`WC:162`) |
| `onTextInput(boolean enabled, String program, int x, int y, int w, int h)` (179) | `(ZLjava/lang/String;IIII)V` | `JNI:210-219` | `WTI.onTextInput` → post main (`WTI:200-208`) |
| `onBringToFront(String exe, long hwnd)` (328) | `(Ljava/lang/String;J)V` (optional, `JNI:81-84`) | `JNI:198-206` (hwnd is uint32 → jlong) | `WinHandler.bringToFront(exe,hwnd)` now + again after 1 s if no newer request (`XSDA:11247-11257`) |

All callbacks except first-frame use a thread-local env that stays attached (`JNI:106-120`); all run on the compositor thread ("Compositor thread" notes `WC:25, 40, 42, 47, 115, 132, 149, 168, 318`).

---

### J4. Settings pushed to native

| Setting | Java source | Native setter | When |
|---|---|---|---|
| Hide explorer shell | shortcut launch (`shortcut != null`) | `nativeSetHideShell(true)` | launch, before start (`XSDA:13882-13885`) |
| Output refresh Hz | `currentDisplayRefreshHz()` = max(highest mode, getRefreshRate) | `nativeSetOutputRefreshRate` | launch (`XSDA:11305`) |
| Output size | `xServer.screenInfo` (container screen size, shortcut override) | `nativeSetOutputSize` | launch (`XSDA:11309-11310`) |
| Fullscreen mode / alignment | shortcut extras `fullscreenMode` (legacy `fullscreenStretched`) / `screenAlignment`, else container (`XSDA:14188-14216`); values `Container.FULLSCREEN_OFF..INTEGER=0..4`, `ALIGN_CENTER/TOP/BOTTOM=0..2` (`container/Container.java:149-160`) | `nativeSetScaleMode` | launch + live drawer (`XSDA:14220, 14285, 14304`) |
| Zero-copy | `waylandAdapterEffective().zeroCopy` (env `BANNER_WAYLAND_ZERO_COPY` > keys > profile/probe/Adreno 8xx) or forced by HDR (`XSDA:9631-9635, 11508, 11530-11535`) | `nativeSetZeroCopy` | launch + live drawer (`XSDA:11545, 10614`); drawer also writes env as next default (`XSDA:10616-10637`) |
| UBWC | `adapterCfg.ubwc` (default on) | `nativeSetUbwc` | launch only |
| Async copy | `adapterCfg.asyncCopy` (default on) | `nativeSetAsyncCopy` | launch only |
| ZC client fence | `adapterCfg.clientFence` (default on) | `nativeSetZeroCopyClientFence` | launch only (native says "any time", `WC:291`) |
| Auto-activate | env `BANNER_WAYLAND_AUTO_ACTIVATE`; OFF for gamescope | `nativeSetAutoActivate` | launch |
| No render node | env `BANNER_WAYLAND_NO_RENDER_NODE` | `nativeSetNoRenderNode` | launch |
| HDR10 request | env `BANNER_WAYLAND_HDR` (1/true/on, force, else off) > shortcut extra `waylandHdr` > container extra `waylandHdr` (`XSDA:9690-9702`, `display/WaylandHdr.java:83-94`); dxvkHdr = env `DXVK_HDR` on or (possible && unset) (`XSDA:11539`) | `nativeSetHdrRequest` | launch |
| HDR display facts | `DisplayHdrInfo.read(hdrTargetDisplay())` | `nativeSetHdrDisplay` + `nativeSetHdrHighestRatio` | launch + every display change (`XSDA:11534, 11053`) |
| HDR SDR white | env `BANNER_WAYLAND_HDR_SDR_NITS` | `nativeSetHdrSdrWhite` | launch, only if HDR possible |
| HDR output switch | drawer, per session, starts on (`XSDA:10660-10677`) | `nativeSetHdrOutput` | live |
| HDR evidence | PowerManager thermal status/headroom, Settings.System brightness/mode | `nativeHdrEnvSample` | 1 s sampler + listeners while gate open (`XSDA:10777-10850, 10991-11008`) |
| HDR ratio | `Display.getHdrSdrRatio` | `nativeHdrSdrRatioSample` | 1 s sampler + display listener |
| HDR screen headroom | native → Java applies `SurfaceView.setDesiredHdrHeadroom` (API 35, reflection) | `nativeHdrNoteHeadroomRequest` (report back) | sampler (`XSDA:10930-10980`) |
| Upscaler mode | shortcut/container extra `scalingMode` (0..8), default 2 if `rendererFilterMode==2` else 1 (`XSDA:14332-14342`) | `nativeSetUpscaler` | launch + live |
| Upscale sharpness | extra `upscaleSharpness` (75) | `nativeSetUpscaleSharpness` | launch + live |
| CAS | extras `casEnabled` (false), `casSharpness` (60) | `nativeSetCas` | launch + live |
| Fake HDR effect | extra `hdrEnabled` (false) | `nativeSetHdr` | launch + live |
| Deband | extras `debandEnabled` (false), `debandStrength` (100) | `nativeSetDeband` | launch + live |
| Colour grade/FXAA/Toon/CRT/NTSC | launch neutral (0,0,1.0,100,false…); drawer values not persisted by this path (`XSDA:14569, 14606-14609`) | `nativeSetScreenEffects` | launch + live |
| Look name | `ScreenEffectLooks.indexOfMatch(...)` | `nativeSetLookName` | after each effect change (`XSDA:14617-14626`) |
| FPS limit | drawer `fpsLimiterEnabled/fpsLimit` → `applyFpsLimit` → `pacedLimitWithSlack`, 0 while lsfg-vk governs | `nativeSetFpsLimit(round)` | launch + live; not used for yserver (`XSDA:18535-18562`) |
| VRR / layer frame rate | `applyVrr` policy (`XSDA:18566-18614`, method at `XSDA:18576`) | `nativeSetLayerFrameRate` | live; 0 on onStop/FG reset (`XSDA:18638-18648`) |
| Frame gen engine/arm/tuning | `resolvedFrameGenEngine()` ("lsfg-native" → 0, "wfg" → 2, else 1), multiplier, flow, model; panel Hz | `nativeSetFrameGenEngine/Armed/Tuning`, `nativeSetLsfgCachePath`, `nativeSetWinFgTuning` | launch (armed OFF) + live drawer/engine switch (`XSDA:4794-4820, 2646-2653`) |
| Session log dir | `<game log dir>/wayland` | `nativeSetSessionLogDir` | before start (`XSDA:17738-17748`) |
| Rotation | — | none (no Java setter; UNCLEAR whether native needs one) | — |
| Cursor | no setter; Java polls `nativeCursorSnapshot` and draws its own overlay ImageView (`XSDA:2022-2045, 2060-2077`) | — | — |
| Present mode, GL safe mode (`GALLIUM_THREAD`), KGSL shim, modifiers, subgroups | guest env only (J3) | — | launch |

---


## 3. Wayland globals and per-protocol behaviour

### 3.1 Globals offered (all created once in `banner_wayland_run`, before `wl_display_run`)

| Interface | Version | Created at | Bind handler | Notes |
|---|---|---|---|---|
| `wl_compositor` | 6 | COMP:4607 | `bind_compositor` :1667 | |
| `wl_subcompositor` | 1 | :4608 | `bind_subcompositor` :1756 | |
| `wp_viewporter` | 1 | :4609 | `bind_viewporter` :1809 | |
| `wl_shm` | libwayland default | :4610 `wl_display_init_shm` | libwayland | no `wl_display_add_shm_format` anywhere -> only the two mandatory formats ARGB8888 / XRGB8888 |
| `wl_output` | 4 | :4612 | `bind_output` :2571 | "libdecor binds wl_output at 4; a lower version is a protocol error for the client" (:4611) |
| `xdg_wm_base` | 3 | :4613 | `bind_xdg_wm_base` :2183 | v3 needed for `xdg_popup.reposition` (CachyOS winewayland, :1899-1901) |
| `zwp_linux_dmabuf_v1` | 4 | :4614 | `bind_dmabuf` :2552 | |
| `wl_seat` | 9 | :4616 | `bind_seat` :3316 | "gamescope's Wayland backend refuses a seat older than 8" (:4615) |
| `banner_desktop_v1` (private) | 2 | :4617 | `bind_desktop` :2249 | |
| `wp_presentation` | 2 | :4618 | `bind_presentation` :1163 | |
| `zwp_pointer_constraints_v1` | 1 | :4619 | `bind_pointer_constraints` :3868 | |
| `zwp_relative_pointer_manager_v1` | 1 | :4620 | `bind_relative_pointer_manager` :3904 | |
| `wl_data_device_manager` | 3 | wl_clipboard.c:622 | (see §3.9) | via `banner_ext_init` (COMP:4621) |
| `zwlr_data_control_manager_v1` | 1 | wl_clipboard.c:623 | | |
| `ext_data_control_manager_v1` | 1 | wl_clipboard.c:624 | | |
| `zwp_text_input_manager_v3` | 1 | wl_text_input.c:277 | | |
| `xdg_toplevel_icon_manager_v1` | 1 | wl_toplevel_icon.c:35 | | |
| `banner_ahb_v1` (private) | 3 | ahb_swapchain.c:494 | `bind_ahb` | via `ahb_swapchain_init` (COMP:4622); created only when `sc_layer_available()` and its release pipe could be made (P7.3) |
| `wp_color_manager_v1` | 1 | wl_color_mgmt.c:1276 | `bind_cm` | via `banner_color_init` (COMP:4625); created only when the HDR gate is open (R1.1) |

No global is ever destroyed; there is no shutdown path (no `wl_display_terminate` in the tree; `wl_display_destroy` at COMP:4652 is only reached if `wl_display_run` returns).

Resources created with a fixed version regardless of the parent: `wl_region` v1 (COMP:1658), `wl_callback` v1 (:1368), `wl_buffer` v1 from dmabuf params (:2290).

### 3.2 Client bookkeeping

- `on_client_created` (COMP:218-246): per client `struct client_info` (:179-195) with pid from `wl_client_get_credentials`; name = basename of argv[0] from `/proc/<pid>/cmdline` (splits at `\` and `/`, so a Wine program shows as its Windows exe name, :230-237), else `"pid %d"`. `refresh_paced = !strncmp(name, "gamescope", 9)` (:240). Logs `program  connected over Wayland: %s (pid %d)` (:245) / `disconnected: %s (pid %d)` (:211); destroy also calls `banner_color_client_gone` (:212).
- Flags per client: `asked_feedback` (called get_default_feedback, :2542), `dmabuf_buffers` count (:2299), `shm_frames` (shm commits after asking feedback, :963), `declares_opaque` (ever called set_opaque_region, :1392), `shm_gl_said` (one-shot OpenGL-fell-to-software warning, :4479-4487: asked feedback, 0 dmabuf buffers, >= 150 shm frames).

### 3.3 wl_surface (COMP:1087-1605)

State (`struct surface`, :252-325): roles `ROLE_NONE, ROLE_TOPLEVEL, ROLE_SUBSURFACE, ROLE_DESKTOP, ROLE_CURSOR, ROLE_POPUP` (:250).
- `attach` (:1090): stores pending buffer + destroy listener; x,y ignored.
- `damage`, `damage_buffer`, `set_buffer_transform`, `set_buffer_scale`, `offset`, `set_input_region`: **no-ops** (:1102, :1512-1516, :1394). Every commit is treated as full damage; transform/scale are not applied.
- `frame` (:1366): callback queued to `pending_frames`, moved to `frames` on commit; fired (`wl_callback_send_done` with CLOCK_MONOTONIC ms, :926-936) **when a scene is submitted** (`fire_all_frames`, :3133), not when the GPU finishes, and also by `pace_without_output` (:2717-2724) while there is no window.
- `set_opaque_region` (:1379): only an **exact single rectangle** region is kept (`struct region`, bounding box + `exact` flag, :1375, region_add :1610-1626, subtract marks inexact :1627-1631); applied on commit (:1433-1436).
- `commit` (:1417-1511), in this order:
  1. viewport src/dst pending -> current (`src_set = src.w > 0`, `dst_set = dst.w > 0`);
  2. opaque region;
  3. pending buffer: discard previous presentation feedback (:1444); then by role: CURSOR -> snapshot shm for the app (§6.5), release at once; NONE -> keep a <=128x128 shm image in `g_pre_px` (cursor pre-image quirk), release at once; dmabuf -> `take_dmabuf`; shm -> `drop_dmabuf(s,1)` + `take_shm` (copy + **immediate release**, :939-964); NULL buffer -> `has_content = 0`;
  4. desktop surface: `desktop_drop_stale_viewport` (:1404-1415, see §7);
  5. subsurface pending positions of its children applied (:1479-1485);
  6. frames and feedback lists moved to current;
  7. HUD frame counter -> `banner_on_game_frame()` once per commit of the HUD window (:1492-1495);
  8. `constraints_surface_commit` (pointer hint / confine region), `banner_color_commit` (colour-management state);
  9. xdg_surface pending window geometry -> current;
  10. TOPLEVEL: `map_toplevel` if it has content else `unmap_toplevel`; POPUP: `popup_commit`;
  11. `schedule_render()`.
- Subsurface "synchronized" mode is NOT implemented as caching: a subsurface's own commit applies immediately; only its *position* waits for the parent commit. `sub_sync` is used only to fold a sync subsurface into its parent for the HUD counter (`hud_window`, :974-977).
- Surface destroy (:1539-1605): clears every focus/hover/finger/grab pointing at it, desktop fallback to another live desktop surface (newest first, :1561-1574), HUD reset (`onGameSurface(null,null)`), constraints/popups, releases dmabuf at once (`drop_dmabuf(s,0)`), `ahb_swapchain_surface_gone`, destroys pending/current frame callbacks **without** sending done, discards feedback, NULLs user_data of viewport/subsurface/xdg objects.

Buffer content handling:
- `take_dmabuf` (:986-1067): new buffer -> `drop_dmabuf(s, 1)` of the old one (paced release), ref the new one. Import once per `dmabuf_buffer` (reused for every frame): if `vkp_gralloc_import()` (compositor's driver is the Qualcomm System driver) and the game attached an AHB -> `vkp_image_import_ahb`, else `vkp_image_from_dmabuf(fd[0], format, modifier, w, h, stride[0], offset[0])` (only plane 0 is used). With zero-copy on, `sc_layer_probe_dmabuf_fd(fd[0])` after a successful import (:1002). Import failure is remembered (`import_failed`) and logged `%s import failed (%dx%d fmt=0x%08x mod=0x%llx)`. Alpha = `(format & 0xff) == 'A'` (:1012).
- `drop_dmabuf(s, paced)` (:891-909): order of release decisions: (a) `ahb_swapchain_defer_release` (buffer is on the zero-copy layer: released when SurfaceFlinger lets go), else (b) a copy-path frame still reads it -> `defer_release` (released when that frame retires), else (c) paced -> `release_buffer` (FPS limiter cadence), else immediate `wl_buffer_send_release`.
- `dmabuf_buffer` refcount (:689-725): 1 for the wl_buffer resource + 1 per surface showing it + 1 per in-flight frame reading it. A client destroying the wl_buffer of the image on screen keeps the image until the next commit (`on_dmabuf_destroyed`, :913-917; comment :698-701).

### 3.4 wl_subcompositor / wl_subsurface (COMP:1675-1759)

- `get_subsurface`: role SUBSURFACE, parent set, `sub_sync = 1`, position 0,0, inserted **on top** of the parent's children (:1742-1750). Invalid (NULL or self parent) silently ignored (no protocol error).
- `set_position` pending until the parent commits. `place_above/below`: relative to the parent (`below_parent` flag) or to a sibling (:1683-1698). Drawing order (add_tree, :2673-2681): children with `below_parent` first, then the surface, then the rest; depth limit 8.
- `set_sync/set_desync` only flip `sub_sync`. Subsurface destroy: role -> NONE, content dropped (paced), redraw (:1723-1732).

### 3.5 wp_viewporter (COMP:1765-1812)

`set_source` (wl_fixed; -1 = unset) and `set_destination` are double-buffered to commit. Viewport destroy resets both to unset on the next commit (:1788-1794). No `bad_value`/`out_of_buffer` errors are posted. Effective surface size (`surface_size`, :742-746): destination if set, else source size (rounded), else buffer size. "winewayland crops window buffers to the window size and scales swapchains to the client area with viewports" (:1761-1763).

### 3.6 xdg-shell (COMP:1814-2186)

- `xdg_wm_base`: `create_positioner`, `get_xdg_surface`, `pong` no-op; **no ping is ever sent**.
- `get_toplevel` (:1888-1897): role TOPLEVEL, sends a configure **immediately**: `xdg_toplevel.configure(0, 0, states)` with states `[ACTIVATED]` plus `FULLSCREEN` when the client asked, then `xdg_surface.configure(next_serial)` (:1835-1847). Size 0x0 = client chooses. "gamescope waits for the fullscreen state before it drops its libdecor frame, and never draws until it arrives" (:1833-1834).
- `set_fullscreen` / `unset_fullscreen` toggle the flag and re-send configure (:1848-1860). `set_maximized`, `unset_maximized`, `set_minimized`, `set_min/max_size`, `move`, `resize`, `show_window_menu`, `set_app_id`, `set_parent`: no-ops. `set_title` stored for the log. No `close`, `configure_bounds` or `wm_capabilities` events are sent. `ack_configure` serial stored (popup reposition only).
- Mapping: a toplevel is mapped on the first commit with content, unmapped by a NULL-buffer commit (:1504-1506). New windows go on top, then the stored Windows z-order is re-applied (`map_toplevel` :840-854) and `focus_new_window` runs (§6.6).
- `set_window_geometry` double-buffered; only popup placement reads it (:2135-2141, :806-811).
- Popups (:1899-2134): positioner fully stored; size <=0 / negative anchor rect / anchor or gravity out of range -> `XDG_POSITIONER_ERROR_INVALID_INPUT` (:1915-1949). Placement = anchor point on anchor rect + gravity + offset (`place_axis` :2004-2008), then per axis flip (if that fits) and slide against the **scene** bounds `[0, g_scene_w/h)`; resize adjustment not done (:2010-2043). `get_popup` sends `xdg_popup.configure(x,y,w,h)` + `xdg_surface.configure` at once (:2114-2134); NULL parent allowed. `reposition` sends `repositioned(token)` + configure, applied when the client acks that serial and commits (:2087-2096, :2074-2082). `grab` accepted but nothing grabbed (:2085-2086). A popup's parent going away dismisses it with `popup_done` (and its own popups first, :2052-2072). Popups are kept in `g_toplevels` directly above their parent (`restack_popups` :778-804) and take no keyboard focus (:856-871).

### 3.7 banner_desktop_v1 (private, v2)

Global v2 at COMP:4617; contract, implementation and effects on the scene in R6 (below). Summary: `set_desktop` marks the Windows virtual desktop surface (scene size, drawn first, receives all pointer input), `set_window(surface, hwnd, x, y)` places a toplevel in desktop coordinates (unplaced toplevels are not drawn while a desktop exists, :2961), `set_zorder(hwnds, top first)` restacks, v2 `set_api` names the graphics API for the HUD (`onGameApi`).

### 3.8 wl_seat, wl_pointer, wl_keyboard, wl_touch (COMP:3192-3346)

- Capabilities always `POINTER | KEYBOARD | TOUCH`; name `"bannerlator-seat"` (v2+) (:3319-3321).
- Up to 32 objects each of wl_pointer / wl_keyboard / wl_touch across all clients (`MAX_PTRS`, :541-547); extra objects are created but never receive events. Every delivery walks **all** objects of the target client (gamescope binds a second set on its own thread, :3335-3346).
- **Keymap**: on `get_keyboard`, the file `$XDG_RUNTIME_DIR/keymap.xkb` (the app copies its asset `wayland/keymap.xkb` there before start, J3) is opened and its fd sent with `WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1` and its size (:3282-3295); missing file -> logcat `keymap open failed: %s`, no keymap sent. `repeat_info(25, 500)` for v4+ (:3296-3297). Then `focus_topmost_if_unfocused("its keyboard arrived after the window")`.
- `wl_keyboard.enter` carries an empty keys array, followed by `modifiers(serial, depressed, 0, locked, 0)` (:3465-3473). Modifier state tracked by evdev code (`mods_key` :3438-3452): L/R Shift 42/54 -> bit 0, L/R Ctrl 29/97 -> bit 2, L/R Alt 56/100 -> bit 3, L/R Meta 125/126 -> bit 6 (depressed); Caps Lock 58 toggles locked bit 1 on press. A `modifiers` event follows every key that changed them (:4304-4306). "a nested wlroots compositor takes them from wl_keyboard.modifiers alone, and without it Shift never reaches its programs" (:3423-3426).
- `wl_pointer.set_cursor` -> cursor snapshot for the app overlay; the compositor **never composites the cursor** (:549-555). See §6.5.
- `release` requests destroy the resource. No `wl_pointer.axis_source/axis_stop`, no touch shape/orientation.

### 3.9 zwp_linux_dmabuf_v1 (v4) — COMP:2254-2567

- **Format table** (built lazily at the first bind or first feedback request, `dmabuf_build_formats` :2364-2408): rows `AR24, XR24, AB24, XB24` (+ `AB30, XB30` only when the HDR gate is open; `g_dmabuf_nfmt` 4 or 6, :2353-2360). Per row the modifiers are: `LINEAR` first, then up to 2 modifiers the compositor's own driver can import for that format (`vkp_dmabuf_modifiers`, §4), skipping LINEAR and skipping `VKP_MOD_QCOM_COMPRESSED` when `g_ubwc == 0`, then `INVALID` last (:2369-2382). Max 4 modifiers per row (`DMABUF_NMOD`). Logged: `dmabuf  formats: AR24 linear+qcom_compressed, ...` (:2391-2392), and when UBWC is wanted but not importable `the compositor's driver (%s) reports no importable qcom_compressed layout: game swapchains stay linear` (:2393-2395).
- **Feedback** (v4; `dmabuf_build_feedback` :2458-2496): one sealed read-only memfd `"banner-dmabuf-formats"` of 16-byte entries `{u32 format, u32 pad, u64 modifier}` (every pair except INVALID), seals `SEAL|SHRINK|GROW|WRITE`. `main_device` = st_rdev of the first char device among `/dev/dri/renderD128`, `/dev/dri/renderD129`, `/dev/dri/card0`, else 0 (also 0 with `g_no_render_node`) (:2449-2456). Sent per feedback object: `format_table(fd, size)`, `main_device`, ONE tranche: `tranche_target_device` = same dev, `tranche_formats` = all indices 0..n-1, `tranche_flags(0)`, `tranche_done`, `done` (:2499-2522). Per-surface feedback = the default one (:2547-2550). Logs `feedback ready: %d format/modifier pairs, main device %u:%u` and, with no node, the OpenGL/layer-versionCode-9 warning (:2487-2495).
- **Bind** (:2552-2567): version >= 4 sends nothing (client must ask for feedback); v1-3 get `format` per row and, for v3, `modifier` per (row, modifier) incl. INVALID.
- **Params**: `add` keeps up to 4 planes (plane >= 4: fd closed, no error), modifier from hi/lo per plane (:2261-2271). `create` -> `created(wl_buffer)` or `failed`; `create_immed` makes the buffer with the given id (no failure event) (:2302-2311). No validation of width/height/format/flags/plane count; `flags` ignored; the buffer's modifier is plane 0's (:2282). The fds are owned by the `dmabuf_buffer` and closed when its refcount hits 0 (:715-725). Import happens on first commit (§3.3), not at create.

### 3.10 wp_presentation (v2) — COMP:1108-1168

- `clock_id` = `CLOCK_MONOTONIC` at bind (:1167).
- `feedback(surface)` objects queue on the surface's pending list -> current list at commit. A newer attach discards the older content's feedback (:1444). A NULL surface user_data -> immediately `discarded`.
- `presented(tv_sec_hi, tv_sec_lo, tv_nsec, refresh, seq_hi=0, seq_lo=0, flags=VSYNC)` (:1130-1146). **Time**: copy path = `now_ns()` when the frame's GPU fence retires (`banner_frame_retired`, :1248-1265); layer/zero-copy path and synchronous mode = submit time `t` in `render_scene` (:3118, 3130). **refresh** = nominal interval from `g_output_refresh_mhz` (60 Hz if unset), never the measured one (reason quoted in §7). Surfaces not drawn in a scene get `discarded` (:3131).
- Purpose: "Without it the driver waits for a frame callback (one per refresh) for every frame, which paced games to the screen rate even in mailbox mode" (:1108-1110).

### 3.11 wl_output (v4) — COMP:2571-2587

`geometry(0, 0, 340 mm, 190 mm, SUBPIXEL_UNKNOWN, "Bannerlator", "Wayland", TRANSFORM_NORMAL)`; one `mode(CURRENT|PREFERRED, g_output_w or 1920, g_output_h or 1080, g_output_refresh_mhz or 60000)`; v4: `name "Bannerlator-1"`, `description "Bannerlator display"`; v2+: `scale 1`, `done`. No request implementation is set (`wl_resource_set_implementation(r, NULL, NULL, NULL)`, :2573); what libwayland does if a client sends `wl_output.release` (v3+) on such a resource: UNCLEAR (libwayland source not in the repo). Events are sent once per bind; later setter changes never reach clients already bound.

### 3.12 Pointer constraints + relative pointer (COMP:3566-3934)

- One active constraint at a time (`g_active_constraint`); a newer request ends the older (`replaced by a newer request`). A second constraint for the same surface+pointer -> `ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED` (:3824-3829). Lifetime other than PERSISTENT is treated as ONESHOT (:3837-3838).
- Activation is immediate at creation (no requirement that the pointer is already over the surface); pointer focus moves to the constrained surface so the program receives events itself (:3699-3701); `locked`/`confined` sent; persistent constraints re-activate when pointer focus re-enters their surface (:3720-3729).
- Lock: no `wl_pointer.motion` while held; every delta becomes `relative_motion`. `set_cursor_position_hint` applies on surface commit and moves `g_ptr_x/y` (scene coords) (:3752-3769); on unlock the pointer stays at the hint (:3676-3681). `locked_pointer.set_region` ignored (:3795-3797).
- Confine: pointer clamped to surface rect ∩ region bounding box (`confine_clamp` :3639-3657); `set_region` double-buffered.
- `banner_on_pointer_lock(locked, x, y)` upcall on every lock state change (:3619-3625).
- Relative pointers: one list; `relative_motion(utime_hi, utime_lo, dx, dy, dx_unaccel=dx, dy_unaccel=dy)` sent to every relative pointer of the target client **whether or not locked** (:3918-3934). Logs `pointer  relative pointer created for %s (motion arrives as deltas)` / `released by %s`, lock/confine lines (:3685-3714, :3848).

### R0. Extension protocol globals (summary)

"Compositor thread" = the `wl-compositor` pthread that runs the libwayland event loop (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:222-245`). Protocol glue is pre-generated in `app/src/main/cpp/waylandcomp/generated/` (no wayland-scanner at build time, `app/src/main/cpp/waylandcomp/CMakeLists.txt:2-5`, `app/src/main/cpp/waylandcomp/CMakeLists.txt:22-34`). The generated interface versions are the XML versions: text-input v2, zwlr data-control manager/device v2, ext data-control v1, color-management v1, toplevel-icon v1, banner_desktop v2, banner_ahb v3. Several globals are advertised LOWER than the XML (see each section). libwayland-server refuses requests whose `since` is above the bound version (that is libwayland behaviour, not code in this repo), so the `since="2"` handlers in the C are unreachable.

All globals of this map, in creation order (`app/src/main/cpp/waylandcomp/src/compositor.c:4607-4628`):

| global | version | created at | condition |
|---|---|---|---|
| banner_desktop_v1 | 2 | `app/src/main/cpp/waylandcomp/src/compositor.c:4617` | always |
| wl_data_device_manager | 3 | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:622` | always (via `banner_ext_init`, `app/src/main/cpp/waylandcomp/src/compositor.c:4621`) |
| zwlr_data_control_manager_v1 | 1 | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:623` | always |
| ext_data_control_manager_v1 | 1 | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:624` | always |
| zwp_text_input_manager_v3 | 1 | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:277` | always |
| xdg_toplevel_icon_manager_v1 | 1 | `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:35` | always |
| banner_ahb_v1 | 3 | `app/src/main/cpp/waylandcomp/src/ahb_swapchain.c:494` | only when a display layer is possible (P7.3) |
| wp_color_manager_v1 | 1 | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1276` | only when the HDR gate is open |

Order matters: `banner_ext_init` → `ahb_swapchain_init` → `banner_color_init`; the gate reads `ahb_swapchain_advertised()` and must be decided before any client binds zwp_linux_dmabuf_v1, whose format table it widens (`app/src/main/cpp/waylandcomp/src/compositor.c:4621-4628`, `app/src/main/cpp/waylandcomp/src/compositor.c:2368`).

---

### R1. Colour management (wp_color_manager_v1 in wl_color_mgmt.c)

Design notes: `app/src/main/cpp/waylandcomp/src/banner_color.h:3-32`. Strictness policy (must survive): protocol errors only where a conforming client cannot hit them; everything a conforming client CAN produce is accepted and logged; out-of-range HDR metadata is dropped; a 2nd colour-management object for a surface replaces the first; requests on an inert object are ignored (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:6-12`).

#### R1.1 The gate (decided once per session)
`banner_color_init(display)` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1208-1301`, called from `app/src/main/cpp/waylandcomp/src/compositor.c:4625`. State `g_gate`: -1 undecided, 0 closed, 1 open (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:98`). Inputs come only from JNI (`g_req`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:87-96`; `highest_ratio` starts -1). Checks in this order (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1241-1252`), first failing one closes the gate with that reason in `g_gate_why[320]` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:99`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1255`):
1. `mode == 0` → `"HDR output is off (%s)"` with off_why = `"BANNER_WAYLAND_HDR=0 in the %s overrides the setting"` if `source` contains `"env"`, else `"the HDR output setting is off"` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1239-1242`).
2. `mode == 1 && !display_known` → `"%s but %s"` (asked, disp) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1243-1244`).
3. `mode == 1 && !hdr10` → `"%s but this display cannot show HDR10: %s"` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1245-1246`). Mode 2 (force) skips checks 2 and 3.
4. `!sc_layer_can_tag_hdr()` (ASurfaceControl + `setBufferDataSpace`, `app/src/main/cpp/waylandcomp/src/sc_layer.c:718`) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1247-1249`).
5. `!ahb_swapchain_advertised()` (`app/src/main/cpp/waylandcomp/src/ahb_swapchain.c:304`) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1250-1252`).

"asked" text: mode 2 → `"BANNER_WAYLAND_HDR=force (%s)"`; source contains "env" → `"BANNER_WAYLAND_HDR=1 (%s)"`; else `"HDR output is on (%s)"` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1232-1234`). "disp" text: known → `"\"%s\" (display %d, Android API %d) reports HDR types %s, peak %.0f nits, HDR/SDR ratio %s"` (available/not available); unknown → `"the app could not read the display's HDR capability"` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1224-1228`).

Closed (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1254-1273`): `g_gate=0`; nothing is advertised (no global, no 10-bit dma-buf formats). If mode≠0: CLOSED line, DXVK_HDR warning if `dxvk_hdr`, verdict forced. If mode==0 and (`dxvk_hdr` or display lists HDR10): one "HDR output off" line; otherwise silent.
Open (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1276-1299`): `wl_global_create(display, &wp_color_manager_v1_interface, 1, NULL, bind_cm)`; on failure gate closed, log tag `"error"` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1277-1281`). Then `g_gate=1` and log lines (R7). The gate never changes later; a display change only logs (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:126-136`). `max_avg`/`min_lum` from the gate snapshot are unused there (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1300`).

#### R1.2 Global + bind
- Version 1 (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1276`); bind clamps: `wl_resource_create(..., ver > 1 ? 1 : ver, ...)` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1174`).
- Events sent at bind, in this exact order, then done (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1180-1185`); Mesa reads them in the registry roundtrip and lists `VK_COLOR_SPACE_HDR10_ST2084_EXT` from the bt2020 + st2084_pq pair (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1177-1179`):
  1. `supported_intent(perceptual = 0)`
  2. `supported_feature(parametric = 1)`
  3. `supported_feature(set_mastering_display_primaries = 5)`
  4. `supported_primaries_named(bt2020 = 6)`
  5. `supported_tf_named(st2084_pq = 11)`
  6. `done`
  (enum values: `app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:111`, `app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:128`, `app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:136`, `app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:217`, `app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:353`.)
- NOT advertised: icc_v2_v4, set_primaries, set_tf_power, set_luminances, extended_target_volume, windows_scrgb; no other intent/primaries/TF.
- One bind log line per client (static `last_named`; Mesa re-binds for every surface-format query) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1173`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1186-1192`).

Manager requests (`cm_impl`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1162-1170`):
| request | handler | behaviour |
|---|---|---|
| destroy | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1105` | destroy resource |
| get_output | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1107-1111` | creates wp_color_management_output_v1 (manager's version), user data NULL; the wl_output arg is ignored |
| get_surface | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1113-1136` | see R1.5 |
| get_surface_feedback | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1138-1143` | creates feedback object, user data NULL, not tracked |
| create_icc_creator | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1145-1147` | error `unsupported_feature` "ICC image descriptions are not supported" (no ICC support) |
| create_parametric_creator | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1149-1156` | calloc `struct cm_params` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:709-715`), object at manager's version |
| create_windows_scrgb | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1158-1160` | error `unsupported_feature` "windows_scrgb is not supported" |

Error codes (XML): manager unsupported_feature 0 / surface_exists 1 (`app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:93-95`); surface render_intent 0 / image_description 1 / inert 2 (`app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:668-672`); creator_params incomplete_set 0, already_set 1, unsupported_feature 2, invalid_tf 3, invalid_primaries_named 4, invalid_luminance 5 (`app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:986-996`); image_description not_ready 0 / no_information 1 (`app/src/main/cpp/waylandcomp/protocols/color-management-v1.xml:1349-1351`).

#### R1.3 Parametric creator (wp_image_description_creator_params_v1)
`params_impl` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:947-958`; user data freed on resource destroy (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:959`). `PARAMS_ONCE` = error `already_set` "`<what>` already set" (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:884-891`).
| request | handler | rule |
|---|---|---|
| set_tf_named | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:893-902` | once ("transfer function"); only 11 (st2084_pq) else `invalid_tf` "transfer function %u was not advertised" |
| set_tf_power | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:903-906` | always `unsupported_feature` "set_tf_power is not supported" |
| set_primaries_named | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:907-916` | once ("primaries"); only 6 (bt2020) else `invalid_primaries_named` "primaries %u were not advertised" |
| set_primaries | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:917-921` | always `unsupported_feature` "set_primaries is not supported" |
| set_luminances | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:922-925` | always `unsupported_feature` "set_luminances is not supported" |
| set_mastering_display_primaries | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:926-933` | once ("mastering display primaries"); stores 8 raw ints (xy × 1e6), no validation |
| set_mastering_luminance | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:934-938` | once ("mastering luminance"); stores min (cd/m² × 10000) and max (cd/m²), checked at create |
| set_max_cll | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:939-942` | repeatable (no already_set); `has_cll = v != 0` (0 = unset again) |
| set_max_fall | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:943-946` | same, `has_fall = v != 0` |
| create | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:795-882` | below |

`create` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:795-882`):
- tf or primaries unset → `incomplete_set` "transfer function and primaries must both be set" (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:797-801`).
- New `cm_desc`, identity = `g_next_identity++` (global counter shared with output descriptions, starts 1, wraps skipping 0) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:703`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:805-806`).
- dataspace: BT2020+PQ → `BANNER_ADATASPACE_BT2020_PQ` 163971072; BT2020+HLG → `BT2020_HLG` 168165376 (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:809-812`; values `app/src/main/cpp/waylandcomp/src/banner_color.h:38-40`). The HLG branch is unreachable because set_tf_named refuses HLG.
- Metadata (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:816-846`): defaults mlum 0.005-10000. If has_mlum: accept only `max > min && max > 0` (min = raw/10000), else dropped (note in log). If has_mprim OR has_mlum → `has_st2086 = 1`; primaries from mprim/1e6, else BT.2020 D65 (R .708,.292 G .170,.797 B .131,.046 W .3127,.3290, "container primaries"); min/max_lum = accepted values or defaults. CLL dropped if `cll <= mlum_min || cll > mlum_max`; FALL dropped if `fall <= mlum_min || fall > mlum_max || (cll>0 && fall > cll)` (cll after its own drop). `has_cta861 = 1` if either survives. `invalid_luminance` is never posted.
- `text[256]` summary built (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:848-858`, formats in R7).
- `ready(identity)` sent from inside the request (Mesa blocks its swapchain until ready/failed; the loop flushes it) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:865-867`). `failed` is never sent anywhere.
- `g_hdr.descs++` if dataspace (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:868-872`); logs; drops-log; then the creator resource is destroyed (create is a destructor) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:881`).

#### R1.4 Image description objects (wp_image_description_v1)
`struct cm_desc` refcounted (protocol object + surface pending/current) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:693-706`). `informative` = 1 only for compositor-served (output/preferred) descriptions (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:696-698`).
- destroy `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:717`; resource destroy unrefs `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:752-754`.
- get_information `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:718-747`: non-informative → error `no_information` "get_information is not allowed on this image description" (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:720-725`). Informative → wp_image_description_info_v1 (description's version, no request handlers `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:729`), events in order: `primaries(8 × round(xy×1e6))`, `primaries_named(6)`, `tf_named(11)`, `luminances(min = round(min_lum×10000), max = round(max_lum), reference = round(ref_lum))`, `target_primaries(same 8 values)`, `target_luminance(round(disp_min×10000), round(disp_max))`, `done`; then the info resource is destroyed because `done` is a destructor event (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:731-746`). Never sent: icc_file, tf_power, target_max_cll, target_max_fall.

#### R1.5 Per-surface object (wp_color_management_surface_v1)
`struct cm_surf` per wl_surface, found through the surface's destroy listener whose notify is `cm_surface_destroyed` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:965-981`). Lives until the wl_surface dies (a swapchain rebuild destroys and recreates the object, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:963-964`).
- get_surface `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1113-1136`: object at manager's version; create cm_surf if none (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1116-1123`). If an owner exists: log, old owner made inert (user data NULL), NO `surface_exists` error, newer wins (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1126-1131`). Log "colour-management surface created" (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1134`).
- set_image_description `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1000-1022`: inert (cs NULL) → log + ignore (no `inert` error) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1004-1008`); desc user data NULL → `image_description` "the image description is not ready" (unreachable in practice: every description is ready at creation) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1009-1013`); intent ≠ perceptual → `render_intent` "rendering intent %u was not advertised" (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1014-1018`); else pending = ref(desc), `pending_dirty = 1`.
- unset_image_description `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1024-1030`: pending = NULL, dirty (inert: no-op).
- destroy request `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:998`; resource destroy = unset, double-buffered (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1038-1046`).
- wl_surface destroyed → listener removed, owner inert, pending/current unref, free (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:989-996`).
- `banner_color_commit(surface)` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1048-1074`, called on every `wl_surface.commit` at `app/src/main/cpp/waylandcomp/src/compositor.c:1497` (surface_commit applies directly; there is no synchronized-subsurface state caching in surface_commit, grep `sub_sync`: `app/src/main/cpp/waylandcomp/src/compositor.c:300,975,1709,1713,1748`). Returns unless gate open and dirty; if pending ≠ current, current = pending (ref), old unref; logs "now applies" / "removed"; HDR desc → `g_hdr.applied++`, `applied_who` = surface description; if `g_zero_copy == 0` logs the composed-path line (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1066-1068`).
- `banner_color_of(surface)` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1076-1080`: NULL when gate not open or no current; else `&current->c`.

#### R1.6 Output + preferred (feedback) descriptions
- wp_color_management_output_v1: destroy `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1084`, get_image_description `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1085-1087` → `make_output_description`. `image_description_changed` is never sent.
- wp_color_management_surface_feedback_v1: destroy `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1093`, get_preferred and get_preferred_parametric BOTH → `make_output_description` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1094-1101`). `preferred_changed` is never sent: the preferred description never updates.
- `make_output_description` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:765-793` (only reachable while the gate is open, so always HDR10): identity from the shared counter; BT2020 (6) + PQ (11), dataspace BT2020_PQ, `has_st2086=1` with BT.2020 D65 primaries, min_lum 0.005, max_lum 10000 (PQ volume), `informative=1`, `ref_lum = 203` (hard-coded, NOT the SDR-white setting), `disp_min_lum = g_req.min_lum > 0 ? it : 0`, `disp_max_lum = g_req.max_lum > 0 ? it : 1000` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:771-783`); text `"BT.2020, ST 2084 PQ; target %.0f nits (the display)"`; object at the parent's version; `ready(identity)` sent at once; log (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:790-792`).
- Why it must be ready + open to get_information: gamescope asks for the preferred description and its information before any roundtrip (WaylandBackend.cpp UpdateWPPreferredColorManagement); answering failed / refusing get_information cut the connection on the Fold 8 r5 ("Broken pipe", signal 6); gamescope reads only the luminances (reference white vs display peak) (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:756-764`).
- Display capabilities come only from JNI `nativeSetHdrDisplay` → `banner_color_set_display` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:539-546`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:112-137`): id, name (≤95), formats (≤95), hdr10, max_lum, max_avg (stored, unused), min_lum, ratio_available, ratio (only the gate log), api. SDR displays: the gate closes, nothing is offered.

#### R1.7 How a description reaches the present path
`struct banner_color` (`app/src/main/cpp/waylandcomp/src/banner_color.h:44-54`): `identity` (ready id, never 0), `primaries`, `tf`, `dataspace` (0 = none/sRGB), `has_st2086`, `red/green/blue/white[2]` (CIE xy), `max_lum`/`min_lum` (nits), `has_cta861`, `max_cll`/`max_fall` (nits, 0 = not given), `text[256]`. Immutable; a change is a new record with a new identity.
- Accessor `banner_color_of` (above) → `banner_surface_color(s)` `app/src/main/cpp/waylandcomp/src/compositor.c:1081-1083` → `sc_layer_present(..., color)` (`app/src/main/cpp/waylandcomp/src/compositor.c:3074`) and the zero-copy path `app/src/main/cpp/waylandcomp/src/ahb_swapchain.c:242`.
- `apply_colour` `app/src/main/cpp/waylandcomp/src/sc_layer.c:679-716`: `setBufferDataSpace(dataspace)`, SMPTE 2086 from primaries+lum if `has_st2086`, CTA-861.3 from max_cll/max_fall if `has_cta861`, NULL clears; only on change of (dataspace, identity); never touches a layer that was never tagged. Headroom request `apply_headroom` `app/src/main/cpp/waylandcomp/src/sc_layer.c:650-677` uses `banner_color_desired_headroom`.
- Route choice `hdr_plan` `app/src/main/cpp/waylandcomp/src/compositor.c:2822-2843` (`is_hdr_surface` = dataspace≠0, `app/src/main/cpp/waylandcomp/src/compositor.c:2815-2818`; topmost HDR draw's description tags the picture; `peak_nits = max_cll > 0 ? max_cll : has_st2086 ? max_lum : 1000`), `note_hdr_unimported` `app/src/main/cpp/waylandcomp/src/compositor.c:2608-2616`. Present-path detail: §4 (P6.8 colour on the layer, E3 HDR encode).
- Frame accounting back into this file: `banner_color_frame_shown(c, path, ahb_format)` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:414-469`; callers `app/src/main/cpp/waylandcomp/src/sc_layer.c:892,913,981`, `app/src/main/cpp/waylandcomp/src/compositor.c:3000-3001`); `banner_color_frame_copied(who, reason)` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:471-484`; caller `app/src/main/cpp/waylandcomp/src/compositor.c:2936`). Paths: `enum banner_hdr_path` ZERO_COPY 0, LAYER_COPY, COMPOSED, SWAPCHAIN, TONEMAPPED (`app/src/main/cpp/waylandcomp/src/banner_color.h:137-144`).

#### R1.8 Luminance / timing defaults
- PQ volume 0.005-10000 nits; reference white 203 in output/preferred info (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:777-779`); mastering default 0.005-10000 (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:817`).
- SDR white: atomic ×100, default 20300 = 203 nits (BT.2408); setter accepts 10..2000 only, else ignored silently (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:602-608`); from JNI `nativeSetHdrSdrWhite` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:599-601`) (app reads BANNER_WAYLAND_HDR_SDR_NITS, `app/src/main/cpp/waylandcomp/src/driver_probe.c:14,25`).
- Desired headroom `banner_color_desired_headroom` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:244-274`): 0 if no c/dataspace; if display's highest ratio is in (0, 1.01] → 0; peak = max_cll > 0, else mastering max (has_st2086 && max_lum > 0), else display peak (g_req.max_lum > 0), else 1000 ("assumed"); r = peak / (sdr_white > 0 ? sdr_white : 203); capped at highest ratio when highest > 1; floor 1.0.
- "Live" = an HDR frame within 1.5 s (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:295`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:490`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:592`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:653`); no-headroom = ratio ≤ 1.01 for ≥ 5 s while live (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:506-508`); ratio log: change ≥ 0.02 and > 250 ms since last, or every 5 s while live (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:523-531`); live-time credit only for gaps < 3 s (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:500`); screen-headroom recalculated on identity change or once a second (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:450-463`).

#### R1.9 Exported C API of the file (non-protocol HDR state)
| function | line | notes |
|---|---|---|
| `banner_ahb_format_name(f)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:33-44` | 1 RGBA8888 (8-bit), 2 RGBX8888 (8-bit), 3 RGB888 (8-bit), 4 RGB565, 0x16 RGBA16F (16-bit float), 0x2b RGBA1010102 (10-bit), else "format %#x" (static buffer) |
| `banner_color_set_request(mode, source, dxvk_hdr, zc_forced)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:102-110` | mode clamped 0..2; source default "environment"; resets drawer switch to ON |
| `banner_color_set_display(...)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:112-137` | see R1.6 |
| `banner_color_gate_state()` / `banner_color_hdr_open()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:139-140` | |
| `banner_color_desired_headroom` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:251-274` | R1.8 |
| `banner_color_note_headroom_request(ratio)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:276-280` | >0 asked, 0 none, -1 API missing |
| `banner_color_set_highest_ratio(ratio)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:282-291` | ≤0 stored as -1; logs when it changes and gate open |
| `banner_color_screen_headroom(why, n)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:293-302` | 0 unless an HDR10-swapchain frame < 1.5 s ago |
| `banner_color_last_frame_age_ms()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:304-309` | -1 none; clamps to INT_MAX |
| `banner_color_frame_shown` / `_frame_copied` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:414-484` | counters + first-time logs |
| `banner_color_ratio_sample(ratio, listener)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:486-558` | gate open only; a reading ≤ 0 changes nothing and logs nothing (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:496`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:544`) |
| `banner_color_stats_tick()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:560-587` | called from the 10 s stats timer `app/src/main/cpp/waylandcomp/src/compositor.c:4475`; window counters reset; verdict logged if changed |
| `banner_color_hdr_state()` / `_hdr_on_screen()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:589-600` | 0 none, 1 HDR with headroom (or no ratio readings), 2 HDR without headroom ≥ 5 s |
| `banner_color_set_sdr_white` / `_sdr_white` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:602-608` | |
| `banner_color_requested()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:610-615` | mode ≠ 0 (used by Vulkan instance setup, `app/src/main/cpp/waylandcomp/src/vk_present.c:449`) |
| `banner_color_output()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:617` | drawer switch |
| `banner_color_env_sample(thermal, headroom, brightness, bmode)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:619-648` | gate open only; logs first sample + changes |
| `banner_color_tonemapped_on_screen()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:650-654` | tone-mapped frame < 1.5 s ago |
| `banner_color_set_output(on)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:656-678` | ignored + logged if gate not open; no-op if unchanged; logs flip; `banner_request_redraw()` (a paused game commits nothing) |
| `banner_color_session_end()` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:682-689` | once; verdict only if mode ≠ 0 |
| `banner_color_client_gone(client)` | `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1195-1204` | from `app/src/main/cpp/waylandcomp/src/compositor.c:212`; verdict if `applied_who` contains the client name |
| `banner_color_init/commit/of` | R1.1, R1.5 | |

Verdict text builder `verdict_locked` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:312-401`, causes `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:209-236`, env text `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:194-204` (strings in R7).

#### R1.10 JNI entry points
See §2.5 (HDR JNI table) and J2 "HDR10 output" (Java call sites).

### R2. Clipboard (wl_clipboard.c): wl_data_device_manager, ext-data-control-v1, zwlr-data-control-v1

Design note `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:1-26`. Selection only; drag-and-drop refused; no primary selection.

#### R2.1 Globals + versions
- `wl_data_device_manager` v3 (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:622`); bind at client version (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:531-535`).
- `zwlr_data_control_manager_v1` v1 (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:623`, XML is v2: `set_primary_selection`/`primary_selection` since 2 are unreachable); bind `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:547-551`.
- `ext_data_control_manager_v1` v1 (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:624`); bind `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:562-566`.
- Users: winewayland prefers zwlr data-control (runs the clipboard from the desktop process without keyboard focus) (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:13-15`); ext = yserver's Wayland host (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:345-346`). Both protocols share ONE selection (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:3-11`).
- `is_control` tag: 0 = wl_data_*, 1 = zwlr, 2 = ext. ext objects reuse the zwlr handler tables and zwlr event senders because the requests and events are the same in the same order (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:345-346`; XML `app/src/main/cpp/waylandcomp/protocols/ext-data-control-v1.xml:47-268` vs `app/src/main/cpp/waylandcomp/protocols/wlr-data-control-unstable-v1.xml:53-273`). In Rust use each interface's own types.

#### R2.2 State
`g_owner` NONE/CLIENT/HOST (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:44-45`), `g_gen` bumps on every broadcast (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:46`, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:377`), `g_src` current client source (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:54`), `g_host_text/len` (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:56-57`), `g_host_pending` (announced, unread) (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:58`), paste waiters `g_waiters[16]` + one timer (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:59-63`), devices list (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:68-73`), `g_kb_client` (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:74`), echo guard `g_last_guest_text/len` (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:82-83`). Limits: `CLIP_MAX_BYTES` 1 MiB, read timeout 3000 ms, write timeout 5000 ms, request (Android answer) timeout 3000 ms, `MAX_MIMES` 64, `MAX_WAITERS` 16 (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:37-40`, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:59-60`).
Text MIME list, in this order (offer order AND read preference) (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:64-66`): `text/plain;charset=utf-8`, `text/plain`, `UTF8_STRING`, `TEXT`, `STRING`.

#### R2.3 Request handlers
| interface.request | handler | behaviour |
|---|---|---|
| wl_data_device_manager.create_data_source | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:521-523` | source at manager version, is_control 0 |
| wl_data_device_manager.get_data_device | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:524-526` | device at manager version (seat ignored) |
| wl_data_device_manager.release | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:527` | destroy |
| zwlr manager.create_data_source | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:537-539` | source at version **1 hard-coded** |
| zwlr manager.get_data_device | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:540-542` | device at manager version |
| zwlr / ext manager.destroy | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:543` | destroy |
| ext manager.create_data_source / get_data_device | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:553-558` | at manager version, is_control 2 |
| source.offer (all 3) | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:410-415` | strdup mime; >64 silently dropped |
| source.destroy (all 3) | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:416` | destroy |
| wl_data_source.set_actions | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:417` | no-op |
| source resource destroy | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:396-408` | if it was the selection: owner NONE, reader freed, log "withdrew", broadcast (selection NULL) |
| wl_data_device.start_drag | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:472-479` | log; cancel the source unless it is the selection; no DnD events ever |
| wl_data_device.set_selection | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:480-482` | `set_selection` (serial ignored) |
| wl_data_device.release | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:483` | destroy |
| zwlr/ext device.set_selection | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:484-486` | `set_selection` |
| zwlr/ext device.destroy | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:483` | destroy |
| zwlr/ext device.set_primary_selection | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:487-493` | "No primary selection on Android": cancel the source unless it is the selection; nothing stored (reachable only on ext) |
| device resource destroy | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:465-470` | unlink |
| offer.receive (all 3) | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:298-318` | below |
| offer.destroy | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:319` | destroy |
| wl_data_offer.accept / finish / set_actions | `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:320-322` | no-ops |

`set_selection(c, source)` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:440-461`: same source again → no-op; old `g_src` (if different) gets `cancelled`; reader freed; `host_clear()` (drops HOST text and closes pending paste fds); owner = CLIENT or NONE; log (mime list skips `application/x.winewayland*`, ≤150 chars); `broadcast_selection()`; then `read_client_text()`. Not checked: serial, focus, `used_source`.

#### R2.4 Selection delivery + focus
- `device_send_selection(d)` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:333-371`: owner NONE → `selection(NULL)`. Else new offer (gen = g_gen); control offers are created at version 1 always (zwlr or ext interface by tag), wl_data_offer at the device's version; `data_offer` event, then `offer` per MIME (CLIENT: the source's list untouched, in order, incl. `application/x.winewayland.tag`; HOST: the 5 text MIMEs), then `selection(offer)`.
- `broadcast_selection()` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:375-383`: g_gen++; every data-control device of every client; wl_data_devices only of `g_kb_client`; flush. New devices are inserted at list head (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:514`).
- New device (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:515-516`): data-control → selection at once; wl_data_device → at once only if its client holds keyboard focus.
- `banner_clipboard_keyboard_focus(client)` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:385-392`: called from `keyboard_focus()` (`app/src/main/cpp/waylandcomp/src/compositor.c:3474`, only with a non-NULL client). Same client → nothing; new client → its wl_data_devices get the current selection. Nobody gets selection(NULL) on focus loss; `g_kb_client` is never cleared when a client disconnects (no call in `app/src/main/cpp/waylandcomp/src/compositor.c:209-216`).
- Stale offers: `receive` on an offer whose gen ≠ g_gen closes the fd (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:300`).

#### R2.5 Guest → Android
- `read_client_text()` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:273-292`, right after every set_selection: picks the first `k_text_mimes` entry the source offers (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:92-97`); none → nothing goes to Android. `pipe2(O_CLOEXEC)`; only our read end non-blocking, the client writes blocking (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:279`); fd source READABLE + 3 s timer; `send(mime, write_end)`, close our copy of write end, flush. One reader at a time (`g_reader`).
- `on_reader_readable` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:240-263`: 64 KiB chunks; cap check at loop top: once `len >= 1 MiB` the text is dropped (so exactly 1 MiB is dropped too) (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:243-247`); EOF → finish; EAGAIN + HANGUP → finish; EINTR retry; other error → free.
- `reader_finish` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:222-238`: len > 0 → keep copy as echo guard, log, `banner_on_clipboard_text(copy, len)` → Java `onClipboardText(byte[])` on the compositor thread (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:175-185`; method id `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:76`). Empty → Android clipboard left alone. Timeout → `on_reader_timeout` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:265-270`.

#### R2.6 Android → guest
- JNI `nativeSetClipboardText(byte[] utf8)` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:704-709`) and `nativeSetClipboardPending()` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:713-715`) → queued (R5) → `clipboard_host_text(utf8, len)` / `clipboard_host_pending()` on the compositor thread.
- `clipboard_host_pending()` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:609-617`: cancel client source, free reader, host_clear, pending=1, owner HOST, log, broadcast (offers the 5 text MIMEs without reading Android: reading shows Android's "pasted from your clipboard" notice, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:22-25`).
- `offer_receive` with owner HOST (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:301-310`): text MIME + pending → `host_wait(fd)` (park fd; first waiter starts the 3 s timer and calls `banner_on_clipboard_request()` → Java `onClipboardRequest()` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:188-193`, optional method `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:77-78`); >16 waiters → fd closed) (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:193-200`); text MIME, not pending → `writer_start(fd, host_text)`; other MIME → close. Owner CLIENT → forward `send(mime, fd)` to the source (any MIME), close our fd (libwayland dups), flush (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:311-314`).
- `clipboard_host_text(utf8, len)` `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:571-606` (takes ownership): (a) owner HOST and pending → answer: len>0 → store, serve all waiters, offers stay valid (no broadcast, no gen bump); len 0 → clear, owner NONE, broadcast. (b) echo guard: equal to last guest→Android text → ignored (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:589-592`). (c) equal to current HOST text → ignored (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:593-596`). (d) else cancel client source, free reader, host_clear, store, owner HOST (or NONE if len 0), log, broadcast.
- Writer `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:111-163`: fd made non-blocking, all bytes written via WRITABLE fd source, 5 s timeout, then close. The same UTF-8 bytes are written for every text MIME (no conversion for `STRING`/`TEXT`).
- Paste waiter timeout `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:179-183` closes the fds (client reads EOF).

#### R2.7 Not implemented
DnD (refused), primary selection (no zwp_primary_selection global; data-control primary requests cancel the source), `finished` / `primary_selection` events never sent, no MIME conversion, no size cap on Android→guest text (`app/src/main/cpp/waylandcomp/src/banner_ext.c:39-44` copies any length).

---

### R3. Text input v3 (wl_text_input.c)

Design note `app/src/main/cpp/waylandcomp/src/wl_text_input.c:1-22`.

#### R3.1 Global
`zwp_text_input_manager_v3` version **1** (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:277`; XML/generated v2, so `set_available_actions`, `show_input_panel`, `hide_input_panel` (since 2) are unreachable; their handlers are no-ops `app/src/main/cpp/waylandcomp/src/wl_text_input.c:182-184`). Bind `app/src/main/cpp/waylandcomp/src/wl_text_input.c:211-215`; manager destroy `app/src/main/cpp/waylandcomp/src/wl_text_input.c:194`; `get_text_input` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:195-207` creates the text input at the manager's version, adds to `g_inputs` (head), and sends `enter(g_target)` at once if `g_target` belongs to this client.

#### R3.2 Requests (`ti_impl` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:186-192`)
| request | handler | behaviour |
|---|---|---|
| destroy | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:145` | resource destroy `app/src/main/cpp/waylandcomp/src/wl_text_input.c:136-143`: unlink; if it was the input last reported to the app → reset and `banner_on_text_input(0, "", 0,0,0,0)` (no log) |
| enable | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:146-149` | pending enable (clears pending disable) |
| disable | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:150-153` | pending disable (clears pending enable) |
| set_surrounding_text | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:154` | ignored |
| set_text_change_cause | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:155` | ignored |
| set_content_type | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:156-159` | pending hint/purpose; stored at commit, used for nothing |
| set_cursor_rectangle | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:160-165` | pending rect (surface-local) |
| commit | `app/src/main/cpp/waylandcomp/src/wl_text_input.c:166-181` | `serial++`; enable → `enabled = (entered != NULL)` ("enable only counts while focused"), rect/hint/purpose/preedit reset; disable → enabled 0; rect/content applied if set; pending cleared; `tell_app()`. No event is sent in reply to commit (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:13-14`). |

#### R3.3 Focus
- Target = `banner_ime_target()` (`app/src/main/cpp/waylandcomp/src/compositor.c:4387-4394`): last clicked/activated window (`g_ime_click`) if mapped, else the topmost ROLE_TOPLEVEL whose client is not the desktop's (explorer) client. Not keyboard focus: winewayland routes IME updates per process to the window of the surface named in `enter` (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:5-11`).
- `g_ime_click` set by a pointer click (`app/src/main/cpp/waylandcomp/src/compositor.c:4010-4016`) and by `activate_window` (`app/src/main/cpp/waylandcomp/src/compositor.c:3524-3529`); cleared on unmap (`app/src/main/cpp/waylandcomp/src/compositor.c:883`) and surface destroy (`app/src/main/cpp/waylandcomp/src/compositor.c:1559`).
- `banner_text_input_refocus()` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:107-124`, called after click (`app/src/main/cpp/waylandcomp/src/compositor.c:4015`), activate (`app/src/main/cpp/waylandcomp/src/compositor.c:3529`), unmap (`app/src/main/cpp/waylandcomp/src/compositor.c:884`): target unchanged → return (no tell_app). Else `leave` to every input entered elsewhere (leave also sets enabled 0, preedit 0, `app/src/main/cpp/waylandcomp/src/wl_text_input.c:97-103`); then `enter(t)` to every input of t's client not already entered on t; `tell_app()`; flush.
- `banner_text_input_surface_gone(surface)` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:126-132` (from `app/src/main/cpp/waylandcomp/src/compositor.c:1560`): inputs entered on it are reset WITHOUT a leave event; `g_target = NULL` if it was the target; tell_app if the reported input lost its surface.
- `banner_text_input_active()` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:105` has no caller (dead).

#### R3.4 Telling Java (show/hide keyboard)
`tell_app()` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:72-93`: active = enabled input entered on `g_target` (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:64-70`); rect = input rect + `banner_surface_scene_origin(entered)` (`s->x,s->y` if placed else 0,0; `app/src/main/cpp/waylandcomp/src/compositor.c:4396-4400`). Skips if (enabled, input, rect) unchanged; logs; calls `banner_on_text_input(enabled, program, x, y, w, h)` → Java static `onTextInput(boolean enabled, String program, int x, int y, int w, int h)` (signature `(ZLjava/lang/String;IIII)V`, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:79-80`, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:209-217`), compositor thread. Program = client name, "" when disabled. Rect all 0 = unknown (Wine reports it only via ImmSetCompositionWindow, `app/src/main/cpp/waylandcomp/src/wl_text_input.c:16-18`). Java side: `WaylandTextInput` turns text mode on only when the input is enabled AND the caret rect has w,h > 0, then shows the soft keyboard; the SurfaceView is focusable only while IME is needed (J1, J8: `WTI:28-33, 89-94, 254-275`).

#### R3.5 IME text from Android
Path: Java `nativeTextInputCommit(byte[])` / `nativeTextInputPreedit(byte[], int cursorBegin, int cursorEnd)` / `nativeTextInputDelete(int before, int after)` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:719-740`; commit is posted only if non-empty `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:722`) → `banner_host_text_*` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:62-70`) → pipe → `on_wake` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:95-103`) → handlers below on the compositor thread. Strings are NUL-terminated copies (`app/src/main/cpp/waylandcomp/src/banner_ext.c:39-44`): an embedded NUL truncates what the protocol event carries.
- `text_input_host_commit` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:237-247`: no active input → log + drop. If a preedit is shown: `preedit_string("", 0, 0)` first (no done between). Then `commit_string(utf8)`, `done(serial)`.
- `text_input_host_preedit` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:249-257`: no active input → return; empty and no preedit shown → return. `preedit_string(len ? utf8 : "", byte(cursor_begin), byte(cursor_end))`, `done(serial)`; `has_preedit = len > 0`. Cursor args are UTF-8 character indexes, -1 = end; converted to byte offsets by `utf8_offset` (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:225-235`, clamps to len). Empty preedit is sent as "" (not NULL).
- `text_input_host_delete` `app/src/main/cpp/waylandcomp/src/wl_text_input.c:259-272`: both ≤ 0 → return; each clamped to 64; if preedit shown → `preedit_string("",0,0)` + `done`. Then `before` × (Backspace 14 press+release) and `after` × (Delete 111 press+release) through `banner_inject_key` → `key_event` (`app/src/main/cpp/waylandcomp/src/compositor.c:4401`, `app/src/main/cpp/waylandcomp/src/compositor.c:4278-4310`, which also targets `banner_ime_target()` first). `delete_surrounding_text` is never sent: winewayland's handler for it is empty (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:20-21`).
- Serial rule: `done(serial)` always carries the number of `commit` requests received from that text input (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:43`, `app/src/main/cpp/waylandcomp/src/wl_text_input.c:169`); done only follows events we sent.
- Never sent: `delete_surrounding_text`, v2 events (`action`, `language`, `preedit_hint`).

---

### R4. xdg-toplevel-icon-v1 (wl_toplevel_icon.c)
Stub, global version 1 (`app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:35`). Icons are accepted and dropped; it exists so winewayland stops complaining the global is missing (`app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:2-4`). Bind sends `done` only, NO `icon_size` (any size is fine) (`app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:27-32`). Handlers: manager destroy `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:17`, create_icon `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:18-22` (icon at manager version, no user data), set_icon `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:23` no-op; icon destroy `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:10`, set_name `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:11` no-op, add_buffer `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:12` no-op (buffer not referenced).

---

### R5. banner_ext (banner_ext.c/.h) host bridge
Header `app/src/main/cpp/waylandcomp/src/banner_ext.h:1-55` lists the module contract; everything on the compositor thread unless noted.
- compositor.c → modules: `banner_ext_init` (`app/src/main/cpp/waylandcomp/src/banner_ext.h:16`), `banner_clipboard_keyboard_focus` (`app/src/main/cpp/waylandcomp/src/banner_ext.h:17`), `banner_text_input_refocus` (`app/src/main/cpp/waylandcomp/src/banner_ext.h:18`), `banner_text_input_surface_gone` (`app/src/main/cpp/waylandcomp/src/banner_ext.h:19`), `banner_text_input_active` (`app/src/main/cpp/waylandcomp/src/banner_ext.h:20`, unused).
- modules → compositor.c: `banner_client_name` (`app/src/main/cpp/waylandcomp/src/compositor.c:4380`), `banner_get_display` (`app/src/main/cpp/waylandcomp/src/compositor.c:4381`), `banner_ime_target` (`app/src/main/cpp/waylandcomp/src/compositor.c:4387`), `banner_surface_scene_origin` (`app/src/main/cpp/waylandcomp/src/compositor.c:4396`), `banner_inject_key` (`app/src/main/cpp/waylandcomp/src/compositor.c:4401`); also `banner_request_redraw` (`app/src/main/cpp/waylandcomp/src/compositor.c:4382`, declared `app/src/main/cpp/waylandcomp/src/ahb_swapchain.h:96`) and `banner_log` (`app/src/main/cpp/waylandcomp/src/compositor.c:87-107`: message truncated to 1024 bytes, logcat `"[%s] %s"`, session file `"%02d:%02d:%02d.%03ld  %-9s %s\n"` local time; pre-log buffer before the file opens).
- modules → Java (JNI upcalls, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c`): class `com/winlator/star/wayland/WaylandCompositor` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:62`), static methods looked up in `JNI_OnLoad` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:57-89`):
  - `onClipboardText([B)V` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:76`, call `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:175-185`, byte[] so emoji/NUL survive JNI, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:173-174`)
  - `onClipboardRequest()V` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:77-78`, optional: exception cleared → NULL; call `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:188-193`)
  - `onTextInput(ZLjava/lang/String;IIII)V` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:79-80`, call `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:209-217`)
  - `onBringToFront(Ljava/lang/String;J)V` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:81-83`, optional; call `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:198-205`; used by `activate_window`, `app/src/main/cpp/waylandcomp/src/compositor.c:3543`)
  - also `onGameApi(Ljava/lang/String;)V` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:73-74`, optional) used by banner_desktop set_api (R6).
  All via `thread_env()` (`app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:108-121`): the compositor thread attaches once and stays attached (detached at thread exit `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:243-244`); exceptions cleared after each call.
- app → modules (any thread; queued): `banner_host_clipboard_text(utf8, len)` (len ≤ 0 = clear) `app/src/main/cpp/waylandcomp/src/banner_ext.c:56-58`; `banner_host_clipboard_pending()` `app/src/main/cpp/waylandcomp/src/banner_ext.c:59-61`; `banner_host_text_commit` `app/src/main/cpp/waylandcomp/src/banner_ext.c:62-64`; `banner_host_text_preedit(utf8, len, b, e)` `app/src/main/cpp/waylandcomp/src/banner_ext.c:65-67`; `banner_host_text_delete(before, after)` `app/src/main/cpp/waylandcomp/src/banner_ext.c:68-70`; `banner_host_zero_copy(on, live)` `app/src/main/cpp/waylandcomp/src/banner_ext.c:71-73` (from `nativeSetZeroCopy`, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:371-376`); `banner_host_hdr_output(on)` `app/src/main/cpp/waylandcomp/src/banner_ext.c:74-76`.
- `enum host_kind { HOST_CLIPBOARD = 1, HOST_CLIPBOARD_PENDING, HOST_TEXT_COMMIT, HOST_TEXT_PREEDIT, HOST_TEXT_DELETE, HOST_ZERO_COPY, HOST_HDR_OUTPUT }` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:20`); `struct host_msg { kind; char *text; size_t len; int a, b; next }` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:22-28`).
- `host_post` `app/src/main/cpp/waylandcomp/src/banner_ext.c:34-54`: calloc msg; text copied to `malloc(len+1)` with a NUL added (len 0 → text NULL); OOM → message silently dropped; FIFO append under `g_mu`; one byte written to the wake pipe if it exists. No length limit.
- Wake: `pipe2(O_CLOEXEC | O_NONBLOCK)` + `wl_event_loop_add_fd(READABLE, on_wake)` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:120-121`); messages posted before the loop existed are kicked by one byte at init (`app/src/main/cpp/waylandcomp/src/banner_ext.c:122-125`); pipe failure → logcat error "host queue pipe failed" (tag BannerWayland) and the queue is never drained (`app/src/main/cpp/waylandcomp/src/banner_ext.c:126-127`). Then `clipboard_init`, `text_input_init`, `toplevel_icon_init` (`app/src/main/cpp/waylandcomp/src/banner_ext.c:128-130`).
- `on_wake` `app/src/main/cpp/waylandcomp/src/banner_ext.c:78-116`: drain the pipe; pop messages one at a time (lock only around the pop); dispatch: CLIPBOARD → `clipboard_host_text(text, len)` (ownership passed), PENDING → `clipboard_host_pending()`, COMMIT → `text_input_host_commit(text ?: "", len)`, PREEDIT → `text_input_host_preedit(text ?: "", len, a, b)`, DELETE → `text_input_host_delete(a, b)`, ZERO_COPY → `ahb_swapchain_set_mode(a, b)`, HDR_OUTPUT → `banner_color_set_output(a)`; free; finally `wl_display_flush_clients`.

---

### R6. Private protocol banner_desktop_v1

#### R6.1 XML contract (`app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml`)
`<interface name="banner_desktop_v1" version="2">` (`app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:26`). Purpose: each Wine process is its own client; the desktop owner marks one surface as the desktop, every process reports top-level window positions and the global stacking order; the compositor draws the desktop at the bottom and sends input to it (`app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:27-35`). No events, no enums.
- `destroy` (destructor) `app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:37`
- `set_desktop(surface: object wl_surface)` `app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:39-45` — drawn at origin below every window, sets the desktop size.
- `set_window(surface: object wl_surface, hwnd: uint, x: int, y: int)` `app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:47-56` — top-left in desktop coordinates + hwnd used by set_zorder.
- `set_zorder(hwnds: array)` `app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:58-63` — visible top-level hwnds as 32-bit values, topmost first.
- `set_api(surface: object wl_surface, api: string)` since 2 `app/src/main/cpp/waylandcomp/protocols/banner-desktop-v1.xml:65-77` — tokens "dxvk-d3d9", "dxvk-d3d11", "dxvk", "vkd3d", "vulkan", "opengl", "wined3d-ddraw", "wined3d-d3d8", "wined3d-d3d9", "wined3d-d3d11", "wined3d"; "" clears.

#### R6.2 Implementation (only in compositor.c; no other file references it)
Global version 2 (`app/src/main/cpp/waylandcomp/src/compositor.c:4617`); bind `app/src/main/cpp/waylandcomp/src/compositor.c:2249-2252` (no NULL check after `wl_resource_create`); handler table `app/src/main/cpp/waylandcomp/src/compositor.c:2242-2247`.
- destroy `app/src/main/cpp/waylandcomp/src/compositor.c:2190`: destroy the resource only.
- set_desktop `app/src/main/cpp/waylandcomp/src/compositor.c:2191-2198`: ignored unless the surface role is NONE or DESKTOP (silent); role = ROLE_DESKTOP, `g_desktop = s` (the newest wins; an older desktop keeps ROLE_DESKTOP), log `desktop` "Windows virtual desktop created by %s", redraw. When the current desktop surface is destroyed the newest other ROLE_DESKTOP surface becomes the desktop again (Vortex starts a second explorer.exe desktop) (`app/src/main/cpp/waylandcomp/src/compositor.c:1561-1573`). Desktop effects elsewhere: scene size (`app/src/main/cpp/waylandcomp/src/compositor.c:1397-1403`, `app/src/main/cpp/waylandcomp/src/compositor.c:2689-2695`), drawn first (`app/src/main/cpp/waylandcomp/src/compositor.c:2958`), input/keys target (`app/src/main/cpp/waylandcomp/src/compositor.c:3979-3998`, `app/src/main/cpp/waylandcomp/src/compositor.c:4184`, `app/src/main/cpp/waylandcomp/src/compositor.c:4256`, `app/src/main/cpp/waylandcomp/src/compositor.c:4287-4288`), shell-window exclusion for focus and text input (`app/src/main/cpp/waylandcomp/src/compositor.c:3496-3498`, `app/src/main/cpp/waylandcomp/src/compositor.c:4389`).
- set_window `app/src/main/cpp/waylandcomp/src/compositor.c:2199-2213`: any surface (no role check); logs `window` "moved %s to %d,%d" when placed, mapped, position changed and `log_budget()`; stores hwnd, x, y, `placed = 1`; if mapped `apply_zorder()`; redraw. Windows without a position are not drawn while a desktop exists (`app/src/main/cpp/waylandcomp/src/compositor.c:2961`).
- set_zorder `app/src/main/cpp/waylandcomp/src/compositor.c:2215-2224`: `count = size / 4` (trailing bytes ignored), copies into `g_zorder` (replaces), `apply_zorder()`, redraw. `apply_zorder` `app/src/main/cpp/waylandcomp/src/compositor.c:830-838`: walks the list from last to first, moving each toplevel matched by `toplevel_by_hwnd` (first toplevel with that hwnd, `app/src/main/cpp/waylandcomp/src/compositor.c:758-763`) to the top, so listed windows end topmost-first above unlisted ones (which keep their relative order); then `restack_popups()` (`app/src/main/cpp/waylandcomp/src/compositor.c:778-804`). Also applied when a toplevel maps (`app/src/main/cpp/waylandcomp/src/compositor.c:852`).
- set_api `app/src/main/cpp/waylandcomp/src/compositor.c:2225-2241`: stores into `char gfx_api[16]` (truncated to 15 bytes; NULL → ""); unchanged → return; copied to `hud_window(s)` (walks up synchronized-subsurface parents, `app/src/main/cpp/waylandcomp/src/compositor.c:974-977`); log `vulkan` "%s draws with %s (graphics tag)" ("nothing" when empty); if the HUD surface is s or that window → `banner_on_game_api(api)` → Java `onGameApi(String)`.

#### R6.3 banner_ahb_v1 XML contract (`app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml`; implementation: P7)
`<interface name="banner_ahb_v1" version="3">` (`app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:26`); global v3 (`app/src/main/cpp/waylandcomp/src/ahb_swapchain.c:494`). Summary: hands the compositor each dma-buf wl_buffer's AHardwareBuffer over a Unix socket so it can go straight onto a SurfaceControl layer; advertised whenever a display layer is possible; mode event says whether gralloc images are wanted; implicit sync by default, explicit client fence in v3 for kernels without dma-buf sync_file ioctls (`app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:27-75`).
- request `destroy` (destructor) `app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:77` — attached buffers keep their AHardwareBuffer association.
- request `attach(buffer: object wl_buffer, socket: fd, width: uint, height: uint, stride: uint, modifier_hi: uint, modifier_lo: uint, image_count: uint)` `app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:83-102` — once per wl_buffer before its first attach; socket carries the handle written by `AHardwareBuffer_sendHandleToUnixSocket`; stride in pixels; modifier = the one given to zwp_linux_buffer_params_v1.add; image_count for the log.
- event `mode(enabled: uint)` since 2 `app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:104-114` — once after bind and on every zero-copy flip; 1 = new swapchains should use gralloc and attach, 0 = standard; a live swapchain of the other kind should be retired (out of date) by the client.
- request `fence(buffer: object wl_buffer, fd: fd)` since 3 `app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml:116-133` — sync_file signalling render complete, for the next commit of that buffer only; compositor owns the fd; ignored + closed for a buffer without an AHardwareBuffer; a 2nd fence replaces an unused first; preferred over an exported dma-buf fence; optional.

---

### P7. AHB swapchain (`ahb_swapchain.c`) = server side of `banner_ahb_v1`

#### P7.1 Protocol (`app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml`)
- Interface `banner_ahb_v1` version 3 (`XML:26`). Generated header constants: `BANNER_AHB_V1_MODE_SINCE_VERSION 2`, `DESTROY_SINCE 1`, `ATTACH_SINCE 1`, `FENCE_SINCE 3` (`app/src/main/cpp/waylandcomp/generated/banner-ahb-v1-server-protocol.h:234-247`).
- Requests:
  - `destroy` (destructor) - "Buffers already attached keep their AHardwareBuffer association" (`XML:77-81`).
  - `attach(buffer: object wl_buffer, socket: fd, width: uint, height: uint, stride: uint (pixels), modifier_hi: uint, modifier_lo: uint, image_count: uint)` (`XML:83-102`): AHB readable from the socket (client did `socketpair` + `AHardwareBuffer_sendHandleToUnixSocket`), compositor reads with `AHardwareBuffer_recvHandleFromUnixSocket` and closes the socket (`XML:37-43`); sent once per wl_buffer before first attach to a surface.
  - `fence(buffer: object wl_buffer, fd: fd)` since 3 (`XML:116-133`): sync_file signalling render completion for that buffer's next commit; compositor owns the fd; a second one before use replaces the first; for a buffer without an AHB: closed and ignored.
- Event: `mode(enabled: uint)` since 2 (`XML:104-114`): sent right after bind and on every zero-copy flip; 1 = new swapchains should use gralloc AHBs and attach them.
- Sync contract (`XML:59-74`): implicit by default (client imports its render fence into the dma-buf; compositor exports it as acquire; compositor imports the display's release fence into the dma-buf before `wl_buffer.release`); version 3 fence for kernels without those ioctls; if the release import fails the compositor waits for it before `wl_buffer.release`.

#### P7.2 State (`AS:30-80`)
- `struct ahb_buf` (`AS:34-54`), one per wl_buffer with an attached AHB: `uint64_t id` (token given to sc_layer, `g_next_id` from 1), `b` (one `dmabuf_buffer` ref held), `ahb` (our reference from recv), `w,h`, `stride` (`d.stride` or the request's stride), `image_count`, `format` (AHARDWAREBUFFER_FORMAT_* from describe), `modifier` (from the request), `client`, `resource` (wl_buffer, NULL once destroyed), `resource_destroy` listener, `on_layer` (on the SC or not yet released by SF), `release_pending`, `deferred_ns`, `surface` (paced release target, NULL = at once), `fence_src` + `fence_fd` (event-loop wait for the release fence), `client_fence_fd` (v3 fence for the next present, -1), `link`.
- Stored in the dmabuf_buffer's slot `*banner_dmabuf_ahb_slot(b)` (`AS:375`, cleared in `buf_free` `AS:100`).
- Lists: `g_bufs` (all records), `g_clients` (bound resources). `g_loop`, counters `g_stat_zero_copy`, `g_stat_fence_client/exported/none/ignored`, once-flags `g_export_failed_logged`, `g_import_failed_logged`, `g_client_fence_announced`, `g_fence_without_ahb_logged`; `g_client_fence` (volatile, 1); `g_advertised`; `g_mode_sent` (-1); `g_announced` (surface already announced); `g_last_zero_copy_ns` (volatile int64); release queue `g_rel[]` (`{id, fd}`) under `g_rel_lock` + `g_rel_pipe[2]`; `g_last_chain` (dedupe of the swapchain log line).
- Local ioctls (`AS:24-28`): `struct banner_dma_buf_sync_file {u32 flags; s32 fd}`, `BANNER_DMA_BUF_SYNC_READ 1`, `EXPORT_SYNC_FILE = _IOWR('b', 2, ...)`, `IMPORT_SYNC_FILE = _IOW('b', 3, ...)`.

#### P7.3 Requests and present
- Global: `wl_global_create(display, &banner_ahb_v1_interface, 3, NULL, bind_ahb)` only when `sc_layer_available()` and the release pipe could be made (`AS:483-498`).
- `bind_ahb(c, data, ver, id)` (`AS:425-444`): clamp `ver` to 3; create resource (OOM -> `wl_client_post_no_memory`); implementation `ahb_impl` (`AS:415-419`), destroy handler removes it from `g_clients`; insert; if `ver >= 2` send `mode(g_zero_copy)` immediately ("the client's registry roundtrip already has it"); log once per client (static `last_named`) "zero-copy: %s bound banner_ahb_v1 version %u (%s%s)". No version check in the `fence` handler (libwayland's own enforcement of `since`: UNCLEAR, prebuilt libwayland not inspected).
- `ahb_destroy` (`AS:318`): `wl_resource_destroy`.
- `ahb_attach` (`AS:320-384`):
  1. `b = banner_dmabuf_from_resource(buffer)`; not a dma-buf buffer -> log "zero-copy: %s attached an AHardwareBuffer to a non-dma-buf wl_buffer, ignored", close socket.
  2. Already has a record -> close socket (once per buffer).
  3. `poll(sock, POLLIN, 1000 ms)` (EINTR retried; "insurance against a slow sender"); readable -> `AHardwareBuffer_recvHandleFromUnixSocket(sock, &ahb)`; close socket; failure -> log "zero-copy: receiving %s's AHardwareBuffer failed (recvHandleFromUnixSocket|nothing on the socket)".
  4. `AHardwareBuffer_describe`; `banner_dmabuf_size`; any of desc w/h, request w/h != wl_buffer size -> log "zero-copy: %s's AHardwareBuffer is %ux%u but its wl_buffer %dx%d, ignored", release AHB.
  5. Record (calloc; OOM -> release + `wl_client_post_no_memory`), `banner_dmabuf_ref(b)`, destroy listener on the wl_buffer, append to `g_bufs`, store in slot.
  6. Log once per (client, w, h, image_count, modifier, format): "zero-copy: AHB swapchain from %s (%u images, %dx%d, %s, %s, stride %u px)" (format name, "UBWC (QCOM_COMPRESSED)" / "linear" / "unknown modifier").
- `ahb_fence` (`AS:388-413`): fd < 0 -> ignore. No record -> log once "zero-copy: %s sent a render fence for a wl_buffer without an AHardwareBuffer, ignored", close. `g_client_fence == 0` -> `g_stat_fence_ignored++`, close. Else replace `client_fence_fd` (close old); log once "zero-copy: %s attaches its render fences (banner_ahb_v1 version 3): ...".
- `ahb_swapchain_present(b, s, scene_w, scene_h)` (`AS:209-260`) - called by the compositor for the topmost fullscreen frame (`COMP:3070-3071`):
  1. No record -> -1.
  2. Acquire fence, in this order: (a) `client_fence_fd` (taken, `FENCE_CLIENT`); (b) `ioctl(dmabuf_fd, EXPORT_SYNC_FILE{flags=READ})` with `exp.fd >= 0` (`FENCE_EXPORTED`); (c) export failed and a dma-buf fd exists: log once "zero-copy: DMA_BUF_IOCTL_EXPORT_SYNC_FILE failed (%s): waiting for each frame on the CPU instead (...)", then `poll(dmabuf_fd, POLLIN, 100 ms)` (readable = writers done), acquire -1 (`FENCE_NONE`). No dma-buf fd: no fence, no wait.
  3. `sc_layer_present_ahb(ab->ahb, w, h, acquire, (void*)(uintptr_t)ab->id, scene_w, scene_h, s ? banner_surface_color(s) : NULL, ab->format)`.
  4. -1 -> -1; 1 (nothing on screen) -> 0 (not on the layer, nothing to release later).
  5. First time on the layer since its last release (`!on_layer`): `on_layer=1`, `g_stat_zero_copy++`, `g_last_zero_copy_ns=now`, fence source counter++. (A re-present of the same buffer counts once.)
  6. New surface -> log "zero-copy: presenting %s without a copy" (`banner_surface_describe`).
  The buffer itself is presented by sc_layer directly as a display layer; there is no Vulkan path for it here (the copy path for the same frame uses the dma-buf import, P5).

#### P7.4 Deferred release
- `ahb_swapchain_defer_release(b, buffer, s, paced)` (`AS:269-280`), from `drop_dmabuf` when the surface lets go of a buffer (`COMP:891-908`): record exists; if not on the layer and a client fence is pending: close it (stale). Return 0 (caller releases) unless `on_layer && buffer && ab->resource == buffer`; then `release_pending=1`, `deferred_ns=now`, `surface = paced ? s : NULL`, return 1. Not gated on `g_zero_copy` (`app/src/main/cpp/waylandcomp/WAYLAND_RUNTIME.md:252-254`).
- `ahb_swapchain_layer_released(token, fd)` (binder or comp thread, `AS:190-201`): enqueue + 1 byte into the pipe (write errors ignored).
- `on_release_pipe` (wl event loop, comp, `AS:174-187`): drain the pipe (non-blocking reads of 64 bytes), pop FIFO entries one at a time under `g_rel_lock`, `handle_released(id, fd)` outside the lock.
- `handle_released(id, fd)` (`AS:143-172`): unknown id -> close fd. `on_layer=0`. With a fence: `ioctl(banner_dmabuf_fd(b), IMPORT_SYNC_FILE{flags=READ, fd})` success -> close fd (Mesa's next acquire waits on it). Failure -> log once "zero-copy: DMA_BUF_IOCTL_IMPORT_SYNC_FILE failed (%s): releases wait for the display's fence here instead"; `poll(fd, 0)` signalled -> close; else `wl_event_loop_add_fd(fd, READABLE, on_fence_readable)` and return (release later); add failure -> close fd. Then `send_deferred_release` + `maybe_free`.
- `on_fence_readable` (`AS:128-137`): remove source, close fd, `send_deferred_release`, `maybe_free`.
- `send_deferred_release` (`AS:121-126`): if `release_pending && resource`: `banner_release_buffer(ab->surface, ab->resource, paced = surface != NULL, ab->deferred_ns)` (limiter cadence when paced); clear flags.
- `maybe_free` (`AS:107-109`): free when `!resource && !on_layer && !fence_src`. `buf_free` (`AS:94-104`): remove listener, remove fence source, close fds, unlink, clear slot, `AHardwareBuffer_release`, `banner_dmabuf_unref`.
- `on_buffer_resource_destroyed` (`AS:111-117`): `resource=NULL`, `release_pending=0` (nothing to release to), `maybe_free`.
- `ahb_swapchain_surface_gone(s)` (`AS:282-286`): unpace pending releases of that surface.

#### P7.5 Fence stats
`ahb_swapchain_fence_stats_take` (P1.4) -> 10 s perf line "zero-copy fences: client %u, exported %u, none %u[, ignored %u]" (`COMP:4438-4470`).

#### P7.6 Mode switching (`ahb_swapchain_set_mode(on, live)`, `AS:446-478`)
1. `g_zero_copy = on` (the compositor's own layer decision reads this global, `COMP:3015`).
2. Not advertised: if `live` log "zero-copy switched %s from the drawer, but no display layer is available on this device: no change"; return.
3. `g_mode_sent == on` -> return (no log, no redraw).
4. `g_mode_sent = on`; send `mode(on)` to every bound resource with version >= 2, count them.
5. Reset `g_last_chain` and `g_announced` (re-announce).
6. Log: live -> "zero-copy switched %s from the drawer: %d bound program%s told to rebuild their swapchains%s"; launch -> "zero-copy: %s at launch (%s)".
7. `live` -> `wl_display_flush_clients(banner_get_display())`. Always `banner_request_redraw()`.
Path of a live switch: JNI `nativeSetZeroCopy` (`JNI:370-376`: before start only seeds `g_zero_copy`) -> `banner_host_zero_copy(on, live)` (`banner_ext.c:71`) -> host queue `HOST_ZERO_COPY` -> `ahb_swapchain_set_mode(m->a, m->b)` on the comp thread (`banner_ext.c:104-105`). At init the launch value is applied with `live = 0` (`AS:502`). Clients whose live swapchain was built for the other mode retire it themselves (guest side, `ASH:13-17`).


## 4. Present path

### 4.1 When a scene is drawn (compositor.c, compositor thread)

- **Vsync-driven**: every Choreographer tick (`nativeVsync` -> pipe type 5) runs `on_vsync` (COMP:3174-3190): bump `ticks`; measure the tick interval into `g_refresh_ns` (EMA 7/8, only intervals 3-40 ms accepted; pacing use only, never reported); `retire_frames(0)`; `vkp_apply_window_request()` (a Surface swap) marks dirty; `vkp_effects_sync()` (an effect setting changed) marks dirty; if dirty -> `render_scene()`. So at most one scene per refresh, showing the newest buffers; "the event loop is never parked in the swapchain" (:334-337).
- **Dirty marking**: `schedule_render()` (:3159-3171) sets `g_dirty`; if no tick arrived in the last 100 ms (no window / app in background / older app) a one-shot fallback timer renders after 8 ms (`on_fallback_timer` :3153-3157).
- **No output window**: `render_scene` gets `rendered = 0` -> `pace_without_output()` fires every frame callback and discards every presentation feedback, and a 16 ms timer keeps doing so until `vkp_has_window()` (:2710-2731, :3135-3143). Reason in §7.
- **10 s stats timer** (`on_stats_timer` :4409-4490) - see §1.5 for the lines.

### 4.2 Scene building (`render_scene`, COMP:2940-3151)

1. `retire_frames(0)` first ("frames the GPU has finished since the last tick: their buffers go back first").
2. Scene size (`scene_size` :2685-2703): desktop surface's effective size if it has content (remembered in `g_desktop_w/h`), else the last remembered desktop size, else the largest mapped toplevel, else 1920x1080. A change logs `desktop  size %dx%d` or `no desktop: showing %dx%d (largest window)`.
3. Draw list (bottom to top): desktop tree at 0,0 unless `g_hide_shell`; then every mapped toplevel in `g_toplevels` order (popups placed first, `place_popups`), skipping unplaced toplevels while a desktop exists and explorer.exe's windows with `g_hide_shell`; each with its subsurface tree (`add_tree`). `add_surface` (:2633-2671) builds `struct vkp_draw {img, sx, sy, sw, sh, dx, dy, dw, dh, blend}`: source = viewport source or whole buffer, dest = effective size at the scene position; with a desktop the draw is **clipped to the scene** (source rect scaled accordingly) and dropped if fully outside; `blend` = translucent (buffer has alpha AND the client declares opaque regions AND the opaque region does not cover the surface, `surface_translucent` :2624-2631) — Wine windows never declare opaque regions so their alpha is ignored.
4. `fx_on = vkp_effects_active()`, `framegen = vkp_framegen_active()`.
5. HDR route (`hdr_plan` :2821-2861; only when `banner_color_hdr_open()`): 0 = normal paths below; 1 = whole scene composed into one 10-bit PQ BT.2020 picture on the game's display layer (`sc_layer_present_hdr_scene`) under a black base (falls back to route 2 when the layer path fails); 2 = frame generation / fallback: `vkp_render_hdr` through the screen swapchain (HDR10 swapchain or tone-mapped); 3 = a fullscreen HDR frame the compositor could not import: layer only, effects and framegen forced off. Peak nits for tone mapping = `max_cll`, else ST2086 `max_lum`, else 1000 (:2844-2845). One `color` line per route change (`hdr_note_route` :2864-2902) and per effects/framegen skip change (`hdr_note_precedence` :2905-2926).
6. Routes 0/3 - layer vs copy (:3004-3114):
   - `layer_candidate` (:2737-2748): among the **top two** draws, the first non-blended draw of a **dmabuf** image covering the whole scene at 0,0 with the whole buffer as source. Not considered while frame generation is on (`li = -1` when framegen).
   - Blocks: frame generation (blocked=1); effects on AND a window above the game (2); a window above the game when `!sc_layer_overlay_affordable()` (3). One log line per change: `framegen zero-copy paused: frame generation needs the compositor pass`, `effects zero-copy paused: a window above the game needs the compositor pass for the whole scene`, `layer zero-copy paused: a window above the game would need a second display layer, which this display cannot compose in hardware - whole scene on the copy path`, `effects zero-copy resumed: the game is back on its own display layer` (:3027-3038).
   - Layer surface `ls`: the candidate's surface, else `ahb_layer_only_candidate` (topmost toplevel whose current frame is a game AHB the compositor could NOT import, fullscreen at 0,0, no children, no viewport, not explorer with hide_shell; :2761-2773), else (HDR) a fullscreen unimported HDR subsurface. Effects/framegen skipped for an unimported frame are said once (`the game's frames cannot be imported by the compositor: shown zero-copy, %s skipped`).
   - Layer present order (:3051-3103): `vkp_apply_window_request()`; if no Look forces the pass and the game frame is an AHB -> `ahb_swapchain_present` (true zero-copy); else if a candidate draw -> effects on ? `sc_layer_present_pass` (effects result copied into the layer's own gralloc buffer) : `sc_layer_present` (one blit into a layer pool buffer); on success: track `sc_layer_in_flight()` max; exactly one draw above -> `sc_layer_present_overlay` with `vkp_map_draw` geometry (refusal -> hide layer, full copy-path `vkp_render`); no draw above -> hide overlay; base surface gets `vkp_base_black` (a black frame presented only when the base is not already black). Layer present failure -> `vkp_render` (copy path). **The layers go up before the base black present** (§7).
   - Otherwise `sc_layer_hide()` + `vkp_render(w, h, draws, n)` (copy path; effects + framegen run inside vk_present.c).
7. After a rendered scene (:3117-3134): `g_stat_frames++`; present-interval histogram; copy-path frames are registered under `vkp_last_frame_seq()` (`frame_register` :1269-1300: takes the drawn surfaces' presentation feedback and one ref + `reading` count on each drawn dmabuf); layer frames answer feedback now; undrawn surfaces' feedback is discarded; **all frame callbacks fire** (`fire_all_frames`); `retire_frames(0)` (a synchronous frame retires immediately). `wl_display_flush_clients` at the end.

### 4.3 Frames in flight and buffer release (COMP:1170-1325, 444-533)

- vk_present.c presents a copy-path frame and returns before the GPU is done (frame ring). The compositor keeps a `frame_work` per frame seq: its feedback list and buffer refs. `banner_frame_retired(seq, in_flight_ns)` (called by vk_present.c when the fence signals) sends `presented` (time = now), decrements `reading` and sends any **deferred release** (a buffer replaced while a frame still read it), counts `late_frames` when in_flight > 1.5 x refresh (:1248-1265).
- The oldest frame's fence is watched as a sync_file in the event loop (`vkp_frame_wait_fd()` dup, `arm_frame_fd` :1310-1319) so releases go out the moment the GPU finishes; without a sync_file the next tick's `retire_frames` sees it.
- `release_buffer(s, buffer, since)` (:503-533): no FPS limit -> immediate `wl_buffer.release` (mailbox contract), **except gamescope clients**, which are paced to `g_refresh_ns`; with a limit -> per-surface cadence `interval = 1e9 / limit`: `at = max(now, next_release + interval)`, capped at `now + interval * (pending + 1)`; queued in `g_pending_releases`, one `timerfd` (CLOCK_MONOTONIC, absolute) armed for the earliest; on expiry everything due within 0.3 ms is released (:476-491). Buffer destroy removes its pending release. The FPS limiter works only by delaying releases ("like the X11 IdleNotify pacer", WC:489-490).

### P1. Module API (every non-static function)

#### P1.1 Public types

`VPH`:

| Type | Def | Fields / values and meaning |
|---|---|---|
| `enum vkp_scale_mode` | `VPH:30-31` | `VKP_MODE_OFF=0`, `VKP_MODE_FIT=1`, `VKP_MODE_STRETCH=2`, `VKP_MODE_FILL=3`, `VKP_MODE_INTEGER=4`. Mirrors the app's `Container.FULLSCREEN_*` 1:1 (`VPH:27-29`). |
| `enum vkp_align` | `VPH:32` | `VKP_ALIGN_CENTER=0`, `VKP_ALIGN_TOP=1`, `VKP_ALIGN_BOTTOM=2` (`Container.ALIGN_*`). |
| `VKP_MOD_LINEAR` | `VPH:44` | `0x0000000000000000ULL` |
| `VKP_MOD_QCOM_COMPRESSED` | `VPH:45` | `0x0500000000000001ULL` (UBWC, `fourcc_mod_code(QCOM=0x05, 1)`, `VPH:43`) |
| `VKP_MOD_INVALID` | `VPH:46` | `0x00ffffffffffffffULL` (implicit modifier; `MOD_INVALID` alias `VP:26`) |
| `struct vkp_image` | opaque in `VPH:40`; body `VP:28-41` | `VkImage image; VkDeviceMemory mem; int w,h;` `int dmabuf` = imported from outside (dma-buf OR AHB), owned by the foreign queue family between uses; `int blit_dst` = layer-pool buffer this backend blits into (never a source); `void *map` = shm: persistent map; `VkDeviceSize offset,row_pitch` = shm layout; `int in_general` = shm: already moved PREINITIALIZED->GENERAL; `VkFormat fmt`; `int sampled` = created with SAMPLED usage (blend pass may read it); `int reading` = copy-path frames in flight that read it; `int doomed` = destroyed while read, freed when the last reader retires. |
| `struct vkp_draw` | `VPH:89-94` | `struct vkp_image *img;` `float sx,sy,sw,sh` = source rect in image pixels; `int dx,dy,dw,dh` = destination rect in SCENE pixels; `int blend` = translucent, composed source-over (blend_pass.h) instead of a blit. Draw order: first = bottom (`VPH:108`). |
| `struct vkp_perf` | `VPH:122-132` | Counters since the last `vkp_perf_take`, times in ns: `unsigned acquires, presents, waits;` `int64_t acquire_ns, acquire_max_ns` (vkAcquireNextImageKHR), `present_ns, present_max_ns` (vkQueuePresentKHR), `wait_ns, wait_max_ns` (vkWaitForFences on own work, via `timed_wait` `VP:156-161`); `unsigned base_presents` (black base frames presented), `base_kept` (layer frames that kept the black already there), `gpu_release_waits` (release fences imported as GPU waits), `slot_waits;` `int64_t slot_wait_ns, slot_wait_max_ns` (frames that had to wait for their ring slot). |
| `struct vkp_hdr_frame` | `VPH:163-168` | `const unsigned char *is_hdr` = per draw, 1 = image holds PQ BT.2020; `float peak_nits` = content peak for tone-map (0 -> 1000, `VP:1473`); `int tonemap` = 1: drawer HDR output switch off, tone-map to SDR, never PQ; `const struct banner_color *color` = topmost HDR draw's description (HDR10 swapchain metadata). |

`SCH`: `enum sc_layer_id { SC_LAYER_GAME = 0, SC_LAYER_OVERLAY = 1, SC_LAYER_COUNT = 2 }` (`SCH:77`); z = id + 1 (`SCH:76`).

`ASH`: no public struct; uses opaque `struct dmabuf_buffer` and `struct surface` from compositor.c (`ASH:38-39`). Internal records are in P6/P7.

External types used: `struct banner_color` (`banner_color.h:44-54`: `identity`, `primaries`, `tf`, `dataspace` (0 = none/sRGB), `has_st2086`, `red[2] green[2] blue[2] white[2]`, `max_lum`, `min_lum`, `has_cta861`, `max_cll`, `max_fall`, `text[256]`); `struct hdrc_params` (`hdr_compose.h:27-34`); `VKP_FG_MAX_GENERATIONS = 3` (`framegen_bridge.h:33`); `HDRC_MAX_RECTS = 6` (`hdr_compose.h:23`); `BANNER_ADATASPACE_UNKNOWN 0`, `BANNER_ADATASPACE_BT2020_PQ 163971072` (`banner_color.h:38-39`).

#### P1.2 vk_present.c (declared in `VPH`)

| Signature | Def | What it does | Callers | Thread / lock | Return |
|---|---|---|---|---|---|
| `void vk_present_set_driver(const char *driver_path, const char *library_name, const char *native_lib_dir)` | `VP:257-263` | `strdup`s the three strings (frees old). Used by `dev_init` -> `vk_loader_open` (`VP:439`). | `JNI:291` (nativeStartWithSurface) | any; must run before the first `dev_init` (unlocked globals) | - |
| `void vk_present_set_window(ANativeWindow *window)` | `VP:299-309` | Stores a pending window request under `g_req_lock`; if a previous request was never applied and is a different window, that superseded window is `ANativeWindow_release`d. Takes ownership of the caller's reference. NULL = surface gone. | `JNI:295` (start), `JNI:681`, `JNI:683` (nativeSetSurface) | any thread (UI); never blocks; lock held only for assignments (`VP:195-199`) | - |
| `int vkp_apply_window_request(void)` | `VP:311-333` | Takes the pending request. Same window as current -> releases the extra ref, returns 0. Else: `sc_layer_window_gone()`, `destroy_swapchain()`, `g_swap_hdr_unavailable=0`, release old `g_window`, set new, reset retry gate/log flag, logs `gpu` "screen surface attached" / "screen surface gone: presenting paused". | `VP:1806` (vkp_base_black), `VP:1892` (render_impl), `COMP:2981` (HDR route 1), `COMP:3064` (layer path), `COMP:3186` (on_vsync) | comp | 1 = window changed, 0 = nothing pending / same window |
| `int vkp_has_window(void)` | `VP:335-341` | Under `g_req_lock`: pending ? request != NULL : `g_window != NULL`. | `COMP:2728` | any | 1/0 |
| `int vkp_device_lost(void)` | `VP:343` | `g_dev_state == -2`. | no caller in the cpp tree (grep) | any (unsynchronised read) | 1 = lost |
| `void vk_present_set_scale_mode(int mode, int alignment)` | `VP:345-350` | Out-of-range mode -> `VKP_MODE_FIT`; out-of-range alignment -> CENTER; stores into `volatile int g_mode, g_align` (defaults STRETCH / CENTER, `VP:205`). Applied by `update_map` on the next frame. | `JNI:461` (nativeSetScaleMode) | any | - |
| `int vkp_output_to_scene(double ox, double oy, double *sx, double *sy)` | `VP:414-419` | Inverse of the current mapping, no clipping: `(o - off)/k`. | `COMP:4129`, `COMP:4156` (input mapping) | comp | 0 before a valid mapping (outputs untouched), 1 ok |
| `void vkp_output_size(int *w, int *h)` | `VP:421-424` | Returns `g_extent` (last swapchain extent; NOT reset by `destroy_swapchain`, so it keeps the previous size). | `COMP:4127`, `COMP:4154`, `SC:640` | comp | - |
| `const char *vkp_gpu_name(void)` | `VP:233` | `props.deviceName` copied at dev_init (`VP:498`); empty before. | `COMP:1040`, `COMP:2395`, `COMP:2403`, `blend_pass.c:175`, `effects_chain.c:550`, `hdr_compose.c:194` | any after init | static buffer |
| `int vkp_ready(void)` | `VP:675` | `dev_init()`. | `COMP:4581` (before `wl_display_create`) | comp | 0 = device up, -1 otherwise |
| `const char *vkp_modifier_name(uint64_t modifier)` | `VP:1007-1014` | "linear" / "qcom_compressed" / "implicit" (INVALID) / `"modifier %#llx"` in a static buffer (not reentrant). Header comment `VPH:47` omits "implicit". | `COMP:1025`, `COMP:1055`, `COMP:2388`; internal log lines | comp | string |
| `int vkp_dmabuf_modifiers(uint32_t drm_format, uint64_t *out, int max)` | `VP:1036-1067` | See P5.2. | `COMP:2371`, `COMP:2400` | comp; brings the device up | count (0 if device not up / no modifier import / no FormatProperties2) |
| `struct vkp_image *vkp_image_from_dmabuf(int fd, uint32_t drm_format, uint64_t modifier, int w, int h, uint32_t stride, uint32_t offset)` | `VP:1069-1072` | `vkp_image_import_dmabuf(..., 0)`. | `COMP:1000` | comp | image or NULL |
| `struct vkp_image *vkp_image_import_dmabuf(int fd, uint32_t drm_format, uint64_t modifier, int w, int h, uint32_t stride, uint32_t offset, int as_blit_dst)` | `VP:1076-1154` | See P5.1. `fd` is `dup`ed; caller keeps its fd. | `SC:456`, `VP:1071` | comp | image or NULL |
| `int vkp_image_is_dmabuf(const struct vkp_image *img)` | `VP:1074` | `img && img->dmabuf && !img->blit_dst` (true for AHB-imported client frames too). | `COMP:2741` (layer_candidate) | comp | 1/0 |
| `int vkp_gralloc_import(void)` | `VP:1156` | `dev_init()==0 && g_gralloc_import` (driver has no dma-buf modifier import but has AHB import). | `COMP:998`, `SC:425` | comp | 1/0 |
| `struct vkp_image *vkp_image_import_ahb(struct AHardwareBuffer *ahb, int w, int h, int as_blit_dst)` | `VP:1162-1230` | See P5.3. The AHB stays the caller's. | `COMP:999`, `SC:429` | comp | image or NULL |
| `struct vkp_image *vkp_image_create_shm(int w, int h)` | `VP:1246-1284` | See P5.4. | `COMP:950` | comp | image or NULL |
| `void vkp_image_upload_shm(struct vkp_image *img, const void *data, int stride)` | `VP:1288-1295` | Row memcpy into the mapped linear image. | `COMP:953` | comp; caller must not write an image a frame in flight reads (`COMP:943-948` checks `vkp_image_in_flight`) | - |
| `int vkp_image_width(const struct vkp_image *img)` / `int vkp_image_height(...)` | `VP:1297-1298` | `img ? w/h : 0`. | `COMP:945`, `COMP:2743-2744`, `SC:902`, `SC:1067` | any | px |
| `void vkp_image_destroy(struct vkp_image *img)` | `VP:1310-1315` | If `reading > 0`: set `doomed`, return (freed in `frame_retire`). Else `image_free` (`VP:1300-1308`: `blendp_forget_image`, unmap, destroy image, free memory if `g_dev`, then `free`). NULL-safe. | `COMP:721`, `COMP:947`, `COMP:1009`, `COMP:1591`, `SC:357`, `SC:517`, `VP:1281` | comp | - |
| `int vkp_image_in_flight(const struct vkp_image *img)` | `VP:1317` | `reading > 0`. | `COMP:946` | comp | 1/0 |
| `int vkp_render(int scene_w, int scene_h, const struct vkp_draw *draws, int n)` | `VP:2217-2219` | `render_impl(..., NULL, NULL)`; see P4. | `COMP:3087`, `COMP:3100`, `COMP:3106`; `VP:1780` | comp | 0 presented, -1 nothing presented |
| `int vkp_render_hdr(int scene_w, int scene_h, const struct vkp_draw *draws, int n, const struct vkp_hdr_frame *hf, int *how)` | `VP:2221-2224` | `render_impl` with `hf`. `*how` = 1 HDR10 swapchain, 2 tone-mapped, 0 HDR pass unavailable (drawn the plain way). | `COMP:2998` | comp | as vkp_render |
| `int vkp_render_plain(int scene_w, int scene_h)` | `VP:1778-1783` | Sets `g_plain_frame=1`, `vkp_render(w,h,NULL,0)`, clears flag: black frame, effects and frame generation skipped. | `VP:1812` only (header says compositor.c, but compositor calls `vkp_base_black`) | comp | as vkp_render |
| `int vkp_base_black(int scene_w, int scene_h)` | `VP:1805-1815` | Applies window request, `check_surface_changed()`; if `g_base_black && g_swapchain && g_window && g_dev_state==1` -> `base_kept++`, return 0 without drawing; else `vkp_render_plain`, `base_presents++` on success. | `COMP:2984`, `COMP:3097` | comp | 0 base is black, -1 no output |
| `void vkp_perf_take(struct vkp_perf *out)` | `VP:1817-1820` | Copy `g_perf`, zero it. | `COMP:4436` (10 s stats timer) | comp | - |
| `void vkp_set_async_copy(int on)` | `VP:1643` | `g_async_copy = !!on` (default 1, `VP:92`); copied into `g_async_mode` at dev_init (`VP:658`). | `JNI:412` | any, before the device comes up | - |
| `int vkp_async_copy(void)` | `VP:1644` | `g_async_mode`. | `COMP:4469` | comp | 1 async |
| `uint64_t vkp_last_frame_seq(void)` | `VP:1645` | `g_frame_seq` (last seq handed out by `frame_submitted`). | `COMP:3127` | comp | 0 before first |
| `int vkp_retire_frames(int wait_all)` | `VP:1546-1562` | See P4 "frame ring". | `COMP:1323` (retire_frames); `VP:285`, `VP:1587` | comp | number retired |
| `int vkp_frame_wait_fd(void)` | `VP:1647-1651` | Oldest in-flight frame with `sync == FRAME_SYNC_FD`: `fcntl(fd, F_DUPFD_CLOEXEC, 0)`. | `COMP:1314` (arm_frame_fd -> wl event source) | comp; caller owns/closes fd | fd or -1 |
| `int vkp_can_wait_sync_fd(void)` | `VP:1822` | `g_import_sem_fd != NULL && g_wait_sem != VK_NULL_HANDLE`. | `SC:520`, `VP:1830` | comp | 1/0 |
| `void vkp_reset_first_frame(void)` | `VP:2213-2215` | `g_first_frame_done = 0` (Steam client restart re-arms the loading screen, `VP:2210-2212`). | `JNI:389` | any (unsynchronised int) | - |
| `int vkp_surface_rotation_degrees(void)` | `VP:2231-2239` | From `g_surface_transform` captured at swapchain build: ROTATE_90/180/270 -> 90/180/270, anything else 0; -1 before the first swapchain. Not reset on teardown. | `SC:1024` | comp | degrees / -1 |
| `ANativeWindow *vkp_window(void)` | `VP:2241` | Current applied window. | `SC:565`, `SC:765` | comp | window or NULL |
| `void vkp_signal_first_frame(void)` | `VP:2243-2247` | One-shot: if not done, set done and `banner_on_first_frame()` (`JNI:92-104`, calls Java, logs logcat "first client frame presented -> notified app" `JNI:103`). | `SC:891`, `SC:919`, `SC:943`, `SC:999` | comp | - |
| `int vkp_update_map(int scene_w, int scene_h)` | `VP:2249-2255` | Guards (not lost, device up, window, sizes > 0); `check_surface_changed()`; `swap_init()` if no swapchain; `update_map`. Does NOT apply the window request. | `SC:588`, `SC:928`, `SC:963` | comp | 0 mapping valid, -1 otherwise |
| `int vkp_map_draw(const struct vkp_draw *d, int out[8])` | `VP:2263-2271` | Needs `g_map.valid`; `draw_to_blit` (mapping + clip, P4.3); `out = {src x0,y0,x1,y1, dst x0,y0,x1,y1}`. | `COMP:3082`, `VP:2260` | comp | 1 visible, 0 nothing visible / no mapping |
| `int vkp_map_rect(int img_w, int img_h, int scene_w, int scene_h, int out[8])` | `VP:2257-2261` | Fake draw of a `img_w x img_h` buffer over the whole scene (src full image, dst 0,0,scene_w,scene_h) -> `vkp_map_draw`. | `SC:589`, `SC:932`, `SC:965` | comp | as vkp_map_draw |
| `int vkp_blit_image(struct vkp_image *src, struct vkp_image *dst, int wait_fd)` | `VP:2276-2340` | Synchronous 1:1 copy into a layer pool buffer; see P4.10. `wait_fd` always consumed. | `SC:911`, `SC:1074` | comp | 0 done, -1 failed |
| `int vkp_pass_begin(int scene_w, int scene_h, const struct vkp_draw *draws, int n, int *rw, int *rh)` | `VP:2374-2376` | `pass_begin_impl(..., NULL, ...)`; see P4.11. | `SC:931` | comp | 0 = pass recorded (result `*rw x *rh`), -1 = not possible |
| `int vkp_pass_begin_hdr(int scene_w, int scene_h, const struct vkp_draw *draws, int n, const struct vkp_hdr_frame *hf, int *rw, int *rh)` | `VP:2378-2382` | `hf == NULL` -> -1; else `pass_begin_impl` with hf. | `SC:964` | comp | as above |
| `int vkp_pass_copy_to(struct vkp_image *dst, int wait_fd)` | `VP:2483-2537` | Appends the copy of the pass result into `dst`, submits, waits 1 s. `wait_fd` always consumed. | `SC:936`, `SC:978` | comp | 0 done, -1 failed |
| `void vkp_pass_abort(void)` | `VP:2539-2543` | If a pass is active: end the command buffer unsubmitted. | `SC:932`, `SC:935`, `SC:965`, `SC:977`, `VP:2389` | comp | - |
| `void banner_log(const char *tag, const char *fmt, ...)` | declared `VPH:221`, defined `COMP:87` | session log + logcat | everywhere | any (`g_log_lock`) | - |
| `void banner_set_session_log_dir(const char *dir)` | declared `VPH:224`, defined `COMP:70` | not part of the present side | JNI | before start | - |

Functions vk_present.c calls OUT to (must exist with these contracts in a Rust drop-in): `banner_frame_retired(uint64_t seq, int64_t in_flight_ns)` (`VP:95`, def `COMP:1248-1264`, releases the frame's buffers + presentation feedback; unknown seq ignored); `banner_on_first_frame(void)` (`VP:222`, def `JNI:92`); `sc_layer_window_gone()` (`VP:324`); effects: `vkp_effects_bind_device`, `vkp_effects_active`, `vkp_effects_blit_filter`, `vkp_effects_set_formats`, `vkp_effects_run` (`effects_chain.h:31,41,44,52,62`); framegen: `vkp_framegen_device_features`, `vkp_framegen_device_ready`, `vkp_framegen_device_lost`, `vkp_framegen_active`, `vkp_framegen_extra_images`, `vkp_framegen_note_acquire`, `vkp_framegen_run`, `vkp_framegen_presented`, `vkp_framegen_format_ok` (`framegen_bridge.h:39,64,67,69,74,77,82,86,91`); HDR: `hdrc_bind_device`, `hdrc_forget_image`, `hdrc_encode` (`hdr_compose.h:37,43,49`); blend: `blendp_bind_device`, `blendp_forget_image`, `blendp_begin_frame`, `blendp_set_in_flight`, `blendp_draw` (`blend_pass.h:15,18,20,23,28`); colour: `banner_color_requested`, `banner_color_sdr_white` (`banner_color.h:88,85`); loader: `vk_loader_open`, `vk_loader_load_instance`, `vk_loader_load_device`, `vk_loader_gipa`, global `g_vk` (`vk_loader.h:49-59`).

#### P1.3 sc_layer.c (declared in `SCH`)

| Signature | Def | What it does | Callers | Thread / lock | Return |
|---|---|---|---|---|---|
| `int sc_layer_available(void)` | `SC:544` | `load_api() == 0` (P6.1). | `AS:483` | comp | 1/0 |
| `void sc_layer_probe_dmabuf_fd(int fd)` | `SC:546-559` | One-shot (`static done`): `ioctl(fd, _IOWR('b',2,{u32 flags=1(READ); s32 fd=-1}))` = DMA_BUF_IOCTL_EXPORT_SYNC_FILE; logs result (`layer`), closes the exported fd. | `COMP:1002` (after a successful client import while `g_zero_copy`) | comp | - |
| `int sc_layer_can_tag_hdr(void)` | `SC:717` | `load_api()==0 && api.setBufferDataSpace`. | `wl_color_mgmt.c:1236` (HDR gate) | comp | 1/0 |
| `void sc_layer_hdr_symbols(char *out, size_t size)` | `SC:719-725` | "no display layers" or `"setBufferDataSpace yes\|NO, setHdrMetadata_smpte2086 yes\|no, setHdrMetadata_cta861_3 yes\|no, setDesiredHdrHeadroom yes (asked for per HDR frame: content peak / SDR white)\|no (Android < 15)"`. | `wl_color_mgmt.c:1285` | comp | - |
| `void sc_layer_set_frame_rate(float fps)` | `SC:148-150` | `atomic_store(&g_fps_want, fps > 0 ? fps : 0)`; applied by `apply_frame_rate` with the next transaction. | `JNI:441` (nativeSetLayerFrameRate) | any | - |
| `int sc_layer_present(struct vkp_image *src, int scene_w, int scene_h, const struct banner_color *color)` | `SC:899-922` | GAME layer, one blit into an 8-bit pool buffer (P6.5). | `COMP:3074` | comp | 0 shown or dropped, -1 unavailable |
| `int sc_layer_present_pass(const struct vkp_draw *draws, int n, int scene_w, int scene_h)` | `SC:924-946` | GAME layer, effects pass result (P6.5). | `COMP:3073` (called with `&dl.d[li], 1`) | comp | as above |
| `int sc_layer_present_hdr_scene(const struct vkp_draw *draws, int n, const struct vkp_hdr_frame *hf, int scene_w, int scene_h, const struct banner_color *color)` | `SC:958-1001` | GAME layer, whole scene composed into one 10-bit PQ picture (P6.5). | `COMP:2983` | comp | as above |
| `int sc_layer_present_ahb(AHardwareBuffer *ahb, int w, int h, int acquire_fd, void *token, int scene_w, int scene_h, const struct banner_color *color, uint32_t ahb_format)` | `SC:847-897` | GAME layer, zero-copy: the game's own AHB (P6.5). `acquire_fd` always consumed. | `AS:241` | comp | 0 on layer, 1 nothing on screen (layer hidden, buffer not taken), -1 unavailable |
| `int sc_layer_overlay_affordable(void)` | `SC:1039-1058` | Gate for a second layer (P6.9); logs on change. | `COMP:2853`, `COMP:3024`, `SC:1065` | comp | 1 affordable |
| `int sc_layer_present_overlay(struct vkp_image *src, const int geo[8], int translucent)` | `SC:1060-1081` | OVERLAY layer, 1:1 copy, cropped/placed by `geo` (P6.5). | `COMP:3083` | comp | 0 shown or dropped, -1 unavailable |
| `void sc_layer_hide(void)` | `SC:1096-1106` | Overlay retired (if it has a SurfaceControl), game layer hidden (if shown); logs once per call if anything was up. | `COMP:2997`, `COMP:3086`, `COMP:3105`; `SC:854`, `SC:906`, `SC:932`, `SC:965` | comp (header `SCH:66` says "safe at any time"; it takes no lock except inside add_complete) | - |
| `void sc_layer_hide_overlay(void)` | `SC:1108-1125` | Hide + retire the overlay SurfaceControl; arm the game layer's SurfaceControl swap. | `COMP:2982`, `COMP:3084`; `SC:1103` | comp | - |
| `void sc_layer_window_gone(void)` | `SC:1127-1132` | If API loaded: retire both SurfaceControls (overlay first), `drain_and_free_pools()` (blocks up to ~300 ms + 100 ms per fence). | `VP:324` | comp | - |
| `unsigned sc_layer_frames_take(void)` | `SC:1134-1138` | Frames put on a layer through own pool buffers since last call (incremented in `present_slot` `SC:814`). | `COMP:4414` | comp | count |
| `unsigned sc_layer_drops_take(void)` | `SC:841-845` | `g_pool_drops` since last call. | `COMP:4437` | comp | count |
| `int sc_layer_in_flight(void)` | `SC:834-839` | `g_pending_cb` under `g_lock`. | `COMP:3077` | comp | count |

#### P1.4 ahb_swapchain.c (declared in `ASH`)

| Signature | Def | What it does | Callers | Thread | Return |
|---|---|---|---|---|---|
| `void ahb_swapchain_init(struct wl_display *display)` | `AS:480-503` | List init; if `!sc_layer_available()` log and return (no global); event loop; `pipe2(O_CLOEXEC\|O_NONBLOCK)` release pipe + fd source; `wl_global_create(banner_ahb_v1, version 3)`; `g_advertised=1`; log; `ahb_swapchain_set_mode(g_zero_copy, 0)`. | `COMP:4622` | comp, at startup | - |
| `void ahb_swapchain_set_mode(int on, int live)` | `AS:446-478` | P7.6. | `AS:502`, `banner_ext.c:105` (host queue `HOST_ZERO_COPY`, from JNI `nativeSetZeroCopy` `JNI:370-376`) | comp | - |
| `int ahb_swapchain_last_frame_age_ms(void)` | `AS:262-267` | ms since `g_last_zero_copy_ns` (volatile int64), -1 never, clamped to INT32_MAX. | `JNI:382` | any | ms / -1 |
| `int ahb_swapchain_has_ahb(const struct dmabuf_buffer *b)` | `AS:205-207` | `*banner_dmabuf_ahb_slot(b) != NULL`. | `COMP:1026`, `COMP:1028`, `COMP:1037`, `COMP:2609`, `COMP:2766`, `COMP:3070` | comp | 1/0 |
| `int ahb_swapchain_present(struct dmabuf_buffer *b, struct surface *s, int scene_w, int scene_h)` | `AS:209-260` | P7.3. | `COMP:3071` | comp | 0 done (also when nothing of it is on screen), -1 unavailable |
| `int ahb_swapchain_defer_release(struct dmabuf_buffer *b, struct wl_resource *buffer, struct surface *s, int paced)` | `AS:269-280` | P7.4. | `COMP:899` (drop_dmabuf) | comp | 1 = release deferred (this module sends it), 0 = caller releases |
| `void ahb_swapchain_surface_gone(struct surface *s)` | `AS:282-286` | Clears `ab->surface` for records pointing at `s` (their deferred releases go out unpaced). | `COMP:1590` | comp | - |
| `unsigned ahb_swapchain_stats_take(void)` | `AS:288-292` | Zero-copy frames since last call. | `COMP:4413` | comp | count |
| `void ahb_swapchain_fence_stats_take(unsigned *client, unsigned *exported, unsigned *none, unsigned *ignored)` | `AS:294-300` | Acquire-fence sources since last call; NULL pointers skipped; all four zeroed. | `COMP:4442` | comp | - |
| `void ahb_swapchain_set_client_fence(int on)` | `AS:302` | `g_client_fence` (volatile, default 1 `AS:62`). | `JNI:749` | any | - |
| `int ahb_swapchain_advertised(void)` | `AS:304` | `g_advertised`. | `wl_color_mgmt.c:1237` | comp | 1/0 |
| `uint32_t ahb_swapchain_ahb_format(const struct dmabuf_buffer *b)` | `AS:306-309` | `ab->format` (AHARDWAREBUFFER_FORMAT_* from `AHardwareBuffer_describe`), 0 none. | `COMP:1050` | comp | format |
| `struct AHardwareBuffer *ahb_swapchain_ahb(const struct dmabuf_buffer *b)` | `AS:311-314` | `ab->ahb` (still owned by this module). | `COMP:998` | comp | AHB or NULL |
| `void ahb_swapchain_layer_released(void *token, int release_fd)` | `AS:190-201` | Queue `{id=(uint64_t)token, fd}` under `g_rel_lock` (growable array, initial cap 16, doubling), write 1 byte to the pipe. On realloc failure: close fd and DROP the event (buffer stays `on_layer`). | `SC:260` (binder), `SC:330` (comp) | any (binder) | - |

Hooks ahb_swapchain.c needs from compositor.c (`ASH:85-101`, defs): `banner_dmabuf_from_resource` (`COMP:1070`), `banner_dmabuf_fd` = plane 0 fd or -1 (`COMP:1071`), `banner_dmabuf_size` (`COMP:1072`), `banner_dmabuf_ahb_slot` = `&b->ahb_state` (`COMP:1073`), `banner_dmabuf_ref` (`COMP:1074`), `banner_dmabuf_unref` (`COMP:1075`), `banner_release_buffer(s, buffer, paced, since_ns)` (`COMP:1076-1079`: paced && s -> limiter `release_buffer`, else `wl_buffer_send_release` + perf note), `banner_request_redraw` (`COMP:4382` = `schedule_render`), `banner_surface_describe` (`COMP:1080`), `banner_surface_color` (`COMP:1081-1083`). Also `banner_client_name`, `banner_get_display` (`COMP:4380-4381`), `banner_ahb_format_name` (`banner_color.h:148`), and the global `volatile int g_zero_copy` (`COMP:356`, `extern` at `AS:30`).

### P2. Vulkan device setup (`dev_init`, `VP:435-673`)

State machine: `g_dev_state` 0 = not tried, 1 = ok, -1 = failed (permanent, never retried), -2 = lost (`VP:45`). `dev_init` returns 0 only when state is 1 (`VP:436`); every public entry that needs the device calls it lazily (`vkp_ready`, imports, `render_impl`, `vkp_update_map`, `pass_begin_impl`, `vkp_blit_image`, `vkp_dmabuf_modifiers`). First call is `vkp_ready()` from `banner_wayland_run` before any client can connect (`COMP:4579-4581`, "loading Turnip the first time can take many seconds").

**Driver selection** (`VP:439`, `vk_loader.c:17-47`): `vk_loader_open(g_driver_path, g_library_name, g_native_lib_dir)`. When all three are non-NULL: `mkdir("<driver_path>temp", 0770)` and `adrenotools_open_libvulkan(RTLD_LOCAL|RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, tmpdir, native_lib_dir, driver_path, library_name, NULL, NULL)` (`vk_loader.c:19-29`); otherwise or on failure `dlopen("libvulkan.so", RTLD_LOCAL|RTLD_NOW)` (`vk_loader.c:31-36`). Then `vkGetInstanceProcAddr` by dlsym and the global/instance/device tables (`vk_loader.h:12-42`) are resolved through it (`vk_loader.c:43-60`). Failure -> `LOGE "present: vk_loader_open failed"`, state -1 (`VP:439-441`).

**Instance** (`VP:443-478`):
- Extensions: `VK_KHR_surface`, `VK_KHR_android_surface` (always). `VK_EXT_swapchain_colorspace` only when `banner_color_requested()` (HDR session) AND the loader lists it (enumerated with `EnumerateInstanceExtensionProperties`) -> `g_colorspace_ext=1`; logged `color` "compositor instance enables|has no VK_EXT_swapchain_colorspace ..." (`VP:449-465`).
- `VkApplicationInfo{pApplicationName="banner-wayland-present", apiVersion=VK_API_VERSION_1_3}` (`VP:468-470`; 1.3 because the frame-generation probe queries Vulkan12Features, `VP:466-467`). No layers. `vk_loader_load_instance(g_inst)`.

**Physical device + queue family** (`VP:480-503`): enumerate up to 8 devices (`VP:483`); for each, up to 16 queue families (`VP:489`); pick the FIRST device that has a family with `VK_QUEUE_GRAPHICS_BIT`, and that first graphics family (`VP:486-493`). Present support is not checked here (only at swapchain build, `VP:790-792`). Logs `gpu` "compositor renders on %s with %s" (deviceName, library name or "the system Vulkan driver") and "driver folder %s" (`VP:499-501`). Saves `VkPhysicalDeviceMemoryProperties g_memprops` (`VP:503`).

**Device extensions** (array capacity 12, `VP:511`):

| Extension | Required? | Condition / effect | Cite |
|---|---|---|---|
| `VK_KHR_swapchain` | always | first entry | `VP:511` |
| `VK_KHR_external_memory_fd`, `VK_EXT_external_memory_dma_buf`, `VK_EXT_image_drm_format_modifier`, `VK_KHR_image_format_list` | optional each | each enabled if listed; missing ones `LOGE "present: driver MISSING %s (dmabuf import will fail)"`. `g_dmabuf_mods = fd && dma_buf && drm_format_modifier` (image_format_list not part of it) | `VP:509-523` |
| `VK_ANDROID_external_memory_android_hardware_buffer` | optional | only when `!g_dmabuf_mods` and listed -> `g_gralloc_import=1` | `VP:524-527` |
| `VK_EXT_queue_family_foreign` | optional | only in that same gralloc branch. NOTE: the dma-buf path never enables it although it uses `VK_QUEUE_FAMILY_FOREIGN_EXT` in barriers (`VP:1994`, `VP:2293-2298`, `VP:2319`, `VP:2498`, `VP:2516`) | `VP:528` |
| `VK_EXT_hdr_metadata` | optional | only when `banner_color_requested()` and listed | `VP:538-542` |
| `VK_KHR_external_semaphore_fd` | optional | release fences as GPU waits | `VP:545-546` |
| `VK_KHR_external_fence_fd` | optional | frame fences as sync_files (avoids KGSL zero-timeout bug) | `VP:551-552` |
| `VK_KHR_global_priority`, else `VK_EXT_global_priority` | optional | first one listed | `VP:557-559` |

Log when `!g_dmabuf_mods`: `gpu` "the compositor's driver (%s) has no dma-buf modifier import: game frames come in as gralloc buffers (...)" or "... can import neither dma-bufs with modifiers nor gralloc buffers: only shared-memory (wl_shm) windows can be shown" (`VP:530-536`).

**Queue + features** (`VP:562-600`): one queue, family `g_qfam`, priority `1.0f`; `pNext = VkDeviceQueueGlobalPriorityCreateInfoEXT{globalPriority = VK_QUEUE_GLOBAL_PRIORITY_HIGH_EXT}` when a global-priority extension was found. Device features: none of its own; `VkDeviceCreateInfo.pNext = vkp_framegen_device_features(g_inst, vk_loader_gipa(), g_pd)` (LSFG memory-model / storage-image feature chain or NULL, `VP:572-573`). Retry ladder:
1. Create with everything.
2. Failed and a gp extension: log `gpu` "compositor queue priority: high refused by the driver (%s); default priority", drop the priority struct (the extension NAME stays in the list), retry (`VP:578-585`).
3. Still failed and fg features: log `framegen` "the driver refused the LSFG feature set (%s); device created without it", drop pNext, retry (`VP:586-592`).
4. Still failed: `LOGE "present: vkCreateDevice failed"`, state -1 (`VP:593-595`).
Then log `gpu` "compositor queue priority: high (%s): the screen blit runs ahead of the game's queued GPU work" or "compositor queue priority: default (this driver has no VK_KHR_global_priority)" (`VP:596-600`; nothing extra if the refusal line was already written).

**After the device** (`VP:601-672`):
- `vk_loader_load_device(g_dev)`; `GetDeviceQueue(g_qfam, 0)`.
- Gralloc branch: `vkGetAndroidHardwareBufferPropertiesANDROID` via `GetDeviceProcAddr`; missing -> `g_gralloc_import=0` and `banner_log("error", ...)` (`VP:603-611`).
- `vkGetFenceFdKHR` -> `g_get_fence_fd` (`VP:612-613`).
- `vkImportSemaphoreFdKHR` -> `g_import_sem_fd` + one binary semaphore `g_wait_sem`; either missing -> both cleared (`VP:614-621`). Log `perf` "layer buffers: the display's release fences are waited for on the GPU (VK_KHR_external_semaphore_fd)|on the CPU (...)" (`VP:622-624`).
- `vkSetHdrMetadataEXT` -> `g_set_hdr_metadata` (`VP:625-626`); HDR sessions log `color` "compositor device enables|has no VK_EXT_hdr_metadata ..." (`VP:627-630`).
- Command pool `RESET_COMMAND_BUFFER_BIT` (`VP:632-635`); `g_cmds[MAX_PRESENTS]` primary (layer path uses only `g_cmds[0]`) and `g_fence` unsignalled (`VP:636-641`).
- Frame ring: for each of `FRAME_SLOTS`(2) slots, `MAX_PRESENTS`(4) command buffers and a fence; the fence has `VkExportFenceCreateInfo{SYNC_FD}` when `g_get_fence_fd` (`VP:644-657`). Failure -> `LOGE "present: frame ring objects failed"`, state -1.
- `g_async_mode = g_async_copy`; log `gpu` "copy path: synchronous (BANNER_WAYLAND_ASYNC_COPY=0: ...)" / "asynchronous (2 frames in flight; frame fences watched as sync files)" / "asynchronous (2 frames in flight; no VK_KHR_external_fence_fd, frame fences polled with 2 ms waits)" (`VP:658-661`).
- `blendp_set_in_flight(g_async_mode ? FRAME_SLOTS : 0)` (`VP:663`); `vkp_effects_bind_device`, `hdrc_bind_device`, `blendp_bind_device` (`VP:665-667`); `g_dev_state = 1`; `reset_sync()` (creates all acquire/render-done semaphores, `VP:269-280`); `init_black_image()` (P4.6); `vkp_framegen_device_ready(g_dev, g_queue, g_qfam, fg_features != NULL)` (`VP:671`).

**Memory type selection** (`memory_type`, `VP:910-915`): first index whose bit is in `bits` and whose property flags contain all of `want`. Used: DEVICE_LOCAL (fallback any) for the black image / scene / HDR images (`VP:931-932`, `VP:1397-1398`, `VP:1426-1427`); HOST_VISIBLE|HOST_COHERENT for shm (`VP:1266-1267`, no fallback: failure = NULL image). Imports use the first set bit of the allowed mask (no property preference) (`VP:1124-1126`, `VP:1203-1206`).

Not destroyed anywhere in these files: instance, device, pool, semaphores (except at `reset_sync`), black image (no teardown path exists in vk_present.c).

### P3. Swapchain on the ANativeWindow

**Window handoff** (`VP:195-202`, `VP:299-341`): UI thread -> `vk_present_set_window(w)` only writes `g_req_window/g_req_pending` under `g_req_lock` (released superseded unused window). Comp thread -> `vkp_apply_window_request()` (callers in P1.2) swaps `g_window`; before that it retires the layers (`sc_layer_window_gone`) and destroys the swapchain + VkSurface; the new swapchain is created lazily by the next `swap_init`. `g_req_lock` is never held across a Vulkan call.

**Build** (`swap_init` `VP:679-698`, `swap_init_locked` `VP:783-908`):
- `swap_init`: no window -> -1. Retry gate: if `now < g_swap_retry_at_ns` -> -1. On failure: `destroy_swapchain()`, retry no sooner than +500 ms, `LOGE "present: no swapchain on the screen surface; retrying every 0.5 s"` once per streak (`VP:691-696`); success resets gate and flag.
- Surface: `vkCreateAndroidSurfaceKHR{window = g_window}` (`VP:785-789`); `GetPhysicalDeviceSurfaceSupportKHR(g_pd, g_qfam)` must be true (`VP:790-792`).
- Caps (`VP:794-803`): stores `g_surface_transform = caps.currentTransform`, `g_surface_transform_known = 1`, `g_caps_extent = caps.currentExtent`, `g_surface_checked_ns = now`.
- Formats: full list, heap-allocated (`VP:807-813`, a fixed array dropped the 10-bit rows on the Fold, `VP:804-806`). HDR sessions log the list once (and again for every HDR want), `log_surface_formats` (`VP:816-819`, `VP:752-781`).
- **SDR format/colour space = `fmts[0]`, the first pair the surface lists; no preference order** (`VP:814-815`). Which pair that is on each device: UNCLEAR (runtime-dependent).
- **HDR10** (`VP:824-850`) when `g_swap_hdr_want` (set by `render_impl` `VP:1906-1913`: `hf && !hf->tonemap && g_colorspace_ext && !g_swap_hdr_unavailable`): first pair with `colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT` in format order `A2B10G10R10_UNORM_PACK32, A2R10G10B10_UNORM_PACK32, R16G16B16A16_SFLOAT, R8G8B8A8_UNORM, B8G8R8A8_UNORM` (`VP:826-828`). Found -> `g_swap_is_hdr=1`, log `color` "screen swapchain built as HDR10 (format %d %s, HDR10_ST2084): ..." (+ banding note for 8-bit). None -> `g_swap_hdr_unavailable=1` (until the next window change, `VP:326`), log "the screen surface lists no HDR10 swapchain format among its %u ..." and build SDR.
- `g_swap_fmt = chosen.format` (`VP:852`).
- Extent: `caps.currentExtent`; if width == `0xFFFFFFFF` -> `ANativeWindow_getWidth/Height(g_window)` (`VP:854-858`).
- Image count: `g_swap_extra = vkp_framegen_extra_images()` (multiplier-1 while armed, else 0); `minImageCount = caps.minImageCount + 1 + g_swap_extra`, clamped to `caps.maxImageCount` when nonzero (`VP:861-863`).
- Pre-transform: `VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR` if supported, else `caps.currentTransform` (`VP:870-872`). Content is never rotated by us; the presentation engine rotates (comment `VP:865-869`). Consequence: SUBOPTIMAL every frame on a rotated panel (`VP:2183-2188`).
- `VkSwapchainCreateInfoKHR` (`VP:874-881`): `imageArrayLayers=1`, `imageUsage = TRANSFER_DST | COLOR_ATTACHMENT` (COLOR_ATTACHMENT: the blend pass draws into it), `EXCLUSIVE`, `compositeAlpha = OPAQUE`, `presentMode = FIFO` (only mode ever used), `clipped = VK_TRUE`, no `oldSwapchain`.
- HDR10 create refused -> log `color` "the driver refused the HDR10 swapchain (%s): ...", `g_swap_hdr_unavailable=1`, rebuild immediately with `fmts[0]` (`VP:883-895`). Failure -> `SWLOGE "present: vkCreateSwapchainKHR failed (%d)"` (`VP:896-900`).
- Images: `GetSwapchainImagesKHR` into heap array `g_images`, count `g_nimg` (`VP:901-903`). Log `gpu` "screen output %ux%u, %u buffers, vsync%s" (`VP:905-906`).

**Teardown** (`destroy_swapchain`, `VP:282-297`): `g_base_black=0`; if device ok: `vkp_retire_frames(1)` (all in-flight frames, bounded 1 s each), `vkDeviceWaitIdle`, `reset_sync()` (all semaphores recreated), `blendp_forget_image` for every swapchain image, destroy swapchain, `g_swap_md_identity=0`, destroy the VkSurfaceKHR too, free image array. Every rebuild therefore recreates the VkSurfaceKHR.

**Recreate triggers**:

| Trigger | Where | Action |
|---|---|---|
| Window change | `vkp_apply_window_request` `VP:324-326` | layers retired, swapchain + surface destroyed, `g_swap_hdr_unavailable=0` |
| Frame generation wants a different present count | `render_impl` `VP:1898-1902` | log `gpu` "frame generation now wants %d present%s per frame: rebuilding the swapchain", destroy |
| HDR want != current HDR-ness | `render_impl` `VP:1907-1912` | log `color` (3 variants), destroy |
| OUT_OF_DATE / SURFACE_LOST on acquire | `acquire_image` `VP:1761-1766` | log `gpu` "screen surface %s on acquire: rebuilding the swapchain", destroy; rebuild + retry once only on the frame's first acquire, first attempt |
| other acquire error (not TIMEOUT/NOT_READY) | `VP:1767-1770` | log `error` "present: acquire %d failed (%s %d)", destroy |
| acquire TIMEOUT / NOT_READY | `VP:1768` | logged, frame dropped, swapchain kept |
| submit failure | `VP:2144-2149` | not lost: `LOGE "present: submit %d/%d failed (%d)"`, destroy (acquired image never presented) |
| OUT_OF_DATE / SURFACE_LOST on present | `VP:2178-2182` | log `gpu` "screen surface %s on present: rebuilding the swapchain", destroy, return -1 |
| other present error | `VP:2189-2192` | log `error` "present: vkQueuePresentKHR failed (%s %d)", destroy |
| SUBOPTIMAL (acquire or present) | `VP:2183-2188` | ignored; logged once `gpu` "surface reports SUBOPTIMAL (panel rotation); presenting as is" |
| Surface size/transform changed while nothing is presented (layer mode) | `check_surface_changed` `VP:1789-1803`, called from `vkp_base_black` (`VP:1807`) and `vkp_update_map` (`VP:2251`) only, at most every 100 ms | compares `caps.currentExtent` and `caps.currentTransform` with the values stored at build; log `gpu` "screen surface changed (%ux%u -> %ux%u, transform %d -> %d): rebuilding the swapchain", destroy |
| Device lost | `device_lost` `VP:1656-1672` | swapchain + surface destroyed without wait idle; never rebuilt |

Who creates swapchains: `acquire_image` (first acquire, `VP:1751`), `vkp_update_map` (`VP:2252`), `pass_begin_impl` (`VP:2391`). So the layer path builds (and needs) the base swapchain for its mapping even when nothing is presented on it.

**Rotation info for the layer path**: `vkp_surface_rotation_degrees()` (`VP:2231-2239`) from `currentTransform`; used by the overlay gate (P6.9).

**HDR metadata on the swapchain** (`VP:1923-1927`, `send_hdr_metadata` `VP:1853-1885`): after the first acquire, if `g_swap_is_hdr && hf && hf->color && identity != g_swap_md_identity`: without `vkSetHdrMetadataEXT` log once "HDR10 swapchain without the game's metadata ..."; description with neither ST2086 nor CTA-861.3 -> log once per identity, nothing set; else `VkHdrMetadataEXT` (display primaries R/G/B, white point, max/min luminance from ST2086; maxCLL/maxFALL from CTA-861.3) via `g_set_hdr_metadata(g_dev, 1, &g_swapchain, &md)`, log `color` "HDR10 swapchain: the game's metadata set via VK_EXT_hdr_metadata (image description #%u: %s)". `g_swap_md_identity` reset to 0 on every teardown (`VP:291`).

### P4. Per-frame render/present flow

(The compositor-side route choice per scene is §4.2.)

#### P4.2 `render_impl(scene_w, scene_h, draws, n, hf, how)` step by step (`VP:1889-2208`)
1. `*how = 0`; `vkp_apply_window_request()`; lost -> -1; `dev_init()` fail, no window, or scene size <= 0 -> -1 (`VP:1891-1894`).
2. Frame-gen extra-image change -> rebuild (`VP:1898-1902`). HDR-want change -> rebuild; `g_swap_hdr_want = want_hdr` (`VP:1906-1913`).
3. `fs = frame_take()` (P4.8; may block on the slot's previous frame) (`VP:1916-1917`).
4. `acquire_image(fs, 0, first=1, &img, &ar)`; failure -> return -1 (`VP:1921`). See P4.4.
5. `update_map(scene_w, scene_h)` (P4.3) (`VP:1922`). HDR metadata hand-off (P3) (`VP:1924-1927`).
6. Decide (`VP:1934-1962`): `fx = !g_plain_frame && vkp_effects_active()`, `fg = !g_plain_frame && vkp_framegen_active()`. `deep` (FP16 frame generation of HDR) = `hf && n>0 && fg && g_swap_is_hdr && !hf->tonemap && vkp_framegen_format_ok(R16G16B16A16_SFLOAT) && ensure_img(&g_fgscene, scene, FP16, CA|SAMPLED|TSRC|TDST)==0`; logged on change (`VP:1944-1957`). `pass = deep || ((fx || fg || (hf && n>0)) && ensure_scene_image(scene_w, scene_h)==0)`. `scene_img = deep ? g_fgscene.img : g_scene.img`; `scene_fmt = deep ? FP16 : R8G8B8A8_UNORM`; `blit_filter = vkp_effects_blit_filter()` (NEAREST for scaling mode 2, else LINEAR, `effects_chain.h:43-44`). If `ensure_scene_image` fails, `pass = 0` and the frame takes the direct path (no effects / fg).
7. Record `fs->cmds[0]` (reset, ONE_TIME_SUBMIT); `blendp_begin_frame()` (`VP:1964-1969`).
8. Source barriers, one per distinct image (`VP:1977-2009`): destination (scene image on the pass, swapchain image on the direct path) `UNDEFINED -> TRANSFER_DST_OPTIMAL`. dma-buf/AHB images (`im->dmabuf`): `UNDEFINED -> TRANSFER_SRC_OPTIMAL`, queue-family acquire `VK_QUEUE_FAMILY_FOREIGN_EXT -> g_qfam`, dst access TRANSFER_READ (every frame; never released back to FOREIGN on this path). shm images not yet in GENERAL: `PREINITIALIZED -> GENERAL`, src HOST_WRITE, then `in_general = 1` (only once per image). Stages `HOST | TOP_OF_PIPE (| ALL_COMMANDS if pass) -> TRANSFER`. (`bars` calloc not NULL-checked here, `VP:1977`; it is in the pass path `VP:2413`.)
9. Clear (`VP:2017-2039`): unless `hf && pass`, look top-down for an opaque (`!blend`) draw with an image covering the whole scene (`dx<=0, dy<=0, dx+dw>=scene_w, dy+dh>=scene_h`); map it (`draw_to_scene_blit` on the pass, `draw_to_blit` direct). Pass + covered: no clear at all. Direct + covered: `record_bars_clear` blits the 16x16 black image into up to 4 bar rectangles outside the picture (P4.6). Otherwise: `vkCmdClearColorImage` black `{0,0,0,1}` on the whole target. Then a TRANSFER_WRITE->TRANSFER_WRITE memory barrier.
10. Scene draws (`VP:2045-2061`): if `hf && pass && n>0` -> `compose_hdr(cmd, draws, n, hf, scene_w, scene_h, scene_img, scene_fmt, g_swap_is_hdr ? HDRC_OUT_PQ : HDRC_OUT_SDR)` (P4.7); success -> `hdr_how = g_swap_is_hdr ? 1 : 2`, `drawn = n`. Else each draw with an image: pass -> `draw_to_scene_blit` (1:1, clipped to scene) into the scene image, filter LINEAR, target fmt `scene_fmt`; direct -> `draw_to_blit` (mapped, clipped to region) into the swapchain image, filter `blit_filter`, target fmt `g_swap_fmt`, target size = extent. `record_draw` (`VP:1362-1371`): `d->blend && im->sampled` -> `blendp_draw(cmd, src, fmt, w, h, src_general=!dmabuf, target, target_fmt, tw, th, &blit)`; if that returns non-0, or not blend: `vkCmdBlitImage(src, dmabuf ? TRANSFER_SRC_OPTIMAL : GENERAL, target, TRANSFER_DST_OPTIMAL, 1, &blit, filter)`. `drawn` counts recorded draws.
11. Direct path end (`VP:2067-2074`): swapchain image `TRANSFER_DST -> PRESENT_SRC_KHR` (src TRANSFER_WRITE, stage TRANSFER -> BOTTOM_OF_PIPE).
12. Pass path (`VP:2075-2112`):
    - Effects if `fx`: `mapped_w = (int)(scene_w*kx + 0.5f)`, `mapped_h = (int)(scene_h*ky + 0.5f)`; `vkp_effects_set_formats(scene_fmt, scene_fmt)`; `result = vkp_effects_run(cmd, scene_img, scene_w, scene_h, mapped_w, mapped_h, &rw, &rh)`, result layout TRANSFER_SRC_OPTIMAL. Without fx: `result = scene_img`, `rw x rh = scene size`, layout TRANSFER_DST_OPTIMAL.
    - Hand-off barrier result `-> GENERAL` (src MEMORY_WRITE, dst TRANSFER_READ|SHADER_READ; ALL_COMMANDS -> TRANSFER|COMPUTE_SHADER).
    - Frame generation if `fg`: `ngen = vkp_framegen_run(cmd, result, VK_NULL_HANDLE, rw, rh, scene_fmt, gens)`, clamped 0..3. Generated images are GENERAL, rw x rh.
    - `record_screen_blit(cmd, ngen ? gens[0] : result, rw, rh, scene_w, scene_h, img, blit_filter)` (P4.5).
13. `EndCommandBuffer` (`VP:2113`).
14. Submit + present loop (`VP:2119-2160`): `presents = 1 + ngen`; `ResetFences(fs->fence)`. For k = 0..presents-1: k>0 -> `acquire_image(fs, k, first=0)` (never rebuilds; failure -> log `framegen` "present %d/%d: no swapchain image; the frame ends early", `pr = OUT_OF_DATE`, break), SUBOPTIMAL remembered, record `fs->cmds[k]` with `record_screen_blit(k < ngen ? gens[k] : result)`. Submit `{wait fs->acqs[k] at TRANSFER stage, cmds[k], signal fs->rnds[k]}`, fence only on the last one. Submit error: DEVICE_LOST -> `device_lost("submit")`, else `LOGE "present: submit %d/%d failed (%d)"`; if not lost `destroy_swapchain()`; return -1 (frame NOT registered in the ring). `vkQueuePresentKHR{wait fs->rnds[k], swapchain, img}` timed into `g_perf.present_*`; `presented_gen++` for k < ngen; break on OUT_OF_DATE / SURFACE_LOST / DEVICE_LOST. Order: generated frames first, the real frame last; FIFO spaces them on consecutive vblanks, no sleeps (`VP:2115-2118`).
15. Early end: if the fence-carrying submit never happened, an empty `QueueSubmit` with the fence (`VP:2161-2166`).
16. Wait policy (`VP:2170-2175`): `async = g_async_mode && !pass`. Not async: `timed_wait(fs->fence, UINT64_MAX)` (unbounded), then `vkp_framegen_presented(presented_gen)` if fg. Async: return without waiting.
17. `frame_submitted(fs, draws, n, async, fr == VK_SUCCESS)` (P4.8) (`VP:2176`).
18. Errors after submit (`VP:2177-2193`): DEVICE_LOST (wait or present) -> `device_lost("present")`, -1. OUT_OF_DATE/SURFACE_LOST -> rebuild, -1. SUBOPTIMAL -> ok (logged once). Other -> log + rebuild, -1.
19. `g_base_black = (g_plain_frame && n == 0 && !hf)` (`VP:2198`).
20. First frame: `drawn && !g_first_frame_done` -> set, `banner_on_first_frame()` (`VP:2202-2205`). Plain/black frames never fire it.
21. `*how = hdr_how`, return 0.

#### P4.3 Scene -> output mapping
`update_map(scene_w, scene_h)` (`VP:375-412`), mirror of `ViewTransformation.update` (`app/src/main/java/com/winlator/star/renderer/ViewTransformation.java:49-90`); cached in `g_map` (`VP:209-214`) until scene size, extent, mode or align change:
- `W,H` = `g_extent`; `half = H/2`; region: TOP `(0,0,W,half)`, BOTTOM `(0,half,W,H-half)`, else `(0,0,W,H)`.
- `sx = rw/scene_w`, `sy = rh/scene_h` (float).
- STRETCH: `kx=sx, ky=sy, off=(rx,ry)`.
- else `aspect` = FILL: `max(sx,sy)`; INTEGER: `max(1, (float)(int)min(sx,sy))`; OFF/FIT/default: `min(sx,sy)`. `kx=ky=aspect`; `off_x = rx + (int)((rw - scene_w*aspect)*0.5f)`, `off_y = ry + (int)((rh - scene_h*aspect)*0.5f)` (integer truncation as in Java).
- Logs `screen` "%s, %s: %dx%d scene shown %dx%d at %d,%d on the %dx%d output" with mode names "off (letterbox)/fit/stretch/fill/integer" and "top/bottom/center" (`VP:352-368`, `VP:408-411`).

`map_draw(d, kx, ky, off_x, off_y, L, T, R, B, *blit)` (`VP:1322-1347`): dst float rect `off + d*k`; src float rect from `sx,sy,sw,sh`; reject empty; clip dst to `[L,R]x[T,B]` and trim src proportionally; dst rounded `(int)(x+0.5f)`; src `x0,y0` truncated, `x1,y1` rounded, clamped to `[0,img w/h]`; reject empty after rounding; blit `{src x0,y0 -> x1,y1, dst ...}`, depth 0..1. `draw_to_blit` (`VP:1349-1354`): clip = region, R/B clamped to extent (FILL overflow cut). `draw_to_scene_blit` (`VP:1357-1359`): k=1, off=0, clip `[0,scene]`.

#### P4.4 Acquire (`acquire_image`, `VP:1749-1772`)
Loop: no swapchain -> only the first acquire may `swap_init()`. `vkAcquireNextImageKHR(timeout = 1000000000 ns (1 s), semaphore fs->acqs[k], no fence)`, timed into `g_perf.acquire_*`; first acquire also feeds `vkp_framegen_note_acquire(acq_ns)`. SUCCESS/SUBOPTIMAL -> 0. DEVICE_LOST -> `device_lost("acquire")`. OUT_OF_DATE/SURFACE_LOST -> log, destroy, retry once only when `first && attempt == 0`. TIMEOUT/NOT_READY -> -1 (swapchain kept). Other -> destroy, -1.

#### P4.5 `record_screen_blit` (`VP:1701-1742`)
Barriers: swapchain image `UNDEFINED -> TRANSFER_DST`; `src` `GENERAL -> GENERAL` (MEMORY_WRITE -> TRANSFER_READ) (ALL_COMMANDS -> TRANSFER). Mapping: fake draw of `src_w x src_h` standing for the whole scene (`sx..sh = 0,0,src_w,src_h`, `dx..dh = 0,0,scene_w,scene_h`) through `draw_to_blit`. If mapped and `record_bars_clear` works: only bars black; else full clear. Memory barrier, `vkCmdBlitImage(src GENERAL -> swapchain TRANSFER_DST, filter)` when mapped, then `TRANSFER_DST -> PRESENT_SRC_KHR`.

#### P4.6 Black image and letterbox bars
`init_black_image` (`VP:920-972`): 16x16 (`BLACK_DIM`, `VP:132`) R8G8B8A8_UNORM OPTIMAL, usage TRANSFER_SRC|TRANSFER_DST, device-local; cleared to `{0,0,0,1}` with `g_cmds[0]` + `g_fence` (1 s wait), left in TRANSFER_SRC_OPTIMAL; `g_black_state = 1` on success, else -1 and log `gpu` "letterbox black image unavailable: the whole output is cleared every copy-path frame". `record_bars_clear(cmd, img, covered)` (`VP:978-1005`): normalise + clamp the covered dst rect to the extent; up to 4 rects (top full width, bottom full width, left and right between y0..y1); none -> 1 (nothing to clear); one `vkCmdBlitImage(black 0,0..16,16 -> each rect, NEAREST)`; returns 0 when no black image (caller clears whole image).

#### P4.7 HDR compose path (`compose_hdr`, `VP:1450-1500`)
Needs `hf && hf->is_hdr && n > 0`. `g_mixed` = scene-size `A2B10G10R10_UNORM_PACK32` image (usage TDST|SAMPLED|TSRC|CA; `ensure_img` `VP:1410-1443` recreates on size/format change and logs `color` "%s image %dx%d (%s)"). Barrier `UNDEFINED -> TRANSFER_DST` (src SHADER_READ at FRAGMENT), clear black, barrier. `hdrc_params{mode, sdr_white_nits = banner_color_sdr_white(), peak_nits = hf->peak_nits > 0 ? : 1000}`. Every draw blitted 1:1 into the mixed image via `record_draw` (target fmt HDR_FMT, LINEAR); "A blit converts UNORM to UNORM by value" (`VP:1478`). `lowest_hdr` = lowest (first) index with `is_hdr`. Rects listed from the top draw down to `lowest_hdr`, up to `HDRC_MAX_RECTS` (6), `hdr_mask` bit for HDR rects; overflow logged once "HDR composition: more than %d windows are stacked over the HDR game - the lowest ones are treated as SDR". Then `hdrc_encode(cmd, g_mixed.img, out, out_fmt, scene_w, scene_h, &p)`; its return is compose_hdr's (`out` left in TRANSFER_DST_OPTIMAL, `hdr_compose.h:45-50`). In `render_impl` `out` is the scene image (RGBA8, or FP16 when deep; `ensure_scene_image` gives it COLOR_ATTACHMENT for this, `VP:1391`).

Images owned here: `g_scene` (RGBA8, TDST|TSRC|SAMPLED|CA, `VP:1383-1407`, log `effects` "scene image %dx%d for the effect chain"), `g_mixed`, `g_hdrscene` (pass HDR picture, A2B10G10R10, CA|SAMPLED|TSRC|TDST), `g_fgscene` (FP16). Recreated only on size/format change; before destroy, `hdrc_forget_image` + `blendp_forget_image`. Never destroyed otherwise.

#### P4.8 Frame ring, async copy, wait fds, retire
Ring: `FRAME_SLOTS = 2` slots (`VP:74`), each `cmds[4]`, `acqs[4]`, `rnds[4]` (binary semaphores), `fence`, `busy`, `sync` (FENCE / FD / DONE), `fd`, `seq`, `submit_ns`, `imgs[]` (`VP:76-89`). `g_frame_next` round robin; `g_frame_seq` last seq.
- `frame_take` (`VP:1573-1591`): slot `g_frame_next`; if busy and not done (`frame_done(fs,0)`): loop `frame_done(fs,1000)` until done (unbounded overall; one-time log `gpu` "copy path: a frame has been on the GPU for over 1 s; the compositor waits for it"), slot wait timed into `g_perf.slot_wait_*`; then `vkp_retire_frames(0)` and retire the slot if still busy.
- `frame_done(fs, timeout_ms)` (`VP:1507-1517`): not busy or DONE -> 1. FD -> `poll(POLLIN, timeout_ms)` (EINTR retried); any non-zero (ready or error) -> done. FENCE -> `vkWaitForFences(max(timeout,2) ms)`; anything but TIMEOUT -> done (device lost counts as done). Never a zero-timeout fence query.
- `frame_submitted` (`VP:1611-1641`): `busy=1`, `seq=++g_frame_seq`, `submit_ns`, `fd=-1`; `frame_note_image` for each draw image (dedup, `reading++`, array grows 16 then x2; OOM -> image not held, `VP:1594-1606`). Sync: not async -> DONE if the wait succeeded else FENCE. Async with `vkGetFenceFdKHR`: export SYNC_FD (copy transference resets the VkFence); `fd >= 0` -> FD; SUCCESS with -1 -> DONE (already signalled); error -> one-time log `gpu` "copy path: the driver refused to export a frame fence as a sync_file (%s); frame fences are polled with 2 ms waits instead", FENCE. No extension -> FENCE. Advance `g_frame_next`.
- `vkp_retire_frames(wait_all)` (`VP:1546-1562`): repeatedly take the oldest busy slot (smallest seq); `wait_all`: `frame_done(fs,1000)`, if still not done log `gpu` "copy path: frame %llu still on the GPU after 1 s; giving it up" and retire anyway; else stop at the first not-done (`frame_done(fs,0)`, i.e. up to 2 ms wait in FENCE mode). Count returned.
- `frame_retire` (`VP:1521-1535`): `reading--` on each noted image, free `doomed` ones at 0; close fd; `busy=0`; `banner_frame_retired(seq, now - submit_ns)` -> compositor sends its buffer releases + presentation feedback for that seq (`COMP:1248-1264`; counts `late_frames` when > 1.5 refresh).
- `vkp_frame_wait_fd` -> compositor watches the dup'd fd in its event loop and calls `retire_frames(0)` on readable (`COMP:1301-1325`).
- Compositor pass frames (`pass`) and synchronous mode are always waited for in `render_impl` (step 16); pass frames are still registered in the ring (sync DONE) and retire on the next `vkp_retire_frames`.
- `blendp_set_in_flight(2)` in async mode so the blend pass does not recycle slots a frame in flight uses (`VP:662-663`).

#### P4.9 Base surface, plain frames, first frame, device lost, perf
- `vkp_render_plain` / `vkp_base_black`: P1.2. `g_base_black` cleared by every non-plain present (`VP:2198`), every teardown (`VP:283`) and device lost (`VP:1659`).
- First-frame signal: `banner_on_first_frame()` once per arm: from `render_impl` when `drawn > 0` (`VP:2202-2205`) or from the layer path via `vkp_signal_first_frame` (first frame of each layer's `first_logged`, `SC:891`, `SC:914-920`, `SC:938-944`, `SC:999`). Re-armed by `vkp_reset_first_frame` (`VP:2213-2215`).
- `device_lost(where)` (`VP:1656-1672`): once; `g_dev_state=-2`; `g_base_black=0`; `frames_abandon()` (retire every slot as is, `VP:1565-1568`); `vkp_framegen_device_lost()`; log `error` "GPU device lost (VK_ERROR_DEVICE_LOST in %s): the compositor has stopped presenting; restart the session" (where = "acquire", "submit", "present", "layer blit", "layer pass"); forget + destroy swapchain and surface (no idle wait). Afterwards every render/pass/blit/map entry returns -1; the compositor keeps pacing clients (`VP:1653-1655`).
- Perf (`g_perf`): acquire/present/wait sums+max+counts via `perf_add` (negative clamped to 0, `VP:149-154`); `slot_waits`; `gpu_release_waits` (`VP:1835`); `base_presents`/`base_kept` (`VP:1809`, `VP:1813`). Consumed by the 10 s `perf` line (`COMP:4436-4470`).

#### P4.10 `vkp_blit_image(src, dst, wait_fd)` (`VP:2276-2340`) - layer pool copy
Guards: src, dst, `dst->blit_dst`, not lost, device up; else close `wait_fd`, -1. `gpu_wait = take_wait_fd(wait_fd)`; -1 -> return -1 (display still reading after 100 ms). Record `g_cmds[0]`: src barrier `UNDEFINED -> TRANSFER_SRC` with FOREIGN->g_qfam when `src->dmabuf` (shm: `GENERAL|PREINITIALIZED -> GENERAL`, HOST_WRITE, `in_general=1`); dst `UNDEFINED -> TRANSFER_DST` FOREIGN->g_qfam. Blit `min(src,dst)` size 1:1 NEAREST. dst release `TRANSFER_DST -> GENERAL`, g_qfam->FOREIGN. Submit (wait `g_wait_sem` at TRANSFER if `gpu_wait`) with `g_fence`; `timed_wait(g_fence, 1 s)`. Errors: lost -> `device_lost("layer blit")`; `LOGE "layer: blit submit failed (%d)"` / `"layer: blit fence wait -> %s"`.

`take_wait_fd(fd)` (`VP:1828-1849`): -1 -> 0. With semaphore-fd support: `vkImportSemaphoreFdKHR{g_wait_sem, TEMPORARY, SYNC_FD, fd}` -> success: `gpu_release_waits++`, return 1 (driver owns fd). Import failure -> one-time log `perf` "layer buffers: importing a release fence as a GPU wait failed; waiting for it on the CPU". CPU path: `poll(fd, 100 ms)`, close; timeout -> -1, else 0.

#### P4.11 Compositor pass into a layer buffer (`VP:2342-2543`)
`g_pass {active, result (TRANSFER_SRC_OPTIMAL), rw, rh}` (`VP:2365-2369`).
- `pass_begin_impl` (`VP:2387-2481`): abort a stale active pass; guards; `swap_init` if no swapchain ("the mapping is in output pixels"); `update_map`; HDR: `ensure_img(&g_hdrscene, scene, A2B10G10R10, CA|SAMPLED|TSRC|TDST, "HDR composition (picture)")`; SDR: `ensure_scene_image`. Record `g_cmds[0]`, `blendp_begin_frame()`, same source barriers as P4.2 step 8 (stages HOST|TOP|ALL_COMMANDS). HDR: `compose_hdr(..., g_hdrscene.img, HDR_FMT, hf->tonemap ? HDRC_OUT_SDR : HDRC_OUT_PQ)` (failure: end cmd, -1); `vkp_effects_set_formats(HDR_FMT, HDR_FMT)` if effects active. SDR: full clear of `g_scene`, barrier, every draw 1:1 LINEAR; `vkp_effects_set_formats(RGBA8, RGBA8)` if active. Always `g_pass.result = vkp_effects_run(cmd, scene_img, scene_w, scene_h, mapped_w, mapped_h, &rw, &rh)` (passthrough when inactive); `active = 1`. Effects chain runs with NO swapchain image acquired, in its own submit (`VP:2350-2355`). No frame generation here (`VP:2362-2363`).
- `vkp_pass_copy_to(dst, wait_fd)` (`VP:2483-2537`): needs active (else close fd, -1); `active=0`; bad dst / lost -> end cmd, -1; `take_wait_fd`; dst acquire `UNDEFINED -> TRANSFER_DST` FOREIGN->g_qfam; blit whole result -> whole dst (`NEAREST` if same size, else `LINEAR`: a stale-sized buffer is resampled, `VP:2503-2505`); release dst `-> GENERAL`, g_qfam->FOREIGN; submit with optional `g_wait_sem` wait, `g_fence`, 1 s `timed_wait`. Errors `device_lost("layer pass")`, `LOGE "layer: effects pass submit failed (%d)"` / `"layer: effects pass fence wait -> %s"`.
- `vkp_pass_abort` (`VP:2539-2543`): end the never-submitted command buffer (it is reset before next use).

### P5. Buffer import

#### P5.0 DRM fourcc -> VkFormat (`drm_to_vk`, `VP:238-255`)
| DRM fourcc | hex | VkFormat |
|---|---|---|
| AB24, XB24 | `0x34324241`, `0x34324258` | `R8G8B8A8_UNORM` |
| AB30, XB30 | `0x30334241`, `0x30334258` | `A2B10G10R10_UNORM_PACK32` |
| AR30, XR30 | `0x30335241`, `0x30335258` | `A2R10G10B10_UNORM_PACK32` |
| AB4H, XB4H | `0x48344241`, `0x48344258` | `R16G16B16A16_SFLOAT` |
| anything else (AR24/XR24 intended) | - | `B8G8R8A8_UNORM` |

Reason (`VP:235-237`): fourccs name channels of a little-endian word; Turnip's Wayland WSI sends XB24 for R8G8B8A8 swapchains, reading all as BGRA swaps red and blue. X* formats are imported as the same VkFormat as A* (alpha not forced opaque; the blit path ignores alpha, the blend path is only used for draws with `blend` set).

#### P5.1 `vkp_image_import_dmabuf(fd, drm_format, modifier, w, h, stride, offset, as_blit_dst)` (`VP:1076-1154`)
1. Reject `modifier == VKP_MOD_INVALID` (implicit modifier never imported), `w,h <= 0`, device not up, or `!g_dmabuf_mods` (`VP:1078-1080`).
2. `img->dmabuf=1`, `img->blit_dst=as_blit_dst`, `fmt=drm_to_vk(drm_format)`. `sampled = !as_blit_dst && GetPhysicalDeviceImageFormatProperties2 && modifier_importable(fmt, modifier, TRANSFER_SRC|SAMPLED)` (`VP:1084-1088`).
3. `VkImageCreateInfo`: 2D, `w x h x 1`, 1 mip/layer, 1 sample, tiling `DRM_FORMAT_MODIFIER_EXT`, usage `as_blit_dst ? TRANSFER_DST : sampled ? TRANSFER_SRC|SAMPLED : TRANSFER_SRC`, EXCLUSIVE, UNDEFINED; pNext `VkExternalMemoryImageCreateInfo{DMA_BUF}` -> `VkImageDrmFormatModifierExplicitCreateInfoEXT{modifier, planeCount 1, plane {offset, rowPitch = stride (bytes)}}` (`VP:1090-1104`). Failure: `LOGE "%s: vkCreateImage(%s, %dx%d, pitch %u, offset %u) -> %s%s"` (role "layer"/"dmabuf"; client UBWC refusal adds ": the game's UBWC layout was refused; BANNER_WAYLAND_UBWC=0 forces linear buffers") (`VP:1105-1112`).
4. `dupfd = dup(fd)` (not checked for -1); allowed types = `GetMemoryFdPropertiesKHR(DMA_BUF, dupfd).memoryTypeBits` when the function exists, else all; `bits = req.memoryTypeBits & allowed`; first set bit; none -> `LOGE "%s: no memory type can import the %s dma-buf (image types %#x, fd types %#x)"`, close dupfd (`VP:1114-1131`).
5. `vkAllocateMemory{size = req.size, type idx}` with `VkMemoryDedicatedAllocateInfo{image}` -> `VkImportMemoryFdInfoKHR{DMA_BUF, dupfd}`; failure -> `LOGE "%s: importing the %s dma-buf (%dx%d, %llu bytes) -> %s"`, close dupfd (`VP:1133-1145`). The driver owns dupfd after success.
6. `vkBindImageMemory(offset 0)`; failure -> `LOGE "%s: vkBindImageMemory(%s dma-buf) -> %s"`, free memory (`VP:1146-1152`).
7. Lifetime: image aliases the buffer; later client frames rendered into the same buffer show without re-import (`VPH:57-58`). Callers: `COMP:1000` (client frames; the compositor re-imports only when `!b->img && !b->import_failed`, `COMP:994`), `SC:456` (pool buffers, `as_blit_dst=1`).

`modifier_importable(fmt, modifier, usage)` (`VP:1017-1034`): no `GetPhysicalDeviceImageFormatProperties2` -> 1 ("can't ask; the create will tell"). Else query `ImageFormatInfo2{fmt, 2D, DRM_FORMAT_MODIFIER tiling, usage}` + `ImageDrmFormatModifierInfoEXT{modifier, EXCLUSIVE}` + `ExternalImageFormatInfo{DMA_BUF}`; non-SUCCESS -> 0; else `externalMemoryFeatures & IMPORTABLE_BIT`.

#### P5.2 `vkp_dmabuf_modifiers(drm_format, out, max)` (`VP:1036-1067`)
- 0 when `max <= 0`, device not up, `!g_dmabuf_mods`, or no `GetPhysicalDeviceFormatProperties2`.
- Two-call `VkDrmFormatModifierPropertiesListEXT` (the v1 struct, not List2) on `drm_to_vk(drm_format)`.
- Kept, in driver order, only modifiers that pass all of: `m == LINEAR || m == QCOM_COMPRESSED` (else "unknown layout"), `drmFormatModifierPlaneCount == 1` (else "not single-plane"), `drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT` (else "no blit source"), `modifier_importable(fmt, m, TRANSFER_SRC)` (else "not importable as a dma-buf"). Rejected ones: `LOGI "dmabuf: %c%c%c%c %s reported by the driver but not advertised: %s"` (logcat only, every call; header `VPH:53` says "logged once").
- Count returned (capped at `max`).
- Compositor use (`COMP:2363-2392`): table always starts with LINEAR, then the returned non-linear modifiers (QCOM_COMPRESSED skipped when `g_ubwc == 0`, i.e. `BANNER_WAYLAND_UBWC=0`), then `MOD_INVALID` last; formats AR24, XR24, AB24, XB24 (+ AB30, XB30 when the HDR gate is open) (`COMP:2357-2359`).
- Names: `vkp_modifier_name` (P1.2): "linear", "qcom_compressed", "implicit", "modifier 0x...". sc_layer/ahb logs use their own strings "UBWC (QCOM_COMPRESSED)" / "linear" (`SC:474`, `AS:381`).

#### P5.3 `vkp_image_import_ahb(ahb, w, h, as_blit_dst)` (`VP:1162-1230`)
Only when `g_gralloc_import` (driver lacks dma-buf modifier import but has AHB import; Qualcomm's own driver). Role string "layer"/"gralloc".
1. `vkGetAndroidHardwareBufferPropertiesANDROID` with `VkAndroidHardwareBufferFormatPropertiesANDROID` chained; failure or `format == VK_FORMAT_UNDEFINED` (external-only formats) -> `LOGE "%s: vkGetAndroidHardwareBufferPropertiesANDROID -> %s (format %d)"`, NULL (`VP:1165-1174`).
2. `fmt = fp.format`; `sampled = !as_blit_dst && formatFeatures has SAMPLED_IMAGE_BIT|SAMPLED_IMAGE_FILTER_LINEAR_BIT` (`VP:1179-1183`).
3. Image: tiling OPTIMAL (driver reads gralloc's own layout, UBWC or linear), `VkExternalMemoryImageCreateInfo{ANDROID_HARDWARE_BUFFER}`, usage as P5.1, no `VkExternalFormatANDROID` (`VP:1185-1200`).
4. Memory type: `ap.memoryTypeBits & req.memoryTypeBits`, fallback `ap.memoryTypeBits`, first set bit (`VP:1203-1210`).
5. `vkAllocateMemory{size = ap.allocationSize}` + `VkImportAndroidHardwareBufferInfoANDROID{buffer}` -> `VkMemoryDedicatedAllocateInfo{image}` (`VP:1211-1222`); bind (`VP:1223-1228`). The AHB stays the caller's; the Vulkan memory keeps it alive (`VPH:72`). `dmabuf=1` so it is barrier'd as a foreign-queue image like a dma-buf.
Callers: `COMP:998-999` (client frames, AHB from `ahb_swapchain_ahb(b)`), `SC:429` (pool, `as_blit_dst=1`).

#### P5.4 shm images (`VP:1233-1295`)
- `vkp_image_create_shm(w,h)`: `B8G8R8A8_UNORM`, tiling LINEAR, `initialLayout PREINITIALIZED`, usage `TRANSFER_SRC (| SAMPLED when shm_sampled())`; memory HOST_VISIBLE|HOST_COHERENT (no fallback); `GetImageSubresourceLayout` -> `offset`, `row_pitch`; persistent `vkMapMemory(0, req.size)` (failure destroys the image) (`VP:1246-1284`).
- `shm_sampled()` (`VP:1233-1244`): cached once: BGRA8 `linearTilingFeatures` contain SAMPLED_IMAGE + SAMPLED_IMAGE_FILTER_LINEAR.
- `vkp_image_upload_shm(img, data, stride)` (`VP:1288-1295`): for each row `memcpy(map + offset + y*row_pitch, data + y*stride, min(w*4, stride))`. No format conversion: XRGB8888/ARGB8888 are B,G,R,A in memory = BGRA8. The comment "Renders are synchronous" (`VP:1286-1287`) is stale since the async ring; the compositor replaces an image that a frame in flight reads (`COMP:943-948`).
- Layout: first use moves PREINITIALIZED -> GENERAL (HOST_WRITE -> TRANSFER_READ), then stays GENERAL; blits read it in GENERAL (`VP:1996-2004`, `VP:1369`, `VP:2300-2305`).

#### P5.5 Lifetime / destroy rules
- `vkp_image_destroy` defers while `reading > 0` (`doomed`), freed in `frame_retire` (`VP:1310-1315`, `VP:1523-1529`). Only copy-path ring frames count readers; the layer path (`vkp_blit_image`, pass) waits synchronously so it never holds readers.
- `image_free` calls `blendp_forget_image` first (`VP:1302`); scene/HDR images also `hdrc_forget_image` (`VP:1374`, `VP:1412`).
- Swapchain images: `blendp_forget_image` at teardown (`VP:288`, `VP:1664`).
- dma-buf fd: imports dup it; the compositor closes its own plane fds when the `dmabuf_buffer` dies (`COMP:715-725`, which also calls `vkp_image_destroy(b->img)`).

### P6. SurfaceControl direct layer (`sc_layer.c`)

Model (`SCH:3-67`): app window views (Compose UI, drawer, HUD, on-screen controls, pointer arrow) above everything; under them the SurfaceView (the compositor's swapchain, black while layer mode is up); its children `z=1 "banner_wayland_game"` and `z=2 "banner_wayland_overlay"`. Layers take no input (an ASurfaceControl has no input channel). Hard cap 2 layers (`SC_LAYER_COUNT`). Everything on the compositor thread except the OnComplete callbacks (binder thread), which only touch pools/counters under `g_lock` (`SCH:65-66`).

#### P6.1 API loading (`load_api`, `SC:91-133`), state `api.state` 0 untried / 1 loaded / -1 unavailable (`SC:83`)
- `dlopen("libnativewindow.so", RTLD_NOW|RTLD_NOLOAD)`, fallback `RTLD_NOW`; `dlsym "AHardwareBuffer_getNativeHandle"` (not in the public NDK, exported on every device; Mesa's Android WSI uses it, `SC:77-79`). Missing -> log `layer` "unavailable: libnativewindow.so has no AHardwareBuffer_getNativeHandle", -1 (`SC:94-100`).
- `dlopen("libandroid.so", ...)` same way; failure -> log "unavailable: dlopen(libandroid.so): %s" (`SC:101-103`).
- dlsym table (`SC:104-124`):

| field | symbol | API | required |
|---|---|---|---|
| createFromWindow | `ASurfaceControl_createFromWindow` | 29 | yes |
| release | `ASurfaceControl_release` | 29 | yes |
| txCreate / txDelete / txApply | `ASurfaceTransaction_create` / `_delete` / `_apply` | 29 | yes |
| setBuffer | `ASurfaceTransaction_setBuffer` | 29 | yes |
| setZOrder | `ASurfaceTransaction_setZOrder` | 29 | yes |
| setVisibility | `ASurfaceTransaction_setVisibility` | 29 | yes |
| setGeometry | `ASurfaceTransaction_setGeometry` | 29 | yes |
| setBufferTransparency | `ASurfaceTransaction_setBufferTransparency` | 29 | yes |
| reparent | `ASurfaceTransaction_reparent` | 29 | yes |
| setOnComplete | `ASurfaceTransaction_setOnComplete` | 29 | yes |
| prevReleaseFence | `ASurfaceTransactionStats_getPreviousReleaseFenceFd` | 29 | yes |
| setFrameRate | `ASurfaceTransaction_setFrameRate` | 30 | optional |
| setFrameRateStrategy | `ASurfaceTransaction_setFrameRateWithChangeStrategy` | 31 | optional |
| setBufferDataSpace | `ASurfaceTransaction_setBufferDataSpace` | 29 | optional (HDR gate needs it) |
| setHdrMetadata_smpte2086 | `ASurfaceTransaction_setHdrMetadata_smpte2086` | 29 | optional |
| setHdrMetadata_cta861_3 | `ASurfaceTransaction_setHdrMetadata_cta861_3` | 29 | optional |
| setDesiredHdrHeadroom | `ASurfaceTransaction_setDesiredHdrHeadroom` | 35 | optional |

  API levels per the comments `SC:68-82` and the NDK; the code has no API-level check, only NULL checks. Any required one missing -> log "unavailable: libandroid.so lacks part of the ASurfaceControl API (Android 10+)" (`SC:125-130`). Loaded once per process (state cached even on failure).
- Local ABI copies: `struct banner_native_handle {int version, numFds, numInts; int data[];}` (`SC:37`), HDR metadata structs (`SC:47-52`), constants `ASC_VISIBILITY_HIDE 0`, `ASC_VISIBILITY_SHOW 1`, `ASC_TRANSPARENCY_TRANSLUCENT 1`, `ASC_TRANSPARENCY_OPAQUE 2` (`SC:86-89`), `ASC_FRAME_RATE_COMPAT_DEFAULT 0`, `ASC_CHANGE_FRAME_RATE_ALWAYS 1` (`SC:143-144`).

#### P6.2 Data structures
- `struct slot` (`SC:160-167`): `AHardwareBuffer *ahb; struct vkp_image *img` (AHB imported as blit target); `w,h`; `uint32_t fmt` (RGBA8888 or RGBA1010102); `int release_fd` (SurfaceFlinger's release fence, -1 none); `int busy` (on the layer or still referenced by SF).
- `struct layer` (`SC:171-200`): `name`, `z`, `pool_n`, `slots[POOL_MAX]`, `sc`, `win` (window sc was created on), `shown`, `cur_slot` (-1 none), `cur_token` (zero-copy buffer on the layer, NULL = pool slot), `geo_src/geo_dst/geo_valid`, `alloc_tier`, `pool_modifier`, `first_logged`, `drop_logged_ns`, `drops_unlogged`, `logged_w/h/tier/fmt/mod`, `votes_rate`, `fps_applied` (-1 none yet), `recreate_pending`, `ds_applied` (-1 never set), `md_applied` (0 none), `hr_applied` (<0 never set).
- `layers_init` (`SC:214-225`): GAME `{z=1, pool_n=5, votes_rate=1}`, OVERLAY `{z=2, pool_n=3, votes_rate=0}`; both `cur_slot=-1, fps_applied=-1, hr_applied=-1, ds_applied=-1`, all `release_fd=-1`. `POOL_MAX 5` (`SC:158`; with 3 a late callback left none free, `SC:154-157`).
- `struct complete_ctx` (`SC:232-238`): `sc` (the SurfaceControl the REPLACED buffer sits on), `layer`, `prev_slot`, `prev_token`, `retire`.
- Globals: `g_lock` (pools + callback state), `g_pending_cb`, `g_stat_layer_frames`, `g_two_logged`, `g_blank`, `g_alloc_failed`, `g_game_src/g_game_dst/g_game_geo_known`, `g_pool_drops`, `g_hdr_pool_fmt` (= RGBA1010102 initially), `g_overlay_declined` (-1), `_Atomic float g_fps_want` (`SC:146`, `SC:202-212`, `SC:379`, `SC:595-596`, `SC:820`, `SC:956`, `SC:1037`).

#### P6.3 Every ASurfaceControl / ASurfaceTransaction call

| Call | Where | Purpose |
|---|---|---|
| `ASurfaceControl_createFromWindow(win, l->name)` | `SC:569` (ensure_sc), `SC:767` (swap_sc_begin) | child layer of the screen surface (`vkp_window()`) |
| `ASurfaceTransaction_create/apply/delete` | ensure_sc `SC:573-578`; retire_sc `SC:323-328`; present_slot `SC:791,809-810`; present_ahb `SC:859-862`, `SC:866`, `SC:881` (delete without apply on failure), `SC:886-887`; hide_layer `SC:1087-1092` | one transaction per operation |
| `setZOrder(tx, sc, l->z)` | `SC:575` (new SC), `SC:794`, `SC:869` (fresh SC from a recovery swap) | z fixed per layer id |
| `setVisibility(HIDE)` | `SC:576` (new SC starts hidden), `SC:315` (retire_ops), `SC:1090` (hide_layer) | |
| `setVisibility(SHOW)` | `SC:802`, `SC:875` (when `!l->shown`) | |
| `setBuffer(tx, sc, s->ahb, -1)` | `SC:796` | pool buffer; no acquire fence because the blit was waited for on the CPU (`SC:795`) |
| `setBuffer(tx, sc, ahb, acquire_fd)` | `SC:870` | game's buffer; the transaction owns the fence |
| `setBuffer(tx, sc, blank, -1)` | `SC:307` (replace_with_blank), `SC:314` (retire_ops) | make SF release the real buffer with a fence |
| `setBufferTransparency` | `SC:797-798` (TRANSLUCENT if `translucent` else OPAQUE), `SC:871` (OPAQUE) | game layer always OPAQUE; overlay TRANSLUCENT when the draw has `blend` (`COMP:3083`) |
| `setGeometry(tx, sc, &src, &dst, 0)` | `SC:602` (apply_geometry, only on change) | transform 0: "the DPU scales, never rotates" |
| `reparent(tx, sc, NULL)` | `SC:316` (retire_ops) | detach |
| `setOnComplete(tx, ctx, on_complete)` | `SC:278` (add_complete_on) | release fence + slot free + deferred SC release |
| `getPreviousReleaseFenceFd(stats, ctx->sc)` | `SC:251` (pool slot), `SC:259` (zero-copy token) | release fence of the replaced buffer, from the SC it sat on |
| `ASurfaceControl_release` | `SC:262` (on_complete when `retire`, binder thread), `SC:326` / `SC:331` (retire_sc fallbacks), `SC:805` / `SC:882` (no callback could be added) | |
| `setFrameRateWithChangeStrategy` / `setFrameRate` | `SC:621` / `SC:623` | display rate vote (P6.7) |
| `setBufferDataSpace`, `setHdrMetadata_smpte2086`, `setHdrMetadata_cta861_3` | `SC:686`, `SC:698`, `SC:699` | colour tag (P6.8) |
| `setDesiredHdrHeadroom` | `SC:667` | HDR headroom (P6.8) |

#### P6.4 Pools (`alloc_slot` `SC:396-481`, `take_free_slot` `SC:497-540`)
Allocation tiers, per layer, only ever lowered (`SC:381-394`; `alloc_tier` is never reset, not even by `drain_and_free_pools`):
- `TIER_UBWC` (0): usage `GPU_COLOR_OUTPUT | GPU_SAMPLED_IMAGE | COMPOSER_OVERLAY | (1ULL<<28)` (= `AHARDWAREBUFFER_USAGE_VENDOR_0` = QTI `GRALLOC_USAGE_PRIVATE_ALLOC_UBWC`; without it QTI gralloc allocates LINEAR even for render targets, `SC:382-386`). Tier name "asked for UBWC".
- `TIER_PLAIN` (1): same without bit 28. "no UBWC request".
- `TIER_LINEAR` (2): plus `CPU_READ_RARELY` so the layout is known linear. "linear by request (CPU bit)".
- Desc: `w x h`, layers 1, format `AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM` (= DRM AB24) or `R10G10B10A2_UNORM` (= DRM AB30, VK A2B10G10R10) (`SC:28-31`, `SC:400-408`).
Loop per tier:
1. `AHardwareBuffer_allocate` fails -> below LINEAR: log `layer` "%s: gralloc refused a %dx%d pool buffer (%s): trying %s", next tier; at LINEAR: `banner_log("error", "layer: %s: AHardwareBuffer_allocate %dx%d (format %#x) failed")`, `g_alloc_failed=1`, -1.
2. `AHardwareBuffer_describe` (stride), `getNativeHandle`.
3. Qualcomm-driver path (`vkp_gralloc_import()`): modifier only for logs (`sniff_modifier`, else guess UBWC for tier 0 / linear); `vkp_image_import_ahb(ahb, w, h, 1)`; failure -> log "%s: import of a %dx%d gralloc pool buffer (%s) into the compositor's driver failed", release, next tier or fail (`SC:425-440`).
4. Turnip path: `sniff_modifier(nh)` (`SC:371-377`): requires `numFds >= 1 && numInts >= 2` and `data[numFds] == 'gmsm'` (`('g'<<24)|('m'<<16)|('s'<<8)|'m'`), then `data[numFds+1] & 0x08000000` (PRIV_FLAGS_UBWC_ALIGNED) -> `QCOM_COMPRESSED` else LINEAR (same as Mesa `u_gralloc_fallback.c`). Unreadable handle below LINEAR -> release, jump straight to `TIER_LINEAR` (log "%s: gralloc handle layout unknown (%d fds, %d ints): using linear pool buffers"); at LINEAR assume linear (`SC:441-452`).
5. Test-create import: `fd = nh->data[0]` (if numFds > 0); `vkp_image_import_dmabuf(fd, fmt==RGB10A2 ? AB30 : AB24, mod, w, h, got.stride*4 (bytes), 0, as_blit_dst=1)`; failure -> log "%s: import of a %s %dx%d pool buffer (stride %u px) into the compositor's Turnip failed", release, next tier or fail (`SC:453-465`).
6. Store slot, `l->pool_modifier = mod`; log on layout change "%s: pool buffers %dx%d%s: %s (%s), stride %u px, up to %d buffers (gralloc handle %d fds / %d ints)" (`SC:466-477`).

`take_free_slot(l, w, h, fmt, *wait_fd)` (`SC:497-540`), under `g_lock` for the scan:
- Skip `cur_slot` and `busy`; prefer a slot whose `release_fd` is -1 or already signalled (`fence_signalled` = `poll(fd, 0)` > 0, `SC:484-489`); else the first free slot with a pending fence. Take its fd out of the slot. None -> -1.
- Fd already signalled -> close. Slot holds a buffer of another size/format -> close fd, destroy image + release AHB, clear (replace at once; SF keeps its own reference, `SC:513-519`).
- Fd still pending and no semaphore-fd support: `poll(100 ms)`; timeout -> put the fd back in the slot (or close if the slot got one), return -1 (frame dropped); else close (`SC:520-533`).
- Empty slot -> `alloc_slot`; failure -> close fd, -1.
- `*wait_fd = fd` (pending fence for a GPU wait in `vkp_blit_image` / `vkp_pass_copy_to`, which consume it).

Free/drain: `drain_and_free_pools` (`SC:343-366`): wait while `g_pending_cb > 0` up to 300 ms (`usleep(2000)` steps); then for every slot of both layers: poll release_fd up to 100 ms and close, `vkp_image_destroy`, `AHardwareBuffer_release`, clear; reset `first_logged` and `logged_w/h`. `g_blank` is never freed.

#### P6.5 Present functions
Common: `layer_geometry(w,h,scene)` (`SC:587-590`) = `vkp_update_map` then `vkp_map_rect` -> 1 rect / 0 nothing visible / -1 no mapping. `ensure_sc(l)` (`SC:563-583`): needs API + `vkp_window()`; if `l->sc` belongs to another window -> `retire_sc`; create SC, reset colour tags, one transaction `setZOrder`, HIDE, `apply_frame_rate`; log "SurfaceControl \"%s\" created as a child of the screen surface (z=%d)".

`present_slot(l, idx, r, color, translucent)` (`SC:788-816`): txCreate; `old = swap_sc_begin(l)` (P6.6) and `setZOrder` on the fresh SC; `setBuffer(slot ahb, -1)`; transparency; `apply_geometry`; `apply_frame_rate`; `apply_colour`; SHOW if not shown; `retire_ops(old)` if swapping; `add_complete_on(tx, l, old ? old : l->sc, l->cur_slot, l->cur_token, retire = old != NULL)` (OOM -> release old directly; note the previous slot then never gets `busy=0`); `s->busy = 1` under lock; apply + delete; `cur_slot = idx`, `cur_token = NULL`; log "%s: layer shown" on first show; `g_stat_layer_frames++`.

- `sc_layer_present(src, scene_w, scene_h, color)` (`SC:899-922`): GAME; geometry of src size (`g == 0` -> `sc_layer_hide()`, return 0); `take_free_slot(sw, sh, RGBA8)`; none -> `log_drop`, return 0; `vkp_blit_image(src, slot.img, wait_fd)`; `present_slot(..., color, 0)`; HDR evidence `banner_color_frame_shown(color, BANNER_HDR_LAYER_COPY, RGBA8)` when tagged; first time: log "presenting %dx%d game frames on their own SurfaceControl layer (%s pool, %d buffers); HUD and pointer stay Android views above it" + `vkp_signal_first_frame()`. The copy is 8-bit even for a 10-bit source; the tag is kept (`SCH:101-102`).
- `sc_layer_present_pass(draws, n, scene)` (`SC:924-946`): `vkp_update_map`; `vkp_pass_begin` (result `rw x rh`); `vkp_map_rect(rw, rh)` 0 -> abort, hide, 0; `take_free_slot(rw, rh, RGBA8)` none -> abort, `log_drop`, 0; `vkp_pass_copy_to`; `present_slot(..., NULL, 0)` (untagged 8-bit sRGB); first time log "presenting %dx%d frames on their own SurfaceControl layer (...)" + first-frame signal.
- `sc_layer_present_hdr_scene(draws, n, hf, scene, color)` (`SC:958-1001`): `vkp_pass_begin_hdr`; map; `fmt = hf->tonemap ? RGBA8 : g_hdr_pool_fmt`; slot; if that failed because allocation failed and fmt was RGBA1010102 -> `g_hdr_pool_fmt = RGBA8` for the rest of the process, log `color` "%s: this device will not make a 10-bit layer buffer (RGBA1010102): the HDR picture goes on 8-bit buffers instead (still tagged BT2020_PQ; less precision)", retry; none -> abort, drop, 0; `vkp_pass_copy_to`; `present_slot(..., tonemap ? NULL : color, 0)`; `banner_color_frame_shown(color, tonemap ? BANNER_HDR_TONEMAPPED : BANNER_HDR_COMPOSED, fmt)`; log on each tonemap change (`color` "tone-mapped picture on the game's display layer: ..." / "HDR picture on its own display layer: %dx%d, %s %s buffers, tagged %s%s%s"); first-frame signal.
- `sc_layer_present_ahb(ahb, w, h, acquire_fd, token, scene, color, ahb_format)` (`SC:847-897`): GAME; `ensure_sc`, geometry (`g==0`: close fd, `sc_layer_hide()`, return 1). Same token already shown and no swap pending -> close fd, one transaction with geometry + frame rate + colour only, return 0 (`SC:855-865`). Else: txCreate; swap; `setBuffer(ahb, acquire_fd)`; OPAQUE; geometry; rate; colour; SHOW; retire old; `add_complete_on(old ? old : sc, cur_slot, cur_token == token ? NULL : cur_token, old ? 1 : 0)` (same buffer moved to a fresh SC: no release reported for it, `SC:877-878`); on callback-alloc failure: `txDelete` without apply (fence went with it), release old, reset colour tags, return -1. Apply; `cur_slot = -1`, `cur_token = token`; first show log; first-frame signal (once per `first_logged`); `banner_color_frame_shown(color, BANNER_HDR_ZERO_COPY, ahb_format)` when tagged.
- `sc_layer_present_overlay(src, geo, translucent)` (`SC:1060-1081`): guard `sc_layer_overlay_affordable()` (-1 if not); `ensure_sc(OVERLAY)`; slot of the window image size, RGBA8; none -> drop, 0; `vkp_blit_image` 1:1; `present_slot(l, idx, geo, NULL, translucent)` (geo crops + places: `{src x0,y0,x1,y1 image px, dst x0,y0,x1,y1 output px}` from `vkp_map_draw`); first time `log_layer_count()` (`SC:729-737`).
- Return convention: "0 = shown OR dropped" - `take_free_slot` failure (all held, or allocation/import failed) returns 0 and nothing else is drawn this frame (`SC:910`, `SC:935`, `SC:977`, `SC:1071`). Whether returning 0 on allocation failure (not just "all held") is intended: UNCLEAR.
- `log_drop(l)` (`SC:821-832`): `g_pool_drops++`, `drops_unlogged++`; log at most every 30 s: "%s: no free layer buffer (display still holds all %d): %u frame%s dropped%s".

#### P6.6 Hide / retire / window gone / composition recovery
- `blank_buffer()` (`SC:287-301`): one 16x16 RGBA8 AHB, usage `GPU_SAMPLED_IMAGE | COMPOSER_OVERLAY | CPU_WRITE_RARELY`, locked and `memset(0)` (`stride*4*16` bytes, so RGBA 0,0,0,0), shared by both layers, never freed.
- `hide_layer(l)` (`SC:1085-1094`): only if `sc && shown && api.state==1`: tx blank buffer + HIDE + `add_complete(cur_slot, cur_token, retire=0)`; `shown=0, cur_slot=-1, cur_token=NULL`. SC kept (geometry/vote state kept).
- `retire_sc(l)` (`SC:321-339`): tx `retire_ops` (blank, HIDE, reparent NULL) + `add_complete(cur_slot, cur_token, retire=1)` (callback releases the SC); txCreate failure: report `cur_token` released with fd -1 and release SC now. Log "%s: SurfaceControl retired (window %p)". Clear `sc, win, shown, cur_slot, cur_token, geo_valid, fps_applied=-1, recreate_pending=0, ds_applied=-1, md_applied=0, hr_applied=-1`.
- `sc_layer_hide()` (`SC:1096-1106`): top down: overlay `sc_layer_hide_overlay()` if it has an SC; game `hide_layer` if shown; log "layers hidden (scene is not a single fullscreen window)" if anything was up.
- `sc_layer_hide_overlay()` (`SC:1108-1125`): hide if shown, `retire_sc` (overlay is always RETIRED, never just hidden: a live second SC keeps SF on GPU composition), log "%s: gone (nothing is above the game any more)", and if the game has an SC set `recreate_pending = 1`. Pool buffers stay allocated.
- `sc_layer_window_gone()` (`SC:1127-1132`): retire overlay then game, `drain_and_free_pools()`.
- `swap_sc_begin(l)` (`SC:761-784`): if `recreate_pending`: clear it; need `l->sc` and `vkp_window() == l->win`; create a fresh SC (failure: `error` "layer: %s: composition recovery could not create a new SurfaceControl", no swap); `l->sc = fresh`; reset `shown, geo_valid, fps_applied, ds/md/hr` (cur_slot/cur_token kept: they name the buffer on the OLD SC); log "composition recovery: %s got a fresh SurfaceControl now that nothing is above the game (measured on this panel: hardware composition does NOT return from this alone)"; return old. Caller puts retire_ops(old) in the same transaction (atomic: no frame without the game).

#### P6.7 Fences and buffer release
- Acquire: pool frames none (CPU-waited blit, `SC:795`); zero-copy frames the fence from ahb_swapchain (P7.3).
- Release: `on_complete(ctx, stats)` (binder thread, `SC:246-264`): under `g_lock`: for a valid `prev_slot`: `fd = getPreviousReleaseFenceFd(stats, ctx->sc)` (or -1 when no stats/sc), replace the slot's `release_fd`, `busy = 0`; `g_pending_cb--`. Outside the lock: for `prev_token`: a second `getPreviousReleaseFenceFd` call -> `ahb_swapchain_layer_released(token, fd)` (takes the fd). If `retire`: `ASurfaceControl_release(ctx->sc)`. `free(ctx)`. (Invariant: at most one of cur_slot / cur_token is set, `SC:811-812`, `SC:888-889`.)
- `add_complete_on` (`SC:269-280`): calloc ctx (`layer = l - g_layers`), `g_pending_cb++` under lock, `setOnComplete`.
- Release fences are consumed on the next reuse of the slot (`take_free_slot` -> GPU wait or CPU poll).
- Client buffers on the copy-into-pool paths (`sc_layer_present`, `_pass`, `_hdr_scene`, `_overlay`) are never held by a layer: the copy is waited for on the CPU before the transaction, so the compositor gives the client's wl_buffer back on its normal path (layer frames register no ring seq, `COMP:3127`; only zero-copy buffers are deferred, `COMP:899`).

#### P6.8 Geometry, frame rate, colour
- `apply_geometry(tx, l, r)` (`SC:598-609`): GAME geometry always saved to `g_game_src/dst` (for the overlay gate, survives SC retires); `setGeometry` only when changed or `!geo_valid`; log "%s geometry: buffer %d,%d-%d,%d -> screen %d,%d-%d,%d%s%s%s" (+ " (HDR layer covers N% of the screen (WxH of WxH))" when tagged).
- `apply_frame_rate(tx, l)` (`SC:614-629`): `want = votes_rate ? g_fps_want : 0`; skip if equal to `fps_applied`; skip (without updating) if neither function exists; prefer `setFrameRateWithChangeStrategy(want, COMPAT_DEFAULT=0, CHANGE_FRAME_RATE_ALWAYS=1)` (ALWAYS: "the seamless-only default is ignored by a panel sitting at its peak rate"), else `setFrameRate(want, 0)`; log "display frame-rate vote on %s: %.2f Hz" / "... cleared (panel runs free)" (not for the first 0). Applied in `ensure_sc`, `present_slot`, `present_ahb` (incl. placement-only updates). Overlay always votes 0.
- `apply_colour(tx, l, c)` (`SC:679-715`): no `setBufferDataSpace` -> nothing. `want = c ? c->dataspace : 0`; never tagged and `want == 0` -> nothing (sessions without HDR make no colour call). `apply_headroom(tx, l, want ? c : NULL)`. Skip if `want == ds_applied && md == md_applied` (`md = identity` when tagged). Else `setBufferDataSpace(want)`; ST2086 / CTA-861.3 structs when the description has them, else NULL (clears); log `color` "%s: dataspace %s (%#x) set on the display layer for image description #%u%s%s; SMPTE 2086 %s, CTA-861.3 %s [%s]" or "%s: dataspace back to UNKNOWN (sRGB), HDR metadata cleared - ...".
- `apply_headroom(tx, l, c)` (`SC:651-677`): no `setDesiredHdrHeadroom`: once (HDR frame) `banner_color_note_headroom_request(-1)` + log "HDR headroom request not available on %s (Android < 15 ...)". `want = HDR ? banner_color_desired_headroom(c) : 0`; never set and want 0 and not HDR -> nothing; change threshold `0.005`; `setDesiredHdrHeadroom(want)`; `banner_color_note_headroom_request(want)`; logs "requested HDR headroom %.1fx on %s (%s)" / "no HDR headroom requested on %s: %s" / "HDR headroom request on %s cleared ...".
- `coverage_text` (`SC:638-647`): "covers %.0f%% of the screen (%dx%d of %dx%d)" from `geo_dst` vs `vkp_output_size` (some phones need a minimum HDR area).

#### P6.9 Overlay gate (`overlay_affordable` `SC:1023-1032`, `sc_layer_overlay_affordable` `SC:1039-1058`)
Affordable unless ALL hold: game geometry known, `vkp_surface_rotation_degrees() > 0`, game src w/h > 0, and game dst size != src size (rotated AND scaled). Decision logged on change: "overlay layer declined: this display rotates every layer %d° and the game layer is scaled %dx%d -> %dx%d, ..." / "overlay layer allowed again: ...". Composition type cannot be read by apps (needs `android.permission.DUMP`), hence a prediction rule (`SC:1017-1022`). The compositor asks before committing the game (`COMP:2853`, `COMP:3024`).

#### P6.10 Counters
`g_stat_layer_frames` (`sc_layer_frames_take`), `g_pool_drops` (`sc_layer_drops_take`), `g_pending_cb` (`sc_layer_in_flight`, max sampled by the compositor `COMP:3077-3078`).

### P8. Android NDK / platform APIs used

No `__system_property_get`, no `getenv`, no libsync (`sync_wait`/`sync_merge`) in these files: every sync_file is waited on with `poll()`.

| API | Library | File:line | Use |
|---|---|---|---|
| `ANativeWindow_release` | libnativewindow (linked) | `VP:308`, `VP:321`, `VP:327` | drop superseded / duplicate / old window refs |
| `ANativeWindow_getWidth`, `ANativeWindow_getHeight` | libnativewindow | `VP:856-857` | extent when `currentExtent` is `0xFFFFFFFF` |
| (`ANativeWindow_fromSurface`) | libandroid | `JNI:294`, `JNI:681` (caller side) | reference handed to `vk_present_set_window` |
| `vkCreateAndroidSurfaceKHR` (VK_KHR_android_surface) | Vulkan | `VP:787` | surface on the window |
| `vkGetAndroidHardwareBufferPropertiesANDROID` (VK_ANDROID_external_memory_android_hardware_buffer) | Vulkan, `GetDeviceProcAddr` | `VP:604-605`, `VP:1169` | AHB import |
| `VkImportAndroidHardwareBufferInfoANDROID` | Vulkan | `VP:1213-1214` | AHB import |
| `AHardwareBuffer_allocate` | libnativewindow (linked) | `SC:293`, `SC:410` | blank buffer, pool buffers |
| `AHardwareBuffer_lock` / `AHardwareBuffer_unlock` | libnativewindow | `SC:295`, `SC:298` | zero the blank buffer |
| `AHardwareBuffer_describe` | libnativewindow | `SC:296`, `SC:421`, `AS:347` | stride / format / size |
| `AHardwareBuffer_release` | libnativewindow | `SC:358`, `SC:433`, `SC:445`, `SC:461`, `SC:517`, `AS:101`, `AS:353`, `AS:358` | drop references |
| `AHardwareBuffer_recvHandleFromUnixSocket` | libnativewindow | `AS:339` | receive the game's AHB |
| `AHardwareBuffer_getNativeHandle` | libnativewindow, `dlsym` (not public NDK) | `SC:94-96`, used `SC:422` | gralloc handle: dma-buf fd + QTI flags |
| `dlopen("libnativewindow.so")`, `dlopen("libandroid.so")` with `RTLD_NOLOAD` first | libdl | `SC:94-95`, `SC:101-102` | load the SurfaceControl API |
| `dlsym` x 18 (table in P6.1) | libdl | `SC:96`, `SC:104-123` | ASurfaceControl_* / ASurfaceTransaction_* / ASurfaceTransactionStats_getPreviousReleaseFenceFd |
| `dlerror` | libdl | `SC:103` | log |
| AHB constants: `AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM`, `AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM`, usages `GPU_COLOR_OUTPUT`, `GPU_SAMPLED_IMAGE`, `COMPOSER_OVERLAY`, `CPU_READ_RARELY`, `CPU_WRITE_RARELY`, vendor bit `1ULL<<28` | `<android/hardware_buffer.h>` | `SC:30-31`, `SC:290-292`, `SC:390`, `SC:405-408` | |
| `ARect` | `<android/rect.h>` | `SC:599` | geometry |
| `ioctl(DMA_BUF_IOCTL_EXPORT_SYNC_FILE = _IOWR('b',2,{u32,s32}))` | kernel dma-buf | `SC:552`, `AS:226` | probe; acquire fence from the dma-buf |
| `ioctl(DMA_BUF_IOCTL_IMPORT_SYNC_FILE = _IOW('b',3,{u32,s32}))` | kernel dma-buf | `AS:150` | put the release fence into the dma-buf |
| `poll` on sync_file / dma-buf / socket fds | libc | `VP:1512`, `VP:1846`, `SC:356`, `SC:487`, `SC:523`, `AS:160`, `AS:238`, `AS:337` | fence waits |
| `fcntl(F_DUPFD_CLOEXEC)` | libc | `VP:1650` | frame wait fd |
| `dup` | libc | `VP:1114` | dma-buf import |
| `pipe2(O_CLOEXEC\|O_NONBLOCK)` | libc | `AS:488` | release queue wake-up |
| `usleep(2000)` | libc | `SC:350` | drain wait |
| `clock_gettime(CLOCK_MONOTONIC)` | libc | `VP:146`, `VP:683`, `SC:241`, `AS:83` | timing |
| `pthread_mutex_*` | libc | `VP:200`, `SC:206`, `AS:73` | `g_req_lock`, `g_lock`, `g_rel_lock` |
| `atomic_load/atomic_store` on `_Atomic float` | C11 | `SC:146`, `SC:149`, `SC:615` | frame-rate vote |
| `__android_log_print` | liblog | `VP:24` (LOGI) | logcat-only lines |
| libwayland-server: `wl_global_create`, `wl_resource_create`, `wl_resource_set_implementation`, `wl_resource_get_link`, `wl_resource_for_each`, `wl_resource_get_version`, `wl_resource_add_destroy_listener`, `wl_resource_destroy`, `wl_client_post_no_memory`, `wl_display_get_event_loop`, `wl_event_loop_add_fd`, `wl_event_source_remove`, `wl_display_flush_clients`, `wl_list_*` | libwayland | `AS:89-499` (listed in P7) | protocol server |
| Mesa/Adreno: `adrenotools_open_libvulkan(..., ADRENOTOOLS_DRIVER_CUSTOM, ...)`, `dlopen("libvulkan.so")` | adrenotools / system | `vk_loader.c:23-25`, `vk_loader.c:32` | driver load (P2) |

#### P8.1 Platform calls outside vk_present.c / sc_layer.c / ahb_swapchain.c

| API / call | File:line | Use |
|---|---|---|
| `ANativeWindow_fromSurface` (libandroid) | JNI:294, JNI:681 | output Surface -> ANativeWindow (reference handed to `vk_present_set_window`) |
| JNI `FindClass`, `NewGlobalRef`, `GetStaticMethodID`, `CallStaticVoidMethod`, `AttachCurrentThread`/`DetachCurrentThread`, `NewStringUTF`, `New/Get/SetByteArrayRegion`, `Get/ReleaseIntArrayElements`, `NewFloatArray` | JNI:57-217, :329-338, :690-700; FGJNI:59-66 | JNI contract (§2) |
| `pthread_create` + `pthread_detach`, `pthread_setname_np("wl-compositor")`, `gettid`, `getpriority`/`setpriority(PRIO_PROCESS, tid, -8)` | JNI:257-263, :229-235 | compositor thread |
| `setenv("XDG_RUNTIME_DIR")` (process-wide) | JNI:252 | socket dir |
| `__android_log_print` (tag `BannerWayland`) | COMP:56-57, JNI (TAG :42), vk_loader.c, driver_probe.c | logcat |
| `wl_client_get_credentials` + read `/proc/<pid>/cmdline` | COMP:228-238 | program name / pid per client |
| `syscall(__NR_memfd_create, "banner-dmabuf-formats", MFD_CLOEXEC\|MFD_ALLOW_SEALING)` + `fcntl(F_ADD_SEALS, SEAL\|SHRINK\|GROW\|WRITE)` | COMP:2473-2483 | dma-buf feedback format table |
| `stat("/dev/dri/renderD128" \| "renderD129" \| "card0")` | COMP:2449-2456 | feedback main device |
| `timerfd_create(CLOCK_MONOTONIC, NONBLOCK\|CLOEXEC)` + `timerfd_settime(TFD_TIMER_ABSTIME)` | COMP:4632, :473 | release pacing |
| `pipe2(O_CLOEXEC\|O_NONBLOCK)` | COMP:4640 (input), banner_ext.c:120 (host queue), wl_clipboard.c:278 (`O_CLOEXEC` only; clipboard transfer) | wake-ups / transfers |
| `mkfifo(0600)` + `open(O_RDWR\|O_NONBLOCK\|O_CLOEXEC)` | COMP:4559-4563 | `$XDG_RUNTIME_DIR/test-input` |
| `open/fstat` of `$XDG_RUNTIME_DIR/keymap.xkb`, fd passed with `wl_keyboard_send_keymap` | COMP:3284-3295 | keymap |
| `fopen`, `setvbuf(_IOLBF)`, `mkdir`, `localtime_r`, `clock_gettime(CLOCK_REALTIME)` | COMP:87-153 | session log |
| `__system_property_get("debug.bannerlator.upscale.shaders")` | effects_chain.c:515 | fp32 vs half shaders |
| `adrenotools_open_libvulkan(..., ADRENOTOOLS_DRIVER_CUSTOM, ...)`, `dlopen("libvulkan.so")`, `dlsym("vkGetInstanceProcAddr")` | vk_loader.c:23-25, :32, :38; driver_probe.c:241, :250, :258 | driver load |
| `dladdr(banner_probe_driver)` | driver_probe.c:198 | find the app's native lib dir |
| `ioctl(DMA_BUF_IOCTL_EXPORT_SYNC_FILE / IMPORT_SYNC_FILE)` | driver_probe.c:514, :526 | probe |
| `dlsym(AThermal_acquireManager / AThermal_getCurrentThermalStatus)` | WL/lsfg/lsfg_governor.cpp:46-65 | LSFG thermal telemetry (governor off, E4.9) |
| `__system_property_get("debug.winnative.wfg.engine")`, `getenv("WFG_*")` | WL/wfg/vkr_dis.c:1687-1717 | WFG engine tuning (E5.1) |


### E1. Effects chain (effects_chain.c)

#### E1.1 Public functions

| Function (exact signature) | Decl / def | Callers | Meaning |
|---|---|---|---|
| `void vkp_effects_bind_device(VkDevice dev, VkPhysicalDevice pd, const VkPhysicalDeviceMemoryProperties *memprops)` | `src/effects_chain.h:31` / `src/effects_chain.c:231-234` | `src/vk_present.c:665` (dev_init, after device + frame ring) | Stores dev, pd, a copy of memprops. Builds nothing. |
| `int vkp_effects_sync(void)` | `.h:36` / `.c:149-158` | `src/compositor.c:3188` (vsync tick: `if (vkp_effects_sync()) g_dirty = 1;`); internally from `vkp_effects_active`, `vkp_effects_blit_filter`, `vkp_effects_run` | If `g_changed` or no snapshot yet: lock, copy `g_set`→`g_cur`, clear `g_changed`, unlock, log one `effects` line, return 1. Else 0. |
| `int vkp_effects_active(void)` | `.h:41` / `.c:160-163` | `src/vk_present.c:1934` (`fx = !g_plain_frame && vkp_effects_active()`), `:2455`, `:2470`; `src/compositor.c:2967` | `spatial_mode(scaling) \|\| effect_count > 0`. Modes 0/1/2 alone = not active. Note: a spatial mode (3..8) is "active" even when nothing will be upscaled (run then returns the scene). |
| `VkFilter vkp_effects_blit_filter(void)` | `.h:44` / `.c:165-168` | `src/vk_present.c:1962` (used `:2059` direct-path draws, `:2111`, `:2135` screen blits); internal `.c:687` | `NEAREST` iff `g_cur.scaling == 2`, else `LINEAR`. |
| `VkImage vkp_effects_run(VkCommandBuffer cmd, VkImage scene, int scene_w, int scene_h, int out_w, int out_h, int *res_w, int *res_h)` | `.h:52-53` / `.c:593-764` | `src/vk_present.c:2085` (swapchain pass, `mapped_w/h = (int)(scene_w*g_map.kx+0.5f)` etc. `:2081`), `:2475` (layer off-screen pass `pass_begin_impl`) | THE hook. Input `scene` in `TRANSFER_DST_OPTIMAL`. Returns image to present in `TRANSFER_SRC_OPTIMAL`, size in `*res_w/*res_h`. Returns `scene` itself (moved to TRANSFER_SRC) when nothing to do / chain unavailable. |
| `void vkp_effects_destroy(void)` | `.h:56` / `.c:437` | **No caller anywhere** (grep of `app/src/main/cpp`) | `objects_destroy(); g_dev = NULL`. |
| `void vkp_effects_set_formats(VkFormat scene_fmt, VkFormat target_fmt)` | `.h:62` / `.c:439-456` | `src/vk_present.c:2084` (`scene_fmt, scene_fmt` = R8G8B8A8 or FP16), `:2455` (`HDR_FMT, HDR_FMT` = A2B10G10R10, only `if vkp_effects_active()`), `:2470` (R8G8B8A8 ×2, only if active) | Target format change: if `g_ready != 0` (also `-1`!) `objects_destroy()` (→ `g_ready = 0`, rebuild next run), store both formats, log. Only scene format changed: `scene_release()` (view/descriptor rebuilt). |
| `void vkp_effects_set_scaling(int mode)` | `.h:66` / `.c:73-76` | JNI `src/waylandcomp_jni.c:471-473` | out of 0..8 → 0. |
| `void vkp_effects_set_upscale_sharpness(int pct)` | `.h:68` / `.c:77-81` | JNI `waylandcomp_jni.c:477-479` | clamp 0..100. |
| `void vkp_effects_set_cas(int enabled, int pct)` | `.h:70` / `.c:82-86` | JNI `waylandcomp_jni.c:483-485` | enabled→0/1, pct clamp 0..100. |
| `void vkp_effects_set_hdr(int enabled)` | `.h:71` / `.c:87` | JNI `waylandcomp_jni.c:489-491` | the **fake-HDR shader** toggle (hdr.frag), NOT the HDR composition. |
| `void vkp_effects_set_deband(int enabled, int pct)` | `.h:73` / `.c:88-92` | JNI `waylandcomp_jni.c:495-497` | pct clamp 0..200. |
| `void vkp_effects_set_screen(float brightness, float contrast, float gamma, float saturation, int fxaa, int toon, int crt, int ntsc)` | `.h:76-77` / `.c:94-107` | JNI `waylandcomp_jni.c:502-505` | colour grade + 4 toggles (mapping below). |
| `void vkp_effects_set_look(const char *name)` | `.h:79` / `.c:108-112` | JNI `waylandcomp_jni.c:663-667` (`dup_jstr` `:273-279`, NULL for a null jstring) | `snprintf(look, 48, name && *name ? name : "Custom")`. Log only. |

JNI ↔ Java (`JAVA/wayland/WaylandCompositor.java`, `public final class WaylandCompositor` `:14`, all `public static native`): `nativeSetUpscaler(int)` `:466` (I)V; `nativeSetUpscaleSharpness(int)` `:469`; `nativeSetCas(boolean,int)` `:472` (ZI)V; `nativeSetHdr(boolean)` `:475`; `nativeSetDeband(boolean,int)` `:478`; `nativeSetScreenEffects(float,float,float,float,boolean,boolean,boolean,boolean)` `:483-484` (FFFFZZZZ)V; `nativeSetLookName(String)` `:487`. The X11 `VulkanRenderer` has same-named *instance* natives with a `long handle` (`JAVA/renderer/vulkan/VulkanRenderer.java:116-121`) — different class, not this library.

#### E1.2 Settings struct and flow

`struct fx_settings` (`.c:49-60`): `int scaling` (0..8); `int sharp_pct` (0..100); `int cas_on, cas_pct`; `int hdr_on`; `int deband_on, deband_pct` (0..200); `int color_on` (derived: grade not neutral); `float brightness, contrast, gamma, saturation` (shader units, mapped+clamped); `float b_raw, c_raw, s_raw` (slider units, for the log); `int fxaa, toon, crt, ntsc`; `char look[48]`.

Defaults `g_set` (`.c:63-65`): scaling 0, sharp_pct 75, cas_on 0, cas_pct 60, deband_pct 100, gamma 1.0, saturation 1.0, s_raw 100, look `"Off"`; everything else 0 (so brightness 0, contrast 0, hdr/deband/fxaa/toon/crt/ntsc off, color_on 0).

Travel: any thread → `set_begin()` = `pthread_mutex_lock(&g_lock)` (`.c:70`), write `g_set`, `set_end()` = `g_changed = 1; unlock` (`.c:71`). `g_changed` is `static volatile int` (`.c:66`), read without lock as a fast path in `vkp_effects_sync` (`.c:150`). Compositor thread snapshot `g_cur` (`.c:67`), `g_cur_valid` (`.c:68`). Every setter sets `g_changed` even if the value did not change → one log line per setter call batch (Java comment: a Look is applied through three callbacks and "the compositor coalesces the change into one line", `JAVA/XServerDisplayActivity.java:14615-14616`).

Colour mapping (`.c:96-105`, "Same mapping as VulkanRendererContext::setColorGrade (GL ColorEffect clamps)"; identical to `WL/VulkanRendererContext.cpp:3550-3555`):
- `color_on = !(brightness==0 && contrast==0 && gamma==1 && saturation==100)` — exact float compare of the **raw slider** values (`.c:97`).
- `brightness = clamp(b/100, -1, 1)`; `contrast = clamp(c/100, 0, 2)` (a negative contrast slider clamps to 0 = no change); `saturation = clamp(s/100, 0, 2)`; `gamma = clamp(g, 0.1, 5)`.
- Shader (`WL/color.frag:42-51`): `c = clamp(rgb + brightness, 0, 1)`; `c = (c-0.5)*clamp(contrast+1, 0.5, 2)+0.5`; `c = mix(dot(c, (0.2126,0.7152,0.0722)), c, clamp(sat,0,2))`; `c = pow(c, 1/gamma)`; alpha = input alpha.

"Look" names: the C side only stores the string. Names come from Java `ScreenEffectLooks.LOOKS` (`JAVA/ui/ScreenEffectLooks.kt:64-86`: "Off", "Game Clarity", "Vivid", "Cinematic", "Competitive", "Adaptive Sharpen", "Filmic", "Arcade", "Retro CRT", "Upscale Sharp", "Pixel Clean", "Anime Edge"), matched by `updateWaylandLookName` (`JAVA/XServerDisplayActivity.java:14617-14626`; null = no match → C writes "Custom").

#### E1.3 Scaling modes

`scaling_name` (`.c:114-117`): 0 None, 1 Linear, 2 Nearest, 3 SGSR, 4 FSR, 5 FSR Fit, 6 Sharpen, 7 NIS, 8 SGSR HQ; out of range → `"?"`. `spatial_mode(m)` = `3 <= m <= 8` (`.c:118`). `cas_active` = `cas_on && cas_pct > 0` (`.c:119`). `effect_count` = fxaa+toon+color_on+cas_active+hdr_on+ntsc+crt+deband_on (`.c:120-122`).

#### E1.4 When the chain runs, sizes, pass order (`vkp_effects_run`, `.c:593-764`)

1. `vkp_effects_sync()`; `*res = scene size` (`.c:596-598`).
2. Chain resolution `cw,ch` = `out_w/out_h` if > 0 else scene size; each clamped to `FX_MAX_DIM` = 4096 (`.c:45`) and to ≥ 1 (`.c:603-607`).
3. `upscaling = cw > scene_w || ch > scene_h` (`.c:610`). `spatial = scaling` iff `spatial_mode && (scaling == 6 || upscaling)`, else 0 (`.c:611-612`) — spatial upscalers only when the scene is shown larger; Sharpen (6) at any size.
4. `nfx = effect_count`, `resize = cw != scene_w || ch != scene_h`, `npasses = (spatial||resize ? 1 : 0) + nfx` (`.c:613-617`).
5. Runs only if `(spatial || nfx)` AND `objects_ensure()==0` AND `scene_ensure` AND `target_ensure(g_t[0], cw, ch, "chain")` AND (`npasses < 2` or `g_t[1]` ok) AND (spatial 4/5 → `g_mid` cw×ch "EASU") AND (spatial 7 with `g_nis_fast` → `g_nissrc` scene_w×scene_h "NIS luma") (`.c:619-622`). Otherwise: barrier scene TRANSFER_DST→TRANSFER_SRC and return `scene` (`.c:760-763`).
6. Ping-pong: `cur` = image the next pass samples (NULL = scene), `FREE_TARGET()` = `cur == &g_t[0] ? &g_t[1] : &g_t[0]` (`.c:625-627`). `sharp01 = sharp_pct/100` (`.c:628`).

Stage 1 (scene → cw×ch):
- **spatial** (`.c:631-674`): barrier scene TRANSFER_DST→SHADER_READ_ONLY (TRANSFER/WRITE → FRAGMENT/READ). dst = FREE_TARGET (= `g_t[0]`).
  - SGSR(3)/SGSR HQ(8)/NIS(7) (`.c:636-651`): `pc_sgsr` with `vp = (1/scene_w, 1/scene_h, scene_w, scene_h)`, `edge = (7 ? sharp01 : 0.5 + sharp01*4)` (SGSR EdgeSharpness 0.5..4.5). For NIS with `g_nis_fast`: first `P_NIS_LUMA` pass scene → `g_nissrc` (scene size, push only 16 bytes = `ndc`) then NIS samples `g_nissrc` (`.c:644-650`). Pipeline `P_SGSR` / `P_SGSR_HQ` / `P_NIS`.
  - Sharpen(6) (`.c:652-659`): `P_RCAS` scene → dst, `rcas_con(sharp01)`, `outW/outH = scene size` while the quad covers the cw×ch target ("nearest scale + sharpen, as the X11 renderer does").
  - FSR(4)/FSR Fit(5) (`.c:660-673`): identical (fit vs fill = mapping's job). `P_EASU` scene → `g_mid` with `easu_con(scene_w, scene_h, cw, ch)`, `outW/outH = cw,ch`; then `P_RCAS` `g_mid` → dst with `rcas_con(sharp01)`, `outW/outH = cw,ch`.
- **resize only** (`.c:675-691`): barriers scene TRANSFER_DST→TRANSFER_SRC, dst UNDEFINED→TRANSFER_DST; `vkCmdBlitImage` full scene → full cw×ch with `vkp_effects_blit_filter()`; dst → SHADER_READ_ONLY.
- **same size** (`.c:692-698`): scene → SHADER_READ_ONLY; first effect samples the scene directly.

Stage 2 effects, LOCKED order (`.c:700-739`): FXAA → Toon → Colour → CAS → HDR(fake) → NTSC → CRT → Deband. Each writes FREE_TARGET at cw×ch, then becomes `cur`. Push: `pc_res.res = (cw, ch)` for all; CAS `extra = cas_pct/100` (`.c:728`); NTSC `extra = (float)(g_ntsc_frame++ & 3)` (`.c:732`, "period 4 … keeps the shimmer exact"); Deband `extra = deband_pct/100` (LSBs, `.c:736`); Colour uses `pc_color` (`.c:721-726`).

End: if `cur`: barrier cur SHADER_READ_ONLY→TRANSFER_SRC (COLOR_ATTACHMENT_OUTPUT/WRITE → TRANSFER/READ), `*res = cur->w,h` (= cw×ch), return `cur->img` (`.c:742-748`). If nothing ran (comment: cannot happen) scene SHADER_READ_ONLY→TRANSFER_SRC, return scene (`.c:750-755`).

#### E1.5 Intermediate images

`struct fx_target {img, mem, view, fb, ds, w, h}` (`.c:198-201`). `g_t[2]` ping-pong + `g_mid` (EASU out) (`.c:214`), `g_nissrc` (NIS luma prepass, scene size) (`.c:219`). `target_ensure` (`.c:277-309`): rebuild only if size differs; `VK_IMAGE_TYPE_2D`, format `g_fx_fmt`, 1 mip/layer, 1 sample, OPTIMAL, usage `COLOR_ATTACHMENT | SAMPLED | TRANSFER_SRC | TRANSFER_DST`, EXCLUSIVE, initial UNDEFINED; memory DEVICE_LOCAL, else any type, else index 0 (`.c:290-293`); view in `g_fx_fmt`; framebuffer on `g_rp`; descriptor from `g_dpool`. No GPU wait on destroy ("Frames are fenced, so a resize never races the GPU", `.c:274-276`).

Formats (`.c:39-44`, `.h:58-62`): `g_fx_fmt`/`g_scene_fmt` default `VK_FORMAT_R8G8B8A8_UNORM` (`FX_FORMAT`); A2B10G10R10_UNORM_PACK32 for the HDR layer picture (vk_present.c:2455); R16G16B16A16_SFLOAT for FG on an HDR10 swapchain (`FG_HDR_FMT`, `src/vk_present.c:177,2084`). The scene image is owned by vk_present; the chain only makes a view (`make_view(img, g_scene_fmt)`) + descriptor (`scene_ensure` `.c:317-324`, keyed on handle+w+h; there is **no forget hook from vk_present for the chain** — `destroy_scene_image` / `ensure_img` only notify hdrc + blend, `src/vk_present.c:1373-1379,1410-1414`).

#### E1.6 Device objects (`objects_ensure`, `.c:460-557`, lazy on first active frame)

`g_ready`: 0 not built, 1 ok, -1 failed for the session (`.c:206`). Fail if `!g_dev || !g_vk.CreateGraphicsPipelines` (`.c:462`).
- Render pass (`.c:466-485`): 1 attachment `g_fx_fmt`, load DONT_CARE, store STORE, initial UNDEFINED, final SHADER_READ_ONLY_OPTIMAL, subpass ref COLOR_ATTACHMENT_OPTIMAL. Deps: EXTERNAL→0 src `FRAGMENT_SHADER|TRANSFER` / `SHADER_READ|TRANSFER_READ` → dst `COLOR_ATTACHMENT_OUTPUT` / `COLOR_ATTACHMENT_WRITE`; 0→EXTERNAL src `COLOR_ATTACHMENT_OUTPUT`/`WRITE` → dst `FRAGMENT_SHADER|TRANSFER` / `SHADER_READ|TRANSFER_READ`.
- Sampler (`.c:487-492`): mag/min LINEAR, mipmap NEAREST, clamp-to-edge U/V/W ("what the X11 chain samples its targets with", `.c:211`).
- DSL: binding 0 COMBINED_IMAGE_SAMPLER, FRAGMENT (`.c:494-497`). Push range `VERTEX|FRAGMENT`, offset 0, size `PC_MAX_SIZE` = `sizeof(pc_easu)` = 88 (`.c:177,498`). `g_pl` = {g_dsl} (`.c:499-501`). Pool: 8 COMBINED_IMAGE_SAMPLER, maxSets 8, FREE_DESCRIPTOR_SET_BIT (`.c:502-506`).
- Pipelines `post_pipeline` (`.c:335-368`): upscale.vert + frag, no vertex input, TRIANGLE_STRIP, dynamic viewport+scissor (1 each), FILL, cull NONE, CCW, 1 sample, blend off, writeMask 0xF, subpass 0 of `g_rp`, no pipeline cache. Fragment module destroyed after creation; vertex module destroyed after all (`.c:547`).
- Pipeline slots `enum {P_SGSR, P_SGSR_HQ, P_NIS, P_EASU, P_RCAS, P_CAS, P_COLOR, P_FXAA, P_TOON, P_HDR, P_NTSC, P_CRT, P_DEBAND, P_NIS_LUMA, P_COUNT}` (`.c:212`).
- NIS coefficient UBO `coef_create` (`.c:381-420`), half set only: DSL binding 0 UNIFORM_BUFFER FRAGMENT; `g_pl_nis` = {g_dsl, g_coef_dsl} with the same 88-byte push range; 4096-byte buffer, HOST_VISIBLE|HOST_COHERENT (no fallback), filled once: `kNisCoefScale` (2048 B) then `kNisCoefUsm` (2048 B) (`WL/nis_coef.h:24,91`; 64 phases × 8 floats each, std140 vec4[128] ×2); own pool maxSets 1, range 4096.
- Per-pass recording `pass()` (`.c:572-588`): begin render pass on dst->fb (renderArea full dst), viewport/scissor full dst, bind pipeline, bind set 0 **with `g_pl`** (also for nis3), if `p == g_pipe[P_NIS] && g_coef_ds` bind set 1 with `g_pl_nis`, push constants via `g_pl` stages VERTEX|FRAGMENT, `vkCmdDraw(4,1,0,0)`. NDC always `{-1,-1,1,1}` (`.c:590-591`).
- `objects_destroy` (`.c:422-435`) destroys scene view/ds, 4 targets, pipelines, pool, layouts, coef objects, DSL, sampler, render pass; `g_ready = 0`. No `vkDeviceWaitIdle`.

#### E1.7 Half-precision selection and shader headers

Rule (`.c:512-517`): read once per `objects_ensure`: `half = !(__system_property_get("debug.bannerlator.upscale.shaders") > 0 && value == "old")`. `g_nis_fast = half && coef_create() == 0`. Same rule in X11: `WL/VulkanRendererContext.cpp:804-810`.

| Slot | half set (default) | old fp32 set |
|---|---|---|
| P_SGSR | `sgsr_half_code` (`WL/sgsr_half_frag.h`) | `sgsr_code` (`WL/sgsr_frag.h`) |
| P_SGSR_HQ | `sgsr_quality_half_code` | `sgsr_quality_code` |
| P_NIS | `nis3_half_code` (layout `g_pl_nis`) + P_NIS_LUMA `nis_luma_half_code`; if coef UBO failed: `nis_code` (fp32) | `nis_code` |
| P_EASU | `fsr_easu_half_code` | `fsr_easu_code` |
| P_RCAS | `fsr_rcas_half_code` | `fsr_rcas_code` |
| P_CAS | `cas_ffx_half_code` (AMD FFX CAS, `WL/cas_ffx.frag`) | `cas_code` (`WL/cas.frag`, the GL FSREffect CAS port — a different shader) |
| P_COLOR/FXAA/TOON/HDR/NTSC/CRT/DEBAND | `color_code`, `fxaa_code`, `toon_code`, `hdr_code`, `ntsc_code`, `crt_code`, `deband_code` (always fp32) | same |
| vertex | `upscale_vert_code` (`WL/upscale_vert.h`) | same |

Includes: `src/effects_chain.c:14-37`. The same headers are included by the X11 renderer `WL/VulkanRendererContext.cpp:28-51` (it also includes `window_vert.h`, `window_frag.h`, `downscale_frag.h`, which Wayland does not use).

#### E1.8 Push-constant layouts (`.c:172-177`; "Byte-identical to VulkanRendererContext.h")

| struct | bytes | layout | shaders (GLSL block) |
|---|---|---|---|
| `pc_sgsr {float ndc[4]; float vp[4]; float edge;}` | 36 | 0 ndc, 16 ViewportInfo, 32 edge/sharpness | sgsr/sgsr_quality (`WL/sgsr.frag:32-36`), nis/nis3 (`WL/nis.frag:51-55`, `WL/nis3.frag:63-67`) |
| `pc_easu {ndc[4]; uint32 con0..con3[4]; float outW,outH;}` | 88 | 0 ndc, 16/32/48/64 con0..3, 80 outputSize | `WL/fsr_easu.frag:68-75` |
| `pc_rcas {ndc[4]; uint32 con[4]; float outW,outH;}` | 40 | 0 ndc, 16 con, 32 outputSize | `WL/fsr_rcas.frag:54-58` |
| `pc_res {ndc[4]; float res[2]; float extra; float pad;}` | 32 | 0 ndc, 16 resolution, 24 extra | fxaa/toon/hdr/crt (res only), cas & cas_ffx (24 = sharpness), ntsc (24 = frameCount), deband (24 = strength) (`WL/fxaa.frag:18-21`, `cas.frag:23-27`, `cas_ffx.frag:57-61`, `ntsc.frag:20-24`, `deband.frag:31-35`) |
| `pc_color {ndc[4]; float b,c,g,s;}` | 32 | 16 b, 20 c, 24 g, 28 s | `WL/color.frag:31-37` |
| nis_luma | 16 pushed | ndc only | `WL/nis_luma.frag:23-25` |

`easu_con(inW,inH,outW,outH)` (`.c:182-191`, = X11 `fsrEasuCon` `WL/VulkanRendererContext.cpp:60-81` with viewport = size), each value bit-cast float→u32 (`packf` `.c:179`):
- con0 = {inW/outW, inH/outH, 0.5*inW/outW − 0.5, 0.5*inH/outH − 0.5}
- con1 = {1/inW, 1/inH, 1/inW, −1/inH}
- con2 = {−1/inW, 2/inH, 1/inW, 2/inH}
- con3 = {0, 4/inH, 0 (raw), 0 (raw)}

`rcas_con(scale01)` (`.c:192-194`): con = {packf(scale01), 0, 0, 0} — a LINEAR lobe multiplier (0 = passthrough, 1 = full), not FFX's `exp2(-stops)`; same as X11 (`WL/VulkanRendererContext.cpp:83-90`, shader `lobe * AF1_AU1(con.x)` `WL/fsr_rcas.frag:125`).

upscale.vert (`WL/upscale.vert:10-22`): vertex i → `xi=(i>>1)&1, yi=i&1`; position `(xi?ndc.z:ndc.x, yi?ndc.w:ndc.y)`; `fragTexCoord=(xi,yi)`. EASU/RCAS derive the pixel as `uvec2(fragTexCoord * outputSize)` (`WL/fsr_rcas.frag:132`, `fsr_easu.frag:219`).

#### E1.9 Log lines (all `banner_log`)

- `effects` `"all off: scaling=%s (plain blit)"` — `.c:128` (no spatial mode and no effect).
- `effects` `"%s"` — `.c:146`, line built `.c:131-144`: `"scaling=%s"` [+ `" %d%%"` sharp if spatial] + (`", CAS on %d%%"` | `", CAS off"`) + `", Look=\"%s\""` [+ `", colour b=%+.0f c=%+.0f g=%.2f s=%.0f%%"` (raw b, raw c, mapped gamma, raw s)] [+ `", FXAA on"`][`", Toon on"`][`", HDR on"`][`", NTSC on"`][`", CRT on"`][`", Deband on %d%%"`]. Buffer 400 B.
- `error` `"effects: %s image %dx%d: vkCreateImage %d"` — `.c:287`.
- `error` `"effects: %s image %dx%d (%llu bytes): vkAllocateMemory %d"` — `.c:296`.
- `error` `"effects: %s: vkCreateShaderModule failed"` — `.c:338`.
- `error` `"effects: %s: vkCreateGraphicsPipelines %d"` — `.c:366`.
- `effects` `"chain now works in %s (%s)"` — `.c:446-451` (only if `g_dev`): `"8-bit RGBA"`/`"SDR frames"`; `"FP16 RGBA"`/`"the HDR picture for frame generation"`; `"10-bit RGB"`/`"the HDR composition's picture: PQ, or tone-mapped SDR with HDR output off"`.
- `error` `"effects: no device for the chain"` — `.c:462`.
- `effects` `"NIS coefficient buffer unavailable; NIS uses nis.frag"` — `.c:517`.
- `effects` `"chain ready: 13 passes (SGSR, SGSR HQ, NIS, FSR EASU+RCAS, CAS, colour, FXAA, Toon, HDR, NTSC, CRT, deband), %s shaders, on %s"` (`"half-precision"`/`"old fp32"`, `vkp_gpu_name()`) — `.c:549-550`.
- `error` `"effects: the screen-effect chain could not be built on this driver; effects are off for this session"` — `.c:555`.
- Related in vk_present (P10): `effects` `"scene image %dx%d for the effect chain"` `src/vk_present.c:1405`.

---

### E3. HDR compose + encode, banner_color, alpha blend

#### E3.1 banner_color.h (implementation in wl_color_mgmt.c, R1)

Constants (`src/banner_color.h:38-40`): `BANNER_ADATASPACE_UNKNOWN 0`, `BANNER_ADATASPACE_BT2020_PQ 163971072` (= 0x09c60000, STANDARD_BT2020|TRANSFER_ST2084|RANGE_FULL), `BANNER_ADATASPACE_BT2020_HLG 168165376`.

`struct banner_color` (`:44-54`, immutable; a changed description = new record):
- `uint32_t identity` — id the `ready` event carried, never 0 (`:45`).
- `uint32_t primaries, tf` — wp_color_manager_v1 named values (`:46`).
- `int32_t dataspace` — ADataSpace on a display layer; 0 = none (sRGB) (`:47`). Set PQ for BT2020+ST2084, HLG for BT2020+HLG (`src/wl_color_mgmt.c:809-812`).
- `int has_st2086`; `float red[2], green[2], blue[2], white[2]` (CIE 1931 xy); `float max_lum, min_lum` (nits) — SMPTE ST 2086 (`:48-50`).
- `int has_cta861`; `float max_cll, max_fall` (nits, 0 = not given) — CTA-861.3 (`:51-52`).
- `char text[256]` — session-log summary (`:53`).

`enum banner_hdr_path` (`:137-144`): `BANNER_HDR_ZERO_COPY=0` (game's gralloc buffer on its layer, tagged), `BANNER_HDR_LAYER_COPY=1` (one 8-bit copy on its layer), `BANNER_HDR_COMPOSED=2` (whole scene composed into one PQ picture on the game layer), `BANNER_HDR_SWAPCHAIN=3` (composed PQ through an HDR10 swapchain, frame generation), `BANNER_HDR_TONEMAPPED=4` (composed, tone-mapped to SDR — NOT HDR). Gate description: `:10-23`; what an open gate offers (wp_color_manager_v1 v1, perceptual, parametric creator + mastering metadata, BT.2020 + ST 2084; dmabuf AB30/XB30): `:25-30`. Function list `:60-148` (owned by wl_color_mgmt.c; used here: `banner_color_sdr_white()` `:85` at `src/vk_present.c:1472`).

#### E3.2 hdr_compose.h API

- `HDRC_MAX_RECTS 6` (`src/hdr_compose.h:23`); `enum hdrc_mode { HDRC_OUT_PQ = 0, HDRC_OUT_SDR = 1 }` (`:25`).
- `struct hdrc_params { enum hdrc_mode mode; float sdr_white_nits /*203*/; float peak_nits /*max CLL / mastering max, else 1000*/; int count /*rects, top draw first*/; unsigned hdr_mask /*bit i: rects[i] HDR*/; float rects[6][4] /*scene px x0,y0,x1,y1*/; }` (`:27-34`).
- `void hdrc_bind_device(VkDevice dev, const VkPhysicalDeviceMemoryProperties *memprops)` (`:37`; def `src/hdr_compose.c:44-47`, memprops ignored) — called `src/vk_present.c:666`.
- `void hdrc_destroy(void)` (`:39`; def `.c:67-86`) — **no external caller**; used internally on build failure (`.c:197-201`, keeps `g_dev`).
- `void hdrc_forget_image(VkImage img)` (`:43`; def `.c:61-65`): releases `g_src` (view+ds) and any `g_dst[i]` (fb+view) for that handle — called `src/vk_present.c:1374` (destroy_scene_image), `:1412` (ensure_img for g_mixed/g_hdrscene/g_fgscene). Reason: a reused handle value must never be drawn through a stale view (`hdr_compose.h:40-42`).
- `int hdrc_encode(VkCommandBuffer cmd, VkImage mixed, VkImage out, VkFormat out_fmt, int w, int h, const struct hdrc_params *p)` (`:49-50`; def `.c:255-298`): 0 recorded, -1 unavailable (nothing recorded).

#### E3.3 hdrc_encode, step by step (`src/hdr_compose.c`)

1. Reject null/size≤0/`!p`/`objects_ensure()!=0` (`:257`); `fmt_slot(out_fmt)` must be one of `g_out[]` (`:258-259`); `src_ensure(mixed,w,h)` (`:260`); `dst_ensure(out, out_fmt, w, h, rp)` (`:261-262`).
2. Barrier `mixed` TRANSFER_DST→SHADER_READ_ONLY (TRANSFER/TRANSFER_WRITE → FRAGMENT/SHADER_READ) (`:265-272`). `mixed` is left in SHADER_READ_ONLY (vk_present re-transitions from UNDEFINED next frame, `src/vk_present.c:1459-1465`).
3. Push `struct pc_encode { float ndc[4]; float params[4]; float rects[6][4]; }` = 128 bytes (`:21`): ndc {-1,-1,1,1}; `count` clamped 0..6; `mask = hdr_mask & 0x3F`; `params = {sdr_white>0 ? sdr_white : 203, peak>0 ? peak : 1000, mode==SDR ? 1 : 0, count + 16*mask}`; copy `count` rects (`:274-283`).
4. Render pass on `g_out[slot].rp` + fb, full area, viewport/scissor full, bind pipe, set 0 = `g_src.ds`, push 128 bytes VERTEX|FRAGMENT, draw 4 (`:285-296`). `out` ends in **TRANSFER_DST_OPTIMAL** (render pass finalLayout, `:104`) — the layout `vkp_effects_run` takes its scene in.

Objects (`objects_ensure` `:161-206`, lazy, once): sampler NEAREST/NEAREST, clamp-to-edge (`:165-170`); DSL binding 0 CIS FRAGMENT; push range VERTEX|FRAGMENT 0..128 (`:176-177`); pool 2 CIS, maxSets 2, FREE bit (`:181-185`); modules `hdrc_upscale_vert_code` + `hdr_encode_code` (`:186-187`); **all three** render pass + pipeline pairs built eagerly for `g_out[3] = {A2B10G10R10_UNORM_PACK32, R8G8B8A8_UNORM, R16G16B16A16_SFLOAT}` (`:33-35,188-191`) — any failure disables the whole pass for the session. Render pass (`make_rp` `:98-127`): load DONT_CARE, store STORE, initial UNDEFINED, final TRANSFER_DST_OPTIMAL; deps EXTERNAL→0 src `FRAGMENT|TRANSFER|COMPUTE` / `SHADER_READ|TRANSFER_READ|TRANSFER_WRITE` → `COLOR_ATTACHMENT_OUTPUT`/`WRITE`; 0→EXTERNAL the reverse. Pipeline (`make_pipe` `:129-159`): same fixed state as the effects post pipeline (strip, dynamic VP/scissor, no blend, mask 0xF).

Caches: `g_src {img,w,h,view,ds}` — one entry, view format `MIXED_FORMAT` = A2B10G10R10 (`:19,39,217-232`). `g_dst[NOUT=3] {img,fmt,w,h,view,fb}` with round-robin replacement `g_dst_next` (`:40-42,239-253`) — no in-flight tracking (relies on compositor-pass frames being waited, `src/vk_present.c:71-73,2170-2173`).

#### E3.4 hdr_encode.frag (`src/hdr_encode.frag`)

- Binding 0 `sampler2D Mixed`; push block `{vec4 ndc; vec4 params; vec4 rects[6];}` (`:30-36`). Reads `texelFetch(Mixed, ivec2(gl_FragCoord.xy), 0).rgb` — target is exactly scene-sized, 1:1, no filtering (`:25-26,105`).
- Constants PQ m1 0.1593017578125, m2 78.84375, c1 0.8359375, c2 18.8515625, c3 18.6875 (`:41-45`). Column-major `BT709_TO_BT2020` and `BT2020_TO_BT709` (`:47-53`).
- `srgbToLinear` piecewise 0.04045 / 12.92 / 2.4 (`:55-59`); `linearToSrgb` 0.0031308 (`:61-65`); `pqToLinear` → luminance/10000 (`:68-71`); `linearToPq` (`:74-77`).
- `toneCurve(x, peak)` (units of SDR white): identity ≤ knee 0.8; above: `knee + (1-knee)*(1-exp(-(x-knee)/rate))`, `span = max(peak-knee, 0.05)`, `rate = max(span/3.912, 1-knee)` (ln 50; peak lands at 98 %; never steeper than identity) (`:81-87`).
- `isHdrPixel(p)`: `count = mod(w,16)`, `mask = floor(w/16)`; loop i<6 while `i < count-0.5`; first rect containing p (`x>=x0 && y>=y0 && x<x1 && y<y1`) decides via `mod(floor(mask/exp2(i)),2) > 0.5`; no rect → SDR. Float-only mask math, no bitwise ops (`:27,89-102`).
- main (`:104-129`): `sdrWhite = max(params.x, 1)`. Mode 0 (PQ out, `params.z < 0.5`): HDR pixel passes through; SDR pixel → `linearToPq((BT709_TO_BT2020 * srgbToLinear(c)) * sdrWhite / 10000)`. Mode 1 (sRGB out): SDR passes; HDR → `rel = max(BT2020_TO_BT709*(pqToLinear(c)*10000), 0)/sdrWhite`, `m = max(r,g,b)`, if `m > 1e-6` `rel *= toneCurve(m, max(params.y, sdrWhite)/sdrWhite)/m`, `linearToSrgb(clamp(rel,0,1))`. Alpha 1.0.
- Transfer functions present: **PQ and sRGB only**. HLG and scRGB/linear-FP16 are **not** implemented; FP16 output carries PQ *code values* (not linear). Every HDR-marked pixel is decoded as PQ (see E6 HLG note).

#### E3.5 Callers in vk_present.c (`compose_hdr`, `src/vk_present.c:1450-1500`)

`ensure_img(&g_mixed, scene, HDR_FMT=A2B10G10R10, TRANSFER_DST|SAMPLED|TRANSFER_SRC|COLOR_ATTACHMENT)` (`:1452-1456`); barrier mixed UNDEFINED→TRANSFER_DST, clear black (0,0,0,1), transfer→transfer memory barrier (`:1458-1470`); every draw `record_draw(... g_mixed.img, HDR_FMT, ..., LINEAR)` 1:1 ("A blit converts UNORM to UNORM by value: 8-bit sRGB and 10-bit PQ both land unchanged", `:1478`); `lowest_hdr` = first index i with `is_hdr[i]` scanning from 0 (bottom); rects from `i = n-1` (top) down to `lowest_hdr`, max 6, bit set if `is_hdr[i]` (`:1474-1492`); truncation logged once `color` `"HDR composition: more than %d windows are stacked over the HDR game - the lowest ones are treated as SDR"` (`:1493-1497`); `peak_nits = hf->peak_nits > 0 ? : 1000`, `sdr_white = banner_color_sdr_white()` (`:1472-1473`); `hdrc_encode` (`:1499`).
Call sites: `vkp_render` `:2047-2052` (out = `scene_img` = g_scene R8G8B8A8 or g_fgscene FP16, mode PQ if `g_swap_is_hdr` else SDR); layer pass `pass_begin_impl` `:2450-2454` (out = `g_hdrscene` A2B10G10R10, mode SDR if `hf->tonemap` else PQ).

#### E3.6 blend_pass (alpha composition, `src/blend_pass.c`, `src/blend_pass.h`)

Purpose: draw a surface with translucent pixels source-over with premultiplied alpha instead of a replacing blit (gamescope overlay/notification planes, shadowed popups) (`blend_pass.h:3-9`). Provenance: "Ported from DroidDeck b2eaf38, which took it from WinNative (maxjivi05, feature/wayland-gamescope 69218fc; GPL-3.0)" (`blend_pass.c:2`).

API: `void blendp_bind_device(VkDevice)` (`.h:15`, `.c:36`) ← `src/vk_present.c:667`; `void blendp_forget_image(VkImage)` (`.h:18`, `.c:53-57`, drops src+dst cache entries) ← `vk_present.c:288` (swapchain images in destroy_swapchain), `:1302` (client image_free), `:1375`, `:1413`, `:1664` (device_lost); `void blendp_begin_frame(void)` (`.h:20`, `.c:38`, `g_frame++`) ← `vk_present.c:1969, 2407`; `void blendp_set_in_flight(unsigned)` (`.h:23`, `.c:39`) ← `vk_present.c:663` (`g_async_mode ? FRAME_SLOTS(2) : 0`); `int blendp_draw(VkCommandBuffer cmd, VkImage src, VkFormat src_fmt, int src_w, int src_h, int src_general, VkImage dst, VkFormat dst_fmt, int dst_w, int dst_h, const VkImageBlit *blit)` (`.h:28-29`, `.c:278-318`) ← `vk_present.c:1366` (`record_draw`: only if `d->blend && im->sampled`; `src_general = !im->dmabuf`; on -1 the caller blits). No destroy function.

`src_general`: 1 = source is in GENERAL (shm images, sampled in GENERAL, no transitions); 0 = source in TRANSFER_SRC_OPTIMAL (dmabuf), transitioned TRANSFER_SRC→SHADER_READ_ONLY before and back after (`.c:283,303,316`; `src_layout` `:266-276`).

blendp_draw: clip dst rect from `blit->dstOffsets` (min/max, clamp to target) → empty = return 0 (nothing drawn, success) (`:289-296`); push `pc_blend {float dst[4]; float src[4];}` (`:14`): `dst` NDC from the **unclipped** `d[0], d[1]` (`2*x/w-1`), `src` UV = srcOffsets / src size (`:298-301`); render area + scissor = clipped rect, viewport = whole target (`:304-310`); bind, push 32 B VERTEX only (`:313`), draw 4.
Shaders: `src/blend.vert:1-10` (`t = (i&1, i>>1)`, position `mix(dst.xy, dst.zw, t)`, uv `mix(src.xy, src.zw, t)`); `src/blend.frag:1-9` (`outColor = texture(Surface, uv)`).
Objects (`objects_ensure` `:147-182`): sampler LINEAR/LINEAR clamp-to-edge; DSL CIS binding 0 FRAGMENT; push range VERTEX 0..32; pool 32 CIS, maxSets 32, FREE bit. Render pass per **target format**, lazily, up to `NFMT=4` (`:28-29,184-196`): load **LOAD**, store STORE, initial = final = TRANSFER_DST_OPTIMAL; deps EXTERNAL→0 `TRANSFER|COLOR_ATTACHMENT_OUTPUT` / `TRANSFER_WRITE|COLOR_ATTACHMENT_WRITE` → `COLOR_ATTACHMENT_OUTPUT` / `COLOR_ATTACHMENT_READ|WRITE`; 0→EXTERNAL `COLOR_ATTACHMENT_OUTPUT`/`WRITE` → `TRANSFER|COLOR_ATTACHMENT_OUTPUT` / `TRANSFER_READ|TRANSFER_WRITE|COLOR_ATTACHMENT_READ|WRITE` (`:66-96`). Blend: color `ONE, ONE_MINUS_SRC_ALPHA, ADD`, alpha same, writeMask **RGB only** (`:117-123`).
Caches: `g_src[NSRC=32] {img, view, ds, frame}` (`:31-32`, keyed by handle only, `:218-240`); `g_dst[NDST=12] {img, fmt, w, h, view, fb, frame}` (`:33-34,242-264`); a dst entry for the same image with different fmt/size that this frame already used → return NULL (`:247`). Recycling `OLDEST` (`:209-216`): first empty slot, else the least-recently used slot whose `frame != g_frame` and `g_frame - frame > g_keep`; none → -1.
Logs: `gpu` `"alpha composition ready on %s: translucent surfaces are blended over what is under them"` (`:174`); `error` `"gpu: the alpha composition pass could not be built on this driver; translucent surfaces are drawn opaque this session"` (`:179-180`).

---

### E4. Frame generation bridge and engine

#### E4.1 Kinds, controls (any thread)

`enum { VKP_FG_ENGINE_LSFG = 0, VKP_FG_ENGINE_WINFG = 1, VKP_FG_ENGINE_WFG = 2 }` (`src/framegen_bridge.h:31`); `VKP_FG_MAX_GENERATIONS 3` (`:33`). Names `fge_engine_name`: 2 "WFG Native", 1 "Win-FG Native", else "LSFG Native" (`src/framegen_engine.cpp:281-283`; stub `:38-40`). Java constants `FG_ENGINE_LSFG = 0, FG_ENGINE_WINFG = 1, FG_ENGINE_WFG = 2` (`JAVA/wayland/WaylandCompositor.java:503`).

State (`src/framegen_bridge.c:19-28`): `_Atomic int g_kind = LSFG`, `g_armed = 0`, `g_mult = 2`, `g_model = 3`, `g_preset = 2`, `g_cfg_dirty = 1`, `g_cache_gen`; under `g_lock` mutex: `float g_flow = 0.8f`, `g_refresh_hz = 0`, `char *g_cache_path`.

| Function | Def (`src/framegen_bridge.c`) | Behaviour |
|---|---|---|
| `void vkp_framegen_set_engine(int kind)` | `.c:92-97` | unknown kind → LSFG; store; dirty=1. |
| `void vkp_framegen_set_armed(int armed, int multiplier)` | `.c:99-105` | mult clamp 2..4; dirty only if mult changed; store armed 0/1; LOGD `"framegen: set_armed(%d, x%d)"`. |
| `void vkp_framegen_set_lsfg_cache_path(const char *path)` | `.c:107-117` | under lock: if changed (NULL-ness or strcmp) free/strdup and `g_cache_gen++`. |
| `void vkp_framegen_set_tuning(float flow_scale, float refresh_hz)` | `.c:119-127` | flow clamp 0.25..1.0; `g_refresh_hz = refresh_hz > 1 ? refresh_hz : 0`; dirty=1. |
| `void vkp_framegen_set_winfg_tuning(int model, int perf_preset)` | `.c:129-133` | model `== 3 ? 3 : 4`; preset clamp 0..2; dirty=1. |
| `int vkp_framegen_problem(void)` | `.c:148-155` | -1 if `!g_dev_ready`; 1 if `!fge_caps_ok(kind)`; 2 if `start_failed_for(kind)` or (`g_engine_ok && g_engine_kind == kind && fge_unavailable()`); else 0. |
| `const char *vkp_framegen_caps_reason(void)` | `.c:156` | `fge_caps_reason()` (LSFG reason string). |
| `void vkp_framegen_stats(float out[6])` | `.c:158-169` | see E4.7. |
| `unsigned vkp_framegen_stats_take(void)` | `.c:171` | `atomic_exchange(&g_stat_generated, 0)`; ← `src/compositor.c:4418` (10 s stats line). |

#### E4.2 JNI (`src/framegen_jni.c`) — class `com.winlator.star.wayland.WaylandCompositor`, all static

| C symbol (line) | Java decl | Sig | Action / return |
|---|---|---|---|
| `Java_com_winlator_star_wayland_WaylandCompositor_nativeSetFrameGenEngine(JNIEnv*, jclass, jint kind)` (`:10`) | `nativeSetFrameGenEngine(int)` `WaylandCompositor.java:506` | `(I)V` | `vkp_framegen_set_engine` |
| `…_nativeSetFrameGenArmed(JNIEnv*, jclass, jboolean armed, jint multiplier)` (`:16`) | `:510` | `(ZI)V` | `vkp_framegen_set_armed(armed?1:0, mult)` |
| `…_nativeSetLsfgCachePath(JNIEnv*, jclass, jstring path)` (`:23`) | `:513` | `(Ljava/lang/String;)V` | null → `set_lsfg_cache_path(NULL)`; else UTF chars, release after |
| `…_nativeSetFrameGenTuning(JNIEnv*, jclass, jfloat flowScale, jfloat refreshHz)` (`:32`) | `:516` | `(FF)V` | `vkp_framegen_set_tuning` |
| `…_nativeSetWinFgTuning(JNIEnv*, jclass, jint model, jint perfPreset)` (`:39`) | `:519` | `(II)V` | `vkp_framegen_set_winfg_tuning` |
| `…_nativeFrameGenProblem(JNIEnv*, jclass)` (`:46`) | `:524` | `()I` | `vkp_framegen_problem()` |
| `…_nativeFrameGenCapsReason(JNIEnv*, jclass)` (`:52`) | `:525` | `()Ljava/lang/String;` | `NewStringUTF(reason ? reason : "")` |
| `…_nativeFrameGenStats(JNIEnv*, jclass)` (`:59`) | `:530` | `()[F` | prefill `{0,0,0,0,-1,-1}`, `vkp_framegen_stats`, new float[6] (may return NULL on alloc failure) |

Java caller order (`JAVA/XServerDisplayActivity.java:4794-4819`, `applyWaylandFrameGen`): engine → LSFG: cache path `LsfgNative.cacheFile(this)`; WFG: `nativeSetWinFgTuning(4, WFG_PERF_PRESET=1)` (`:4718`); Win-FG: `(model, WINFG_PERF_PRESET=2)` (`:4747`) → `nativeSetFrameGenTuning(flowScale, currentDisplayRefreshHz())` → `nativeSetFrameGenArmed(multiplier >= 2, multiplier)`.

#### E4.3 Device setup

- `const void *vkp_framegen_device_features(VkInstance inst, PFN_vkGetInstanceProcAddr gipa, VkPhysicalDevice pd)` (`.h:64-65`, `.c:175-179`) ← `src/vk_present.c:572` (put on `VkDeviceCreateInfo.pNext`, `:573`; `pEnabledFeatures` is not set). Stores pd/inst/gipa; returns `fge_probe(gipa, inst, pd, VK_FORMAT_R8G8B8A8_UNORM)`.
- `fge_probe` (`src/framegen_engine.cpp:88-128`): fill instance table (`GetPhysicalDeviceProperties, GetPhysicalDeviceMemoryProperties, GetPhysicalDeviceFeatures2, GetPhysicalDeviceFormatProperties, GetPhysicalDeviceQueueFamilyProperties, GetDeviceProcAddr`, `:47-50,71-75`); enumerate device extensions; `lsfg::queryFeatures(table, pd, exts, allowVk11=false)` (`:104`; "No Vulkan 1.1 compat here: … only ever runs on Turnip … which reports 1.3+", `:102-103`); `probedFormat = R8G8B8A8`; `storageOnSwapchainFormat = probeStorageFormat` (optimal tiling features ⊇ STORAGE_IMAGE|SAMPLED_IMAGE|COLOR_ATTACHMENT|BLIT_SRC|BLIT_DST, `WL/lsfg/lsfg_probe.cpp:104-117`); `linearBlitOnSwapchainFormat = probeLinearBlit` (SAMPLED_IMAGE_FILTER_LINEAR, `:96-102`). If `!deviceGatesPass()` (queried && (api ≥ 1.3 || extensionPath) && vulkanMemoryModel && shaderStorageImageWriteWithoutFormat && shaderStorageImageExtendedFormats; `WL/lsfg/lsfg_probe.h:61-64`): `explain`, log, return NULL (`:111-115`). Else returns static `VkPhysicalDeviceFeatures2 g_f2` {`shaderStorageImageWriteWithoutFormat = TRUE`, `shaderStorageImageExtendedFormats = TRUE`} → pNext `VkPhysicalDeviceVulkan12Features g_v12` {`vulkanMemoryModel = TRUE`, `vulkanMemoryModelDeviceScope` = supported ? TRUE : FALSE} (`:117-127`). **No device extensions added.** Valid until the next call (`.h:63`). Instance must be API 1.3 for this probe (`src/vk_present.c:466-470`).
- vk_present retries: queue-priority refusal retried without global priority (`vk_present.c:578-585`); then if still failing and `fg_features`, logs `framegen` `"the driver refused the LSFG feature set (%s); device created without it"` and retries without the chain (`:586-592`).
- `void vkp_framegen_device_ready(VkDevice dev, VkQueue queue, uint32_t qfam, int features_enabled)` (`.h:67`, `.c:181-196`) ← `vk_present.c:671` (`fg_features != NULL`): resolves via `g_vk.GetDeviceProcAddr` its own `CreateImage, DestroyImage, CreateImageView, DestroyImageView, GetImageMemoryRequirements, AllocateMemory, FreeMemory, BindImageMemory, CmdPipelineBarrier, DeviceWaitIdle` (`:183-187`); `g_vk.GetPhysicalDeviceMemoryProperties`; `fge_device_ready` (fills the device table `:53-69,77-82`, `featuresEnabled`, `explain`, `g_ready = true`, `:130-140`); `g_dev_ready = CreateImage && CreateImageView && CmdPipelineBarrier`; logs availability.
- `fge_caps_ok(kind)` (`:142-146`): `!g_ready` → 0; kind 1/2 → `storageOnSwapchainFormat`; kind 0 → `g_caps.supported()` = featuresEnabled && deviceGatesPass && storageOnSwapchainFormat (`WL/lsfg/lsfg_probe.h:80-82`).
- `void vkp_framegen_device_lost(void)` (`.c:198`) ← `vk_present.c:1661`: `g_dev_lost = 1` only (no teardown).

#### E4.4 Present-path API

- `int vkp_framegen_active(void)` (`.c:282-284`) = `armed && engine_usable()`; `engine_usable` = `g_dev_ready && !g_dev_lost && fge_caps_ok(kind) && !start_failed_for(kind)` (`:260-263`). ← `vk_present.c:1935` (`fg = !g_plain_frame && …`), `src/compositor.c:2968`.
- `int vkp_framegen_extra_images(void)` (`.c:286-290`) = active ? `min(mult-1, 3)` : 0. ← `vk_present.c:861` (swapchain `want = minImageCount + 1 + g_swap_extra`, capped by maxImageCount, `:862-863`), `:1898-1902` (mismatch → log `gpu` `"frame generation now wants %d present%s per frame: rebuilding the swapchain"` + destroy_swapchain).
- `int vkp_framegen_format_ok(VkFormat fmt)` (`.c:265-269`): R8G8B8A8 → 1; else 0 if not ready/lost/refused; else `fge_format_ok(fmt)` = `probeStorageFormat && probeLinearBlit` on that format (`framegen_engine.cpp:150-153`). ← `vk_present.c:1939` (FP16 `FG_HDR_FMT` for HDR10 swapchain frames).
- `void vkp_framegen_note_acquire(int64_t wait_ns)` (`.h:39`, `.c:460-465`) ← `vk_present.c:1758` (first acquire of a frame only).
- `int vkp_framegen_run(VkCommandBuffer cmd, VkImage scene, VkImageView scene_view, int w, int h, VkFormat fmt, VkImage gens[3])` (`.h:82-83`, `.c:342-441`) ← `vk_present.c:2105` (`scene` = effects result or scene image, already GENERAL via the `b_general` barrier `:2091-2100`; `scene_view` passed as NULL and unused; `w,h = rw,rh` = effects result size; `fmt = scene_fmt`).
- `void vkp_framegen_presented(int generated)` (`.c:489-508`) ← `vk_present.c:2174` (after the frame fence wait, non-async path only; compositor-pass frames are never async, `:2170`).

#### E4.5 vkp_framegen_run step by step

1. Load kind/armed/mult; `g_planned = 0` (`:345-348`).
2. Not armed / not usable / size ≤ 0 → `log_arm_transition(0)`, return 0 (`:349`). `ensure_engine(kind)` fails → same (`:350`). Else `log_arm_transition(1)` (`:351`).
   - `ensure_engine` (`:292-318`): same kind running → ok; `start_failed_for(kind)` → 0; other kind running → `destroy_ring(); fge_stop()`; copy cache path under lock; LSFG with no path → log + `mark_failed`; `fge_start(kind, path)` fail → log + `mark_failed`; success → `g_engine_ok=1`, dirty=1, `g_built_w=h=0`, log.
3. `if atomic_exchange(g_cfg_dirty, 0)`: `fge_configure(mult, flow, hz, model, preset)` (`:353-357`).
4. `fge_prepare(w, h, fmt)` fails: if `fmt != R8G8B8A8 && fge_unavailable()` → `refuse_format(fmt, …, "build its chain")`, return 0; else if `fge_unavailable()` → log + `mark_failed`; return 0 (a prepare failure without "unavailable" just returns 0 each frame) (`:358-368`).
5. Size/format change resets `g_generating_logged` (`:369-372`).
6. `ensure_ring(w, h, fmt, mult-1)` (`:374-379`); failure: deep format → `refuse_format(…, "make its generation ring")`; 8-bit → log + `mark_failed`.
7. `n_gen = fge_plan(g_ring_n, ++g_source_frames, g_presented_rate)`, clamp to `g_ring_n`, `guard_trim(n_gen)`, `g_planned = n_gen` (`:381-384`).
8. One barrier (`:389-412`), src `ALL_COMMANDS` → dst `TRANSFER|COMPUTE_SHADER`: scene GENERAL→GENERAL, `MEMORY_WRITE` → `TRANSFER_READ|SHADER_READ`; each ring image g < n_gen: fresh ? UNDEFINED→GENERAL src 0 : GENERAL→GENERAL src TRANSFER_READ; dst `SHADER_WRITE|SHADER_READ`; clears `fresh`.
9. `fge_process(cmd, scene, w, h, n_gen)` (`:415`); for g < n_gen `fge_generate(cmd, g, n_gen, ring[g].img, ring[g].view, w, h)`, `gens[g] = ring[g].img` (`:416-419`).
10. If n_gen: barrier `COMPUTE_SHADER` → `TRANSFER`, `SHADER_WRITE` → `TRANSFER_READ`, GENERAL→GENERAL for each generated image (`:420-432`); first time per size/format log "generating: …" (`:433-438`).
11. Return n_gen (0..3).

How vk_present presents (`src/vk_present.c`): first command buffer ends with `record_screen_blit(cmd, ngen ? gens[0] : result, rw, rh, …)` (`:2111`); `presents = 1 + ngen` (`:2119`); slot k>0 acquires a new image and records `record_screen_blit(ck, k < ngen ? gens[k] : result, …)` (`:2121-2137`) — generated frames first, the real frame LAST; one `vkQueueSubmit` (wait `acqs[k]` at TRANSFER, signal `rnds[k]`, frame fence on the last) + one `vkQueuePresentKHR` per slot (`:2139-2160`); `presented_gen` counts presents with `k < ngen` (`:2158`); FIFO spaces them on consecutive vblanks ("that IS the pacing, no sleeps", `:2115-2118`; `framegen_bridge.h:13-20`). `record_screen_blit` (`:1701-1742`): swapchain image UNDEFINED→TRANSFER_DST, src GENERAL→GENERAL (`MEMORY_WRITE`→`TRANSFER_READ`, ALL_COMMANDS→TRANSFER), letterbox clear, blit src (GENERAL) with the mapping, → PRESENT_SRC. Layer mode (off-screen pass) never runs FG (`vk_present.c:2362-2363`).

#### E4.6 Generation ring

`struct ring_image {img, mem, view, fresh}`, `g_ring[3]`, `g_ring_n/w/h`, `g_ring_fmt` (`.c:60-63`). `ensure_ring` (`:224-256`): count = mult-1 (≤3); rebuild if count/size/format differ → `destroy_ring` (`:202-213`: `vkDeviceWaitIdle`, destroy views/images/memory, then `fge_forget_targets()` if engine ok). Image: 2D, `fmt` (= scene fmt: R8G8B8A8_UNORM or R16G16B16A16_SFLOAT), w×h (effects result size), 1 mip/layer/sample, OPTIMAL, usage `STORAGE | SAMPLED | TRANSFER_SRC | TRANSFER_DST`, EXCLUSIVE, initial UNDEFINED; memory **DEVICE_LOCAL required** (no fallback); view 2D same format; `fresh = 1`; kept in GENERAL for its whole life (`:221-223`). LOGD `"framegen: generation ring %ux%u x%u"`.

Format refusal (`refuse_format` `:273-280`): append to `g_refused_fmt[4]` (`:71-76`), log, `destroy_ring(); fge_stop(); g_engine_ok = 0; g_engine_kind = -1` → next frame restarts the engine; `vkp_framegen_format_ok` now 0 for that format → vk_present uses the 8-bit scene. Never counted as engine failure.

Failure (`mark_failed` `:141-144`): `g_failed_kind = kind`, `g_failed_cache_gen = g_cache_gen`. `start_failed_for(kind)` = both match (`:137-139`). Effects: `engine_usable`/`active` false, `problem` = 2. Cleared only by a cache-path change (`g_cache_gen`) or by another kind failing (overwrites `g_failed_kind`); selecting a different kind avoids it, re-selecting the failed kind stays failed (`set_engine` does not clear it).

Arm transitions (`log_arm_transition` `:320-340`): armed and mult changed → "multiplier changed" log; off→on → "armed (…)" log; on→off → "frame generation off (%llu …)" + reset `g_generating_logged`. When disarmed the engine and ring stay alive (`framegen_bridge.h:40`).

#### E4.7 Pacing guard and stats

Queue guard ("Idea and model from qwertypower's WinNative PR #797", `.c:443-449`): `guard_period_ns` = `1e9/g_refresh_hz` (0 if hz ≤ 1 → guard off) (`:454-458`). `note_acquire(wait)`: if `wait > period/2`: `g_queue_end_ns = max(g_queue_end_ns, now + 2*period)` (`:460-465`). `guard_trim(n)` (`:467-477`): `ahead = queue_end > now+period ? (queue_end-now-period)/period : 0`; `if ahead > 2: n--` (at most one per frame), `g_trimmed++`; log every 600th call (incl. the first). `guard_presented(presents)` (`:479-487`): per present `queue_end = max(queue_end + period, now + period)`; called by `vkp_framegen_presented` with `generated + 1`.

Rates (`vkp_framegen_presented` `:489-508`): accumulate presents (`generated+1`) and sources (1) per window; `g_stat_generated += generated` (atomic), `g_total_generated += generated`; every ≥ 0.5 s window: `rate = presents/elapsed`, EMA `x += (new - x)*0.25` (first value taken as is) for `g_presented_rate` and `g_source_rate`.

`out[6]` (`.c:158-169`; header meaning `framegen_bridge.h:53-56`): `out[0] = g_planned` ("generations trusted"), `out[1] = g_planned` ("planned"; "the governor is off on both paths"), `out[2] = g_source_rate` (own measurement for every engine), `out[3] = g_presented_rate`, `out[4] = thermal` from `fge_telemetry` (LSFG engine only; `ProbeGovernor::thermal_` = -1 unless the governor polls, and `governorEnabled_ = false` (`WL/lsfg/lsfg_engine.h:124`, cap only called under it `WL/lsfg/lsfg_engine.cpp:210-218`) → effectively -1), `out[5] = -1` (ms per generated frame never measured). Values are not reset on disarm (vkp_framegen_run/presented stop being called).

Telemetry `fge_telemetry` (`framegen_engine.cpp:272-279`): LSFG only — `acceptedGenerations()`, `sourceRate()`, `thermalStatus()`; others 0/0/-1. Accepted and source rate are read but unused by the bridge (`.c:159-162`).

#### E4.8 Engine facade (`src/framegen_engine.cpp`) per kind

| fge_* | WFG (2) | Win-FG (1) | LSFG (0) |
|---|---|---|---|
| `fge_start` `:155-204` (always `fge_stop()` first; `!g_ready` → -1) | `wfg::Engine::init(table, pd, dev)`; build "WFG_UPSTREAM" or "embedded chain" | `winfg::Engine::init(table, pd, dev, qfam, queue)`; build `"chain %s, src %s"` (WINFG_UPSTREAM, WINFG_CHAIN_HASH) | needs non-empty cache path; `lsfgVkdInit(table)`; `lsfg::Engine::init(dev, pd, cache, spirvTarget)`; build `"spirv target 0x%x, cache %s"` |
| `fge_stop` `:206-212` | `vkDeviceWaitIdle` if any engine, reset all three, `g_kind = -1` | | |
| `fge_configure(mult, flow, hz, model, preset)` `:220-233` (mult < 2 → 2) | `g_wfg_cap = mult-1`; `configure(preset >= 2 ? kMinSideFast(180) : kMinSideBalance(252), 0, hz > 1 ? hz : 60)` (`WL/wfg/wfg_engine.h:15-16`); flow/model ignored | `configure(mult, model, preset, flow)` | `configure(mult, targetRate 0, flow, hz)`; model/preset ignored |
| `fge_prepare(w,h,fmt)` `:235-243` | `prepare` | `prepare` | `setGuestExtent(w,h)` then `prepare` |
| `fge_plan(cap, src_frames, rate)` `:245-252` | `plan(min(cap, g_wfg_cap), src_frames)` | `plan(cap)` (= `min(mult-1, cap, 3)` once 2 frames seen, `WL/winfg/winfg_engine.cpp:85-89`) | `setPresentedRate(rate)`; `plan(cap, src_frames)` |
| `fge_process` `:254-258` | `process(cmd, src, w, h, gens)` | same | same |
| `fge_generate(cmd, g, count, img, view, w, h)` `:260-265` | `generateInto(cmd, g, g, …)` | `generateInto(cmd, g, count, …)` | `generateInto(cmd, g, g, …)` |
| `fge_forget_targets` `:267-270` | `forgetTargets` | (none) | `forgetTargets` |
| `fge_unavailable` `:214-218` | `g_wfg && unavailable()` | `g_winfg && unavailable()` | `g_lsfg && unavailable()` |

`fge_format_ok` / `fge_caps_ok` / `fge_caps_reason` see E4.3/E4.4. `fge_build_info` returns `g_build[96]` (`:284`).

#### E4.9 Engines (only as far as the facade uses them)

- **LSFG Native** (`WL/lsfg/`): contract `WL/lsfg/lsfg_engine.h:56-99`. Needs: device API ≥ 1.3 (here; allowVk11 false), `vulkanMemoryModel`, `shaderStorageImageWriteWithoutFormat`, `shaderStorageImageExtendedFormats` enabled at device creation (`WL/lsfg/lsfg_probe.h:10-22`), storage+sampled+color-attachment+blit-src/dst on the ring format. Dispatch: global `vkd` (`LsfgVkDispatch`, 34 entry points, `WL/lsfg/lsfg_vkd.h:27-70`) filled by `lsfgVkdInit` from the VkTable ("one Vulkan compositor per process", `:18-20`). Shaders: 25 compute modules from the SPIR-V cache file (`init` `WL/lsfg/lsfg_engine.cpp:99-119`); cache = `<filesDir>/lsfg-native/shaders.cache` (`JAVA/core/LsfgNative.java:60`), built by `LsfgNative.ensureCache` (`:108`, JNI in libvulkan_renderer `WL/lsfg/lsfg_jni.cpp`) from the user's `<filesDir>/lsfg-vk/Lossless.dll` (`LsfgNative.java:55`; DXBC RCDATA translated with the vendored DXBC translator, `WL/lsfg/lsfg_dll.h:1-31`). `process` copies the source (GENERAL→TRANSFER_SRC→GENERAL around `vkCmdCopyImage`, so the source needs TRANSFER_SRC usage and the same format as the chain) into a 2-deep input ring only when generating/priming (`WL/lsfg/lsfg_engine.cpp:52-91,276-306`); plan returns 0 until warm (`kRequiredFrames 2`, `kRecurrenceFrames 2`, `:26-27`) and spends one frame priming history; flow scale clamp 0.25..1.0, stepped by 1/20 vs. peak guest width (`:30-32,147-152`); chain build failure → `unavailable_` sticky (`:169-177`). Thermal via dlsym `AThermal_*` (`WL/lsfg/lsfg_governor.cpp:49-70`), governor off. Log tag `LsfgEngine`.
- **Win-FG Native** (`WL/winfg/`): contract `WL/winfg/winfg_engine.h:39-71`; dispatch tables copied from VkTable (`winfgVkdInit`, `WL/winfg/winfg_vkd.cpp`; requires e.g. `CmdClearColorImage`, `ResetDescriptorPool`, `MapMemory`); ten embedded shaders (MIT, `winfg_engine.h:18-19`); own 2-slot input ring copied every frame (`winfg_engine.cpp:91-115`); `init` gets qfam+queue. No device features. Log tags `win-fg`, `WinFgVkd`. `config.hpp` env readers (`WIN_FG_*`) exist but `load_config()` is never called (grep).
- **WFG Native** (`WL/wfg/`, WinNative "72d145bc", MIT): `wfg_engine.cpp:14-77` wraps `vkr_dis_*`; global hidden `wfg_vkd` filled from VkTable (`WL/wfg/vk_dispatch.h:15-34`); `vkr_dis_create` audits formats (R32G32_SFLOAT, R16G16_SFLOAT, R32G32B32A32_SFLOAT, R32_SFLOAT storage+sampled; R8G8B8A8 storage+blit-src; R16/R32 float luma storage+sampled+linear; `WL/wfg/vkr_dis.c:1609-1666,1725`); `prepare` does `vkDeviceWaitIdle` + rebuild, failure sticky `unavailable_` (`wfg_engine.cpp:43-55`). Static lib `wfg` (`app/src/main/cpp/CMakeLists.txt:192-195`). Log tags `wfg-native`, `WFG`.
- Threads: none of lsfg/, winfg/, wfg/ create threads (grep for `std::thread`, `pthread_create`, `std::async`: none). Everything runs on the compositor thread inside `vkp_render`; all recording is into the caller's command buffer (no own submits found in winfg/wfg; LSFG uses `vkd` table without QueueSubmit).

#### E4.10 Stub vs real engine (CMake)

`WCMAKE:57-98`: `if (TARGET dxbc AND EXISTS winlator/lsfg/lsfg_engine.cpp AND EXISTS winlator/winfg/winfg_engine.cpp)` → compile `framegen_engine.cpp` + 17 lsfg + 3 winfg + `wfg/wfg_engine.cpp`, CXX `-std=c++17 -fvisibility=hidden`, defines `WINFG_UPSTREAM`, `WINFG_CHAIN_HASH`, `WFG_UPSTREAM`, link `dxbc wfg atomic`; else `framegen_engine_stub.c`. `dxbc` comes from the app's `app/src/main/cpp/CMakeLists.txt:19` (before `add_subdirectory(waylandcomp)` `:358`; `WFG_UPSTREAM "WinNative 72d145bc"` `:192`, `WINFG_UPSTREAM "v0.3.0"` `:211`, hash = first 12 hex of SHA-256 over 6 chain files `:212-226`). The standalone build (`app/src/main/cpp/waylandcomp/standalone/CMakeLists.txt:8-9`, CI `build-waylandcomp.yml`) has no `dxbc` → stub. Stub (`src/framegen_engine_stub.c:5-41`): probe NULL, caps 0, reason `"frame-generation engines not built into this compositor"`, format 0, start -1, unavailable 1, plan 0, telemetry 0/0/-1, build `"stub"` → `problem()` = 1 once the device is up.

---


## 5. Driver handling

Device creation on the loaded driver (extensions, queue, priority, retries) is P2; driver choice on the Java side is J3 "Compositor driver selection".

### 5.1 vk_loader.c — how the compositor opens its Vulkan driver

- One process-wide table `struct vk_api g_vk` (vk_loader.h:44-49) holding exactly the entry points listed in `VK_GLOBAL_FUNCS` / `VK_INSTANCE_FUNCS` / `VK_DEVICE_FUNCS` (vk_loader.h:12-42). **All compositor Vulkan calls go through `g_vk.*`**; the library does not link `libvulkan` (CMakeLists.txt:102-110).
- `vk_loader_open(driver_path, library_name, native_lib_dir)` (vk_loader.c:17-47):
  - all three non-NULL: `tmpdir = driver_path + "temp"` (driver_path must end in `/`), `mkdir(tmpdir, 0770)`, then (vk_loader.c:23-25) `adrenotools_open_libvulkan(RTLD_LOCAL|RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, tmpdir, native_lib_dir /*hook lib dir*/, driver_path /*custom driver dir*/, library_name, NULL, NULL)`; logs `adrenotools Turnip handle=%p (%s / %s)` (INFO, or ERROR when NULL).
  - otherwise, or when that failed (vk_loader.c:31-36): `dlopen("libvulkan.so", RTLD_LOCAL|RTLD_NOW)` = the platform loader / Qualcomm System driver; logs WARN `no adrenotools driver -> system libvulkan handle=%p (dmabuf import likely unsupported)`.
  - `dlsym(handle, "vkGetInstanceProcAddr")` (vk_loader.c:38), global functions resolved with `gipa(NULL, ...)`. Returns 0 iff `vkCreateInstance` resolved.
- `vk_loader_load_instance(inst)` resolves the instance list through `gipa(inst, ...)`; `vk_loader_load_device(dev)` resolves the device list through `vkGetDeviceProcAddr` (vk_loader.c:51-61). `vk_loader_gipa()` (vk_loader.c:49) hands the driver's `vkGetInstanceProcAddr` to the frame-generation engines (vk_loader.h:57-59).
- The handle is never dlclosed (driver_probe.c:8-9 states the same policy for its handles).
- Which driver: Java passes `driverPath/libraryName/nativeLibDir` in `nativeStartWithSurface` -> `vk_present_set_driver` (JNI:291). The caller-side choice (shortcut/container Turnip, bundled Turnip fallback, System driver) is in J3 "Compositor driver selection". Turnip vs System driver changes behaviour inside vk_present.c (`vkp_gralloc_import()`: the System driver cannot import dma-buf modifiers, so game frames are imported through their AHardwareBuffer instead, COMP:996-1001; see §4).

### 5.2 driver_probe.c — `nativeProbeDriver(libPath)` -> JSON

- Purpose: measure, on a given driver .so, what the Wayland path depends on, without touching the running compositor (own dlopen handle, own function table `struct probe_vk` driver_probe.c:74-90, own instance + device, destroyed before return). Callable before/beside/without a compositor; up to ~2 s (budget `PROBE_BUDGET_MS 2000`, every wait bounded by 2 s, :62-63).
- Library cache: up to 4 distinct paths per process (`g_libs[4]`, mutex), opened once and kept (:187-267). Path `NULL`/"" = system `libvulkan.so` ("loader":"system"); otherwise adrenotools with the file's folder (with trailing `/`) as driver dir, `<folder>probe-temp` as temp dir (created), the folder containing `libbannerwayland.so` (found with `dladdr`, :196-206) as hook dir ("loader":"adrenotools"). A 5th distinct path fails with `too many distinct drivers probed in this process`.
- Steps (banner_probe_driver :555-769): instance at API min(loader, 1.3) named `banner-driver-probe`, no surface extensions -> first physical device with a graphics queue -> identity (`device_name`, `vendor_id`, `device_id`, `api_version`, `driver_version`, `driver_version_raw`, and `driver_id/driver_name/driver_info` on 1.2+ or VK_KHR_driver_properties) -> `extensions{external_fence_fd, external_semaphore_fd, external_memory_fd, external_memory_dma_buf, image_drm_format_modifier, android_external_memory_ahb, global_priority (ext name or null), global_priority_query}` -> `drm_modifiers`, `ahb_export` -> device with HIGH global priority first, retried without it (`global_priority{ext, allowed[], high_accepted, refusal}`) -> `ok:true` -> tests, each skipped when the budget is spent: `test_fence_fd` (`sync_fd_fence`), `test_semaphore_fd` (`sync_fd_semaphore`), `test_zero_timeout` (KGSL zero-timeout poll bug: 16 x vkCmdFillBuffer over 32 MB (8 MB fallback), `vkWaitForFences(timeout 0)` timed right after submit, fills doubled up to 256 while inconclusive, 3 conclusive samples -> `kgsl_zero_timeout_bug`, `_samples[]`, `_conclusive`), `test_dmabuf_ioctls` (exports a small allocation as dma-buf, tries `DMA_BUF_IOCTL_EXPORT_SYNC_FILE` `_IOWR('b',2)` and `IMPORT_SYNC_FILE` `_IOW('b',3)` -> `dmabuf_sync_file_ioctl`, `dmabuf_sync_file_import`, `*_errno`) -> teardown (`DeviceWaitIdle` + destroy only if every fence signalled, else `device_leaked:true`) -> `probe_ms`, `error` (null or text). Full key list and example in driver_probe.h:13-45. JSON strings are ASCII-only (non-ASCII -> `?`, :116) because Java receives modified UTF-8. Logcat `driver probe (%s): done|<error>` (:766-767).
- What is cached and where: only the library handles (above) on the native side; the JSON is cached by the Java side (`WaylandDriverProbe.java`: `files/wayland_probe/<driverId>.json`, keyed by app versionCode; J1/J3) and read at launch by `waylandAdapterEffective()` to pick adapter/zero-copy defaults (`WaylandAdapterSettings`, J1).
- driver_probe.c:13-39 is the code's own list of every `BANNER_WAYLAND_*` / `BANNER_WSI_*` switch (confirmed 2026-10-03) — reproduced in §1.4.

### 5.3 vk_import.c — dead code

`src/vk_import.c` / `vk_import.h` (an early "M4-import de-risk" spike that links `vkCreateInstance` directly and logs with `fprintf(stderr, "[imp] ...")`) is **not in `add_library(bannerwayland ...)`** (CMakeLists.txt:7-38) and `vk_import_dmabuf` has no caller. The real import code is `vkp_image_import_dmabuf` in vk_present.c (§4). Do not port vk_import.c.

## 6. Input path

### 6.1 Transport

Every input JNI call (and `nativeVsync`) only writes one `struct input_msg { int type; int p1; int p2; int p3; }` (16 bytes, < PIPE_BUF so atomic) to the non-blocking `O_CLOEXEC` pipe `g_input_pipe` (created in `banner_wayland_run`, COMP:4640-4645); writes before the compositor runs are dropped (`g_input_pipe[1] < 0`, :4335). The compositor thread drains it in `on_input_readable` (:4312-4330). Because vsync ticks share the pipe, input and ticks are processed in arrival order.

| type | producer | p1, p2, p3 | handler |
|---|---|---|---|
| 0 (default) | `nativeSendPointer` (:4334-4339) | action 0 down/1 move/2 up, x, y in INPUT_SPACE | `deliver_pointer` :4123-4138 |
| 1 | `nativeSendKey` (:4352-4357) | evdev, state | `key_event` :4278-4309 |
| 2 | `nativeSendSceneInput(2,a,b)` | scene x, y | `pointer_event(x,y,0,0)` |
| 3 | `nativeSendSceneInput(3,a,b)` | evdev button, pressed | `pointer_button` (at current position) |
| 4 | `nativeSendSceneInput(4,a,_)` | wheel steps (negative = up) | `scroll_event` :4254-4276 |
| 5 | `nativeVsync` (:4360-4365) | frame time hi, lo | `on_vsync` :3174-3190 |
| 6 | `nativeSendSceneInput(6,a,b)` | dx, dy in 1/256 px | `pointer_delta(p1/256.0, p2/256.0)` |
| 7/8/9/10 | `nativeSendTouch` (:4343-4349) | finger id, x, y INPUT_SPACE | `deliver_touch(action 0/1/2/3)` :4149-4245 |

A second input source for scripted tests: FIFO `$XDG_RUNTIME_DIR/test-input` (mode 0600, recreated at start, opened `O_RDWR|O_NONBLOCK` so it never hits EOF; :4552-4564). Lines in scene coordinates: `move X Y`, `click X Y`, `rclick X Y`, `dclick X Y`, `down/up X Y`, `rdown/rup X Y`, `rel DX DY`, `key CODE`, `keydown CODE`, `keyup CODE`; each logged `test  input: %s` (:4492-4532). Lines > 511 bytes are dropped.

### 6.2 Coordinate spaces

- **INPUT_SPACE** = 1920x1080 over the whole output surface (COMP:172-174), used by `nativeSendPointer` / `nativeSendTouch`. Converted to output pixels (`x * ow / 1920`) and then through the inverse of the present mapping `vkp_output_to_scene` (letterbox bars, FILL crop, TOP/BOTTOM alignment; vk_present.c:414); if nothing has been drawn yet (no output size / map) a plain stretch to the scene is used; result clamped to `[0, scene-1]` (:4126-4136, :4153-4163).
- **Scene** = virtual-desktop pixels (desktop surface size, else the largest toplevel, else 1920x1080; `scene_size` :2685-2703). Used by `nativeSendSceneInput`, the pointer-lock upcall, IME caret rects and the test FIFO.
- Events to a toplevel are surface-local = scene minus the toplevel's `set_window` position (0,0 for the desktop and unplaced windows) (:3992-3994, :4219-4221).

### 6.3 Pointer (`pointer_input`, COMP:3944-4018)

1. Non-synthetic input stamps `g_last_user_input_ns`. Buttons BTN_LEFT..+31 tracked in `g_ptr_buttons`.
2. Delta: relative input = the given delta; absolute input = difference from the previous absolute position (`g_raw_x/y`), 0 for the first.
3. Target: lock active -> the locked surface (position frozen). Otherwise relative input moves `g_ptr_x/y` by the delta clamped to the scene; confine clamps; target = constrained surface, else **the desktop surface when a desktop exists**, else implicit-grab surface or `toplevel_at(x,y)` (topmost toplevel whose rect contains the point; a press sets `g_grab` + `g_key_target`, release clears the grab).
4. Requires the target client to own a wl_pointer, else dropped.
5. `pointer_focus` (:3359-3377): leave (+frame) on every other focused pointer except the hover window's, enter on all pointer objects of the target client; persistent constraints re-arm on enter.
6. Desktop mode hover (:3385-3421): with no button held, the program window under the pointer (not owned by the desktop's client) also gets enter/leave on **its own client's** wl_pointer, for the cursor only (motion/buttons/scroll still go to the desktop surface). While hovered, the desktop client's `set_cursor` requests are stored and replayed when the hover ends (:3238-3250).
7. `motion` (unless locked), `relative_motion` to the client's relative pointers, `button` (serial, ms time) and `frame` (v5+) on every pointer object of the client.
8. A press while not locked sets `g_ime_click = toplevel_at(...)` and calls `banner_text_input_refocus()` (:4012-4016).

`deliver_pointer` (INPUT_SPACE) maps action 0 -> BTN_LEFT pressed, 2 -> BTN_LEFT released, 1 -> motion only (:4137).

Scroll (`scroll_event` :4254-4276): target = constrained surface, else desktop, else grab, else window under pointer; per pointer object: v8+ `axis_value120(VERTICAL, steps*120)`, v5-7 `axis_discrete(VERTICAL, steps)`, then always `axis(t, VERTICAL, wl_fixed(steps*10))` and `frame` (v5+). No axis_source.

### 6.4 Touch (`deliver_touch`, COMP:4149-4245)

- Up to 10 tracked fingers (`MAX_FINGERS`, :640). A finger is bound to the surface it went down on (desktop surface when there is one, else `toplevel_at`); no window under it -> logged `touch  no window under the finger at %.0f,%.0f`.
- One log line per down: `touch  %s gets touch|the pointer (it takes no touch) at %.0f,%.0f (id %d)` (:4196-4198; "so a test can see where a touch went").
- Client with a wl_touch: `down(serial, t, surface, id, x, y)` / `motion(t, id, x, y)` / `up(serial, t, id)` + `frame` (always; WL_TOUCH_FRAME_SINCE_VERSION is 1) to **every** wl_touch of that client (:4226-4242). Cancel (type 10): `cancel` to every wl_touch with a focus, all fingers forgotten, and the pointer-fallback button released (:4170-4180).
- Client without wl_touch: the first finger drives the pointer (press on down, motion, release on up); other fingers ignored while it is down (:4199-4218).
- `seat_get_touch` logs `touch  %s takes touch (wl_touch v%u)` (:3309).

### 6.5 Cursor image (wl_pointer.set_cursor -> app overlay)

- `cursor_set` (:3204-3232): NULL surface = hidden (authoritative "no pointer" for mouse-look games); otherwise the surface gets ROLE_CURSOR (refused if it already has another role) and its committed **wl_shm** image (<= 128x128 px, stride >= w*4, :594-608) is copied under `g_cursor_lock` into `g_cursor_px` (ARGB8888, as stored by the client); hotspot stored; `g_cursor_serial++` on every change. dmabuf cursor buffers are released without being shown ("wl_shm only: Wine draws cursors in software", :610).
- Pre-image quirk: winewayland commits a new cursor surface's image BEFORE set_cursor gives it the role, so the last small shm image of a role-less surface is kept in `g_pre_px` and shown the moment that surface becomes the cursor (:565-570, :1459-1464, :3220-3226).
- The app reads it with `nativeCursorSnapshot` (§2.2) and draws it itself, above every present path.

### 6.6 Keyboard and focus

- `key_event` target order (:4278-4293): text-input target (`banner_ime_target`: last clicked mapped window, else topmost mapped toplevel not owned by the desktop's client, :4386-4393) -> `g_key_target` if mapped and not the desktop -> the desktop -> topmost toplevel. Reason: "a key handed to explorer's desktop hwnd is queued to explorer's thread, not to the foreground program" (:4279-4283).
- Focus moves on the key itself (`keyboard_focus`: leave on other keyboards, enter+modifiers on all keyboards of the target client, then `banner_clipboard_keyboard_focus(client)`, :3454-3475). Key sent with serial + ms time to every keyboard object of the client.
- Window-manager style activation (:3477-3564): on map, a toplevel that is the topmost program window, >= 200x150 (`FOCUS_MIN_W/H`), not the desktop's own client (explorer), is activated unless a pointer constraint holds or a key was typed in the last 2 s while focus is held. When the focused window closes or a keyboard is bound late, the topmost program window takes focus (`focus_topmost_if_unfocused`). Activation = `g_key_target` + `g_ime_click` + keyboard enter + text-input refocus + log `window  focused %s (%s)`, then per `g_auto_activate`: BRING_TO_FRONT -> log `bring to front: %s hwnd %#x` + `onBringToFront(exe lower-case, hwnd)`; CLICK -> one synthetic left click at window x+2,y+2 after 3 s (retry every 150 ms up to 8 tries while a constraint holds; skipped if no longer topmost or real input in the last 2 s; once per window; raw position preset so no relative jump; pointer restored) (:4050-4118).

Java side of input (where each event comes from, key mapping, threads):

### J5. Input from Java

Coordinate spaces: **output space** = fixed 1920×1080 (`WC:229, 553`; Java maps view px `x/vw*1920`, `y/vh*1080`, `XSDA:11698-11712`); native maps output→scene through the fullscreen/alignment mapping (`app/src/main/cpp/waylandcomp/WAYLAND_RUNTIME.md:98-103`). **Scene space** = virtual desktop px = `xServer.screenInfo` (`WC:493-495`).

1. **Touch (normal path)**: `TouchpadView` and `InputControlsView` sit above the compositor SurfaceView (`XSDA:14133, 14155`, comment `XSDA:14161-14165`; overlay cursor brought to front `XSDA:14166`); they inject into the Java X server; `XServer.InputSink` forwards: `onPointerMove(x,y)` → `nativeSendSceneInput(2,x,y)` + overlay cursor move (`XSDA:11270-11283`); `onPointerButton` → type 3 with evdev BTN_LEFT/RIGHT/MIDDLE `0x110/0x111/0x112` and `b=1/0`, scroll up/down → type 4 `a=-1/+1` on press only (`XSDA:11284-11297`); left release also `WTI.onUserTap` (`XSDA:11285-11288`). Sink is invoked by `XServer.injectPointerMove/Delta/Button/Key` (`xserver/XServer.java:219-262`).
2. **Touch pass-through**: TouchpadView forwards raw MotionEvents to `waylandSurfaceView.dispatchTouchEvent` only when `gamescopeMode && waylandTouchscreenMode()` (`XSDA:14131`, `widget/TouchpadView.java:253-276`). The SurfaceView listener (`XSDA:11334-11411`): touchscreen mode → real wl_touch via `sendTouch` (CANCEL first on ACTION_DOWN, DOWN/MOVE per pointer id/UP/CANCEL); otherwise touchpad-cursor emulation → `nativeSendPointer(0/1/2)` (`XSDA:11377-11410`). Because pass-through requires touchscreen mode, the `nativeSendPointer` branch appears unreachable in current wiring — UNCLEAR (could only be hit if the Touch choice flips mid-gesture).
3. **Keys** (`XSDA:16243-16283`, dispatchKeyEvent, UI): only non-controller key events (`ExternalController.isControllerKeyEvent`), excluding BACK/HOME/VOLUME_*/BUTTON_MODE. Mapping `androidKeyToEvdev` (`XSDA:16345-16397`; letters, digits, Enter/NumpadEnter 28, Space 57, Tab 15, Del 14, ForwardDel 111, Esc 1, Shift 42/54, Ctrl 29/97, Alt 56/100, Caps 58, arrows 103/108/105/106, Home 102, End 107, PgUp 104, PgDn 109, Insert 110, punctuation, F1-F12 59-68/87/88; else -1). Fallbacks: character → `keycodeForChar(unshiftedChar(ch))` (`XSDA:16313-16343`, US layout tables `XSDA:16320-16321`); synthesized Shift 42 down/up around the key for soft keyboards (`deviceId <= 0`) when the char needs Shift (`XSDA:16258-16278`); finally `event.getScanCode()`. Keys from the X server sink: `XKeycode.id - 8` (`xserver/XServer.java:233-236`).
4. **Relative mouse / pointer lock**: `WinHandler.setWaylandMouseRouting(true)` (`XSDA:11239`) makes `WinHandler.mouseEvent` call `waylandMouseEvent` instead of the guest: MOVE → `sendPointerDelta(dx,dy)` = type 6 `(dx*256, dy*256)` (1/256 px units, `WAYLAND_RUNTIME.md:66`), buttons type 3, wheel type 4 `steps = -round(delta/120)` (min ±1) (`winhandler/WinHandler.java:682-706`). Lock callback: locks shorter than 120 ms are treated as SetCursorPos warps (pointer re-synced via `xServer.syncPointerPosition`, `aimTracker.onWarp`); real locks switch `XServer.setExternalRelativeMode` + pointer capture (`XSDA:2147-2189`).
5. **Text / IME**: `SurfaceInputView.onCreateInputConnection` → `GuestInputConnection` (`WTI:55-63, 278-376`): commit → `textInputCommit(utf8)`; composing → `textInputPreedit(text, -1)` → native `(utf8, -1, -1)` (`WC:199`); finish with empty composing → preedit ("",0); delete → `textInputDelete(before, after)`; IME `sendKeyEvent` / editor action → `activity.dispatchKeyEvent` (wl_keyboard path) (`WTI:344-366`). yserver sessions type through `WinHandler.typeText` instead (`XSDA:11620-11644`). XMB keyboard: `GuestWaylandTyper` (J1).
6. **Clipboard**: J1 `WCS`; Android→guest is announce-only (`setClipboardPending`), text sent on request.
7. **Gamepad**: not sent to the compositor; controller key events stay on WinHandler/XInput (`XSDA:16238-16243`). Pad input only affects the overlay cursor auto-hide (`XSDA:2047-2077`).
8. **Vsync**: Choreographer → `nativeVsync(frameTimeNanos)` (J2).
Threading: input natives are documented as callable from the UI thread and queued through a pipe drained on the compositor thread (`compositor.c:4637-4644`); Java also calls `nativeSendKey`/`nativeTextInputCommit` from "guest-keys" and scene input from WinHandler callers (thread UNCLEAR).

---


## 7. Known workarounds and quirks that must survive

Each list keeps the reason the code gives. 7.1 = compositor core / JNI / probe / loader; then the module lists R7.3 (protocol modules), P11 (present side), E6 (effects, HDR, frame generation), J8 (Java side).

### 7.1 compositor.c / waylandcomp_jni.c / driver_probe.c / vk_loader.c

| Where | Quirk (comment, short) | Must survive in Rust |
|---|---|---|
| COMP:4589-4598 | fixed socket `wayland-0`; "wl_display_add_socket_auto would drift to wayland-1/2/... if a stale socket exists, and the guest only ever looks for wayland-0" | unlink stale `wayland-0` + `.lock`, bind exactly `wayland-0` |
| COMP:4579-4581 | GPU up before the socket: "loading Turnip the first time can take many seconds, and it must not stall a client mid-handshake" | Vulkan init before `add_socket` |
| COMP:4611, 4615 | wl_output must be v4 (libdecor), wl_seat v9 (gamescope refuses < 8) | advertise those versions |
| COMP:1899-1901 | xdg_wm_base v3 for `xdg_popup.reposition` (CachyOS winewayland) | v3 + reposition |
| COMP:1833-1834 | toplevel configure at once with ACTIVATED (+FULLSCREEN): "gamescope waits for the fullscreen state before it drops its libdecor frame, and never draws until it arrives" | send configure on get_toplevel and on (un)set_fullscreen |
| COMP:1135-1140 | presentation `refresh` = NOMINAL interval: measured average made a VRR panel look like a mode change every frame ("gamescope re-derives its pacing ... 826 times in a minute on a Galaxy Z Fold") | report 1e12/mHz from the app's rate |
| COMP:1108-1110 | wp_presentation exists because "Without it the driver waits for a frame callback (one per refresh) for every frame, which paced games to the screen rate even in mailbox mode" | keep v2 feedback incl. `discarded` for replaced/undrawn content |
| COMP:3121-3126 | undrawn surfaces' feedback is discarded, not left pending: "a FIFO present waits on it, and a client blocked there never commits again" (wined3d's hidden device window) | discard feedback of every surface not in the scene, every scene |
| COMP:2710-2716 | no window: answer all frame callbacks + discard feedback on a 16 ms timer; else a FIFO client blocks, winhandler.exe wedges and the app closes the session (OpenGL/Zink clients died on background/resume) | keep pace_without_output |
| COMP:1180-1184 | frame callbacks fire at SUBMIT, not at GPU retire, "so a FIFO client records its next frame while this one is on the GPU" | same timing |
| COMP:505-511 | no FPS limit = release at once (mailbox contract). Pacing every program to refresh "capped every API at exactly the panel rate ... releases held 27-49 ms (Pocket FIT, 2026-09-30)". Only gamescope keeps refresh pacing | per-client refresh pacing only for clients named `gamescope*` |
| COMP:493-502 | limiter slot math: no catch-up burst, never more than (pending+1) intervals ahead; "a swapchain rebuild destroys buffers with queued releases" | same bounds |
| COMP:698-701, 911-917 | Mesa destroys swapchain wl_buffers on rebuild while the last one is on screen: keep the import until a newer commit "so the picture never blinks to black" | refcount import independent of the wl_buffer resource |
| COMP:896-902 | release order: zero-copy layer owns the buffer until SurfaceFlinger releases it; a copy frame still reading it -> release when that frame retires | three-way release decision |
| COMP:2412-2419 | dmabuf v4 feedback is required for Mesa EGL's GPU (kopper/Zink) path; with v3 EGL falls to wl_shm software, which has no rasteriser in this layer -> black window (Wizardry) | v4 + feedback with format table |
| COMP:2445-2448, 2489-2495 | GPU is KGSL, no own render node: name the platform's DRM render node if any, else 0 (Zink ignores it); OpenGL needs Wayland layer versionCode >= 9 without one | same node search order renderD128, renderD129, card0 |
| COMP:2345-2352, 2372-2373 | LINEAR first in every row; INVALID offered too (Mesa drops it); 10-bit rows only while the HDR gate is open and after the 8-bit rows "so every client that takes the first format it sees gets exactly the table it always had" | same row/modifier order |
| COMP:2556-2558 | v4 bind sends no format/modifier events ("sending both would only confuse it") | same |
| COMP:1397-1403 | desktop viewport goes stale when winewayland resizes the desktop buffer for a game mode change without touching the viewport (640x480 game in a 1280x720 scene): drop the viewport on a size change without viewport requests, or when the source no longer fits | desktop_drop_stale_viewport |
| COMP:2646-2649 | with a desktop, clip draws to the scene ("a game's console window that is wider than its 640x480 desktop ... shows in the letterbox bars") | clip, and drop fully-outside draws |
| COMP:187-189, 2622-2631 | Wine windows never declare opaque regions and their unused alpha must not make them translucent; only clients that do (gamescope's notification/overlay planes) blend | blend only if client ever set an opaque region and it doesn't cover the surface |
| COMP:1561-1564 | a second explorer.exe desktop (Vortex) can take over and close; fall back to the still-open desktop instead of "no desktop" | keep the newest-other-desktop fallback |
| COMP:968-972, 1062-1065 | HUD counts the window a sync subsurface belongs to, once per commit (gamescope's planes; "a Linux session's HUD read 0 fps"); every buffer reaching take_dmabuf counts, import or not (zero-copy frames once showed 0.0 fps) | hud_window + count before import check |
| COMP:549-555 | cursor is NOT composited: "under zero-copy the game's buffer goes straight to an Android layer ... a composited cursor would vanish exactly when the fast path is on"; NULL set_cursor = authoritative hide | cursor snapshot API for the app |
| COMP:565-567 | winewayland commits the new cursor surface's image BEFORE set_cursor: keep the last small shm image of a role-less surface | g_pre_px |
| COMP:598-600 | shm stride may be < width*4 per libwayland's promise; refuse it or read past the pool | stride check |
| COMP:3234-3237, 3379-3384 | desktop mode: hover enter/leave on the program's own wl_pointer for its cursor; explorer's (often empty) set_cursor while hovering is deferred, it "hid the pointer" | hover + deferred desktop cursor |
| COMP:3335-3337, 4226-4230 | gamescope binds a second pointer/keyboard/touch on its own thread: deliver to every object of the client (DroidDeck scrolled Big Picture only that way) | walk all objects |
| COMP:3423-3426 | send wl_keyboard.modifiers (nested wlroots compositors need it for Shift) | modifier tracking by evdev |
| COMP:4279-4283 | keys never to explorer's desktop surface (queued to explorer's thread) | key target order |
| COMP:3477-3487, 372-379, 4035-4048 | new windows get keyboard focus like a WM (DiRT Showdown paused black/muted until a tap); keyboard enter alone doesn't make it Wine-foreground in virtual-desktop mode (device-seen 2026-09-28/29) -> winhandler bring-to-front (default) or one synthetic click after 3 s | focus_new_window rules (200x150 min, not explorer, not under a constraint, not while typing 2 s) + activation modes |
| COMP:3552-3553 | no "text input enabled" guard: winewayland enables text input on every focused window | don't use text-input state for focus decisions |
| COMP:4068-4069 | synthetic click presets the raw position so no relative jump reaches a mouse-look camera | same |
| COMP:3058-3063 | layer path: layers first, base black present after; present-first "costs a whole refresh (measured on the Pocket FIT: 72 fps that way, 111 fps this way, with Retro CRT at 1920x1080)" | ordering |
| COMP:3019-3023 | decide "overlay layer affordable" before committing the game to a layer, else the layer flips on/off every frame | decide first |
| COMP:2775-2795 | HDR frames are only right on the game's own layer; everything the compositor draws is 8-bit sRGB -> washed out; hence routes 0-3 | the HDR routing |
| COMP:1046-1047 | DXVK switches to HDR by REBUILDING the swapchain on the same surface: log every format change | per-format logging (HDR sessions) |
| COMP:2445-2456 / 4476-4487 | OpenGL EGL that asked feedback but only draws shm = software fallback = black: warn after 150 shm frames | keep the one-shot warning |
| COMP:4561 | test FIFO opened O_RDWR "so a closing test shell never leaves us at EOF" | same |
| JNI:225-228 | compositor thread named `wl-compositor`, nice -8 (PerfPriority matches the name) | same thread name |
| JNI:173-174, 687-688 | text as UTF-8 byte[] (modified UTF-8 mangles emoji) | byte[] JNI types |
| JNI:72-83 | four upcalls optional (older Java) - clear the NoSuchMethodError | tolerate missing methods |
| JNI:620, 627 | NaN floats from Java mapped to -1 | same |
| driver_probe.c:8-9 | never dlclose a Vulkan driver ("its threads and thread-local state outlive the handle") | keep handles forever |
| driver_probe.c:116 | probe JSON ASCII only (Java gets modified UTF-8) | same |
| driver_probe.c:750-751 | if the GPU never finished the probe's work, do not wait idle / destroy ("could park this thread for good") | leak device, report `device_leaked` |
| vk_loader.c:21-25 | adrenotools temp dir = `<driverPath>temp` (driverPath ends in `/`) | same path convention |

### R7.3 Quirks of the protocol modules
Colour:
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:6-12` — "the client here is a GAME" — never post a protocol error a conforming client can hit; drop bad metadata, newest cm-surface wins, inert requests ignored.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:756-764` — gamescope asks preferred + get_information before any roundtrip; Fold 8 r5 "Broken pipe", signal 6 — output/preferred descriptions must be `ready` at once and answer get_information.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:865-867` — "Mesa blocks its swapchain on this event" — send `ready` inside `create`.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:744-746` — info `done` is a destructor — destroy the info resource after sending it.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1177-1179` — "Mesa reads them in the registry roundtrip" — all supported_* + done at bind, only the bt2020 + st2084_pq pair (Mesa exposes HDR10_ST2084 from it).
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1174` — version clamp to 1 at bind.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1186` — "Mesa binds again for every surface-format query" — one log line per client.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1127` — "a game would be disconnected for it" — no surface_exists error.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:126-127` — gate decided once at compositor start; display changes only logged.
- `app/src/main/cpp/waylandcomp/src/compositor.c:4625-4628` — init after ahb_swapchain_init, before any dmabuf bind (10-bit formats AB30/XB30 added only with the gate open, `app/src/main/cpp/waylandcomp/src/compositor.c:2368`).
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:217` — "the Fold kept 3.00 of headroom at 255 auto" — max brightness counts as a cause only when manual (≥ 250, mode 0).
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:159-163` — headroom can drop to 1.00 while recording / hot — track live time, share with headroom, 5 s no-headroom streak.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:677` — "a paused game commits nothing" — redraw on HDR output switch flip.
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:779` — reference white in info is fixed 203 regardless of the SDR-white setting.
Clipboard:
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:13-15` — winewayland uses zwlr data-control and tags its own offers `application/x.winewayland.tag` to ignore them when they come back — pass MIME lists through untouched, in order (only the log hides `application/x.winewayland*`, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:451`).
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:345-346` — ext data-control is for yserver's Wayland host — keep both ext and zwlr, sharing one selection.
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:22-25` — reading Android's clipboard shows the "pasted from your clipboard" notice — announce pending, read only on a real paste, park fds ≤ 3 s.
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:279` — only our pipe end non-blocking; the client writes blocking.
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:312` — "libwayland dups the fd" — close ours after forwarding.
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:580` — answer to a paste keeps the same selection (offers stay valid; no gen bump).
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:589-596` — echo guard: Android text equal to the last guest copy or the current host text is not a change (prevents a loop guest → Android → guest).
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:64-66` — text MIME order (offer + read preference); UTF-8 bytes for every text MIME.
- `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:687-688`, `app/src/main/cpp/waylandcomp/src/waylandcomp_jni.c:173-174` — text crosses JNI as UTF-8 byte arrays ("JNI's modified UTF-8 would mangle emoji").
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:488` — "No primary selection on Android" — cancel sources given as primary.
Text input:
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:5-11` — winewayland routes IME per process to the `enter`ed surface's window — text input follows `banner_ime_target()` (last clicked, else topmost non-explorer window), not keyboard focus.
- `app/src/main/cpp/waylandcomp/src/compositor.c:3552-3553` — "winewayland enables zwp_text_input on every focused window (cursor rect 0,0 0x0)" — "a text input is enabled" never means the user is typing.
- `app/src/main/cpp/waylandcomp/src/compositor.c:4010-4011` — a click lands text input on the window under the pointer.
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:20-21` — winewayland's delete_surrounding_text handler is empty — deletions become Backspace/Delete key presses, ≤ 64 each (`app/src/main/cpp/waylandcomp/src/wl_text_input.c:261-262`).
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:13-14` — `done(serial)` only after events we sent, never per commit; serial = commit count.
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:171` — enable counts only while entered.
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:243`, `app/src/main/cpp/waylandcomp/src/wl_text_input.c:264-268` — clear a shown preedit with `preedit_string("",0,0)` before commit / key-press deletes.
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:225-235` — IME cursor indexes are characters (-1 = end) → UTF-8 byte offsets.
Toplevel icon:
- `app/src/main/cpp/waylandcomp/src/wl_toplevel_icon.c:2-4` — winewayland complains if the global is missing — keep the stub; `done` at bind, no `icon_size`.
banner_desktop:
- `app/src/main/cpp/waylandcomp/src/compositor.c:1562-1564` — Vortex opens a second explorer.exe desktop — fall back to the newest remaining ROLE_DESKTOP surface when the current desktop goes.
- `app/src/main/cpp/waylandcomp/src/compositor.c:2193` — set_desktop on a surface that already has another role is ignored silently.
- `app/src/main/cpp/waylandcomp/src/compositor.c:974-977`, `app/src/main/cpp/waylandcomp/src/compositor.c:2236` — set_api is mirrored to the synchronized-subsurface parent window (gamescope plane logic credited to WinNative maxjivi05 f467345c, GPL-3.0, `app/src/main/cpp/waylandcomp/src/compositor.c:968-972`).

### R7.4 UNCLEAR (protocol modules)
- (Resolved from the Java map: `onTextInput` handling is in J1/J8 (WaylandTextInput); Java marks the clips it writes for the guest with the label "Wayland guest" as its echo guard, J1 `WCS:27, 69, 103-113`. The native pending path itself has no echo guard, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:609-617`.)
- `g_kb_client` is a raw `wl_client*` never cleared on disconnect (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:74`, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:385-392`); whether a reused address could misroute a selection is untested.
### P11. Quirks and workarounds

Format: `file:line — "short quote" — what must survive in Rust`.

#### vk_present.c
- `VP:1-2`, `vk_loader.h:4-7` — "Uses Turnip via vk_loader (g_vk.*), not the process-default system Adreno driver" — load the driver through adrenotools from the given folder; never link the process libvulkan for the compositor device unless no driver path was given.
- `VP:235-237` — "Turnip's Wayland WSI sends XB24 for R8G8B8A8 swapchains, so reading everything as BGRA swaps red and blue" — keep the exact `drm_to_vk` table (P5.0), default BGRA8.
- `VP:265-268` — "a frame that acquired an image and then bailed out leaves its acquire semaphore signalled ... (Adreno answers OUT_OF_DATE, which rebuilds again - a loop). Fresh objects cannot carry that." — on every swapchain teardown, after `DeviceWaitIdle`, destroy and recreate ALL acquire/render-done semaphores.
- `VP:195-199` — "The UI thread therefore never touches the swapchain ... g_req_lock is only ever held for these few assignments, never across a Vulkan call" — window handoff is a mailbox; WSI calls (acquire/present can block a refresh or more) only on the compositor thread.
- `VP:302-304`, `VP:319-322` — superseded / repeated window: "the first window was never used, so its reference is dropped here"; "ANativeWindow_fromSurface adds a reference each time" — exact reference counting on ANativeWindow.
- `VP:324` — "the layer (if any) belongs to the old window" — retire layers BEFORE destroying the swapchain and releasing the old window.
- `VP:370-374`, `VP:403` — "Mirror of ViewTransformation.update ... keep the arithmetic identical ... any difference here puts the pointer beside what it is pointing at"; "Same integer truncation as ViewTransformation's viewOffsetX/Y" — float math, `(int)` truncation of the offsets, INTEGER = floor clamped to >= 1, TOP/BOTTOM halves with `half = H/2`.
- `VP:466-467` — "1.3 like the X11 renderer's instance: the frame-generation probe ... queries VkPhysicalDeviceVulkan12Features, and a 1.1 instance may be answered as 1.1" — apiVersion 1.3.
- `VP:446-448`, `VP:537-542` — HDR-only extensions "so every other session creates exactly the instance it always did" — request VK_EXT_swapchain_colorspace / VK_EXT_hdr_metadata only in HDR sessions.
- `VP:505-508` — "A missing one no longer fails the device (it used to be passed to vkCreateDevice anyway, which refused it: the whole compositor died on Qualcomm's driver)" — enable only listed extensions; fall back to AHB import; shm still works with neither.
- `VP:547-550`, `VP:1504-1506`, `VP:1515` — "a zero-timeout fence query - which a Turnip on KGSL turns into an UNBOUNDED wait (the zero-timeout "poll" bug, Banners-Turnip 2026-09-29; most community drivers have it)"; "a bare fence gets a bounded vkWaitForFences of at least 2 ms, which the KGSL backend rounds to a real (non-zero) wait" — NEVER call vkWaitForFences/vkGetFenceStatus with timeout 0; prefer exported sync_file + poll.
- `VP:553-556`, `VP:578-585` — HIGH global priority "lets it run ahead of" the game's queued work; "The driver may refuse it (NOT_PERMITTED); the device is then created without" — retry without the priority struct (extension name kept in the list, as now).
- `VP:568-571`, `VP:586-592` — "A driver that rejects the chain costs nothing: retried once without it" — LSFG feature chain retry.
- `VP:61-73` — async copy ring: waiting after each present "parked the whole Wayland dispatch loop ... for 30-90 ms per frame on a busy GPU (Hot_Ice's logs, 2026-10-02: "fence wait 34-45 ms avg / 86 ms max")"; "FRAME_SLOTS = 2 ... more would only add latency"; "Frames of the compositor PASS ... are always waited for: their chains run on single-buffered intermediate images and rewrite descriptor sets per frame" — keep 2 slots, async only for the direct copy path, synchronous for pass frames, kill switch.
- `VP:662-663` — "The alpha pass must not recycle a source/target slot a frame still on the GPU refers to" — tell the blend pass how many frames can be in flight.
- `VP:1537-1538` — "Frames finish in submission order (one queue), so retirement walks them that way and stops at the first unfinished one" — retire oldest-first, stop at first not done.
- `VP:1551`, `VP:1553` — "Bounded: a frame the GPU never finishes must not park the compositor here for good" — retire-all waits 1 s per frame then gives up (retires anyway). Note `frame_take` (`VP:1579`) loops unbounded in 1 s steps.
- `VP:1600` — "out of memory: the image is not held (only its destroy could then race)".
- `VP:1620-1621`, `VP:1627` — "Copy transference: the sync_file carries the signal and the VkFence is reset by the export"; "-1 = already signalled" — treat fd -1 from vkGetFenceFdKHR SUCCESS as done.
- `VP:123-125`, `VP:1785-1788` — "The layer path presents nothing on the base surface while the game keeps its layer, so the swapchain's OUT_OF_DATE ... would never be seen there" — poll surface caps (extent + transform) at most every 100 ms in layer mode.
- `VP:129-131`, `VP:978-1005` — "vkCmdClearColorImage clears whole images only, so the bars around the picture are blitted from this small black image" — bars from a 16x16 black image; full clear fallback.
- `VP:691-696`, `VP:216-217` — "A failed swapchain creation is retried no sooner than this (the window may be mid-teardown), and the failure is logged once per streak" — 0.5 s retry gate.
- `VP:796-799`, `VP:2228-2230` — "currentTransform is the rotation the presentation engine ... applies to everything we put on this display" / "never a device allowlist" — rotation comes from surface caps only.
- `VP:804-806` — "With VK_EXT_swapchain_colorspace the Android WSI lists each format once per colour space (the Fold: 11 per format), so a fixed-size array silently drops the 10-bit and FP16 rows" — read the full format list.
- `VP:814-815` — SDR choice is `fmts[0]` (no explicit preference) — keep as is for a drop-in (a different pick changes the swapchain format; which pair is first per device: UNCLEAR).
- `VP:865-869`, `VP:2184-2186` — "Setting preTransform = currentTransform tells the presentation engine our content is ALREADY pre-rotated ... (game shows sideways). IDENTITY = don't rotate what I present"; "a rotated panel reports SUBOPTIMAL on every frame. Rebuilding would change nothing (and a rebuild per frame would be far worse)" — IDENTITY pre-transform when supported; never rebuild on SUBOPTIMAL.
- `VP:859-860` — "+ one image per generated frame while frame generation is armed: every present of a scene frame can then be queued at once and FIFO spaces them onto consecutive vblanks" — swapchain image count and rebuild when the multiplier changes.
- `VP:883-885` — "The surface listed the HDR10 pair but refused the swapchain: say so, never ask again this surface, and build the ordinary one now (frames tone-mapped) - never a black screen".
- `VP:1109-1110` — "the game's UBWC layout was refused; BANNER_WAYLAND_UBWC=0 forces linear buffers".
- `VP:1158-1161` — gralloc import: "only formats it maps to a VkFormat are taken (no external formats)" — reject `VK_FORMAT_UNDEFINED`.
- `VP:1053-1056`, `VPH:49-53` — only LINEAR and QCOM_COMPRESSED, single plane, BLIT_SRC, importable are advertised ("the ones this file can describe a plane layout for").
- `VP:1078` — implicit modifier (`DRM_FORMAT_MOD_INVALID`) is never imported.
- `VP:1232`, `VP:1233-1244` — "Linear wl_shm images can use the blend pass only if the driver samples them with a linear filter".
- `VP:1286-1287` vs `COMP:943-948` — "Renders are synchronous" is stale; the rule that must survive: never host-write an shm image a ring frame still reads; `vkp_image_destroy` defers (`VP:1312-1313`).
- `VP:1478` — "A blit converts UNORM to UNORM by value: 8-bit sRGB and 10-bit PQ both land unchanged" — HDR mixing relies on blits, not shaders.
- `VP:1972-1976`, `VP:1990-1995` — client dma-buf/AHB images acquired from `VK_QUEUE_FAMILY_FOREIGN_EXT` with `oldLayout UNDEFINED` every frame and never released back on the copy path (this is the shipped behaviour; the code relies on the contents surviving the UNDEFINED acquire). Only layer pool buffers are released back to FOREIGN (`VP:2316-2322`, `VP:2513-2519`). `VK_EXT_queue_family_foreign` is enabled only in the gralloc branch (`VP:528`) although FOREIGN is used on the dma-buf path too — preserve, or change knowingly (whether drivers require the extension here: UNCLEAR).
- `VP:2011-2016` — "An opaque draw that covers the whole scene overwrites every pixel of its rectangle, so then only what lies outside it needs black ... the HDR composition - clears the whole target as before" — clear optimisation; skip for HDR pass.
- `VP:2082-2083` — "Set only where the chain really runs: a plain frame ... must not flip the chain's format back every frame" — call `vkp_effects_set_formats` only when effects run.
- `VP:1709-1710` — src barrier from ALL_COMMANDS/MEMORY_WRITE: "Whatever wrote src last (blits, the effects chain, a compute dispatch, in this or an earlier submission on this queue) must be visible".
- `VP:1744-1748`, `VP:1764` — "rebuilt once when the surface changed under us ... once, so a frame is not lost to a recreate that would have succeeded. Later slots have presents in flight on this swapchain, so they never rebuild".
- `VP:1752-1753` — acquire "A bounded wait: a surface that went away without telling us must not park the compositor thread forever (clients are paced from this thread)" — 1 s timeout.
- `VP:2115-2118` — "generated frames first, the real frame last. The frame fence rides on the last submit ... With FIFO the presentation engine shows them on consecutive vblanks: that IS the pacing, no sleeps."
- `VP:2147-2148` — "The acquired image is never presented; the swapchain would be stuck with it" — destroy the swapchain after a failed submit.
- `VP:2161-2163` — "Ended early: an empty submit carrying the fence is ordered after everything queued above".
- `VP:1653-1655` — device lost: "Say so once and stop touching the swapchain; clients keep being paced by the compositor".
- `VP:1774-1776` — plain frame: "neither the effects chain nor frame generation runs, and so neither paces this loop with extra presents".
- `VP:2195-2198`, `VPH:114-118` — base black kept: a layer frame presents nothing on the base surface when it already shows black; any other present, teardown or device loss clears the flag.
- `VP:2200-2201`, `VP:2210-2212` — first-frame only on a real client frame; re-armable for the Steam client restart.
- `VP:2350-2355`, `COMP:3054-3060` — "folding it into the submit that owns the acquired image ... puts the whole 13-pass chain behind the acquire semaphore, i.e. behind a vblank - 72 fps instead of 111 fps on the Pocket FIT with Retro CRT at 1920x1080. The base surface's black frame is presented by the caller AFTER the layer transaction" — layer pass in its own submit with no acquired image; base black after.
- `VP:2362-2363` — "Frame generation is NOT run here: its extra frames need a present each, on consecutive vblanks, which one buffer per layer transaction cannot pace".
- `VP:2391` — layer pass builds the base swapchain if missing: "the mapping is in output pixels".
- `VP:2503-2505` — "a stale-sized buffer is resampled rather than shown wrong" — LINEAR when sizes differ, NEAREST when equal.
- `VP:292` — every teardown also destroys the VkSurfaceKHR (rebuild recreates it).

#### sc_layer.c / sc_layer.h
- `SC:1-4` — "dlsym'd from libandroid.so (API 29+) ... so the library still loads on older devices" — no hard link to ASurfaceControl symbols.
- `SC:35-37` — native_handle layout "is a stable ABI: fds first, then ints".
- `SC:77-79` — getNativeHandle "Not in the public NDK headers ... but exported by libnativewindow.so on every device; Mesa's Android WSI calls it".
- `SC:80-81` — "some phones only boost HDR when a layer asks" — explicit desired headroom (API 35).
- `SC:136-142`, `SCH:129-138` — frame-rate vote only on the GAME layer, overlay voted 0, "no transaction is ever created off-thread"; re-applied after every SurfaceControl re-creation.
- `SC:154-157` — "Five for the game layer ... With three, a late callback left none free" — pool size 5 (overlay 3).
- `SC:210-212`, `SC:303-317`, `SC:1083-1084` — blank 16x16 buffer on hide/retire "so SurfaceFlinger replaces (and releases, with a fence) the game's buffer instead of holding it while the layer is invisible" / "the game needs it back to keep presenting".
- `SC:266-268` — "during a composition-recovery swap the outgoing buffer belongs to the old SurfaceControl, and both its release fence and its release must be taken from that one".
- `SC:368-370` — QTI handle sniff "the same one Mesa's u_gralloc fallback uses": magic 'gmsm', `0x08000000` = UBWC.
- `SC:381-388` — "AHARDWAREBUFFER_USAGE_VENDOR_0 (bit 28): QTI gralloc's GRALLOC_USAGE_PRIVATE_ALLOC_UBWC. Without it QTI gralloc allocates LINEAR even for a GPU render target ... Whether gralloc really compressed the buffer is read back from its handle, never assumed" — tier ladder UBWC -> PLAIN -> LINEAR(CPU bit), per layer, only downwards.
- `SC:426-428` — Qualcomm's own driver "reads the buffer's layout from gralloc itself, so any tier imports as is".
- `SC:441-443` — unreadable handle: "the only layout we can assume is linear, and only if the buffer was asked for with a CPU bit".
- `SC:454-455` — "The test create ... a layout the compositor's Turnip refuses falls back a tier instead of drawing garbage".
- `SC:491-496`, `SC:520-533` — release fence handed to the copy as a GPU wait; CPU wait (100 ms) only without VK_KHR_external_semaphore_fd; still busy -> keep the fence, drop the frame.
- `SC:513-515` — "Size or format change: this slot is free, so it can be replaced at once (the display keeps its own reference to the old buffer ...)".
- `SC:602` — setGeometry transform 0: "the DPU scales, never rotates".
- `SC:619-620` — "ALWAYS, like the app's own surface vote: the seamless-only default is ignored by a panel sitting at its peak rate".
- `SC:633-635`, `SC:683` — dataspace/metadata "in the same transaction as the buffer"; "A layer that has never been tagged is never touched: sessions without an HDR description make no colour call at all".
- `SC:636-637` — "some phones only switch to HDR for an HDR layer above a minimum area" (coverage logged).
- `SC:697` — "NULL clears what a previous description set: metadata never outlives the frame it belongs to".
- `SC:727-728`, `SCH:18-20` — two layers max: "HWC composes only a few layers before SurfaceFlinger falls back to GPU client composition".
- `SCH:22-53`, `SC:739-760`, `SC:1003-1022` — MEASURED (Pocket FIT, Adreno 750, portrait panel, every layer ROT_90 + scaled, 2026-09-14): a second layer flips the frame to `DEVICE/CLIENT` and it stays so; retiring the overlay + fresh game SurfaceControl does NOT restore it ("do not claim it restores DEVICE composition, and do not log as if it did"); only HOME + resume (new window + SurfaceView) clears it. Must survive: (1) overlay layer only when NOT (rotated AND scaled), decided BEFORE committing the game to a layer (`COMP:3019-3025`); (2) overlay always retired, never merely hidden (`SC:1112-1118`); (3) the free recovery swap of the game SurfaceControl in the same transaction (atomic, no black frame) is kept.
- `SC:1017-1022` — composition type "lives in the Composer HAL; ASurfaceTransactionStats exposes latch time and fences and nothing else ... needs android.permission.DUMP" — prediction rule, not measurement.
- `SC:795` — pool frames: "The blit was waited for on the CPU, so no acquire fence is needed (-1)".
- `SC:804-805`, `SC:881-883` — callback allocation failure: release the old SurfaceControl directly; for zero-copy `txDelete` without apply ("the fence went with the transaction") and reset colour tags ("re-send it next time").
- `SC:855-857` — "The same frame again (the scene was redrawn for another reason): the display already has it; only the placement may have changed" — no setBuffer for an unchanged token.
- `SC:877-878` — "Same buffer, new SurfaceControl: it is NOT free, so no release is reported for it".
- `SC:948-955` — HDR picture: 10-bit buffers; "if gralloc or the import refuses those, 8-bit ones carry the same tagged picture"; tone-mapped = untagged 8-bit. Fallback is sticky for the process (`SC:972`).
- `SC:1099-1102` — hide "Top down, so nothing of the scene is ever uncovered for a frame"; "the game layer keeps its SurfaceControl, since it goes up and down with every effects/frame-generation toggle".
- `SCH:61-63` — "The compositor never alpha-blends (it composes with blits, which overwrite), so every layer is marked OPAQUE" — game layer OPAQUE; overlay TRANSLUCENT only when the draw blends (`SC:797-798`, `SCH:153`).
- `SC:342-366` — pool drain on window loss blocks the compositor thread up to ~300 ms plus up to 100 ms per release fence.

#### ahb_swapchain.c / ahb_swapchain.h
- `ASH:20-30` — "Kernels without those ioctls (ENOTTY; seen on Adreno 7c+ Gen 3 / A6xx "Hot_Ice") leave the EXPORT with no fence (-1): SurfaceFlinger can scan out a buffer the game is still writing - judder at any load" — acquire priority: v3 client fence > dma-buf export > CPU poll of the dma-buf (100 ms).
- `AS:139-142` — "Puts the display's release fence into the dma-buf so the game's driver waits on it before rendering into the buffer again (Mesa exports every fence of the dma-buf as the acquire semaphore) ... If the kernel refuses the import, the release itself waits for the fence instead" — import release fence, else event-loop wait, then `wl_buffer.release` on the limiter cadence.
- `AS:236` — "readable = the writers are done" — `poll(POLLIN)` on the dma-buf fd as the no-fence fallback.
- `AS:272-274` — "a render fence attached for that commit is stale now; the next commit brings its own" — drop pending client fence when the commit never went on the layer.
- `AS:333-334` — "The handle was written into the socket before the request was sent; a short wait is just insurance against a slow sender" — 1 s poll.
- `AS:350` — AHB size must equal the wl_buffer size and the request's size, else ignored.
- `AS:427`, `AS:432-434` — clamp bind version to 3; "The mode travels with the bind, so the client's registry roundtrip already has it when it decides about its first swapchain".
- `AS:435` — "One line per program, not per surface-format query (each binds its own)".
- `AS:464-466` — re-announce chain and presenting lines after a mode flip.
- `app/src/main/cpp/waylandcomp/WAYLAND_RUNTIME.md:252-254` — deferred release "is no longer gated on g_zero_copy, or the display would be handed a buffer it is still scanning out" — `ahb_swapchain_defer_release` works regardless of the current mode.
- `AS:32-33`, `AS:107-109` — record lives "while the wl_buffer exists or the buffer is still on the layer / held by SurfaceFlinger, whichever is longer" (+ while a fence event source is armed).
- `AS:483-486` — no usable display layer -> global not created at all (clients fall back to standard buffers).
- `AS:195` — OOM while queueing a release: fd closed, event dropped, record stays `on_layer` (buffer never released) — behaviour as is.

### E6. Quirks and workarounds (`file:line — quote — what must survive in Rust`)

Effects chain
1. `src/effects_chain.c:11-13` — "pre-compiled … committed next to the GLSL: the NDK build compiles no shaders … Same bytes as the X11 chain runs." — embed the identical SPIR-V arrays (parity with X11 presets).
2. `src/effects_chain.h:18-22` — "Pass order (LOCKED to the X11 Vulkan renderer)" — keep FXAA→Toon→Colour→CAS→HDR→NTSC→CRT→Deband after scaling.
3. `src/effects_chain.c:45` — "a FILL-mapped scene can exceed the panel; cap the chain resolution" — 4096 cap; final blit resizes the rest.
4. `src/effects_chain.c:96` — "Same mapping as VulkanRendererContext::setColorGrade (GL ColorEffect clamps)" — contrast clamped to ≥ 0 (negative slider = no effect), neutral check by exact raw-slider compare.
5. `src/effects_chain.c:171` — "Byte-identical to VulkanRendererContext.h: vec4 ndc first" — push layouts/offsets of E1.8 exactly; one 88-byte VERTEX|FRAGMENT range for every pipeline.
6. `src/effects_chain.c:181` / `WL/VulkanRendererContext.cpp:83-86` — RCAS "con.x as a direct multiplier on the RCAS lobe" — pack the linear 0..1 slider, not exp2.
7. `src/effects_chain.c:608-612` — "Spatial upscalers only have work when the scene is shown larger … Sharpen (RCAS) runs at any size." — downscaled/equal size + spatial mode → no upscaler pass.
8. `src/effects_chain.c:653-654` — Sharpen "RCAS fetches the scene 1:1 (outputSize = scene size) while the quad covers the chain target = nearest scale + sharpen".
9. `src/effects_chain.c:660-662` — FSR Fit = FSR ("Fill vs fit is the Fullscreen Mode's business here").
10. `src/effects_chain.c:731` — NTSC counter `& 3` "keeps the shimmer exact".
11. `src/effects_chain.c:512-516` + `:215-218` — half set by default; NIS half = luma prepass + nis3 with the coefficient UBO at set 1; UBO failure → fp32 nis.frag; CAS old/half are different shaders.
12. `src/effects_chain.c:583-585` — nis3 pipeline uses `g_pl_nis` but set 0 and push constants are bound/pushed with `g_pl` — relies on layout compatibility (identical set 0 + push range). Rust can use one layout for both.
13. `src/effects_chain.c:274-276` — "Frames are fenced, so a resize never races the GPU." — targets/objects are destroyed without waits; this is safe only because compositor-pass frames are always waited (`src/vk_present.c:71-73, 2170-2173`). Keep that or add waits.
14. `src/effects_chain.c:441-442` — format switch rebuilds everything; `if (g_ready)` also matches `-1`, so a chain that failed to build is retried after a format switch.
15. `src/effects_chain.c:40-44` — HDR picture chain in A2B10G10R10 "so a PQ picture keeps 10 bits through every pass"; FP16 for FG. Effects then operate on PQ code values (no decode in any pass).
16. `WL/deband.frag:51` — dither `strength/255` even in 10-bit/FP16 chains (shared shader).
17. `WL/color.frag:46-49` — `pow(color, 1/gamma)` after a contrast stretch that may go below 0 (undefined pow) — shared bytes, keep.
18. No chain forget hook: `scene_ensure` keyed on handle+size (`src/effects_chain.c:317-318`) while `destroy_scene_image`/`ensure_img` notify only hdrc/blend (`src/vk_present.c:1373-1379,1410-1414`). Add an explicit forget in Rust.
19. `vkp_effects_destroy` / `hdrc_destroy` are never called from vk_present (teardown leak); decide teardown explicitly.

HDR compose
20. `src/hdr_compose.c:12-14` — "this translation unit gets its own copy under another name, so the link sees no duplicate symbol" — C-only artifact of shared headers.
21. `src/hdr_compose.h:40-42` — forget before destroy "so a later image that happens to reuse the handle value is never drawn through a view of the destroyed one".
22. `src/hdr_compose.c:188-191` — all three output formats built at once; failure of any (e.g. FP16 render target) disables HDR composition for the session ("shown the old way (washed out)").
23. `src/hdr_compose.c:21` — push block 128 B = the Vulkan minimum `maxPushConstantsSize`; bounds `HDRC_MAX_RECTS` to 6.
24. `src/hdr_encode.frag:25-27` — texelFetch 1:1 (target exactly scene-sized); "Float-only mask arithmetic (no bitwise ops)".
25. `src/hdr_encode.frag:47` — matrices are column-major groups.
26. `src/vk_present.c:1478` — "A blit converts UNORM to UNORM by value: 8-bit sRGB and 10-bit PQ both land unchanged." — mixed image composition by blit must stay value-preserving.
27. HLG: `BANNER_ADATASPACE_BT2020_HLG` exists (`src/banner_color.h:40`, set `src/wl_color_mgmt.c:811-812`) and `is_hdr_surface` = any non-zero dataspace (`src/compositor.c:2815-2817`), but hdr_encode decodes every HDR pixel as PQ. **UNCLEAR** whether an HLG description can reach this path (banner_color.h:25-27 says the gate offers ST 2084 only).
28. `src/hdr_compose.c:239-245` — 3-entry round-robin dst cache without in-flight tracking (safe only with waited frames).

Alpha blend
29. `src/blend.frag:2` — "Wayland buffers carry premultiplied alpha; the pipeline blends ONE, ONE_MINUS_SRC_ALPHA."
30. `src/blend_pass.c:117` — "The target's alpha is left alone: the screen is opaque whatever is drawn onto it." — write mask RGB.
31. `src/blend_pass.c:207-208` — recycle "never one this command buffer already refers to, nor one a frame that may still be on the GPU used (g_keep)"; `g_keep = 2` in async copy mode (`src/vk_present.c:662-663`).
32. `src/blend_pass.c:247` — same image, other size/format, used this frame → refuse (caller blits opaque).
33. `src/blend_pass.c:66-74` — LOAD + TRANSFER_DST in/out so blits and blend passes interleave on one target.

Frame generation
34. `src/framegen_bridge.h:13-20` — generated frames first, real last, "one FIFO present each … No sleeps, no host-side pacer." — needs `minImageCount + 1 + (mult-1)` swapchain images (`src/vk_present.c:859-863`).
35. `src/framegen_bridge.c:221-223` — ring "Kept in GENERAL for their whole life … only access barriers".
36. `src/framegen_bridge.c:271-272` — "a failed build is sticky inside both engines" — deeper-format failure → refuse format + restart engine, fall back to 8-bit.
37. `src/framegen_bridge.c:55-56` — failed kind "not retried every frame - a new engine selection or a new cache clears it" — in code only a new cache (or another kind failing) clears it; re-selecting the failed kind stays failed. Decide and keep consistent.
38. `src/framegen_bridge.c:421-422` — "a barrier's first scope covers everything submitted earlier on the queue" — later per-present command buffers rely on the barrier recorded in the first one.
39. `src/framegen_bridge.c:443-449` — queue guard (qwertypower WinNative PR #797); uses the panel's top rate so it "trims less than it could - never more"; off when refresh unknown.
40. `src/framegen_bridge.c:161-162` — "the governor is off on both paths. Our own measured source rate serves both engines (Win-FG measures none)."
41. `src/framegen_engine.cpp:102-104` — no Vulkan 1.1 compat (Turnip only) → `allowVk11 = false`, no extensions on the device.
42. `src/framegen_engine.cpp:116` — feature chain = "Same chain VulkanRendererContext::createLogicalDevice hangs on its device"; `src/vk_present.c:568-571` — driver rejection → retry without it (LSFG then unsupported, Win-FG/WFG still possible).
43. `src/framegen_engine.cpp:239-241` — LSFG guest extent = the scene size ("X11 passes the X screen size here for the same reason").
44. `src/framegen_engine.cpp:224-228` — WFG paces itself; multiplier only caps `plan`; Wayland uses preset 1 → flow min side 252.
45. `src/vk_present.c:2362-2363` — FG never runs in layer mode ("one buffer per layer transaction cannot pace"); `:2350-2354` the layer effects chain gets its own submit (72 vs 111 fps measured on the Pocket FIT).
46. `WL/lsfg/lsfg_vkd.h:18-20` single global dispatch / `WL/wfg/vk_dispatch.h:33-34` hidden global `wfg_vkd`: libvulkan_renderer and libbannerwayland each compile their own copy (CXX `-fvisibility=hidden`, `WCMAKE:87-88`). A Rust host that links these engines must give them the compositor's table and keep them separate from the X11 renderer's.
47. Thread safety: `vkp_framegen_problem` / `vkp_framegen_stats` run on JNI threads and read non-atomic `g_dev_ready`, `g_engine_ok`, `g_engine_kind`, `g_planned`, rates, and call `fge_caps_ok` / `fge_unavailable` / `fge_telemetry` (touching the C++ engine objects) while the compositor thread may `fge_stop()` (`src/framegen_bridge.c:148-169`, `src/framegen_engine.cpp:206-212`). Data race in C; Rust should snapshot into atomics on the compositor thread.
48. Engines create no threads (grep); all work is recorded into the compositor's command buffer.

UNCLEAR items: E6-27 (HLG reachability). Everything else above was read from code.
### J8. Quirks (Java-side; what must survive)

- `XSDA:11414-11418` — "NOT imagefs/tmp — setupXEnvironment does FileUtils.clear(imagefs/tmp), which races the compositor's async socket creation and deletes wayland-0" — socket must be `<filesDir>/.wayland-rt/wayland-0`; `GPLC:591-593` must match. (Stale comment `XSDA:9622-9625` still says imagefs/tmp.)
- `compositor.c:4589-4599` + guest env — fixed name `wayland-0`, stale socket/lock unlinked first; guest and yserver only look for `wayland-0`.
- `XSDA:11420-11423` — keymap asset copied to `$XDG_RUNTIME_DIR/keymap.xkb` before start; compositor reads it from there.
- `JNI:248-256` — XDG_RUNTIME_DIR is `setenv` in the **app process** (affects env inherited by later child processes).
- `XSDA:11425-11430` — use the shortcut's graphicsDriverConfig for the compositor driver: "empty libraryName -> adrenotools load fails -> system libvulkan -> no dmabuf exts -> vkCreateDevice fails -> black screen".
- `XSDA:11437-11441, 11448-11495` — Qualcomm blob and unset driver fall back to bundled Turnip; explicit "System" honoured (Mali, or Qualcomm non-Linux session) → null/null to native.
- `XSDA:11150-11160` — first-frame listener runs on the compositor thread; Java marshals to UI and guards with `winStarted`; can be re-armed (`nativeResetFirstFrame`).
- `XSDA:13586-13595` — "the compositor present path (first-frame hook) may not fire for a shm-only desktop": preloader force-closed after 2 s anyway.
- `XSDA:11203-11211` — `onGameFrame` on the compositor thread: "every client is stalled while this runs, so it only counts the frame"; must stay cheap and per real game frame (pad pacing depends on it).
- `WC:162` — clipboard request with no listener answers an empty selection immediately (native must not block waiting).
- `WCS:18-22` — never read Android clip until a paste ("pasted from your clipboard" notice); "Wayland guest" label = echo guard.
- `WTI:28-33, 89-94` — winewayland enables text input for every focused window; keyboard only when a caret rect (w,h>0) is reported; SurfaceView not focusable otherwise (`WTI:83-86`: focus would steal joystick motion).
- `XSDA:16238-16243` — controller buttons must not go to wl_keyboard (dead A/B/X/Y otherwise).
- `XSDA:16258-16265` — soft keyboards send no Shift key: Java synthesizes evdev 42 around the key; never for hardware keyboards.
- `XSDA:11345-11351` — TOUCH_CANCEL before every new first-finger DOWN to drop stale sequences.
- `XSDA:2147, 11258-11262` — pointer lock < 120 ms = SetCursorPos warp, not a lock.
- `XSDA:2034-2036` — cursor ARGB from wl_shm is premultiplied but used as straight alpha; `XSDA:2026-2028` serial 0 = guest never set a cursor (not "hidden"); snapshot max 128×128 (`WC:545-546`).
- `XSDA:10609-10615` — zero-copy toggle applies live first, env write is only next launch's default; shortcut writes `=0` if container env has `=1` (`XSDA:10603-10607`).
- `XSDA:11604-11606` — every new surface re-asserts the frame-rate vote; under zero-copy the same rate also goes to the game layer (`nativeSetLayerFrameRate`, `XSDA:18625-18648`): "the X view is still constructed … but it is idle".
- `XSDA:11247-11257` — bring-to-front repeated after 1 s unless a newer request (seq guard).
- `XSDA:11220-11224` — `onGameProgram` ignored in yserver mode (the client is yserver).
- `GPLC:1017-1023` — prefix-update wineboot runs with WAYLAND_DISPLAY/XDG_RUNTIME_DIR removed ("libwayland falls back to wayland-0 under XDG_RUNTIME_DIR").
- `GPLC:594-601` — wcp `lib/` first in LD_LIBRARY_PATH (unversioned wayland/xkb sonames).
- `XSDA:19122-19181` — prefix registry `Graphics=wayland`, `Explorer\Desktop=shell` (+size), winex11.drv hidden as `.bak`; all self-healing on X11 launches.
- `XSDA:3196-3202` — Windows Steam client stays on X11 on Wayland containers.
- `YServerComponent.java:199-205` — "A stale socket file can be left from an earlier session, so wait until one accepts": the socket must accept connects, not just exist.
- `perf/PerfPriority.kt:42-44` — native thread name must contain "compositor".
- `XSDA:9813, 10759, 11007, …` — every native log/HDR call is wrapped in `try/catch (Throwable)` (tolerates missing symbols / UnsatisfiedLinkError).
- `core/WaylandDriverProbe.java:199, 226-229` — probe never runs beside a foreground session; a hung native probe thread is abandoned (daemon), so `nativeProbeDriver` must be self-bounded (~2 s per `WC:299`) and safe without a running compositor.
- `WC:499-501, XSDA:4785-4793` — FG and effect setters are pure value stores, safe before the compositor thread exists and from any thread; Java arms FG at launch before start.
- `XSDA:6437-6456` — session teardown = process exit; no native stop exists or is expected.
- `XSDA:10561-10576` — HDR gate stays open for the session even after the display loses HDR10 (offer cannot be withdrawn); Java adjusts the HUD from the display, not from the gate.
- `XSDA:10938-10955, 10827-10838` — HDR headroom request and ratio listener via reflection (APIs not in compile SDK 34).
- `WaylandDisplayActivity.kt` — unused legacy host; passes `filesDir` instead of `.wayland-rt`.

## 8. Build

How `libbannerwayland.so` is built and packaged (J7), how the shader headers are made (E2); the frame-generation stub condition is E4.10.

### J7. Build and packaging

**CMake target `bannerwayland`** (SHARED → `libbannerwayland.so`), `WCMAKE:7-110`:
- Sources: `src/compositor.c, vk_present.c, effects_chain.c, vk_loader.c, sc_layer.c, ahb_swapchain.c, driver_probe.c, waylandcomp_jni.c, banner_ext.c, wl_clipboard.c, wl_text_input.c, wl_toplevel_icon.c, wl_color_mgmt.c, hdr_compose.c, blend_pass.c, framegen_bridge.c, framegen_jni.c` + generated `color-management-v1, xdg-shell, linux-dmabuf-v1, viewporter, banner-desktop-v1, presentation-time, pointer-constraints-unstable-v1, relative-pointer-unstable-v1, wlr-data-control-unstable-v1, ext-data-control-v1, text-input-unstable-v3, xdg-toplevel-icon-v1, banner-ahb-v1` `-protocol.c` (`WCMAKE:7-38`). (`vk_import.c` exists in src/ but is not compiled; `generated/*-client-protocol.h` unused.)
- Include dirs (PRIVATE): `generated`, `prebuilt/include`, `src`, `../winlator` (X11 renderer's committed SPIR-V headers) (`WCMAKE:39-46`).
- Frame gen (app build only): if `TARGET dxbc` and `winlator/lsfg/lsfg_engine.cpp` and `winlator/winfg/winfg_engine.cpp` exist → add `src/framegen_engine.cpp`, 16 `winlator/lsfg/*.cpp`, `winlator/winfg/{framegen,winfg_vkd,winfg_engine}.cpp`, `winlator/wfg/wfg_engine.cpp`; includes `..` and `../winlator`; C++ flags `-std=c++17 -fvisibility=hidden`; defines `WINFG_UPSTREAM`, `WINFG_CHAIN_HASH`, `WFG_UPSTREAM` (inherited from root scope, root `app/src/main/cpp/CMakeLists.txt:192, 211, 225-226`); links `dxbc wfg atomic` (`WCMAKE:55-94`). Else (standalone) `src/framegen_engine_stub.c` (`WCMAKE:95-98`).
- Links: IMPORTED `wayland-server` = `prebuilt/lib/libwayland-server.so` (`WCMAKE:99-101`), `adrenotools`, `dl`, `log`, `android` (`WCMAKE:104-110`). **Not linked**: `vulkan` (loaded at runtime via adrenotools/dlopen, `WCMAKE:102-103`), `nativewindow` (ANativeWindow comes through `android`), `sync`, libffi (only transitively via libwayland-server).
- Dependencies: `adrenotools` = `add_library` without type (static unless BUILD_SHARED_LIBS; standalone comment says static) linking `android linkernsbypass` (`app/src/main/cpp/adrenotools/CMakeLists.txt:19-24`); its hook libs `hook_impl, main_hook, file_redirect_hook, gsl_alloc_hook` are SHARED (`app/src/main/cpp/adrenotools/src/hook/CMakeLists.txt:1-27`) and live in nativeLibraryDir (the `nativeLibDir` arg). `dxbc` STATIC (`app/src/main/cpp/thirdparty/dxbc/CMakeLists.txt:14`), `wfg` STATIC (`app/src/main/cpp/CMakeLists.txt:193-195`).
- Root CMake: `cmake_minimum_required 3.22.1`, `CMAKE_C_FLAGS += -O2 -Wno-unused-function -Wimplicit-function-declaration`, `add_subdirectory(adrenotools)` (13), `thirdparty/dxbc` (19), `add_subdirectory(waylandcomp)` (358) (`app/src/main/cpp/CMakeLists.txt:1-19, 357-358`). No other target links or names `bannerwayland`/`wayland-server`.
- adrenotools aborts configure unless `CMAKE_ANDROID_ARCH_ABI == arm64-v8a` (`app/src/main/cpp/adrenotools/CMakeLists.txt:3-5`).

**Gradle** (`app/build.gradle`): compileSdk 34, buildTools 35.0.0, minSdk 26, targetSdk 28 (`:62-67`); `externalNativeBuild.cmake { cppFlags '' }` (`:78-82`), path `src/main/cpp/CMakeLists.txt` (`:177-181`, duplicated `:185-189`); no cmake `arguments`, no explicit CMake version (AGP default; CI ensures `cmake;3.22.1`, `.github/workflows/_build.yml:199`); `abiFilters 'arm64-v8a'` (`:84-86`); `ndkVersion '29.0.14206865'` (`:175`, `:183`); `packagingOptions.jniLibs { useLegacyPackaging = true; pickFirsts += ['**/libc++_shared.so'] }` (`:191-197`) → native libs extracted to `nativeLibraryDir`. ANDROID_PLATFORM for the app build = AGP default from minSdk 26 (not set explicitly; standalone CI uses `android-26`). minifyEnabled false (`:129,133`). Flavors standard/ludashi/pubg/antutu (`.github/workflows/_build.yml:64-67`).
- CI app build installs/caches NDK **26.1.10909125** and exports `ANDROID_NDK_HOME` to it (`.github/workflows/_build.yml:182-220`), while Gradle asks for 29.0.14206865; which NDK AGP actually uses on the runner (preinstalled or auto-download) is UNCLEAR.

**How the .so files reach the APK**: `libbannerwayland.so` = AGP CMake output → `lib/arm64-v8a/`. `libwayland-server.so` is **not** packaged from the IMPORTED target; an identical copy is committed at `app/src/main/jniLibs/arm64-v8a/libwayland-server.so` (same git blob 4eda4768 as `prebuilt/lib/libwayland-server.so`), plus `jniLibs/arm64-v8a/libffi.so` (its NEEDED) and `libandroid-support.so` (added in commit 88e2626e "compositor-process runtime deps"). Only Java loader: `System.loadLibrary("bannerwayland")` (`WC:16`); libwayland-server/libffi are resolved as NEEDED by the dynamic linker.

**Prebuilt libwayland-server.so** (`app/src/main/cpp/waylandcomp/prebuilt/`): version 1.26.0 (`prebuilt/include/wayland-version.h:29-32`; `wayland-server-protocol.h` "Generated by wayland-scanner 1.26.0"). ELF64 AArch64, SONAME `libwayland-server.so`, NEEDED `libffi.so` (needs `LIBFFI_BASE_8.0`) + `libc.so` (`LIBC`), RUNPATH `/data/data/com.termux/files/usr/bin/../../usr/lib`, BIND_NOW, LOAD align 0x4000; Android ident note says API 24, NDK r29 build 14206865 (`readelf -d/-V/-n`). Build provenance only in commit eb452874: "Cross-compiled libwayland-server 1.26.0 for aarch64/bionic (Termux clang 21, target android30 for memfd_create) … unversioned soname, same libffi+libc deps" — conflicts with the ELF note's API 24 (UNCLEAR which is right; the .so imports no `memfd_create`). Headers shipped: `wayland-server.h, -server-core.h, -server-protocol.h, -util.h, -version.h`. No build script in repo.

**Generated protocol glue** (`app/src/main/cpp/waylandcomp/generated/`): committed, made offline with `wayland-scanner 1.24.0` (header of every generated file) from `protocols/*.xml` (`server-header` / `private-code`, `WAYLAND_RUNTIME.md:52-54, 133-135`; `HDR_RECON.md:711`); "no host wayland-scanner needed at app build time" (`WCMAKE:3-4`). No script or CI step regenerates them (WAYLAND_RUNTIME.md:26-28 still describes build-time generation as a plan).

**Standalone build** (`waylandcomp/standalone/CMakeLists.txt:1-9`): project `bannerwayland_standalone` (C CXX), same C flags, `add_subdirectory(../../adrenotools)` + `add_subdirectory(..)`; no `dxbc` target → frame-gen stub. Purpose: quick compositor iterations without an app build.

**CI** `.github/workflows/build-waylandcomp.yml`: triggers push to `feat/wayland-runtime` on `app/src/main/cpp/waylandcomp/**` or itself, and `workflow_dispatch` (`:6-12`); ubuntu-24.04; configure with `$ANDROID_NDK_LATEST_HOME` toolchain, `-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 -DCMAKE_BUILD_TYPE=Release` (`:23-31`); build target `bannerwayland` (`:33-34`); `llvm-strip --strip-unneeded`, print NEEDED/size/sha256 (`:36-44`); artifact `libbannerwayland` 14 days (`:46-51`). Other workflows mentioning Wayland are unrelated to waylandcomp: `attach-wayland-layer.yml` (attach a Proton .wcp to a release), `build-linuxfs.yml` (gamescope/Xwayland rootfs).

---

### E2. Shader build

- `WL/gen_shaders.sh:1-74` (bash, `set -euo pipefail`, `cd` to its own dir, needs `glslangValidator` on PATH, else exit 1 `:25-28`). For every `*.frag`/`*.vert` in `WL` (or only the named bases, `:57-68`):
  - unless base is in `HALF_ONLY=(cas_ffx nis_luma nis3)` (`:31`): `glslangValidator -V <src> --vn <base>_code -o <base>_<ext>.h` (`:43-48`);
  - if base in `HALF=(sgsr sgsr_quality fsr_easu fsr_rcas cas_ffx nis_luma nis3)` (`:30`): `glslangValidator -V -DBL_HALF=1 <src> --vn <base>_half_code -o <base>_half_<ext>.h` (`:49-54`).
  - Output header form (glslang `--vn`): comment with glslang version (`// 1116.2.0` in `WL/upscale_vert.h:1`, `WL/sgsr_half_frag.h:1`), `#pragma once`, `const uint32_t <name>[] = {...};` (`WL/upscale_vert.h:2-3`). `BL_HALF` switches the shaders to `precision mediump float` (e.g. `WL/sgsr.frag:20-30`, `WL/nis3.frag:51-61`).
- `WL/nis_coef.h` is hand-written (MIT header, `:1-5`), not generated.
- **Not regenerated by the build**: headers are committed ("the NDK build compiles no shaders", `src/effects_chain.c:11-13`; `WL/gen_shaders.sh:6-9`). No `glslang`/`add_custom_command` in `app/src/main/cpp/CMakeLists.txt`, `WCMAKE`, standalone CMake; no workflow runs `gen_shaders.sh` (grep of `.github`: glslang only in `build-vkbasalt.yml:58-65`, `build-linuxfs.yml:46`, unrelated).
- Compositor-local shaders, compiled by hand, not by gen_shaders.sh: `src/hdr_encode.frag` → `src/hdr_encode_frag.h` (`glslangValidator -V hdr_encode.frag --vn hdr_encode_code`, `src/hdr_compose.c:9-10`; header stamp `// 1116.5.0`), `src/blend.vert`/`src/blend.frag` → `blend_vert.h`/`blend_frag.h` (`--vn blend_vert_code`/`blend_frag_code`, `src/blend_pass.c:9-10`; stamp `// 1115.1.0`).
- WFG shaders: `WL/wfg/gen_shaders.sh:1-30` (`glslc --target-env=vulkan1.1 -O` + python → `gen/shaders/<name>_comp.spv.h`, `static const uint32_t`, committed). Win-FG: embedded arrays `WL/winfg/embedded_shaders.hpp:2-7`. LSFG: none bundled (user's Lossless.dll, see E4).
- waylandcomp include dirs (`WCMAKE:39-46`): `generated`, `prebuilt/include`, `src`, `${CMAKE_CURRENT_SOURCE_DIR}/../winlator` (for the SPIR-V headers). With engines: also `..` and `../winlator` (`:83-86`).
- `#include`s of winlator headers from waylandcomp/src: `effects_chain.c:14-37` (13 fp32 + 7 half + `nis_coef.h` + `<sys/system_properties.h>`); `hdr_compose.c:14-17` (`#define upscale_vert_code hdrc_upscale_vert_code` / `#include "upscale_vert.h"` / `#undef` — because these are external-linkage C arrays and effects_chain.c also includes upscale_vert.h, `:12-13`); `framegen_engine.cpp:17-22` (`VulkanRendererContext.h` for `VkTable`, `lsfg/lsfg_engine.h`, `lsfg/lsfg_probe.h`, `lsfg/lsfg_vkd.h`, `winfg/winfg_engine.h`, `wfg/wfg_engine.h`). Local: `hdr_compose.c:17` `hdr_encode_frag.h`, `blend_pass.c:11-12`.
- CI note: `.github/workflows/build-waylandcomp.yml:7-11` triggers only on `app/src/main/cpp/waylandcomp/**` (not `winlator/**`, although the effects chain compiles winlator headers) and builds the standalone project (`:24-31`) → framegen stub.

---


## Appendix A. Log line catalogue

Summary and the lines tests/devs rely on: §1.5. Session-log line format: `"%02d:%02d:%02d.%03ld  %-9s %s\n"` (COMP:99). Nothing in Java, tests or CI parses log CONTENT (J6, P10 "Who greps", E5.3); only the file name pattern is load-bearing (LogRotation). Device test notes and PROGRESS_LOG entries quote many of these lines, so keep the wording.

### P10. Log lines

Format: `tag | level | format string (exact; `A|B` = ternary alternatives, adjacent literals joined) | file:line`. Level: all `banner_log` lines go to the session log + logcat INFO (`COMP:93`; tag `error` lines are still logcat INFO); `LOGI` = logcat INFO only, NOT in the session log. `*` marks lines that look like other tools/tests/testers could grep for them (state words: zero-copy, presenting, first frame, swapchain, device lost, layer shown, ...).

#### vk_present.c
| tag | format | line |
|---|---|---|
| gpu * | `screen surface attached` \| `screen surface gone: presenting paused` | `VP:331` |
| screen * | `%s, %s: %dx%d scene shown %dx%d at %d,%d on the %dx%d output` | `VP:408` |
| error | `present: vk_loader_open failed` | `VP:440` |
| color * | `compositor instance %s VK_EXT_swapchain_colorspace (an HDR10 swapchain for frame generation %s)` (`enables`\|`has no`; `is possible where the screen surface offers one`\|`is not possible: tone-mapped instead`) | `VP:462` |
| error | `present: vkCreateInstance failed` | `VP:476` |
| error | `present: no physical devices` | `VP:482` |
| error | `present: no graphics queue` | `VP:494` |
| gpu * | `compositor renders on %s with %s` | `VP:499` |
| gpu | `driver folder %s` | `VP:501` |
| error | `present: driver MISSING %s (dmabuf import will fail)` | `VP:521` |
| gpu | `the compositor's driver (%s) has no dma-buf modifier import: game frames come in as gralloc buffers (VK_ANDROID_external_memory_android_hardware_buffer); programs without them cannot be shown` \| `the compositor's driver (%s) can import neither dma-bufs with modifiers nor gralloc buffers: only shared-memory (wl_shm) windows can be shown` | `VP:531` |
| gpu | `compositor queue priority: high refused by the driver (%s); default priority` | `VP:579` |
| framegen | `the driver refused the LSFG feature set (%s); device created without it` | `VP:587` |
| error | `present: vkCreateDevice failed` | `VP:594` |
| gpu * | `compositor queue priority: high (%s): the screen blit runs ahead of the game's queued GPU work` | `VP:597` |
| gpu * | `compositor queue priority: default (this driver has no VK_KHR_global_priority)` | `VP:600` |
| error | `the compositor's driver lists VK_ANDROID_external_memory_android_hardware_buffer but has no vkGetAndroidHardwareBufferPropertiesANDROID: gralloc frames cannot be imported` | `VP:608` |
| perf | `layer buffers: the display's release fences are waited for %s` (`on the GPU (VK_KHR_external_semaphore_fd)`\|`on the CPU (this driver has no VK_KHR_external_semaphore_fd)`) | `VP:622` |
| color * | `compositor device %s VK_EXT_hdr_metadata (the HDR10 swapchain for frame generation %s)` (`enables`\|`has no`; `carries the game's mastering metadata`\|`goes without the game's metadata`) | `VP:628` |
| error | `present: frame ring objects failed` | `VP:655` |
| gpu * | `copy path: %s` (`synchronous (BANNER_WAYLAND_ASYNC_COPY=0: every frame is waited for after its present)`\|`asynchronous (2 frames in flight; frame fences watched as sync files)`\|`asynchronous (2 frames in flight; no VK_KHR_external_fence_fd, frame fences polled with 2 ms waits)`) | `VP:659` |
| error * | `present: no swapchain on the screen surface; retrying every 0.5 s` | `VP:695` |
| color * | `screen surface lists %u format/colour-space pairs (%s); HDR-capable: %s%s` (per-format part `"%s x%u"` joined `, `; HDR part `"%s/%s"`; `none`; ` (+more)`) | `VP:779` |
| error (SWLOGE) | `present: create android surface failed` | `VP:788` |
| error (SWLOGE) | `present: queue can't present to the window` | `VP:792` |
| error (SWLOGE) | `present: the surface lists no formats` | `VP:810` |
| error (SWLOGE) | `present: vkGetPhysicalDeviceSurfaceFormatsKHR failed` | `VP:812` |
| color * | `screen swapchain built as HDR10 (format %d %s, HDR10_ST2084): frame-generated HDR frames reach the display as PQ BT.2020%s` (`` \| ` - an 8-bit swapchain: banding possible in smooth gradients`) | `VP:840` |
| color * | `the screen surface lists no HDR10 swapchain format among its %u format/colour-space pairs (see the line above): frames with frame generation are tone-mapped to SDR instead` | `VP:846` |
| color * | `the driver refused the HDR10 swapchain (%s): frames with frame generation are tone-mapped to SDR instead` | `VP:886` |
| error (SWLOGE) | `present: vkCreateSwapchainKHR failed (%d)` | `VP:898` |
| gpu * | `screen output %ux%u, %u buffers, vsync%s` (`` \| ` (frame generation: several presents per frame)`) | `VP:905` |
| gpu | `letterbox black image unavailable: the whole output is cleared every copy-path frame` | `VP:971` |
| (LOGI, logcat only) | `dmabuf: %c%c%c%c %s reported by the driver but not advertised: %s` | `VP:1058` |
| error | `%s: vkCreateImage(%s, %dx%d, pitch %u, offset %u) -> %s%s` (`layer`\|`dmabuf`; suffix `: the game's UBWC layout was refused; BANNER_WAYLAND_UBWC=0 forces linear buffers`) | `VP:1107` |
| error | `%s: no memory type can import the %s dma-buf (image types %#x, fd types %#x)` | `VP:1128` |
| error | `%s: importing the %s dma-buf (%dx%d, %llu bytes) -> %s` | `VP:1142` |
| error | `%s: vkBindImageMemory(%s dma-buf) -> %s` | `VP:1148` |
| error | `%s: vkGetAndroidHardwareBufferPropertiesANDROID -> %s (format %d)` (`layer`\|`gralloc`) | `VP:1171` |
| error | `%s: vkCreateImage(gralloc %dx%d, format %d) -> %s` | `VP:1198` |
| error | `%s: no memory type can import the gralloc buffer (buffer types %#x)` | `VP:1208` |
| error | `%s: importing the gralloc buffer (%dx%d, %llu bytes) -> %s` | `VP:1219` |
| error | `%s: vkBindImageMemory(gralloc) -> %s` | `VP:1225` |
| error | `effects: scene image %dx%d: vkCreateImage %s` | `VP:1394` |
| error | `effects: scene image %dx%d: vkAllocateMemory %s` | `VP:1402` |
| effects | `scene image %dx%d for the effect chain` | `VP:1405` |
| error | `color: %s image %dx%d: vkCreateImage %s` | `VP:1423` |
| error | `color: %s image %dx%d: vkAllocateMemory %s` | `VP:1432` |
| color | `%s image %dx%d (%s)` (what = `HDR composition (mixed)` / `HDR composition (picture)` / `HDR frame generation (scene)`) | `VP:1441` |
| color | `HDR composition: more than %d windows are stacked over the HDR game - the lowest ones are treated as SDR` | `VP:1495` |
| gpu * | `copy path: frame %llu still on the GPU after 1 s; giving it up` | `VP:1553` |
| gpu * | `copy path: a frame has been on the GPU for over 1 s; the compositor waits for it` | `VP:1582` |
| gpu | `copy path: the driver refused to export a frame fence as a sync_file (%s); frame fences are polled with 2 ms waits instead` | `VP:1632` |
| error * | `GPU device lost (VK_ERROR_DEVICE_LOST in %s): the compositor has stopped presenting; restart the session` | `VP:1662` |
| gpu * | `screen surface %s on acquire: rebuilding the swapchain` | `VP:1762` |
| error * | `present: acquire %d failed (%s %d)` | `VP:1767` |
| gpu * | `screen surface changed (%ux%u -> %ux%u, transform %d -> %d): rebuilding the swapchain` | `VP:1799` |
| perf | `layer buffers: importing a release fence as a GPU wait failed; waiting for it on the CPU` | `VP:1841` |
| color | `HDR10 swapchain without the game's metadata: this device has no VK_EXT_hdr_metadata (the display uses its defaults)` | `VP:1857` |
| color | `HDR10 swapchain: image description #%u carries no HDR metadata (the game sent none), so none is set - the display uses its defaults` | `VP:1864` |
| color * | `HDR10 swapchain: the game's metadata set via VK_EXT_hdr_metadata (image description #%u: %s)` | `VP:1883` |
| gpu * | `frame generation now wants %d present%s per frame: rebuilding the swapchain` | `VP:1899` |
| color * | `HDR frames with frame generation: rebuilding the screen swapchain as HDR10` \| `HDR output switched off: rebuilding the screen swapchain as SDR (frames tone-mapped)` \| `no HDR frames through the screen swapchain any more: rebuilding it as SDR` | `VP:1908` |
| color | `frame generation runs on the HDR picture in FP16 (RGBA16F): more than 8 bits of PQ through interpolation, into the HDR10 swapchain (%s)` | `VP:1951` |
| color | `frame generation runs on the HDR picture in 8 bits (the engine cannot take FP16 here), into the HDR10 swapchain (%s): banding possible in smooth gradients` | `VP:1954` |
| framegen * | `present %d/%d: no swapchain image; the frame ends early` | `VP:2127` |
| error | `present: submit %d/%d failed (%d)` | `VP:2146` |
| gpu * | `screen surface %s on present: rebuilding the swapchain` | `VP:2180` |
| gpu * | `surface reports SUBOPTIMAL (panel rotation); presenting as is` | `VP:2188` |
| error * | `present: vkQueuePresentKHR failed (%s %d)` | `VP:2190` |
| error | `layer: blit submit failed (%d)` | `VP:2333` |
| error | `layer: blit fence wait -> %s` | `VP:2338` |
| error | `layer: effects pass submit failed (%d)` | `VP:2530` |
| error | `layer: effects pass fence wait -> %s` | `VP:2535` |

`vk_result_name` strings used in `%s` (`VP:1674-1693`): OUT_OF_DATE, SUBOPTIMAL, SURFACE_LOST, DEVICE_LOST, TIMEOUT, NOT_READY, OUT_OF_DEVICE_MEMORY, OUT_OF_HOST_MEMORY, FORMAT_NOT_SUPPORTED, INVALID_EXTERNAL_HANDLE, INVALID_DRM_FORMAT_MODIFIER_PLANE_LAYOUT, else `error %d`.

#### sc_layer.c
| tag | format | line |
|---|---|---|
| layer * | `unavailable: libnativewindow.so has no AHardwareBuffer_getNativeHandle` | `SC:98` |
| layer * | `unavailable: dlopen(libandroid.so): %s` | `SC:103` |
| layer * | `unavailable: libandroid.so lacks part of the ASurfaceControl API (Android 10+)` | `SC:128` |
| layer * | `%s: SurfaceControl retired (window %p)` | `SC:333` |
| layer | `%s: gralloc refused a %dx%d pool buffer (%s): trying %s` | `SC:412` |
| error | `layer: %s: AHardwareBuffer_allocate %dx%d (format %#x) failed` | `SC:417` |
| layer | `%s: import of a %dx%d gralloc pool buffer (%s) into the compositor's driver failed` | `SC:431` |
| layer | `%s: gralloc handle layout unknown (%d fds, %d ints): using linear pool buffers` | `SC:447` |
| layer | `%s: import of a %s %dx%d pool buffer (stride %u px) into the compositor's Turnip failed` (`UBWC`\|`linear`) | `SC:459` |
| layer * | `%s: pool buffers %dx%d%s: %s (%s), stride %u px, up to %d buffers (gralloc handle %d fds / %d ints)` (`` \| ` 10-bit RGBA1010102`; `UBWC (QCOM_COMPRESSED)`\|`linear`; tier name) | `SC:472` |
| layer * | `kernel exports sync_file fences from the game's dma-buf: zero-copy acquire fences can come from the buffer itself` | `SC:553` |
| layer * | `DMA_BUF_IOCTL_EXPORT_SYNC_FILE on the game's dma-buf failed (%s): acquire fences must be exported by the game's driver (sync_fd) instead` | `SC:556` |
| error | `layer: ASurfaceControl_createFromWindow(%s) failed` | `SC:570` |
| layer * | `SurfaceControl "%s" created as a child of the screen surface (z=%d)` | `SC:580` |
| layer * | `%s geometry: buffer %d,%d-%d,%d -> screen %d,%d-%d,%d%s%s%s` (` (HDR layer ` + coverage + `)` when tagged) | `SC:606` |
| layer | `display frame-rate vote on %s: %.2f Hz` | `SC:627` |
| layer | `display frame-rate vote on %s cleared (panel runs free)` | `SC:628` |
| color | `HDR headroom request not available on %s (Android < 15 has no ASurfaceTransaction_setDesiredHdrHeadroom): the layer relies on Android's default` | `SC:657` |
| color * | `requested HDR headroom %.1fx on %s (%s)` | `SC:672` |
| color | `no HDR headroom requested on %s: %s` | `SC:674` |
| color | `HDR headroom request on %s cleared (no preference): the frame on the layer is not HDR` | `SC:676` |
| color * | `%s: dataspace %s (%#x) set on the display layer for image description #%u%s%s; SMPTE 2086 %s, CTA-861.3 %s [%s]` (`BT2020_PQ`\|`HDR`; `sent`\|`not supported by this Android`\|`none given`) | `SC:703` |
| color * | `%s: dataspace back to UNKNOWN (sRGB), HDR metadata cleared - the frame on the layer is not an HDR frame` | `SC:711` |
| layer * | `%d display layers in use: "%s" (z=%d) and "%s" (z=%d) above it, both children of the screen surface; the app's own views (drawer, HUD, pointer) stay above both. %d is the cap - more would push SurfaceFlinger into GPU client composition` | `SC:732` |
| error | `layer: %s: composition recovery could not create a new SurfaceControl` | `SC:769` |
| layer * | `composition recovery: %s got a fresh SurfaceControl now that nothing is above the game (measured on this panel: hardware composition does NOT return from this alone)` | `SC:781` |
| layer * | `%s: layer shown` | `SC:813`, `SC:890` |
| layer * | `%s: no free layer buffer (display still holds all %d): %u frame%s dropped%s` (`` \| ` since the last such line`) | `SC:826` |
| layer * | `presenting %dx%d game frames on their own SurfaceControl layer (%s pool, %d buffers); HUD and pointer stay Android views above it` | `SC:916` |
| layer * | `presenting %dx%d frames on their own SurfaceControl layer (%s pool, %d buffers); HUD and pointer stay Android views above it` | `SC:940` |
| color * | `%s: this device will not make a 10-bit layer buffer (RGBA1010102): the HDR picture goes on 8-bit buffers instead (still tagged BT2020_PQ; less precision)` | `SC:973` |
| color * | `tone-mapped picture on the game's display layer: %dx%d, %s 8-bit buffers, untagged (sRGB) - HDR output is switched off` | `SC:986` |
| color * | `HDR picture on its own display layer: %dx%d, %s %s buffers, tagged %s%s%s` | `SC:992` |
| layer * | `overlay layer declined: this display rotates every layer %d° and the game layer is scaled %dx%d -> %dx%d, and on that combination a second layer drops the whole frame to GPU composition for the rest of the session (measured). The window above the game goes on the copy path instead - same picture, one blit.` | `SC:1048` |
| layer * | `overlay layer allowed again: the game layer is no longer both rotated and scaled, so a second display layer costs nothing here` | `SC:1054` |
| layer * | `layers hidden (scene is not a single fullscreen window)` | `SC:1105` |
| layer * | `%s: gone (nothing is above the game any more)` | `SC:1121` |

#### ahb_swapchain.c
| tag | format | line |
|---|---|---|
| layer * | `zero-copy: DMA_BUF_IOCTL_IMPORT_SYNC_FILE failed (%s): releases wait for the display's fence here instead` | `AS:155` |
| layer * | `zero-copy: DMA_BUF_IOCTL_EXPORT_SYNC_FILE failed (%s): waiting for each frame on the CPU instead (a banner_ahb_v1 version 3 driver attaches its own render fence and avoids this)` | `AS:232` |
| layer * | `zero-copy: presenting %s without a copy` | `AS:257` |
| layer | `zero-copy: %s attached an AHardwareBuffer to a non-dma-buf wl_buffer, ignored` | `AS:326` |
| layer * | `zero-copy: receiving %s's AHardwareBuffer failed (%s)` (`recvHandleFromUnixSocket`\|`nothing on the socket`) | `AS:342` |
| layer | `zero-copy: %s's AHardwareBuffer is %ux%u but its wl_buffer %dx%d, ignored` | `AS:351` |
| layer * | `zero-copy: AHB swapchain from %s (%u images, %dx%d, %s, %s, stride %u px)` | `AS:380` |
| layer | `zero-copy: %s sent a render fence for a wl_buffer without an AHardwareBuffer, ignored` | `AS:395` |
| layer * | `zero-copy: %s attaches its render fences (banner_ahb_v1 version 3): the display waits on the game's own fence; no dma-buf sync_file export needed` | `AS:410` |
| layer * | `zero-copy: %s bound banner_ahb_v1 version %u (%s%s)` (`follows the live switch, can attach its render fences`\|`follows the live switch; acquire fences come from the dma-buf only`\|`version 1: decides from its launch environment only`; ` - ignored, BANNER_WAYLAND_ZC_CLIENT_FENCE=0`) | `AS:438` |
| layer * | `zero-copy switched %s from the drawer, but no display layer is available on this device: no change` | `AS:450` |
| layer * | `zero-copy switched %s from the drawer: %d bound program%s told to rebuild their swapchains%s` (`; frames go on the display layer once the new gralloc swapchain is up`\|`; gralloc frames still in flight stay on the layer (or take the copy path) until then`) | `AS:468` |
| layer * | `zero-copy: %s at launch (%s)` (`BANNER_WAYLAND_ZERO_COPY=1: games present their own gralloc buffers on the display layer`\|`the drawer's Zero-copy presentation switch turns it on live`) | `AS:473` |
| layer * | `zero-copy: no display layer on this device (see the line above): banner_ahb_v1 not advertised` | `AS:484` |
| error | `zero-copy: release pipe creation failed (%s); zero-copy presents disabled` | `AS:489` |
| error | `zero-copy: banner_ahb_v1 global creation failed` | `AS:495` |
| layer * | `zero-copy: banner_ahb_v1 version 3 advertised (games built for it present their own gralloc buffers while the switch is on; version 3 drivers attach their render fences%s)` | `AS:499` |

Related line outside these files: logcat `first client frame presented -> notified app` (`JNI:103`, in `banner_on_first_frame`, fired by `VP:2204` / `VP:2246`).

#### Who greps / parses these lines (searched 2026-12-20)
Method: every literal fragment >= 14 chars of every format string above (220 fragments) was grepped with fixed-string grep in `/root/src/bl-wlrs/app/src/main/java`, `/root/src/bl-wlrs/app/src/test`, `/root/src/bl-wlrs/app/src/androidTest`, `/root/src/bl-wlrs/.github`, all C/C++/headers/scripts under `app/src/main (same tree)` (excluding the three owned .c files), and Markdown under `/root/src/bl-wlrs/docs` and the waylandcomp folder; plus keyword greps (`zero-copy`, `presenting`, `first frame`, `swapchain`, `device lost`, `DEVICE_LOST`, `SurfaceControl`, `copy path`, `last 10 s`, ...).
- **Code that parses them: none found.** No Java/Kotlin, test, CI workflow or other C file reads these strings. Matches were only coincidental (Java's own log/comments, e.g. `XServerDisplayActivity.java:10971` writes its own "requested HDR headroom ... on the screen surface" line through `nativeLogColor`; `XServerDisplayActivity.java:1207-1208,1273` grep *vkd3d/DXVK* logs for "swapchain", not the Wayland log).
- **File name, not content:** `app/src/main/java/com/winlator/star/core/LogRotation.java:29-36` matches session log names `wayland-\d{4}-\d{2}-\d{2}_\d{2}-\d{2}-\d{2}\.log` (written by `COMP:107-127`).
- **Numbers, not log lines:** the drawer's zero-copy status uses `nativeZeroCopyLastFrameAgeMs` / `nativeZeroCopyFrames` (`JNI:378-394`; `app/src/main/java/com/winlator/star/ui/XServerDrawer.kt:1764`, `.../ui/deck/LabInGameEffects.kt:717`).
- **Human test instructions that quote these lines (keep wording stable or update the docs):** `app/src/main/cpp/waylandcomp/WAYLAND_RUNTIME.md:82` (`GPU device lost … the compositor has stopped presenting`), `:261-263` (`bound banner_ahb_v1 version N`, `zero-copy: on|off at launch`, `zero-copy switched on|off from the drawer: N bound programs told to rebuild their swapchains`, `zero-copy: AHB swapchain from <exe> (...)`, `zero-copy: presenting "<title>" (<exe>) without a copy`; note it says "banner_ahb_v1 version 2 advertised" while the code says version 3, `AS:499`), `:469` (`the driver refused the LSFG feature set`); `app/src/main/cpp/waylandcomp/ZERO_COPY_SPIKE.md:248-254` (`pool buffer ... UBWC (QCOM_COMPRESSED), stride ...`, `geometry: buffer 0,0-1920,1080 -> screen …`, `presenting 1920x1080 game frames on their own SurfaceControl layer (UBWC pool, 3 buffers)`; the code now says "pool buffers ... up to %d buffers"); `docs/HDR-test-r1.md:79` (`layer  zero-copy: AHB swapchain from <game>.exe (… RGBA1010102 (10-bit) …)`); `docs/HDR-test-r2.md:34,40,48,67,69,70,148,150,182` (`requested HDR headroom …x on banner_wayland_game`, `screen surface lists N format/colour-space pairs (...)`, `screen swapchain built as HDR10 (format 64 A2B10G10R10, HDR10_ST2084)`, `compositor device enables VK_EXT_hdr_metadata`, `HDR10 swapchain: the game's metadata set …`, `HDR picture on its own display layer: …, 10-bit buffers, tagged BT2020_PQ`, `the screen surface lists no HDR10 swapchain format`, `color  compositor instance enables VK_EXT_swapchain_colorspace …`).
- Captured tester logs under `docs/mali-reports/**/wayland-*.log` contain these lines (evidence of the exact output, e.g. `zero-copy: on at launch (BANNER_WAYLAND_ZERO_COPY=1: ...)`), not parsers.

### R7.2 Log lines of the protocol modules
wl_color_mgmt.c — tag `color` (`TAG`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:30`) unless noted:
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:130` `the game is now on "%s" (display %d), which reports no HDR10: HDR frames stay tagged BT2020_PQ and SurfaceFlinger tone-maps them for this display (the offer to games is fixed for the session)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:134` `the game is now on "%s" (display %d), which reports HDR10 - HDR stays off for this session (the gate is decided when the compositor starts); relaunch to use it`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:288` `the display's highest HDR/SDR ratio is %.2f%s` + ` - it reports no HDR boost at all: no app can raise HDR highlights above SDR white here` (ratio ≤ 1.01) or ` (the most HDR headroom it can give)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:411` `HDR on screen: %s` (verdict)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:466` `HDR frames are reaching the display layer through the compositor's 8-bit layer copy (the game's buffer is not a gralloc buffer this frame): colours stay correct (the frame keeps its BT2020_PQ tag), precision drops to 8 bits (banding possible)` (first LAYER_COPY frame only)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:482` `HDR frames of %s go through the compositor's 8-bit SDR copy now, because %s: shown WITHOUT tone mapping (washed out) until that changes` (who default `a window`, reason default `?`; logged when the reason changes)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:539` `no HDR headroom for 5 s while HDR frames are on screen (display HDR/SDR ratio %.2f): %s - Android drops HDR headroom while the screen is recorded and when the device is hot, and some phones never boost HDR for apps; HDR highlights look no brighter until that ends [%s]`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:543` `HDR headroom is back: display HDR/SDR ratio %.2f with HDR frames on screen`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:549` `display HDR/SDR ratio %.2f (steady; HDR frames on screen: %s)%s%s%s%s%s` (pieces: ` - no HDR headroom: `, causes, ` [`, env, `]`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:553` `display HDR/SDR ratio %.2f (was %.2f; HDR frames on screen: %s) [%s]` (`display listener` / `sampler`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:556` `display HDR/SDR ratio %.2f (first reading; HDR frames on screen: %s) [%s]`
  - "when" text `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:546-547`: `none yet this session` or `%s, last one %d ms ago` (yes/no)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:585` stats line built at `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:574`: `HDR last 10 s: %u frames shown as BT2020_PQ (zero-copy %u, 8-bit layer copy %u, composed picture %u, HDR10 swapchain %u; last buffer %s) | %u tone-mapped to SDR | %u washed-out copies | %s%s%s` (last buffer `-` if none; ratio part `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:567`/`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:571` `no HDR/SDR ratio reading` or `display HDR/SDR ratio %.2f-%.2f (now %.2f)%s%s` with ` - NO headroom: ` + causes; then ` | ` + env)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:606` `SDR content inside an HDR picture is placed at %.0f nits (BANNER_WAYLAND_HDR_SDR_NITS)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:647` env messages: `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:628` `thermal status now %s (was %s%s)%s` (`, headroom %.2f`; ` - Android lowers HDR headroom when the device is hot` if ≥ 2); `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:632` `screen brightness now %d/255 %s (was %d/255 %s)` (auto/manual/?); `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:643` `device evidence beside the HDR/SDR headroom: %s (thermal status and brightness changes are logged as they happen)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:660` `HDR output switch (%s) ignored: HDR is not open in this session`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:671` `HDR output switched ON in the drawer: HDR frames go to the display as HDR again from the next frame (%s; %s)` (`they were being tone-mapped to SDR until now` / `none were on screen just now`; who default `no HDR program yet` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:668`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:674` `HDR output switched OFF in the drawer: HDR frames are tone-mapped to SDR from the next frame (%s; %s). The game is not told - it keeps rendering HDR; its own HDR setting and DXVK_HDR are untouched` (`HDR frames were on screen` / `no HDR frames on screen just now`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:791` `%s asked for %s: answered the display's HDR10 volume (%s), ready and open to get_information` (what = `the output's image description` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1086` / `a surface's preferred image description` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1095`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:873` `image description #%u from %s: %s -> ready (on a display layer: dataspace %s)` (dataspace names `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:74-81`: `BT2020_PQ`, `BT2020_HLG`, `UNKNOWN (sRGB)`, `other`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:878` `image description #%u: dropped HDR metadata that breaks the protocol's rules:%s (Android gets the rest)` (pieces `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:821` ` mastering luminance %.4f-%.0f (max <= min),`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:839` ` max CLL %.0f (outside %.4f-%.0f),`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:843` ` max FALL %.0f (outside the range or above max CLL),`; trailing comma removed `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:876-877`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1005` `%s set an image description on a colour-management object whose surface is gone: ignored`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1059` `%s: image description #%u now applies to its frames (%s; perceptual intent)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1067` `%s: zero-copy presentation is OFF, so its HDR frames are composed into the HDR picture (one extra pass per frame) - switch Zero-copy presentation on for the direct path`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1071` `%s: image description #%u removed - its frames are sRGB again`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1128` `%s: a second colour-management object for the same surface - the newer one takes over (protocol error surface_exists not raised)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1134` `%s: colour-management surface created by %s (its Vulkan swapchain asks for a colour space other than sRGB)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1189` `%s bound wp_color_manager_v1 version %u (offered: perceptual intent; parametric descriptions with mastering metadata; BT.2020 primaries; ST 2084 PQ) - its Vulkan driver can now list VK_COLOR_SPACE_HDR10_ST2084_EXT`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1258` `HDR gate CLOSED: %s. Nothing is advertised (no wp_color_manager_v1, no 10-bit dma-buf formats): games see an SDR display, exactly as without the switch`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1261` `DXVK_HDR=1 is set: DXGI will still claim an HDR display that no swapchain can get here (games that check fall back to SDR; some show washed-out colours) - remove it on this display`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1267` `HDR output off for this session (%s)%s%s` (` - this display lists HDR10, so switching HDR output on for this game would offer it to games`; ` - but DXVK_HDR=1 is set, so DXGI claims an HDR display the game cannot get a swapchain for`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1279` [tag `error`] `color: wp_color_manager_v1 global creation failed - HDR gate closed` (gate_why `creating the wp_color_manager_v1 global failed` `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1277`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1286` `HDR gate %s: %s and %s. Offering games HDR10: wp_color_manager_v1 version 1 (BT.2020 primaries + ST 2084 PQ, parametric descriptions with mastering metadata) and 10-bit AB30/XB30 dma-buf formats; HDR frames go on the game's own display layer as BT2020_PQ (%s)` (`FORCED OPEN (testing)` / `OPEN`; last %s = `sc_layer_hdr_symbols`)
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1291` `BANNER_WAYLAND_HDR=force on a display without HDR10 - testing only: SurfaceFlinger will tone-map the game layer for this panel (expect GPU/CLIENT composition for it), nothing looks HDR`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1294` `zero-copy presentation turned on for this session: the HDR game's own 10-bit frames go straight to its display layer (the best path; anything that needs the compositor gets the composed HDR picture)`
- `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1297` `DXVK_HDR=1 is not in the game's environment: DXVK games will not see an HDR display in DXGI (dxgi.enableHDR in a dxvk.conf does the same) - add DXVK_HDR=1 to the container's or shortcut's environment variables`

Composed texts (wl_color_mgmt.c): description text `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:848` `%s, %s` (primaries name `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:51-60`: `BT.709/sRGB`, `BT.2020`, `Display P3`, `DCI-P3`, `Adobe RGB`, `other primaries`; TF name `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:62-72`: `ST 2084 (PQ)`, `HLG`, `sRGB`, `extended linear`, `gamma 2.2`, `BT.1886`, `other transfer function`) + `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:850` `; mastering R %.4f,%.4f G %.4f,%.4f B %.4f,%.4f W %.4f,%.4f, %.4f-%.0f nits%s` (` (container primaries)`) + `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:855` `; max CLL %s%.0f, max FALL %s%.0f` (`unknown ` prefix when 0) + `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:858` ` (no HDR metadata: the game has not called vkSetHdrMetadataEXT)`. Env text `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:196-203` (`thermal ?` / `thermal %s (headroom %.2f)` / `thermal %s`, `brightness ?` / `brightness %d/255%s` with ` auto`/` manual`, joined `%s, %s`; thermal names `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:186-191` NONE LIGHT MODERATE SEVERE CRITICAL EMERGENCY SHUTDOWN ?). Causes `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:213-235` (`the device is hot (thermal %s)` if ≥ 2; `brightness at maximum (manual)` if ≥ 250 and manual; `likely %s` / `likely %s and %s`; brief `no visible cause (a screenshot or recording? no HDR boost for apps?) - asked %s, highest ratio %s`; long `no cause the app can see (not hot, brightness below maximum): a screenshot or screen recording, or this phone does not boost HDR from apps (the requested headroom was %s, the display's highest ratio is %s)`; no env `a screenshot or screen recording, heat, or manual brightness at maximum`; req `%.1fx` / `not possible below Android 15` / `none`; hi `%.2f` / `not reported`). Headroom why `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:259`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:268`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:270` (`the display reports its highest HDR/SDR ratio as %.2f: no app can get a boost here, so nothing is asked`; `content peak %.0f nits (%s) / SDR %.0f, capped at the display's highest ratio %.2f`; `content peak %.0f nits (%s) / SDR %.0f%s` + `; the display reports no highest ratio`; src `max CLL`/`mastering max`/`the display's peak`/`assumed`). Verdict `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:314-399`: `not decided yet (the compositor has not started)`; `no, because %s`; frames `%llu frames of %s shown as BT2020_PQ (%s)` with path list `%s%llu %s` over `10-bit zero-copy`, `zero-copy`, `8-bit layer copy`, `composed`, `HDR10 swapchain` and `; %llu more tone-mapped (%llu with HDR output off)`; share `; headroom above 1.00 for %d%% of the HDR time (%lld of %lld s), now %.2f%s%s%s%s%s` (` - no headroom now: `); `, highest possible %.2f`; `, %.1fx requested` / `, no request possible below Android 15`; `yes - %s; the display's HDR/SDR ratio rose to %.2f while they were on screen (1.00 = SDR only%s%s)%s`; `tagged but NOT confirmed - %s, but the display's HDR/SDR ratio stayed at %.2f while they were on screen (%s%s%s): Android gave them no HDR headroom - %s%s%s%s` (`highest ratio not reported`; `a screenshot or screen recording? heat? brightness at maximum (manual)? HDR off for this display?`); `tagged, not measured - %s, but no HDR/SDR ratio reading was taken while they were on screen (highest reading otherwise %.2f)`; `yes by the tag only - %s (this display reports no HDR/SDR ratio to confirm it)`; `no - HDR output was switched off in the drawer whenever %s showed HDR: its %llu HDR frames were shown tone-mapped to SDR - correct colours, no HDR brightness (switch it on to see HDR)`; `no - %s's HDR frames were shown tone-mapped to SDR (%llu frames: %llu with frame generation through a screen surface that offers no HDR10 swapchain, %llu with HDR output switched off in the drawer) - correct colours, no HDR brightness`; `no, because %s asked for HDR but all %llu of its HDR frames went through the compositor's 8-bit SDR copy (%s) and were shown without tone mapping` (`no display layer`); `no, because %s made an HDR image description but no frame of it was ever shown (the swapchain may have failed after that - see the DXVK log)` (`a program`); `no, because no program asked for HDR: the colour manager was offered but nothing set an HDR image description (is DXVK_HDR=1 set, and is HDR switched on in the game's own display options?)`. Gate reasons: R1.1. Layer-format names `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:420-435`: `RGBA8888 layer copy`, `composed %s`, `HDR10 swapchain`. `describe_surface` fallback `a closed window` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:986`).

wl_clipboard.c — tag `clipboard`:
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:145` `a program never read the clipboard text it asked for; giving up`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:180` `the app never sent Android's clipboard text; %d paste(s) get nothing`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:231` `guest copied %zu bytes (%s)`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:235` `guest copied an empty text; Android clipboard left alone`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:244` `guest text exceeds %d bytes; dropped`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:267` `timed out reading the guest's clipboard text (%zu bytes so far)`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:303` `%s pastes; reading Android's clipboard`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:306` `Android clipboard → guest (%zu bytes) for %s`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:403` `%s withdrew its clipboard contents`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:455` `selection set by %s (%s)` (`no mime types`)
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:457` `%s cleared the clipboard`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:474` `%s started a drag and drop; not supported, cancelled`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:578` `Android clipboard → guest (%zu bytes) for %d paste(s)`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:585` `Android clipboard has no text; selection cleared`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:604` `Android clipboard → guest (%zu bytes)` / `Android clipboard cleared (%zu bytes)`
- `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:615` `Android clipboard has text; offered to the guest unread`
(The arrow is U+2192 in the source.)

wl_text_input.c — tag `text-input`:
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:83` `text input enabled by %s (cursor rect %d,%d %dx%d)`
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:86` `cursor rect from %s: %d,%d %dx%d`
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:88` `text input disabled%s%s` (` by ` + program when known)
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:240` `typed text (%zu chars) dropped: no program accepts text input`
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:246` `committed %zu chars to %s`
- `app/src/main/cpp/waylandcomp/src/wl_text_input.c:271` `deleted %d before / %d after the caret (as key presses)`
(char counts = UTF-8 lead bytes, `app/src/main/cpp/waylandcomp/src/wl_text_input.c:219-223`.)

banner_ext.c: `app/src/main/cpp/waylandcomp/src/banner_ext.c:127` logcat ERROR tag `BannerWayland` `host queue pipe failed`.
banner_desktop (compositor.c): `app/src/main/cpp/waylandcomp/src/compositor.c:2196` [desktop] `Windows virtual desktop created by %s`; `app/src/main/cpp/waylandcomp/src/compositor.c:2206` [window] `moved %s to %d,%d`; `app/src/main/cpp/waylandcomp/src/compositor.c:2239` [vulkan] `%s draws with %s (graphics tag)`; `app/src/main/cpp/waylandcomp/src/compositor.c:1570` [desktop] `a second desktop closed; back to the desktop of %s`; `app/src/main/cpp/waylandcomp/src/compositor.c:1573` [desktop] `the desktop closed`.

### E5.2 Log lines of effects / HDR / frame generation

effects, hdr, blend: see E1.9, E3.6, and `src/hdr_compose.c:193-194` (`color` `"HDR composition ready on %s: scenes that mix HDR and SDR content are put into one encoding (PQ BT.2020, or tone-mapped sRGB) instead of being shown washed out"`), `:203-204` (`error` `"color: the HDR composition pass could not be built on this driver; HDR scenes that cannot stay on the game's own layer are shown the old way (washed out) this session"`).

framegen_bridge.c — `banner_log("framegen", …)` (FGLOG `:15`) unless noted:
- `:104` logcat DEBUG `BannerWayland` (LOGD `:16`) `"framegen: set_armed(%d, x%d)"`
- `:191-195` `"engines ready on the compositor's device: LSFG Native %s (%s), Win-FG Native %s, WFG Native %s"` (`available`/`unavailable`, caps reason)
- `:254` LOGD `"framegen: generation ring %ux%u x%u"`
- `:275-276` `"%s could not %s in format %d (the HDR picture's FP16) at %dx%d: it restarts, and HDR frames go through it in 8 bits from the next frame"` (what = `"build its chain"` / `"make its generation ring"`)
- `:301` `"LSFG Native can't start: no shader cache (import Lossless.dll in Settings)"`
- `:308` `"%s failed to start on the compositor's driver; frame generation stays off"`
- `:316` `"%s engine ready (%s)"`
- `:325` `"%s multiplier changed to x%d (%d interpolated frames per game frame)"`
- `:334-335` `"%s x%d armed (flow scale %.2f, panel %.0f Hz): real frames are presented one slot late with the interpolated frames ahead of them"`
- `:337` `"frame generation off (%llu frames generated this session)"`
- `:364` `"%s could not build its chain at %dx%d; frame generation stays off"`
- `:376` `"no memory for the generation ring (%dx%d x%u); frame generation stays off"`
- `:435-437` `"generating: %s x%d at %dx%d (%u interpolated frame%s per game frame%s)"` (last `%s` = `", FP16: the HDR picture"` for R16G16B16A16_SFLOAT)
- `:474-475` `"queue guard: %lld image%s ahead, %llu generated frame%s left out so far"`

framegen_engine.cpp — logcat `BannerWayland`, prefix `"framegen: "` (ELOG INFO / ELOGE ERROR `:24-25`), not in the session file:
- `:113` INFO `"device gates for the LSFG chain fail: %s"`
- `:138-139` INFO `"device ready: lsfg caps '%s', storage on ring format %d"`
- `:161` ERROR `"wfg-native: engine init failed"`; `:176` ERROR `"winfg-native: engine init failed"`; `:190` ERROR `"lsfg-native: dispatch incomplete"`; `:195-196` ERROR `"lsfg-native: engine init failed (cache %s, spirv target 0x%x)"`

Caps reason strings (returned to Java): `WL/lsfg/lsfg_probe.cpp:125-166` `explain` — `"unsupported: <why>"` (why ∈ "device Vulkan version below 1.2", "vkGetPhysicalDeviceFeatures2 unavailable", "Vulkan 1.1 driver lacks …", "device Vulkan version below 1.3 (SPIR-V 1.6 will not load)", "driver lacks vulkanMemoryModel", "driver lacks shaderStorageImageWriteWithoutFormat", "driver lacks shaderStorageImageExtendedFormats", "required features not enabled at device creation", "swapchain format is not storage-image capable") or `"supported (device Vulkan %u.%u.%u%s, fmt %d)"`; default `"not probed"` (`WL/lsfg/lsfg_probe.h:77`); stub string above.

vk_present.c framegen-tag lines (P10): `:587-588`, `:2127`; and `compositor.c:4419-4429` adds `" | %u generated frames"` to the 10 s `stats` line.

### E5.3 Who parses the effects / frame-generation lines

grep of `/root/src/bl-wlrs/app/src/main/java`, `app/src/test`, `.github` for every string above (and `[effects]`, `[framegen]`, `scaling=`, `Look=`, `chain ready`, `queue guard`, `HDR composition`): **no parser**. Only hits are comments/unrelated strings (`XServerDisplayActivity.java` comments, `XboxCloudSettings.kt:47` "frame generation off" in a comment, ReShade `"effects"` JSON keys). Java reads FG state only through the JNI getters (`XServerDisplayActivity.java:4617-4620, 4684-4686, 4842, 4853`). No tests reference `WaylandCompositor`/FG (grep of `app/src/test`).

---


## Appendix B. Environment, properties, tunables

The switches themselves: §1.4. Per-module details:

### P9. Env vars, properties, tunables, statics

No env var or system property is read in these six files. Switches arrive through JNI from the app (which reads the container/shortcut env, `app/src/main/java/com/winlator/star/core/WaylandAdapterSettings.java:23-26,62-65`, resolved in `app/src/main/java/com/winlator/star/XServerDisplayActivity.java:11545-11567`):

| App setting / env | Native entry | Default | Effect here |
|---|---|---|---|
| `BANNER_WAYLAND_ASYNC_COPY` (0 = off) | `vkp_set_async_copy` (`JNI:411-413`) | on (`VP:92`; Java `!Boolean.FALSE.equals(...)`) | ring frames in flight vs wait after every present; read once at dev_init (`VP:658`) |
| `BANNER_WAYLAND_ZERO_COPY` | `nativeSetZeroCopy` -> `g_zero_copy` / `ahb_swapchain_set_mode` (`JNI:370-376`) | off unless set (`COMP:356` zero-initialised) | banner_ahb_v1 mode, compositor layer routing |
| `BANNER_WAYLAND_ZC_CLIENT_FENCE` (0 = ignore) | `ahb_swapchain_set_client_fence` (`JNI:748-749`) | on (`AS:62`) | v3 client fences honoured or closed |
| `BANNER_WAYLAND_UBWC` (0 = off) | `nativeSetUbwc` -> `g_ubwc` (compositor) | on | only named in a log hint here (`VP:1110`); filters advertised modifiers in COMP |
| HDR request (`banner_color_requested()`) | wl_color_mgmt / JNI | off | enables `VK_EXT_swapchain_colorspace` + `VK_EXT_hdr_metadata`, surface-format log |
| scale mode / alignment | `vk_present_set_scale_mode` | STRETCH / CENTER until set (`VP:205`); invalid -> FIT / CENTER | mapping |
| layer frame rate | `sc_layer_set_frame_rate` | 0 (no vote) | game layer vote |

Compile-time constants / timeouts:

| Name / value | Where | Meaning |
|---|---|---|
| `MAX_PRESENTS = 1 + VKP_FG_MAX_GENERATIONS` = 4 | `VP:55`, `framegen_bridge.h:33` | presents per scene frame |
| `FRAME_SLOTS 2` | `VP:74` | frames in flight |
| `SCENE_FMT R8G8B8A8_UNORM`, `HDR_FMT A2B10G10R10_UNORM_PACK32`, `FG_HDR_FMT R16G16B16A16_SFLOAT` | `VP:102`, `VP:173`, `VP:177` | pass formats |
| `BLACK_DIM 16` | `VP:132` | bar source image |
| app name "banner-wayland-present", API 1.3 | `VP:469-470` | instance |
| <= 8 physical devices, <= 16 queue families | `VP:483`, `VP:489` | enumeration caps |
| queue priority 1.0, global HIGH | `VP:562-565` | |
| swapchain retry 500 ms | `VP:692` | after a failed build |
| surface check every 100 ms | `VP:1792` | layer-mode resize/rotation detection |
| acquire timeout 1 s | `VP:1755` | |
| black-image init wait 1 s | `VP:968` | |
| frame fence poll minimum 2 ms (never 0) | `VP:1515` | KGSL zero-timeout bug |
| retire-all bound 1 s per frame | `VP:1552` | |
| slot wait loop in 1 s steps (unbounded) | `VP:1579` | |
| sync mode / pass fence wait `UINT64_MAX` (unbounded) | `VP:2173` | |
| release-fence CPU wait 100 ms | `VP:1846`, `SC:523` | |
| layer blit / pass fence wait 1 s | `VP:2336`, `VP:2533` | |
| min image count `caps.minImageCount + 1 + extra` | `VP:862` | |
| image list growth 16, x2 | `VP:1598` | frame_note_image |
| HDR peak fallback 1000 nits | `VP:1473` | |
| `HDRC_MAX_RECTS 6` | `hdr_compose.h:23` | |
| `POOL_MAX 5`; game pool 5, overlay pool 3 | `SC:158`, `SC:217`, `SC:220` | layer buffers |
| blank buffer 16x16 | `SC:290` | |
| pool drain: 300 ms total, 2 ms sleep, 100 ms per fence | `SC:344`, `SC:350`, `SC:356` | |
| drop log interval 30 s | `SC:825` | |
| headroom change threshold 0.005 | `SC:664` | |
| UBWC usage bit `1ULL << 28` | `SC:390` | |
| QTI handle magic 'gmsm', UBWC flag `0x08000000` | `SC:372-375` | |
| frame-rate compat 0, change strategy 1 (ALWAYS) | `SC:143-144` | |
| z: game 1, overlay 2; names `banner_wayland_game`, `banner_wayland_overlay` | `SC:217-221` | |
| `g_hdr_pool_fmt` initial RGBA1010102 (sticky fallback RGBA8) | `SC:956`, `SC:972` | |
| global version 3, bind clamp 3 | `AS:494`, `AS:427` | |
| attach socket wait 1 s | `AS:337` | |
| export-fail CPU poll on the dma-buf 100 ms | `AS:238` | |
| release queue initial capacity 16, x2 | `AS:193` | |
| token ids start at 1 | `AS:58` | |

Process-lifetime statics that never reset (matter for a drop-in): `api.state` (`SC:83`), per-layer `alloc_tier` (`SC:183`), `g_hdr_pool_fmt` (`SC:956`), `g_overlay_declined` (`SC:1037`), `g_two_logged` (`SC:209`), many one-time "said" flags (`VP:1482`, `VP:1578`, `VP:1629`, `VP:1838`, `VP:1854`, `VP:1945`, `VP:2187`, `SC:547`, `SC:652`, `SC:982`, `AS:61`, `AS:63`, `AS:426`), `g_surface_formats_said` (`VP:192`), `shm_sampled` cache (`VP:1234`). `g_swap_hdr_unavailable` resets on window change only (`VP:326`).

### E5.1 Properties / env / tunables (effects, HDR, frame generation)

| Item | Where | Default | Meaning |
|---|---|---|---|
| prop `debug.bannerlator.upscale.shaders` | `src/effects_chain.c:514-515` | unset → half set | `"old"` = fp32 upscaler/CAS set; read at each chain (re)build. |
| prop `debug.winnative.wfg.engine` / env `WFG_ENGINE` | `WL/wfg/vkr_dis.c:1687-1693` | hybrid | `dis` / `farneback` flow estimator (inside WFG; prop overrides env). |
| env `WFG_FB_ROBUST, WFG_HYB_VR, WFG_HYB_LEVEL, WFG_HYB_FP, WFG_HYB_SOR, WFG_HYB_L1START, WFG_HYB_VR1, WFG_FB_ITERS, WFG_FB_RADIUS, WFG_FB_WSIGMA, WFG_FB_PSIGMA` | `WL/wfg/vkr_dis.c:1707-1717` | vkr_dis constants | WFG tuning (read in `vkr_dis_create`, compositor process env). |
| `WIN_FG_*` env | `WL/winfg/config.hpp:260-319` | — | not read on this path (`load_config` unused). |
| `FX_FORMAT` R8G8B8A8_UNORM | `effects_chain.c:39` | | default chain/scene format |
| `FX_MAX_DIM` 4096 | `effects_chain.c:45` | | chain resolution cap |
| settings defaults | `effects_chain.c:63-65` | see E1.2 | |
| `PC_MAX_SIZE` 88 | `effects_chain.c:177` | | push range |
| descriptor pool 8 sets | `effects_chain.c:502-505` | | |
| NIS coef UBO 4096 B | `effects_chain.c:391` | | |
| `HDRC_MAX_RECTS` 6, push 128 B | `hdr_compose.h:23`, `hdr_compose.c:21` | | |
| SDR white 203 nits / peak 1000 nits fallbacks | `hdr_compose.c:279-280` (also `vk_present.c:1473`) | | |
| tone knee 0.8, ln50 3.912, peak→98 % | `hdr_encode.frag:81-87` | | |
| `NFMT` 3, `NOUT` 3 | `hdr_compose.c:33,40` | | |
| blend `NFMT` 4, `NSRC` 32, `NDST` 12 | `blend_pass.c:28,31,33` | | |
| FG defaults: kind LSFG, mult 2, model 3, preset 2, flow 0.8, refresh 0 | `framegen_bridge.c:19-25` | | |
| `VKP_FG_MAX_GENERATIONS` 3 | `framegen_bridge.h:33` | | |
| refused formats max 4 | `framegen_bridge.c:71` | | |
| guard: ahead > 2, period/2 acquire threshold, log every 600 | `framegen_bridge.c:462,472-473` | | |
| rate window 0.5 s, EMA 0.25 | `framegen_bridge.c:501-504` | | |
| WFG flow min side 180 (preset ≥ 2) / 252, refresh fallback 60 | `framegen_engine.cpp:227-228`, `WL/wfg/wfg_engine.h:15-16` | | |
| `g_wfg_cap` 1 | `framegen_engine.cpp:42` | | before configure |
| ring fmt probed: R8G8B8A8 | `framegen_bridge.c:178` | | |

### R7.1 Environment / properties (protocol modules)
None of the protocol-module files call `getenv` or Android properties (grep over wl_color_mgmt.c, wl_clipboard.c, wl_text_input.c, wl_toplevel_icon.c, banner_ext.c: no hits). BANNER_WAYLAND_HDR (1/true/on/force) and BANNER_WAYLAND_HDR_SDR_NITS are read by the app (XServerDisplayActivity) and pushed over JNI (`app/src/main/cpp/waylandcomp/src/driver_probe.c:13-26`); C sees them only as `mode`/`source` (`nativeSetHdrRequest`) and `nativeSetHdrSdrWhite`. `source` text decides log wording via `strstr(source, "env")` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1233`, `app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:1239`). DXVK_HDR presence arrives as `dxvkHdr`. Extern globals read: `g_zero_copy` (`app/src/main/cpp/waylandcomp/src/wl_color_mgmt.c:28`, defined `app/src/main/cpp/waylandcomp/src/compositor.c:356`).


## Appendix C. Everything marked UNCLEAR

Collected from the sections above (heading, then the line that says UNCLEAR, shortened around the word where long).

- **1.2 Startup sequence (native side)** — ...ond time in the same process would start a second thread that unlinks and re-binds `wayland-0`; Java never does this on the normal path (process exit between sessions), only a recreated activity instance could (J3 "Activity recreation"); the native outcome is UNCLEAR (untested). Clients that disconnect are cleaned up per client (`on_client_destroyed`).
- **J3. Lifecycle as driven from Java** — ...If a new activity instance did run `startWaylandCompositor` in the same process, its fresh SurfaceHolder.Callback has `started=false` (`XSDA:11593`) and would call `nativeStartWithSurface` again → a second native thread/display. Native behaviour in that case: UNCLEAR (not exercised; normal path exits the process between sessions).
- **J2. Native method declarations (all in `WC`, all `static`, i › Session / surface / log** — | `public static native void nativeLogPerf(String message)` (354) | JNI:520 | `XSDA:19311` (`assignWaylandTaskAffinity`, UI via runOnUiThread), `XSDA:19337` (`detectBigCoreCpuListLogged`, thread of callers `XSDA:3353,17775,19356` — UNCLEAR) |
- **J2. Native method declarations (all in `WC`, all `static`, i › Output / presentation settings** — | `nativeSetFpsLimit(int fps)` (491) | JNI:671 | `XSDA:18558` `Math.round(pacedLimitWithSlack(fps))` in `applyFpsLimit` (`XSDA:18535`); skipped when yserver hosted (`XSDA:18554-18556`); callers: drawer `onFpsLimitChange` (`XSDA:2799-2803`), `reapplyFpsLimit` (`XSDA:18525-18530`, many FG callers); launch-time caller not traced (UNCLEAR), UI |
- **J2. Native method declarations (all in `WC`, all `static`, i › Input** — | `nativeSendKey(int evdev, int state)` (233) | JNI:342 | `XSDA:16272-16277` dispatchKeyEvent (UI); `XSDA:11299` X InputSink `onKey` (X keycode−8, `xserver/XServer.java:233-236`; caller thread UNCLEAR); `core/GuestWaylandTyper.java:168,172` ("guest-keys" thread) |
- **J2. Native method declarations (all in `WC`, all `static`, i › Input** — | `nativeSendSceneInput(int type, int a, int b)` (496) | JNI:349 | `XSDA:11271` (type 2 move), `XSDA:11290-11294` (3 buttons 0x110/0x111/0x112, 4 wheel ±1) from X InputSink; `winhandler/WinHandler.java:684-695` (via `sendPointerDelta` type 6 ×256, buttons, wheel `-round(delta/120)`); thread = caller of `XServer.inject*` / `WinHandler.mouseEvent` (UI for touch; others UNCLEAR) |
- **J4. Settings pushed to native** — | Rotation | — | none (no Java setter; UNCLEAR whether native needs one) | — |
- **3.11 wl_output (v4) — COMP:2571-2587** — ...Bannerlator-1"`, `description "Bannerlator display"`; v2+: `scale 1`, `done`. No request implementation is set (`wl_resource_set_implementation(r, NULL, NULL, NULL)`, :2573); what libwayland does if a client sends `wl_output.release` (v3+) on such a resource: UNCLEAR (libwayland source not in the repo). Events are sent once per bind; later setter changes never reach clients already bound.
- **P7. AHB swapchain (`ahb_swapchain.c`) = server side of `bann › P7.3 Requests and present** — ...de(g_zero_copy)` immediately ("the client's registry roundtrip already has it"); log once per client (static `last_named`) "zero-copy: %s bound banner_ahb_v1 version %u (%s%s)". No version check in the `fence` handler (libwayland's own enforcement of `since`: UNCLEAR, prebuilt libwayland not inspected).
- **P3. Swapchain on the ANativeWindow** — SDR format/colour space = `fmts[0]`, the first pair the surface lists; no preference order** (`VP:814-815`). Which pair that is on each device: UNCLEAR (runtime-dependent).
- **P6. SurfaceControl direct layer (`sc_layer.c`) › P6.5 Present functions** — Return convention: "0 = shown OR dropped" - `take_free_slot` failure (all held, or allocation/import failed) returns 0 and nothing else is drawn this frame (`SC:910`, `SC:935`, `SC:977`, `SC:1071`). Whether returning 0 on allocation failure (not just "all held") is intended: UNCLEAR.
- **J5. Input from Java** — ... on ACTION_DOWN, DOWN/MOVE per pointer id/UP/CANCEL); otherwise touchpad-cursor emulation → `nativeSendPointer(0/1/2)` (`XSDA:11377-11410`). Because pass-through requires touchscreen mode, the `nativeSendPointer` branch appears unreachable in current wiring — UNCLEAR (could only be hit if the Touch choice flips mid-gesture).
- **J5. Input from Java** — Threading: input natives are documented as callable from the UI thread and queued through a pipe drained on the compositor thread (`compositor.c:4637-4644`); Java also calls `nativeSendKey`/`nativeTextInputCommit` from "guest-keys" and scene input from WinHandler callers (thread UNCLEAR).
- **R7.4 UNCLEAR (protocol modules)** — `g_kb_client` is a raw `wl_client*` never cleared on disconnect (`app/src/main/cpp/waylandcomp/src/wl_clipboard.c:74`, `app/src/main/cpp/waylandcomp/src/wl_clipboard.c:385-392`); whether a reused address could misroute a selection is untested.
- **P11. Quirks and workarounds › vk_present.c** — `VP:814-815` — SDR choice is `fmts[0]` (no explicit preference) — keep as is for a drop-in (a different pick changes the swapchain format; which pair is first per device: UNCLEAR).
- **P11. Quirks and workarounds › vk_present.c** — ...ased back to FOREIGN (`VP:2316-2322`, `VP:2513-2519`). `VK_EXT_queue_family_foreign` is enabled only in the gralloc branch (`VP:528`) although FOREIGN is used on the dma-buf path too — preserve, or change knowingly (whether drivers require the extension here: UNCLEAR).
- **E6. Quirks and workarounds (`file:line — quote — what must survive in Rust`)** — 27. HLG: `BANNER_ADATASPACE_BT2020_HLG` exists (`src/banner_color.h:40`, set `src/wl_color_mgmt.c:811-812`) and `is_hdr_surface` = any non-zero dataspace (`src/compositor.c:2815-2817`), but hdr_encode decodes every HDR pixel as PQ. **UNCLEAR** whether an HLG description can reach this path (banner_color.h:25-27 says the gate offers ST 2084 only).
- **E6. Quirks and workarounds (`file:line — quote — what must survive in Rust`)** — UNCLEAR items: E6-27 (HLG reachability). Everything else above was read from code.
- **J7. Build and packaging** — CI app build installs/caches NDK **26.1.10909125** and exports `ANDROID_NDK_HOME` to it (`.github/workflows/_build.yml:182-220`), while Gradle asks for 29.0.14206865; which NDK AGP actually uses on the runner (preinstalled or auto-download) is UNCLEAR.
- **J7. Build and packaging** — ...readelf -d/-V/-n`). Build provenance only in commit eb452874: "Cross-compiled libwayland-server 1.26.0 for aarch64/bionic (Termux clang 21, target android30 for memfd_create) … unversioned soname, same libffi+libc deps" — conflicts with the ELF note's API 24 (UNCLEAR which is right; the .so imports no `memfd_create`). Headers shipped: `wayland-server.h, -server-core.h, -server-protocol.h, -util.h,...
