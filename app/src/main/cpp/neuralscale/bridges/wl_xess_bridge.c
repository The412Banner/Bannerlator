// Winlator Ludashi Intel XeSS (libxess.dll) -> AMD FSR 4 INT8 Hexagon HTP NPU Bridge
//
// Implements the full Intel XeSS 1.3 / 2.0 C ABI for BOTH:
//   - DirectX 12 (via vkd3d-proton ID3D12DXVKInteropDevice1 zero-copy interop)
//   - Vulkan (direct VkImage / VkCommandBuffer)
//
// Requires ZERO GPU spoofing and ZERO driver signature checks — works cleanly on
// Adreno / Turnip in No-GPU-Spoof mode as well as RTX/RDNA4 spoof modes.
#include <windows.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "wl_seam_client.h"
#include "wl_vkd3d_interop.h"
#include "wl_xess3_direct.h"

// ---- Official Intel XeSS C ABI (verified from intel/xess xess.h, xess_d3d12.h, xess_vk.h) ----
#pragma pack(push, 8)

typedef struct _xess_context_handle_t *xess_context_handle_t;

typedef struct _xess_version_t {
    uint16_t major;
    uint16_t minor;
    uint16_t patch;
    uint16_t reserved;
} xess_version_t;

typedef struct _xess_2d_t {
    uint32_t x;
    uint32_t y;
} xess_2d_t;

typedef xess_2d_t xess_coord_t;

typedef enum _xess_quality_settings_t {
    XESS_QUALITY_SETTING_ULTRA_PERFORMANCE  = 100,
    XESS_QUALITY_SETTING_PERFORMANCE        = 101,
    XESS_QUALITY_SETTING_BALANCED           = 102,
    XESS_QUALITY_SETTING_QUALITY            = 103,
    XESS_QUALITY_SETTING_ULTRA_QUALITY      = 104,
    XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS = 105,
    XESS_QUALITY_SETTING_AA                 = 106,
} xess_quality_settings_t;

typedef enum _xess_init_flags_t {
    XESS_INIT_FLAG_NONE                     = 0,
    XESS_INIT_FLAG_HIGH_RES_MV              = 1 << 0,
    XESS_INIT_FLAG_INVERTED_DEPTH           = 1 << 1,
    XESS_INIT_FLAG_EXPOSURE_SCALE_TEXTURE   = 1 << 2,
    XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK    = 1 << 3,
    XESS_INIT_FLAG_USE_NDC_VELOCITY         = 1 << 4,
    XESS_INIT_FLAG_EXTERNAL_DESCRIPTOR_HEAP = 1 << 5,
    XESS_INIT_FLAG_LDR_INPUT_COLOR          = 1 << 6,
    XESS_INIT_FLAG_JITTERED_MV              = 1 << 7,
    XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE      = 1 << 8,
} xess_init_flags_t;

typedef struct _xess_properties_t {
    uint32_t requiredDescriptorCount;
    uint64_t tempBufferHeapSize;
    uint64_t tempTextureHeapSize;
} xess_properties_t;

typedef enum _xess_result_t {
    XESS_RESULT_WARNING_NONEXISTING_FOLDER    = 1,
    XESS_RESULT_WARNING_OLD_DRIVER            = 2,
    XESS_RESULT_SUCCESS                       = 0,
    XESS_RESULT_ERROR_UNSUPPORTED_DEVICE      = -1,
    XESS_RESULT_ERROR_UNSUPPORTED_DRIVER      = -2,
    XESS_RESULT_ERROR_UNINITIALIZED           = -3,
    XESS_RESULT_ERROR_INVALID_ARGUMENT        = -4,
    XESS_RESULT_ERROR_DEVICE_OUT_OF_MEMORY    = -5,
    XESS_RESULT_ERROR_DEVICE                  = -6,
    XESS_RESULT_ERROR_NOT_IMPLEMENTED         = -7,
    XESS_RESULT_ERROR_INVALID_CONTEXT         = -8,
    XESS_RESULT_ERROR_OPERATION_IN_PROGRESS   = -9,
    XESS_RESULT_ERROR_UNSUPPORTED             = -10,
    XESS_RESULT_ERROR_CANT_LOAD_LIBRARY       = -11,
    XESS_RESULT_ERROR_WRONG_CALL_ORDER        = -12,
    XESS_RESULT_ERROR_UNKNOWN                 = -1000,
} xess_result_t;

typedef enum _xess_logging_level_t {
    XESS_LOGGING_LEVEL_DEBUG   = 0,
    XESS_LOGGING_LEVEL_INFO    = 1,
    XESS_LOGGING_LEVEL_WARNING = 2,
    XESS_LOGGING_LEVEL_ERROR   = 3,
} xess_logging_level_t;

typedef void (*xess_app_log_callback_t)(const char *message, xess_logging_level_t loggingLevel);

typedef struct _xess_d3d12_execute_params_t {
    void        *pColorTexture;
    void        *pVelocityTexture;
    void        *pDepthTexture;
    void        *pExposureScaleTexture;
    void        *pResponsivePixelMaskTexture;
    void        *pOutputTexture;
    float        jitterOffsetX;
    float        jitterOffsetY;
    float        exposureScale;
    uint32_t     resetHistory;
    uint32_t     inputWidth;
    uint32_t     inputHeight;
    xess_coord_t inputColorBase;
    xess_coord_t inputMotionVectorBase;
    xess_coord_t inputDepthBase;
    xess_coord_t inputResponsiveMaskBase;
    xess_coord_t reserved0;
    xess_coord_t outputColorBase;
    void        *pDescriptorHeap;
    uint32_t     descriptorHeapOffset;
} xess_d3d12_execute_params_t;

typedef struct _xess_d3d12_init_params_t {
    xess_2d_t               outputResolution;
    xess_quality_settings_t qualitySetting;
    uint32_t                initFlags;
    uint32_t                creationNodeMask;
    uint32_t                visibleNodeMask;
    void                   *pTempBufferHeap;
    uint64_t                bufferHeapOffset;
    void                   *pTempTextureHeap;
    uint64_t                textureHeapOffset;
    void                   *pPipelineLibrary;
} xess_d3d12_init_params_t;

typedef struct _wl_vk_subresource_range {
    uint32_t aspectMask;
    uint32_t baseMipLevel;
    uint32_t levelCount;
    uint32_t baseArrayLayer;
    uint32_t layerCount;
} WlVkSubresourceRange;

typedef struct _xess_vk_image_view_info {
    VkImageView          imageView;
    VkImage              image;
    WlVkSubresourceRange subresourceRange;
    uint32_t             format;
    unsigned int         width;
    unsigned int         height;
} xess_vk_image_view_info;

typedef struct _xess_vk_execute_params_t {
    xess_vk_image_view_info colorTexture;
    xess_vk_image_view_info velocityTexture;
    xess_vk_image_view_info depthTexture;
    xess_vk_image_view_info exposureScaleTexture;
    xess_vk_image_view_info responsivePixelMaskTexture;
    xess_vk_image_view_info outputTexture;
    float                   jitterOffsetX;
    float                   jitterOffsetY;
    float                   exposureScale;
    uint32_t                resetHistory;
    uint32_t                inputWidth;
    uint32_t                inputHeight;
    xess_coord_t            inputColorBase;
    xess_coord_t            inputMotionVectorBase;
    xess_coord_t            inputDepthBase;
    xess_coord_t            inputResponsiveMaskBase;
    xess_coord_t            reserved0;
    xess_coord_t            outputColorBase;
} xess_vk_execute_params_t;

typedef struct _xess_vk_init_params_t {
    xess_2d_t               outputResolution;
    xess_quality_settings_t qualitySetting;
    uint32_t                initFlags;
    uint32_t                creationNodeMask;
    uint32_t                visibleNodeMask;
    VkDeviceMemory          tempBufferHeap;
    uint64_t                bufferHeapOffset;
    VkDeviceMemory          tempTextureHeap;
    uint64_t                textureHeapOffset;
    uint64_t                pipelineCache;
} xess_vk_init_params_t;

#pragma pack(pop)

// Compile-time ABI sanity checks
_Static_assert(sizeof(xess_quality_settings_t) == 4, "xess_quality_settings_t size");
_Static_assert(sizeof(xess_init_flags_t) == 4, "xess_init_flags_t size");
_Static_assert(sizeof(xess_result_t) == 4, "xess_result_t size");
_Static_assert(sizeof(xess_properties_t) == 24, "xess_properties_t size");
_Static_assert(sizeof(xess_vk_image_view_info) == 48, "xess_vk_image_view_info size");

// ---- Internal context ----
#define WL_XESS_MAGIC 0x58455353u /* "XESS" */

typedef struct WlXessCtx {
    uint32_t magic;
    int      is_vk;
    int      initialized;
    int      pipelines_built;
    int      needs_reset;
    int      force_legacy_scales;

    xess_2d_t               out_res;
    xess_quality_settings_t quality;
    uint32_t                init_flags;
    xess_d3d12_init_params_t d3d12_init;
    xess_vk_init_params_t    vk_init;

    float jitter_scale_x;
    float jitter_scale_y;
    float vel_scale_x;
    float vel_scale_y;
    float exposure_mult;
    float max_responsive_mask;

    WlSeamClient seam;
    WlID3D12DXVKInteropDevice1 *dx12_interop;
    void *d3d12_dev;
    WlXess3State xess3;
} WlXessCtx;

static WlXessCtx *xess_unwrap(xess_context_handle_t h) {
    if (!h) return NULL;
    WlXessCtx *c = (WlXessCtx *)h;
    return (c->magic == WL_XESS_MAGIC) ? c : NULL;
}

static float xess_quality_ratio(xess_quality_settings_t q, int legacy) {
    (void)legacy;
    switch (q) {
        case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE:  return 3.0f;
        case XESS_QUALITY_SETTING_PERFORMANCE:        return 2.0f;
        case XESS_QUALITY_SETTING_BALANCED:           return 1.7f;
        case XESS_QUALITY_SETTING_QUALITY:            return 1.5f;
        case XESS_QUALITY_SETTING_ULTRA_QUALITY:      return 1.3f;
        case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return 1.3f;
        case XESS_QUALITY_SETTING_AA:                 return 1.0f;
        default:                                      return 1.7f;
    }
}

static uint32_t xess_quality_to_wl(xess_quality_settings_t q) {
    switch (q) {
        case XESS_QUALITY_SETTING_ULTRA_PERFORMANCE:  return WLFSR4_QUALITY_ULTRA_PERF;
        case XESS_QUALITY_SETTING_PERFORMANCE:        return WLFSR4_QUALITY_PERF;
        case XESS_QUALITY_SETTING_BALANCED:           return WLFSR4_QUALITY_BALANCED;
        case XESS_QUALITY_SETTING_QUALITY:            return WLFSR4_QUALITY_QUALITY;
        case XESS_QUALITY_SETTING_ULTRA_QUALITY:
        case XESS_QUALITY_SETTING_ULTRA_QUALITY_PLUS: return WLFSR4_QUALITY_ULTRA_QUAL;
        case XESS_QUALITY_SETTING_AA:                 return WLFSR4_QUALITY_NATIVE_AA;
        default:                                      return WLFSR4_QUALITY_AUTO;
    }
}

static uint32_t xess_flags_to_wl(uint32_t xflags) {
    uint32_t f = 0;
    if (!(xflags & XESS_INIT_FLAG_LDR_INPUT_COLOR))  f |= WLFSR4_FLAG_HDR;
    if (xflags & XESS_INIT_FLAG_INVERTED_DEPTH)      f |= WLFSR4_FLAG_DEPTH_INVERTED;
    if (xflags & XESS_INIT_FLAG_HIGH_RES_MV)         f |= WLFSR4_FLAG_DISPLAY_RES_MV;
    if (xflags & XESS_INIT_FLAG_JITTERED_MV)         f |= WLFSR4_FLAG_MV_JITTERED;
    if (xflags & XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) f |= WLFSR4_FLAG_AUTO_EXPOSURE;
    return f;
}

static void xess_fill_dx12_ref(WlID3D12DXVKInteropDevice1 *interop, WlFsr4ImageRef *dst,
                               void *d3d12_res, uint32_t d3d12_state, uint32_t w, uint32_t h, int is_depth) {
    memset(dst, 0, sizeof *dst);
    if (!interop || !d3d12_res) return;
    UINT64 vk_img = 0, off = 0;
    UINT32 vk_fmt = 0;
    if (interop->lpVtbl->GetVulkanResourceInfo1(interop, d3d12_res, &vk_img, &off, &vk_fmt) == S_OK && vk_img) {
        UINT32 layout = (d3d12_state == 0x8u) ? 1u : (is_depth ? 4u : 5u);
        if (interop->lpVtbl->GetVulkanImageLayout) {
            UINT32 queried = 0;
            interop->lpVtbl->GetVulkanImageLayout(interop, d3d12_res, d3d12_state, &queried);
            if (queried != 0) layout = queried;
        }
        dst->vk_image  = vk_img;
        dst->vk_format = vk_fmt;
        dst->vk_layout = layout;
        dst->width     = w;
        dst->height    = h;
        dst->aspect    = is_depth ? 2u : 1u;
    }
}

static void xess_fill_vk_ref(WlFsr4ImageRef *dst, const xess_vk_image_view_info *src,
                             uint32_t layout, uint32_t fallback_w, uint32_t fallback_h, int is_depth) {
    memset(dst, 0, sizeof *dst);
    if (!src || !src->image) return;
    dst->vk_image  = src->image;
    dst->vk_view   = src->imageView;
    dst->vk_format = src->format;
    dst->vk_layout = layout;
    dst->width     = src->width  ? src->width  : fallback_w;
    dst->height    = src->height ? src->height : fallback_h;
    dst->aspect    = src->subresourceRange.aspectMask ? src->subresourceRange.aspectMask : (is_depth ? 2u : 1u);
}

// ---- Core XeSS Exports ----

__declspec(dllexport) xess_result_t xessGetVersion(xess_version_t *pVersion) {
    if (!pVersion) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    pVersion->major = 1;
    pVersion->minor = 3;
    pVersion->patch = 1;
    pVersion->reserved = 0;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetIntelXeFXVersion(xess_context_handle_t hContext, xess_version_t *pVersion) {
    (void)hContext;
    if (!pVersion) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    pVersion->major = 0;
    pVersion->minor = 0;
    pVersion->patch = 0;
    pVersion->reserved = 0;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessIsOptimalDriver(xess_context_handle_t hContext) {
    (void)hContext;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessSetLoggingCallback(xess_context_handle_t hContext,
                                                           xess_logging_level_t loggingLevel,
                                                           xess_app_log_callback_t loggingCallback) {
    (void)hContext; (void)loggingLevel; (void)loggingCallback;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetProperties(xess_context_handle_t hContext,
                                                      const xess_2d_t *pOutputResolution,
                                                      xess_properties_t *pBindingProperties) {
    (void)hContext; (void)pOutputResolution;
    if (!pBindingProperties) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    pBindingProperties->requiredDescriptorCount = 1;
    pBindingProperties->tempBufferHeapSize      = 65536;
    pBindingProperties->tempTextureHeapSize     = 65536;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetInputResolution(xess_context_handle_t hContext,
                                                           const xess_2d_t *pOutputResolution,
                                                           xess_quality_settings_t qualitySettings,
                                                           xess_2d_t *pInputResolution) {
    if (!pOutputResolution || !pInputResolution) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    WlXessCtx *c = xess_unwrap(hContext);
    float r = xess_quality_ratio(qualitySettings, c ? c->force_legacy_scales : 0);
    uint32_t w = (uint32_t)((float)pOutputResolution->x / r);
    uint32_t h = (uint32_t)((float)pOutputResolution->y / r);
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    pInputResolution->x = w;
    pInputResolution->y = h;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetOptimalInputResolution(xess_context_handle_t hContext,
                                                                  const xess_2d_t *pOutputResolution,
                                                                  xess_quality_settings_t qualitySettings,
                                                                  xess_2d_t *pInputResolutionOptimal,
                                                                  xess_2d_t *pInputResolutionMin,
                                                                  xess_2d_t *pInputResolutionMax) {
    if (!pOutputResolution || !pInputResolutionOptimal) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    WlXessCtx *c = xess_unwrap(hContext);
    float r = xess_quality_ratio(qualitySettings, c ? c->force_legacy_scales : 0);
    uint32_t w = (uint32_t)((float)pOutputResolution->x / r);
    uint32_t h = (uint32_t)((float)pOutputResolution->y / r);
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    pInputResolutionOptimal->x = w;
    pInputResolutionOptimal->y = h;
    if (pInputResolutionMin) {
        pInputResolutionMin->x = (uint32_t)((float)pOutputResolution->x / 3.0f);
        pInputResolutionMin->y = (uint32_t)((float)pOutputResolution->y / 3.0f);
    }
    if (pInputResolutionMax) {
        pInputResolutionMax->x = pOutputResolution->x;
        pInputResolutionMax->y = pOutputResolution->y;
    }
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetJitterScale(xess_context_handle_t hContext, float *pX, float *pY) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pX || !pY) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pX = c->jitter_scale_x;
    *pY = c->jitter_scale_y;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessSetJitterScale(xess_context_handle_t hContext, float x, float y) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->jitter_scale_x = x;
    c->jitter_scale_y = y;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetVelocityScale(xess_context_handle_t hContext, float *pX, float *pY) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pX || !pY) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pX = c->vel_scale_x;
    *pY = c->vel_scale_y;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessSetVelocityScale(xess_context_handle_t hContext, float x, float y) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->vel_scale_x = x;
    c->vel_scale_y = y;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessSetExposureMultiplier(xess_context_handle_t hContext, float scale) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->exposure_mult = scale > 0.0f ? scale : 1.0f;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetExposureMultiplier(xess_context_handle_t hContext, float *pScale) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pScale) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pScale = c->exposure_mult;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessSetMaxResponsiveMaskValue(xess_context_handle_t hContext, float value) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (value < 0.0f || value > 1.0f) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    c->max_responsive_mask = value;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetMaxResponsiveMaskValue(xess_context_handle_t hContext, float *pValue) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pValue) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pValue = c->max_responsive_mask;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessForceLegacyScaleFactors(xess_context_handle_t hContext, bool force) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->force_legacy_scales = force ? 1 : 0;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetPipelineBuildStatus(xess_context_handle_t hContext) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessDestroyContext(xess_context_handle_t hContext) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    wl_xess3_destroy(&c->xess3);
    wl_seam_destroy(&c->seam);
    if (c->dx12_interop) {
        c->dx12_interop->lpVtbl->Release(c->dx12_interop);
        c->dx12_interop = NULL;
    }
    c->magic = 0;
    free(c);
    return XESS_RESULT_SUCCESS;
}

// Debug / optional exports
__declspec(dllexport) xess_result_t xessSelectNetworkModel(xess_context_handle_t hContext, uint32_t network) {
    (void)hContext; (void)network;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessStartDump(xess_context_handle_t hContext, const void *dumpParams) {
    (void)hContext; (void)dumpParams;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessGetProfilingData(xess_context_handle_t hContext, void **pProfilingData) {
    (void)hContext;
    if (pProfilingData) *pProfilingData = NULL;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12GetProfilingData(xess_context_handle_t hContext, void **pProfilingData) {
    (void)hContext;
    if (pProfilingData) *pProfilingData = NULL;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12GetResourcesToDump(xess_context_handle_t hContext, void **pResourcesToDump) {
    (void)hContext;
    if (pResourcesToDump) *pResourcesToDump = NULL;
    return XESS_RESULT_ERROR_NOT_IMPLEMENTED;
}

__declspec(dllexport) xess_result_t xessVKGetResourcesToDump(xess_context_handle_t hContext, void **pResourcesToDump) {
    (void)hContext;
    if (pResourcesToDump) *pResourcesToDump = NULL;
    return XESS_RESULT_ERROR_NOT_IMPLEMENTED;
}

__declspec(dllexport) xess_result_t xessSetContextParameterF(xess_context_handle_t hContext, const char *name, float val) {
    (void)hContext; (void)name; (void)val;
    return XESS_RESULT_SUCCESS;
}

// ---- DirectX 12 XeSS Exports ----

__declspec(dllexport) xess_result_t xessD3D12CreateContext(void *pDevice, xess_context_handle_t *phContext) {
    if (!pDevice || !phContext) return XESS_RESULT_ERROR_INVALID_ARGUMENT;

    WlXessCtx *c = (WlXessCtx *)calloc(1, sizeof *c);
    if (!c) return XESS_RESULT_ERROR_UNKNOWN;

    c->magic               = WL_XESS_MAGIC;
    c->is_vk               = 0;
    c->needs_reset         = 1;
    c->jitter_scale_x      = 1.0f;
    c->jitter_scale_y      = 1.0f;
    c->vel_scale_x         = 1.0f;
    c->vel_scale_y         = 1.0f;
    c->exposure_mult       = 1.0f;
    c->max_responsive_mask = 1.0f;

    c->d3d12_dev = pDevice;
    c->dx12_interop = wl_query_vkd3d_interop(pDevice);
    if (c->dx12_interop) {
        void *vk_inst = NULL, *vk_phys = NULL, *vk_dev = NULL;
        if (c->dx12_interop->lpVtbl->GetVulkanHandles(c->dx12_interop, &vk_inst, &vk_phys, &vk_dev) == S_OK && vk_dev) {
            wl_seam_init(&c->seam, vk_inst, vk_phys, vk_dev, NULL);
        }
    }

    *phContext = (xess_context_handle_t)c;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12BuildPipelines(xess_context_handle_t hContext,
                                                            void *pPipelineLibrary,
                                                            bool blocking,
                                                            uint32_t initFlags) {
    (void)pPipelineLibrary; (void)blocking;
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->init_flags = initFlags;
    c->pipelines_built = 1;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12Init(xess_context_handle_t hContext,
                                                  const xess_d3d12_init_params_t *pInitParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pInitParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    c->d3d12_init  = *pInitParams;
    c->out_res     = pInitParams->outputResolution;
    c->quality     = pInitParams->qualitySetting;
    c->init_flags  = pInitParams->initFlags;
    c->initialized = 1;
    c->needs_reset = 1;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12GetInitParams(xess_context_handle_t hContext,
                                                           xess_d3d12_init_params_t *pInitParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!c->initialized) return XESS_RESULT_ERROR_UNINITIALIZED;
    if (!pInitParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pInitParams = c->d3d12_init;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessD3D12Execute(xess_context_handle_t hContext,
                                                     void *pCommandList,
                                                     const xess_d3d12_execute_params_t *pExecParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!c->initialized) return XESS_RESULT_ERROR_UNINITIALIZED;
    if (!pCommandList || !pExecParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    if (!c->seam.ready || !c->dx12_interop) return XESS_RESULT_ERROR_UNINITIALIZED;

    uint32_t out_w = c->out_res.x;
    uint32_t out_h = c->out_res.y;
    uint32_t in_w  = pExecParams->inputWidth  ? pExecParams->inputWidth  : out_w;
    uint32_t in_h  = pExecParams->inputHeight ? pExecParams->inputHeight : out_h;
    int high_res_mv = (c->init_flags & XESS_INIT_FLAG_HIGH_RES_MV) ? 1 : 0;

    WlFsr4FrameDesc f;
    memset(&f, 0, sizeof f);
    f.render_w = in_w;
    f.render_h = in_h;
    f.output_w = out_w;
    f.output_h = out_h;
    f.jitter_x = pExecParams->jitterOffsetX * c->jitter_scale_x;
    f.jitter_y = pExecParams->jitterOffsetY * c->jitter_scale_y;

    if (c->init_flags & XESS_INIT_FLAG_USE_NDC_VELOCITY) {
        float mv_w = high_res_mv ? (float)out_w : (float)in_w;
        float mv_h = high_res_mv ? (float)out_h : (float)in_h;
        f.mv_scale_x = mv_w * 0.5f * c->vel_scale_x;
        f.mv_scale_y = mv_h * -0.5f * c->vel_scale_y;
    } else {
        f.mv_scale_x = c->vel_scale_x;
        f.mv_scale_y = c->vel_scale_y;
    }

    float exp_s = pExecParams->exposureScale > 0.0f ? pExecParams->exposureScale : 1.0f;
    f.pre_exposure = exp_s * c->exposure_mult;
    f.flags = xess_flags_to_wl(c->init_flags);
    if (pExecParams->resetHistory || c->needs_reset) {
        f.flags |= WLFSR4_FLAG_RESET;
        c->needs_reset = 0;
    }
    f.api_source   = WLFSR4_API_XESS_DX12;
    f.quality_mode = xess_quality_to_wl(c->quality);
    if (f.quality_mode == WLFSR4_QUALITY_ULTRA_PERF) f.preset_hint = WLFSR4_PRESET_ULTRAPERF;

    // XeSS DX12 contract: inputs are NON_PIXEL_SHADER_RESOURCE (0x40), output is UNORDERED_ACCESS (0x8)
    xess_fill_dx12_ref(c->dx12_interop, &f.color,  pExecParams->pColorTexture,    0x40u, in_w,  in_h,  0);
    xess_fill_dx12_ref(c->dx12_interop, &f.depth,  pExecParams->pDepthTexture,    0x40u, in_w,  in_h,  1);
    xess_fill_dx12_ref(c->dx12_interop, &f.motion, pExecParams->pVelocityTexture, 0x40u,
                       high_res_mv ? out_w : in_w, high_res_mv ? out_h : in_h, 0);
    xess_fill_dx12_ref(c->dx12_interop, &f.output, pExecParams->pOutputTexture,   0x8u,  out_w, out_h, 0);

    int live_en = 1;
    int live_backend = wl_seam_live_backend(&c->seam, &live_en);
    if (live_en && live_backend == WL_FSR_BACKEND_XESS3_GPU && c->d3d12_dev) {
        if (wl_xess3_eval_d3d12(&c->xess3, &c->seam, c->dx12_interop, c->d3d12_dev, pCommandList,
                                &f, pExecParams->pColorTexture, pExecParams->pDepthTexture,
                                pExecParams->pVelocityTexture, pExecParams->pOutputTexture)) {
            return XESS_RESULT_SUCCESS;
        }
        wl_xess3_tag_fallback(&c->xess3, &f);
    } else {
        wl_xess3_on_inactive(&c->xess3);
    }

    void *vk_cb = NULL;
    int ok = 0;
    if (c->dx12_interop->lpVtbl->BeginVkCommandBufferInterop(c->dx12_interop, pCommandList, &vk_cb) == S_OK && vk_cb) {
        ok = wl_seam_dispatch_or_blit(&c->seam, (VkCommandBuffer)vk_cb, &f);
        c->dx12_interop->lpVtbl->EndVkCommandBufferInterop(c->dx12_interop, pCommandList);
    }

    return ok ? XESS_RESULT_SUCCESS : XESS_RESULT_ERROR_DEVICE;
}

// ---- Vulkan XeSS Exports ----

__declspec(dllexport) xess_result_t xessVKGetRequiredInstanceExtensions(uint32_t *instanceExtensionsCount,
                                                                        const char *const **instanceExtensions,
                                                                        uint32_t *minVkApiVersion) {
    if (instanceExtensionsCount) *instanceExtensionsCount = 0;
    if (instanceExtensions)      *instanceExtensions = NULL;
    if (minVkApiVersion)         *minVkApiVersion = (1u << 22) | (1u << 12); /* VK_API_VERSION_1_1 */
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKGetRequiredDeviceExtensions(VkInstance instance,
                                                                      VkPhysicalDevice physicalDevice,
                                                                      uint32_t *deviceExtensionsCount,
                                                                      const char *const **deviceExtensions) {
    (void)instance; (void)physicalDevice;
    if (deviceExtensionsCount) *deviceExtensionsCount = 0;
    if (deviceExtensions)      *deviceExtensions = NULL;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKGetRequiredDeviceFeatures(VkInstance instance,
                                                                    VkPhysicalDevice physicalDevice,
                                                                    void **features) {
    (void)instance; (void)physicalDevice; (void)features;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKCreateContext(VkInstance instance,
                                                        VkPhysicalDevice physicalDevice,
                                                        VkDevice device,
                                                        xess_context_handle_t *phContext) {
    if (!device || !phContext) return XESS_RESULT_ERROR_INVALID_ARGUMENT;

    WlXessCtx *c = (WlXessCtx *)calloc(1, sizeof *c);
    if (!c) return XESS_RESULT_ERROR_UNKNOWN;

    c->magic               = WL_XESS_MAGIC;
    c->is_vk               = 1;
    c->needs_reset         = 1;
    c->jitter_scale_x      = 1.0f;
    c->jitter_scale_y      = 1.0f;
    c->vel_scale_x         = 1.0f;
    c->vel_scale_y         = 1.0f;
    c->exposure_mult       = 1.0f;
    c->max_responsive_mask = 1.0f;

    wl_seam_init(&c->seam, instance, physicalDevice, device, NULL);

    *phContext = (xess_context_handle_t)c;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKBuildPipelines(xess_context_handle_t hContext,
                                                         uint64_t pipelineCache,
                                                         bool blocking,
                                                         uint32_t initFlags) {
    (void)pipelineCache; (void)blocking;
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    c->init_flags = initFlags;
    c->pipelines_built = 1;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKInit(xess_context_handle_t hContext,
                                               const xess_vk_init_params_t *pInitParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!pInitParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    c->vk_init     = *pInitParams;
    c->out_res     = pInitParams->outputResolution;
    c->quality     = pInitParams->qualitySetting;
    c->init_flags  = pInitParams->initFlags;
    c->initialized = 1;
    c->needs_reset = 1;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKGetInitParams(xess_context_handle_t hContext,
                                                        xess_vk_init_params_t *pInitParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!c->initialized) return XESS_RESULT_ERROR_UNINITIALIZED;
    if (!pInitParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    *pInitParams = c->vk_init;
    return XESS_RESULT_SUCCESS;
}

__declspec(dllexport) xess_result_t xessVKExecute(xess_context_handle_t hContext,
                                                  VkCommandBuffer commandBuffer,
                                                  const xess_vk_execute_params_t *pExecParams) {
    WlXessCtx *c = xess_unwrap(hContext);
    if (!c) return XESS_RESULT_ERROR_INVALID_CONTEXT;
    if (!c->initialized) return XESS_RESULT_ERROR_UNINITIALIZED;
    if (!commandBuffer || !pExecParams) return XESS_RESULT_ERROR_INVALID_ARGUMENT;
    if (!c->seam.ready) return XESS_RESULT_ERROR_UNINITIALIZED;

    uint32_t out_w = c->out_res.x;
    uint32_t out_h = c->out_res.y;
    uint32_t in_w  = pExecParams->inputWidth  ? pExecParams->inputWidth  : out_w;
    uint32_t in_h  = pExecParams->inputHeight ? pExecParams->inputHeight : out_h;
    int high_res_mv = (c->init_flags & XESS_INIT_FLAG_HIGH_RES_MV) ? 1 : 0;

    WlFsr4FrameDesc f;
    memset(&f, 0, sizeof f);
    f.render_w = in_w;
    f.render_h = in_h;
    f.output_w = out_w;
    f.output_h = out_h;
    f.jitter_x = pExecParams->jitterOffsetX * c->jitter_scale_x;
    f.jitter_y = pExecParams->jitterOffsetY * c->jitter_scale_y;

    if (c->init_flags & XESS_INIT_FLAG_USE_NDC_VELOCITY) {
        float mv_w = high_res_mv ? (float)out_w : (float)in_w;
        float mv_h = high_res_mv ? (float)out_h : (float)in_h;
        f.mv_scale_x = mv_w * 0.5f * c->vel_scale_x;
        f.mv_scale_y = mv_h * -0.5f * c->vel_scale_y;
    } else {
        f.mv_scale_x = c->vel_scale_x;
        f.mv_scale_y = c->vel_scale_y;
    }

    float exp_s = pExecParams->exposureScale > 0.0f ? pExecParams->exposureScale : 1.0f;
    f.pre_exposure = exp_s * c->exposure_mult;
    f.flags = xess_flags_to_wl(c->init_flags);
    if (pExecParams->resetHistory || c->needs_reset) {
        f.flags |= WLFSR4_FLAG_RESET;
        c->needs_reset = 0;
    }
    f.api_source   = WLFSR4_API_XESS_VK;
    f.quality_mode = xess_quality_to_wl(c->quality);
    if (f.quality_mode == WLFSR4_QUALITY_ULTRA_PERF) f.preset_hint = WLFSR4_PRESET_ULTRAPERF;

    // XeSS VK contract: inputs in SHADER_READ_ONLY_OPTIMAL (5), output in GENERAL (1)
    xess_fill_vk_ref(&f.color,  &pExecParams->colorTexture,    5u, in_w,  in_h,  0);
    xess_fill_vk_ref(&f.depth,  &pExecParams->depthTexture,    5u, in_w,  in_h,  1);
    xess_fill_vk_ref(&f.motion, &pExecParams->velocityTexture, 5u,
                     high_res_mv ? out_w : in_w, high_res_mv ? out_h : in_h, 0);
    xess_fill_vk_ref(&f.output, &pExecParams->outputTexture,   1u, out_w, out_h, 0);

    int live_en = 1;
    int live_backend = wl_seam_live_backend(&c->seam, &live_en);
    if (live_en && live_backend == WL_FSR_BACKEND_XESS3_GPU) {
        wl_xess_vk_img_t x_col, x_dep, x_mv, x_out;
        memcpy(&x_col, &pExecParams->colorTexture, sizeof x_col);
        memcpy(&x_dep, &pExecParams->depthTexture, sizeof x_dep);
        memcpy(&x_mv,  &pExecParams->velocityTexture, sizeof x_mv);
        memcpy(&x_out, &pExecParams->outputTexture, sizeof x_out);
        if (wl_xess3_eval_vk(&c->xess3, &c->seam, commandBuffer, &f, &x_col, &x_dep, &x_mv, &x_out)) {
            return XESS_RESULT_SUCCESS;
        }
        wl_xess3_tag_fallback(&c->xess3, &f);
    } else {
        wl_xess3_on_inactive(&c->xess3);
    }

    int ok = wl_seam_dispatch_or_blit(&c->seam, commandBuffer, &f);
    return ok ? XESS_RESULT_SUCCESS : XESS_RESULT_ERROR_DEVICE;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved) {
    (void)hinst; (void)reason; (void)reserved;
    return TRUE;
}
