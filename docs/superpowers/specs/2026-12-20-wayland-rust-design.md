# Bannerlator Wayland in Rust — compositor + adapter as one pair (design)

Date: 2026-12-20. Branch: `feat/wayland-rust` (ONE branch for everything). Owner: The412Banner. Status: approved by the user
("build it all ... completely in rust ... use our current wayland as a guide ... if we can rebuild the adapter in rust also do it,
so it's like 2 puzzle pieces coming together"), building overnight 12-20/21.

## Why
Bannerlator's Wayland path is our own C compositor (`app/src/main/cpp/waylandcomp`, ~17k lines of our code) plus the "adapter"
(a Mesa-based bionic Vulkan ICD wrapper, `assets/wayland/adapter/libvulkan_wrapper.so`, source The412Banner/bionic-vulkan-wrapper
bbce5d5). The user wants both rebuilt in Rust, using the current code as the guide (no blind rewrite), improved and updated:
better frame timing and lag, better compatibility, efficiency, and the two pieces designed to fit each other. Bannerlator only
(DroidDeck maybe later). Game speed itself is not expected to change (GPU/translator/driver bound); the wins are pacing, latency,
fewer buffers, robustness, compatibility.

## Goals
- G1 Drop-in Rust compositor `libbannerwayland_rs.so`: SAME JNI contract as `libbannerwayland.so` (every
  `Java_com_winlator_star_wayland_WaylandCompositor_*` + framegen JNI), same env contract, same session-log lines that tools grep.
- G2 Rust adapter `libvulkan_banner_rs.so`: a Vulkan ICD for the game process that loads the picked driver underneath exactly like
  the current adapter and gives the game a Wayland WSI that talks to the Rust compositor over our new private protocol.
- G3 New timing built in (see Improvements). G4 Compatibility protocols added. G5 Parity: everything the C path does today
  (zero-copy SurfaceControl layer, HDR, Qualcomm System driver, upscalers/effects, frame generation LSFG + WFG, cursor, keyboard,
  touch, clipboard, text input, desktop mode, fps limit, scale modes, UBWC, logs, driver probe).
- G6 Switch: one setting "Wayland engine: Classic / Rust" (both pieces together), default Classic; env override
  `BANNER_WAYLAND_ENGINE=rust|classic` per shortcut/container. Classic stays untouched as fallback.
- G7 Tests: host unit tests (cargo test in the aarch64 Linux container); device: DiRT Showdown built-in benchmark A/B
  Classic vs Rust, GTA IV, Horizon Zero Dawn; logcat FATAL check; measured lag/pacing numbers.

## Non-goals / anti-goals
- No change to the Classic C compositor or the Classic adapter (except nothing). No change to Wine layers, Turnip builds, DroidDeck.
- Do not rewrite third-party code we only vendor (DXBC translator used by LSFG shader conversion, adrenotools, bcdec-like
  decoders may be ported only if small); our own code goes Rust. GPU shaders (SPIR-V) stay byte-identical.
- Anti-goal: a Rust path that is "done" but loses a Classic feature silently. Every missing parity item is listed in the log.
- Anti-goal: copying code from Pipetto DisplayX (no licence) or TurnipOS APK (no licence) — ideas only, own code.

## Constraints
- Android NDK APIs newer than minSdk are loaded with dlsym at runtime (SurfaceControl API 29, setFrameTimeline 33,
  setEnableBackPressure 31, AChoreographer_postVsyncCallback 33, APerformanceHint 33, ASurfaceTransactionStats present fence 29).
  Odin 3 = Android 15 (API 35) has all.
- Rust 1.99.1 (= CI RUST_TOOLCHAIN), target aarch64-linux-android (API 26 link level). Crates: wayland-server/wayland-backend
  (PURE Rust server backend, no C libwayland), wayland-protocols (+ -wlr), wayland-client with system backend in the ADAPTER
  (it must use the game's C libwayland-client objects handed in by winewayland: wl_display*/wl_surface*), ash (Vulkan), jni, libc,
  ndk-sys or own FFI.
- Licences: Ludashi (GPL-3.0) items may be ported with credit to StevenMXZ; Mesa (MIT) ideas/code with credit; Pipetto DisplayX and
  TurnipOS APK = ideas only. BL is GPL-3.0.
- Local fast loop on the Odin: build with the local toolchain, root-swap the .so into the installed app
  (`/data/app/.../lib/arm64/libbannerwayland.so`, extractNativeLibs=true) and the adapter into `files/wayland_adapter/<sha12>/`,
  backups first. Final build via GitHub Actions (`_build.yml`, pattern of libblsteam), installed on the Odin.

## Approaches considered
1. Port the C compositor file-by-file into Rust (same structure). + low risk of missing behaviour; − carries old design limits
   (tick-based present, CPU fence waits, wall-clock limiter) into the new code.
2. Smithay-based compositor. + mature Wayland state helpers; − built around Linux DRM/udev/EGL backends, heavy, our Android
   backend + private protocols fight its abstractions.
3. (CHOSEN) Fresh Rust architecture on wayland-server (pure Rust), behaviour taken from the C code via the maps
   (docs/wayland-rust/current-compositor-map.md, current-adapter-map.md) as the spec, plus the new timing design; adapter as a
   thin pass-through ICD with its own WSI speaking our private protocol. Picked because it keeps every Classic behaviour (maps =
   checklist) while letting the present path be redesigned around vsync, fences and real present times.

## Architecture
Workspace: `app/src/main/cpp/waylandrs/` (cargo workspace)
- `proto/` (crate `bwl_proto`): our protocol XMLs (banner_ahb_v1 v3 unchanged, banner_desktop_v1 v2 unchanged, NEW
  banner_present_v1) generated for server (compositor) and client (adapter) with wayland-scanner macros.
- `common/` (crate `bwl_common`): Android FFI with runtime dlsym (AHardwareBuffer incl. send/recv handle over socket, sync_file
  merge/info/poll, ASurfaceControl/ASurfaceTransaction, AChoreographer, APerformanceHint, ANativeWindow), logging (same file
  paths + formats as Classic, plus logcat tag), monotonic time helpers, fence helpers.
- `compositor/` (cdylib `bannerwayland_rs`): threads = (W) Wayland thread: event loop over the socket, client state,
  protocol handlers; (P) present thread with its own ALooper: AChoreographer vsync callbacks drive presentation, owns Vulkan
  (ash) + SurfaceControl; JNI callers only write atomics / channels. Modules: globals, surface/commit state (double-buffered per
  protocol rules incl. fifo/commit-timing barriers), xdg-shell, seat/input, data-device/clipboard, text-input, color management,
  dmabuf/shm/AHB import, composition (multi-window + cursor + occlusion skip), effects chain (same SPIR-V), frame generation (LSFG
  + WFG host code in Rust; vendored DXBC translator via FFI if needed), HDR compose/encode, SurfaceControl layer path, Vulkan
  ANativeWindow swapchain path, driver load (adrenotools/System, same as vk_loader.c/driver_probe.c), JNI.
- `adapter/` (cdylib `vulkan_banner_rs`): Vulkan ICD (vk_icdNegotiateLoaderICDInterfaceVersion, vk_icdGetInstanceProcAddr,
  vk_icdGetPhysicalDeviceProcAddr). Loads the real driver the same way as the Classic adapter (map). Pass-through: device-level
  commands not intercepted return the driver's function pointers (zero overhead). Intercepts only: instance/physical-device
  queries (extension/feature/property fix-ups the Classic adapter does, per map), surface + swapchain (WSI), memory mapping where
  placed mapping must be emulated for 32-bit WoW64, and whatever else the map marks as required for parity on Adreno
  (BCn emulation etc. for non-BC GPUs = later stage, Classic remains default there).

## The pair: banner_present_v1 (new private protocol, compositor <-> Rust adapter)
- Global `banner_present_manager_v1` v1. Events on bind: `display(refresh_ns, width, height, flags)` (flags: hdr capable,
  zero_copy wanted), `zero_copy(enabled)` on change. Request `get_swapchain(new_id, wl_surface)`.
- `banner_present_swapchain_v1`: requests `add_image(socket_fd AHB handle, width, height, format, usage_hi/lo)` (image index =
  order added), `present(image, present_id_hi/lo, acquire_fence fd, desired_ns_hi/lo (0 = asap), mode(fifo|mailbox|immediate),
  flags)`, `set_hdr(...)` / colour space, `destroy`. Events: `release(image, release_fence fd)` (fd may be -1 = idle now),
  `presented(present_id_hi/lo, time_ns_hi/lo, refresh_ns, flags: zero_copy|composited|discarded)` with REAL on-screen time,
  `vsync(next_ns_hi/lo, deadline_ns_hi/lo, interval_ns)` (sent when the client requested pacing), `configure(width, height)`,
  `retired(reason)` (mode/size change -> client returns VK_ERROR_OUT_OF_DATE_KHR).
- Buffers never go through wl_buffer/dmabuf for our adapter: the compositor imports the AHB into Vulkan
  (VK_ANDROID_external_memory_android_hardware_buffer) for composition and puts it straight on the SurfaceControl layer when
  zero-copy applies. Fences are sync_files both ways; nobody waits on the CPU.
- The Rust adapter implements FIFO with real pacing from `vsync`/`presented` (min 3 images; 2 for MAILBOX-like low latency when
  safe), VK_KHR_present_id + present_wait from `presented`, oldSwapchain handled safely (TurnipOS 0006 lesson).
- The Rust compositor ALSO keeps serving every other client exactly like Classic: banner_ahb_v1 v3 (Classic adapter, our Wayland
  Turnip), plain linux-dmabuf, wl_shm, plus wp_fifo_v1 + wp_commit_timing_v1 for Mesa-main WSI clients.

## Improvements built in (sources: docs/wayland-rust/research-*.md)
1. Vsync-driven present thread: AChoreographer_postVsyncCallback; every transaction tagged with ASurfaceTransaction_setFrameTimeline
   (vsync id); copy path aims presents at frame-timeline expected present time.
2. Zero-copy frames go on screen at commit (no wait for next tick), with setEnableBackPressure for FIFO clients.
3. No CPU fence waits: GPU fences handed to SurfaceFlinger as acquire fences; composited frames use double-buffered intermediates.
4. Real on-screen time: ASurfaceTransactionStats present fence signal time (layer path), VK_GOOGLE_display_timing when available
   (copy path) -> wp_presentation + banner_present.presented. Frame callbacks stay at submit (Classic behaviour).
5. Latch-when-ready: only latch a buffer whose acquire fence has signalled by the deadline, else keep the previous one (no screen
   stall behind a slow game frame).
6. wp_fifo_v1 + wp_commit_timing_v1 globals (proper barriers + target times).
7. Frame cap aligned to the real refresh period (N refreshes) instead of wall-clock 1e9/limit; cap+3 % hint for vsync-off.
8. Occlusion skip for windows fully under an opaque one (Ludashi idea, port with credit).
9. ADPF session on the present thread with the full frame CPU time as work duration.
10. Cursor on its own SurfaceControl child layer moved with setPosition (fallback: composited cursor).
11. Reuse one transaction object; only changed layer properties sent.
12. Compatibility globals: wp_cursor_shape_v1, zxdg_output_manager_v1, wp_fractional_scale_v1, wp_pointer_warp_v1,
    wp_single_pixel_buffer_v1, wp_alpha_modifier_v1, wp_content_type_v1, xdg_wm_base v6, linux-dmabuf v5 feedback, wl_fixes.
13. Polite quit: xdg_toplevel.close to the game's toplevel with a 5 s grace before kill (where the Java side asks to quit).
14. FG + upscaler order option: frame generation at game size then upscale (new) vs upscale then FG (Classic order), measured.
15. Stats line every 10 s in the session log: present-to-present p50/p99/max, latch ms, late/held counts, zero-copy share, lag
    (commit -> on-screen) p50/p99.

## Stages (build all, then test; each stage compiles + host tests)
S0 workspace + CI step + Java switch plumbing. S1 compositor core (globals, xdg, seat input, shm/dmabuf import, Vulkan
composite to ANativeWindow, JNI parity, logs). S2 zero-copy layer path + banner_ahb_v1 v3 + fences + release. S3 timing
(Choreographer thread, frame timeline, back-pressure, real present time, fifo/commit-timing, latch-when-ready, cap, ADPF, stats).
S4 Rust adapter (ICD, driver load, pass-through, WSI on banner_present_v1, present_id/wait, placed memory, HDR metadata).
S5 parity features (HDR, effects chain, frame generation, cursor layer, clipboard, text input, desktop mode, icon, scale modes,
UBWC, driver probe). S6 compatibility globals. S7 device tests + A/B + fixes. S8 CI build + install + report.

## Left to the builder
Exact module split, crate versions, error types, internal data structures, thread primitives; anything the maps mark UNCLEAR is
resolved by reading the C source and noted in the progress log.
