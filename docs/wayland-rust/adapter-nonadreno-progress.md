# Rust adapter: non-Adreno parity (BCn, Mali, ARM blob) — progress

Job: make the Rust Vulkan adapter (`app/src/main/cpp/waylandrs/adapter`, branch `feat/wayland-rust`,
started at HEAD 5af9c09a) handle Mali (blob + PanVK), Xclipse, PowerVR and any GPU without BCn like the
Classic Wayland adapter (Pipetto-crypto/mesa ecdd0da8 + banner patches bbce5d5) and the X11 wrapper do.
Adreno behaviour must stay as it is. Nothing committed, pushed, installed or launched by this job.

Sources read (data only, nothing run):
- Pipetto mesa ecdd0da8c47b67892b0077130a0152ba924919cb `src/vulkan/wrapper/*` + `src/vulkan/wsi/*`
  (sparse fetch in `/tmp/recon-pipetto-mesa-1797850114`).
- The412Banner/bionic-vulkan-wrapper bbce5d5 `banner/mali/banner_mali.h`, `banner/build_wayland_wrapper.sh`
  (`/tmp/recon-bvw-*`).
- X11 wrapper `/root/re/x11-wrapper/x11-libvulkan_wrapper.so`: same Pipetto family; symbol sizes show only
  `wrapper_CmdCopyBufferToImage` (v1) and `wrapper_GetPhysicalDeviceFormatProperties` (v1) are real
  intercepts (the v2 symbols are size 0).

## Status (update as items finish)

| # | item | state |
|---|---|---|
| 1 | progress file | done |
| 2 | bcdec port to Rust (`adapter/src/bcn/decode.rs`, `tables.rs`) + `adapter/licenses/bcdec-LICENSE.txt` | done |
| 3 | byte-exact test vs bcdec C (`adapter/tests/bcdec_ref/{bcdec.h,harness.c}`, host cc, test only) | done, ~245k blocks, 10 decoders |
| 4 | BCn mode/auto + format props v1/v2/v3 + image format props v1/v2 (`bcn/mod.rs`) | done |
| 5 | image/view/buffer/memory-map tracking, per-command-buffer staging lifetime | done |
| 6 | CmdCopyBufferToImage + CmdCopyBufferToImage2(KHR) CPU decode, threads, cache, mark (`bcn/region.rs`) | done |
| 7 | Arm blob SPIR-V edits + shader dump (`spirv.rs`) | done |
| 8 | Mali switches (`mali.rs`, `instance.rs`, `wsi.rs`) | done |
| 9 | Arm blob fakes/hides, forced features v1+v2 (+ masked at create), texel alignment (non-Adreno), clvk, imageCompressionControlSwapchain, WRAPPER_VK_VERSION raise + promoted names + Vulkan12/13 features (`promote.rs`) | done |
| 10 | WSI: Arm RGBA-first, WRAPPER_SURFACE_FORMAT, MESA_VK_WSI_DEBUG sw/linear, non-QTI gralloc -> AHB import | done |
| 11 | WRAPPER_LOG_LEVEL / WRAPPER_LOG_FILE (`wlog.rs`) | done |
| 12 | build (zero warnings, NEEDED libc/libdl/libnativewindow/liblog, 3 exports) + 49 host tests | done |

## Resume point
All items done; only the final report is left. Files touched (all uncommitted): adapter/src/{bcn/*, spirv.rs,
mali.rs, wlog.rs, promote.rs, env.rs, instance.rs, device.rs, memory.rs, wsi.rs, gralloc.rs, lib.rs},
adapter/licenses/bcdec-LICENSE.txt, adapter/tests/bcdec_ref/*.

## Decisions / differences from Classic
- BC6H -> R16G16B16A16_SFLOAT, alpha 1.0 (Classic R16G16B16_SFLOAT, not a required sampled format).
- BC1 RGB formats get alpha 1.0 (bcdec's BC1A texel alpha is 0; Vulkan says BC1 RGB has no alpha).
- BC4/BC5 SNORM read as signed (Classic's bcdec build on AArch64 read them through unsigned `char`: wrong
  values on device). Reference test compiles bcdec with -fsigned-char; without it only BC4/BC5 SNORM differ
  (checked: unsigned vs signed char harness differ only in those two).
- Both copy commands (v1 + v2/KHR) decoded; Classic only v1 (DXVK 2.x/vkd3d record v2).
- Format properties v2 (+ VkFormatProperties3, DRM modifier lists zeroed) patched too; emulated formats
  report exactly SAMPLED|BLIT_SRC|FILTER_LINEAR|TRANSFER_DST|TRANSFER_SRC (Classic: OR of the first four
  into the app's uninitialised struct, no TRANSFER_SRC). No host-image-copy bit, so DXVK uses buffer copies.
- Image format queries (mode >= 2) answer for the replacement format with sampleCounts = 1; advertise-only
  mode keeps Classic's made-up numbers with its 1D test and maxMipLevels off-by-one fixed.
- Auto mode (3) on non-Samsung drivers emulates only BC formats the driver cannot sample (textureCompressionBC
  + SAMPLED_IMAGE); Classic emulated all 16 even when native. Samsung rule (BC1-3 native) kept exactly.
- Region decode honours bufferRowLength/bufferImageHeight, depth slices, array layers, partial edge blocks
  (Classic: one tight slice, whole blocks written past the buffer).
- Source read: the app's own mapping is used when the memory is mapped (DXVK maps for good; Classic called
  vkMapMemory again on mapped memory), else a temporary driver map like Classic.
- Staging: suballocated 4 MiB+ chunks per command buffer, recycled at Begin/Reset/Free/pool reset/pool
  destroy, pool kept <= 64 MiB (Classic: one buffer+allocation per region, freed only in vkWaitForFences).
- MUTABLE BC images keep MUTABLE when the view list maps to >= 2 replacement formats (DXVK typeless
  UNORM+SRGB); Classic dropped MUTABLE always (SRGB views of UNORM image then invalid).
- Cache file name adds format and size: `<exe>_<xxh64>_<fmt>_<w>x<h>x<slices>.cache` (Classic `<exe>_<hash>`
  could hand one texture's pixels to another of the same byte size).
- Decode stays at record time (Classic). A D3D12 game that writes its upload buffer after recording the copy
  gets old data, as with Classic.
- Command buffers stay the driver's (pass-through); Classic fell back to full wrapping whenever BCn was on.
  The CB-level hooks find their device through a table filled in vkAllocateCommandBuffers.
- SPIR-V walk bounded by word count, magic checked (Classic passed bytes, read past the module).
- Texel-buffer alignment 1 only off Adreno (keeps the proven Adreno path unchanged).
- WRAPPER_VK_VERSION now raises too (Classic); then promoted core names fall back to KHR/EXT/AMD names and
  Vulkan12/13Features are filled from the extension structs (Classic via Mesa runtime) and handed to the
  driver as extension structs with the extensions enabled (Classic dropped them at vkCreateDevice).
- Non-QTI gralloc (non-Adreno only): AHB import instead of dma-buf (only CPU-linear worked before).
- MESA_VK_WSI_DEBUG=sw: no wl_shm in banner_present_v1 -> zero-copy off + linear buffers + CPU wait per
  present (closest); `linear` -> linear buffers.

## Not done in the adapter (needs protocol / compositor work outside adapter/)
- Damage rectangles: banner_present_v1 has no damage request; ignoring VkPresentRegionsKHR is allowed by
  VK_KHR_incremental_present (whole image presented).
- SUBOPTIMAL: Classic's trigger (dma-buf feedback modifier change) has no AHB equivalent; returning it on
  `configure` would make games rebuild forever when they keep their size.
- HDR fail/retry: set_color has no failure event.
- Plain dma-buf swapchain fallback / wl_shm: banner_present_v1 carries AHardwareBuffers only.

## Env skipped on purpose
- WRAPPER_LAYER_PATH + WRAPPER_LOG_LEVEL=validation: needs private libgraphicsenv symbols and the
  validation layer; debugging only, the app never sets it.
- WRAPPER_BLIT, WRAPPER_MAX_IMAGE_COUNT: X11 / Android WSI only (Classic's Wayland path ignores them too).
- WRAPPER_BCN_ASTC: neither Classic nor the X11 wrapper reads it.

## Build and test
```
. /root/.cargo/env; cd /root/src/bl-wlrs/app/src/main/cpp/waylandrs
CARGO_TARGET_DIR=target-adapter cargo build --release --target aarch64-linux-android -p bwl_adapter
CARGO_TARGET_DIR=target-adapter cargo test -p bwl_adapter
```
