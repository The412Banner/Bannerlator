// Custom Vulkan driver loading (adrenotools-style), independent implementation.
//
// Reference for the technique only: libadrenotools + liblinkernsbypass (BSD-2-Clause, bylaws).
// See docs/custom_drivers.md for the full chain and the on-device evidence it relies on.
//
// 1. The app's classloader namespace may not create linker namespaces nor open ld-android.so. libdl's
//    dlopen() is a thin wrapper that calls __loader_dlopen(name, flags, return_address) through its
//    PLT. We decode that call (BL -> PLT stub -> GOT slot) to get the real __loader_dlopen and call it
//    with a caller address inside libdl, which the linker treats as a platform caller.
// 2. From ld-android.so / libdl_android.so we take __loader_android_create_namespace & co.
// 3. A SHARED namespace (clone of default) gets libmlr_vkhook.so (RTLD_GLOBAL) and a soname-patched
//    private copy of /system/lib64/libvulkan.so; the copy's android_load_sphal_library /
//    android_dlopen_ext imports bind to the hook, which loads the custom HAL.

#include "vk_driver_loader.hpp"

#include <android/dlext.h>
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../core/logger.hpp"
#include "vk_context.hpp"
#include "vk_driver_hook_abi.hpp"
#include "vk_unique_dlopen.hpp"

namespace machlator::gfx::vk {
namespace {

constexpr const char* kTag = "MLR_VKDRV";
constexpr const char* kSystemLibvulkan = "/system/lib64/libvulkan.so";
constexpr const char* kHookLibName = "libmlr_vkhook.so";

using LoaderDlopenFn = void* (*)(const char* filename, int flags, const void* caller_addr);
using LoaderLinkAllLibsFn = bool (*)(android_namespace_t* from, android_namespace_t* to);

struct LinkerApi {
    bool resolved = false;
    const void* caller = nullptr;
    LoaderDlopenFn loader_dlopen = nullptr;
    LoaderCreateNamespaceFn create_namespace = nullptr;
    LoaderGetExportedNamespaceFn get_exported_namespace = nullptr;
    LoaderLinkNamespacesFn link_namespaces = nullptr;
    LoaderLinkAllLibsFn link_all_libs = nullptr;
};

LinkerApi g_api;
MlrVkHookStatusFn g_hook_status = nullptr;
MlrVkHookKgslContextsFn g_hook_contexts = nullptr;

// Readable mapping check (/proc/self/maps) before decoding code bytes of libdl.
bool address_readable(uintptr_t addr) {
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool ok = false;
    while (fgets(line, sizeof(line), f)) {
        uintptr_t lo = 0, hi = 0;
        char perms[8] = {};
        if (sscanf(line, "%" SCNxPTR "-%" SCNxPTR " %7s", &lo, &hi, perms) != 3) continue;
        if (addr >= lo && addr < hi) {
            ok = perms[0] == 'r';
            break;
        }
    }
    fclose(f);
    return ok;
}

int64_t sign_extend(uint64_t v, unsigned bits) {
    const uint64_t m = 1ull << (bits - 1);
    return static_cast<int64_t>((v ^ m) - m);
}

// libdl dlopen(): ... mov x2, x30 ; bl __loader_dlopen@plt. Decodes the PLT stub
// [bti c] ; adrp x16, page ; ldr x17, [x16, #off] ; add x16, x16, #off ; br x17
// and returns the resolved GOT entry (bionic binds eagerly, the slot holds the final address).
LoaderDlopenFn find_loader_dlopen(const void* dlopen_addr) {
    const auto* insn = static_cast<const uint32_t*>(dlopen_addr);
    if (!address_readable(reinterpret_cast<uintptr_t>(insn)) ||
        !address_readable(reinterpret_cast<uintptr_t>(insn + 15))) {
        MLR_LOGE(kTag, "libdl dlopen code at %p is not readable", dlopen_addr);
        return nullptr;
    }
    int bl = -1;
    for (int i = 0; i < 16; ++i) {
        if ((insn[i] & 0xFC000000u) == 0x94000000u) {
            bl = i;
            break;
        }
    }
    char words[16 * 9 + 1] = {};
    for (int i = 0; i < (bl >= 0 ? bl + 1 : 8); ++i) snprintf(words + i * 9, 10, "%08x ", insn[i]);
    MLR_LOGI(kTag, "libdl dlopen@%p: %s(bl at #%d)", dlopen_addr, words, bl);
    // The caller argument of __loader_dlopen is the return address: `mov x2, x30` right before the BL.
    if (bl <= 0 || insn[bl - 1] != 0xAA1E03E2u) {
        MLR_LOGE(kTag, "unexpected libdl dlopen prologue (no 'mov x2, x30; bl'), not decoding");
        return nullptr;
    }
    const int64_t bl_off = sign_extend(insn[bl] & 0x03FFFFFFu, 26) * 4;
    const auto* plt = reinterpret_cast<const uint32_t*>(reinterpret_cast<uintptr_t>(insn + bl) + bl_off);
    if (!address_readable(reinterpret_cast<uintptr_t>(plt)) || !address_readable(reinterpret_cast<uintptr_t>(plt + 4))) {
        MLR_LOGE(kTag, "PLT stub %p not readable", static_cast<const void*>(plt));
        return nullptr;
    }
    int k = (plt[0] == 0xD503245Fu) ? 1 : 0;  // optional `bti c`
    const uint32_t adrp = plt[k], ldr = plt[k + 1], add = plt[k + 2], br = plt[k + 3];
    MLR_LOGI(kTag, "__loader_dlopen PLT@%p: %08x %08x %08x %08x %08x", static_cast<const void*>(plt), plt[0], plt[1],
             plt[2], plt[3], plt[4]);
    if ((adrp & 0x9F00001Fu) != 0x90000010u || (ldr & 0xFFC003FFu) != 0xF9400211u ||
        (add & 0xFFC003FFu) != 0x91000210u || br != 0xD61F0220u) {
        MLR_LOGE(kTag, "PLT stub does not match adrp x16 / ldr x17,[x16] / add x16 / br x17");
        return nullptr;
    }
    const uint64_t immlo = (adrp >> 29) & 3u, immhi = (adrp >> 5) & 0x7FFFFu;
    const int64_t page_off = sign_extend((immhi << 2) | immlo, 21) << 12;
    const uintptr_t page = (reinterpret_cast<uintptr_t>(plt + k) & ~uintptr_t{0xFFF}) + page_off;
    const uintptr_t slot = page + ((ldr >> 10) & 0xFFFu) * 8u;
    if (!address_readable(slot)) {
        MLR_LOGE(kTag, "GOT slot %p not readable", reinterpret_cast<void*>(slot));
        return nullptr;
    }
    auto fn = *reinterpret_cast<LoaderDlopenFn const*>(slot);
    Dl_info info{};
    if (fn && dladdr(reinterpret_cast<void*>(fn), &info) && info.dli_sname) {
        MLR_LOGI(kTag, "GOT slot %p -> %p (%s in %s)", reinterpret_cast<void*>(slot), reinterpret_cast<void*>(fn),
                 info.dli_sname, info.dli_fname ? info.dli_fname : "?");
    } else {
        MLR_LOGI(kTag, "GOT slot %p -> %p (no symbol info)", reinterpret_cast<void*>(slot), reinterpret_cast<void*>(fn));
    }
    return fn;
}

void* find_loader_symbol(void* h1, void* h2, const char* name) {
    void* p = h1 ? dlsym(h1, name) : nullptr;
    if (!p && h2) p = dlsym(h2, name);
    if (!p) MLR_LOGE(kTag, "linker symbol %s not found", name);
    return p;
}

bool resolve_linker_api() {
    if (g_api.resolved) return true;
    g_api.caller = reinterpret_cast<const void*>(&dlopen);
    g_api.loader_dlopen = find_loader_dlopen(g_api.caller);
    if (!g_api.loader_dlopen) return false;

    void* ld_android = g_api.loader_dlopen("ld-android.so", RTLD_NOW | RTLD_LOCAL, g_api.caller);
    if (!ld_android) {
        const char* e = dlerror();
        MLR_LOGW(kTag, "__loader_dlopen(ld-android.so) failed: %s", e ? e : "?");
    }
    void* libdl_android = g_api.loader_dlopen("libdl_android.so", RTLD_NOW | RTLD_LOCAL, g_api.caller);
    if (!libdl_android) {
        const char* e = dlerror();
        MLR_LOGW(kTag, "__loader_dlopen(libdl_android.so) failed: %s", e ? e : "?");
    }
    if (!ld_android && !libdl_android) return false;

    g_api.create_namespace = reinterpret_cast<LoaderCreateNamespaceFn>(
        find_loader_symbol(ld_android, libdl_android, "__loader_android_create_namespace"));
    g_api.get_exported_namespace = reinterpret_cast<LoaderGetExportedNamespaceFn>(
        find_loader_symbol(ld_android, libdl_android, "__loader_android_get_exported_namespace"));
    g_api.link_namespaces = reinterpret_cast<LoaderLinkNamespacesFn>(
        find_loader_symbol(ld_android, libdl_android, "__loader_android_link_namespaces"));
    g_api.link_all_libs = reinterpret_cast<LoaderLinkAllLibsFn>(
        find_loader_symbol(ld_android, libdl_android, "__loader_android_link_namespaces_all_libs"));
    if (!g_api.create_namespace || !g_api.get_exported_namespace) return false;
    g_api.resolved = true;
    return true;
}

std::string own_library_dir() {
    Dl_info info{};
    if (!dladdr(reinterpret_cast<void*>(&open_custom_vulkan_loader), &info) || !info.dli_fname) return {};
    std::string p = info.dli_fname;
    const size_t slash = p.rfind('/');
    return slash == std::string::npos ? std::string{} : p.substr(0, slash);
}

}  // namespace

void* open_custom_vulkan_loader(const VkDriverConfig& cfg) {
    const std::string driver_path = cfg.driver_dir + "/" + cfg.driver_lib;
    MLR_LOGI(kTag, "Custom Vulkan driver requested: %s", driver_path.c_str());
    if (access(driver_path.c_str(), R_OK) != 0) {
        MLR_LOGE(kTag, "driver file %s is not readable: %s", driver_path.c_str(), strerror(errno));
        return nullptr;
    }
    const std::string hook_dir = own_library_dir();
    const std::string hook_path = hook_dir + "/" + kHookLibName;
    if (hook_dir.empty() || access(hook_path.c_str(), R_OK) != 0) {
        MLR_LOGE(kTag, "hook library %s not found (native libs must be extracted)", hook_path.c_str());
        return nullptr;
    }
    if (!resolve_linker_api()) {
        MLR_LOGE(kTag, "linker namespace API unavailable");
        return nullptr;
    }

    android_namespace_t* hook_ns = g_api.create_namespace("mlr-vk-loader", hook_dir.c_str(), nullptr,
                                                          kNamespaceTypeShared, nullptr, nullptr, g_api.caller);
    if (!hook_ns) {
        const char* e = dlerror();
        MLR_LOGE(kTag, "create_namespace(mlr-vk-loader) failed: %s", e ? e : "?");
        return nullptr;
    }
    // android_link_namespaces_all_libs rejects a null target ("namespace_to is null", seen on SDK 36), so
    // link to a SHARED clone of the default namespace (it carries default's search paths and links):
    // libvulkan dependencies that are not loaded yet are then still found.
    if (g_api.link_all_libs) {
        static android_namespace_t* default_copy = nullptr;
        if (!default_copy) {
            default_copy = g_api.create_namespace("mlr-default-copy", nullptr, nullptr, kNamespaceTypeShared,
                                                  nullptr, nullptr, g_api.caller);
        }
        if (!default_copy) {
            const char* e = dlerror();
            MLR_LOGW(kTag, "create_namespace(mlr-default-copy) failed: %s", e ? e : "?");
        } else if (!g_api.link_all_libs(hook_ns, default_copy)) {
            const char* e = dlerror();
            MLR_LOGW(kTag, "link_namespaces_all_libs(mlr-vk-loader -> default copy) failed: %s", e ? e : "?");
        }
    }

    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_namespace = hook_ns;
    void* hook = android_dlopen_ext(hook_path.c_str(), RTLD_NOW | RTLD_GLOBAL, &ext);
    if (!hook) {
        const char* e = dlerror();
        MLR_LOGE(kTag, "dlopen(%s) in mlr-vk-loader failed: %s", hook_path.c_str(), e ? e : "?");
        return nullptr;
    }
    auto init = reinterpret_cast<MlrVkHookInitFn>(dlsym(hook, "mlr_vkhook_init"));
    g_hook_status = reinterpret_cast<MlrVkHookStatusFn>(dlsym(hook, "mlr_vkhook_status"));
    if (!init || !g_hook_status) {
        MLR_LOGE(kTag, "hook library lacks mlr_vkhook_init/mlr_vkhook_status");
        g_hook_status = nullptr;
        return nullptr;
    }
    g_hook_contexts = reinterpret_cast<MlrVkHookKgslContextsFn>(dlsym(hook, "mlr_vkhook_kgsl_contexts"));
    VkHookParams params{};
    params.abi_version = kVkHookAbiVersion;
    params.driver_dir = cfg.driver_dir.c_str();
    params.driver_lib = cfg.driver_lib.c_str();
    params.hook_lib_dir = hook_dir.c_str();
    params.real_dlopen_ext = &android_dlopen_ext;
    params.create_namespace = g_api.create_namespace;
    params.get_exported_namespace = g_api.get_exported_namespace;
    params.link_namespaces = g_api.link_namespaces;
    params.caller_addr = g_api.caller;
    if (init(&params) != 0) {
        MLR_LOGE(kTag, "mlr_vkhook_init rejected the parameters");
        return nullptr;
    }

    char err[640];
    void* loader = unique_dlopen::load_private_copy(kSystemLibvulkan, "libvulkan.so", "vk", hook_ns,
                                                    RTLD_NOW | RTLD_LOCAL, &android_dlopen_ext, err, sizeof(err));
    if (!loader) {
        MLR_LOGE(kTag, "private libvulkan copy: %s", err);
        return nullptr;
    }
    MLR_LOGI(kTag, "private libvulkan copy: %s", err);
    return loader;
}

std::string custom_driver_status() {
    if (!g_hook_status) return {};
    const char* s = g_hook_status(nullptr);
    return s ? s : "";
}

bool custom_driver_hal_loaded() {
    if (!g_hook_status) return false;
    int loaded = 0;
    g_hook_status(&loaded);
    return loaded != 0;
}

namespace {
// msm_kgsl.h: struct kgsl_pagefault_report, kgsl_fault, kgsl_fault_report (graphics-kernel, Linux 5.15 and newer).
struct KgslPagefault {
    uint64_t addr;
    uint64_t reserved[2];
    uint32_t type;
    uint32_t pad;
};
struct KgslFault {
    uint64_t list;
    uint32_t type;
    uint32_t count;
    uint32_t size;
    uint32_t pad;
};
struct KgslFaultReport {
    uint64_t list;
    uint32_t nents;
    uint32_t size;
    uint32_t context_id;
    uint32_t pad;
};
constexpr unsigned long kIoctlGetFaultReport = _IOWR(0x09, 0x5E, KgslFaultReport);
constexpr uint32_t kFaultTypePagefault = 1;
}  // namespace

std::vector<uint64_t> log_kgsl_faults() {
    std::vector<uint64_t> out;
    if (!g_hook_contexts) return out;
    VkHookKgslContext ctx[kVkHookMaxKgslContexts];
    const int n = g_hook_contexts(ctx, kVkHookMaxKgslContexts);
    int lost = 0;
    for (int i = 0; i < n; ++i) {
        KgslFault f{};
        KgslFaultReport rep{reinterpret_cast<uint64_t>(&f), 1, sizeof(KgslFault), ctx[i].id, 0};
        // First call: how many. EINVAL = this context is not lost (or already destroyed).
        if (ioctl(ctx[i].fd, kIoctlGetFaultReport, &rep) != 0) {
            if (errno != EINVAL) {
                MLR_LOGW(kTag, "KGSL fault report of context %u failed: %s (errno %d)", ctx[i].id, strerror(errno), errno);
            }
            continue;
        }
        ++lost;
        if (f.type != kFaultTypePagefault || f.count == 0) {
            MLR_LOGE(kTag, "KGSL context %u was lost WITHOUT a page fault: the GPU hung (a shader that does not end, or "
                     "the hardware), no memory address is involved", ctx[i].id);
            continue;
        }
        std::vector<KgslPagefault> pf(std::min<uint32_t>(f.count, 64));
        f.list = reinterpret_cast<uint64_t>(pf.data());
        f.count = static_cast<uint32_t>(pf.size());
        f.size = sizeof(KgslPagefault);
        rep = {reinterpret_cast<uint64_t>(&f), 1, sizeof(KgslFault), ctx[i].id, 0};
        if (ioctl(ctx[i].fd, kIoctlGetFaultReport, &rep) != 0) {
            MLR_LOGW(kTag, "KGSL fault report of context %u failed: %s (errno %d)", ctx[i].id, strerror(errno), errno);
            continue;
        }
        MLR_LOGE(kTag, "KGSL context %u was lost after %zu page fault(s):", ctx[i].id, pf.size());
        for (const KgslPagefault& p : pf) {
            MLR_LOGE(kTag, "  page fault at 0x%llx:%s%s%s%s%s", static_cast<unsigned long long>(p.addr),
                     (p.type & 1) ? " read" : "", (p.type & 2) ? " write" : "", (p.type & 4) ? ", not mapped" : "",
                     (p.type & 8) ? ", no permission" : "", (p.type & 32) ? ", stalled the GPU" : "");
            if (p.addr) out.push_back(p.addr);
        }
    }
    if (lost == 0) MLR_LOGW(kTag, "KGSL fault report: none of the driver's %d contexts is marked lost by the kernel", n);
    return out;
}

}  // namespace machlator::gfx::vk
