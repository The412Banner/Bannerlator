// Exact DXVK IDXGIVkInteropDevice / IDXGIVkInteropSurface C COM vtable
// Verified against doitsujin/dxvk src/dxgi/dxgi_interfaces.h.
// Enables D3D11 DLSS / Luma Framework mods (DX11 -> DXVK -> Vulkan) to route
// directly into Winlator's zero-copy FSR 4 / FSR 3.1 / SGSR 2 Vulkan layer.
#pragma once

#include <windows.h>
#include <stdint.h>
#include "wl_streamline.h"

// {e2ef5fa5-dc21-4af7-90c4-f67ef6a09323}
static const GUID WL_IID_IDXGIVkInteropDevice = {
    0xe2ef5fa5, 0xdc21, 0x4af7, {0x90, 0xc4, 0xf6, 0x7e, 0xf6, 0xa0, 0x93, 0x23}
};

// {5546cf8c-77e7-4341-b05d-8d4d5000e77d}
static const GUID WL_IID_IDXGIVkInteropSurface = {
    0x5546cf8c, 0x77e7, 0x4341, {0xb0, 0x5d, 0x8d, 0x4d, 0x50, 0x00, 0xe7, 0x7d}
};

typedef struct WlVkImageCreateInfo {
    uint32_t    sType;
    const void *pNext;
    uint32_t    flags;
    uint32_t    imageType;
    uint32_t    format;
    uint32_t    extentWidth;
    uint32_t    extentHeight;
    uint32_t    extentDepth;
    uint32_t    mipLevels;
    uint32_t    arrayLayers;
    uint32_t    samples;
    uint32_t    tiling;
    uint32_t    usage;
    uint32_t    sharingMode;
    uint32_t    queueFamilyIndexCount;
    const uint32_t *pQueueFamilyIndices;
    uint32_t    initialLayout;
} WlVkImageCreateInfo;

typedef struct WlIDXGIVkInteropDevice  WlIDXGIVkInteropDevice;
typedef struct WlIDXGIVkInteropSurface WlIDXGIVkInteropSurface;

typedef struct WlIDXGIVkInteropDeviceVtbl {
    // IUnknown
    HRESULT (__stdcall *QueryInterface)(WlIDXGIVkInteropDevice *This, const GUID *riid, void **ppv);
    ULONG   (__stdcall *AddRef)(WlIDXGIVkInteropDevice *This);
    ULONG   (__stdcall *Release)(WlIDXGIVkInteropDevice *This);
    // IDXGIVkInteropDevice
    void    (__stdcall *GetVulkanHandles)(WlIDXGIVkInteropDevice *This, void **pInstance, void **pPhysDev, void **pDevice);
    void    (__stdcall *GetSubmissionQueue)(WlIDXGIVkInteropDevice *This, void **pQueue, uint32_t *pQueueIndex, uint32_t *pQueueFamilyIndex);
    void    (__stdcall *TransitionSurfaceLayout)(WlIDXGIVkInteropDevice *This, WlIDXGIVkInteropSurface *pSurface, const void *pSubresources, uint32_t OldLayout, uint32_t NewLayout);
    void    (__stdcall *FlushRenderingCommands)(WlIDXGIVkInteropDevice *This);
    void    (__stdcall *LockSubmissionQueue)(WlIDXGIVkInteropDevice *This);
    void    (__stdcall *ReleaseSubmissionQueue)(WlIDXGIVkInteropDevice *This);
} WlIDXGIVkInteropDeviceVtbl;

struct WlIDXGIVkInteropDevice {
    const WlIDXGIVkInteropDeviceVtbl *lpVtbl;
};

typedef struct WlIDXGIVkInteropSurfaceVtbl {
    // IUnknown
    HRESULT (__stdcall *QueryInterface)(WlIDXGIVkInteropSurface *This, const GUID *riid, void **ppv);
    ULONG   (__stdcall *AddRef)(WlIDXGIVkInteropSurface *This);
    ULONG   (__stdcall *Release)(WlIDXGIVkInteropSurface *This);
    // IDXGIVkInteropSurface
    HRESULT (__stdcall *GetDevice)(WlIDXGIVkInteropSurface *This, WlIDXGIVkInteropDevice **ppDevice);
    HRESULT (__stdcall *GetVulkanImageInfo)(WlIDXGIVkInteropSurface *This, uint64_t *pHandle, uint32_t *pLayout, WlVkImageCreateInfo *pInfo);
} WlIDXGIVkInteropSurfaceVtbl;

struct WlIDXGIVkInteropSurface {
    const WlIDXGIVkInteropSurfaceVtbl *lpVtbl;
};

static inline WlIDXGIVkInteropDevice *wl_query_dxvk_interop_device(void *d3d11_device) {
    if (!d3d11_device) return NULL;
    typedef struct {
        HRESULT (__stdcall *QueryInterface)(void *This, const GUID *riid, void **ppv);
    } IUnkVtbl;
    typedef struct { const IUnkVtbl *lpVtbl; } IUnkObj;
    IUnkObj *obj = (IUnkObj *)d3d11_device;
    WlIDXGIVkInteropDevice *out = NULL;
    if (obj->lpVtbl && obj->lpVtbl->QueryInterface(d3d11_device, &WL_IID_IDXGIVkInteropDevice, (void **)&out) == S_OK && out) {
        return out;
    }
    void *base = wl_sl_base(d3d11_device);
    if (base) {
        IUnkObj *b = (IUnkObj *)base;
        if (b->lpVtbl->QueryInterface(base, &WL_IID_IDXGIVkInteropDevice, (void **)&out) != S_OK) out = NULL;
        wl_com_release(base);
        return out;
    }
    return NULL;
}

static inline WlIDXGIVkInteropSurface *wl_query_dxvk_interop_surface(void *d3d11_res) {
    if (!d3d11_res) return NULL;
    typedef struct {
        HRESULT (__stdcall *QueryInterface)(void *This, const GUID *riid, void **ppv);
    } IUnkVtbl;
    typedef struct { const IUnkVtbl *lpVtbl; } IUnkObj;
    IUnkObj *obj = (IUnkObj *)d3d11_res;
    WlIDXGIVkInteropSurface *out = NULL;
    if (obj->lpVtbl && obj->lpVtbl->QueryInterface(d3d11_res, &WL_IID_IDXGIVkInteropSurface, (void **)&out) == S_OK && out) {
        return out;
    }
    void *base = wl_sl_base(d3d11_res);
    if (base) {
        IUnkObj *b = (IUnkObj *)base;
        if (b->lpVtbl->QueryInterface(base, &WL_IID_IDXGIVkInteropSurface, (void **)&out) != S_OK) out = NULL;
        wl_com_release(base);
        return out;
    }
    return NULL;
}
