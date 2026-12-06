// Winlator NeuralScale AMD FSR 4.1.1 Full INT8 Pipeline (Hexagon HTP NPU + Optimized Adreno GPU)
//
// Uses genuine AMD FSR 4.1.1 Full INT8 SPIR-V modules (pass-00..pass-27) and 131 KB initializers.bin:
//  - NPU Mode (Snapdragon 8 Elite / 8 Elite Gen 5):
//      Runs ONLY 2-3 lightweight GPU passes (optional pass-00 SPD, pass-01 prepass, pass-27 postpass)
//      while offloading ALL 12 deep neural U-Net blocks (pass-02..pass-26, 109 ops) to Hexagon HTP
//      via zero-copy AHardwareBuffer + native symmetric SFIXED_POINT_8 (0 pack/unpack/Convert passes,
//      0 CPU cache flushes, inter-frame micro-sleep, Sync & Async support, honest Sync GPU timer!).
//  - GPU Mode (Optimized DP4a):
//      Full 28-pass pipeline with Tier 1.1 direct output write (0 CmdBlitImage) and Tier 1.2
//      conditional Auto-Exposure SPD skip.
#pragma once

#include <vulkan/vulkan.h>
#include "fsr4_pipeline.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WlFsr411FullGpu WlFsr411FullGpu;

WlFsr411FullGpu *wl_fsr411_full_gpu_create(const WlVkDispatch *vk, const char *fsr4_dir, const char *power_mode);
void             wl_fsr411_full_gpu_destroy(WlFsr411FullGpu *ctx);
void             wl_fsr411_full_gpu_reset(WlFsr411FullGpu *ctx);
void             wl_fsr411_full_gpu_release_sync_events(WlFsr411FullGpu *ctx);
int              wl_fsr411_full_gpu_is_ready(const WlFsr411FullGpu *ctx);
int              wl_fsr411_full_gpu_is_npu_ready(const WlFsr411FullGpu *ctx);
const char      *wl_fsr411_full_gpu_npu_state(const WlFsr411FullGpu *ctx);
const char      *wl_fsr411_full_gpu_fail_reason(const WlFsr411FullGpu *ctx);

int wl_fsr411_full_gpu_dispatch(WlFsr411FullGpu *ctx, VkCommandBuffer cb,
                                const WlFsr4FrameDesc *frame,
                                VkImage color_img, VkFormat color_fmt,
                                VkImage depth_img, VkFormat depth_fmt,
                                VkImage motion_img, VkFormat motion_fmt,
                                VkImage exp_img, VkFormat exp_fmt,
                                VkImage out_img, VkFormat out_fmt, VkImageUsageFlags out_usage,
                                uint32_t ow, uint32_t oh,
                                int use_npu, int npu_sync, float sharpness,
                                int *out_used_npu,
                                uint32_t *out_gpu_us,
                                uint32_t *out_htp_us,
                                uint64_t *out_dispatches,
                                const char **out_reason);

#ifdef __cplusplus
}
#endif
