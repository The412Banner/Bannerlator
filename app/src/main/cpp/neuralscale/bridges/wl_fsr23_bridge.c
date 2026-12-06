// Winlator Ludashi AMD FSR 3 (ffx_fsr3upscaler_x64.dll) & External FSR 2 (ffx_fsr2_api_x64.dll)
// -> AMD FSR 4 INT8 Hexagon HTP NPU Bridge
//
// Supports BOTH DirectX 12 (via vkd3d-proton zero-copy interop) and Vulkan,
// auto-detecting FSR 3.0 vs FSR 3.1 and FSR 2.0 vs FSR 2.1/2.2 struct layouts.
// Requires ZERO GPU spoofing — runs cleanly on Adreno/Turnip in No-GPU-Spoof mode.
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "wl_seam_client.h"
#include "wl_vkd3d_interop.h"
#include "wl_xess3_direct.h"

// ---- Common FFX error & basic types ----
typedef int32_t FfxErrorCode;
#define FFX_OK                              0
#define FFX_ERROR_INVALID_POINTER           (-2147483647 - 1)
#define FFX_ERROR_INVALID_ALIGNMENT         (-2147483647)
#define FFX_ERROR_INVALID_SIZE              (-2147483646)
#define FFX_ERROR_EOF                       (-2147483645)
#define FFX_ERROR_INVALID_PATH              (-2147483644)
#define FFX_ERROR_EOF_EX                    (-2147483643)
#define FFX_ERROR_MALFORMED_DATA            (-2147483642)
#define FFX_ERROR_OUT_OF_MEMORY             (-2147483641)
#define FFX_ERROR_INCOMPLETE_INTERFACE      (-2147483640)
#define FFX_ERROR_INVALID_ENUM              (-2147483639)
#define FFX_ERROR_INVALID_ARGUMENT          (-2147483638)
#define FFX_ERROR_OUT_OF_RANGE              (-2147483637)
#define FFX_ERROR_NULL_DEVICE               (-2147483636)

typedef struct { uint32_t width, height; } WlFfxDim2D;
typedef struct { float x, y; }             WlFfxFloat2D;

// ---- FSR 3 ABI structs (verified from FidelityFX SDK 1.0/1.1 fsr3 & fsr31) ----
typedef struct {
    uint32_t type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipCount;
    uint32_t flags;
    uint32_t usage;
} WlFfxResDesc3;

typedef struct {
    void         *resource;
    WlFfxResDesc3 description;
    uint32_t      state;
    uint16_t      name[64];
} WlFfxResource3;

typedef struct {
    uint32_t      heapType;
    WlFfxResDesc3 resourceDescription;
    uint32_t      initialState;
    uint32_t      initDataSize;
    void         *initData;
    const uint16_t *name;
    uint32_t      id;
} WlFfxCreateResDesc3;

typedef struct {
    WlFfxCreateResDesc3 reconstructedPrevNearestDepth;
    WlFfxCreateResDesc3 dilatedDepth;
    WlFfxCreateResDesc3 dilatedMotionVectors;
} WlFfxFsr3SharedResDescs;

typedef struct {
    void  *callbacks[16];
    void  *scratchBuffer;
    size_t scratchBufferSize;
    void  *device;
} WlFfxInterface3;

typedef struct {
    uint32_t        flags;
    WlFfxDim2D      maxRenderSize;
    WlFfxDim2D      displaySize;
    WlFfxInterface3 backendInterface;
    void           *fpMessage;
} WlFfxFsr30CtxDesc;

typedef struct {
    uint32_t        flags;
    WlFfxDim2D      maxRenderSize;
    WlFfxDim2D      maxUpscaleSize;
    void           *fpMessage;
    WlFfxInterface3 backendInterface;
} WlFfxFsr31CtxDesc;

typedef struct {
    void          *commandList;
    WlFfxResource3 color;
    WlFfxResource3 depth;
    WlFfxResource3 motionVectors;
    WlFfxResource3 exposure;
    WlFfxResource3 reactive;
    WlFfxResource3 transparencyAndComposition;
    WlFfxResource3 dilatedDepth;
    WlFfxResource3 dilatedMotionVectors;
    WlFfxResource3 reconstructedPrevNearestDepth;
    WlFfxResource3 output;
    WlFfxFloat2D   jitterOffset;
    WlFfxFloat2D   motionVectorScale;
    WlFfxDim2D     renderSize;
    bool           enableSharpening;
    float          sharpness;
    float          frameTimeDelta;
    float          preExposure;
    bool           reset;
    float          cameraNear;
    float          cameraFar;
    float          cameraFovAngleVertical;
    float          viewSpaceToMetersFactor;
} WlFfxFsr30DispatchDesc;

typedef struct {
    void          *commandList;
    WlFfxResource3 color;
    WlFfxResource3 depth;
    WlFfxResource3 motionVectors;
    WlFfxResource3 exposure;
    WlFfxResource3 reactive;
    WlFfxResource3 transparencyAndComposition;
    WlFfxResource3 dilatedDepth;
    WlFfxResource3 dilatedMotionVectors;
    WlFfxResource3 reconstructedPrevNearestDepth;
    WlFfxResource3 output;
    WlFfxFloat2D   jitterOffset;
    WlFfxFloat2D   motionVectorScale;
    WlFfxDim2D     renderSize;
    WlFfxDim2D     upscaleSize;
    bool           enableSharpening;
    float          sharpness;
    float          frameTimeDelta;
    float          preExposure;
    bool           reset;
    float          cameraNear;
    float          cameraFar;
    float          cameraFovAngleVertical;
    float          viewSpaceToMetersFactor;
    uint32_t       flags;
} WlFfxFsr31DispatchDesc;

// ---- FSR 2 ABI structs (verified from FidelityFX FSR 2.0 / 2.1.2 / 2.2.1) ----
typedef struct {
    uint32_t type;
    uint32_t format;
    uint32_t width;
    uint32_t height;
    uint32_t depth;
    uint32_t mipCount;
    uint32_t flags;
} WlFfxResDesc2;

typedef struct {
    void         *resource;
    uint16_t      name[64];
    WlFfxResDesc2 description;
    uint32_t      state;
    bool          isDepth;
    uint64_t      descriptorData;
} WlFfxResource21;

typedef struct {
    void         *resource;
    WlFfxResDesc2 description;
    uint32_t      state;
    bool          isDepth;
    uint64_t      descriptorData;
} WlFfxResource20;

typedef struct {
    void  *callbacks[12];
    void  *scratchBuffer;
    size_t scratchBufferSize;
} WlFfxInterface2;

typedef struct {
    uint32_t        flags;
    WlFfxDim2D      maxRenderSize;
    WlFfxDim2D      displaySize;
    WlFfxInterface2 callbacks;
    void           *device;
} WlFfxFsr2CtxDesc;

typedef struct {
    void           *commandList;
    WlFfxResource21 color;
    WlFfxResource21 depth;
    WlFfxResource21 motionVectors;
    WlFfxResource21 exposure;
    WlFfxResource21 reactive;
    WlFfxResource21 transparencyAndComposition;
    WlFfxResource21 output;
    WlFfxFloat2D    jitterOffset;
    WlFfxFloat2D    motionVectorScale;
    WlFfxDim2D      renderSize;
    bool            enableSharpening;
    float           sharpness;
    float           frameTimeDelta;
    float           preExposure;
    bool            reset;
    float           cameraNear;
    float           cameraFar;
    float           cameraFovAngleVertical;
} WlFfxFsr21DispatchDesc;

typedef struct {
    void           *commandList;
    WlFfxResource20 color;
    WlFfxResource20 depth;
    WlFfxResource20 motionVectors;
    WlFfxResource20 exposure;
    WlFfxResource20 reactive;
    WlFfxResource20 transparencyAndComposition;
    WlFfxResource20 output;
    WlFfxFloat2D    jitterOffset;
    WlFfxFloat2D    motionVectorScale;
    WlFfxDim2D      renderSize;
    bool            enableSharpening;
    float           sharpness;
    float           frameTimeDelta;
    float           preExposure;
    bool            reset;
    float           cameraNear;
    float           cameraFar;
    float           cameraFovAngleVertical;
} WlFfxFsr20DispatchDesc;

typedef struct {
    VkDevice                  vkDevice;
    VkPhysicalDevice          vkPhysicalDevice;
    PFN_wlVkGetDeviceProcAddr vkDeviceProcAddr;
} WlFfxVkDevCtx3;

// ---- Shared Helpers ----
#define WL_FSR23_MAGIC 0x574C4632u /* "WLF2" */

typedef struct WlFsr23Ctx {
    uint32_t magic;
    int      is_fsr3;
    int      is_fsr31;
    int      is_dx12;
    int      needs_reset;
    uint32_t flags;
    uint32_t max_rw, max_rh;
    uint32_t disp_w, disp_h;
    void    *d3d12_dev;
    WlSeamClient seam;
    WlXess3State xess3;
    WlID3D12DXVKInteropDevice1 *dx12_interop;
} WlFsr23Ctx;

typedef struct {
    uint32_t   magic;
    uint32_t   pad;
    WlFsr23Ctx *ctx;
} WlFsrContextHeader;

static volatile uint32_t g_last_quality_mode = WLFSR4_QUALITY_AUTO;

static float fsr_halton(int32_t index, int32_t base) {
    float f = 1.0f, r = 0.0f;
    int32_t cur = index;
    while (cur > 0) {
        f /= (float)base;
        r += f * (float)(cur % base);
        cur /= base;
    }
    return r;
}

static float fsr_quality_ratio(uint32_t mode) {
    switch (mode) {
        case 0: return 1.0f; /* Native AA */
        case 1: return 1.5f; /* Quality */
        case 2: return 1.7f; /* Balanced */
        case 3: return 2.0f; /* Performance */
        case 4: return 3.0f; /* Ultra Performance */
        default: return 0.0f;
    }
}

static uint32_t fsr_mode_to_wl(uint32_t mode) {
    switch (mode) {
        case 0: return WLFSR4_QUALITY_NATIVE_AA;
        case 1: return WLFSR4_QUALITY_QUALITY;
        case 2: return WLFSR4_QUALITY_BALANCED;
        case 3: return WLFSR4_QUALITY_PERF;
        case 4: return WLFSR4_QUALITY_ULTRA_PERF;
        default: return WLFSR4_QUALITY_AUTO;
    }
}

static uint32_t fsr_infer_quality(uint32_t rw, uint32_t ow) {
    if (rw == 0u || ow == 0u) return WLFSR4_QUALITY_AUTO;
    float r = (float)ow / (float)rw;
    if (r < 1.15f) return WLFSR4_QUALITY_NATIVE_AA;
    if (r < 1.38f) return WLFSR4_QUALITY_ULTRA_QUAL;
    if (r < 1.60f) return WLFSR4_QUALITY_QUALITY;
    if (r < 1.85f) return WLFSR4_QUALITY_BALANCED;
    if (r < 2.45f) return WLFSR4_QUALITY_PERF;
    return WLFSR4_QUALITY_ULTRA_PERF;
}

static uint32_t fsr_fmt_to_vk(uint32_t f) {
    switch (f) {
        case 3:  return 109; /* R32G32B32A32_SFLOAT */
        case 4:  return 97;  /* R16G16B16A16_SFLOAT */
        case 5:  return 103; /* R32G32_SFLOAT */
        case 8:  return 64;  /* A2B10G10R10_UNORM_PACK32 */
        case 10: return 37;  /* R8G8B8A8_UNORM */
        case 12: return 43;  /* R8G8B8A8_SRGB */
        case 13: return 122; /* B10G11R11_UFLOAT_PACK32 */
        case 14: return 83;  /* R16G16_SFLOAT */
        case 24: return 100; /* R32_SFLOAT */
        default: return 0;   /* layer resolves from vkCreateImage table */
    }
}

static uint32_t fsr_state_to_vk_layout(uint32_t st, int is_depth) {
    if (st & (1u << 1)) return 1u; /* UNORDERED_ACCESS -> GENERAL */
    if (st & ((1u << 2) | (1u << 3))) return is_depth ? 4u : 5u; /* COMPUTE/PIXEL_READ */
    if (st & (1u << 4)) return 6u; /* COPY_SRC */
    if (st & (1u << 5)) return 7u; /* COPY_DEST */
    if (st & (1u << 8)) return 2u; /* RENDER_TARGET */
    return 1u;
}

static uint32_t fsr_state_to_d3d12(uint32_t st) {
    if (st & (1u << 1)) return 0x8u;   /* UNORDERED_ACCESS */
    if (st & (1u << 2)) return 0x40u;  /* NON_PIXEL_SHADER_RESOURCE */
    if (st & (1u << 3)) return 0x80u;  /* PIXEL_SHADER_RESOURCE */
    if (st & (1u << 4)) return 0x800u; /* COPY_SOURCE */
    if (st & (1u << 5)) return 0x400u; /* COPY_DEST */
    if (st & (1u << 8)) return 0x4u;   /* RENDER_TARGET */
    return 0x40u;
}

static uint32_t fsr_flags_to_wl(uint32_t flags) {
    uint32_t out = 0;
    if (flags & (1u << 0)) out |= WLFSR4_FLAG_HDR;
    if (flags & (1u << 1)) out |= WLFSR4_FLAG_DISPLAY_RES_MV;
    if (flags & (1u << 2)) out |= WLFSR4_FLAG_MV_JITTERED;
    if (flags & (1u << 3)) out |= WLFSR4_FLAG_DEPTH_INVERTED;
    if (flags & (1u << 5)) out |= WLFSR4_FLAG_AUTO_EXPOSURE;
    return out;
}

static int ptr_belongs_to_vk_backend(void *fn_ptr) {
    if (!fn_ptr) return 0;
    HMODULE hm = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)fn_ptr, &hm) || !hm) {
        return 0;
    }
    char path[MAX_PATH];
    DWORD len = GetModuleFileNameA(hm, path, MAX_PATH);
    if (!len) return 0;
    for (DWORD i = 0; i < len; i++) {
        if (path[i] >= 'A' && path[i] <= 'Z') path[i] = (char)(path[i] - 'A' + 'a');
    }
    if (strstr(path, "_vk") || strstr(path, "vulkan")) return 1;
    return 0;
}

static int ptr_belongs_to_dx12_backend(void *fn_ptr) {
    if (!fn_ptr) return 0;
    HMODULE hm = NULL;
    if (!GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCSTR)fn_ptr, &hm) || !hm) {
        return 0;
    }
    char path[MAX_PATH];
    DWORD len = GetModuleFileNameA(hm, path, MAX_PATH);
    if (!len) return 0;
    for (DWORD i = 0; i < len; i++) {
        if (path[i] >= 'A' && path[i] <= 'Z') path[i] = (char)(path[i] - 'A' + 'a');
    }
    if (strstr(path, "dx12") || strstr(path, "d3d12")) return 1;
    return 0;
}

static void fsr_init_backend(WlFsr23Ctx *ctx, void *ffx_device, void *cb_probe, int is_fsr3) {
    if (!ffx_device) return;
    int is_vk = ptr_belongs_to_vk_backend(cb_probe);
    int is_dx = ptr_belongs_to_dx12_backend(cb_probe);

    if (!is_vk && !is_dx) {
        // Fallback heuristic: if d3d12.dll is loaded, prefer DX12 unless vk backend module is present
        if (GetModuleHandleA("ffx_backend_vk_x64.dll") || GetModuleHandleA("ffx_fsr2_api_vk_x64.dll")) {
            is_vk = 1;
        } else if (GetModuleHandleA("d3d12.dll")) {
            is_dx = 1;
        } else if (GetModuleHandleA("vulkan-1.dll")) {
            is_vk = 1;
        }
    }

    if (is_vk) {
        ctx->is_dx12 = 0;
        if (is_fsr3) {
            // FSR 3 VK passes FfxVkDeviceContext* as FfxDevice
            const WlFfxVkDevCtx3 *vkc = (const WlFfxVkDevCtx3 *)ffx_device;
            if (vkc->vkDevice) {
                wl_seam_init(&ctx->seam, NULL, vkc->vkPhysicalDevice, vkc->vkDevice, vkc->vkDeviceProcAddr);
            }
        } else {
            // FSR 2 VK passes VkDevice directly as FfxDevice
            wl_seam_init(&ctx->seam, NULL, NULL, (VkDevice)ffx_device, NULL);
        }
    } else {
        ctx->is_dx12 = 1;
        ctx->d3d12_dev = ffx_device;
        ctx->dx12_interop = wl_query_vkd3d_interop(ffx_device);
        if (ctx->dx12_interop) {
            void *vk_inst = NULL, *vk_phys = NULL, *vk_dev = NULL;
            if (ctx->dx12_interop->lpVtbl->GetVulkanHandles(ctx->dx12_interop, &vk_inst, &vk_phys, &vk_dev) == S_OK && vk_dev) {
                wl_seam_init(&ctx->seam, vk_inst, vk_phys, vk_dev, NULL);
            }
        }
    }
}

static void fsr_fill_ref(WlFsr23Ctx *ctx, WlFsr4ImageRef *dst, void *res,
                         uint32_t ffx_fmt, uint32_t ffx_state, uint32_t w, uint32_t h, int is_depth) {
    memset(dst, 0, sizeof *dst);
    if (!res) return;
    if (!ctx->is_dx12) {
        dst->vk_image  = (uint64_t)(uintptr_t)res;
        dst->vk_format = fsr_fmt_to_vk(ffx_fmt);
        dst->vk_layout = fsr_state_to_vk_layout(ffx_state, is_depth);
        dst->width     = w;
        dst->height    = h;
        dst->aspect    = is_depth ? 2u : 1u;
    } else if (ctx->dx12_interop) {
        UINT64 vk_img = 0, off = 0;
        UINT32 vk_fmt = 0;
        if (ctx->dx12_interop->lpVtbl->GetVulkanResourceInfo1(ctx->dx12_interop, res, &vk_img, &off, &vk_fmt) == S_OK && vk_img) {
            UINT32 layout = fsr_state_to_vk_layout(ffx_state, is_depth);
            if (ctx->dx12_interop->lpVtbl->GetVulkanImageLayout) {
                UINT32 queried = 0;
                ctx->dx12_interop->lpVtbl->GetVulkanImageLayout(ctx->dx12_interop, res, fsr_state_to_d3d12(ffx_state), &queried);
                if (queried != 0) layout = queried;
            }
            dst->vk_image  = vk_img;
            dst->vk_format = vk_fmt ? vk_fmt : fsr_fmt_to_vk(ffx_fmt);
            dst->vk_layout = layout;
            dst->width     = w;
            dst->height    = h;
            dst->aspect    = is_depth ? 2u : 1u;
        }
    }
}

static int fsr_submit_frame_ex(WlFsr23Ctx *ctx, void *cmd_list, WlFsr4FrameDesc *f,
                               void *res_col, void *res_dep, void *res_mv, void *res_out) {
    if (!ctx || !cmd_list || !ctx->seam.ready) return 0;
    if (!ctx->is_dx12) {
        return wl_seam_dispatch_or_blit(&ctx->seam, (VkCommandBuffer)cmd_list, f);
    } else if (ctx->dx12_interop) {
        int live_en = 1;
        int live_backend = wl_seam_live_backend(&ctx->seam, &live_en);
        if (live_en && live_backend == WL_FSR_BACKEND_XESS3_GPU && ctx->d3d12_dev) {
            if (wl_xess3_eval_d3d12(&ctx->xess3, &ctx->seam, ctx->dx12_interop,
                                    ctx->d3d12_dev, cmd_list, f,
                                    res_col, res_dep, res_mv, res_out)) {
                return 1;
            }
            wl_xess3_tag_fallback(&ctx->xess3, f);
        } else {
            wl_xess3_on_inactive(&ctx->xess3);
        }
        void *vk_cb = NULL;
        int ok = 0;
        if (ctx->dx12_interop->lpVtbl->BeginVkCommandBufferInterop(ctx->dx12_interop, cmd_list, &vk_cb) == S_OK && vk_cb) {
            ok = wl_seam_dispatch_or_blit(&ctx->seam, (VkCommandBuffer)vk_cb, f);
            ctx->dx12_interop->lpVtbl->EndVkCommandBufferInterop(ctx->dx12_interop, cmd_list);
        }
        return ok;
    }
    return 0;
}

static WlFsr23Ctx *unwrap_ctx(void *opaque_ctx) {
    if (!opaque_ctx) return NULL;
    WlFsrContextHeader *hdr = (WlFsrContextHeader *)opaque_ctx;
    if (hdr->magic != WL_FSR23_MAGIC || !hdr->ctx || hdr->ctx->magic != WL_FSR23_MAGIC) return NULL;
    return hdr->ctx;
}

static void destroy_ctx_common(void *opaque_ctx) {
    WlFsr23Ctx *ctx = unwrap_ctx(opaque_ctx);
    if (!ctx) return;
    wl_xess3_destroy(&ctx->xess3);
    wl_seam_destroy(&ctx->seam);
    if (ctx->dx12_interop) {
        ctx->dx12_interop->lpVtbl->Release(ctx->dx12_interop);
        ctx->dx12_interop = NULL;
    }
    ctx->magic = 0;
    free(ctx);
    memset(opaque_ctx, 0, sizeof(WlFsrContextHeader));
}

// ============================================================================
// AMD FSR 3 Upscaler Exports (ffx_fsr3upscaler_x64.dll)
// ============================================================================

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerContextCreate(void *pContext, const void *pContextDescription) {
    if (!pContext || !pContextDescription) return FFX_ERROR_INVALID_POINTER;

    const WlFfxFsr30CtxDesc *d30 = (const WlFfxFsr30CtxDesc *)pContextDescription;
    const WlFfxFsr31CtxDesc *d31 = (const WlFfxFsr31CtxDesc *)pContextDescription;

    // Auto-detect FSR 3.0 vs FSR 3.1 layout:
    // In FSR 3.0, backendInterface.scratchBufferSize is at offset 160 and device is at 168.
    // In FSR 3.1, fpMessage precedes backendInterface so scratchBufferSize is at 168 and device is at 176.
    int is_31 = 0;
    size_t sz30 = d30->backendInterface.scratchBufferSize;
    size_t sz31 = d31->backendInterface.scratchBufferSize;
    int sz30_ok = (sz30 > 0 && sz30 < (64u * 1024u * 1024u) && d30->backendInterface.device != NULL);
    int sz31_ok = (sz31 > 0 && sz31 < (64u * 1024u * 1024u) && d31->backendInterface.device != NULL);
    if (sz31_ok && !sz30_ok) {
        is_31 = 1;
    } else if (!sz30_ok && d31->backendInterface.device != NULL && d30->backendInterface.callbacks[0] == NULL) {
        is_31 = 1;
    }

    WlFsr23Ctx *ctx = (WlFsr23Ctx *)calloc(1, sizeof *ctx);
    if (!ctx) return FFX_ERROR_OUT_OF_MEMORY;

    ctx->magic       = WL_FSR23_MAGIC;
    ctx->is_fsr3     = 1;
    ctx->is_fsr31    = is_31;
    ctx->needs_reset = 1;
    ctx->flags       = d30->flags;
    ctx->max_rw      = d30->maxRenderSize.width;
    ctx->max_rh      = d30->maxRenderSize.height;
    ctx->disp_w      = d30->displaySize.width;
    ctx->disp_h      = d30->displaySize.height;

    void *dev      = is_31 ? d31->backendInterface.device       : d30->backendInterface.device;
    void *cb_probe = is_31 ? d31->backendInterface.callbacks[1] : d30->backendInterface.callbacks[1];
    fsr_init_backend(ctx, dev, cb_probe, 1);

    WlFsrContextHeader *hdr = (WlFsrContextHeader *)pContext;
    hdr->magic = WL_FSR23_MAGIC;
    hdr->pad   = 0;
    hdr->ctx   = ctx;
    return FFX_OK;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerGetSharedResourceDescriptions(void *pContext, void *pSharedResources) {
    WlFsr23Ctx *ctx = unwrap_ctx(pContext);
    if (!ctx || !pSharedResources) return FFX_ERROR_INVALID_POINTER;

    WlFfxFsr3SharedResDescs *sr = (WlFfxFsr3SharedResDescs *)pSharedResources;
    memset(sr, 0, sizeof *sr);
    uint32_t w = ctx->max_rw ? ctx->max_rw : 1280;
    uint32_t h = ctx->max_rh ? ctx->max_rh : 720;

    // reconstructedPrevNearestDepth: R32_UINT, UAV
    sr->reconstructedPrevNearestDepth.resourceDescription.type   = 2; /* TEXTURE2D */
    sr->reconstructedPrevNearestDepth.resourceDescription.format = 7; /* R32_UINT */
    sr->reconstructedPrevNearestDepth.resourceDescription.width  = w;
    sr->reconstructedPrevNearestDepth.resourceDescription.height = h;
    sr->reconstructedPrevNearestDepth.resourceDescription.depth  = 1;
    sr->reconstructedPrevNearestDepth.resourceDescription.mipCount = 1;
    sr->reconstructedPrevNearestDepth.resourceDescription.usage  = 2; /* UAV */
    sr->reconstructedPrevNearestDepth.initialState = 2; /* UNORDERED_ACCESS */

    // dilatedDepth: R32_FLOAT, UAV
    sr->dilatedDepth = sr->reconstructedPrevNearestDepth;
    sr->dilatedDepth.resourceDescription.format = 24; /* R32_FLOAT */

    // dilatedMotionVectors: R16G16_FLOAT, UAV
    sr->dilatedMotionVectors = sr->reconstructedPrevNearestDepth;
    sr->dilatedMotionVectors.resourceDescription.format = 14; /* R16G16_FLOAT */
    return FFX_OK;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerContextDispatch(void *pContext, const void *pDispatchDescription) {
    WlFsr23Ctx *ctx = unwrap_ctx(pContext);
    if (!ctx || !pDispatchDescription) return FFX_ERROR_INVALID_POINTER;

    const WlFfxFsr30DispatchDesc *d30 = (const WlFfxFsr30DispatchDesc *)pDispatchDescription;
    const WlFfxFsr31DispatchDesc *d31 = (const WlFfxFsr31DispatchDesc *)pDispatchDescription;

    WlFsr4FrameDesc f;
    memset(&f, 0, sizeof f);

    uint32_t rw = d30->renderSize.width  ? d30->renderSize.width  : ctx->max_rw;
    uint32_t rh = d30->renderSize.height ? d30->renderSize.height : ctx->max_rh;
    uint32_t ow = ctx->disp_w;
    uint32_t oh = ctx->disp_h;
    if (ctx->is_fsr31 && d31->upscaleSize.width >= 64 && d31->upscaleSize.height >= 64) {
        ow = d31->upscaleSize.width;
        oh = d31->upscaleSize.height;
    }
    if (!ow && d30->output.description.width)  ow = d30->output.description.width;
    if (!oh && d30->output.description.height) oh = d30->output.description.height;

    f.render_w     = rw;
    f.render_h     = rh;
    f.output_w     = ow;
    f.output_h     = oh;
    f.jitter_x     = d30->jitterOffset.x;
    f.jitter_y     = d30->jitterOffset.y;
    f.mv_scale_x   = d30->motionVectorScale.x != 0.0f ? d30->motionVectorScale.x : 1.0f;
    f.mv_scale_y   = d30->motionVectorScale.y != 0.0f ? d30->motionVectorScale.y : 1.0f;

    bool en_sharp   = ctx->is_fsr31 ? d31->enableSharpening : d30->enableSharpening;
    float sharp     = ctx->is_fsr31 ? d31->sharpness        : d30->sharpness;
    float dt        = ctx->is_fsr31 ? d31->frameTimeDelta   : d30->frameTimeDelta;
    float pre_exp   = ctx->is_fsr31 ? d31->preExposure      : d30->preExposure;
    bool reset      = ctx->is_fsr31 ? d31->reset            : d30->reset;
    float c_near    = ctx->is_fsr31 ? d31->cameraNear       : d30->cameraNear;
    float c_far     = ctx->is_fsr31 ? d31->cameraFar        : d30->cameraFar;
    float c_fov     = ctx->is_fsr31 ? d31->cameraFovAngleVertical : d30->cameraFovAngleVertical;

    f.pre_exposure  = pre_exp > 0.0f ? pre_exp : 1.0f;
    f.sharpness     = sharp;
    f.frame_time_ms = dt;
    f.camera_near   = c_near;
    f.camera_far    = c_far;
    f.camera_fov_y  = c_fov;
    f.flags         = fsr_flags_to_wl(ctx->flags);
    if (en_sharp) f.flags |= WLFSR4_FLAG_SHARPEN;
    if (reset || ctx->needs_reset) {
        f.flags |= WLFSR4_FLAG_RESET;
        ctx->needs_reset = 0;
    }

    f.api_source   = ctx->is_dx12 ? WLFSR4_API_FSR3_DX12 : WLFSR4_API_FSR3_VK;
    f.quality_mode = (g_last_quality_mode != WLFSR4_QUALITY_AUTO)
                         ? g_last_quality_mode
                         : fsr_infer_quality(rw, ow);
    if (f.quality_mode == WLFSR4_QUALITY_ULTRA_PERF) f.preset_hint = WLFSR4_PRESET_ULTRAPERF;

    int high_res_mv = (ctx->flags & (1u << 1)) ? 1 : 0;
    fsr_fill_ref(ctx, &f.color,  d30->color.resource,         d30->color.description.format,         d30->color.state,
                 d30->color.description.width  ? d30->color.description.width  : rw,
                 d30->color.description.height ? d30->color.description.height : rh, 0);
    fsr_fill_ref(ctx, &f.depth,  d30->depth.resource,         d30->depth.description.format,         d30->depth.state,
                 d30->depth.description.width  ? d30->depth.description.width  : rw,
                 d30->depth.description.height ? d30->depth.description.height : rh, 1);
    fsr_fill_ref(ctx, &f.motion, d30->motionVectors.resource, d30->motionVectors.description.format, d30->motionVectors.state,
                 d30->motionVectors.description.width  ? d30->motionVectors.description.width  : (high_res_mv ? ow : rw),
                 d30->motionVectors.description.height ? d30->motionVectors.description.height : (high_res_mv ? oh : rh), 0);
    fsr_fill_ref(ctx, &f.output, d30->output.resource,        d30->output.description.format,        d30->output.state,
                 d30->output.description.width  ? d30->output.description.width  : ow,
                 d30->output.description.height ? d30->output.description.height : oh, 0);
    fsr_fill_ref(ctx, &f.reactive, d30->reactive.resource,    d30->reactive.description.format,      d30->reactive.state,
                 d30->reactive.description.width  ? d30->reactive.description.width  : rw,
                 d30->reactive.description.height ? d30->reactive.description.height : rh, 0);
    fsr_fill_ref(ctx, &f.exposure, d30->exposure.resource,    d30->exposure.description.format,      d30->exposure.state, 1u, 1u, 0);

    int ok = fsr_submit_frame_ex(ctx, d30->commandList, &f,
                                 d30->color.resource, d30->depth.resource,
                                 d30->motionVectors.resource, d30->output.resource);
    return ok ? FFX_OK : FFX_ERROR_NULL_DEVICE;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerContextGenerateReactiveMask(void *pContext, const void *pParams) {
    (void)pContext; (void)pParams;
    return FFX_OK;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerContextDestroy(void *pContext) {
    if (!pContext) return FFX_ERROR_INVALID_POINTER;
    destroy_ctx_common(pContext);
    return FFX_OK;
}

__declspec(dllexport) float ffxFsr3UpscalerGetUpscaleRatioFromQualityMode(uint32_t qualityMode) {
    g_last_quality_mode = fsr_mode_to_wl(qualityMode);
    return fsr_quality_ratio(qualityMode);
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerGetRenderResolutionFromQualityMode(
    uint32_t *pRenderWidth, uint32_t *pRenderHeight,
    uint32_t displayWidth, uint32_t displayHeight, uint32_t qualityMode) {
    if (!pRenderWidth || !pRenderHeight) return FFX_ERROR_INVALID_POINTER;
    float r = fsr_quality_ratio(qualityMode);
    if (r <= 0.0f) return FFX_ERROR_INVALID_ENUM;
    g_last_quality_mode = fsr_mode_to_wl(qualityMode);
    *pRenderWidth  = (uint32_t)((float)displayWidth  / r);
    *pRenderHeight = (uint32_t)((float)displayHeight / r);
    return FFX_OK;
}

__declspec(dllexport) int32_t ffxFsr3UpscalerGetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth) {
    if (renderWidth <= 0) return 8;
    float ratio = (float)displayWidth / (float)renderWidth;
    int32_t pc = (int32_t)ceilf(8.0f * ratio * ratio);
    return pc < 8 ? 8 : pc;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerGetJitterOffset(float *pOutX, float *pOutY,
                                                                  int32_t index, int32_t phaseCount) {
    if (!pOutX || !pOutY) return FFX_ERROR_INVALID_POINTER;
    if (phaseCount <= 0)  return FFX_ERROR_INVALID_ARGUMENT;
    int32_t idx = (index % phaseCount) + 1;
    if (idx <= 0) idx += phaseCount;
    *pOutX = fsr_halton(idx, 2) - 0.5f;
    *pOutY = fsr_halton(idx, 3) - 0.5f;
    return FFX_OK;
}

__declspec(dllexport) bool ffxFsr3UpscalerResourceIsNull(WlFfxResource3 resource) {
    return resource.resource == NULL;
}

__declspec(dllexport) FfxErrorCode ffxFsr3UpscalerSetConstant(void *pContext, uint32_t key, void *valuePtr) {
    (void)pContext; (void)key; (void)valuePtr;
    return FFX_OK;
}

__declspec(dllexport) uint32_t ffxFsr3UpscalerGetEffectVersion(void) {
    return (3u << 22) | (1u << 12) | 0u;
}

// ============================================================================
// AMD FSR 2 Core Exports (ffx_fsr2_api_x64.dll)
// ============================================================================

__declspec(dllexport) FfxErrorCode ffxFsr2ContextCreate(void *pContext, const void *pContextDescription) {
    if (!pContext || !pContextDescription) return FFX_ERROR_INVALID_POINTER;

    const WlFfxFsr2CtxDesc *d = (const WlFfxFsr2CtxDesc *)pContextDescription;
    WlFsr23Ctx *ctx = (WlFsr23Ctx *)calloc(1, sizeof *ctx);
    if (!ctx) return FFX_ERROR_OUT_OF_MEMORY;

    ctx->magic       = WL_FSR23_MAGIC;
    ctx->is_fsr3     = 0;
    ctx->is_fsr31    = 0;
    ctx->needs_reset = 1;
    ctx->flags       = d->flags;
    ctx->max_rw      = d->maxRenderSize.width;
    ctx->max_rh      = d->maxRenderSize.height;
    ctx->disp_w      = d->displaySize.width;
    ctx->disp_h      = d->displaySize.height;

    fsr_init_backend(ctx, d->device, d->callbacks.callbacks[0], 0);

    WlFsrContextHeader *hdr = (WlFsrContextHeader *)pContext;
    hdr->magic = WL_FSR23_MAGIC;
    hdr->pad   = 0;
    hdr->ctx   = ctx;
    return FFX_OK;
}

__declspec(dllexport) FfxErrorCode ffxFsr2ContextDispatch(void *pContext, const void *pDispatchDescription) {
    WlFsr23Ctx *ctx = unwrap_ctx(pContext);
    if (!ctx || !pDispatchDescription) return FFX_ERROR_INVALID_POINTER;

    const WlFfxFsr21DispatchDesc *d21 = (const WlFfxFsr21DispatchDesc *)pDispatchDescription;
    const WlFfxFsr20DispatchDesc *d20 = (const WlFfxFsr20DispatchDesc *)pDispatchDescription;

    // Auto-detect FSR 2.1/2.2 (184-byte FfxResource with wchar_t name[64]) vs FSR 2.0 (56-byte FfxResource)
    int use_21 = (d21->renderSize.width >= 64 && d21->renderSize.width <= 16384 &&
                  d21->renderSize.height >= 64 && d21->renderSize.height <= 16384 &&
                  d21->output.resource != NULL);

    WlFsr4FrameDesc f;
    memset(&f, 0, sizeof f);

    uint32_t rw = use_21 ? d21->renderSize.width  : d20->renderSize.width;
    uint32_t rh = use_21 ? d21->renderSize.height : d20->renderSize.height;
    if (!rw) rw = ctx->max_rw;
    if (!rh) rh = ctx->max_rh;
    uint32_t ow = ctx->disp_w;
    uint32_t oh = ctx->disp_h;
    int high_res_mv = (ctx->flags & (1u << 1)) ? 1 : 0;

    f.render_w     = rw;
    f.render_h     = rh;
    f.output_w     = ow;
    f.output_h     = oh;
    f.jitter_x     = use_21 ? d21->jitterOffset.x : d20->jitterOffset.x;
    f.jitter_y     = use_21 ? d21->jitterOffset.y : d20->jitterOffset.y;
    float mvx      = use_21 ? d21->motionVectorScale.x : d20->motionVectorScale.x;
    float mvy      = use_21 ? d21->motionVectorScale.y : d20->motionVectorScale.y;
    f.mv_scale_x   = mvx != 0.0f ? mvx : 1.0f;
    f.mv_scale_y   = mvy != 0.0f ? mvy : 1.0f;
    float pre_exp  = use_21 ? d21->preExposure : d20->preExposure;
    f.pre_exposure = pre_exp > 0.0f ? pre_exp : 1.0f;
    f.sharpness    = use_21 ? d21->sharpness      : d20->sharpness;
    f.frame_time_ms = use_21 ? d21->frameTimeDelta : d20->frameTimeDelta;
    f.camera_near  = use_21 ? d21->cameraNear     : d20->cameraNear;
    f.camera_far   = use_21 ? d21->cameraFar      : d20->cameraFar;
    f.camera_fov_y = use_21 ? d21->cameraFovAngleVertical : d20->cameraFovAngleVertical;
    f.flags        = fsr_flags_to_wl(ctx->flags);
    if (use_21 ? d21->enableSharpening : d20->enableSharpening) f.flags |= WLFSR4_FLAG_SHARPEN;
    if ((use_21 ? d21->reset : d20->reset) || ctx->needs_reset) {
        f.flags |= WLFSR4_FLAG_RESET;
        ctx->needs_reset = 0;
    }

    f.api_source   = ctx->is_dx12 ? WLFSR4_API_FSR2_DX12 : WLFSR4_API_FSR2_VK;
    f.quality_mode = (g_last_quality_mode != WLFSR4_QUALITY_AUTO)
                         ? g_last_quality_mode
                         : fsr_infer_quality(rw, ow);
    if (f.quality_mode == WLFSR4_QUALITY_ULTRA_PERF) f.preset_hint = WLFSR4_PRESET_ULTRAPERF;

    if (use_21) {
        fsr_fill_ref(ctx, &f.color,  d21->color.resource,         d21->color.description.format,         d21->color.state,
                     d21->color.description.width  ? d21->color.description.width  : rw,
                     d21->color.description.height ? d21->color.description.height : rh, 0);
        fsr_fill_ref(ctx, &f.depth,  d21->depth.resource,         d21->depth.description.format,         d21->depth.state,
                     d21->depth.description.width  ? d21->depth.description.width  : rw,
                     d21->depth.description.height ? d21->depth.description.height : rh, 1);
        fsr_fill_ref(ctx, &f.motion, d21->motionVectors.resource, d21->motionVectors.description.format, d21->motionVectors.state,
                     d21->motionVectors.description.width  ? d21->motionVectors.description.width  : (high_res_mv ? ow : rw),
                     d21->motionVectors.description.height ? d21->motionVectors.description.height : (high_res_mv ? oh : rh), 0);
        fsr_fill_ref(ctx, &f.output, d21->output.resource,        d21->output.description.format,        d21->output.state,
                     d21->output.description.width  ? d21->output.description.width  : ow,
                     d21->output.description.height ? d21->output.description.height : oh, 0);
        fsr_fill_ref(ctx, &f.reactive, d21->reactive.resource,    d21->reactive.description.format,      d21->reactive.state, rw, rh, 0);
        fsr_fill_ref(ctx, &f.exposure, d21->exposure.resource,    d21->exposure.description.format,      d21->exposure.state, 1u, 1u, 0);
    } else {
        fsr_fill_ref(ctx, &f.color,  d20->color.resource,         d20->color.description.format,         d20->color.state,
                     d20->color.description.width  ? d20->color.description.width  : rw,
                     d20->color.description.height ? d20->color.description.height : rh, 0);
        fsr_fill_ref(ctx, &f.depth,  d20->depth.resource,         d20->depth.description.format,         d20->depth.state,
                     d20->depth.description.width  ? d20->depth.description.width  : rw,
                     d20->depth.description.height ? d20->depth.description.height : rh, 1);
        fsr_fill_ref(ctx, &f.motion, d20->motionVectors.resource, d20->motionVectors.description.format, d20->motionVectors.state,
                     d20->motionVectors.description.width  ? d20->motionVectors.description.width  : (high_res_mv ? ow : rw),
                     d20->motionVectors.description.height ? d20->motionVectors.description.height : (high_res_mv ? oh : rh), 0);
        fsr_fill_ref(ctx, &f.output, d20->output.resource,        d20->output.description.format,        d20->output.state,
                     d20->output.description.width  ? d20->output.description.width  : ow,
                     d20->output.description.height ? d20->output.description.height : oh, 0);
        fsr_fill_ref(ctx, &f.reactive, d20->reactive.resource,    d20->reactive.description.format,      d20->reactive.state, rw, rh, 0);
        fsr_fill_ref(ctx, &f.exposure, d20->exposure.resource,    d20->exposure.description.format,      d20->exposure.state, 1u, 1u, 0);
    }

    int ok = fsr_submit_frame_ex(ctx, d21->commandList, &f,
                                 use_21 ? d21->color.resource : d20->color.resource,
                                 use_21 ? d21->depth.resource : d20->depth.resource,
                                 use_21 ? d21->motionVectors.resource : d20->motionVectors.resource,
                                 use_21 ? d21->output.resource : d20->output.resource);
    return ok ? FFX_OK : FFX_ERROR_NULL_DEVICE;
}

__declspec(dllexport) FfxErrorCode ffxFsr2ContextGenerateReactiveMask(void *pContext, const void *pParams) {
    (void)pContext; (void)pParams;
    return FFX_OK;
}

__declspec(dllexport) FfxErrorCode ffxFsr2ContextDestroy(void *pContext) {
    if (!pContext) return FFX_ERROR_INVALID_POINTER;
    destroy_ctx_common(pContext);
    return FFX_OK;
}

__declspec(dllexport) float ffxFsr2GetUpscaleRatioFromQualityMode(uint32_t qualityMode) {
    g_last_quality_mode = fsr_mode_to_wl(qualityMode);
    return fsr_quality_ratio(qualityMode);
}

__declspec(dllexport) FfxErrorCode ffxFsr2GetRenderResolutionFromQualityMode(
    uint32_t *renderWidth, uint32_t *renderHeight,
    uint32_t displayWidth, uint32_t displayHeight, uint32_t qualityMode) {
    return ffxFsr3UpscalerGetRenderResolutionFromQualityMode(
        renderWidth, renderHeight, displayWidth, displayHeight, qualityMode);
}

__declspec(dllexport) int32_t ffxFsr2GetJitterPhaseCount(int32_t renderWidth, int32_t displayWidth) {
    return ffxFsr3UpscalerGetJitterPhaseCount(renderWidth, displayWidth);
}

__declspec(dllexport) FfxErrorCode ffxFsr2GetJitterOffset(float *outX, float *outY,
                                                          int32_t index, int32_t phaseCount) {
    return ffxFsr3UpscalerGetJitterOffset(outX, outY, index, phaseCount);
}

__declspec(dllexport) bool ffxFsr2ResourceIsNull(WlFfxResource21 resource) {
    return resource.resource == NULL;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)hinst; (void)reason; (void)reserved;
    return TRUE;
}
