# Research: Ludashi DisplayX (StevenMXZ) + Pipetto DisplayX — ideas for the Rust compositor

Sources: StevenMXZ/Winlator-Ludashi branch 5.0 @ 88d076db (GPL-3.0: may port with credit to StevenMXZ);
Pipetto-crypto/DisplayX master @ adfb6f1e (NO licence file: ideas only, write our own). Our code: BL origin/main b1d2fc6f.
Read-only research 2026-12-20; nothing measured on a device.

## Take (best first)
1. **Tie each SurfaceControl transaction to a vsync id (ASurfaceTransaction_setFrameTimeline).** Ludashi: Choreographer.postVsyncCallback
   -> preferred timeline vsync id (NativeX11View.java:183-208, native_jni.cpp:125); draw at most once per new id (native_screen.cpp:834-836);
   tag transaction (native_displayx_renderer.cpp:462); NDK AChoreographer_postVsyncCallback variant displayx.cpp:124-148, :594-601.
   Ours: Java postFrameCallback only (XServerDisplayActivity.java:11673-11681), frame time dropped (compositor.c:3182), no timeline in sc_layer.c.
   Rust: own looper thread with AChoreographer; same callback gives expected present time + deadline for wp_fifo_v1 / commit-timing.
2. **Zero-copy frames go on screen at commit, not next tick** (up to 1 refresh less latency). Ludashi non-paced mode wakes at present
   (displayx.cpp:307, :379-383). Ours: commit marks dirty, waits for tick (compositor.c:3159-3171, :3174-3189).
   Pair with **ASurfaceTransaction_setEnableBackPressure** for FIFO swapchains (native_displayx_renderer.cpp:283-285, displayx.cpp:427-432; API 31+).
3. **No CPU wait on the copy/blit path: hand the GPU fence to SurfaceFlinger as acquire fence.** Ours: vkp_blit_image waits up to 1 s on CPU
   (vk_present.c:2336) then sets buffer with no fence (sc_layer.c:795-796); effects/FG/HDR pass frames always waited (vk_present.c:71-73).
   Ludashi dups the fence (native_displayx_renderer.cpp:248-250); Pipetto merges present waits into one fence (displayx_layer.cpp:1479-1518).
   Needs double-buffered intermediate images.
4. **Report real on-screen time** (own design): in transaction completion (sc_layer.c:246) read ASurfaceTransactionStats_getPresentFenceFd /
   latch time -> fence signal time -> wp_presentation presented time. Ours reports at submit (compositor.c:3121-3130) / GPU retire (:1253).
   Keep frame callbacks at submit (completion arrives a frame late, sc_layer.c:154-156).
5. **Occlusion skip**: drop any layer fully covered by an opaque upper layer (Ludashi native_displayx_visibility.h:7-30, port with credit).
   Ours only skips the black clear (vk_present.c:2017-2032); every draw still copied (:2053-2061).

## Smaller
- ADPF session on the compositor thread (Ludashi native_displayx_renderer.cpp:355-360, :491-494, :528; displayx.cpp:387-398) — report FULL
  frame CPU time (theirs reports <1 ms transaction time, so it does little). Game threads already have one (GameThreadHints.kt:57-116).
  RM12 ignored ADPF in the game-thread test.
- Cursor on its own SurfaceControl layer moved with setPosition (displayx.cpp:467-541, z top :828), skip invisible cursors
  (native_displayx_renderer.cpp:431-448). Ours = app overlay view (compositor.c:549-563). Costs a plane.
- No black base buffer under layers (native_displayx_renderer.cpp:351-354); ours posts one (compositor.c:3091-3097). Unverified gain.
- Cache per-layer state + reuse one transaction object (native_displayx_renderer.cpp:205-293, :399, :488). We already send only changes
  (sc_layer.c:598-685) but create a new transaction per frame + resend transparency (sc_layer.c:791, :797, :866, :871).
- Already have: blit opaque fast path (vk_present.c:2017-2025), deferred per-slot frees (vk_present.c:76-88, compositor.c:1170-1184),
  scan-out alloc fallback (sc_layer.c:396-420), richer HDR (sc_layer.c:651-715).
- Skip: command-buffer cache (microseconds).

## Their bugs — do NOT copy
- On completion they release the image that was just put on screen (Ludashi native_displayx_bridge.cpp:212-214, displayx.cpp:451-455;
  Pipetto displayx_layer.cpp:161-163) with no release fence -> game can draw into the shown buffer. Ours frees the PREVIOUS buffer with its
  release fence (sc_layer.c:246-264, ahb_swapchain.c:139-166) — keep ours.
- Pipetto mailbox never waits for a free image (displayx_layer.cpp:1325-1345), signals acquire with empty submit (:1348-1356).
- Pipetto swapchain images request CPU access (displayx_layer.cpp:1157-1161) -> no UBWC on Qualcomm.
- Ludashi "precise presentation" = fixed clock grid, not real vsync (native_displayx_renderer.cpp:468-474).
- Ludashi never clears HDR metadata on SDR switch (native_displayx_renderer.cpp:274-282).
- winlator/renderer display socket lacks same-user check (displayx.cpp:217-226).

## Not verified
Device behaviour of frame timeline / back-pressure / present fences (API docs only); full native_screen.cpp, VulkanRendererContext.cpp;
whether SurfaceFlinger already culls our black base layer; scRGB in our layer path.
