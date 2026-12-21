# Current Wayland adapter: code map (for the Rust rewrite)

Read-only recon, 2026-12-20. Nothing was built, run or changed. This file maps what the shipped
Wayland adapter (`app/src/main/assets/wayland/adapter/libvulkan_wrapper.so`) does today, so a Rust
version can keep the same behaviour.

## 0. What was read, and the one big surprise

**The shipped adapter is not built from this repo's `src/vulkan/wrapper` tree.** The CI script
fetches a different Mesa tree and patches it while building:

| Ref | What | Where it was read |
|---|---|---|
| `B:` | The412Banner/bionic-vulkan-wrapper @ `bbce5d5fb0c8` (branch `banner/wayland-wsi-system-placed`) | shallow fetch, `/tmp/recon-bvw-*` |
| `P:` | Pipetto-crypto/mesa @ `ecdd0da8c47b` ("wrapper-25", Mesa 25.0). **This is the tree that gets compiled.** Lines quoted are the **unpatched** base | sparse fetch, `/tmp/recon-pipetto-*` |
| `AT:` | Pipetto-crypto/libadrenotools @ `8483dfdaa2ab` (P's meson subproject, `P:subprojects/libadrenotools.wrap`) | shallow fetch |
| `A:` | Bannerlator, this checkout (`bl-wlrs`, HEAD `b1d2fc6f`) | working tree |

- `B:.github/workflows/banner-wayland-wrapper.yml:23-41`: the matrix has 4 legs. `pipetto` and `pipetto-ahb` set `SOURCE=pipetto`. `plain` and `ahb` build this repo's leegao tree (Mesa 24.2).
- `B:banner/build_wayland_wrapper.sh:58-65`: with `SOURCE=pipetto` the Mesa root is `$work/pipetto`, cloned at `PIPETTO_REF=ecdd0da8…` (`:64`, `:152-155`).
- Patch order for the pipetto legs (`:658-668`, `:215-219`): (1) inline python at `:158-213`: old libwayland compat, Android detection off, explicit DRM modifiers, X11 DRI3 modifier query off, one log line per swapchain. (2) KGSL poll fix `:225-244`. (3) pass-through `:251-254`. (4) Mali switches `:260-342`. (5) subgroup props `:358-390`. (6) placed export `:353-356`. (7) `apply_ahb`: `banner/ahb/banner_ahb_wsi_mesa242.py` then `banner_ahb_client_fence.py` (`:392-403`). (8) `apply_hdr`: `banner/hdr/banner_wayland_hdr.patch` (`:405-417`). (9) `apply_system`: `banner/system/banner_wayland_system.patch` (`:419-432`).
- The shipped build is the `pipetto-ahb` leg with all 9 steps. `A:app/src/main/assets/wayland/adapter/adapter.json` says so: "pipetto-ahb-tsafe kgslpoll mali passthrough clientfence subgroups bgra-native hdr system placed-export bbce5d5".
- Binary check of the shipped `.so` (sha256 `57d0651bcedf…`, 2,693,689 bytes): it exports exactly `vk_icdGetInstanceProcAddr`, `vk_icdGetPhysicalDeviceProcAddr` and `vk_icdNegotiateLoaderICDInterfaceVersion`. It holds the strings `Wrapper(%s)`, `wrapper-dispatch: pass-through …`, `banner_ahb_v1`, `wp_color_manager_v1` and `… imported as AHardwareBuffers …`. NEEDED: `libandroid-sysvshm libadrenotools libnativewindow libm libxcb libX11-xcb libxcb-dri3 libxcb-present libxcb-sync libxcb-randr libxcb-shm libwayland-client libdrm libc++_shared libdl libc`. RUNPATH `$ORIGIN`. SONAME `libvulkan_wrapper.so`.
- The files in this repo's `src/vulkan/wrapper` (`bc6.comp`, `bc7.comp`, `s3tc.comp`, `spirv_edit.cpp`, `artifacts.cpp`, `wrapper_image.c`, `make_mask.py`, `vk_unwrapper*.mako`, …) and `src/vulkan/wsi/wsi_common_ahardware_buffer.c` belong to leegao's tree. **None of them is in the shipped adapter.** Section 3.12 lists them only for reference.
- Line numbers for patched code are given as "base `P:` line + the patch script line that changes it". The patched tree was not produced, because the patch scripts are not to be run.

## 1. Loading

### 1.1 How the app installs it and hands it to the game
- Asset `wayland/adapter/libvulkan_wrapper.so`. It is installed on first use to `files/wayland_adapter/<first 12 hex of sha256>/libvulkan_wrapper.so` (0755), next to a generated `icd.json`. Older folders are deleted (`A:…/core/WaylandAdapter.java:68-121`, `:143-158`).
- `icd.json` = `{"file_format_version":"1.0.0","ICD":{"library_path":"<absolute .so path>","api_version":"1.3.0"}}` (`WaylandAdapter.java:130-141`). Slashes are written plain only on Mali GPUs, so winewayland's `pin_icd_library` can pin the library. On other GPUs they stay JSON-escaped (`\/`) and the library is not pinned (`:123-129`, `:100-111`). The CI's own manifest (`api_version 1.3.289`, `B:banner/build_wayland_wrapper.sh:644-652`) is not what the app uses.
- Launch env: `WaylandGameDriver.applyToLaunchEnv` sets `BANNER_WAYLAND_VK_ICD=<icd.json>` when the adapter is chosen. Otherwise it sets `BANNER_WAYLAND_VK_VARIANT` (`A:…/core/WaylandGameDriver.java:44-45`, `:190-200`, `:245-246`). It is called right after the AdrenoTools env is set (`A:…/XServerDisplayActivity.java:15783-15795`).
- Per the comment at `XServerDisplayActivity.java:15789`, winewayland sets `VK_ICD_FILENAMES` itself from that contract. The same function also sets `VK_ICD_FILENAMES=<imagefs>/share/vulkan/icd.d/wrapper_icd.aarch64.json` (the X11 wrapper) at `:15736`. **UNCLEAR:** the Wine side was not read in this job. That covers the Khronos loader inside the bionic Wine layer, how winewayland replaces `VK_ICD_FILENAMES`, and how it does `pin_icd_library`.
- The adapter is usable on: any installed AdrenoTools driver, "System" (no AdrenoTools env, so the phone's own driver), and a Qualcomm blob picked as an AdrenoTools driver (`WaylandAdapter.java:191-217`).

### 1.2 ICD entry points and loader interface
- `vk_icdGetInstanceProcAddr` → `wrapper_GetInstanceProcAddr` → `vk_instance_get_proc_addr(&instance->vk, &wrapper_instance_entrypoints, name)` (`P:src/vulkan/wrapper/wrapper_instance.c:382-402`). The pass-through patch wraps the result in `banner_pt_instance_proc_addr()` (`B:banner/passthrough/banner_passthrough_patch.py:194-205`).
- `vk_icdGetPhysicalDeviceProcAddr` and `vk_icdNegotiateLoaderICDInterfaceVersion` come from the Mesa runtime (`P:src/vulkan/runtime/vk_instance.c:563-583`). They can also be looked up through GetInstanceProcAddr (`:319-322`).
- Negotiated version = `MIN(7, loader's)` (`vk_instance.c:576-583`). v7 means the ICD creates its own surfaces (v3+) and exports `vk_icdGetPhysicalDeviceProcAddr` (v4+).
- Every dispatchable object (instance, physical device, device, queue, command buffer) is a Mesa `vk_object_base`, which starts with the loader-data word (Mesa runtime).

### 1.3 Finding and loading the real driver (`P:wrapper_instance.c:98-156`)
1. It reads `ADRENOTOOLS_DRIVER_PATH`, `ADRENOTOOLS_REDIRECT_DIR`, `ADRENOTOOLS_DRIVER_NAME` and `ADRENOTOOLS_HOOKS_PATH`. Because the build defines `__TERMUX__`, a missing `HOOKS_PATH` defaults to `$PREFIX/lib` (`:100-107`).
2. If `hooks && path && stat(path)==0`: it does `mkdir("<path>temp")` and calls `adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM [| FILE_REDIRECT if REDIRECT_DIR], "<path>temp", hooks, path, name, redirect_dir, NULL)` (`:117-127`).
3. Otherwise: `dlopen("/system/lib64/libvulkan.so", RTLD_NOW|RTLD_LOCAL)` (`:58-62`, `:128-129`). This is the "System driver" case.
4. `dlsym`: `vkCreateInstance`, `vkGetInstanceProcAddr`, `vkEnumerateInstanceVersion`, `vkEnumerateInstanceExtensionProperties` and `vkEnumerateInstanceLayerProperties` (`:133-156`). A failed load prints `dlerror()` to stderr and every entry returns `VK_ERROR_INCOMPATIBLE_DRIVER`.

What `adrenotools_open_libvulkan` does (`AT:src/driver.cpp:19-117`, BSD-2-Clause, Billy Laws):
- It creates a linker namespace `"adrenotools-libvulkan"` on `hookLibDir` through linkernsbypass and links it to the default namespace (`:75-81`).
- It preloads `libhook_impl.so`, then loads `libmain_hook.so` into that namespace (`:83-114`).
- It returns `linkernsbypass_namespace_dlopen_unique("/system/lib64/libvulkan.so", tmpLibDir, …)` (`:116`).
- The hook rewrites `android_dlopen_ext` for any name containing `"vulkan."`. That name (the vendor Vulkan HAL) is replaced by the custom driver, loaded in its own namespace from `customDriverDir` (`AT:src/hook/hook_impl.cpp:38-80`).
- **So in both cases the wrapper's "driver" is the Android system Vulkan loader. The real driver sits underneath it as the HAL.** The source says this in `B:banner/kgsl/banner_kgsl_poll.h:172-174` ("The adrenotools handle is the system Vulkan loader, not the driver").
- The app sets `ADRENOTOOLS_DRIVER_PATH=<driver dir>`, `ADRENOTOOLS_HOOKS_PATH=<imagefs>/usr/lib` and `ADRENOTOOLS_DRIVER_NAME=<lib>`. It sets `ADRENOTOOLS_REDIRECT_DIR=<winlator dir>/` only when `qgl_config.txt` exists (`A:…/contents/AdrenotoolsManager.java:371-388`). It does this for every non-System pick (`XServerDisplayActivity.java:15783-15786`).
- NEEDED libraries such as `libadrenotools.so`, `libandroid-sysvshm.so` and `libc++_shared.so` live in imagefs `usr/lib`. `libwayland-client.so` comes from the Proton layer's `lib/` (`B:banner/build_wayland_wrapper.sh:551-557`). RUNPATH is `$ORIGIN`, but the .so sits in `files/wayland_adapter/<id>/`. **UNCLEAR** (inferred): these must be found through the guest's `LD_LIBRARY_PATH`.

### 1.4 Every environment variable the shipped adapter reads
Verified against the `strings` of the shipped .so (all of these names are in it).

| Variable | Default | Meaning | Where |
|---|---|---|---|
| `ADRENOTOOLS_DRIVER_PATH` / `_NAME` / `_HOOKS_PATH` / `_REDIRECT_DIR` | unset = system libvulkan | driver loading, see 1.3 | `P:wrapper_instance.c:100-127` |
| `PREFIX` | – | default hooks dir `$PREFIX/lib` | `:104-107` |
| `WRAPPER_LOG_LEVEL` | none | comma list of `info,error,shader,validation,bcn` | `P:wrapper_log.c:61-82`, `:117-120` (`wrapper_log.h:10-14`) |
| `WRAPPER_LOG_FILE` | `/sdcard/wrapper/logs/<exe>_<date>` | log file; `stdout` = stdout | `wrapper_log.c:84-115` |
| `WRAPPER_LAYER_PATH` | `/data/data/com.winlator.cmod/files/imagefs/usr/lib:/data/data/com.termux/files/usr/lib` | only with `validation`: sets the Android GraphicsEnv layer path through private `libgraphicsenv.so` symbols | `P:graphicsenv_hook.cpp:10-73` |
| `WRAPPER_VK_VERSION` | 0 = driver's | `x.y.z` overrides `apiVersion` in GetPhysicalDeviceProperties(2) | `P:wrapper_physical_device.c:16-29`, `:408`, `:441` |
| `WRAPPER_DEVICE_NAME` | driver name | name shown as `Wrapper(<name>)` | `:395-397`, `:428-430` |
| `WRAPPER_DEVICE_ID` / `WRAPPER_VENDOR_ID` | 0 = keep | decimal `atoi`, overrides deviceID / vendorID | `:399-406`, `:432-439` |
| `WRAPPER_DRIVER_ID` | 0 = keep | overrides `VkPhysicalDeviceVulkan12Properties.driverID` only | `:505-508` |
| `WRAPPER_EXTENSION_BLACKLIST` | – | comma list; `strstr` match hides device extensions | `:84-99` |
| `WRAPPER_DISABLE_PLACED` | 0 | 1 = no `VK_EXT_map_memory_placed` emulation | `:171-198` |
| `WRAPPER_DISABLE_PRESENT_WAIT` | 0 | 1 = hide present_wait | `:174-209` |
| `WRAPPER_EMULATE_BCN` | 3 (auto) | 0 off, 1 advertise only, 2 CPU-decode all BCn, 3 auto | `:289-306` |
| `WRAPPER_DMAHEAP_CACHED` | 0 | 1 = `/dev/dma_heap/system`, else `system-uncached` (falls back to `/dev/ion`) | `:308-317` |
| `WRAPPER_RESOURCE_TYPE` | `auto` | memory backend for emulated host-visible memory: `ahb` / `dmabuf` / `opaque` / auto | `:319-321`, `P:wrapper_device_memory.c:355-386` |
| `WRAPPER_SURFACE_FORMAT` | – | `rgba8` / `bgra8` = which format goes first (X11/Android WSI; on Wayland only bgra8 matters) | `:323-338` |
| `WRAPPER_VMEM_MAX_SIZE` | 0 | MB; overrides `memoryHeaps[0].size` | `:744-778` |
| `WRAPPER_SAFE_CREATE_DEVICE` | **1** | when the driver's vkCreateDevice fails, retry with `pNext = NULL` | `P:wrapper_device.c:336-359` |
| `WRAPPER_NO_REMOVE_CLIP_DISTANCE` / `WRAPPER_NO_PATCH_OPCONSTCOMP` | 0 | turn off the ARM-blob SPIR-V passes | `wrapper_device.c:822-841` |
| `WRAPPER_MARK_BCN` / `WRAPPER_NO_BCN_THREAD` / `WRAPPER_USE_BCN_CACHE` / `WRAPPER_CACHE_PATH` | 0/0/0/`…com.winlator.cmod/files/imagefs/usr/cache` | BCn debug colours / single thread / on-disk cache of decoded textures | `P:wrapper_bcdec.c:18`, `:202-217` |
| `WRAPPER_BLIT` | 0 | sets `wsi->needs_blit` (used by the X11 and Android WSI only) | `P:src/vulkan/wsi/wsi_common.c:100-101` |
| `WRAPPER_MAX_IMAGE_COUNT` | 0 | X11 WSI only | `P:wsi_common_x11.c:737` |
| `MESA_VK_WSI_PRESENT_MODE` | – | `fifo|relaxed|mailbox|immediate` override, used only if the surface supports it | `wsi_common.c:273-286`, `:570-583` |
| `MESA_VK_WSI_DEBUG` | – | `buffer,sw,noshm,linear,dxgi,nowlts,blit,forcesync`. **`sw` makes the Wayland WSI use wl_shm, so no dma-buf and no zero-copy.** | `wsi_common.c:57-66`, `:85-101` |
| `MESA_VK_WSI_HEADLESS_SWAPCHAIN`, `MESA_VK_TRACE*`, `MESA_VK_ABORT_ON_DEVICE_LOSS`, `MESA_VK_ENABLE_SUBMIT_THREAD`, `MESA_VK_MAX_TIMEOUT` | – | generic Mesa runtime | `wsi_common.c:288-289`; runtime |
| `BANNER_WSI_NO_MODIFIERS` | 0 | 1 = no explicit DRM modifiers (the legacy `MOD_INVALID` path) | `B:banner/build_wayland_wrapper.sh:182-195` |
| `BANNER_KGSL_POLL_FIX` | on | `0` = off | `B:banner/kgsl/banner_kgsl_poll.h:181-185` |
| `BANNER_WRAPPER_PASSTHROUGH` | on | `0` = full wrapping | `B:banner/passthrough/banner_passthrough.c:24-31` |
| `BANNER_MALI_HIDE_EXTS` / `_NO_SUBMIT_WAITS` / `_NO_ACQUIRE_SIGNAL` | off | see 3.9 | `B:banner/mali/banner_mali.h:52-72` |
| `BANNER_WRAPPER_NO_SUBGROUPS` | 0 | 1 = zero the subgroup props on every driver | `B:banner/build_wayland_wrapper.sh:366-373` |
| `BANNER_WSI_AHB` | – | `0/f/n` = zero-copy off whatever the compositor says; `1/t/y` decides only with a v1 compositor, or v2+ before the first `mode` event | `B:banner/ahb/banner_ahb_wsi_mesa242.py:216-246` |
| `BANNER_WSI_AHB_EXTRA_IMAGES` | 2 (max 4) | extra images for MAILBOX/IMMEDIATE gralloc chains | `:250-261` |
| `BANNER_WSI_AHB_LINEAR` | 0 | 1 = skip the UBWC request | `:572-588` |
| `BANNER_WSI_AHB_BGRA` | auto | `1` always offer BGRA, `0` never | `:332-353` |
| `BANNER_WSI_NO_DMABUF_WAIT` | 0 | 1 = acquire does not wait on the dma-buf's fences | `:945-958` |
| `BANNER_WSI_NO_CLIENT_FENCE` | 0 | 1 = no `banner_ahb_v1.fence` | `B:banner/ahb/banner_ahb_client_fence.py:99-117` |
| `BANNER_NO_HDR_PATCH`, `BANNER_NO_SYSTEM_PATCH`, `WITH_AHB`, `SOURCE`, … | – | **build time only**, not read by the .so | build script |

What the app writes for the adapter:
- `WaylandAdapterSettings.applyToGuestEnv` writes `MESA_VK_WSI_PRESENT_MODE`, `BANNER_WSI_NO_MODIFIERS`, `BANNER_KGSL_POLL_FIX` and `BANNER_WRAPPER_NO_SUBGROUPS`, plus compositor-only vars (`A:…/core/WaylandAdapterSettings.java:21-30`, `:296-308`).
- `BANNER_WSI_AHB=1` is set when zero-copy is requested or HDR forces it (`XServerDisplayActivity.java:13068`).
- These are set on the shared launch path: `WRAPPER_VK_VERSION` (`:15800-15824`), `WRAPPER_EXTENSION_BLACKLIST` (`:15831`), `WRAPPER_DEVICE_NAME/_ID/VENDOR_ID` (`:15833-15839`, Wayland spoof at `:10424-10446`), `WRAPPER_VMEM_MAX_SIZE` (`:15843`), `WRAPPER_RESOURCE_TYPE` (`:15861`), `WRAPPER_DISABLE_PRESENT_WAIT` (`:15868`), `WRAPPER_EMULATE_BCN` (`:15900-15941`; always `0` on Qualcomm vendor 0x5143), `WRAPPER_NO_PATCH_OPCONSTCOMP` (DXVK Sarek, `:15721`), `MESA_VK_WSI_DEBUG=sw` (if the user turned DRI3 off, `:15731-15734`) and `MESA_VK_WSI_DEBUG=forcesync` (syncFrame, `:15864-15865`).
- Mali: `BANNER_MALI_*` (`A:…/core/MaliPanvk.java:128-130`).

### 1.5 Log output
- **stderr** (Wine's log): one-line `fprintf(stderr, …)` from the Banner patches. Prefixes: `wrapper-wsi:` (modifiers on/off, swapchain line, dma-buf wait state), `wrapper-kgsl:`, `wrapper-dispatch:` (one line per device), `wrapper-mali:` and `banner-ahb:`.
- Mesa `mesa_logi/mesa_logw` also go to stderr, because `DETECT_OS_ANDROID` is off (`build_wayland_wrapper.sh:170-172`). The `banner-ahb:` swapchain lines and the HDR warnings take this route.
- **File log** `WRAPPER_LOG(...)`: written only when `WRAPPER_LOG_LEVEL` is set. But `init_wrapper_logging()` always creates `/sdcard/wrapper/{logs,shaders,validation}` (`P:wrapper_log.c:117-126`). The BCn decode also calls `CREATE_FOLDER(WRAPPER_CACHE_DIR)` on every texture (`P:wrapper_bcdec.c:298`). Shader dumps go to `/sdcard/wrapper/shaders/<exe>_shader_N.spv` (`wrapper_log.c:128-141`).

## 2. Dispatch model

### 2.1 Handle wrapping rules
- **Wrapped** (wrapper-owned structs): `VkInstance` (`P:wrapper_private.h:23-31`), `VkPhysicalDevice` (`:33-51`), `VkDevice` (`:63-81`), `VkQueue` (`:53-61`) and `VkCommandBuffer` (`:115-126`, **pass-through off only**). Each holds `dispatch_handle` (the driver's handle) and a driver dispatch table loaded with the driver's GetInstanceProcAddr / GetDeviceProcAddr (`wrapper_instance.c:360-362`, `wrapper_physical_device.c:167-169`, `wrapper_device.c:361-364`).
- **Not wrapped** (driver handles go straight to the app): buffers, images, fences, semaphores, memory, pipelines, everything non-dispatchable.
  - Buffers, images and fences are tracked in `u64` hash tables keyed by the driver handle (`wrapper_device.c:40-71`, `:413-450`, `:515-560`, `:719-755`). This is only used for BCn emulation.
  - Device memory that the wrapper allocated itself is tracked in a linear list (`P:wrapper_device_memory.c:298-314`).
- **WSI-owned**: `VkSurfaceKHR` (Mesa `VkIcdSurfaceBase` / `wsi_wl_surface`) and `VkSwapchainKHR` (`wsi_wl_swapchain`).
- Trampolines unwrap **only the first parameter** (`P:vk_wrapper_trampolines_gen.py:65-180`). Any other parameter that holds a wrapped dispatchable handle has to be fixed by hand. That is done in: `QueueSubmit/2` (`wrapper_device.c:628-695`), `CmdExecuteCommands` (`:800-813`), `Set/GetPrivateData` (`:1138-1176`), `GetDeviceQueue/2` (`:598-619`), `Allocate/FreeCommandBuffers`, and `DestroyCommandPool` (`:888-929`, `:1056-1092`).
- `VK_EXT_debug_utils` is removed from the instance list (`wrapper_instance.c:194`), so object-naming calls never see wrapped handles.

### 2.2 How dispatch tables are built
- Instance: `wrapper_instance_entrypoints` (wins) → `wsi_instance_entrypoints` → Mesa `vk_common_instance_entrypoints` (`wrapper_instance.c:267-274`, `P:runtime/vk_instance.c:179-183`).
- Physical device: `wrapper_*` → `wsi_*` → `wrapper_physical_device_trampolines` (`wrapper_physical_device.c:146-157`).
- Device: `wrapper_*` → `wsi_*` → `wrapper_device_trampolines` (`wrapper_device.c:278-286`). The Mesa common entries come last but fill nothing, because the trampolines cover every slot (`runtime/vk_device.c:104-110`).
- `vkGetDeviceProcAddr` → `banner_pt_get_device_proc_addr` (`B:banner/passthrough/banner_passthrough_patch.py:77-81`). It keeps Mesa's gating by core version and enabled extensions (`banner_passthrough.c:59-71`).
- The WSI gets its function pointers through `wrapper_wsi_proc_addr` → `vk_instance_get_proc_addr_unchecked` (`wrapper_physical_device.c:101-106`). So the WSI calls the wrapper's own entry points with wrapped VkDevice/VkQueue handles. For example, `wsi->QueueSubmit` is `wrapper_QueueSubmit`.

### 2.3 Pass-through mode (Banner)
Design: `B:banner/passthrough/banner_passthrough.h:1-30`. Patch: `banner_passthrough_patch.py`.
- Decided per device at the end of vkCreateDevice (`banner_pt_device_init`, `banner_passthrough.c:73-118`; hooked at `_patch.py:64-76`). **On** unless one of these holds: `BANNER_WRAPPER_PASSTHROUGH=0`; `physical->emulate_bcn > 0` (BCn emulation needs the wrapped `CmdCopyBufferToImage`); or `BANNER_MALI_NO_SUBMIT_WAITS` is set.
- When on:
  - `vkAllocateCommandBuffers` hands the app the **driver's** command buffers and records `driver cmd → device, pool` in a global side table (`_patch.py:107-131`, `banner_passthrough.c:136-158`).
  - `vkGetDeviceProcAddr` returns the **driver's own function** for every entry point whose first parameter is a VkCommandBuffer. It returns NULL if the driver lacks one (`banner_passthrough.c:59-71`).
  - `QueueSubmit/QueueSubmit2` forward `pSubmits` untouched (`_patch.py:82-106`).
  - Free/DestroyPool/DestroyDevice untrack (`_patch.py:132-173`). PrivateData does not unwrap command buffers (`:174-191`).
- VkDevice and VkQueue entry points keep the one-hop trampoline: the Mesa runtime and WSI need `vk_device`/`vk_queue`, and the Android loader below keeps its own data in the driver's VkDevice (`banner_passthrough.h:13-19`).
- Callers that hold a command buffer but do not know its device (the WSI blit path, and `vkGetInstanceProcAddr` asked for a device-level name) get the generated `banner_pt_tramp_*`. These look the device up in the side table, or else fall back to the wrapped command buffer (`_patch.py:218-276`, `banner_passthrough.c:50-57`).
- Log line: `wrapper-dispatch: pass-through (N entry points intercepted; M VkCommandBuffer entry points are the driver's own, K VkDevice/VkQueue entry points keep the one-hop trampoline)` or `… full wrapping (<why>; …)` (`banner_passthrough.c:84-117`).
- **UNCLEAR:** in pass-through the app holds the driver's command-buffer objects. The game-side loader (Khronos, in Wine) will normally write its dispatch pointer into the first word of such a dispatchable object at allocate time. That is harmless for Mesa drivers and for the Android loader's direct function pointers, but it is not proven for every driver. It has been device-proven on Turnip according to the commit log (`d2094e82`, `a86ff90a`).

### 2.4 Entry points the wrapper intercepts (everything else is a trampoline or the WSI)
- Instance: `EnumerateInstanceVersion`, `EnumerateInstanceExtensionProperties`, `CreateInstance`, `DestroyInstance`, `GetInstanceProcAddr` (`P:wrapper_instance.c:199-390`).
- Physical device: `EnumerateDeviceExtensionProperties`, `GetPhysicalDeviceFeatures(2)` (the Mesa common table versions), `GetPhysicalDeviceProperties(2)`, `GetPhysicalDeviceImageFormatProperties(2)`, `GetPhysicalDeviceFormatProperties` (**not** `…FormatProperties2`, which is a plain trampoline), `GetPhysicalDeviceMemoryProperties(2)` (`P:wrapper_physical_device.c:356-778`).
- Device:
  - `CreateDevice`, `DestroyDevice`, `GetDeviceProcAddr`, `GetDeviceQueue(2)`.
  - `CreateBuffer`, `BindBufferMemory`, `DestroyBuffer`, `CreateImage`, `CreateImageView`, `DestroyImage`.
  - `CreateFence`, `WaitForFences`, `DestroyFence`, `QueueSubmit(2)`.
  - `CmdExecuteCommands`, `CmdCopyBufferToImage`, `CreateShaderModule`, `AllocateCommandBuffers`, `FreeCommandBuffers`, `DestroyCommandPool`.
  - `SetPrivateData`, `GetPrivateData` (`P:wrapper_device.c:244-1176`).
  - `AllocateMemory`, `FreeMemory`, `MapMemory2(KHR)`, `UnmapMemory`, `UnmapMemory2(KHR)` (`P:wrapper_device_memory.c:316-541`). Banner adds `FlushMappedMemoryRanges` and `InvalidateMappedMemoryRanges` (`B:banner/placed/banner_placed_export.py:138-209`).
  - If placed mapping is disabled, the five memory entries are switched back to trampolines (`wrapper_device.c:373-384`).
- WSI (Mesa, in the device/physical tables): surface queries, `Create/DestroySwapchainKHR`, `GetSwapchainImagesKHR`, `AcquireNextImage(2)KHR`, `QueuePresentKHR`, `WaitForPresentKHR`, `ReleaseSwapchainImagesEXT`, and `SetHdrMetadataEXT` (Banner HDR, `B:banner/hdr/banner_wayland_hdr.patch:38-57`).

## 3. Every intercepted feature, with the reason

### 3.1 Instance creation (`P:wrapper_instance.c:158-367`)
- Instance extensions offered = the driver's (only names Mesa 25.0 knows), minus `EXT_debug_utils`, plus what the wrapper provides itself (`:12-38`, `:158-197`). The wrapper's own set: `KHR_surface`, `KHR_get_surface_capabilities2`, `EXT_surface_maintenance1`, `KHR_surface_protected_capabilities`, `EXT_swapchain_colorspace`, `KHR_android_surface`, `KHR_xcb_surface`, `KHR_xlib_surface`, `KHR_wayland_surface`, `EXT_headless_surface`, and the `KHR_display` family (`KHR_display`, `KHR_get_display_properties2`, `EXT_display_surface_counter`, `EXT_acquire_drm_display`, `EXT_direct_mode_display`).
  - `ANDROID_KHR` comes from `with_wrapper_vk`. `DISPLAY_KHR` comes from `system_has_kms_drm` with no android platform (`P:src/vulkan/meson.build:57-66`, `P:meson.build:128`). Inferred from meson, not run-checked.
- The extensions forwarded to the driver come from a loop that walks the **extension table index** `idx < pCreateInfo->enabledExtensionCount`, not the app's list (`wrapper_instance.c:285-294`). Then `KHR_get_physical_device_properties2`, `KHR_surface` and `KHR_external_{fence,memory,semaphore}_capabilities` are always added if the driver has them (`:225-243`). **Quirk:** most app extensions are not forwarded; it works because 1.1+ core covers them.
- `pApplicationInfo` is passed through as is. If it is NULL: `"wrapper"/"wrapper"` and the driver's highest version (`:300-309`).
- Validation mode (`WRAPPER_LOG_LEVEL=validation`): it injects `VK_LAYER_KHRONOS_validation` with best-practices settings and its own debug messenger (`:311-358`, `:66-96`).

### 3.2 Device extensions and features
- The device extension list starts from the wrapper's own: `KHR_swapchain`, `EXT_swapchain_maintenance1`, `KHR_swapchain_mutable_format`, `EXT_display_control`, `KHR_present_id`, `KHR_present_wait`, `KHR_incremental_present`, plus `EXT_hdr_metadata` (HDR patch, `B:…hdr.patch:13-25`). Driver extensions are added, minus the **filter list**: `EXT_hdr_metadata`, `GOOGLE_display_timing`, `KHR_shared_presentable_image` and `EXT_image_compression_control_swapchain` (`P:wrapper_device.c:19-38`, `wrapper_physical_device.c:46-82`).
  - Inference: these four are what the Android loader's own WSI adds, so they are hidden.
  - Only extensions Mesa 25.0's table knows can appear.
  - `KHR_present_wait` = driver's `KHR_timeline_semaphore` (`:79`).
- Then: blacklist (`:84-99`), feature query (generated: every `VkPhysicalDeviceFeatures2` struct Mesa knows is chained to the driver, `P:vk_wrapper_features_gen.py:166-197`), then forced values (`wrapper_physical_device.c:181-211`):
  - `presentId=1`, `multiViewport=1`, `depthClamp=1`, `depthBiasClamp=1`, `textureCompressionBC=1`, `fillModeNonSolid=1`, `shaderClipDistance=1`, `shaderCullDistance=1`.
  - `presentWait = timelineSemaphore` (or 0 with `WRAPPER_DISABLE_PRESENT_WAIT`).
  - `swapchainMaintenance1=1`, `imageCompressionControlSwapchain=0`.
  - Placed: `EXT_map_memory_placed=1`, `KHR_map_memory2=1`, `memoryMapPlaced=1`, `memoryUnmapReserve=1` (0 with `WRAPPER_DISABLE_PLACED`).
  - The faked features are masked back to the driver's real values before vkCreateDevice (`DISABLE_FEATURE`, `wrapper_device.c:303-326`). This **writes into the app's const create-info structs**.
- Per-driver changes (`wrapper_physical_device.c:251-287`):
  - Qualcomm proprietary + DXVK engine: hide `EXT_line_rasterization`; fake `KHR_pipeline_library` for DXVK ≥ 2.7.
  - Qualcomm proprietary, driver > 512.744 + "clvk": `globalPriorityQuery=0`.
  - Qualcomm proprietary always: hide `KHR_shader_float_controls`.
  - ARM proprietary + DXVK: fake `EXT_robustness2`, `dualSrcBlend` and `multiDrawIndirect`. ARM proprietary always: hide `EXT_calibrated_timestamps`, `EXT_extended_dynamic_state` and `EXT_extended_dynamic_state2`.
  - Banner Mali switch: hide `present_id`, `present_wait` and the `dynamic_rendering` extension (3.9).
- vkCreateDevice (`wrapper_device.c:244-389`):
  - Forward = the app's enabled extensions that the driver really has and that are not wrapper-owned or filtered (`:73-94`).
  - Always appended if supported (`:96-123`): `KHR_external_fence(_fd)`, `KHR_external_semaphore(_fd)`, `KHR_external_memory(_fd)`, `KHR_dedicated_allocation`, `EXT_queue_family_foreign`, `KHR_maintenance1/2`, `KHR_image_format_list`, `KHR_swapchain`, `KHR_timeline_semaphore`, `EXT_external_memory_host`, `EXT_external_memory_dma_buf`, `EXT_image_drm_format_modifier`, `ANDROID_external_memory_android_hardware_buffer`. Duplicates with the forwarded list are possible.
  - pNext clean-up (`:155-198`): `geometryStreams` masked; Robustness2 features removed if the driver lacks it; Vulkan11/12/13Features removed if the driver's apiVersion is lower. The app's chain is edited in place.
  - On failure and with `WRAPPER_SAFE_CREATE_DEVICE` (default 1): retry with **no pNext at all** (`:336-359`).
  - Queues are created for every requested queue, wrapping `GetDeviceQueue(2)` (`:200-242`).

### 3.3 Properties the game sees (`P:wrapper_physical_device.c:381-539`)
- `deviceName = "Wrapper(<driver name or WRAPPER_DEVICE_NAME>)"`. Optional deviceID, vendorID and apiVersion overrides.
- `VkPhysicalDeviceVulkan12Properties`: `driverName="Wrapper driver"`, `driverInfo="<maj>.<min>.<patch>"` of driverVersion, optional driverID override. On the Qualcomm blob, float-controls fields are zeroed. **`VkPhysicalDeviceDriverProperties` (the standalone struct) is not touched.**
- `VkPhysicalDeviceFloatControlsProperties` (Qualcomm blob only): independence NONE, all denorm/RTE/SZINP flags false.
- Texel buffer alignment = 1 (both the EXT struct and Vulkan13).
- `minPlacedMemoryMapAlignment = page size`.
- Subgroups: base Pipetto zeroes `subgroupSupportedOperations/Stages` (Vulkan11Properties and SubgroupProperties) on every driver. The Banner patch zeroes them only on Qualcomm/ARM proprietary or with `BANNER_WRAPPER_NO_SUBGROUPS=1`, and passes Mesa drivers' values through (needed by DOOM Eternal) (`B:banner/build_wayland_wrapper.sh:344-390`).
- Memory: `memoryHeaps[0].size` can be overridden (`WRAPPER_VMEM_MAX_SIZE`).
- The app's pNext chain is passed to the driver as is, so structs the wrapper does not touch come back with the driver's values.

### 3.4 BCn emulation: CPU only in the shipped tree (`P:wrapper_bcdec.c`, `wrapper_device.c:515-584`, `:932-1053`)
- Mode (`wrapper_physical_device.c:289-306`): default 3.
  - With mode 3: Qualcomm blob ≥ 512.530 → 0 if the driver has `textureCompressionBC`, else 1. Turnip → 0. Anything else (Mali, Xclipse, older blobs) stays 3.
  - The app forces `WRAPPER_EMULATE_BCN=0` on Qualcomm vendor 0x5143 and sets `1/2/3` on other GPUs from `bcnEmulation` (`A:XServerDisplayActivity.java:15900-15941`).
- What each mode reports:
  - ≥1: format props claim `SAMPLED|BLIT_SRC|FILTER_LINEAR|TRANSFER_DST` for BC1-BC7 (`:704-742`, v1 query only).
  - ≥1: image format props are synthesised (max extents from the limits, sample count 1, maxResourceSize 2^49) (`:541-701`).
  - Samsung proprietary in mode 3: BC1-BC3 stay native.
- Actual replacement only when `emulate_bcn ≥ 2` (`is_emulated_bcn`, `wrapper_bcdec.c:153-192`):
  - The image or view format becomes RGBA8 (sRGB kept), R8 (BC4), RG8 (BC5) or R16G16B16_SFLOAT (BC6H) (`:110-134`).
  - `MUTABLE_FORMAT` is dropped and `VkImageFormatListCreateInfo` is cut down to that one format (`wrapper_device.c:134-153`, `:524-529`).
  - `vkCmdCopyBufferToImage` into such an image: maps the source buffer, decodes each region on the CPU (bcdec, multithreaded per block row, optional xxhash disk cache), copies from a new host-visible staging buffer, and frees the staging buffers in `vkWaitForFences` (`wrapper_device.c:932-1053`, `:757-786`).
  - Only `CmdCopyBufferToImage` is handled. Copies, blits and other upload paths are not.
- **No GPU decode in the shipped adapter.** leegao's tree has compute-shader decode (3.12).
- BCn emulation forces full wrapping (2.3).

### 3.5 SPIR-V edits: ARM proprietary only (`P:wrapper_device.c:815-850`, `P:spirv_patcher.cpp`)
- `patch_OpConstantComposite_to_OpSpecConstantComposite`: a bool-vector OpConstantComposite whose parts are all spec constants becomes OpSpecConstantComposite (`spirv_patcher.cpp:86-134`). It is called with codeSize in **bytes** but walks **words** (a quirk).
- `remove_ClipDistance_CullDistance`: removes the capabilities and BuiltIn decorations, so the module shrinks (`:37-84`). Pair this with the faked `shaderClip/CullDistance` features.
- Optional dump to `/sdcard/wrapper/shaders` (`wrapper_device.c:845-846`).

### 3.6 Memory: placed mapping (VK_EXT_map_memory_placed) for 32-bit WoW64
Base: `P:wrapper_device_memory.c:316-541`. Banner: `B:banner/placed/banner_placed_export.py`.
- Why: Wine's wow64 thunks need GPU mappings at a caller-chosen address below 4 GB. Turnip on KGSL has no native placed mapping. The wrapper always advertises the extension and emulates it (3.2).
- `vkAllocateMemory` (`:316-403`):
  - Emulation runs if the memory type is HOST_VISIBLE and the device enabled `EXT_map_memory_placed`. Before Banner it also required the `memoryMapPlaced` feature; the Banner patch accepts the extension alone, because Wine's GL device enables only the extension (`_export.py:126-134`).
  - Not for AHB imports or fd imports.
  - The memory is allocated from a backend the wrapper owns, so it has an fd: **dma-heap** (`/dev/dma_heap/system-uncached` by default) imported as a dma-buf, with the memory type re-picked (`:89-141`); or an AHB export (`:191-249`); or an opaque-fd export (`:143-189`). `auto` tries them in that order.
  - Exportable allocations (`VkExportMemoryAllocateInfo`): the Banner patch allocates them as the app asked, then calls `GetMemoryFdKHR` (dma-buf, else opaque) and tracks them too (`_export.py:46-113`). This fixes Wine wow64 OpenGL with `GL_EXT_memory_object_fd` (32-bit WineD3D / DDraw / D3D1-7 / GL).
- `vkMapMemory2KHR` with `VK_MEMORY_MAP_PLACED_BIT_EXT`: `mmap(pPlacedAddress, size, RW, MAP_SHARED|MAP_FIXED, fd, 0)`. For AHB the fd is `native_handle->data[0]`; `WHOLE_SIZE` = lseek end (`:423-504`). A placed map of untracked memory now fails with `VK_ERROR_MEMORY_MAP_FAILED` instead of returning some other address (`_export.py:115-124`).
- `vkUnmapMemory2KHR` with `UNMAP_RESERVE`: replaces the mapping with a `PROT_NONE` anonymous fixed map (`:511-541`).
- Flush and Invalidate of wrapper-mapped memory: `dc cvac` / `dc civac` per cache line (CTR_EL0) + `dsb sy`. Other memory goes to the driver (`_export.py:138-209`). This fixes the Turnip NULL `bo->map` fault.
- Effect: once the extension is enabled, **every** host-visible allocation goes through this path. With the default this means uncached system-heap memory.

### 3.7 KGSL zero-timeout poll (Turnip only) (`B:banner/kgsl/banner_kgsl_poll.h`)
- Turned on after GetPhysicalDeviceProperties2 when `driverID == MESA_TURNIP` (`build_wayland_wrapper.sh:225-244`).
- It finds the loaded object named `ADRENOTOOLS_DRIVER_NAME` (skipping itself) through `dl_iterate_phdr`. It then rewrites that object's `ioctl` GOT/JUMP_SLOT entries to `banner_kgsl_ioctl` (`:75-148`, `:150-205`).
- Only `IOCTL_KGSL_DEVICE_WAITTIMESTAMP_CTXTID` with `timeout==0` is changed. KGSL treats 0 as "wait forever". The shim answers it with `READTIMESTAMP_CTXTID(RETIRED)` and a wrap-safe compare: 0, or -1/`ETIMEDOUT` (`:44-73`).
- Measured gain: D3D12 demo 614 → 4335 fps (B commit `0fb1b534`).

### 3.8 Subgroup pass-through: see 3.3.

### 3.9 Mali (PanVK) switches, all default off (`B:banner/mali/banner_mali.h`, `build_wayland_wrapper.sh:256-342`)
Ported from FristOneRR-Wrapperv1 (MIT, commit 834d827e).
- `HIDE_EXTS`: hides `KHR_present_id`, `KHR_present_wait`, the `KHR_dynamic_rendering` extension, and the `presentId`/`presentWait` features.
- `NO_SUBMIT_WAITS`: QueueSubmit/2 drop all wait semaphores (this disables pass-through).
- `NO_ACQUIRE_SIGNAL`: works only together with `NO_SUBMIT_WAITS`. The acquire does not signal the app's semaphore or fence, and the dma-buf wait is skipped too.
- Read once in a constructor. One stderr line.

### 3.10 BGRA offering (zero-copy)
`banner_ahb_hide_bgra` / `banner_ahb_skip_format` / `banner_ahb_pass_skip` (`B:banner/ahb/banner_ahb_wsi_mesa242.py:326-372`, hooked at `:906-925`).
- While the compositor wants gralloc buffers, the surface format list comes in two passes: gralloc-capable formats first (RGBA8 unorm/srgb, A2B10G10R10), then the rest.
- BGRA is **hidden** when the engine name contains dxvk, vkd3d, zink or wined3d, because those take RGBA.
- Other engines get BGRA after the gralloc formats (DOOM Eternal needs it). On Turnip that BGRA chain takes the copy path. `BANNER_WSI_AHB_BGRA=1/0` forces it.
- The system patch can do BGRA on gralloc with HAL format 5 (3.11).

### 3.11 Qualcomm System driver (no DRM modifiers) (`B:banner/system/banner_wayland_system.patch`)
- Problem: with no `EXT_image_drm_format_modifier`, `supports_modifiers` is false, so Mesa takes the legacy `DRM_FORMAT_MOD_INVALID` scanout path. The compositor cannot read those buffers.
- `banner_ahb_setup_chain` now branches first: `if (!wsi->supports_modifiers) banner_sys_setup_chain()` (`:247-262`). This runs **whatever the zero-copy mode is**, unless `BANNER_WSI_AHB=0`.
- `banner_sys_setup_chain` (`:144-242`):
  - Needs `GetAndroidHardwareBufferPropertiesANDROID` (the WSI fetches it under `__TERMUX__`, `P:wsi_common.c:231-234`).
  - Format: RGBA8 → AHB 1, A2B10G10R10 → AHB 0x2b, BGRA8 → HAL 5 (`:26-37`).
  - It probes a plain buffer. Only if the gralloc handle is QTI's (`'gmsm'` sniff) does it try UBWC (`VENDOR_0`), then plain, then CPU-linear.
  - Sets `ext_mem.handleTypes = AHB`. For each request: allocate the AHB, `vkGetAndroidHardwareBufferPropertiesANDROID` (reject external formats), test vkCreateImage. The first that works is kept.
- `banner_sys_create_mem` (`:71-142`): imports with `VkImportAndroidHardwareBufferInfoANDROID` + dedicated allocation.
  - The `dma_buf_fd` is `dup(handle->data[0])`. Modifier = sniffed (UBWC/linear) or `INVALID` if unreadable. Row pitch = stride × bpp.
  - The AHB is handed over with `banner_ahb_v1.attach` exactly as on the Turnip path.
- App side: on the Qualcomm driver the compositor imports these as AHBs (`vk_present.c` `vkp_image_import_ahb`, per `A:WaylandAdapter.java:200-206`).

### 3.12 Code in this repo that is **not** in the shipped adapter
Reference only (leegao tree, Mesa 24.2, `B:src/vulkan/wrapper`):
- GPU compute BCn decode: `s3tc.comp`, `bc6.comp`, `bc7.comp` (bc7 header: Hans-Kristian Arntzen, MIT); built into SPIR-V headers in `meson.build:137-180`.
- `bcdec.c`, `rgtc.h`, `bitextract.h`.
- A SPIR-V editor on SPIRV-Tools with Mali fixes (`spirv_edit.cpp`, links the leegao SPIRV-Tools fork).
- BCn artifact dumping (`artifacts.cpp`), debug and options (`wrapper_debug.c`, `make_mask.py`, `vk_unwrapper*`).
- An X11 AHB WSI (`src/vulkan/wsi/wsi_common_ahardware_buffer.c`; Pipetto's equivalent is `wsi_common_android.c`, X11 only).

## 4. Wayland WSI behaviour (Mesa 25.0 `P:src/vulkan/wsi/wsi_common_wayland.c` + Banner)

### 4.1 Globals bound (`registry_handle_global`, base `:901-946` + Banner)
| Global | Bound | Does Bannerlator's compositor offer it? (`A:…/waylandcomp/src/compositor.c:4607-4620` etc.) |
|---|---|---|
| `zwp_linux_dmabuf_v1` ≥3, bound at `MIN(ver, 4)` | yes, when not `sw` | yes, v4 (feedback only) |
| `wl_shm` | only with `MESA_VK_WSI_DEBUG=sw` | – |
| `wp_linux_drm_syncobj_manager_v1` | yes | **no**, so implicit sync always |
| `wp_presentation` v1/2 | yes | yes, v2 |
| `wp_tearing_control_manager_v1` | yes | **no**, so no IMMEDIATE |
| `wp_fifo_manager_v1` | yes | **no**, so FIFO uses the frame-callback fallback |
| `wp_commit_timing_manager_v1` | unless `nowlts` | **no** |
| `banner_ahb_v1`, bound at `MIN(ver, 3)` + mode listener if ≥2 | Banner `_mesa242.py:891-902` | yes, v3 (`ahb_swapchain.c:494`) if a SurfaceControl layer is available |
| `wp_color_manager_v1` v1 | HDR patch `:634-651` | only when the session's HDR gate opens (`wl_color_mgmt.c:1276`); offers only BT.2020 + PQ, features PARAMETRIC + SET_MASTERING_DISPLAY_PRIMARIES (`:1180-1185`) |

- Every surface query (formats, formats2, present modes, caps without a swapchain) does its own `wsi_wl_display_init` on a private queue: registry bind, 2-3 roundtrips, then destroy (`:985-1106`, `:1355-1471`). So a game binds `banner_ahb_v1` many times. The compositor logs once per client (`ahb_swapchain.c:425-444`).
- libwayland ≥ 1.23 functions are not imported. `wl_display_dispatch_queue_timeout` and `wl_display_create_queue_with_name` come from Mesa fallbacks (`P:src/loader/loader_wayland_helper.c:30-146`; build script `:17-18`, `:164-169`).

### 4.2 Surface, support, capabilities
- `vkCreateWaylandSurfaceKHR` (Mesa common): stores `wl_display` and `wl_surface`. HDR adds `color.colorspace = PASS_THROUGH` (`hdr.patch:760-768`).
- The real init is lazy (`wsi_wl_surface_init`, `:1758-1800`): a display with its own queue, a `wl_surface` proxy wrapper on that queue, and `zwp_linux_dmabuf_v1.get_surface_feedback` + roundtrip if dmabuf ≥ v4.
- Support: always true (`:1161-1169`).
- Caps (`:1216-1259`): `minImageCount` = 4 when no present mode is given and fifo-v1 is missing (BL's case); with `VkSurfacePresentModeEXT`, MAILBOX = 4, else 3 (`:1171-1213`). `maxImageCount = 0` (no limit). `currentExtent = 0xFFFFFFFF` (app-chosen). Identity transform only. Alpha OPAQUE|PRE_MULTIPLIED. Usage from `wsi_caps_get_image_usage` (+ feedback loop if supported).
- Caps2: protected = false. Present scaling = none. Present-mode compatibility = {MAILBOX, FIFO} (`:1262-1352`).

### 4.3 Formats and colour spaces
- Base (`:1355-1430`): the compositor's dma-buf formats that the driver can render (COLOR_ATTACHMENT, `:323-360`), keeping only formats it has in both alpha and opaque forms. `force_bgra8_unorm_first` moves BGRA8 to the front (`:1072-1084`). The wrapper sets it on every non-ARM-blob driver (`wrapper_physical_device.c:323-326`).
- Banner two-pass order and BGRA hiding: 3.10.
- HDR (`hdr.patch:161-300`, `:688-749`): each format is listed once **per colour space**. The outer loop is colour spaces: always `SRGB_NONLINEAR` and `PASS_THROUGH`. With a colour manager, the mapping entries whose primaries and transfer function the compositor lists are added. With BL that is only `HDR10_ST2084` (BT.2020/PQ). `EXTENDED_SRGB_LINEAR` and scRGB only appear with extended-target-volume.

### 4.4 Present modes and how each works
- Offered: MAILBOX, FIFO, and IMMEDIATE only with tearing-control (`:1432-1471`). With BL's compositor that means **MAILBOX + FIFO**. FIFO_RELAXED is not offered.
- `MESA_VK_WSI_PRESENT_MODE` replaces the app's mode only if the surface lists it. Otherwise it prints `Unsupported MESA_VK_WSI_PRESENT_MODE value!` (`wsi_common.c:570-583`).
- Image count (`:2876-2970`): `num_images = minImageCount`. It is bumped only when fifo-v1 exists, so not with BL. Banner adds `banner_ahb_extra_images` (default +2, env 0..4) for MAILBOX/IMMEDIATE while gralloc is wanted. The allocation is sized `MAX(4, min) + 4` images (`_mesa242.py:979-999`).
- **FIFO** without fifo-v1: each present attaches and requests `wl_surface.frame`, and sets `legacy_fifo_ready=false`. The *next* present blocks in `wl_display_dispatch_queue` until the frame callback arrives (`:2462-2471`, `:2554-2562`, `frame_handle_done :2340-2346`). The fifo-v1 barrier and commit-timing paths (`:2564-2635`) are dead code with BL.
- **MAILBOX**: attach, damage, commit. Throttling is only "no free buffer". The acquire waits for `wl_buffer.release` (`buffer_handle_release :2649-2657`).
- **IMMEDIATE**: needs the tearing-control manager. If an app asks for IMMEDIATE anyway, `get_tearing_control(NULL, …)` runs on a NULL manager (`:2970-2980`). **UNCLEAR** whether that crashes; DXVK and vkd3d only pick modes that are listed.
- `EXT_swapchain_maintenance1` present-mode switching: `set_present_mode` (`:1885-1891`, `wsi_common.c:1452-1462`).

### 4.5 Swapchain images
- Native path (`WSI_WL_BUFFER_NATIVE`): `wsi_configure_native_image` (`P:wsi_common_drm.c:496-641`).
  - With compositor modifiers and `supports_modifiers` (Banner turns it on when the driver has `EXT_image_drm_format_modifier` + `EXT_external_memory_dma_buf`, else `BANNER_WSI_NO_MODIFIERS=1` turns it off; `build_wayland_wrapper.sh:175-195`): a modifier-list image, filtered by `GetPhysicalDeviceImageFormatProperties2`.
  - Without: the legacy "scanout" flag and `MOD_INVALID`.
  - Memory: dma-buf export + `GetMemoryFdKHR`, plane layouts from `GetImageSubresourceLayout` (`:660-752`).
- **Banner gralloc path for Turnip** (`banner_ahb_setup_chain`, `_mesa242.py:546-665`):
  - Runs if gralloc is wanted, the buffer is native, there is no blit and no explicit sync, the format maps to an AHB format and `libnativewindow` loads (dlopen'd, `:189-214`).
  - Request order: UBWC (`GPU_SAMPLED|GPU_FRAMEBUFFER|COMPOSER_OVERLAY|VENDOR_0`, only if `QCOM_COMPRESSED` is in the chain's filtered modifier list, no `STORAGE` usage and no `AHB_LINEAR`), then plain, then CPU-linear (`+CPU_READ_RARELY`).
  - Each request: allocate a probe AHB, sniff the QTI handle (`'gmsm'` magic, flags bit `0x08000000` = UBWC; `:379-392`), then test-create a VkImage with `VkImageDrmFormatModifierExplicitCreateInfoEXT` (that modifier, `rowPitch = stride × bpp`) in place of the modifier list (`:503-534`). For UBWC, the gralloc buffer size must be ≥ the image's memory requirement.
  - `create_mem` (`:669-763`) imports `dup(handle->data[0])` as `DMA_BUF` with a dedicated allocation, `allocationSize` = the dma-buf size. The first image reuses the probe.
- System driver path: 3.11.
- Each image becomes a `wl_buffer` through `zwp_linux_buffer_params_v1.add` + `create_immed` (`:2720-2741`). Right after that, the AHB is sent once (`banner_ahb_attach`, `_mesa242.py:766-790`, hooked at `:960-963`).

### 4.6 banner_ahb_v1: client side
Protocol: `B:banner/ahb/banner-ahb-v1.xml:26-123`. It is identical on the wire to `A:app/src/main/cpp/waylandcomp/protocols/banner-ahb-v1.xml`; only the description text differs.
- **attach**(wl_buffer, fd socket, width, height, stride px, modifier_hi, modifier_lo, image_count):
  - `socketpair(AF_UNIX, SOCK_STREAM)`, then `AHardwareBuffer_sendHandleToUnixSocket(ahb, sv[0])` before the request, then send `sv[1]`, then close both (libwayland dups). Once per wl_buffer, before its first attach.
  - The compositor polls the socket up to 1 s, calls `recvHandleFromUnixSocket`, checks that the size matches the wl_buffer, and keeps the record for the wl_buffer's life (`ahb_swapchain.c:320-386`).
- **mode**(enabled) event, v2: sent on bind and on every change of the drawer switch (`ahb_swapchain.c:425-478`).
  - The client stores it. Each swapchain records `want` when it is created.
  - `banner_ahb_mode_changed` runs at the top of both acquire paths and of queue_present. It does a non-blocking `wl_display_dispatch_queue_timeout(display->queue, 0)` and returns `VK_ERROR_OUT_OF_DATE_KHR` if `want` changed. Mesa's three `if (chain->retired)` sites are extended for this (`_mesa242.py:263-308`, `:975-976`; base sites `:2117`, `:2158`, `:2450`).
  - **UNCLEAR:** the dispatch reads `display->queue` (the per-surface display's queue), but the swapchain's mode listener sits on whichever display bound it. Probably the same wsi_wl_display; not traced further.
- **fence**(wl_buffer, fd sync_file), v3 (`banner_ahb_client_fence.py:99-157`):
  - Sent right before `wl_surface_attach` (base `:2489`) on gralloc chains when the compositor is v3+, unless `BANNER_WSI_NO_CLIENT_FENCE=1`.
  - The fd is a dup of the sync_file Mesa exports from `chain->dma_buf_semaphore` in `wsi_signal_dma_buf_from_semaphore` (`P:wsi_common_drm.c:156-176`, patched at `client_fence.py:68-85`). If there is none, it falls back to `DMA_BUF_IOCTL_EXPORT_SYNC_FILE(READ)` on the dma-buf. If that also fails, nothing is sent.
  - The compositor prefers this fence as the layer acquire fence over its own dma-buf export (`ahb_swapchain.c:209-260`, `:388-414`).
- **destroy**: when the display finishes (`_mesa242.py:903-905`).

### 4.7 Acquire / present / release flow (implicit sync)
1. **Acquire** (`wsi_common_acquire_next_image2`, `wsi_common.c:1322-1360` → `acquire_next_image_implicit :2146-2200`):
   - Retired or mode change → OUT_OF_DATE.
   - Gralloc chain: `banner_ahb_pick_free` polls each free image's dma-buf with timeout 0 and takes, in order: an idle one (POLLOUT), one still being rendered by us (no POLLIN), then a display-held one (POLLIN only) (`_mesa242.py:795-823`, hooked `:926-942`).
   - Otherwise: the first `!busy` image. If none, `loader_wayland_dispatch` until the timeout → `VK_TIMEOUT` / `VK_NOT_READY`.
   - `VK_SUBOPTIMAL_KHR` when dma-buf feedback changes the modifier set (`:1669-1702`).
2. **Acquire signal**: the wrapper's physical device has no `supported_sync_types`.
   - Base behaviour: import fd **-1** (already signalled) into the app's semaphore and fence (`wsi_common.c:1234-1320`).
   - Banner (`_mesa242.py:1001-1111`): on Wayland dma-buf chains with implicit sync (`banner_wait_dma_buf`), export the dma-buf's fences (`DMA_BUF_IOCTL_EXPORT_SYNC_FILE`, RW) and import them as a **temporary SYNC_FD** into the app's (driver) semaphore and fence. If the driver refuses, fall back to fd -1 (logged once).
   - This is the tear-safe wait for the compositor and display. Mali `NO_ACQUIRE_SIGNAL` skips it.
3. **Present** (`wsi_common_queue_present :1430-1665`):
   - Wait on and reset a per-image throttle fence.
   - Submit an empty batch that waits on the app's wait semaphores, signals `dma_buf_semaphore` (a SYNC_FD exportable binary semaphore, created after a test export and import on the dma-buf, `wsi_common_drm.c:99-154`) and the throttle fence.
   - Export that semaphore's sync_file and `DMA_BUF_IOCTL_IMPORT_SYNC_FILE` it into the dma-buf (Banner keeps a dup for `fence`).
   - Optional present-id timeline / present-fence submit.
   - Then `wsi_wl_swapchain_queue_present` (`:2421-2646`): dispatch the present-id queue; retired/mode check; HDR `update_colorspace` (`hdr.patch:770-780`); legacy-FIFO wait; Banner `fence`; `wl_surface_attach`; damage (`damage_buffer` per `VkPresentRegionKHR` rect if wl_surface ≥ v4, else the whole surface); a `wp_presentation.feedback` (or a frame callback) when present_id > 0; `busy = true`; FIFO frame callback; `commit`; `flush`.
   - `forcesync` / `sw`: CPU-waits the throttle fence after the submit.
4. **Release**: `wl_buffer.release` → `busy = false`. For zero-copy buffers the compositor first imports the display's release fence into the dma-buf (`DMA_BUF_IOCTL_IMPORT_SYNC_FILE`), or waits for it in its event loop, and only then sends release (`ahb_swapchain.c:121-172`). Step 2 then waits on it.
- No explicit sync (syncobj) with BL. Explicit sync would need the global plus timeline OPAQUE_FD export (`:239-243`, `wsi_common.c:2327-2332`).

### 4.8 present_id / present_wait
- `KHR_present_id` is always on; `KHR_present_wait` = driver timeline semaphores (3.2). The WSI creates `present_id_timeline` when `khr_present_wait` (`wsi_common.c:1082-1098`, in `wsi_CreateSwapchainKHR`).
- `WaitForPresentKHR` (`:1966-2073`): wait on the GPU semaphore, then on presentation feedback (`presented`/`discarded`, `:2254-2326`). There is a 100 ms × pending "assumed success" timeout for the last commit, or without wp_presentation.
- Feedback events are on a per-swapchain queue `"mesa vk surface N swapchain M queue"` (`:3083-3105`).

### 4.9 Resize and out-of-date
- The Wayland WSI does not track window size (`currentExtent` is UINT32_MAX), so resizing never makes a chain out of date. The app chooses the extent.
- `OUT_OF_DATE_KHR` comes from: a retired chain (it was `oldSwapchain`, `:2892-2899`), a Banner mode switch, a display dispatch error (-1), or a legacy-FIFO dispatch failure.
- `SURFACE_LOST_KHR` comes from: a display init failure, a colour space without a colour manager, or an image description failure (HDR).
- Creating a swapchain on a surface owned by another non-old chain → `VK_ERROR_NATIVE_WINDOW_IN_USE_KHR` (`:2912-2917`).

### 4.10 HDR (VK_EXT_hdr_metadata + wp_color_manager_v1) (`B:banner/hdr/banner_wayland_hdr.patch`)
- A port of upstream Mesa `789507c9` (colour management) and `4b663d56` (hdr_metadata on Wayland), with fixes `14339554 779c8d16 dc90e33a c2570055 cb7726bb 0c1f2b90 033ce1ba 892cf427 490f05f8` (`build_wayland_wrapper.sh:405-410`).
- `vkSetHdrMetadataEXT` stores the metadata on the chain (`:38-57`, `:623-630`).
- On each present, `wsi_wl_swapchain_update_colorspace` (`:479-621`):
  - It creates a `wp_color_management_surface_v1` (ref-counted) when the colour space needs one. sRGB needs one only if the compositor lists sRGB, which BL does not (`:392-402`).
  - It builds a parametric image description: named primaries and tf, `max_cll`/`max_fall`, mastering primaries ×1e6, mastering luminance (min × 1e4) — the metadata only when legal (`:433-462`).
  - It **blocks in `wl_display_dispatch_queue` until ready/failed**. On failure it retries without metadata, else `SURFACE_LOST`. Then `set_image_description(…, PERCEPTUAL)`.
- 10-bit gralloc (`A2B10G10R10` → AHB `0x2b`) keeps HDR10 zero-copy. `R16G16B16A16_SFLOAT` (scRGB) has no gralloc format, so it takes the copy path.

### 4.11 X11 WSI in the same .so
- XCB and Xlib surfaces are built in (`wrapper_instance.c:21-26`). Under `__TERMUX__` the X11 path presents AHardwareBuffers (`WSI_IMAGE_TYPE_ANDROID`, `P:wsi_common_android.c`; `wsi_common.c:400-403`, `:438-441`, `:742-770`).
- Banner turns its DRI3 modifier re-query off (`build_wayland_wrapper.sh:198-203`). `WRAPPER_MAX_IMAGE_COUNT` is X11 only.
- There is also an `android_surface` and a headless WSI.

## 5. What the game sees differently from the raw driver (the contract the Rust version must keep)

Keep, or decide on purpose:
1. **Identity**: `deviceName = "Wrapper(<name>)"`. `VkPhysicalDeviceVulkan12Properties.driverName = "Wrapper driver"`, `driverInfo = "<x.y.z>"`. Optional overrides: deviceID, vendorID, Vulkan12 driverID, apiVersion. Bannerlator's GPU spoof depends on these (`XServerDisplayActivity.java:10424-10446`, `:15833-15839`). Note that `VkPhysicalDeviceDriverProperties` keeps the driver's values.
2. **Extensions**:
   - Only names Mesa 25.0 knows; spec versions are Mesa's, not the driver's.
   - Added: swapchain family (`KHR_swapchain`, `EXT_swapchain_maintenance1`, `KHR_swapchain_mutable_format`, `KHR_incremental_present`, `KHR_present_id`, `KHR_present_wait` (if timeline), `EXT_hdr_metadata` (WSI-served), `EXT_display_control`), and `EXT_map_memory_placed` + `KHR_map_memory2` (emulated).
   - Hidden: the Android-loader WSI extras (`GOOGLE_display_timing`, `KHR_shared_presentable_image`, `EXT_image_compression_control_swapchain`, the driver's `EXT_hdr_metadata`), the blacklist, and the per-vendor hides in 3.2.
   - Instance: no `EXT_debug_utils`; adds every WSI surface extension (3.1).
3. **Features**:
   - Always reported true: `textureCompressionBC`, `fillModeNonSolid`, `shaderClipDistance`, `shaderCullDistance`, `multiViewport`, `depthClamp`, `depthBiasClamp`, `presentId`, `swapchainMaintenance1`, `memoryMapPlaced`, `memoryUnmapReserve`.
   - ARM blob + DXVK: also `dualSrcBlend` and `multiDrawIndirect`.
   - These are silently masked off at vkCreateDevice when the driver lacks them. So a game can turn on a feature that does nothing.
   - `presentWait` = timeline; `imageCompressionControlSwapchain` = false.
4. **Properties**: subgroup ops/stages zeroed on Qualcomm/ARM blobs; float controls zeroed on the Qualcomm blob; texel-buffer alignment 1; placed alignment = page size; heap 0 size override.
5. **BC formats** advertised through `GetPhysicalDeviceFormatProperties` (v1) and `GetPhysicalDeviceImageFormatProperties(2)` when `emulate_bcn ≥ 1`. **v2 format properties are not patched** (a quirk: DXVK reads v2).
6. **vkCreateDevice tolerance**: a failed create is retried with no pNext (default on). App feature structs are edited in place. Vulkan11/12/13 feature structs above the driver's version are dropped.
7. **Placed memory**: works for any host-visible memory once the extension is enabled, including exportable memory. A placed map of unknown memory → `MEMORY_MAP_FAILED`. Flush/invalidate are done by the wrapper for its own mappings. Host-visible memory may change memory type and backing (dma-heap, uncached by default) under emulation.
8. **WSI (Wayland)**:
   - Present modes MAILBOX+FIFO only (IMMEDIATE only with tearing-control).
   - `minImageCount` 4 (3 for FIFO when asked per mode), no maximum; zero-copy MAILBOX chains get +2 images *beyond what the app asked for*. `vkGetSwapchainImagesKHR` count can be larger than requested.
   - Formats listed per colour space (SRGB + PASS_THROUGH always, + HDR10 PQ on HDR sessions).
   - BGRA first for most drivers. In zero-copy, RGBA first and BGRA hidden for DXVK/VKD3D/Zink/WineD3D.
   - Swapchain images are gralloc AHBs in zero-copy (and always on the System driver).
   - Acquire semaphores/fences really wait for the display (temporary SYNC_FD import).
   - Live zero-copy switch → `VK_ERROR_OUT_OF_DATE_KHR` on the next acquire/present; the game rebuilds.
   - `SUBOPTIMAL_KHR` on dma-buf feedback change.
9. **Command buffers**: in pass-through the game holds driver handles and calls driver functions directly. With BCn emulation or the Mali no-waits switch they are wrapped.
10. **Timing**: KGSL zero-timeout timestamp waits become polls (Turnip only).
11. **Shaders (ARM blob)**: clip/cull distance are stripped, and bool spec-constant composites are rewritten.
12. **Side effects**:
    - Creates `/sdcard/wrapper/...` directories at load.
    - BCn decode `mkdir`s a `com.winlator.cmod` cache path.
    - Turnip path: patches the driver's GOT in memory (`mprotect`).
    - Holds an open `/dev/dma_heap/system-uncached` (or `/dev/ion`) fd per physical device.
    - Several Wayland roundtrips and a `banner_ahb_v1` bind per surface query.
13. **Env contract**: all of the variables in 1.4 that the app writes must keep their names and meanings, or the app must change at the same time (`WaylandAdapterSettings.java:61-68`, `XServerDisplayActivity.java` lines in 1.4). The compositor-side `BANNER_WAYLAND_*` variables (`A:…/waylandcomp/src/driver_probe.c:13-40`) are not read by the adapter.

Known bugs and quirks found while reading (the Rust version can fix these, but each fix changes what a game sees):
- The instance-extension forward loop indexes the extension table instead of the app's list (`wrapper_instance.c:285-294`).
- Duplicate extension names can reach the driver's vkCreateDevice (`wrapper_device.c:295-298`).
- The `dmaheap` path re-picks `memoryTypeIndex` by OR-ing property flags with `memoryTypeBits` (`wrapper_device_memory.c:124-129`).
- `CmdCopyBufferToImage` reads `wi->info.format` before checking `wi` for NULL (`wrapper_device.c:943-948`).
- The BCn decode writes whole 4×4 blocks into a `w×h` staging buffer, which can overrun for sizes that are not multiples of 4 (`wrapper_bcdec.c:55-60`, `:219-225`).
- `patch_OpConstantComposite…` gets a byte count but walks words (`wrapper_device.c:838`, `spirv_patcher.cpp:87-99`).
- `wrapper_BindBufferMemory` unlocks a mutex it does not hold on its error path (`wrapper_device.c:469-474`).
- `get_executable_name` leaks memory, and its result points into the middle of the malloc'd buffer (`wrapper_log.c:29-46`).

## 6. Licences and credits

| Part | Licence | Authors / credit |
|---|---|---|
| Mesa runtime + WSI (`wsi_common*.c` "Copyright © 2015/2017 Intel Corporation", MIT header) and the generators (`vk_wrapper_trampolines_gen.py` "Copyright 2020 Intel", `vk_wrapper_features_gen.py` "Copyright © 2021 Intel", MIT) | MIT (Mesa core licence, `P:docs/license.rst`) | Mesa contributors |
| Wrapper sources `wrapper_*.c/h`, `graphicsenv_hook.cpp`, `spirv_patcher.cpp`, `wrapper_bcdec.c` | **No per-file header.** Lives in the Mesa tree, so presumably Mesa's MIT; **UNCLEAR, no explicit statement** | Original: **xMeM** (xMeM/mesa branch `wrapper`, "Android Vulkan wrapper sources", 2024-12-10; 16 commits on `src/vulkan/wrapper`). Extended by **Pipetto-crypto** (Pipetto-crypto/mesa wrapper-25; 106 commits on `src/vulkan/wrapper`; adrenotools loading, BCn CPU decode, logging, SPIR-V patcher, Mali/Adreno hacks). Pipetto's history starts with a squashed "Initial commit", so the xMeM → Pipetto link is inferred from the same file set and names, not seen in git |
| `bcdec.h` v0.97 | MIT **or** Unlicense, your choice (`P:bcdec.h:1434-1460`) | Sergii "iOrange" Kudlai; credits Aras Pranckevicius, Michael Schmidt |
| libadrenotools (linked; loaded from imagefs at run time) | BSD-2-Clause | Billy Laws (bylaws); Pipetto-crypto fork |
| Banner patches (`banner/**`: ahb, client fence, kgsl, passthrough, placed, system, Mali, build script) | **No licence header in the .c/.h/.py files** (UNCLEAR) | The412Banner. `banner-ahb-v1.xml`: "Copyright 2026 The412Banner", MIT |
| Mali switches | MIT (origin) | ported from **FristOneRR-Wrapperv1** (github.com/FristOneRR-Admin/FristOneRR-Wrapperv1, commit 834d827e); the credit is kept in each patched spot |
| HDR patch | MIT (upstream Mesa) | upstream Mesa commits listed in 4.10. **UNCLEAR:** their authors were not looked up (the GitHub mirror lookup failed) |
| leegao tree (not shipped) | Mesa MIT; `bc7.comp` header Hans-Kristian Arntzen (MIT) | Lee Gao (leegao) |

Note: The412Banner/bionic-vulkan-wrapper has no repo-level licence on GitHub (`gh api …/license` gives 404).

## 7. Size (lines)

What compiles into the shipped adapter (P base, before patches):

| File | Lines |
|---|---:|
| `wrapper/wrapper_device.c` | 1176 |
| `wrapper/wrapper_physical_device.c` | 778 |
| `wrapper/wrapper_device_memory.c` | 542 |
| `wrapper/wrapper_instance.c` | 402 |
| `wrapper/wrapper_bcdec.c` (+ `bcdec.h` 1489 third-party) | 389 |
| `wrapper/wrapper_log.c` / `.h` | 170 / 56 |
| `wrapper/wrapper_private.h` / `wrapper_util.h` / `wrapper_bcdec.h` | 158 / 22 / 23 |
| `wrapper/spirv_patcher.cpp` / `.hpp` | 134 / 18 |
| `wrapper/graphicsenv_hook.cpp` / `.hpp` | 73 / 14 |
| `wrapper/vk_wrapper_trampolines_gen.py` / `vk_wrapper_features_gen.py` (generators) | 222 / 330 |
| `wrapper/meson.build` | 105 |
| `wsi/wsi_common_wayland.c` | 3192 |
| `wsi/wsi_common.c` | 2332 |
| `wsi/wsi_common_drm.c` | 1014 |
| `wsi/wsi_common_x11.c` (X11, also in the .so) | 2976 |
| `wsi/wsi_common_android.c` (X11 AHB path) | 388 |
| `wsi/wsi_common_private.h` / `wsi_common.h` | 474 / 395 |
| `loader/loader_wayland_helper.c` (libwayland fallbacks) | 146+ (read up to `:148`) |

Banner layer (`B:banner/`):

| File | Lines |
|---|---:|
| `ahb/banner_ahb_wsi_mesa242.py` (zero-copy WSI, ~720 lines of C inside) | 1115 |
| `hdr/banner_wayland_hdr.patch` | 808 |
| `build_wayland_wrapper.sh` (build + inline patches) | 671 |
| `passthrough/banner_passthrough_patch.py` / `.c` / `.h` | 279 / 208 / 72 |
| `system/banner_wayland_system.patch` | 262 |
| `placed/banner_placed_export.py` | 211 |
| `kgsl/banner_kgsl_poll.h` | 205 |
| `ahb/banner_ahb_client_fence.py` | 180 |
| `ahb/banner-ahb-v1.xml` (+ generated `-client-protocol.h` 268, `-protocol.c` 72) | 124 |
| `mali/banner_mali.h` | 75 |

Compositor and app side (`A:`): `waylandcomp/src/ahb_swapchain.c` 503 (+ `.h` 103), `protocols/banner-ahb-v1.xml` 135, `wl_color_mgmt.c` 1301, `vk_present.c` 2543, `driver_probe.c` 769, `core/WaylandAdapter.java` 218, `core/WaylandAdapterSettings.java` 314, `core/WaylandGameDriver.java` 362.

libadrenotools (`AT:`): `src/driver.cpp` 234, `src/hook/hook_impl.cpp` 229.

leegao tree in this repo (not shipped, reference only): `wrapper_device.c` 1949, `wrapper_physical_device.c` 639, `wrapper_device_memory.c` 560, `wrapper_instance.c` 467, `wrapper_private.h` 494, `wrapper_debug.c` 420, `bc6.comp` 800, `bc7.comp` 520, `s3tc.comp` 365, `bcdec.c` 253 (+ `bcdec.h` 1512), `spirv_edit.cpp` 227, `artifacts.cpp` 212, `make_mask.py` 630, `vk_unwrapper_gen.py` 385, `wsi/wsi_common_ahardware_buffer.c` 354.

Rough size of the real logic a Rust port must reproduce: about 3.3k lines of wrapper C, about 1.8k lines of Banner C (inside the patch scripts), and the parts of the Mesa WSI that are used (Wayland about 3.2k, common about 2.3k, drm about 1k). Generated dispatch code is not counted.
