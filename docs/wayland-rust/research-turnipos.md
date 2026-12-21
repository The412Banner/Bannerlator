# Research: TurnipOS display side — ideas for the Rust compositor + adapter

Sources: turnipos/releases runtime pc-20261220-3 source tarballs (guest runtime GPL-3.0-or-later; Mesa patches MIT) extracted to
/tmp/recon-turnipos-1797820240/; libpcnative.so string tables from pc-55.apk (v0.1.48, NO licence/source = ideas only),
/tmp/recon-turnipos-apk-1797820619/. Their compositor source (apps/pc/src/main/cpp/acquire.h, displaybuf.h, steaminput.h) is NOT public.
Read-only 2026-12-20; nothing run.

1. **Real present times on the copy path**: Vulkan swapchain on the Android window + vkGetPastPresentationTimingGOOGLE
   (VK_GOOGLE_display_timing); each present aimed at a vsync with AChoreographer_postVsyncCallback +
   AChoreographerFrameCallbackData_getFrameTimelineExpectedPresentationTimeNanos / ...DeadlineNanos (APK, idea).
   Ours: compositor.c:1129-1145 sends our clock as "presented"; ZERO_COPY_SPIKE.md:180-181 "later".
2. **wp_fifo_v1 + wp_commit_timing_v1** globals (APK, debug switches; log "no wp_fifo_v1 ... Mesa's FIFO swapchains take 4 images").
   Ours: none (compositor.c:4613-4618). Our shipped adapter (bbce5d5f) has NO client code for them (FIFO waits on frame callbacks,
   wsi_common_wayland.c:2168-2171) -> only Mesa-main WSI (our Wayland Turnip) would use them; our Rust adapter must speak our timing.
   Game side (GPL): force FIFO (fixes.json:31); caps 30-90: DXVK maxFrameLatency=2 + syncInterval=1, VKD3D_SWAPCHAIN_LATENCY_FRAMES=2
   (turnipos-run:1028-1062).
3. **Frame cap follows the panel's real refresh period**: compositor paces "every N refreshes"; adaptive panels get the game rate
   (Surface.setFrameRate / preferredDisplayModeId); vsync-off games: DXVK limiter = cap + 3 % (turnipos-run:986-1006) because a "60 Hz"
   panel ticks ~16.61 ms. Ours: wall clock 1e9/limit (compositor.c:503-530) -> likely a repeated frame every ~5 s (not measured).
4. **Late latch / latch-when-ready**: take a game frame only once its GPU work is done (timeout), latch as late as possible, disable late
   latch for a while after 2 misses/s (APK idea). Ours waits for the game's frame on the GPU inside our submit (vk_present.c:2327); no
   "keep old frame if new not ready" -> a slow game frame delays the whole screen update.
5. **Turnip KGSL queue priority** (Mesa patch 0002, MIT, tu_knl_kgsl.cc: HIGH -> ring 1). Ours requests HIGH (vk_present.c:553-567) but
   Banners-Turnip A8xx (3e6f88b4) lacks the patch -> likely no effect (inferred). Driver-side, not in this branch.
6. **Game-side WSI fixes (MIT)**: 0006 swapchain rebuild through winewayland crash = old_chain used without liveness check (our adapter
   bbce5d5f wsi_common_wayland.c:2458-2490 reads old_chain fields unchecked) -> Rust adapter must handle oldSwapchain safely;
   0011 X11 software path never signals present_id (X11 only); 0008 mutable-format swapchain without format list (known).
7. Smaller: polite quit via xdg_toplevel.close + 5 s grace (game_end.py:1-30, GPL; ours never sends close); show only windows of given
   pids (nativeSetPresentPids, launcher.py:1-5); black-screen detector from compositor samples (blackscreen.py); black-frame insertion;
   DD-Turnip display-buffer requests on the Wayland socket told apart by first 4 bytes (0005, GPL); 10 s stats line
   (present-to-present p50/p99/max, latch ms, late + held counts).

Ours already ahead: HDR/colour management, SurfaceControl zero-copy, cursor-shape etc. (they have none), ADPF (absent there).
Not verified: their compositor internals beyond strings; why wp_presentation is off by default there; whether HIGH priority works on our
Turnip; our 5-second stutter.
