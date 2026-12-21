// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright 2026 The412Banner
//
// The one piece of C the Rust frame-generation crate needs: WinNative's WFG (vkr_dis.c, MIT,
// compiled unmodified next to this file) calls Vulkan through a hidden global `wfg_vkd`
// (vk_dispatch.h). This file owns that global for the Rust compositor's library and fills it by
// name from the compositor's driver, exactly as Classic's wfg_engine.cpp copies it from the
// renderer's VkTable: instance-level entry points through vkGetInstanceProcAddr, device-level
// ones through vkGetDeviceProcAddr. Hidden visibility keeps it apart from the X11 renderer's
// own copy in libvulkan_renderer.
#include <string.h>
#include "vk_dispatch.h"

VkDispatch wfg_vkd;

static int instance_level(const char *n) {
    return strncmp(n, "GetPhysicalDevice", 17) == 0 || strcmp(n, "GetDeviceProcAddr") == 0;
}

// Returns NULL when every entry point resolved, else the name (without "vk") of the first one
// that did not; the table is then not to be used.
__attribute__((visibility("hidden")))
const char *bwl_wfg_fill_dispatch(PFN_vkGetInstanceProcAddr gipa, VkInstance inst,
                                  PFN_vkGetDeviceProcAddr gdpa, VkDevice dev) {
    if (!gipa || !gdpa) return "GetInstanceProcAddr";
#define X(n)                                                                              \
    wfg_vkd.n = (PFN_vk##n)(instance_level(#n) ? gipa(inst, "vk" #n) : gdpa(dev, "vk" #n)); \
    if (!wfg_vkd.n) return #n;
    WFG_VK_FUNCS(X)
#undef X
    return NULL;
}
