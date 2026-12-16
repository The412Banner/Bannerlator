cmake_minimum_required(VERSION 3.22.1)
project(machlator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Bannerlator: the runtime sits beside this file (machlator/runtime), see ../BANNERLATOR.md.
set(RUNTIME_DIR "${CMAKE_CURRENT_SOURCE_DIR}/runtime")

# CPU baseline of every library below, the same as ARCH_FLAGS in tools/build_apk.py (docs/runtime-audit.md, 3.8): LSE
# atomics (ldadd / cas / swp) and LDAPR inline instead of the NDK's ARMv8.0 outline helpers (__aarch64_ldadd8_acq_rel
# ...). The game binary itself needs ARMv8.5. add_compile_options reaches C, C++ and asm of the targets declared after it.
add_compile_options(-march=armv8.2-a+lse+rcpc)
# Bannerlator: the NDK's CMake toolchain turns on _FORTIFY_SOURCE for optimised builds; build_apk.py calls clang
# directly without it, and the runtime takes the address of string functions (darwin_crt.cpp), which the fortify
# overloads make ambiguous.
add_compile_options(-U_FORTIFY_SOURCE)

# The source lists of the add_library() calls and of target_sources(machlator ...) below are the single description of
# what goes into the native libraries: tools/build_apk.py (the build that produces every APK) reads them from this
# file. Keep one source per line, either "${RUNTIME_DIR}/<path>" or a path relative to android-app/.
#
# add_library(machlator ...) is the core: it knows no game and links on its own (tools/build_apk.py --core-only checks
# that). Game profiles (runtime/profiles/<id>/) are added by target_sources below; each registers itself with the core
# (runtime/game/game_profile.hpp).
add_library(machlator SHARED
    src/main/cpp/jni_bridge.cpp
    "${RUNTIME_DIR}/core/logger.cpp"
    "${RUNTIME_DIR}/core/device_info.cpp"
    "${RUNTIME_DIR}/core/trampoline_pool.cpp"
    "${RUNTIME_DIR}/loader/macho_parser.cpp"
    "${RUNTIME_DIR}/loader/symbol_resolver.cpp"
    "${RUNTIME_DIR}/loader/tls_manager.cpp"
    "${RUNTIME_DIR}/loader/macho_functions.cpp"
    "${RUNTIME_DIR}/loader/macho_mapper.cpp"
    "${RUNTIME_DIR}/loader/macho_unwind.cpp"
    "${RUNTIME_DIR}/loader/dyld_compat.cpp"
    "${RUNTIME_DIR}/darwin/darwin_errno_fs.cpp"
    "${RUNTIME_DIR}/darwin/darwin_memory.cpp"
    "${RUNTIME_DIR}/darwin/darwin_threads.cpp"
    "${RUNTIME_DIR}/darwin/darwin_sync.cpp"
    "${RUNTIME_DIR}/darwin/thread_placement.cpp"
    "${RUNTIME_DIR}/darwin/darwin_dispatch.cpp"
    "${RUNTIME_DIR}/darwin/darwin_sysctl_env.cpp"
    "${RUNTIME_DIR}/darwin/gog_services.cpp"
    "${RUNTIME_DIR}/darwin/playfab_party_stub.cpp"
    "${RUNTIME_DIR}/darwin/darwin_signals.cpp"
    "${RUNTIME_DIR}/darwin/darwin_crt.cpp"
    "${RUNTIME_DIR}/darwin/darwin_tsd.cpp"
    "${RUNTIME_DIR}/darwin/darwin_mach_host.cpp"
    "${RUNTIME_DIR}/darwin/darwin_commoncrypto.cpp"
    "${RUNTIME_DIR}/darwin/darwin_libsystem_ext.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_bridge.cpp"
    "${RUNTIME_DIR}/darwin/libcxx_wide.cpp"
    "${RUNTIME_DIR}/objc/objc_runtime.cpp"
    "${RUNTIME_DIR}/frameworks/frameworks_core.cpp"
    "${RUNTIME_DIR}/frameworks/frameworks_ext.cpp"
    "${RUNTIME_DIR}/frameworks/zip_extract.cpp"
    "${RUNTIME_DIR}/frameworks/code_signature.cpp"
    "${RUNTIME_DIR}/frameworks/darwin_compat_shims.cpp"
    "${RUNTIME_DIR}/frameworks/steam_bridge.cpp"
    "${RUNTIME_DIR}/frameworks/host_net_util.cpp"
    "${RUNTIME_DIR}/frameworks/curl_shims.cpp"
    "${RUNTIME_DIR}/frameworks/carbon_keylayout.cpp"
    "${RUNTIME_DIR}/frameworks/core_haptics.cpp"
    "${RUNTIME_DIR}/frameworks/iokit_hid.cpp"
    "${RUNTIME_DIR}/frameworks/av_media.cpp"
    "${RUNTIME_DIR}/frameworks/av_objects.cpp"
    "${RUNTIME_DIR}/darwin/darwin_libarchive.cpp"
    "${RUNTIME_DIR}/frameworks/discord_stub.cpp"
    "${RUNTIME_DIR}/audio/audio_shim.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_context.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/gpu_allocator.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_dispatch.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/vk_driver_loader.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/gpu_turbo.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/mali_counters.cpp"
    "${RUNTIME_DIR}/graphics/vulkan/perf_hint.cpp"
    "${RUNTIME_DIR}/graphics/framegen/lsfg_host.cpp"
    "${RUNTIME_DIR}/graphics/nn/nn_vk.cpp"
    "${RUNTIME_DIR}/graphics/mvk/mvk_direct.cpp"
    "${RUNTIME_DIR}/graphics/mvk/set_fold.cpp"
    "${RUNTIME_DIR}/graphics/mvk/pipeline_book.cpp"
    "${RUNTIME_DIR}/graphics/mvk/late_pipelines.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_shaders.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_tess.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_decode.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_layout.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_const_hoist.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_rt_link.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_interface.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_memory.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_cfg.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_ops.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_textures.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_lower_builtins.cpp"
    "${RUNTIME_DIR}/graphics/metal/spirv_relaxed.cpp"
    "${RUNTIME_DIR}/graphics/metal/air_cfg_struct.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_preprocess.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_lexer.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_parser.cpp"
    "${RUNTIME_DIR}/graphics/metal/msl_to_air.cpp"
    "${RUNTIME_DIR}/graphics/metal/constexpr_sampler.cpp"
    "${RUNTIME_DIR}/graphics/metal/compile_governor.cpp"
    "${RUNTIME_DIR}/graphics/metal/metal_runtime.cpp"
    "${RUNTIME_DIR}/game/cpu_profiler.cpp"
    "${RUNTIME_DIR}/game/game_runner.cpp"
    "${RUNTIME_DIR}/game/program_image.cpp"
    "${RUNTIME_DIR}/game/game_profile.cpp"
    "${RUNTIME_DIR}/game/runner_markers.cpp"
    "${RUNTIME_DIR}/game/verified_patch.cpp"
    "${RUNTIME_DIR}/game/cpu_compat.cpp"
    "${RUNTIME_DIR}/vfs/net_crypto.cpp"
    "${RUNTIME_DIR}/vfs/net_client.cpp"
    "${RUNTIME_DIR}/vfs/net_cache.cpp"
    "${RUNTIME_DIR}/vfs/net_vfs.cpp"
)

# Engine modules (runtime/engines/<id>/) and game profiles.
target_sources(machlator PRIVATE
    "${RUNTIME_DIR}/engines/ue4/ue4_module.cpp"
    "${RUNTIME_DIR}/engines/unity/unity_player.cpp"
    "${RUNTIME_DIR}/engines/unity/rewired_pad.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_profile.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_build.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_cvars.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_engine.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/cp2077_memory_budget.cpp"
    "${RUNTIME_DIR}/profiles/cp2077/bink_trace.cpp"
    "${RUNTIME_DIR}/profiles/palworld/palworld_profile.cpp"
    "${RUNTIME_DIR}/profiles/pathofexile/poe_profile.cpp"
)

target_include_directories(machlator PRIVATE "${RUNTIME_DIR}")
# Nothing interposes the runtime's exported symbols (the guest binds through SymbolResolver, not ELF lookup), so
# calls between them may be direct and inlined. No (Thin)LTO: top-level asm (objc_msgSend) references
# mlr_objc_imp_cache / mlr_objc_lookup_imp by name, and LTO may internalize and rename such symbols.
target_compile_options(machlator PRIVATE -fno-semantic-interposition)
# Lock discipline checked at build time (runtime/core/thread_annotations.hpp).
target_compile_options(machlator PRIVATE -Wthread-safety -D_LIBCPP_ENABLE_THREAD_SAFETY_ANNOTATIONS)
# No vulkan: entry points are loaded at run time (runtime/graphics/vulkan/vk_dispatch.hpp).
target_link_libraries(machlator PRIVATE android dl aaudio mediandk log)

# Custom Vulkan driver hook (see docs/custom_drivers.md): -z global, no libc++.
add_library(mlr_vkhook SHARED "${RUNTIME_DIR}/graphics/vulkan/vk_driver_hook.cpp")
target_include_directories(mlr_vkhook PRIVATE "${RUNTIME_DIR}")
target_compile_options(mlr_vkhook PRIVATE -fno-exceptions -fno-rtti -fvisibility=hidden -fvisibility-inlines-hidden)
target_link_options(mlr_vkhook PRIVATE -nostdlib++ -Wl,-z,global)
target_link_libraries(mlr_vkhook PRIVATE dl log)

# LSFG frame generation, a library of its own (runtime/third_party/README.md): an Android port of the Lossless
# Scaling 3.1 shader chain (GPL-3.0) and DXVK's DXBC -> SPIR-V translator (zlib) that turns the shaders of the player's
# own Lossless.dll into Vulkan shaders. libmachlator.so does not link it: graphics/framegen/lsfg_host.cpp opens it with
# dlopen only when the launcher passed a Lossless.dll, and talks to it through the C functions of lsfg_bridge.h.
add_library(mlr_lsfg SHARED
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_alpha.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_beta.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_bridge.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_chain.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_common.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_delta.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_dll.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_dxbc.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_engine.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_gamma.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_generate.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_governor.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_mipmaps.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_pacer.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_probe.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_shaders.cpp"
    "${RUNTIME_DIR}/third_party/lsfg/lsfg_vkd.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_analysis.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_chunk_isgn.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_chunk_shex.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_common.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_compiler.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_decoder.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_defs.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_header.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_module.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_names.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_reader.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/dxbc/dxbc_util.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/spirv/spirv_code_buffer.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/spirv/spirv_module.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/util/util_log.cpp"
    "${RUNTIME_DIR}/third_party/dxbc/src/util/util_string.cpp"
)
set_target_properties(mlr_lsfg PROPERTIES CXX_STANDARD 17)
target_include_directories(mlr_lsfg PRIVATE
    "${RUNTIME_DIR}/third_party/lsfg"
    "${RUNTIME_DIR}/third_party/dxbc/include/dxbc"
    "${RUNTIME_DIR}/third_party/dxbc/include/spirv"
    "${RUNTIME_DIR}/third_party/dxbc/include/util"
    "${RUNTIME_DIR}/third_party/dxbc/include/dxvk")
# Third-party code as it came (-w); only the lsfgb_* functions are exported. The engine's logcat lines are redirected
# into the runtime's log by lsfg_log_redirect.h.
target_compile_options(mlr_lsfg PRIVATE -fexceptions -frtti -fvisibility=hidden -w -DNDEBUG -DVK_NO_PROTOTYPES=1
    -DVK_USE_PLATFORM_ANDROID_KHR -include "${RUNTIME_DIR}/third_party/lsfg/lsfg_log_redirect.h")
target_link_libraries(mlr_lsfg PRIVATE log)

# The Steam host (SteamHostService.kt, process ":steam"): signs Valve's Android Steam client - downloaded by the player
# from Valve's server, never in the APK - in with the launcher's session. Android side only: no runtime code, no game.
add_library(mlr_steamhost SHARED "src/main/cpp/steam_host/steam_host.cpp")
target_link_libraries(mlr_steamhost PRIVATE dl log)

# Bannerlator: what Machlator's tools/build_apk.py passes besides the CMake source lists (its :463-500).
# MLR_TRANSLATOR_ID = first 16 hex digits of the SHA-256 over runtime/graphics/metal (all but metal_runtime*), as
# build_apk.py translator_id() computes it; recompute when the vendored runtime changes (BANNERLATOR.md).
set_source_files_properties("${RUNTIME_DIR}/game/game_runner.cpp" PROPERTIES
    COMPILE_DEFINITIONS "MLR_BUILD_VERSION_RAW=0.4.12-bannerlator")
set_source_files_properties("${RUNTIME_DIR}/graphics/metal/metal_shaders.cpp" PROPERTIES
    COMPILE_DEFINITIONS "MLR_TRANSLATOR_ID=0x40b0b273d76e7c58ULL")
foreach(t machlator mlr_vkhook mlr_lsfg mlr_steamhost)
    target_compile_options(${t} PRIVATE -gline-tables-only -fno-omit-frame-pointer)
endforeach()

