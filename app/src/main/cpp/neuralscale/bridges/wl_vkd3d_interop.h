// Exact vkd3d-proton ID3D12DXVKInteropDevice / ID3D12DXVKInteropDevice1 C COM vtable
// Verified against HansKristian-Work/vkd3d-proton include/vkd3d_device_vkd3d_ext.idl.
#pragma once

#include <windows.h>
#include <stdint.h>

// {39da4e09-bd1c-4198-9fae-86bbe3be41fd}
static const GUID WL_IID_ID3D12DXVKInteropDevice = {
    0x39da4e09, 0xbd1c, 0x4198, {0x9f, 0xae, 0x86, 0xbb, 0xe3, 0xbe, 0x41, 0xfd}
};

// {902d8115-59eb-4406-9518-fe00f991ee65}
static const GUID WL_IID_ID3D12DXVKInteropDevice1 = {
    0x902d8115, 0x59eb, 0x4406, {0x95, 0x18, 0xfe, 0x00, 0xf9, 0x91, 0xee, 0x65}
};

typedef struct WlID3D12DXVKInteropDevice1 WlID3D12DXVKInteropDevice1;

typedef struct WlID3D12DXVKInteropDevice1Vtbl {
    // IUnknown
    HRESULT (__stdcall *QueryInterface)(WlID3D12DXVKInteropDevice1 *This, const GUID *riid, void **ppv);
    ULONG   (__stdcall *AddRef)(WlID3D12DXVKInteropDevice1 *This);
    ULONG   (__stdcall *Release)(WlID3D12DXVKInteropDevice1 *This);
    // ID3D12DXVKInteropDevice
    HRESULT (__stdcall *GetDXGIAdapter)(WlID3D12DXVKInteropDevice1 *This, const GUID *iid, void **object);
    HRESULT (__stdcall *GetInstanceExtensions)(WlID3D12DXVKInteropDevice1 *This, UINT *count, const char **exts);
    HRESULT (__stdcall *GetDeviceExtensions)(WlID3D12DXVKInteropDevice1 *This, UINT *count, const char **exts);
    HRESULT (__stdcall *GetDeviceFeatures)(WlID3D12DXVKInteropDevice1 *This, const void **features);
    HRESULT (__stdcall *GetVulkanHandles)(WlID3D12DXVKInteropDevice1 *This, void **vk_inst, void **vk_phys, void **vk_dev);
    HRESULT (__stdcall *GetVulkanQueueInfo)(WlID3D12DXVKInteropDevice1 *This, void *queue, void **vk_queue, UINT32 *vk_qf);
    void    (__stdcall *GetVulkanImageLayout)(WlID3D12DXVKInteropDevice1 *This, void *resource, UINT32 d3d12_state, UINT32 *vk_layout);
    HRESULT (__stdcall *GetVulkanResourceInfo)(WlID3D12DXVKInteropDevice1 *This, void *resource, UINT64 *vk_handle, UINT64 *buf_offset);
    HRESULT (__stdcall *LockCommandQueue)(WlID3D12DXVKInteropDevice1 *This, void *queue);
    HRESULT (__stdcall *UnlockCommandQueue)(WlID3D12DXVKInteropDevice1 *This, void *queue);
    // ID3D12DXVKInteropDevice1
    HRESULT (__stdcall *GetVulkanResourceInfo1)(WlID3D12DXVKInteropDevice1 *This, void *resource, UINT64 *vk_handle, UINT64 *buf_offset, UINT32 *vk_format);
    HRESULT (__stdcall *CreateInteropCommandQueue)(WlID3D12DXVKInteropDevice1 *This, const void *desc, UINT32 qf, void **ppQueue);
    HRESULT (__stdcall *CreateInteropCommandAllocator)(WlID3D12DXVKInteropDevice1 *This, UINT32 type, UINT32 qf, void **ppAlloc);
    HRESULT (__stdcall *BeginVkCommandBufferInterop)(WlID3D12DXVKInteropDevice1 *This, void *cmdList, void **pVkCmdBuf);
    HRESULT (__stdcall *EndVkCommandBufferInterop)(WlID3D12DXVKInteropDevice1 *This, void *cmdList);
} WlID3D12DXVKInteropDevice1Vtbl;

struct WlID3D12DXVKInteropDevice1 {
    const WlID3D12DXVKInteropDevice1Vtbl *lpVtbl;
};

static inline WlID3D12DXVKInteropDevice1 *wl_query_vkd3d_interop(void *d3d12_device) {
    if (!d3d12_device) return NULL;
    typedef struct {
        HRESULT (__stdcall *QueryInterface)(void *This, const GUID *riid, void **ppv);
    } IUnkVtbl;
    typedef struct { const IUnkVtbl *lpVtbl; } IUnkObj;
    IUnkObj *obj = (IUnkObj *)d3d12_device;
    WlID3D12DXVKInteropDevice1 *out = NULL;
    if (obj->lpVtbl && obj->lpVtbl->QueryInterface(d3d12_device, &WL_IID_ID3D12DXVKInteropDevice1, (void **)&out) == S_OK && out) {
        return out;
    }
    return NULL;
}
