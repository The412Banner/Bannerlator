cmake_minimum_required(VERSION 3.22.1)

project(Winlator)

# Disable clang-tidy (AGP enables it by default but its include paths
# don't work with NDK cross-compilation for the lsfg-vk dependency)


set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -O2 -Wno-unused-function -Wimplicit-function-declaration")

add_subdirectory(OpenXR-SDK)
add_subdirectory(patchelf)
add_subdirectory(adrenotools)

# DXVK's DXBC->SPIR-V translator (zlib licence), vendored under thirdparty/dxbc
# from the same subset upstream lsfg-vk uses. Required by native LSFG frame
# generation: the Lossless Scaling shader chain is DXBC in every build that is
# downloadable from Steam, so the precompiled-SPIR-V path alone is not enough.
add_subdirectory(thirdparty/dxbc)

# bl-steam-host: the app's genuine Steam session host (launchMode=AppSteam) — a standalone
# arm64 executable packaged as libblsteamhost.so (exec'd from nativeLibraryDir, crash-isolated).
add_subdirectory(bl-steam-host)
# banner-gfx-layer: the graphics tag Vulkan layer for the HUD (libbanner_gfx_layer.so, staged into
# imagefs at launch by ImageFsInstaller.installGfxTagLayer).
add_subdirectory(banner-gfx-layer)
# lsfg-vk is built separately by build-lsfg.yml (standalone cmake)
# and its .so is copied to jniLibs. AGP's cmake integration enables
# clang-tidy which fails on NDK cross-compile of the lsfg-vk headers.
# add_subdirectory(lsfg-vk)

# Add Winlator shared library
add_library(winlator SHARED
        xr/engine.c
        xr/framebuffer.c
        xr/input.c
        xr/main.c
        xr/math.c
        xr/renderer.c
        winlator/drawable.c
        winlator/gpu_image.c
        winlator/sysvshared_memory.c
        winlator/xconnector_epoll.c
        winlator/alsa_client.c
        winlator/vulkan.c
        winlator/perf_turbo.c
        winlator/mali_counters.cpp
)

target_compile_options(winlator PRIVATE -Wall -Wextra)

target_link_libraries(winlator
        log
        android
        jnigraphics
        openxr_loader
        aaudio
        EGL
        GLESv2
        GLESv3
        adrenotools
)

# DrawableBufferPool native heap (ERL bug report #2): tiny dependency-free lib
# (libc + JNI only) backing the X-server Drawable buffer pool with calloc/free in
# the native heap, bypassing ART's small non-compacting non-moving space which
# fragments under cursor/drawable churn. Own .so so it stays off every other path.
add_library(drawablepool SHARED
        winlator/drawablepool.c
)

target_compile_options(drawablepool PRIVATE -Wall -Wextra)

target_link_libraries(drawablepool
        log
)

# Add Fake Input library for controller emulation (loaded via LD_PRELOAD)
add_library(fakeinput SHARED
        winlator/fakeinput.cpp
)

target_compile_options(fakeinput PRIVATE -Wall -Wextra -fvisibility=hidden)

# BANNERIN, the controller-input transport reader (Rust, bannerin/): a static library with a plain
# C ABI (bannerin/include/bannerin.h), built by CI before Gradle runs (bannerin/ci/build.sh from
# .github/workflows/_build.yml). It depends on libc/libdl/pthread only and is linked with
# --exclude-libs so none of its symbols is exported from the preloaded library.
set(BANNERIN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/bannerin)
set(BANNERIN_GUEST_LIB ${BANNERIN_DIR}/target/aarch64-linux-android/release/libbannerin_guest.a)
if(NOT EXISTS ${BANNERIN_GUEST_LIB})
    message(FATAL_ERROR "bannerin: ${BANNERIN_GUEST_LIB} is missing. Build it first: "
            "NDK_BIN=<ndk>/toolchains/llvm/prebuilt/linux-x86_64/bin bannerin/ci/build.sh android")
endif()
add_library(bannerin_guest STATIC IMPORTED)
set_target_properties(bannerin_guest PROPERTIES
        IMPORTED_LOCATION ${BANNERIN_GUEST_LIB}
        INTERFACE_INCLUDE_DIRECTORIES ${BANNERIN_DIR}/include
)

target_link_libraries(fakeinput
        log
        dl
        bannerin_guest
)
target_link_options(fakeinput PRIVATE "-Wl,--exclude-libs,libbannerin_guest.a")

# Force SSBS: keeps PSTATE.SSBS set across Wine's signal returns on arm64ec layers that were not
# rebuilt with WINE_FORCE_SSBS (loaded via LD_PRELOAD when the container/game toggle is on).
# sigaction/signal/bsd_signal must stay default-visible, so no -fvisibility=hidden here.
add_library(ssbs SHARED
        winlator/ssbs_adapter.c
)

target_compile_options(ssbs PRIVATE -Wall -Wextra)

target_link_libraries(ssbs
        dl
)

# Locale fix: Android's setlocale(…, "") always answers "C.UTF-8", so Wine ignored the container's
# LC_ALL and ran CJK games with code page 1252. Loaded via LD_PRELOAD for every game (see locale_fix.c).
add_library(locale_fix SHARED
        winlator/locale_fix.c
)

target_compile_options(locale_fix PRIVATE -Wall -Wextra)

target_link_libraries(locale_fix
        dl
)

# Android 10 and older: libc functions added in API 30 (memfd_create, C11 threads, thrd_exit, statx) that
# the imagefs libraries and the Turnip drivers import. Loaded via LD_PRELOAD only below API 30 (see android10_compat.c).
add_library(android10_compat SHARED
        winlator/android10_compat.c
)

target_compile_options(android10_compat PRIVATE -Wall -Wextra -fvisibility=hidden)

# Hostname fix: Android's hostname is "localhost", so Epic Online Services found its own address as
# 127.0.0.1 and online play had nothing to offer a peer. Loaded via LD_PRELOAD for every game (see hostname_fix.c).
add_library(hostname_fix SHARED
        winlator/hostname_fix.c
)

target_compile_options(hostname_fix PRIVATE -Wall -Wextra)

target_link_libraries(hostname_fix
        dl
)

# Network games (test): streams a game's files from a network drive as Wine reads them. Loaded via LD_PRELOAD for
# network games only (see netfs.c and netdrive/NetStream.kt).
add_library(netfs SHARED
        winlator/netfs.c
)

target_compile_options(netfs PRIVATE -Wall -Wextra -fvisibility=hidden)

target_link_libraries(netfs
        dl
)

add_library(vulkan_renderer SHARED
        winlator/vulkan_jni.cpp
        winlator/stream_jni.cpp
        winlator/VulkanRendererContext.cpp
        winlator/VulkanRendererScanout.cpp
        winlator/lsfg/lsfg_probe.cpp
        winlator/lsfg/lsfg_dll.cpp
        winlator/lsfg/lsfg_dxbc.cpp
        winlator/lsfg/lsfg_vkd.cpp
        winlator/lsfg/lsfg_common.cpp
        winlator/lsfg/lsfg_shaders.cpp
        winlator/lsfg/lsfg_mipmaps.cpp
        winlator/lsfg/lsfg_alpha.cpp
        winlator/lsfg/lsfg_beta.cpp
        winlator/lsfg/lsfg_gamma.cpp
        winlator/lsfg/lsfg_delta.cpp
        winlator/lsfg/lsfg_generate.cpp
        winlator/lsfg/lsfg_chain.cpp
        winlator/lsfg/lsfg_pacer.cpp
        winlator/lsfg/lsfg_engine.cpp
        winlator/lsfg/lsfg_governor.cpp
        winlator/lsfg/lsfg_jni.cpp
        winlator/winfg/framegen.cpp
        winlator/winfg/winfg_vkd.cpp
        winlator/winfg/winfg_engine.cpp
        winlator/wfg/wfg_engine.cpp
        scanout/ScanoutContext.cpp
)

# --- WFG (WinNative/Winlator Frame Generator, qwertypower / DEVAR Entertainment LLC, MIT) ---
# COPIED unmodified from github.com/WinNative-Emu/WinNative app/src/main/cpp/wfg at WFG_UPSTREAM:
# vkr_dis.c, vkr_dis.h, shaders/*.comp, LICENSE.wfg. Ours: vk_dispatch.h (stand-in for
# WinNative's header), wfg_engine.{h,cpp}, gen_shaders.sh and the committed gen/shaders/*.spv.h
# it produces. A static C library because the renderer targets force -std=c++17; the X11
# renderer and the Wayland compositor each link it and keep their own dispatch table.
set(WFG_UPSTREAM "WinNative 72d145bc")
add_library(wfg STATIC winlator/wfg/vkr_dis.c)
target_include_directories(wfg PRIVATE winlator/wfg winlator/wfg/gen)
target_compile_options(wfg PRIVATE -fvisibility=hidden)

# --- win-fg chain provenance -------------------------------------------------
# The win-fg chain is COPIED into this tree from github.com/The412Banner/win-fg
# rather than linked, so nothing about it self-identifies: a device log could
# say which Bannerlator commit it came from, but not which win-fg. The layer
# build solves this by stamping `git describe` into libwin_fg.so; the native
# path needs its own answer.
#
# Two halves, deliberately:
#   WINFG_UPSTREAM   the upstream tag the sources were copied from. Hand-set,
#                    so UPDATE IT when you re-copy the chain.
#   WINFG_CHAIN_HASH a hash over the chain sources themselves, computed here at
#                    configure time. This one cannot rot - edit any chain file
#                    and it changes, including a local edit that never went
#                    upstream, which is exactly the case a hand-set tag hides.
set(WINFG_UPSTREAM "v0.3.0")
set(WINFG_CHAIN_SRC
        winlator/winfg/framegen.cpp
        winlator/winfg/framegen.hpp
        winlator/winfg/record_impl.inc
        winlator/winfg/config.hpp
        winlator/winfg/embedded_shaders.hpp
        winlator/winfg/winfg_engine.cpp
)
set(WINFG_HASH_INPUT "")
foreach(f ${WINFG_CHAIN_SRC})
    file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/${f}" _h)
    string(APPEND WINFG_HASH_INPUT "${_h}")
endforeach()
string(SHA256 WINFG_CHAIN_HASH_FULL "${WINFG_HASH_INPUT}")
string(SUBSTRING "${WINFG_CHAIN_HASH_FULL}" 0 12 WINFG_CHAIN_HASH)
message(STATUS "win-fg chain: ${WINFG_UPSTREAM} (src ${WINFG_CHAIN_HASH})")

target_compile_definitions(vulkan_renderer PRIVATE
        WINFG_UPSTREAM="${WINFG_UPSTREAM}"
        WFG_UPSTREAM="${WFG_UPSTREAM}"
        WINFG_CHAIN_HASH="${WINFG_CHAIN_HASH}"
)

target_compile_options(vulkan_renderer PRIVATE
        -Wall -Wextra -fvisibility=hidden -std=c++17
)

target_link_libraries(vulkan_renderer
        log
        android
        nativewindow
        vulkan
        adrenotools
        dxbc
        wfg
        dl
        atomic
)

# SurfaceFlinger (ASurfaceRenderer / ASR) host renderer — ported from
# GameNative PR #1582 (André Vito), built on StevenMX's scanout work.
# Self-contained: standard NDK + dlsym'd ASurfaceControl/ASurfaceTransaction
# (gated to API>=29 at runtime); the scanout AHB arrives via JNI.
add_library(asurface_renderer SHARED
        asurfacerenderer/asurface_jni.cpp
        asurfacerenderer/ASurfaceRendererContext.cpp
        asurfacerenderer/blit_converter.cpp
)

target_compile_options(asurface_renderer PRIVATE
        -Wall -Wextra -fvisibility=hidden -std=c++17
)

# EGL + GLESv3: the BGRA->RGBA GPU converter (blit_converter.cpp, GN #1620) owns a
# private EGL context + GLES3.1 compute / GLES3.0 fragment blit on a dedicated thread.
target_link_libraries(asurface_renderer
        log
        android
        dl
        atomic
        EGL
        GLESv3
)

# AHBImage native (GN #1620): the fenced 3-buffer CPU scanout swapchain used by the
# ASR renderer for CPU-drawn window chrome. Kept as its own .so (mirrors GN) so it
# is not dragged onto the GL/Vulkan path; AHBImage.java does loadLibrary("ahbimage").
add_library(ahbimage SHARED
        asurfacerenderer/ahbimage.c
)

target_compile_definitions(ahbimage PRIVATE
        EGL_EGLEXT_PROTOTYPES
        GL_GLEXT_PROTOTYPES
)

target_compile_options(ahbimage PRIVATE -Wall -Wextra)

target_link_libraries(ahbimage
        log
        android
        EGL
        GLESv2
)

# Small standalone direct-scanout lib for the GL (and any non-Vulkan) renderer.
# Compiles ScanoutContext.cpp into itself (object duplicated with vulkan_renderer
# by design — simpler/safer than a third shared lib; ScanoutContext has no global
# state). Links log/android/dl/atomic only — NO vulkan, NO adrenotools — so a GL
# container can load it without dragging Vulkan/adreno deps onto the GL path.
add_library(direct_scanout SHARED
        scanout/directscanout_jni.cpp
        scanout/ScanoutContext.cpp
)

target_compile_options(direct_scanout PRIVATE
        -Wall -Wextra -fvisibility=hidden -std=c++17
)

target_link_libraries(direct_scanout
        log
        android
        dl
        atomic
)


# pasink — tiny PulseAudio client (dlopen-based) to suspend/resume the guest audio sink and recover
# the output route after backgrounding / HDMI route changes. No pulse link deps (pure dlopen/dlsym).
add_library(pasink SHARED
        pasink/pasink.c
)

target_link_libraries(pasink
        log
        dl
)

# steamctrl — optional Steam Controller support (2015 + 2026 models, Bluetooth LE / USB). A small
# JNI bridge over SDL3's gamepad API; SDL3 comes from the vendored official release AAR through
# prefab (buildFeatures.prefab). Linking SDL3::SDL3 is also what packages libSDL3.so into the APK
# (the AAR has no jni/ folder). Only SDL's HIDAPI Steam drivers are enabled at runtime, so SDL opens
# no other controller — see steamctrl/steam_controller_bridge.cpp.
find_package(SDL3 REQUIRED CONFIG)

add_library(steamctrl SHARED
        steamctrl/steam_controller_bridge.cpp
)

target_link_libraries(steamctrl
        SDL3::SDL3
        log
)

# HUD GPU load and clock without root on Adreno devices whose kgsl sysfs is blocked for apps
# (widget/gpu/KgslGpuFallback.kt). Ported from DroidDeck.
add_library(gpuclock SHARED
        gpuclock/kgsl_clock.c
        gpuclock/kgsl_busy.c
)

# The phone's own Vulkan driver for the device details pop-up (deviceinfo/VulkanInfo.kt). Ported from DroidDeck.
add_library(deviceinfo SHARED deviceinfo/vkinfo.c)
target_link_libraries(deviceinfo dl)

# Embedded Wayland compositor (experimental parallel runtime) — see waylandcomp/CMakeLists.txt.
add_subdirectory(waylandcomp)

# NeuralScale in-game upscaler: Vulkan layer VK_LAYER_WINLATOR_fsr4_npu -> lib/arm64-v8a/libVkLayer_winlator_fsr4_npu.so.
# neuralscale/layer is the upstream folder (Winlator-NeuralScale v6, see neuralscale/README.md) with its own CMakeLists.
# Its SPIR-V passes are data files (neuralscale-core.tzst, neuralscale/build-core-pack.sh), not built here.
# -Bsymbolic keeps the layer's exported vkGetInstanceProcAddr/vkGetDeviceProcAddr bound to the layer when a libvulkan
# in the global scope exports the same names (as the DroidDeck port does).
add_subdirectory(neuralscale/layer)
target_link_options(VkLayer_winlator_fsr4_npu PRIVATE -Wl,-Bsymbolic)

# Own NPU upscaler for the finished picture (scaling mode NPU, Rust Wayland compositor): dlopened by bwl_fx (npu.rs).
add_library(banner_npusr SHARED npusr/npusr.c neuralscale/layer/fsr4_qnn.c)
target_compile_options(banner_npusr PRIVATE -O2 -fvisibility=hidden -Wno-unused-function)
target_link_libraries(banner_npusr nativewindow log dl m)

# proot is not built here: the Linux runtime carries its own (tools/linuxfs/prebuilt/proot/README.md);
# the old tree in proot/ could not exec on current Android.
