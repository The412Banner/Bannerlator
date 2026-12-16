#pragma once
// C interface of libmlr_lsfg.so: native LSFG frame generation (Lossless Scaling 3.1's shader chain, ported to Android;
// GPL-3.0: LICENSE, origin in THIRD_PARTY_NOTICES.md; this directory and ../dxbc came through the user's nx2android port).
// The 25 compute shaders are not ours to ship: the player supplies their own copy of Lossless.dll (Lossless Scaling,
// Steam app 993090). It is read as data (never loaded), its DXBC shaders are translated to SPIR-V once by DXVK's
// translator (../dxbc, zlib licence) on a thread of their own, and cached next to it.
//
// The Machlator runtime does not link this library: runtime/graphics/framegen/lsfg_host.cpp opens it with dlopen when
// the launcher passed a Lossless.dll, and reaches it only through the functions below (no C++ type crosses the
// boundary; each side has its own C++ runtime).
//
// Order of use: lsfgb_set_log, lsfgb_start once; then per presented frame lsfgb_status() -> lsfgb_init(...) once ->
// lsfgb_prepare(...) when the frame size or a setting changed -> lsfgb_plan(...) -> lsfgb_process(...) ->
// lsfgb_generate(...) for each generated frame.
#include <vulkan/vulkan.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LSFGB_API __attribute__((visibility("default")))

enum { LSFGB_IDLE = 0, LSFGB_BUILDING = 1, LSFGB_CACHED = 2, LSFGB_READY = 3, LSFGB_NO_DLL = -1, LSFGB_FAILED = -2 };

// Every log line of the engine (prio: android/log.h priorities). Without a sink the lines go to logcat.
typedef void (*lsfgb_log_fn)(int prio, const char *tag, const char *msg);
LSFGB_API void lsfgb_set_log(lsfgb_log_fn fn);

// dll: the player's Lossless.dll; cache: the file for its translated shaders (rebuilt when missing or older than the
// DLL, on a thread of its own). Idempotent.
LSFGB_API void lsfgb_start(const char *dll, const char *cache);
LSFGB_API int lsfgb_status(void);              // LSFGB_*
LSFGB_API const char *lsfgb_reason(void);      // why it is not ready ("Lossless.dll: ...", "unsupported: driver lacks ...")
// The engine on the host's device (once the cache is built: LSFGB_CACHED). 1 when it is up (LSFGB_READY).
LSFGB_API int lsfgb_init(PFN_vkGetInstanceProcAddr gipa, VkInstance inst, VkPhysicalDevice pd, VkDevice dev);
// The chain for a w x h input of fmt, the frames wanted (2 = 2x, 3 = 3x), the display's refresh (Hz), the flow scale
// (0.25..1: the flow field's resolution) and the chain: performance (1) or quality (0). A changed size, format, flow
// scale or mode rebuilds the chain's images after vkDeviceWaitIdle: the caller holds its queue lock and no command
// buffer that used the old chain is still being recorded.
LSFGB_API int lsfgb_prepare(uint32_t w, uint32_t h, VkFormat fmt, uint32_t multiplier, float refresh_hz, float flow_scale,
                            int performance);
// How many frames to generate for this game frame (0 while its history fills: the first frames after a start, a
// resize or a pause).
LSFGB_API uint32_t lsfgb_plan(uint32_t capacity, uint64_t source_frames);
// The game frame in (src in GENERAL, left in GENERAL) and the chain's shared passes; every frame while frame
// generation is on, generations or not.
LSFGB_API void lsfgb_process(VkCommandBuffer cb, VkImage src, uint32_t w, uint32_t h, uint32_t generations);
// Generated frame g of the plan into a storage image (left in GENERAL). target_index (< 7) names the image: one
// index per distinct target image / view, so descriptor sets are not rewritten while a command buffer is pending.
LSFGB_API void lsfgb_generate(VkCommandBuffer cb, uint32_t g, uint32_t target_index, VkImage target,
                              VkImageView target_view, uint32_t w, uint32_t h);
LSFGB_API void lsfgb_reset(void);              // the history is stale (a new swapchain, a pause): the next frames fill it again
LSFGB_API void lsfgb_destroy(void);            // its GPU objects go (the caller waited for the device)

#ifdef __cplusplus
}
#endif
