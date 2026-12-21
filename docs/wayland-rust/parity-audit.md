# Wayland in Rust: parity audit against the Classic maps

The Rust compositor carries almost every behaviour the Classic C compositor map lists, and the JNI contract matches exactly:
67 natives, the same signatures and the same 10 upcalls. The biggest real-user risks are not in the ported parts. They are in
three places: the FPS limit is skipped on the Rust adapter's zero-copy path; the Rust adapter has none of the Classic adapter's
non-Adreno features (BCn, Mali, ARM fixes); and the new default-on behaviours have no per-game off switch.

- Audited: branch `feat/wayland-rust`, code at 19758b4f. HEAD 0e1efb44 differs only in PROGRESS_LOG.md (`git diff --stat 19758b4f HEAD`).
- When: 2026-12-21 00:13 EST, read-only.
- Spec: `docs/wayland-rust/current-compositor-map.md` (af428ded) and `docs/wayland-rust/current-adapter-map.md` (1b1f9f3d).
- Design: `docs/superpowers/specs/2026-12-20-wayland-rust-design.md`.
- Method: every map item was read, then its Rust counterpart was read (not just matched by name). Five section passes ran in
  parallel; the JNI contract, §1, J1-J6 and the env list were done by hand. The ten risks below were re-checked by hand.
- Host tests: `CARGO_TARGET_DIR=target-audit cargo test --workspace --locked` ran **134 passed, 0 failed** (adapter 25,
  common 2, compositor 25 + protocol e2e 1, framegen 42, fx 38 + lavapipe 1). The lavapipe test really ran on llvmpipe; it was
  not skipped.

**Proof level.** Device-proven on the Odin 3 (Adreno 830, Turnip): DiRT Showdown, the GTA IV menu and the HZD menu (copy
path) render correctly; zero-copy via banner_present_v1; the HUD fps feed; the engine switch.

Everything else below is **compiled + host-tested only, NOT device-tested**.

**Path prefixes** (relative to `app/src/main/cpp/waylandrs/`):

| Prefix | Folder |
|---|---|
| `c/` | `compositor/src/` |
| `s/` | `compositor/src/server/` |
| `p/` | `compositor/src/present/` |
| `a/` | `adapter/src/` |
| `fx/` | `fx/src/` |
| `fg/` | `framegen/src/` |
| `cm/` | `common/src/` |
| `proto/` | `proto/` |

Java paths: `J:` = `app/src/main/java/com/winlator/star/`, `XSDA` = `J:XServerDisplayActivity.java`.

**Status:** **I** = IMPLEMENTED, **P** = PARTIAL (what is missing is stated), **M** = MISSING, **D** = DIFFERENT-ON-PURPOSE.
**STUB** marks code that stores a value nobody reads, returns a constant, or accepts a request and ignores it where Classic acted.

---

## 0. Summary

### 0.1 Counts per section

Grouped rows count by the number of items they cover. A few quirks are counted in two sections (for example P7 in both the
protocol and the present passes), so the totals are approximate.

| Section of the map | I | P | M | D | Rows |
|---|---:|---:|---:|---:|---:|
| §1 architecture, J1/J3/J4/J6, §2 + J2 + J2b (JNI, upcalls), §1.4 env (section 1 below) | 128 | 3 | 0 | 11 | 142 |
| §3 globals, R0-R6, P7, R7.1-R7.4 (section 2) | 323 | 6 | 3 | 5 | 337 |
| §4 present, P1-P6, P8, P9, P10, P11 (section 3) | 471 | 48 | 6 | 37 | 562 |
| E1-E6, E2, E5 effects / HDR / frame generation (section 4) | 227 | 2 | 0 | 22 | 251 |
| §5 driver, §6 input, J5, §7.1, J7, J8 (section 5) | 156 | 4 | 0 | 8 | 168 |
| **Compositor total** | **1305** | **63** | **9** | **83** | **1460** |
| Adapter map, all sections (section 6) | 132 | 22 | 49 | 33 | 236 |
| **Grand total** | **1437** | **85** | **58** | **116** | **1696** |

Of the 9 compositor MISSING items:
- 3 cannot happen in Rust (global creation cannot fail; the release pipe is gone).
- 1 is dead code in Classic (`banner_text_input_active`).
- 5 are log lines: the dlopen failure line, dlerror, VP:812, the layer-pass texts, and SC:431's text.

### 0.2 Top 10 risks for real users

| # | Severity | Risk | Evidence | Who hits it | Fix idea |
|---|---|---|---|---|---|
| 1 | **High** | **FPS limit ignored on the Rust adapter's zero-copy path.** A banner_present release that carries a SurfaceFlinger fence is sent at once, so it never reaches the limiter in `release_buffer`. Mailbox and immediate discards are also released at once. | s/ahb.rs:292-298 → 340-344 (`send_owner_release` directly); s/bpresent.rs:229-241; the limiter is only in s/surface.rs:465-496 | Every Rust-engine game with the drawer's FPS limiter on (30/40/60 for heat or battery) on zero-copy. Zero-copy is on by default on Adreno 8xx, and it is the proven path. The game runs uncapped. | Hold banner_present releases on the limiter cadence while keeping their fence, or pace the FIFO latch to the cap |
| 2 | **High** (opt-in) | **Rust engine on Mali, Xclipse and other non-BC GPUs:** no BCn emulation, no Mali switches, no ARM SPIR-V edits, no ARM-blob fakes. There is no GPU gate in the UI or at launch. | A3.4, A3.5, A3.9 all MISSING; J:core/WaylandGameDriver.java:249-256; J:core/WaylandAdapter.java:228-237 (`unusableReason` allows System and blobs) | Anyone who picks "Wayland engine: Rust" on a non-Adreno device. DXVK games with DXT/BC textures render wrong or refuse to start. | Fall back to Classic for both pieces unless the GPU is an Adreno, until BCn/Mali parity exists |
| 3 | Med | **No per-game off switch for the new behaviour.** All 18 `BANNER_WLRS_*` switches (FIFO, commit latch, GPU fences, real present time, latch-ready, occlusion, compat globals, ADPF, FG-first …) are read from the *app process* environment. No Java code exports them (no `Os.setenv` for them in J:). The comment at c/cfg.rs:69-71 says the launcher exports them; it does not. | c/cfg.rs:69-131; `grep -rn BANNER_WLRS app/src/main/java` = 0 hits | Any game that one of the new behaviours breaks. The only escape is switching the whole engine back to Classic. The FG-first option (design #14) cannot be turned on at all. | Export the switches into the app process from container/shortcut env before `WaylandEngine.select`, or add JNI setters |
| 4 | Med | **Every Windows standard cursor becomes one arrow.** `wp_cursor_shape_v1` is on by default. Our Wine uses shapes for every user32 system cursor and then skips set_cursor. Rust draws one 12x19 arrow with hotspot 0,0 for every shape. Classic had no such global, so Wine sent the real bitmaps. | s/compat.rs:93 (`arrow_image(_shape)`); s/seat.rs:265-279; /root/src/pw-191-hudtag/dlls/winewayland.drv/wayland_pointer.c:919-951, 992-993 | Desktop mode, launchers, mouse-driven games and menus: no I-beam, hand, resize or busy cursor | Do not advertise cursor-shape (Wine then sends bitmaps), or ship the shape bitmaps |
| 5 | Med | **Effects, upscaler, FG and HDR-compose pass frames now run 2 in flight with no CPU wait.** Classic waited for every pass frame on purpose (single-buffered chain images). Rust relies on per-slot pass images plus the fx frame clock. This is proven only on lavapipe. | p/copy.rs:23-24, 1422-1434, 1587-1717; fx/lib.rs:21-34 | FSR, NIS, SGSR, Sharpen and CAS users, LSFG 2x, HDR mixed scenes. A missed hazard shows as flicker, corruption or device lost. | Device test; fallback = wait on pass frames (async copy off does this) |
| 6 | Med | **Overlay gate is wrong whenever there is no swapchain.** `surface_rotation_degrees()` returns -1 without a swapchain, so `layer_overlay_affordable()` allows a second layer even on a rotated panel with a scaled game layer. Measured on the Pocket FIT: the session then drops to GPU composition for good. | p/copy.rs:706-714; p/layer.rs:1193-1215 (Classic kept the last rotation) | Devices whose panel is rotated (Pocket FIT family) when a window appears above the game after a teardown, an FG toggle, an HDR switch or the first scene | Keep the last known rotation, as Classic did |
| 7 | Med | **The Rust adapter is chosen from the *requested* engine, not the one that started.** The Rust adapter has no fallback WSI: without banner_present_v1, every `vkCreateSwapchainKHR` returns `ERROR_SURFACE_LOST_KHR`. | XSDA:15816-15817 (`waylandEngineRust()`, not `WaylandEngine.isRust()`); J:core/WaylandEngine.java:26-48; a/wl.rs:564-566; a/wsi.rs:639-644 | Any launch where the Rust compositor fails to load or bind while its adapter asset exists: black screen | Pass `WaylandEngine.isRust()` to `applyToLaunchEnv` |
| 8 | Med | **System driver and older Qualcomm blobs.** The Rust adapter can only *lower* apiVersion through `WRAPPER_VK_VERSION`. The app sets 1.3 because old blobs report 1.0/1.1, so Classic raised it. DXVK 2.x then refuses with "Device does not support Vulkan 1.3". The System gralloc path is not device-tested. There is no native dma-buf swapchain fallback when gralloc refuses. | a/instance.rs:695-706; XSDA:15822-15846 (comment on the 1.0/1.1 blobs); a/wsi.rs:704-714 (A4.5.a M) | System-driver users on older phones; any driver where all three gralloc requests fail | Allow raising like Classic; add the dma-buf fallback |
| 9 | Med | **Mesa-WSI clients on the Rust compositor are untested and meet new defaults.** These clients are: Banners-AIO Wayland Turnip (Auto falls back to it when the adapter can't be used, plus explicit bundled or imported choices), yserver hosted, gamescope. The new defaults: wp_fifo barriers that clear only on vsync with no fallback when vsync stops; commit-timing holds; linux-dmabuf v5; xdg v6 without `wm_capabilities`; and a **250 ms** presentation fallback when a transaction gives no present fence. | s/timing.rs:63-139 (barrier cleared only in `on_vsync`, s/mod.rs:256); s/surface.rs:1213-1240; p/layer.rs:688-690; s/xdg.rs:461-465 | Users with a non-adapter game driver plus the Rust engine. Clients that pace on presentation feedback or `vkWaitForPresentKHR` could crawl at about 4 fps if fences go missing. | Device test with AIO + yserver; turn fifo/commit-timing off by default until tested |
| 10 | Med | **Input paths never run on a device:** touch (touchscreen pass-through mode and the no-wl_touch pointer fallback), pointer lock and relative motion, IME, clipboard. The code is a line-for-line port. | s/seat.rs:768-1074, 1196-1278; s/text_input.rs; s/clipboard.rs | Mouse-look FPS games (spinning or frozen camera), touch-controlled games, typing in launchers | Device test list |

Also notable, but outside the ten:
- About 15 Vulkan device and swapchain error lines that Classic wrote to the session log now go to logcat only
  (p/vk.rs:152-355; p/copy.rs:582-668, 908, 1380). "Share logs" reports for black screens lose the line that explains them.
- After 5 × 1 s, `frame_take` retires a ring slot that may still be on the GPU (p/copy.rs:402-429). Classic waited without
  limit.
- A missing `vkCreateInstance` in a driver aborts the app process (`panic="abort"`, Cargo.toml:28,33). Classic returned -1.
  The same applies to any other Rust panic.

### 0.3 Most important MISSING items

Adapter (section 6):
- BCn emulation, all of A3.4. It is ignored even though the app still writes `WRAPPER_EMULATE_BCN`.
- Mali switches (A3.9).
- ARM SPIR-V edits (A3.5): `WRAPPER_NO_PATCH_OPCONSTCOMP`, which the app sets for Sarek, plus clip/cull.
- No WSI fallback when banner_present_v1 is absent (A4.1.f).
- No native dma-buf swapchain fallback (A4.5.a).
- No X11 xlib/xcb surfaces (A4.11; cannot be hit today, Wayland guests only).
- SUBOPTIMAL is never returned (A4.7.d).
- Damage rectangles are ignored while `VK_KHR_incremental_present` is advertised (A4.7.i).
- The forced features multiViewport, depthClamp, textureCompressionBC, fillModeNonSolid, clip and cull are not faked (A3.2.g).
- `EXT_display_control` (A3.2.b).
- Texel-buffer alignment is no longer forced to 1 (A3.3.e).
- The HDR metadata fail/retry path (A4.10.c).
- `MESA_VK_WSI_DEBUG=sw` (wl_shm).
- The `WRAPPER_LOG*` file log and validation mode.

Compositor:
- dlopen(libandroid) failure line and dlerror text (P6.1, P8.v).
- The layer-pass log texts reuse the "layer: blit" text (VP:2530/2535).
- SC:431 prints the Turnip text for a Qualcomm-driver import failure.
- VP:812 (formats-query failure line).
- Everything else Classic does exists.

### 0.4 Stubs (deduplicated)

Compositor:
- `s/timing.rs:88` `committed()` is empty, but s/surface.rs:1024 calls it on every commit.
- `s/bpresent.rs:127` `note_discard()` is empty, but drop_dmabuf calls it (s/surface.rs:585). A discarded banner_present image is accepted and ignored.
- `s/scene.rs:398` `idle_vsync()` is empty (documented: Classic did nothing here either).
- `p/layer.rs:716` `tx_complete()` is empty and has no caller.
- `c/reactor.rs:37` `Tmr::SoftVsync` is never armed and handled as a no-op (s/mod.rs:589).
- `s/compat.rs:93` `arrow_image(_shape)` ignores the shape (risk 4).
- `s/compat.rs:180-191` wp_content_type is accepted and ignored.
- `s/compat.rs:165-177` alpha_modifier: the multiplier is stored at once (not at commit) and used only as a "translucent" flag (s/scene.rs:61-65). It is never applied.
- `s/compat.rs:61-63` toplevel-icon requests are ignored (same deliberate stub as Classic).
- `s/text_input.rs:316-319` hint/purpose are stored and never read (same as Classic).
- `s/ahb.rs:30-48` stride / image_count / modifier / client are stored and never read (Classic only logged them).
- `p/vk.rs`:
  - `props2` is always true and never read (40/381).
  - `foreign_ext` (25), `ahb_ext` (23) and `Dev.library` (21) are never read.
  - `Dev.wait_sem` is created (340) and never waited on.
- `c/cfg.rs:69-131`: all `BANNER_WLRS_*` switches are unreachable from the app (risk 3). `BWL_TEST_FAKE_OUTPUT` (p/mod.rs:169) is a test switch read on the production path.
- `p/layer.rs:1228/1233` `seq_before` is computed and thrown away.
- `p/layer.rs:1043/1094`: a `present_slot()` false (no transaction) is ignored, and 0 = "shown" is returned.
- `p/copy.rs:1098/1102`: the acquire log index is hard-coded to 0.
- `p/mod.rs:185-188` `gralloc_import()` returns a constant true in fake-output (test) mode.

Effects and frame generation:
- The new timeline pacer (`VsyncTimeline` / `TimelinePacer` / `RunOutput.targets`) gets no input: p/fg.rs:78 always passes `None`. Classic FIFO pacing runs. Design item 1 is not wired for FG.
- `fg/bridge.rs:218`: the `queue` argument of `FrameGen::device_ready` is ignored.
- `controls::stats()[4]` and `[5]` are always -1 (same as Classic in effect).
- `fx/color.rs` is a dead duplicate of `c/color_types.rs`.
- The no-framegen stub (c/hooks.rs:34-53) and the host WFG stub (fg/wfg.rs:71-116) are not in the Android build.

Adapter:
- `State.preferred` (from `configure`) is only logged and never produces SUBOPTIMAL (a/wsi.rs:373, 564-570).
- `vsync_interval` is only logged (a/wsi.rs:561-563, 869).
- `pace` is off by default (a/env.rs:223) and `desired_ns` is always 0 (a/wsi.rs:1294-1295). The adapter does no pacing of its own.
- `KHR_incremental_present` is advertised (a/instance.rs:252), but VkPresentRegionsKHR is never read.
- `DisplayInfo` width/height/refresh_ns/zero_copy_capable are only logged (a/wl.rs:567-575). `have_display` is never read (a/wl.rs:303, 431).
- `BANNER_WSI_AHB=1` has no effect; only `0` is read (a/wsi.rs:195-197).
- `en.present_id` (a/device.rs:235) and `fence_sync_fd` (a/instance.rs:506) are only logged.
- `maxImageCount = 0` is reported, but the count is silently capped at 12 (a/wsi.rs:122 vs 471).
- The protocol's `retired(reason_size)` is never sent; the compositor sends only `mode` or `lost` (s/bpresent.rs:95, 304).

No `todo!`, `unimplemented!`, TODO or FIXME exists anywhere in the five crates (grep). Explicit `unwrap`/`expect` calls are
almost all in tests.

---

## 1. §1 architecture, J1/J3/J4/J6, the JNI contract (§2, J2, J2b), §1.4 environment (hand-audited)

### 1.1 Threads (§1.1)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.1.a | compositor thread "wl-compositor", nice -8 only if lower, never lowered, perf log lines | I | c/jni.rs:332-341; c/lib.rs:28-46 | same two log texts |
| 1.1.b | vsync from Java Choreographer | D | p/vsync.rs:31-63; s/mod.rs:266-271 | own AChoreographer vsync thread (design #1); Java ticks ignored while it runs |
| 1.1.c | UI thread only writes queues/atomics | I | c/host.rs:65-79; c/jni.rs:392-411 | |
| 1.1.d | any thread: settings, HDR samples, clipboard, log writers | I | c/jni.rs:432-679; c/slog.rs:61-75 | |
| 1.1.e | probe runs synchronously on the caller's thread | I | c/jni.rs:509-513; c/probe.rs:1142-1192 | |
| 1.1.f | SurfaceFlinger binder callback touches pools + the release pipe | D | p/layer.rs:218-261, 684-714; c/host.rs | completion is posted to the compositor thread (host queue); no release pipe |
| 1.1.g | FG engines create no threads | I | fg/ (no spawns) | |

### 1.2 Startup (§1.2)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.2.a | settings setters before start | I | c/jni.rs:432-505 (atomics read at bring-up) | |
| 1.2.b | nativeStartWithSurface: setenv XDG_RUNTIME_DIR, driver, window, start | I | c/jni.rs:351-369 | |
| 1.2.c | thread order: session log → GPU bring-up before the socket → unlink + fixed `wayland-0` → "listening" log → globals → ext → ahb → color (before any dmabuf bind) | I | s/mod.rs:420-446, 494-507 | |
| 1.2.d | release timerfd | D | c/reactor.rs:90-121 | poll() timeouts in ms |
| 1.2.e | input pipe (16-byte messages) | D | c/host.rs:55-128 | one locked queue + wake pipe, order kept |
| 1.2.f | test-input FIFO | I | c/input.rs:9-85; s/mod.rs:521-563 | |
| 1.2.g | 10 s stats timer | I | s/mod.rs:310-376 | |
| 1.2.h | first-frame upcall once, re-armed by nativeResetFirstFrame | I | p/mod.rs:312-317; c/jni.rs:445-447 | |
| 1.2.i | no stop JNI, lives until process exit | I | c/jni.rs:327-342 | |
| 1.2.j | second `nativeStart*` in one process (UNCLEAR in Classic) | D | c/jni.rs:327-331 | resolved: second start is ignored with a logcat error |

### 1.3 Socket and environment (§1.3)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.3.a | `$XDG_RUNTIME_DIR/wayland-0` + lock | I | s/mod.rs:432-446 | |
| 1.3.b | `keymap.xkb` read per get_keyboard; `test-input` FIFO in the same dir | I | s/seat.rs:308-329; c/input.rs:16-23 | |
| 1.3.c | compositor reads only `XDG_RUNTIME_DIR` + `debug.bannerlator.upscale.shaders` | D, **STUB** | c/cfg.rs:93-131; p/mod.rs:169; fx/effects.rs:240-254 | also reads 18 `BANNER_WLRS_*` + `BWL_TEST_FAKE_OUTPUT` from the app process env; nothing sets them (risk 3) |

### 1.4 Environment switches pushed over JNI (§1.4)
Java code is shared by both engines, so every switch reaches the same native setters.

| ID | variable | st | evidence (Rust reader) | note |
|---|---|---|---|---|
| 1.4.a | BANNER_WAYLAND_ZERO_COPY | I | c/jni.rs:449-456 → s/ahb.rs:94-138 | |
| 1.4.b | BANNER_WAYLAND_UBWC | I | c/jni.rs:466 → s/dmabuf.rs:77 | NEW: the Rust adapter also reads it in the guest (a/env.rs:212, a/gralloc.rs:430-436) |
| 1.4.c | BANNER_WAYLAND_ASYNC_COPY | I | c/jni.rs:471 → p/vk.rs:359 | applies to the copy path only; pass frames are async regardless (risk 5) |
| 1.4.d | BANNER_WAYLAND_ZC_CLIENT_FENCE | I | c/jni.rs:476 → s/ahb.rs:93, 500 | |
| 1.4.e | BANNER_WAYLAND_AUTO_ACTIVATE | I | c/jni.rs:481 → s/seat.rs:671 | |
| 1.4.f | BANNER_WAYLAND_NO_RENDER_NODE | I | c/jni.rs:487 → s/dmabuf.rs:56 | |
| 1.4.g | BANNER_WAYLAND_HDR (1/force) | I | c/jni.rs:546 → s/color.rs:1209-1236 | not device-tested |
| 1.4.h | BANNER_WAYLAND_HDR_SDR_NITS | I | c/jni.rs:578 → s/color.rs:788-798 | |
| 1.4.i | BANNER_WAYLAND_HDR_MAX/_MAX_AVG/_MIN_NITS (app → guest) | I | Java only | |
| 1.4.j | BANNER_WAYLAND_VK_VARIANT / VK_ICD | I | J:core/WaylandGameDriver.java:249-260 | VK_ICD = the Rust adapter's icd.json when the engine is Rust (see 1.6.b) |
| 1.4.k | MESA_VK_WSI_PRESENT_MODE | I | a/wsi.rs:656-665 | `relaxed` maps to FIFO |
| 1.4.l | NEW `BANNER_WAYLAND_ENGINE=rust\|classic` + key `waylandEngine` | D | J:core/WaylandAdapterSettings.java:258, 276, 324 | design G6 |

### 1.5 Logs (§1.5)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.5.a | `<dir>/wayland-YYYY-MM-DD_HH-MM-SS.log`, opened once | I | c/slog.rs:115-140 | name pattern kept for LogRotation/LogInventory |
| 1.5.b | fallback `/storage/emulated/0/Download/Wayland-logs` (0775, Download too) | I | c/slog.rs:11, 128-133 | |
| 1.5.c | header verbatim | I | c/slog.rs:149-157 | |
| 1.5.d | line format `HH:MM:SS.mmm  %-9s msg`, max 1023 | I | c/slog.rs:56; test `line_format_matches_classic`; truncate test | |
| 1.5.e | pre-log buffer 32 lines | I | c/slog.rs:12, 70 | |
| 1.5.f | logcat mirror `I/BannerWayland: [area] msg` | I | c/slog.rs:3, 10, 77-86 | |
| 1.5.g | chatty events ≤10/s | I | c/slog.rs:170-179 | |
| 1.5.h | `stats  last 10 s: …` wording and field order | I | s/mod.rs:315-330 | banner_present frames counted as GPU frames (s/surface.rs:763 via s/bpresent.rs:197) |
| 1.5.i | `perf  last 10 s: …` wording and field order | I | s/mod.rs:331-361 | same fields, same order |
| 1.5.j | color stats tick + one-shot `opengl` shm warning | I | s/mod.rs:366-373 | |
| 1.5.k | lines tests/devs grep (program connected, vulkan presenting, zero-copy on/off/switched, listening) | I | sections 2-3 below | |
| 1.5.l | logcat-only lines (thread start/exit, output window bound, session log, setter confirmations, driver probe) | I | c/jni.rs:262-264, 329-338, 365, 449-506; c/slog.rs:136-165 | |
| 1.5.m | NEW 10 s timing line (present p50/p99, latch, late/held, zero-copy share, lag) | D | s/mod.rs:367-369 (`stats.log_window`) | design #15 |

### 1.6 Java side (J1, J3, J4, J6)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.6.a | J1 classes unchanged; one façade `WaylandCompositor` for both engines | I | J:wayland/WaylandCompositor.java | |
| 1.6.b | J3 NEW: engine select before the first native | D | XSDA:3225, 11166; J:core/WaylandEngine.java:26-48 | design G6 |
| 1.6.c | J3: the Rust adapter is handed to the game for the engine *requested* | P | XSDA:15816-15817 | should use `WaylandEngine.isRust()` (risk 7) |
| 1.6.d | J3: yserver hosted = Rust compositor serves yserver, no Rust ICD (guestWayland gate) | I | XSDA:1956-1958, 15816 | not device-tested |
| 1.6.e | J3 surface lifecycle (create/destroy → nativeSetSurface) | I | c/jni.rs:376-389; p/mod.rs:98-106 | |
| 1.6.f | J3 shutdown = process exit | I | c/jni.rs:327-342 | |
| 1.6.g | J4: all 30 settings reach Rust setters | I | c/jni.rs:432-713 | |
| 1.6.h | J4: FPS limit | P | c/jni.rs:504-507 → s/surface.rs:466 | bypassed for banner_present (risk 1) |
| 1.6.i | J6 log-file name contract | I | c/slog.rs:118 | |
| 1.6.j | J6 socket accepts (yserver wait) | I | s/mod.rs:438-446 | |
| 1.6.k | J6 thread name contains "compositor" (PerfPriority) | I | c/jni.rs:332 | |
| 1.6.l | J6 callback consumers (first frame, game frame, FG stats, zero-copy poll, HDR poll) | I | p/mod.rs:315; s/surface.rs:645, 658, 999; c/jni.rs:458-463, 713-725 | |

### 1.7 Rules that hold for every native (§2 preamble)
| ID | item | st | evidence |
|---|---|---|---|
| 1.7.a | strings in via GetStringUTF / null → None | I | c/jni.rs:162-174 |
| 1.7.b | clipboard/IME text as UTF-8 `byte[]` | I | c/jni.rs:176-187, 658-679 |
| 1.7.c | "before start" vs "live" via DISPLAY_UP | I | c/jni.rs:449-456, 582-588 |
| 1.7.d | Wayland objects only touched on the compositor thread (queue) | I | c/host.rs:65-79 |

### 1.8 The 67 natives (§2.1-2.8, J2)
A script compared the Java `native` declarations in WaylandCompositor.java with the Rust registration table
(c/jni.rs:760-830): **67 = 67**, the same names, **0 signature differences**, and all 67 are also exported as `Java_*`
symbols. c/jni.rs:833-842 tests the 67 unique entries.

| Native | st | Rust (c/jni.rs line → reader) | note |
|---|---|---|---|
| nativeStart | I | 345 | starts the thread with no window and the system driver |
| nativeStartWithSurface | I | 351 → p/vk.rs:72-109 | |
| nativeSetSessionLogDir | I | 371 → c/slog.rs | |
| nativeSetSurface | I | 376 → p/mod.rs:98-106 | applied at the next frame |
| nativeVsync | D | 409 → s/mod.rs:266-271 | ignored while the own vsync thread runs (design #1) |
| nativeResetFirstFrame | I | 445 → p/mod.rs:314 | |
| nativeProbeDriver | I | 509 → c/probe.rs | no 8192-byte cap (cannot overflow) |
| nativeSendPointer | I | 393 → s/seat.rs:1188 | |
| nativeSendTouch | I | 397 → s/seat.rs:1196-1278 | |
| nativeSendKey | I | 401 → s/seat.rs:1317-1352 | |
| nativeSendSceneInput | I | 405 → s/mod.rs:277-283 | type 6 = 1/256 px |
| nativeCursorSnapshot | I | 413 → s/seat.rs:84-102 | 0 when the array is too small |
| nativeSetHideShell | I | 432 → s/scene.rs:217, 448 | |
| nativeSetOutputRefreshRate | I | 436 → c/cfg.rs:52-58; s/output.rs | |
| nativeSetOutputSize | I | 440 → s/output.rs:31-32 | |
| nativeSetZeroCopy | I | 449 → s/ahb.rs:94-138 | live + launch value |
| nativeZeroCopyFrames | I | 458 ← s/mod.rs:314 | |
| nativeZeroCopyLastFrameAgeMs | I | 462 ← s/ahb.rs:244 | |
| nativeSetUbwc | I | 466 → s/dmabuf.rs:77 | |
| nativeSetAsyncCopy | I | 471 → p/vk.rs:359 | |
| nativeSetZeroCopyClientFence | I | 476 → s/ahb.rs:93, 500 | |
| nativeSetAutoActivate | I | 481 → s/seat.rs:671 | |
| nativeSetNoRenderNode | I | 487 → s/dmabuf.rs:56 | |
| nativeSetLayerFrameRate | I | 494 → p/layer.rs set_frame_rate; c/cfg.rs:44-48 | |
| nativeSetScaleMode | I | 498 → p/copy.rs:722-723 | bad value → FIT / CENTER as Classic |
| nativeSetFpsLimit | **P** | 504 → s/surface.rs:466 | not applied to banner_present zero-copy releases (risk 1) |
| nativeLogDisplay / LogPerf / LogColor / Log | I | 518 / 524 / 530 / 536 | empty area → "app" |
| nativeSetHdrRequest | I | 546 → s/color.rs set_request | null source → "environment" |
| nativeSetHdrDisplay | I | 551 | |
| nativeHdrSdrRatioSample | I | 558 | |
| nativeHdrLastFrameAgeMs | I | 562 | no Java caller (as Classic) |
| nativeHdrGateState | I | 566 | |
| nativeHdrSessionEnd | I | 570 | |
| nativeHdrOnScreen | I | 574 | no Java caller (as Classic) |
| nativeSetHdrSdrWhite | I | 578 | |
| nativeSetHdrOutput | I | 582 | queued when live |
| nativeHdrOutput | I | 590 | no Java caller (as Classic) |
| nativeHdrToneMappedOnScreen | I | 594 | |
| nativeHdrState | I | 598 | |
| nativeHdrEnvSample | I | 602 | NaN → -1 |
| nativeSetHdrHighestRatio | I | 606 | NaN → -1 |
| nativeHdrScreenHeadroom / …Why | I | 610 / 614 | why text cut at 199 chars (Classic 200-byte buffer) |
| nativeHdrNoteHeadroomRequest | I | 619 | |
| nativeSetUpscaler / UpscaleSharpness / Cas / Hdr / Deband / ScreenEffects / LookName | I | 626-653 → fx/settings.rs:242-301 | not device-tested |
| nativeSetClipboardText / Pending | I | 658 / 662 → s/clipboard.rs | not device-tested |
| nativeTextInputCommit (len > 0 only) / Preedit / Delete | I | 666 / 673 / 677 → s/text_input.rs:181-241 | not device-tested |
| nativeSetFrameGenEngine / Armed / LsfgCachePath / Tuning / WinFgTuning | I | 684-703 → c/hooks.rs:21-32 → fg/controls.rs:95-138 | not device-tested |
| nativeFrameGenProblem / CapsReason / Stats (float[6]) | I | 705 / 709 / 713 | |

(The rows above cover all 67: 65 I, 1 P, 1 D.)

### 1.9 J2: how the natives are bound
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 1.9.a | Java declaration set == native set (67) | I | script check; c/jni.rs:833-842 | |
| 1.9.b | Classic: no RegisterNatives, symbols only | D | c/jni.rs:66-155 | Rust binds itself at JNI_OnLoad and offers `WaylandEngineNative.nativeBind(rust)`; binding back to Classic does a NOLOAD dlopen + dlsym of every Classic symbol (all-or-nothing) |
| 1.9.c | `Java_*` symbols exported too | I | c/jni.rs (67 `#[no_mangle]`) | |

### 1.10 Upcalls (§2.8, J2b)
| Upcall | st | Rust (definition → callers) | note |
|---|---|---|---|
| onFirstFramePresented `()V` | I | c/jni.rs:262 ← p/mod.rs:315 | stays attached instead of attach/detach per call (no visible change); logcat line kept |
| onGameSurface `(String,String)V` | I | 267 ← s/surface.rs:786, 1049 | |
| onGameFrame `()V` | I | 282 ← s/surface.rs:645, 658, 999 | banner_present frames too (device-proven HUD feed) |
| onGameProgram `(ILString)V` optional | I | 271 ← s/surface.rs:790 | |
| onGameApi `(String)V` optional | I | 275 ← s/surface.rs:787; s/desktop.rs:80 | |
| onPointerLock `(ZII)V` | I | 287 ← s/seat.rs:778 | |
| onClipboardText `([B)V` | I | 291 ← s/clipboard.rs:270 | |
| onClipboardRequest `()V` optional | I | 306 ← s/clipboard.rs:252 | |
| onTextInput `(ZString IIII)V` | I | 310 ← s/text_input.rs:101, 334 | |
| onBringToFront `(String J)V` optional | I | 314 ← s/seat.rs:675 | |
| looked up once in JNI_OnLoad, 4 optional, exception cleared after every call, thread stays attached | I | c/jni.rs:66-100, 209-249 | |

### 1.11 Appendix C: how Rust resolves each UNCLEAR
| UNCLEAR in Classic | Rust outcome |
|---|---|
| second nativeStart / activity recreation | second start ignored (c/jni.rs:327-331) |
| nativeLogPerf / SendKey / SceneInput caller threads | any thread is safe: locked host queue (c/host.rs:65-79) |
| FPS limit launch-time caller | unchanged Java; see risk 1 for the Rust side |
| rotation setter | none needed; Rust reads the transform from the swapchain, but returns -1 without one (risk 6) |
| wl_output.release on a NULL-implementation resource | handled by wayland-server (s/output.rs:54-56) |
| banner_ahb_v1 `fence` version check | wayland-backend refuses requests above the bound version |
| SDR format = `fmts[0]` | kept (p/copy.rs:603-638) |
| P6.5 "0 = shown or dropped" on allocation failure | kept, plus a new silent case: no transaction (p/layer.rs:1043/1094, stub list) |
| J5 `nativeSendPointer` reachability | unchanged Java |
| R7.4 kb_client never cleared | cleared on disconnect (s/clipboard.rs:440-444; s/mod.rs:412) |
| queue_family_foreign only in the gralloc branch | enabled whenever the AHB extension is listed (p/vk.rs:242-245, D) |
| E6-27 HLG reachability | now reachable through banner_present `set_color` (s/color.rs:1106), still decoded as PQ; the Rust adapter offers ST 2084 only (a/wsi.rs:235), so it is unreachable in practice |
| J7 which NDK / libwayland provenance | Rust: pure-Rust wayland-server, no libwayland; NDK from ANDROID_NDK_HOME with an r29 fallback path (compositor/build.rs:35-45) |

---

## 2. §3 globals, R0-R6, P7, R7 (protocol modules)

### 2.1 Globals (§3.1)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 3.1.a | wl_compositor v6 | I | s/surface.rs:264 | |
| 3.1.b | wl_subcompositor v1 | I | s/surface.rs:265 | |
| 3.1.c | wp_viewporter v1 | I | s/surface.rs:266 | |
| 3.1.d | wl_shm ARGB/XRGB only | P | s/shm.rs:94-103 | same formats; Rust v1, Classic libwayland 1.26 default (believed v2, not checked); no known impact |
| 3.1.e | wl_output v4 | I | s/output.rs:21 | |
| 3.1.f | xdg_wm_base v3 | D | s/xdg.rs:19-20; c/cfg.rs:89, 128 | **v6 by default** (BANNER_WLRS_XDG_V6); Wine binds ≤2 (pw-191-hudtag wayland.c:131-133) |
| 3.1.g | zwp_linux_dmabuf_v1 v4 | D | s/dmabuf.rs:51-52; c/cfg.rs:88, 127 | **v5 by default** |
| 3.1.h | wl_seat v9 | I | s/seat.rs:141 | |
| 3.1.i | banner_desktop_v1 v2 | I | s/desktop.rs:12 | |
| 3.1.j | wp_presentation v2 | I | s/output.rs:22 | |
| 3.1.k | pointer_constraints v1 | I | s/seat.rs:142 | |
| 3.1.l | relative_pointer v1 | I | s/seat.rs:143 | |
| 3.1.m | wl_data_device_manager v3 | I | s/clipboard.rs:142 | |
| 3.1.n | zwlr_data_control v1 | I | s/clipboard.rs:143 | |
| 3.1.o | ext_data_control v1 | I | s/clipboard.rs:144 | |
| 3.1.p | text_input_manager_v3 v1 | I | s/text_input.rs:52 | |
| 3.1.q | xdg_toplevel_icon v1 | I | s/compat.rs:26 | always on, not behind the compat switch |
| 3.1.r | banner_ahb_v1 v3 only with a display layer | I | s/ahb.rs:85-96 | release pipe replaced by the host queue (c/host.rs:42-52) |
| 3.1.s | wp_color_manager_v1 v1, gate open only | I | s/color.rs:1254 | |
| 3.1.t | no global destroyed, no shutdown | I | s/mod.rs:494-507 | |
| 3.1.u | v1 for wl_region / wl_callback / create_immed wl_buffer | P | s/surface.rs:286, 360; s/dmabuf.rs:299 | take the parent's version; no observable difference |
| 3.1.v | extra globals not in Classic: banner_present, wp_fifo, wp_commit_timing, zxdg_output v3, fractional_scale, wl_fixes, cursor_shape, pointer_warp, single_pixel_buffer, alpha_modifier, content_type | D | s/bpresent.rs:77; s/timing.rs:44-50; s/output.rs:23-27; s/compat.rs:27-34; c/cfg.rs:72-91 | all on by default, no app off switch (risk 3); cursor_shape = risk 4 |
| 3.1.w | creation order | D | s/mod.rs:494-507 | only the registry order changes |

### 2.2 Client bookkeeping (§3.2)
| ID | item | st | evidence |
|---|---|---|---|
| 3.2.a | pid, argv[0] basename, gamescope pacing, connect/disconnect logs | I | s/mod.rs:378-414 |
| 3.2.b | color client_gone on disconnect | I | s/mod.rs:410 |
| 3.2.c | asked_feedback / dmabuf_buffers / shm_frames / declares_opaque / opengl line | I | s/dmabuf.rs:218-220, 258-260; s/surface.rs:376-378, 695-699; s/mod.rs:366-374 |

### 2.3 wl_surface (§3.3)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 3.3.a | attach pending, x,y ignored | I | s/surface.rs:353-358, 1108-1116 | |
| 3.3.b | damage/transform/scale/offset/input_region no-ops | I | s/surface.rs:381 | |
| 3.3.c | frame callback fired at scene submit + pace_without_output | I | s/surface.rs:359-364, 612-620, 990-995; s/scene.rs:373-386, 649-653 | |
| 3.3.d | opaque region as one exact rect at commit | I | s/surface.rs:308-339, 365-379, 914-917 | |
| 3.3.e | commit steps 1-11 | I | s/surface.rs:900-1027 | adds a FIFO hold before (s/surface.rs:893-898) and a commit latch after (s/scene.rs:403-420) |
| 3.3.f | subsurface sync not cached; positions wait for parent | I | s/surface.rs:980-989, 622-633 | |
| 3.3.g | surface destroy | P | s/surface.rs:1029-1086; s/seat.rs:386-442 | frame callbacks dropped as handles only (s/surface.rs:1076), never destroyed; they leak until the client exits |
| 3.3.h | take_dmabuf (import once, AHB vs dmabuf, probe, import_failed line, alpha) | I | s/surface.rs:703-743, 755 | text identical |
| 3.3.i | drop_dmabuf order | I | s/surface.rs:575-603 | |
| 3.3.j | refcount; a destroyed wl_buffer keeps its image to the next commit | I | s/surface.rs:207-209, 510-534, 1108-1129, 1135-1159 | |

### 2.4 Subcompositor, viewporter, xdg-shell (§3.4-3.7)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 3.4.a | get_subsurface (role, sync, on top, bad parent ignored) | I | s/surface.rs:1267-1292 | |
| 3.4.b | set_position / place_above / below; depth 8 | I | s/surface.rs:1294-1347; s/scene.rs:137-157 | |
| 3.4.c | set_sync/desync flag only; destroy → paced drop | I | s/surface.rs:1349-1377 | |
| 3.5.a-c | source/destination at commit; destroy unsets; size rule | I | s/surface.rs:177-185, 904-913, 1400-1430 | |
| 3.6.a | positioner, get_xdg_surface, pong no-op, never pings | I | s/xdg.rs:322-338 | |
| 3.6.b | toplevel configure at once 0x0, ACTIVATED (+FULLSCREEN) | I | s/xdg.rs:183-194, 385-395 | |
| 3.6.c | set/unset_fullscreen re-configure on change | I | s/xdg.rs:466-481 | |
| 3.6.d | other requests no-op; no close/bounds/wm_capabilities | P | s/xdg.rs:461-465, 482 | at the default v6, xdg-shell v5+ requires `wm_capabilities` before the first configure; never sent (Wine binds v2: unaffected) |
| 3.6.e | map on first content, unmap on NULL, z-order, focus | I | s/surface.rs:1015-1020; s/xdg.rs:129-179 | |
| 3.6.f | window geometry at commit (popups only) | I | s/xdg.rs:89-97, 418-426; s/surface.rs:1006-1010 | |
| 3.6.g-h | positioner INVALID_INPUT; placement/flip/slide | I | s/xdg.rs:211-252, 340-377 | |
| 3.6.i-m | get_popup, reposition, grab no-op, popup_done on parent gone, stacking/no keyboard focus | I | s/xdg.rs:53-87, 267-305, 396-417, 511-527; s/seat.rs:635-642 | |
| 3.7.a | banner_desktop summary | I | s/desktop.rs:21-85 | not device-tested |

### 2.5 Seat, dmabuf, presentation, output, constraints (§3.8-3.12)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 3.8.a | caps P\|K\|T; name "bannerlator-seat" | I | s/seat.rs:289-297 | |
| 3.8.b | ≤32 objects each; every object gets events | I | s/seat.rs:302-335, 1150-1164, 1343-1351 | |
| 3.8.c | keymap.xkb, "keymap open failed", repeat 25/500, focus_topmost | I | s/seat.rs:308-329 | |
| 3.8.d | enter + modifiers, Caps lock | I | s/seat.rs:558-622, 1340-1351 | |
| 3.8.e | set_cursor → snapshot only | I | s/seat.rs:221-263, 343-359 | cursor-shape: risk 4 |
| 3.8.f | release; no axis_source/stop; no touch shape | I | s/seat.rs:1264-1274, 1301-1311 | |
| 3.9.a | lazy format table, LINEAR + ≤2 + INVALID, UBWC skip | I | s/dmabuf.rs:76-107, 194-196 | |
| 3.9.b | formats / no-qcom / 10-bit lines | I | s/dmabuf.rs:108-119 | identical text |
| 3.9.c | sealed memfd feedback, main device, one tranche | I | s/dmabuf.rs:55-70, 125-189, 227-233 | |
| 3.9.d | bind: v≥4 nothing; v1-3 formats (+v3 modifiers) | I | s/dmabuf.rs:191-209 | |
| 3.9.e | params ≤4 planes, created/failed, create_immed, plane-0 modifier | I | s/dmabuf.rs:252-306 | |
| 3.10.a-c | MONOTONIC; pending → current; discarded; nominal refresh, seq 0, VSYNC | I | s/output.rs:58-74; s/surface.rs:56-62, 922-927; c/cfg.rs:52-58 | |
| 3.10.d | presented time = GPU retire (copy) / submit (layer) | D | s/scene.rs:673-682; s/ahb.rs:225-236; s/surface.rs:1162-1173, 1204-1241 | present-fence or display_timing time, 250 ms estimate if none (risk 9); `BANNER_WLRS_PRESENT_TIME=0` = Classic, but unreachable |
| 3.10.e | undrawn surfaces → discarded | I | s/scene.rs:641-647 | |
| 3.11.a-c | geometry/mode/name/description/scale/done once per bind; release | I | s/output.rs:36-56 | |
| 3.12.a | one active constraint, ALREADY_CONSTRAINED, oneshot | I | s/seat.rs:852-856, 966-980 | |
| 3.12.b | activates at creation; persistent re-activates on enter | I | s/seat.rs:844-900, 1003 | |
| 3.12.c | lock → relative deltas, hint at commit, unlock at hint, lock set_region ignored | I | s/seat.rs:828-833, 924-939, 1012-1019, 1097-1154 | not device-tested |
| 3.12.d | confine clamp, region at commit | I | s/seat.rs:788-806, 940-949, 1025-1033 | |
| 3.12.e-f | pointer-lock upcall; relative_motion + logs | I | s/seat.rs:772-779, 839-840, 877-883, 1002, 1039-1074 | |

### 2.6 R0 extension globals
| ID | item | st | evidence |
|---|---|---|---|
| R0.a | extension globals + conditions | I | see 3.1.i, 3.1.m-s |
| R0.b | ext → ahb → color; HDR gate before the first dmabuf bind | I | s/mod.rs:503-507; s/dmabuf.rs:78 |
| R0.c | requests above the bound version refused | I | wayland-backend 0.3.17 rs/server_impl/client.rs:580 |

### 2.7 R1 colour management (not device-tested)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| R1.1.a-e | 5 gate checks in order | I | s/color.rs:1209-1224, 1235-1236 | texts identical |
| R1.1.f-g | asked/disp texts; closed: CLOSED/DXVK/verdict/one off line | I | s/color.rs:1194-1208, 1238-1253 | |
| R1.1.h | open: global v1, gate=1, logs | I | s/color.rs:1254-1267 | no failure branch (create_global cannot fail) |
| R1.1.i-j | decided once; inputs from JNI only; highest_ratio starts -1 | I | s/color.rs:232-240, 257-292 | |
| R1.2.a-k | manager v1, bind events in order + done, one log per client, get_output, get_surface_feedback, ICC/scRGB → unsupported, parametric creator | I | s/color.rs:1254, 1281-1327 | |
| R1.3.a-o | params (PQ, BT.2020, luminances, mastering, cll/fall), incomplete_set, identity counter, dataspace, metadata rules, description text, ready inside create, logs | I | s/color.rs:229, 242-249, 921-980, 1433-1498 | HLG only via banner_present set_color (s/color.rs:1103-1107) |
| R1.4.a-c | refcounted description, no_information, info events | I | s/color.rs:892-901, 1506-1521 | |
| R1.5.a-g | per-surface object: takeover, set/unset, destroy, wl_surface gone, commit applies, color_of | I | s/color.rs:1040-1082, 1185-1188, 1302-1384 | a FIFO-held commit does not snapshot colour state (s/surface.rs:838-851) |
| R1.6.a-d | output / preferred descriptions, ref 203, display caps from JNI | I | s/color.rs:268-292, 990-1006, 1387-1405; c/jni.rs:551-556 | |
| R1.7.a-e | immutable colour record, accessor, apply_colour on change + headroom, hdr_plan, frame_shown/copied | I | c/color_types.rs; s/ahb.rs:216-218; s/scene.rs:75-90, 235-302, 365-371, 506-508, 565-566; p/layer.rs:411-480, 832, 1045, 1162 | |
| R1.8.a-d | PQ volume, ref 203, SDR white, headroom rules, timers | I | s/color.rs:227, 352-397, 584-593, 617-704, 788-798, 929, 997, 1002 | |
| R1.9.a-v | all 22 exported functions | I | s/color.rs:68-886, 1174-1182, 436-527; s/mod.rs:362; p/vk.rs:166 | |
| R1.10 | HDR JNI natives | I | c/jni.rs:546-621 | |

### 2.8 R2 clipboard, R3 text input, R4 icon, R5 banner_ext (not device-tested)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| R2.1.a-d | 3 globals, versions, one shared selection | I | s/clipboard.rs:62-106, 141-145, 682-815 | |
| R2.2.a-c | state, limits, text MIME order | I | s/clipboard.rs:32-40, 121-139, 153-156 | |
| R2.3.a-v | all 22 request handlers | I | s/clipboard.rs:448-548, 689-870 | |
| R2.4.a-f | send selection, broadcast, new device, keyboard focus, kb_client, stale offer fd closed | I | s/clipboard.rs:340-444, 476-482; s/seat.rs:619-621 | kb_client cleared on disconnect (resolves R7.4) |
| R2.5.a-c | guest → Android: read, 64 KiB loop, upcall, timeout | I | s/clipboard.rs:264-335, 657-665; c/jni.rs:291-304 | |
| R2.6.a-f | Android → guest: queue, pending, receive, host text, writer, waiter timeout | I | c/jni.rs:658-664; s/clipboard.rs:180-253, 339-363, 565-631, 672-675 | |
| R2.7 | same gaps as Classic (no DnD, primary, size cap) | I | c/jni.rs:185-197 | |
| R3.1 | v1 global, enter at once | I | s/text_input.rs:51-53, 251-270 | |
| R3.2.a-h | all requests | I | s/text_input.rs:283-336 | hint/purpose stored, never read (STUB, same as Classic) |
| R3.3.a-d | IME target, ime_click, refocus, surface_gone | I | s/seat.rs:433, 666, 1165-1171, 1356-1366; s/xdg.rs:174-177; s/text_input.rs:116-156 | |
| R3.3.e | `banner_text_input_active` | M | — | dead in Classic (no caller); no impact |
| R3.4 | tell_app + onTextInput | I | s/text_input.rs:72-102; c/jni.rs:93, 310-312 | |
| R3.5.a-e | commit, preedit, delete, serial rule | I | s/text_input.rs:181-241; c/jni.rs:666-679 | |
| R4.a-c | v1 global, done at bind, requests no-op | I | s/compat.rs:26, 48-63 | deliberate stub as Classic |
| R5.a-g | hooks, helpers, banner_log format, upcalls, attach once, queued app calls, FIFO + one wake byte | I | s/mod.rs:174-216, 503-505; c/slog.rs:13, 55-74; c/jni.rs:67-100, 209-249, 449-456; c/host.rs:26-79 | |
| R5.h | wake pipe failure path | P | c/host.rs:89-107; s/mod.rs:509-515 | Rust logs "input pipe creation failed" and the compositor exits; Classic logged "host queue pipe failed" and ran without the queue |
| R5.i-j | init order; dispatch + flush | I | s/mod.rs:264-298, 503-505, 593 | |

### 2.9 R6 banner_desktop_v1 + banner_ahb_v1 XML (desktop mode not device-tested)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| R6.1 | desktop XML | I | proto/protocols/banner-desktop-v1.xml | `diff` vs Classic: identical |
| R6.2.a-b | v2 global, destroy | I | s/desktop.rs:12-19 | |
| R6.2.c | set_desktop + fallback + effects on scene/input | I | s/desktop.rs:24-34; s/surface.rs:1035-1046; s/scene.rs:449-453; s/seat.rs:624-648, 1115, 1217, 1326, 1362 | |
| R6.2.d-f | set_window, set_zorder, set_api (15 bytes, mirrored, HUD) | I | s/desktop.rs:35-82; s/scene.rs:458-460; s/xdg.rs:114-127 | |
| R6.3 | ahb XML | I | proto/protocols/banner-ahb-v1.xml | identical |

### 2.10 P7 AHB swapchain, server side of banner_ahb_v1 (Classic adapter / Wayland Turnip path; not device-tested on Rust)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P7.1 | protocol code | I | proto/src/lib.rs:21-23 | |
| P7.2.a | record fields | I, **STUB** | s/ahb.rs:30-48 | stride/image_count/modifier/client never read |
| P7.2.b-d | slot, lists, ioctl numbers | I | s/ahb.rs:20-28, 56-75, 161-163; s/surface.rs:210 | |
| P7.3.a-c | conditional global, bind (mode, one log per client), destroy | I | s/ahb.rs:85-96, 433-451 | |
| P7.3.d-e | attach steps 1-6; fence request | I | s/ahb.rs:385-406, 457-511 | texts identical |
| P7.3.f | present steps 1-6 | I | s/ahb.rs:188-260 | adds the banner_present acquire fence; export success with no fence skips Classic's 100 ms CPU wait |
| P7.4.a-i | deferred release (host queue), import/wait, readable fence, paced send, free, resource/surface gone | I | s/ahb.rs:263-383; s/mod.rs:299-306; p/layer.rs:259 | banner_present + fence bypasses pacing (risk 1) |
| P7.5 | fence stats | I | s/ahb.rs:144-147; s/mod.rs:333, 344 | |
| P7.6 | set_mode steps 1-7, launch value, JNI seed | I | s/ahb.rs:94-138; c/jni.rs:449-456 | "told" count also includes retired banner_present chains (s/bpresent.rs:88-100) |

### 2.11 R7.1 env, R7.2 log lines, R7.3 quirks, R7.4 unclear
All `banner_log` format strings of the four Classic module files were compared piece by piece with the Rust sources by script.

| ID | item | st | evidence | note |
|---|---|---|---|---|
| R7.1.a | no getenv in modules; HDR via JNI | I | s/color.rs:1064, 1203, 1209 | new BANNER_WLRS_* read once (c/cfg.rs:93-131) decide which globals exist |
| R7.2.a-p | colour lines | I | s/color.rs:287-1312 | identical |
| R7.2.q | :1279 "global creation failed" | M | — | cannot happen |
| R7.2.r-s | :1286-:1297 + composed texts | I | s/color.rs:304-560, 969-980, 1257-1266 | |
| R7.2.t | clipboard, 16 lines | I | s/clipboard.rs:269-721 | |
| R7.2.u | text input, 6 lines | I | s/text_input.rs:88-240 | |
| R7.2.v | banner_ext "host queue pipe failed" | P | s/mod.rs:513 | text differs |
| R7.2.w | desktop, 5 lines | I | s/desktop.rs:32, 40, 78; s/surface.rs:1041, 1044 | |
| R7.2.x | ahb lines | I | s/ahb.rs:87-509 | |
| R7.2.y | ahb "release pipe / global creation failed" | M | — | cannot happen |
| R7.3.c1-c14 | colour quirks | I | s/color.rs:5-9, 325, 639-665, 987-1006, 1254, 1281-1312, 1441, 1521; s/mod.rs:295-298, 506-507 | |
| R7.3.q1-q10 | clipboard quirks | I | s/clipboard.rs:40, 242-253, 325, 349-357, 377-380, 510, 565-631, 789-856; c/jni.rs:185-197 | |
| R7.3.t1-t8 | text-input quirks | I | s/text_input.rs:116-241, 303; s/seat.rs:682-694, 1165-1171 | |
| R7.3.i1 | icon: done at bind, no icon_size | I | s/compat.rs:48-53 | |
| R7.3.d1-d3 | desktop quirks | I | s/surface.rs:622-633, 1035-1046; s/desktop.rs:27-29, 71-76 | |
| R7.4.a | native pending path, no echo guard | I | s/clipboard.rs:619-631 | as Classic |
| R7.4.b | kb_client never cleared | I | s/clipboard.rs:440-444 | resolved |

Section counts: I 323, P 6, D 5, M 3 (337).

---

## 3. §4 present path, P1-P6, P8, P9, P10, P11

### 3.1 §4.1-4.3 when a scene is drawn, scene building, frames in flight
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 4.1.a | on_vsync: tick count, refresh EMA (3-40 ms, 7/8), retire, window request, effects sync, render if dirty | I | s/mod.rs:236-262 | also drives banner_present + FIFO timing |
| 4.1.b | dirty flag + 100 ms / 8 ms fallback timer | I | s/mod.rs:212-225, 578-582 | extra DISPLAY_UP guard |
| 4.1.c | no window → pace_without_output + 16 ms timer | I | s/scene.rs:373-395, 655-658 | does not clear FIFO barriers or latch banner_present FIFO (risk 9) |
| 4.1.d | 10 s stats timer | I | s/mod.rs:310-376 | |
| 4.2.1-4 | retire first; scene size + desktop log; draw list/clip/translucency; fx_on / framegen read | I | s/scene.rs:27-48, 60-157, 425-471 | occlusion skip added (s/scene.rs:161-183; design #8) |
| 4.2.5 | HDR route plan, peak nits, route + precedence logs | I | s/scene.rs:246-363, 472-512 | not device-tested |
| 4.2.6a-b | layer_candidate (top two, not with FG); block reasons + 4 log lines | I | s/scene.rs:185-202, 514-535 | |
| 4.2.6c | layer surface fallback (AHB-only / unimported HDR) | P | s/scene.rs:204-233, 536-547 | `hdr_unimported` stores `dl.len()` before the occlusion skip (s/scene.rs:89) but compares after (467, 541): unimported-HDR fullscreen case missed when a draw was skipped |
| 4.2.6d-e | layer order AHB → pass/blit → overlay/hide → base black; else copy path | I | s/scene.rs:548-614 | feedback moved to the transaction (design #4) |
| 4.2.7 | post-scene: frame_register, feedback, callbacks, retire | D | s/scene.rs:619-659 | layer copies are ring frames; client buffers held to GPU retire (p/copy.rs:1552-1554) |
| 4.3.a | retired → presented/reading/deferred release/late > 1.5×refresh | I | s/surface.rs:1135-1195; p/copy.rs:357-381 | |
| 4.3.b | oldest frame fence watched as sync_file | I | p/mod.rs:236-250; s/mod.rs:565, 600-608 | |
| 4.3.c | release_buffer: immediate / gamescope pacing / limiter cadence / 0.3 ms batch / destroy removes pending | **P** | s/surface.rs:415-496, 1117 | **limiter bypassed for banner_present releases with a fence and for mailbox discards** (s/ahb.rs:292-298 → 340-344; s/bpresent.rs:229-241) = risk 1; interval snapped to refresh periods (design #7) |

### 3.2 P1 module API
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P1.1.a-h | public types (scale/align, modifiers, image, draw, perf, hdr frame, layer id z = id+1, external types) | I | c/cfg.rs:22-23; p/mod.rs:21-88; p/image.rs:10-27; p/layer.rs:17-18, 266; fx/hdr.rs:22; c/color_types.rs | |
| P1.2.1-15 | set_driver, set_window, apply_window_request, has_window, device_lost, set_scale_mode, output_to_scene, output_size, gpu_name, ready, modifier_name, dmabuf_modifiers, image_from_dmabuf, image_is_dmabuf, gralloc_import | I | c/jni.rs:353-357, 498-502; c/cfg.rs:36-41; p/mod.rs:98-112, 174-209; p/copy.rs:487-518, 716, 753-759; p/vk.rs:123; p/image.rs:69, 122-271 | |
| P1.2.16 | import_ahb | D | p/image.rs:282-300 | Vulkan AHB import whenever the extension exists (Turnip too) |
| P1.2.17-28 | shm create/upload/size/destroy/in_flight; render/_hdr/_plain/base_black; perf_take; async copy | I | p/image.rs:62-103, 379, 437; p/copy.rs:1177-1526; p/mod.rs:211-215; p/vk.rs:359 | |
| P1.2.29 | last_frame_seq | D | p/mod.rs:253-259 | includes layer copies; reset every scene |
| P1.2.30-33 | retire_frames, frame_wait_fd, can_wait_sync_fd, reset_first_frame | I | p/copy.rs:384-400, 1534; p/mod.rs:236-250; c/jni.rs:445 | |
| P1.2.34 | surface_rotation_degrees | **P** | p/copy.rs:706-714 | -1 whenever there is no swapchain; Classic kept the last value (risk 6) |
| P1.2.35-39 | vkp_window, signal_first_frame, update_map, map_draw, map_rect | I | p/mod.rs:112, 313-317; p/copy.rs:775-808 | |
| P1.2.40-41 | blit_image; pass_begin/_hdr/copy_to/abort | D | p/copy.rs:1555-1636, 1663-1717 | ring slot, async, GPU fence to SurfaceFlinger (design #3); one call with a destination callback |
| P1.2.42-44 | banner_log, session log dir, outgoing calls | I | c/slog.rs:61; c/jni.rs:371; s/surface.rs:1162 | |
| P1.3.a-e | sc_layer available / probe_dmabuf_fd / can_tag_hdr / hdr_symbols / set_frame_rate | I | p/layer.rs:39-96, 1248; s/surface.rs:732-734 | |
| P1.3.f-i | present blit / pass / hdr scene / ahb | I | p/layer.rs:751-835, 1019-1189 | adds back-pressure + frame timeline |
| P1.3.j | overlay_affordable | P | p/layer.rs:1193-1215 | wrong after teardown (P1.2.34) |
| P1.3.k-m | present_overlay / hide / hide_overlay | I | p/layer.rs:602-625, 1218-1244 | |
| P1.3.n | window_gone | P | p/layer.rs:627-650 | waits for PENDING_CB, but slot frees arrive as host messages handled after it returns (p/layer.rs:256-260; s/mod.rs:299-306) |
| P1.3.o-q | frames_take / drops_take / in_flight | I | p/mod.rs:265-280 | |
| P1.4.a-m | ahb_swapchain API | I | s/ahb.rs:85-260, 263-283, 372-383; c/cfg.rs:60-67 | |
| P1.4.n | layer_released | D | s/ahb.rs:286-319 | host queue, no pipe |
| P1.4.o | hooks into compositor.c | I | s/surface.rs; s/mod.rs:475 | |

### 3.3 P2 Vulkan device setup, P3 swapchain
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P2.a-b | lazy dev_init; adrenotools else system libvulkan | I | p/vk.rs:46-51, 72-109, 128-148 | also tries libvulkan.so.1 |
| P2.c | loader-failure log | P | p/vk.rs:152, 158 | logcat only (Classic: session-log `error`) |
| P2.d-f | instance exts + colorspace log, API 1.3, graphics family, memory props | I | p/vk.rs:166-219 | |
| P2.g | optional dma-buf exts + "MISSING" log | P | p/vk.rs:232-241 | MISSING line logcat only |
| P2.h-i | AHB ext only without modifiers; queue_family_foreign only in gralloc branch | D | p/vk.rs:242-245 | enabled whenever listed; `foreign_ext` never read (STUB) |
| P2.j-m | hdr_metadata, sem/fence fd, global priority, queue + retry ladder | I | p/vk.rs:246-322 | |
| P2.n | "vkCreateDevice failed" | P | p/vk.rs:314 | logcat only |
| P2.o-v | AHB props fn, fence/sem fns + perf log, HDR metadata log, cmd pool, 2-slot ring × 4 cmds, async log, binds, black image, FG ready, memory types | I | p/vk.rs:324-409; p/copy.rs:284-311; p/image.rs:242, 336 | |
| P2.w | NEW VK_GOOGLE_display_timing | D | p/vk.rs:254, 368-372 | design #4 |
| P3.a-d | window mailbox, 0.5 s retry gate, surface + present support, caps | I | p/mod.rs:95-106; p/copy.rs:546-598, 677 | |
| P3.e-g | format list + HDR logging; SDR = fmts[0]; HDR10 pick order | I | p/copy.rs:603-638, 681-683 | |
| P3.h-m | extent fallback, min+1+extra, IDENTITY, FIFO, HDR10-refused → SDR rebuild, "screen output" log | I | p/copy.rs:639-676 | |
| P3.n-q | teardown, 11 recreate triggers, who builds, HDR metadata on the swapchain | I | p/copy.rs:506-544, 689-704, 780, 1063-1066, 1090-1161, 1186-1217, 1376-1384, 1451-1460, 1589; p/vk.rs:425-431 | |

### 3.4 P4 per-frame flow
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P4.2.1-11 | guards, rebuild triggers, frame_take, acquire, map, decide, record, barriers, clear/bars, draws, direct end | I | p/copy.rs:839-881, 1002-1020, 1179-1318 | |
| P4.2.12 | effects/FG on the pass | P | p/copy.rs:1022-1028, 1265-1291 | `set_formats` + record run on every pass frame (FG-only and HDR-only too); Classic only when effects are on (quirk VP:2082-2083); FG-first order new (design #14, unreachable) |
| P4.2.13-15 | end, submit/present loop, early-end empty submit | I | p/copy.rs:1321-1419 | |
| P4.2.16 | wait policy | D | p/copy.rs:1422-1434 | pass frames not waited (risk 5) |
| P4.2.17-21 | register, errors, base_black flag, first frame, hdr_how | I | p/copy.rs:1434-1466 | |
| P4.3 | scene → output mapping (ViewTransformation) | I | p/copy.rs:229-263, 720-772 | |
| P4.4 | acquire | I | p/copy.rs:1061-1109 | log index always 0 (STUB) |
| P4.5-4.7 | screen blit, black image + bars, compose_hdr | I | p/copy.rs:812-835, 961-989, 1033-1059; p/vk.rs:438-485; fx/hdr.rs:312 | |
| P4.8.a | ring layout | I | p/copy.rs:153-186 | |
| P4.8.b | frame_take | P | p/copy.rs:402-429 | gives up after 5 × 1 s and retires a slot that may still be on the GPU; Classic waited without limit |
| P4.8.c-g | frame_done (no 0 ms fence wait), submitted, retire oldest first, retire, wait fd | I | p/copy.rs:336-482; p/mod.rs:236-250 | |
| P4.8.h | pass frames always waited | D | see P4.2.16 | |
| P4.8.i | blend pass in-flight count | I | fx/lib.rs:187-191 | |
| P4.9.a-d | base/plain frame, first frame, device_lost, perf counters | I | p/copy.rs:1463, 1507-1526; p/layer.rs:827, 1047, 1095, 1184; p/vk.rs:412-436 | device-lost recovery not device-tested |
| P4.10 | vkp_blit_image | D | p/copy.rs:1555-1583, 1663-1717 | async |
| P4.10b | take_wait_fd | I | p/copy.rs:1531-1550 | |
| P4.11.a | pass_begin | D | p/copy.rs:1587-1622 | merged into layer_pass |
| P4.11.b-c | pass_copy_to (NEAREST same size / LINEAR else), abort | I | p/copy.rs:1613-1635 | |

### 3.5 P5 buffer import
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P5.0 | drm_to_vk | I | p/image.rs:31-39 | |
| P5.1 | dma-buf import + modifier_importable | I | p/image.rs:105-118, 185-271 | dup with CLOEXEC |
| P5.2 | modifier list + format table (UBWC filter, INVALID last) | I | p/image.rs:122-166; s/dmabuf.rs:31, 76-123 | |
| P5.3 | AHB import | D | p/image.rs:282-369 | any driver with the extension; client gate keeps the Classic rule (s/surface.rs:718-723); proven by the HZD copy path on Turnip |
| P5.4-5.5 | shm images; lifetime/destroy rules | I | p/image.rs:74-103, 371-453; p/copy.rs:532-536, 891-894; s/surface.rs:510-528 | shm-sampled cache re-queried per image (harmless) |

### 3.6 P6 SurfaceControl layer
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P6.1 | API loading | P | p/layer.rs:39-55; c/ndk.rs:86-124 | no "dlopen(libandroid.so) failed" line |
| P6.2-6.3 | data structures; every ASurfaceControl / transaction call | I | p/layer.rs:132-271, 280-1016 | adds setFrameTimeline (739), setEnableBackPressure (800), present fence + latch time (239-250) |
| P6.4.a,b,d,f,h | tier ladder, Qualcomm-driver path, tier fallback, take_free_slot, drain | I | p/layer.rs:627-650, 837-948 | |
| P6.4.c | Turnip handle sniff | P | p/layer.rs:113, 878-888 | handle without 'gmsm' treated as LINEAR at UBWC/plain tiers instead of jumping to the CPU-bit tier; import via AHB ext, not the dma-buf test-create |
| P6.4.e | pool layout log | P | p/layer.rs:900-905 | "(gralloc handle N fds / N ints)" missing |
| P6.4.g | release fence pending + no semaphore-fd support | P | p/copy.rs:1549; p/layer.rs:1038-1041 | on the 100 ms timeout the fence is closed and the whole scene falls to the copy path instead of dropping one frame; the slot can be reused while still on screen |
| P6.5.a-i | geometry, ensure_sc, present_slot, 5 present fns, "0 = shown or dropped", log_drop | I | p/layer.rs:482-527, 727-1244, 950-961 | pool word "UBWC/linear" from the requested tier |
| P6.6.a-e,g | blank buffer, hide_layer, retire_sc, hide, hide_overlay, recovery swap | I | p/layer.rs:315-334, 529-625, 654-682 | |
| P6.6.f | window_gone | P | p/layer.rs:627-650 | see P1.3.n |
| P6.7.a,b,e | pool frames have no acquire fence; completion on binder thread; client buffers not held | D | p/copy.rs:1698-1716; p/layer.rs:218-261, 687-714 | GPU fence; posted; held to copy retire. With gpu-fences on and a driver that cannot export, SurfaceFlinger gets no acquire fence for an in-flight copy (possible tearing) |
| P6.7.c-d | add_complete; fences consumed on reuse | I | p/layer.rs:336-346, 931-934 | |
| P6.8.a,b,d,e | geometry, frame-rate vote, headroom, coverage text | I | p/layer.rs:361-409, 451-480 | |
| P6.8.c | apply_colour log | P | p/layer.rs:442-447 | no ", covers N% …" |
| P6.9 | overlay gate | P | p/layer.rs:1193-1215; p/copy.rs:706-714 | risk 6 |
| P6.10 | counters | I | p/mod.rs:265-280 | |

### 3.7 P8 NDK / platform APIs
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P8.a-u | ANativeWindow*, vkCreateAndroidSurface, AHB props/import/allocate/lock/describe/release/recv, getNativeHandle dlsym, NOLOAD dlopen, AHB constants, ARect, sync-file ioctls, poll, F_DUPFD, usleep, clock, mutexes, atomics, logcat, adrenotools (27) | I | c/ndk.rs:64-124; cm/ahb.rs:25-123; cm/dl.rs:7-18; cm/fence.rs:70-132; p/layer.rs:85; s/ahb.rs:27-28 | |
| P8.v | dlerror | M | — | no failure reason logged |
| P8.w-y | release pipe; libwayland-server; "no getenv/property" | D | c/host.rs:89-92; pure-Rust wayland-server; p/mod.rs:169; c/cfg.rs:109-131 | |
| P8.1.a-p | fromSurface, JNI, thread name + nice, XDG setenv, credentials + cmdline, memfd + seals, /dev/dri stat, mkfifo, keymap, session log, upscale.shaders prop, adrenotools/probe, dladdr, probe ioctls (16) | I | c/jni.rs:323-384; c/lib.rs:30-44; s/mod.rs:379-381; s/dmabuf.rs:59, 144-160; c/input.rs:19; s/seat.rs:314; c/slog.rs:115-167; fx/effects.rs:239; c/probe.rs:42-44, 219-222 | |
| P8.1.q | timerfd | D | c/reactor.rs:90-121 | poll() |
| P8.1.r | AThermal governor | D | fg/lib.rs:112 | not ported (off in Classic too) |
| P8.1.s | `debug.winnative.wfg.engine` / WFG_* | I | ../winlator/wfg/vkr_dis.c:1680-1717, compiled by framegen/build.rs:119-138 | corrected: the vendored C reads them |

### 3.8 P9 env, properties, tunables
| ID | item | st | evidence | note |
|---|---|---|---|---|
| P9.a | ASYNC_COPY, ZERO_COPY, ZC_CLIENT_FENCE, UBWC, HDR request, scale mode, layer frame rate (7) | I | c/jni.rs:449-502; p/vk.rs:166, 359; s/ahb.rs:500; s/dmabuf.rs:77 | |
| P9.b | BANNER_WLRS_* (18) new tunables | P, **STUB** | c/cfg.rs:109-131 | read from the app process; Java never exports them (risk 3) |
| P9.c | BWL_TEST_FAKE_OUTPUT | D | p/mod.rs:169 | test switch on the production path |
| P9.d | constants (36) | I (31) / D (5) | p/copy.rs:17-21; p/layer.rs:19-29, 266, 855-905; p/vk.rs:180, 197-200, 268; s/ahb.rs:90 | |
| P9.e | slot wait without limit | P | p/copy.rs:416 | 5 s cap |
| P9.f | sync/pass wait without limit; layer blit/pass 1 s wait; image list growth; release-queue capacity | D | p/copy.rs:1426, 1700-1713 | pass frames not waited; 1 s wait only with gpu-fences off; Vec / host queue |
| P9.g | statics (api.state, alloc_tier, HDR pool format, overlay_declined, one-time flags, formats_said, hdr_unavailable reset) | I | p/layer.rs:40, 154, 191-199; p/copy.rs:180, 515 | |

### 3.9 P10 log lines
| Group | I | P | M | D | detail |
|---|---:|---:|---:|---:|---|
| vk_present.c (74 + vk_result_name) | 57 | 15 | 3 | 0 | P = logcat only, not the session log: VP:440, 476, 482, 494, 521, 594, 655, 788, 792, 810, 898, 1423, 1432, 2146 (p/vk.rs:152-355, 397; p/copy.rs:582-668, 908, 1380); VP:1767 index printed as 0. M = VP:812 (folded into "lists no formats"), VP:2530 + VP:2535 (layer pass reuses "layer: blit …" text, device-lost location says "layer blit") |
| sc_layer.c (37) | 28 | 7 | 2 | 0 | M = SC:103 (dlopen line), SC:431 (Qualcomm-driver import failure prints the Turnip text, p/layer.rs:890). P = SC:447, 472 (fd/int counts dropped, p/layer.rs:883, 902), SC:703 (no coverage), SC:916, 940, 986, 992 ("UBWC/linear" from the tier, p/layer.rs:1050, 1098, 1167) |
| ahb_swapchain.c (17) | 15 | 0 | 0 | 2 | D = AS:489, 495 (no pipe; global cannot fail) |
| JNI:103 "first client frame presented" | 1 | 0 | 0 | 0 | c/jni.rs:264 |
| who greps (5) | 5 | 0 | 0 | 0 | no code parses these lines; file name kept (c/slog.rs:118); drawer numbers via JNI; every line quoted by WAYLAND_RUNTIME.md, ZERO_COPY_SPIKE.md, HDR-test-r1/r2 still emitted (the "UBWC pool" word now reflects the requested tier) |

### 3.10 P11 quirks
| File | I | P | D | detail |
|---|---:|---:|---:|---|
| vk_present.c (53) | 48 | 1 | 4 | D: #9 display_timing requested every session (p/vk.rs:254), #14 pass frames async, #18 no out-of-memory "image not held" path, #36 queue_family_foreign with the AHB ext. P: #38 set_formats unconditional (p/copy.rs:1026). Kept: semaphore recreate (p/copy.rs:315-327), never a 0 ms fence wait (p/copy.rs:350), layers retired before the swapchain (p/copy.rs:506-507), IDENTITY + no rebuild on SUBOPTIMAL (p/copy.rs:648, 1111), empty fence submit (p/copy.rs:1414-1419), base black after layers (s/scene.rs:597) |
| sc_layer.c (31) | 23 | 5 | 3 | P: #12 unreadable handle, #14 fence put-back, #19 coverage in the dataspace line, #22 rule 1 uses -1 rotation, #31 drain vs posted callbacks. D: #13 AHB import, #24 GPU acquire fence, #25 callback allocation cannot fail |
| ahb_swapchain.c (13) | 12 | 0 | 1 | D: AS:195 host queue (s/ahb.rs:85-519) |

Section counts: I 471, P 48, M 6, D 37 (562).

---

## 4. E1-E6, E2, E5: effects, HDR compose, frame generation (none device-tested)

**How settings reach the screen:**
- The JNI setters (c/jni.rs:626-653) write `EffectsControl::global()`. The `Fx` in p/vk.rs:389-391 reads the same global.
- The chain runs in `record_pass` (p/copy.rs:995-1029). The copy path uses it (`render`, p/copy.rs:1265-1291), and so do the
  layer passes (p/copy.rs:1587-1636, layer_present_pass and HDR route 1).
- The FG setters go through c/hooks.rs:21-32 into `bwl_framegen::controls`. The engine is made in p/vk.rs:269-307, 373-377
  and runs in p/fg.rs:72-80 from p/copy.rs:1284.

**What forces the compositor pass** (all as Classic):
- FG never uses the layer path (s/scene.rs:521, log at :534-541).
- Effects with a window above the game send the whole scene to the copy path (s/scene.rs:523-527).
- Effects with the game alone are copied into the layer's own buffer (s/scene.rs:559-563).
- The commit latch is skipped while effects or FG are on (s/scene.rs:408).
- HDR route 3 forces effects and FG off (s/scene.rs:477-480).

**The real engines are built into the Android library** (the `framegen` feature is on by default; CI builds it at
.github/workflows/_build.yml:715).

### 4.1 E1 effects chain
| ID | item | st | evidence | note |
|---|---|---|---|---|
| E1.1.a | bind_device | I | p/vk.rs:389-391; fx/effects.rs:545 | nothing built until the first active frame |
| E1.1.b | sync + vsync dirty | I | fx/effects.rs:574-583; s/mod.rs:252 | |
| E1.1.c | active | I | fx/effects.rs:587; fx/settings.rs:137; p/copy.rs:1222; s/scene.rs:470 | |
| E1.1.d | blit_filter (Nearest on the direct path) | I | fx/effects.rs:593; p/copy.rs:1224 | |
| E1.1.e | run hook | I | fx/effects.rs:784-810; p/copy.rs:1027, 1169 | |
| E1.1.f | destroy | I | fx/effects.rs:1107 (Drop) | never called, process-lifetime device, as Classic |
| E1.1.g | set_formats | I | fx/effects.rs:615-633; p/copy.rs:1026 | every pass, see E1.9.g |
| E1.1.h-o | 7 setters with clamps; JNI names/sigs | I | fx/settings.rs:242-301; c/jni.rs:626-653, 810-816 | |
| E1.2.a-e | struct, defaults, change flag, colour mapping, Look string | I | fx/settings.rs:56-116, 193-239, 278-295, 317-327 | |
| E1.3 | scaling names / spatial / effect_count | I | fx/settings.rs:39-42, 120-134 | |
| E1.4.1-6 | sizes, 4096 clamp, spatial rule, passes, gate, ping-pong | I | fx/effects.rs:73-80, 784-810, 834-866 | |
| E1.4.s1a-e | SGSR / SGSR HQ / NIS + luma; Sharpen RCAS; FSR / FSR Fit EASU→RCAS; resize-only blit; same size | I | fx/effects.rs:886-992 | |
| E1.4.s2 | locked order + extras (NTSC counter &3) | I | fx/effects.rs:994-1030 | |
| E1.4.end | result → TRANSFER_SRC | I | fx/effects.rs:1032-1075 | |
| E1.5.a-b | targets, usage, memory fallback, formats | I | fx/effects.rs:708-745; fx/gpu.rs:419-470 | |
| E1.5.c-d | scene view / no forget hook; no wait on destroy | D | fx/effects.rs:4-13, 636-652, 747-780; fx/lib.rs:21-34 | 16-entry input cache + forget; graveyard + frame clock (design §3) |
| E1.6.a | ready 0/1/-1 | I | fx/effects.rs:676-706 | |
| E1.6.b | render pass dependencies | D | fx/effects.rs:341-357 | also waits for COMPUTE readers |
| E1.6.c | sampler | I | fx/gpu.rs:231-241 | |
| E1.6.d | DSL, 88-byte push range, pool | D | fx/effects.rs:31-34, 359-361 | pool 40 sets (Classic 8) |
| E1.6.e-g | quad pipelines, 14 slots, NIS coefficient UBO | I | fx/gpu.rs:358-416; fx/effects.rs:140-157, 259-334 | |
| E1.6.h-i | pass(), nis3 layout; objects_destroy | D | fx/effects.rs:656-674, 1083-1105 | own pl_nis (allowed by E6-12); graveyard retire |
| E1.7 | half/old rule, shader table | I | fx/effects.rs:240-254, 362-411 | |
| E1.8 | push layouts (sizes asserted) | I | fx/push.rs:17-143, 104-110 | |
| E1.9.a-f | "all off" line, main `effects` line, Vulkan error lines | I | fx/settings.rs:144-177; fx/gpu.rs:443, 460; fx/effects.rs:375, 390 | |
| E1.9.g | "chain now works in %s (%s)" | P | fx/effects.rs:629 | also logged with effects off (format switch to 10-bit / FP16): log noise |
| E1.9.h | "no device for the chain" | D | fx/effects.rs:545 | a chain cannot exist without a device |
| E1.9.i-l | NIS fallback, ready, failed, scene image line | I | fx/effects.rs:368, 687-703; p/copy.rs:949 | |

### 4.2 E3 HDR compose / encode / banner_color / blend
| ID | item | st | evidence | note |
|---|---|---|---|---|
| E3.1.a-e | dataspace constants, BannerColor, PQ/HLG dataspace, HDR path enum, sdr_white 203 | I | c/color_types.rs:4-38; s/color.rs:227, 796, 923-927; p/copy.rs:985 | dead duplicate in fx/color.rs |
| E3.2 | API | I | fx/hdr.rs:21-60, 262, 282-303, 405-453 | |
| E3.3.1-4, o | reject checks, mixed barrier, 128-byte push, pass; all 3 output formats at once | I | fx/hdr.rs:98-114, 142-198, 319-347, 405-450 | |
| E3.3.c | 1 src + 3 dst round-robin caches | D | fx/hdr.rs:9-11, 349-401 | 4 / 8 entries, recycled only when the GPU is done |
| E3.4 | hdr_encode.frag | I | fx/build.rs:36 | same SPIR-V |
| E3.5.a-d | compose_hdr, rect stack + ">6 windows" line, copy path PQ/SDR, layer route 1 | I | p/copy.rs:961-989, 1239, 1266-1272, 1612; fx/hdr.rs:76-96, 305-317; p/layer.rs:1113-1115 | route 1 failure → route 2 (s/scene.rs:486-498) |
| E3.6.a,b,d,e,f,h | blend draw, forget hooks, src_general, geometry, objects, logs | I | fx/blend.rs:44, 130-160, 266-290, 373-412; p/copy.rs:534, 866-881, 893; p/image.rs:92 | |
| E3.6.c,g | begin_frame/set_in_flight; caches | D | fx/blend.rs:18-21, 238, 309-369 | frame clock; src key + format + layout |

### 4.3 E4 frame generation
| ID | item | st | evidence | note |
|---|---|---|---|---|
| E4.1.a-k | kinds/names/defaults, set_engine, armed (+LOGD), cache path, tuning, winfg tuning, problem, caps_reason, stats float[6], stats_take + "generated frames" | I | fg/lib.rs:153-167; fg/controls.rs:15-188; s/mod.rs:315-325 | |
| E4.2 | 8 JNI natives | I | c/jni.rs:684-723, 819-826; c/hooks.rs:21-63 | |
| E4.3.a-g | probe, feature chain, 1.3 instance, priority/LSFG-refused retries, device_ready, caps_ok, device_lost | I | fg/bridge.rs:27-63, 198, 208-243; fg/engine.rs:54-97; p/vk.rs:180, 269-307, 373-377, 418-422 | |
| E4.4.a-e | active, extra_images, format_ok (FP16), note_acquire, run caller | I | fg/bridge.rs:255-283; p/copy.rs:575, 644, 1076-1078, 1186-1192, 1223, 1228-1238, 1274-1288; p/fg.rs:72-80 | |
| E4.4.f | presented after the fence wait | D | p/copy.rs:1431-1433 | right after the presents, no wait in async mode (risk 5) |
| E4.5.1-11, p, l | run steps; generated first, real last; no FG in layer mode | I | fg/bridge.rs:399-555; p/copy.rs:1340-1420; s/scene.rs:521 | |
| E4.6.a-d | ring, refuse_format, mark_failed, arm logs | I | fg/ring.rs:55-166; fg/bridge.rs:304-389; fg/controls.rs:221-228 | |
| E4.7.a-c | queue guard, rate EMA, out[6] | I | fg/pacing.rs:46-165 | fed right after vkQueuePresentKHR, not after GPU done (pacing may differ, not measured) |
| E4.7.d | telemetry / thermal | D | fg/lib.rs:112-113 | not ported |
| E4.8 | engine facade per kind | I | fg/engine.rs:110-252 | |
| E4.9.a | LSFG real chain from the user's cache | I | fg/lsfg/mod.rs:132-390; fg/lsfg/cache.rs | 15 pipelines instead of 65, governor dropped |
| E4.9.b | Win-FG (embedded SPIR-V) | I | fg/winfg/mod.rs:62-260 | 3x/4x one set per generated frame (Classic bug fixed, fg/lib.rs:105-107) |
| E4.9.c | WFG = vendored vkr_dis.c via FFI | I | fg/wfg.rs:35-236; framegen/build.rs:119-138; framegen/csrc/wfg_glue.c | |
| E4.9.d | no threads, no own submits | I | (grep) | |
| E4.10 | real engines vs stub | I | compositor/Cargo.toml; _build.yml:715 | stubs only for a no-framegen build (c/hooks.rs:34-53) and host WFG (fg/wfg.rs:71-116) |

### 4.4 E6 quirks, E2 shader build, E5 logs and env
| ID | st | evidence / note |
|---|---|---|
| E6.1-11 | I | fx/build.rs:13-41 + fx/shaders.rs:17-77 (hash of the C-compiled headers); fx/effects.rs:26, 73-76, 907-923, 994-1030, 362-411; fx/settings.rs:280-287; fx/push.rs:104-113, 141 |
| E6.12 | D | own pl_nis (fx/effects.rs:13, 1083-1105) |
| E6.13 | D | frame clock + double-buffered targets (fx/lib.rs:21-34) |
| E6.14-17 | I | fx/effects.rs:615-620, 656-674; p/copy.rs:1229-1238; p/layer.rs:1115 |
| E6.18 | P | forget added (fx/effects.rs:636; p/copy.rs:534, 893; p/image.rs:92), but FG ring images fed to the chain in FG-first mode are never forgotten (fg/ring.rs:55-66 destroys them): stale handle possible on multiplier change (FG-first only, unreachable today) |
| E6.19 | I | Drop impls, contract fg/lib.rs:137-141 |
| E6.20 | D | C-only artifact; one UPSCALE_VERT |
| E6.21-27 | I | fx/hdr.rs:142-198, 282-303; fx/push.rs:107; p/copy.rs:978-979; 27 = HLG decoded as PQ, unreachable with our adapter (a/wsi.rs:235) |
| E6.28, E6.31 | D | fx/hdr.rs:9-11; frame clock replaces g_keep |
| E6.29-30, E6.32-48 | I | fx/blend.rs:130-159, 341-345; p/copy.rs:644, 1340-1420, 1587-1636; fg/ring.rs:1-5; fg/bridge.rs:304, 521-534; fg/controls.rs:32-34, 171-185; fg/pacing.rs:70-127; fg/engine.rs:60-61, 186-208; p/vk.rs:303-306; s/scene.rs:521 |
| E2.a-g | I | 13 fp32 + 7 half + vert parsed from the committed headers (fx/build.rs:13-41, 108-139), FNV test against GCC-compiled C (fx/shaders.rs:21-75); nis_coef.h; hdr_encode/blend headers; WFG gen/shaders unmodified; Win-FG embedded shaders word-count checked (framegen/build.rs:49-93); LSFG from the user's cache |
| E2.h-i | D | include-dir tricks not needed; CI builds every time (_build.yml:706-729) |
| E5.2 (all lines: HDR composition ready/failed, set_armed/ring LOGD, engines ready, FP16 refuse, no cache/failed/ready, multiplier/armed/off, chain/no memory/generating, queue guard, gates/device/init failures, caps strings, LSFG refused / present k/n / wants N presents) | I | fx/hdr.rs:328-344; fg/controls.rs:108; fg/ring.rs:99; fg/bridge.rs:233-539; fg/pacing.rs:62-70; fg/engine.rs:67-153; fg/lsfg/probe.rs:64, 164-201; p/vk.rs:304; p/copy.rs:1189, 1345 |
| E5.2.eng.d "lsfg-native: dispatch incomplete" | D | dropped (fg/lib.rs:115) |
| E5.3 parsers | I | none in Classic; Rust emits the same texts |
| E5.1 properties/env/tunables | I | `debug.bannerlator.upscale.shaders` (fx/effects.rs:240-254); WFG prop/env inside vkr_dis.c; WIN_FG_* not read (as Classic); FX_FORMAT/FX_MAX_DIM/defaults/PC_MAX_SIZE; NIS UBO 4096; HDRC_MAX_RECTS 6; blend NFMT 4/NSRC 32/NDST 12; FG defaults/MAX_GEN 3/guard/rate/WFG 180-252-60 |
| E5.1.pool 8, NFMT/NOUT 3 | D | pool 40 (fx/effects.rs:31-34); output cache 8 (fx/hdr.rs:31-33) |
| E5.1.BANNER_WLRS_FG_FIRST | D, **STUB** | c/cfg.rs:129, default off, unreachable (risk 3) |

Section counts: I 227, P 2, M 0, D 22 (251).

---

## 5. §5 driver handling, §6 input, J5, §7.1 quirks, J7, J8

### 5.1 §5 driver
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 5.1.a | one driver table, libvulkan not linked | I | p/vk.rs:155-164; compositor/build.rs:47-52 | |
| 5.1.b | adrenotools load (`<path>temp` 0770), logs | I | p/vk.rs:72-97 | |
| 5.1.c | fallback dlopen libvulkan.so + WARN | I | p/vk.rs:99-107 | also libvulkan.so.1 |
| 5.1.d | fail if vkCreateInstance missing | P | p/vk.rs:156-164 | only gipa checked; a missing vkCreateInstance hits ash's panic stub → **app process abort** (panic="abort"); C returned -1 |
| 5.1.e-g | instance/device loading, gipa to FG, driver never closed, driver from nativeStartWithSurface | I | p/vk.rs:71, 183, 270-272, 293, 376; c/jni.rs:351-357 | |
| 5.1.h | System driver: game frames imported as gralloc buffers | I | p/vk.rs:325-334; s/surface.rs:718-724 | not device-tested |
| 5.1.i | gralloc import + queue_family_foreign on every driver that has it | D | p/vk.rs:242-245 | |
| 5.2.a-m | private handle/instance/device, 2 s budget; 4-library cache, probe-temp, hook dir via dladdr, 5th refused; version min(loader,1.3), name; first graphics GPU + identity; extensions/drm_modifiers/ahb_export; global priority; ok + budget skip; sync_fd tests; KGSL zero-timeout test; dma-buf ioctl keys; teardown/device_leaked/probe_ms/error; ASCII JSON; logcat line | I | c/probe.rs:29-31, 39-44, 71-88, 158-322, 507-1192 | |
| 5.2.n | every JSON key the Java parser reads | I | J:core/WaylandDriverProbe.java:70-86 vs c/probe.rs | ok, error, device_name, driver_name, driver_version, sync_fd_fence, sync_fd_semaphore, drm_modifiers, ahb_export, global_priority.high_accepted/refusal, kgsl_zero_timeout_bug, dmabuf_sync_file_ioctl, probe_ms |
| 5.2.o | Java cache by versionCode | I | J:core/WaylandDriverProbe.java:144-182; XSDA:9673 | the Rust probe runs only while Rust natives are bound (rare: the process exits after a session), so reports nearly always come from the C probe |
| 5.3.a | vk_import.c (dead) not ported | I | — | |

### 5.2 §6 input (none device-tested beyond the game menus)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| 6.1.a | 16-byte message pipe | D | c/host.rs:1-4, 55-128 | queue + wake pipe |
| 6.1.b-e | input before start dropped; types 0-10; vsync shares the queue; test FIFO | I | c/host.rs:62-79, 105; s/mod.rs:273-288, 521-563; c/jni.rs:392-411; p/vsync.rs:47, 63; c/input.rs:9-85 | |
| 6.2.a-c | 1920x1080 input space inverse map (letterbox/fill/top/bottom, stretch fallback, clamp); scene size; surface-local events | I | s/seat.rs:1130-1138, 1176-1186, 1232-1235; p/copy.rs:720-759; s/scene.rs:27-48, 433-437 | arithmetic identical to vk_present.c:375-419 |
| 6.3.a-l | timestamp/held buttons, relative vs absolute, target (lock/confine/desktop/grab/under pointer), no wl_pointer drop, focus + persistent re-arm, desktop hover + deferred cursor, events to every object, click moves text focus, action mapping, scroll, lock/confine/hint/region/upcall, relative pointer | I | s/seat.rs:345-358, 465-556, 768-1191, 1281-1313 | mouse-look games untested (risk 10) |
| 6.3.m | NEW wp_pointer_warp_v1 | D | s/compat.rs:31, 113-119; s/seat.rs:1369-1374 | design #12 |
| 6.4.a-e | 10 fingers bound to surface, one log per down, down/motion/up/frame/cancel, no-touch client: first finger drives the pointer, "takes touch" log | I | s/seat.rs:29, 330-337, 1196-1278 | untested (risk 10) |
| 6.5.a-d | cursor NULL=hide, role, shm ≤128², stride, serial; pre-image quirk; snapshot layout; dma-buf cursors released | I | s/seat.rs:84-102, 173-263; s/surface.rs:933-951; c/jni.rs:412-427 | |
| 6.5.e | wp_cursor_shape_v1 | D, **STUB** | s/seat.rs:265-279; s/compat.rs:30, 93 | one arrow for every shape (risk 4); design #10 cursor layer not built |
| 6.6.a-g | key target order (never explorer's desktop), focus on key + modifiers + clipboard, keymap + repeat, new-window activation rules, topmost takes focus, activation + bring-to-front upcall, synthetic-click mode | I | s/seat.rs:308-329, 591-764, 1317-1366; s/xdg.rs:141, 178; c/cfg.rs:19 | |
| J5.1-7, 9 | touchpad/OSC → scene input, pass-through → sendTouch/Pointer, keys, relative mouse type 6 + lock callback, IME, clipboard announce-only, gamepad not sent, any-thread natives | I | s/mod.rs:275-283; c/jni.rs:392-403, 665-679; s/seat.rs:772-779; s/text_input.rs:189-240; s/clipboard.rs:242-253, 579-594; c/host.rs:65-79 | |
| J5.8 | Java vsync ticks | D | s/mod.rs:266-271 | ignored while own vsync runs |

### 5.3 §7.1 quirks (compositor.c / waylandcomp_jni.c / driver_probe.c / vk_loader.c)
All 47 rows are I except 7.1.4.

| ID | st | evidence | note |
|---|---|---|---|
| 7.1.1-3 | I | s/mod.rs:420-446; p/mod.rs:174; s/output.rs:21; s/seat.rs:141 | fixed wayland-0, GPU before socket, wl_output v4, wl_seat v9 |
| 7.1.4 | D | s/xdg.rs:18, 511; c/cfg.rs:128 | xdg v6 by default |
| 7.1.5-12 | I | s/xdg.rs:183-193, 394, 471, 479; c/cfg.rs:52-58; s/surface.rs:49-61, 466-494; s/output.rs:22; s/scene.rs:373-393, 630-656; s/mod.rs:393 | configure, presentation, discarded, pacing without output, callbacks at submit, no-limit release, gamescope pacing, limiter bounds |
| 7.1.13-23 | I | s/surface.rs:207-216, 283, 622-660, 703-715, 763, 808-835, 1034-1046, 1135-1159; s/dmabuf.rs:1, 52, 59, 78-97, 197-199; s/scene.rs:60-72, 110-129 | |
| 7.1.24-33 | I | s/seat.rs:72-102, 175, 203-262, 345-358, 505-589, 635-764, 1150-1164, 1264-1274, 1301, 1317-1331, 1343 | |
| 7.1.34-38 | I | s/scene.rs:472-499, 521, 597; s/surface.rs:793-807; s/mod.rs:367-373 | HDR routes not device-tested |
| 7.1.39-47 | I | c/input.rs:16-23; c/jni.rs:56-64, 88-94, 185-206, 332-335, 603, 607; c/lib.rs:28-46; c/probe.rs:9, 71-88, 1164-1176; p/vk.rs:71, 79 | |

### 5.4 J8 Java side with the Rust engine
| ID | st | evidence | note |
|---|---|---|---|
| J8.E1 RegisterNatives covers all methods | I | c/jni.rs:108-155, 760-830 | 67/67 |
| J8.E2 upcalls resolve the same Java methods | I | c/jni.rs:83-95 | 10 sigs, 4 optional |
| J8.E3 fallback when binding fails | P | c/jni.rs:97; J:core/WaylandEngine.java:35-38 | the Rust library binds Rust natives at load; if `nativeBind(true)` then failed, Java records Classic but never rebinds to Classic; unreachable today (tables match) |
| J8.1-7, 9-12, 14-21, 26-34 | I | s/mod.rs:432-446, 545-552; s/seat.rs:313-324, 569-589, 671-676, 772-842, 1196-1211; c/jni.rs:321-342, 419, 445-456, 494-496, 625-703; p/mod.rs:312-317; s/surface.rs:640-660, 787-791, 999; s/clipboard.rs:242-253, 579-594; s/text_input.rs:101; c/probe.rs:29-31, 1142-1192 | J8.28: a Rust panic aborts the process instead of a Java exception |

### 5.5 J7 build and packaging
| ID | st | evidence | note |
|---|---|---|---|
| J7.1-2 | I | .github/workflows/_build.yml:691-729 | both Rust libs built (`--locked --release`), symbols checked, copied before Gradle (:870) |
| J7.3-4 | I | J:wayland/WaylandCompositor.java:15-17; J:core/WaylandEngine.java:26-48; J:core/WaylandAdapter.java:47-83 | |
| J7.5-6 | I | compositor/build.rs:1-52 | own static adrenotools copy, link list |
| J7.7 | D | workspace deps | pure-Rust wayland-server |
| J7.8 | I | _build.yml:731-736 | host tests `continue-on-error`: they never fail the build |
| J7.9 | D | design :47 | no standalone Rust CI |
| J7.10 | P | J:core/WaylandEngine.java:36-38 | no Gradle/CMake task: a local Gradle build ships no Rust libs and "Rust" silently runs Classic (logged) |
| J7.11 | P | .gitignore:23-60 | `libbannerwayland_rs.so` and `assets/wayland/adapter-rs/` are not ignored |
| J7.12 | I | compositor/build.rs:35-45 | r29 fallback path |

Section counts: I 156, P 4, M 0, D 8 (168).

---

## 6. Rust adapter vs `current-adapter-map.md`

**Key answers:**
- **No banner_present_v1** (Classic compositor, a failed bind, X11 session): no fallback. Surface queries succeed, but every
  swapchain fails with `ERROR_SURFACE_LOST_KHR` (a/wl.rs:564-566, a/wsi.rs:639-644).
- **X11:** xlib/xcb surfaces are hidden (a/instance.rs:151-168). The app hands the Rust ICD only to winewayland guests
  (XSDA:1956-1958, 15816; J:core/WaylandGameDriver.java:249), so this cannot be hit today.
- **Non-Adreno (Mali, Xclipse):** no GPU gate; the Rust adapter goes wherever the adapter would. It has no BCn, no Mali
  switches and no ARM fixes (risk 2).
- **Qualcomm System driver:** goes through the AHB-import gralloc path (a/gralloc.rs:119-131, 345-372). Not device-tested.
- **Swapchain images:** gralloc/AHB for every driver; there is no other path (a/wsi.rs:704-714).

### 6.1 Loading (A1.1-1.3)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| A1.1.a-b | asset → files/<dir>/<sha12>/ + icd.json, plain `/` only on Mali | I | J:core/WaylandAdapter.java:47-49, 80-154 | own dir `wayland_adapter_rs` |
| A1.1.c | BANNER_WAYLAND_VK_ICD where the adapter is chosen | P | J:core/WaylandGameDriver.java:252-260; XSDA:15816-15817 | keyed on the requested engine (risk 7) |
| A1.1.d | usable on AdrenoTools / System / QC blob | I | a/driver.rs:114-147; J:core/WaylandAdapter.java:228-237 | no GPU gate |
| A1.2.a-d | vk_icdGetInstanceProcAddr, GetPhysicalDeviceProcAddr, Negotiate (MIN 7), loader magic | I | a/lib.rs:37-70; a/instance.rs:893-896, 981-1004; a/dispatch.rs:32-43 | |
| A1.3.a-e | ADRENOTOOLS_* env, adrenotools_open_libvulkan, /system/lib64/libvulkan.so, global dlsym, INCOMPATIBLE_DRIVER | I | a/driver.rs:66-216; a/instance.rs:318-324, 352 | also falls back when adrenotools fails |
| A1.3.f | NEEDED libs via guest LD_LIBRARY_PATH | D | a/wl.rs:1-6, 115-145; a/gralloc.rs:30-31; a/driver.rs:182-195 | process's own libwayland (NOLOAD); self-pin NODELETE |

### 6.2 Environment variables (A1.4)
| Variable | st | evidence | note |
|---|---|---|---|
| ADRENOTOOLS_*, PREFIX | I | a/driver.rs:115-123 | |
| WRAPPER_LOG_LEVEL, WRAPPER_LOG_FILE, WRAPPER_LAYER_PATH | M | a/log.rs:9-16 | replaced by BANNER_VKRS_LOG_FILE |
| WRAPPER_VK_VERSION | **P** | a/instance.rs:695-706 | lowers only, never raises (risk 8) |
| WRAPPER_DEVICE_NAME / DEVICE_ID / VENDOR_ID / DRIVER_ID | I | a/env.rs:188-191; a/instance.rs:710-717, 789-791 | |
| WRAPPER_EXTENSION_BLACKLIST | D | a/instance.rs:1-4, 246; a/env.rs:170-172 | whole-name match, not strstr |
| WRAPPER_DISABLE_PLACED / DISABLE_PRESENT_WAIT | I | a/instance.rs:254-268, 826-827; a/device.rs:236 | |
| WRAPPER_EMULATE_BCN | **M** | — | the app still sets 1/2/3 on non-Qualcomm (XSDA:15947-15962) |
| WRAPPER_DMAHEAP_CACHED / RESOURCE_TYPE / VMEM_MAX_SIZE / SAFE_CREATE_DEVICE | I | a/memory.rs:61-79, 279-284; a/env.rs:196-203; a/instance.rs:854-859; a/device.rs:262-274 | |
| WRAPPER_SURFACE_FORMAT | M | — | Wayland meaning covered by BANNER_WSI_AHB_BGRA |
| WRAPPER_NO_REMOVE_CLIP_DISTANCE / NO_PATCH_OPCONSTCOMP | M | — | the app sets OPCONSTCOMP for Sarek (XSDA:15742) |
| WRAPPER_MARK_BCN / NO_BCN_THREAD / USE_BCN_CACHE / CACHE_PATH | M | — | |
| WRAPPER_BLIT / MAX_IMAGE_COUNT | M | — | X11 only |
| MESA_VK_WSI_PRESENT_MODE | I | a/wsi.rs:656-665; a/env.rs:174-181 | relaxed → FIFO |
| MESA_VK_WSI_DEBUG | P | a/env.rs:206; a/wsi.rs:1234-1238 | only `forcesync`; `sw` ignored (the app writes it when DRI3 is off, XSDA:15752-15755) |
| MESA_VK_* generic | M | — | no Mesa runtime |
| BANNER_WSI_NO_MODIFIERS | P | a/gralloc.rs:119-131 | now "prefer AHB import"; no MOD_INVALID path |
| BANNER_KGSL_POLL_FIX | I | a/kgsl.rs:222-225 | |
| BANNER_WRAPPER_PASSTHROUGH | D | a/dispatch.rs:7-9 | always pass-through |
| BANNER_MALI_* (3) | **M** | — | still written by J:core/MaliPanvk.java:128-130 |
| BANNER_WRAPPER_NO_SUBGROUPS | I | a/instance.rs:733-737 | |
| BANNER_WSI_AHB | P, **STUB** | a/wsi.rs:195-197 | only `0` read; `1` no effect; `0` no longer turns off the System gralloc path |
| BANNER_WSI_AHB_EXTRA_IMAGES / _LINEAR / _BGRA | I | a/env.rs:208; a/wsi.rs:199-208, 465-472; a/gralloc.rs:424-446 | |
| BANNER_WSI_NO_DMABUF_WAIT / NO_CLIENT_FENCE | D | a/wsi.rs:1-5, 1269-1278 | explicit fences; fence mandatory |
| NEW BANNER_WAYLAND_UBWC, BANNER_VKRS_{IMPORT,MAX_QUEUED,PRESENT_WAIT_FALLBACK_MS,STATS,PACE,STDERR,LOG_FILE} | D | a/env.rs:183-226 | |

### 6.3 Logs, dispatch, intercepted entry points (A1.5, A2)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| A1.5.a | stderr one-liners | P | a/log.rs:17-26 | prefix `bannervkrs:` + logcat `BannerVkRs`; no Java greps the old prefixes |
| A1.5.b | WRAPPER_LOG file, /sdcard/wrapper dirs, shader dumps | M | a/log.rs:9-16 | |
| A2.1.a,d-g | Instance/PD/Device/Queue wrapped; own memory tracked; WSI objects; hand fixes; debug_utils removed | I | a/instance.rs:73-115, 162-163, 219, 621-677; a/device.rs:65-92, 173-174, 331-425; a/memory.rs:22-39, 295-297; a/wsi.rs:26-97, 388-451 | |
| A2.1.b | CommandBuffer wrapped | D | a/dispatch.rs:7-9; a/device.rs:505 | never |
| A2.1.c | buffer/image/fence tracking | M | — | only BCn needed them |
| A2.2.a,d | Mesa layered tables; WSI through wrapper | D | a/dispatch.rs:11-117; a/build.rs:1-24; a/device.rs:18-49 | slot table + tail-jump stubs |
| A2.2.b | GDPA gated by version/extensions | P | a/device.rs:433-510 | only own commands gated |
| A2.2.c | GIPA for device-level names | P | a/instance.rs:987-996 | NULL for names not intercepted (Classic gave trampolines) |
| A2.3.a,f | pass-through decided per device; banner_pt_tramp | D | a/dispatch.rs:7-9 | always on |
| A2.3.b-e,h | driver CBs, GDPA direct, QueueSubmit untouched, one hop, loader first-word question | I | a/dispatch.rs:7-9; a/device.rs:505-508; a/build.rs:14-21 | |
| A2.3.g | `wrapper-dispatch:` log | M | a/device.rs:295-306 | different line |
| A2.4.a,b,d,g,h,n,o,p | instance entry points, device ext enum, properties, memory props, device + queues, private data, memory incl. flush/invalidate, WSI incl. WaitForPresent / ReleaseSwapchainImages / SetHdrMetadata | I | a/instance.rs:303-457, 679-799, 854-883, 927-966, 981; a/device.rs:213-512; a/memory.rs:239-494 | |
| A2.4.c | Features(2) | P | a/instance.rs:801-852 | v2 only |
| A2.4.e,f,i,j,k,l | image/format props, buffer/image tracking, fences/submit, CmdExecuteCommands/CopyBufferToImage, CreateShaderModule | M | — | BCn / ARM SPIR-V / Mali |
| A2.4.m | Allocate/FreeCommandBuffers, DestroyCommandPool | D | a/dispatch.rs:7-9 | not needed |

### 6.4 Intercepted features (A3)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| A3.1.a | offered = driver − debug_utils + all WSI surfaces | P | a/instance.rs:151-191 | only surface, wayland_surface, caps2, colorspace, surface_maint1; android/xcb/xlib/headless/display hidden |
| A3.1.b | only names Mesa 25 knows | D | a/instance.rs:185-191 | all driver names pass |
| A3.1.c-d | forward loop + always-add; NULL pApplicationInfo | I | a/instance.rs:361-412 | indexing bug fixed |
| A3.1.e | validation mode | M | — | |
| A3.2.a | own device exts (swapchain, maint1, mutable_format, present_id, incremental_present, hdr_metadata) | I | a/instance.rs:250-258 | |
| A3.2.b | EXT_display_control | M | a/instance.rs:213 | hidden, not served |
| A3.2.c | present_wait only with timeline semaphores | D | a/instance.rs:254-256 | always, from `presented` |
| A3.2.d,f,j,l,o,p,s | filter list, forced presentId/maint1/placed/unmapReserve, QC-blob DXVK line_rasterization + pipeline_library fake, shader_float_controls hide, CreateDevice forward set, appended exts, queues | I | a/instance.rs:199-241, 276-278, 816-852; a/device.rs:126-164, 331-387 | |
| A3.2.e,i,r | blacklist whole names; chain copied not written; safe create masks features | D | a/instance.rs:1-4, 246; a/chain.rs:1-4; a/device.rs:1-5, 166-180, 262-274 | never an empty-pNext retry |
| A3.2.g | forced multiViewport/depthClamp/depthBiasClamp/textureCompressionBC/fillModeNonSolid/clip/cull | **M** | — | |
| A3.2.h | imageCompressionControlSwapchain = 0 | P | a/instance.rs:212 | ext hidden, feature bit not zeroed |
| A3.2.k | QC blob > 512.744 + clvk: globalPriorityQuery = 0 | M | — | |
| A3.2.m,n | ARM-blob fakes/hides; Mali hides | **M** | — | |
| A3.2.q | pNext clean-up | P | a/device.rs:166-211 | geometryStreams/Robustness2 masked only on retry |
| A3.3.a,c,d,f-i | Wrapper(name)/IDs, V12 driver name/info/ID, QC float controls, placed alignment, subgroups, heap 0 override, app pNext kept | I | a/instance.rs:708-794, 745, 752-765, 854-859 | |
| A3.3.b | apiVersion override | **P** | a/instance.rs:695-706 | lowers only (risk 8) |
| A3.3.e | texel buffer alignment = 1 | M | — | |
| A3.4.a-d | **BCn emulation** (mode/auto, BC1-7 format props, image format props, CPU decode in CmdCopyBufferToImage) | **M** | — | not on purpose in practice: the app has no Classic fallback on non-BC GPUs (J:core/WaylandGameDriver.java:253) |
| A3.5.a-c | **ARM SPIR-V**: OpConstantComposite → Spec, strip Clip/Cull, shader dumps | **M** | — | |
| A3.6.a-i | placed mapping for 32-bit WoW64 (advertise/emulate, HOST_VISIBLE rule, not for imports, dma-heap → AHB → opaque, re-export, MAP_FIXED, unmap RESERVE, flush/invalidate, all host-visible) | I | a/instance.rs:260-275; a/memory.rs:61-494; a/gralloc.rs:46-56; a/device.rs:239 | type re-pick bug fixed; DiRT/GTA IV/HZD only |
| A3.7.a-c | KGSL zero-timeout poll on Turnip | I | a/instance.rs:518-520; a/kgsl.rs:50-244 | |
| A3.8 | subgroup pass-through | I | a/instance.rs:733-765 | |
| A3.9.a-c | **Mali** HIDE_EXTS / NO_SUBMIT_WAITS / NO_ACQUIRE_SIGNAL | **M** | — | |
| A3.10.a,b,d,e | RGBA first while zero-copy; BGRA hidden for dxvk/vkd3d/zink/wined3d; force switch; BGRA = HAL 5 | I | a/wsi.rs:199-245; a/gralloc.rs:87 | |
| A3.10.c | BGRA on Turnip takes the copy path | D | a/gralloc.rs:84-92 | BGRA is a gralloc buffer too |
| A3.11.a-g | System driver: AHB path without modifiers, needs AHB props fn, formats 1/0x2b/5, QTI sniff, AHB handle type + test create, dedicated import, AHB to compositor | I | a/gralloc.rs:84-92, 119-131, 261-268, 345-372, 433-446, 469-473; a/device.rs:37, 244; a/wsi.rs:753-771 | not device-tested |
| A3.12 | code in repo not in shipped adapter | — | — | n/a |

### 6.5 WSI behaviour (A4)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| A4.1.a-d | dmabuf/shm/syncobj/presentation/tearing/fifo/commit_timing, banner_ahb_v1 + mode, wp_color_manager, per-query roundtrips | D | a/wl.rs:376-449, 526-612; a/wsi.rs:772-774 | binds only banner_present_manager_v1; one connection + event thread per wl_display |
| A4.1.e | libwayland ≥ 1.23 fallbacks | I | a/wl.rs:160-196 | |
| A4.1.f | fallback without banner_present_v1 | **M** | a/wl.rs:564-566; a/wsi.rs:639-644 | SURFACE_LOST (risk 7) |
| A4.2.a-c, e, g | CreateWaylandSurface, lazy init, support true, max 0 / 0xFFFFFFFF / identity / alpha, caps2 | I | a/wsi.rs:47-192; a/wl.rs:589-612 | count silently capped at 12 (STUB) |
| A4.2.d | minImageCount 4/3 | D | a/wsi.rs:119-121 | 3 FIFO, 4 MAILBOX/IMMEDIATE |
| A4.2.f | usage flags | P | a/wsi.rs:130-135 | no feedback-loop flag |
| A4.3.a, e | compositor formats ∩ driver; A2B10G10R10 in SDR | D | a/wsi.rs:212-266, 225-229 | fixed gralloc set; 10-bit only with HDR (19758b4f) |
| A4.3.b-d | BGRA first, two passes, per colour space | I | a/wsi.rs:216-244 | |
| A4.4.a | MAILBOX + FIFO offered | P | a/wsi.rs:117; s/bpresent.rs:442-444 | IMMEDIATE offered but behaves as MAILBOX (no tearing) |
| A4.4.b,c,e,f,g | env override, image count, MAILBOX, IMMEDIATE safe, maint1 mode switch | I | a/wsi.rs:453-472, 656-676, 1028-1066, 1279-1286; s/bpresent.rs:234-286 | |
| A4.4.d | FIFO via frame callbacks | D | s/bpresent.rs:423-438 | compositor queue + releases |
| A4.5.a | native dma-buf / MOD_INVALID path | **M** | a/wsi.rs:704-714 | gralloc failure → OOM / FORMAT_NOT_SUPPORTED |
| A4.5.b, f | gralloc for every chain; wl_buffer + attach | D | a/gralloc.rs:413-524; a/wsi.rs:753-771 | add_image |
| A4.5.c-e | UBWC → plain → CPU, probe/sniff/test create/UBWC size check, dma-buf import dedicated | I | a/gralloc.rs:222-484 | non-QTI gralloc only gets the CPU-linear request |
| A4.6.a | attach over socket | D | a/gralloc.rs:181-184; a/wsi.rs:755-770 | |
| A4.6.b-e | mode change → OUT_OF_DATE, client fence (mandatory), destroy, one queue per display | I | a/wl.rs:433-440, 526-587; a/wsi.rs:592-605, 921-935, 1123-1197, 1269-1299 | no fence = frame dropped (pre-6.0 kernels without EXPORT_SYNC_FILE) |
| A4.7.a-c, e, g, j, k, m | OUT_OF_DATE on retire, free-image order, TIMEOUT/NOT_READY, SYNC_FD into semaphore/fence, wait submit → sync_file, feedback, forcesync, release | I | a/wsi.rs:501-560, 937-1197, 1234-1238 | |
| A4.7.d | SUBOPTIMAL | **M** | a/wsi.rs:564-570 | `configure` stored only (STUB) |
| A4.7.f, h | per-image throttle fence; IMPORT_SYNC_FILE into dma-buf | D | a/wsi.rs:1038, 1289-1299 | opt-in MAX_QUEUED; explicit fence |
| A4.7.i | damage rectangles | **M** | a/wsi.rs:1209-1254 | VkPresentRegionsKHR ignored while incremental_present is advertised |
| A4.7.l, n | `sw` (wl_shm); Mali no acquire signal | M | — | |
| A4.8.a-d | present_id always, WaitForPresentKHR, "assumed success" timeout, per-swapchain queue | I | a/instance.rs:253-256, 822-828; a/wsi.rs:1269-1277, 1319-1359; a/wl.rs:466-524 | 1000 ms without progress (Classic 100 ms × pending) |
| A4.9.a, c-e | no window-size tracking, SURFACE_LOST sources, NATIVE_WINDOW_IN_USE, dead oldSwapchain | I | a/wsi.rs:123, 423-451, 634-655, 922-924 | new safety (TurnipOS 0006 idea) |
| A4.9.b | OUT_OF_DATE sources | P | a/wsi.rs:607-621, 921-935; a/wl.rs:339-345 | display dispatch error now SURFACE_LOST |
| A4.10.a, d | vkSetHdrMetadataEXT → set_color; 10-bit gralloc HDR10 | I | a/wsi.rs:227-229, 1382-1406; a/gralloc.rs:88 | not device-tested |
| A4.10.b | description built per present | D | s/bpresent.rs:391-400 | compositor builds it |
| A4.10.c | block until ready / retry / SURFACE_LOST | M | — | fire-and-forget |
| A4.11.a-c | XCB/Xlib, X11 image count/DRI3, android/headless surfaces | M | a/instance.rs:151-168, 165, 181 | cannot be hit today |

### 6.6 The contract (A5) and licences (A6)
| ID | item | st | evidence | note |
|---|---|---|---|---|
| A5.1 | identity | P | a/instance.rs:708-719, 777-794 | apiVersion never raised |
| A5.2 | extensions | P | a/instance.rs:151-281 | no display_control, no ARM/Mali hides, Wayland surface only |
| A5.3 | features | P | a/instance.rs:816-852 | BC/clip/cull etc. not faked |
| A5.4 | properties | P | a/instance.rs:733-799 | no texel alignment 1 |
| A5.5 | BC formats | M | — | |
| A5.6 | vkCreateDevice tolerance | D | a/device.rs:1-5 | |
| A5.7 | placed memory | I | a/memory.rs | |
| A5.8 | WSI rules | P | a/wsi.rs | IMMEDIATE = MAILBOX, min 3, cap 12, never SUBOPTIMAL |
| A5.9-10 | CB pass-through; KGSL fix | I | a/device.rs:505; a/kgsl.rs | |
| A5.11 | ARM shader edits | M | — | |
| A5.12 | side effects | D | a/log.rs:1-3; a/wl.rs:1-6; a/driver.rs:182-183 | no /sdcard dirs; adds an event thread, atexit, NODELETE |
| A5.13 | env contract | P | a/env.rs:183-226 | see 6.2 |
| A6.a | credits xMeM, Pipetto, Mesa, banner, libadrenotools; GPL-3.0-or-later | I | a/lib.rs:10-14; a/driver.rs:1-5; a/kgsl.rs:1; adapter Cargo.toml:8 | "no code copied" claim not checked against the originals |
| A6.b | TurnipOS idea only | I | a/wsi.rs:423-426 | |

### 6.7 Gaps vs the Classic adapter on Adreno (the target GPU)
- `WRAPPER_VK_VERSION` can no longer raise apiVersion. Old blobs reporting 1.0/1.1 then fail DXVK 2.x.
- No WSI fallback without the Rust compositor, and no non-gralloc swapchain fallback.
- WSI behaviour changes:
  - IMMEDIATE behaves as MAILBOX.
  - minImageCount is 3 for FIFO.
  - SUBOPTIMAL is never returned.
  - Damage rectangles are ignored.
  - present_wait gives up after 1 s.
  - A display dispatch error gives SURFACE_LOST instead of OUT_OF_DATE.
- Extensions and properties:
  - `EXT_display_control` is missing.
  - Texel-buffer alignment is not forced to 1.
  - The imageCompressionControlSwapchain feature bit is not zeroed.
  - The QC-blob clvk globalPriority fix is missing.
- Safe device create never retries with an empty pNext. GIPA returns NULL for device-level names it does not intercept.
- `MESA_VK_WSI_DEBUG=sw` is ignored. `BANNER_WSI_NO_MODIFIERS` has a different meaning.
- The `WRAPPER_LOG*` file log and validation mode are gone, and the log prefixes changed.
- HDR metadata has no fail/retry path.

### 6.8 Gaps elsewhere
- **BCn:** missing completely (A3.4). The app still writes `WRAPPER_EMULATE_BCN` and has no GPU gate (risk 2).
- **Mali / ARM blob:** missing:
  - the three Mali switches;
  - the SPIR-V clip/cull and OpConstantComposite passes;
  - the DXVK fakes (robustness2, dualSrcBlend, MDI);
  - the calibrated-timestamps and extended-dynamic-state hides;
  - the forced textureCompressionBC, fillModeNonSolid, clip and cull features.
  - Non-QTI gralloc gets only the CPU-linear request (a/gralloc.rs:453-461).
- **X11:** xlib, xcb, android and headless surfaces are missing. Not reachable today.
- **System driver:** the AHB import path exists but is not device-tested on Rust.

Section counts: I 132, P 22, M 49, D 33 (236).

---

## 7. Device test list this audit implies (priority order)

1. FPS limiter 30/60 on DiRT Showdown (zero-copy, Rust adapter): measure on-screen fps (risk 1).
2. Effects: FSR, NIS, SGSR HQ, Sharpen + CAS; scaling Fit/Stretch/Fill/Integer; LSFG 2x and WFG 2x. Watch for
   flicker/corruption and check logcat for device lost (risk 5).
3. Desktop mode: a Container Run (explorer desktop), cursor shapes in Notepad (I-beam) and on window edges (risk 4), clipboard
   both ways, IME typing.
4. A mouse-look game with pointer lock; touchscreen-mode touch controls (risk 10).
5. A Banners-AIO Wayland Turnip game driver with the Rust engine (Mesa WSI on wp_fifo/commit-timing); yserver hosted (risk 9).
6. A rotated-panel device (Pocket FIT) with a dialog above a zero-copy game (risk 6).
7. HDR10 output on the RM12 (routes 0-3).
8. The System driver on an older Qualcomm blob; a Mali device only after BCn work or a Classic fallback gate (risks 2 and 8).
