# Wayland in Rust — test status

The Rust Wayland compositor (`app/src/main/cpp/waylandrs/compositor`) and the Rust adapter
(`app/src/main/cpp/waylandrs/adapter`) are the default Wayland engine. Classic (the C compositor + Mesa adapter)
stays selectable: Wayland adapter settings → Wayland engine → Classic, or env `BANNER_WAYLAND_ENGINE=classic`.
yserver-hosted and gamescope sessions use Classic unless Rust is picked explicitly.

## Device-proven (AYN Odin 3 Portal, Adreno 830, Android 15, 2026-12-20/21)

| What | Result |
|---|---|
| Engine switch per shortcut/container + Rust as default | works (original DiRT Showdown shortcut runs on Rust) |
| DiRT Showdown (D3D11, 32-bit) built-in benchmark | same fps as Classic (8 alternating runs), picture correct, 0 crashes |
| GTA IV (D3D9, 32-bit) menus | 120 fps, every frame shown, keyboard input works |
| Horizon Zero Dawn (D3D12/vkd3d) menu | same steady fps as Classic, NPU upscaler (FSR 4.1 Lite) active |
| Frame pacing | present interval p99 ~9 ms (every 120 Hz refresh) vs Classic ~16.75 ms |
| FPS limiter on zero-copy | 60 cap = 60.1 on screen (Classic 52.6) |
| Real game-to-screen lag (session log timing line) | measured, ~16-18 ms p50 in DiRT |
| HUD fps/ms feed | works |
| Zero-copy (banner_present_v1) + copy path | both work |
| BCn texture emulation forced on Adreno (`WRAPPER_EMULATE_BCN=2`) | textures correct, bench 177 fps, 0 crashes |
| Frame generation LSFG Native (DiRT, after the cadence fix) | 60/2x = 120, 30/2x = 60, 30/3x = 90, 30/4x = 120 on screen; frame log: 0 late, 0 out of order, 8.31 ms spacing |
| Frame generation WFG (DiRT) | no flicker, ~106-113 shown at 60 real |
| Fusion HUD charging sign (right end of the header) | works (user screenshots) |
| Visual effects live in-game (user test DiRT, 12-21 09:14-09:16 EST, 60 fps cap): every scaling mode (None/Linear/Nearest/SGSR/SGSR HQ/FSR/FSR Fit/Sharpen/NIS), CAS, effect-chain HDR, debanding, all Looks (Game Clarity, Cinematic, Filmic, Competitive, Retro CRT, Upscale Sharp, Toon, Pixel Clean...) | every change applied (session log), 60.2 fps held, 0 late frames except one ~79 ms hitch when the effect chain was first built (2 late), effects switch zero-copy to the layer-copy path as designed, clean exit, 0 crashes. HDR *output* was off (not tested) |
| HDR output (AIO 2.3.1 HDR card, `BANNER_WAYLAND_HDR=1`, fix branch fix/rust-hdr-window-fps, 12-21) | HDR10 swapchain (R10G10B10A2 + PQ BT.2020) in a window and full screen; the panel switched to HDR (SurfaceFlinger `current dynamic_range: HDR`, BT2020 PQ layer); 61 fps; 0 crashes. Before the fix Rust stayed SDR (colour spaces were only listed when the app enabled VK_EXT_swapchain_colorspace, which DXVK never does) |
| Windowed vsync games (AIO shell, copy path, fix branch) | 120 fps on screen (was ~11: copy-path feedback waited for VK_GOOGLE_display_timing and only got the 250 ms fallback); container present mode "mailbox" now wins over DXVK's per-present FIFO (game 1,900-3,600 fps like Classic) |
| AIO Graphics Test 2.3.1, `--cube <api> --bench 15`, one run each (12-21 08:49 EST, unplugged) | avg / 1 % low fps: Vulkan 2281 / 526, OpenGL 5227 / 760, D3D12 5748 / 753, D3D11 3799 / 523, D3D10 4118 / 515, D3D9 4644 / 655, D3D8 3818 / 515, D3D7 5182 / 875; pictures correct, Rust compositor + Rust adapter (banner_present) on every run, 0 crashes. No Classic run on this device to compare yet |

## Still to test

Highest value first. Use the "(Rust)" shortcuts or any game (Rust is the default); compare with
`BANNER_WAYLAND_ENGINE=classic`. Check `/sdcard/Download/Bannerlator/<game>/wayland/wayland-*.log` and logcat for FATAL.

1. **Frame generation, rest** — LSFG Native and WFG done in DiRT; still: Win-FG Native, other games (D3D12/vkd3d,
   D3D9), frame generation together with an upscaler, and LSFG 4 / 3.1 before the effects (default since 12-21; Win-FG and WFG still after them, `BANNER_WLRS_FG_FIRST=1` tries them).
2. **HDR** — HDR output on: zero-copy HDR, route 1 (whole-scene HDR on the layer), route 2 (HDR10 copy swapchain),
   Rust adapter `set_color` metadata (10-bit formats are only offered while the display allows HDR).
3. **Upscalers / screen effects / scaling modes** (NIS, FSR, SGSR, CAS, deband, letterbox/stretch/integer).
4. **Real Mali / Xclipse / PowerVR device** — BCn decode on a GPU without BCn, the 3 `BANNER_MALI_*` switches,
   ARM-blob SPIR-V edits, PanVK, old-blob Vulkan 1.3 emulation with DXVK 2.x, pass-through command buffers on the Mali
   blob. Needs a tester (e.g. Mali Retroid Pocket 4 Pro).
5. **Input**: touch (touchpad + direct), pointer lock / relative mouse in a shooter, controller via BANNERIN,
   on-screen keyboard / IME text input, clipboard both ways.
6. **Desktop mode** (Wine desktop, several windows, occlusion skip), window moves/resizes, popups/menus.
7. **Cursor**: Windows cursor images (cursor-shape is off by default; `BANNER_WLRS_CURSOR_SHAPE=1` = shape images).
8. **Other drivers on the Rust compositor**: bundled Wayland Turnip / imported Mesa-WSI drivers (fifo-v1,
   commit-timing, linux-dmabuf v5, xdg v6), Qualcomm System driver, older Qualcomm blobs.
9. **yserver hosted and gamescope sessions** with `BANNER_WAYLAND_ENGINE=rust` (Classic by default there).
10. **Long sessions** (heat, memory), alt-tab / app in background and back, rotating devices (Pocket FIT panel),
    HDMI/external display, games that rebuild the swapchain often.
11. **Other devices**: Red Magic 12 Pro (A850), Pocket FIT / Elite, Retroid Duo (A722).
12. Copy-path presentation times via `VK_GOOGLE_display_timing` (only if the driver lists it).

## LSFG 4 in LSFG Native (device-tested on the Odin 3 Portal, DiRT, 12-21)

Needs Lossless Scaling 3.3 or newer: its Lossless.dll carries the 32 LSFG 4 shaders (RCDATA 401-432). After the
update the app rebuilds the shader cache by itself (cache version 2). Setting: **LSFG model** (Auto / LSFG 4 /
LSFG 3.1) beside the other LSFG Native options and in the in-game menu (Rust compositor only); Auto = LSFG 4 when
the cache has it. Test env: `BANNER_LSFG_MODEL=auto|4|3.1`, `BANNER_LSFG4_FP16=0` (full precision),
`BANNER_LSFG4_FP16_ONLY=405,406,…` (half precision on these stages only), `BANNER_LSFG4_SECONDARY=0` (prepass
recorded every frame instead of replayed).

Proven offline only: cache build from the 3.3 DLL (32/32 translated + valid, 28 in half precision); the whole
engine through its public API on lavapipe with sync validation (`framegen/tests/lsfg_host_vulkan.rs`): correct
interpolated positions at 2x/3x/4x, RGBA8 and RGBA16F, live switch 4 <-> 3.1, 0 validation errors. Half-precision
stage 431 crashes lavapipe (its half `exp2`), so run it on the device first.

On the device check, in this order:
1. Logcat `LsfgDll` after the cache build: `cached 25 LSFG 3.1 modules (dxbc-translated) and LSFG 4 ready (32 full,
   28 half precision)` and the conversion time (`liblsfg4fp16.so` must load: `half precision by SPIRV-Tools …`).
2. Session log (area framegen): `LSFG 4: 32 pipelines made in … ms, half precision on 28 of 32 stages` and
   `LSFG Native runs LSFG 4 (half precision) at WxH … prepass recorded once and replayed`; no `LSFG 4 cannot run`.
3. Picture: no garbage, no black frames, moving objects solid (compare LSFG 3.1 in the same scene). If wrong,
   retry with `BANNER_LSFG4_FP16=0`; if that is right, bisect with `BANNER_LSFG4_FP16_ONLY` (start with all but 431).
4. Pacing as LSFG 3.1 was proven (60/2x = 120, 30/4x = 120, 0 late) and the GPU time per real frame at 2x flow 0.5
   and 0.8 (LSFG4-Android: ~24 ms on an S25 at 2x flow 0.5 with half precision).
5. Drawer readout starts with `LSFG 4 ·`; switching the model in-game rebuilds the chain (one short hitch).
6. Logcat for FATAL; Classic Wayland and X11 LSFG Native still run 3.1 from the new cache.

### LSFG tuning switches (round 2, branch feat/lsfg4-native)

First device test (Odin, DiRT, 60 cap, 2x, flow 0.80, Panel 1920x1080): LSFG 4 ran correctly but too heavy
(103-105 shown, game 56/s, 336-360 late per 10 s, GPU 89-91 %); LSFG 3.1 with the same settings 119.3 shown.
The 18-19 ms "scene CPU p99" is time inside vkQueuePresentKHR, not recording: the perf line's `present`
column was 6.09 ms p50 per present (2 presents per shown real frame = ~12 ms per scene; render_scene p50
9.86 ms over all scenes) with LSFG 4 against 2.08 ms with 3.1, so present blocks for longer the more GPU
work the frame carries. Frame generation's own recording is ~0.003 ms per frame (release build, prepass
replayed). The new GPU time line gives the GPU side.

All switches go in the game's (or container's) environment variables; they are read when the session's
engine starts (relaunch to change), except the LSFG model / Motion detail settings, which switch live.
The cache is version 3 now: the first launch rebuilds it once.

| Switch | What it does |
|---|---|
| `BANNER_WLRS_FG_AUTOSTART=2` (3, 4) | arms frame generation at launch at that multiplier, no menu needed; the game's own engine, model, motion detail and flow (session only, not saved) |
| `BANNER_WLRS_FG_FLOW=0.5` (0.25..1.0) | flow scale for the engines instead of the game's setting (logged) |
| `BANNER_WLRS_FG_FIRST=0` / `1` | with screen effects on: frame generation always after / always before them. Unset = LSFG 4 and 3.1 before them when that costs less, everything else after (log line `order:`) |
| `BANNER_LSFG_MODEL=4` / `3.1` / `auto` | which LSFG model runs |
| `BANNER_LSFG4_FP16=0` | LSFG 4 in full precision |
| `BANNER_LSFG31_FP16=1` | LSFG 3.1 in half precision (23 of 25 shaders; default off) |
| `BANNER_LSFG4_BARRIERS=global` | LSFG 4 with one full memory barrier per batch (the first round's way) instead of the precise ones |
| `BANNER_LSFG4_REFINED=1` (2, 3) | LSFG 4 motion detail = refined motion levels (default 3; = the Motion detail setting) |
| `BANNER_LSFG4_SECONDARY=0` | LSFG 4 prepass recorded every frame instead of replayed |
| `BANNER_LSFG4_FP16_ONLY=402,405,…` | half precision only on these LSFG 4 stages (bisecting a bad stage) |
| `BANNER_WLRS_FG_GPU_TIMES=0` / `BANNER_WLRS_FG_GPU_WINDOW=5` | GPU timestamps off / summary window in seconds (default 10) |

Read per run, session log area framegen: `GPU time last 10 s (N frames measured): LSFG 4 (half precision,
motion detail 3, precise barriers, flow 0.80, 1920x1080) on N real frames with 1.00 generated each: p50 X / p99 Y
ms per real frame (per real frame part …, generated frames …); … | frame command buffer … | frame generation CPU
recording …`, plus the usual `stats` / `perf` lines (shown fps, late, present ms). The drawer readout shows
the same p50 as "x.x ms/frame GPU".

A/B env lines (always with `BANNER_WLRS_FG_AUTOSTART=2` or `=3` and LSFG Native as the game's engine; one
line per run):
```
BANNER_LSFG_MODEL=3.1                                   # 3.1 reference
BANNER_LSFG_MODEL=3.1 BANNER_LSFG31_FP16=1              # 3.1 half precision
BANNER_LSFG_MODEL=4 BANNER_WLRS_FG_FLOW=0.8             # LSFG 4 as tested
BANNER_LSFG_MODEL=4 BANNER_WLRS_FG_FLOW=0.65
BANNER_LSFG_MODEL=4 BANNER_WLRS_FG_FLOW=0.5
BANNER_LSFG_MODEL=4 BANNER_LSFG4_FP16=0                 # LSFG 4 full precision
BANNER_LSFG_MODEL=4 BANNER_LSFG4_BARRIERS=global        # old barriers
BANNER_LSFG_MODEL=4 BANNER_LSFG4_REFINED=2
BANNER_LSFG_MODEL=4 BANNER_LSFG4_REFINED=1
BANNER_LSFG_MODEL=4 BANNER_LSFG4_SECONDARY=0            # recorded every frame
```
Capture 720p vs Panel stays the Capture resolution setting.

Offline (lavapipe, validation + sync validation, `framegen/tests/lsfg_host_vulkan.rs`): every line above
interpolates the test square correctly with 0 validation errors (2x/3x/4x, motion detail 1/2/3, RGBA8 and
RGBA16F for 3.1 half precision). Precise barriers remove little: at 1920x1080 flow 0.8, 131 batches per
frame, 1 needs no barrier and 3 only an execution dependency, the rest still need their memory barrier.

## Known gaps (not built yet)
- Compositor/protocol: damage rectangles, SUBOPTIMAL returns, HDR fail/retry, plain dma-buf / wl_shm fallback for
  the Rust adapter.
- One Horizon Zero Dawn run hit an intermittent Wine heap/critical-section deadlock before its first frame (not
  repeated in 3 later runs; Wine side, not the compositor).
- GTA IV "Start" does not load the game here (Social Club / this copy; same on Classic).

## Switches
`BANNER_WAYLAND_ENGINE=rust|classic`; Rust compositor `BANNER_WLRS_*` (PRESENT, CHOREOGRAPHER, FRAME_TIMELINE,
COMMIT_LATCH, BACK_PRESSURE, GPU_FENCES, PRESENT_TIME, LATCH_READY, FIFO, CAP_PERIODS, OCCLUSION, ADPF, REUSE_TX,
STATS, DMABUF_V5, XDG_V6, COMPAT, FG_FIRST, FG_TIMELINE, CURSOR_SHAPE) set per game/container env (=0 turns a default
off). Adapter: the Classic `WRAPPER_*` / `BANNER_*` env (see docs/wayland-rust/adapter-nonadreno-progress.md) plus
`BANNER_VKRS_*`. LSFG: `BANNER_LSFG_MODEL`, `BANNER_LSFG4_FP16`, `BANNER_LSFG4_FP16_ONLY`, `BANNER_LSFG4_SECONDARY`,
`BANNER_LSFG4_BARRIERS`, `BANNER_LSFG4_REFINED`, `BANNER_LSFG31_FP16`; frame generation tests: `BANNER_WLRS_FG_AUTOSTART`,
`BANNER_WLRS_FG_FLOW`, `BANNER_WLRS_FG_GPU_TIMES`, `BANNER_WLRS_FG_GPU_WINDOW`.
