// libmlr_vkhook.so — loaded RTLD_GLOBAL (and linked -z global) into the private namespace that also
// holds a private copy of the system libvulkan.so (see vk_driver_loader.cpp). libvulkan resolves its
// imports android_load_sphal_library / android_dlopen_ext against this library first, so when the
// Vulkan loader asks for the vendor HAL ("vulkan.<ro.hardware.vulkan>.so") we load the user-chosen
// driver instead. Everything else is forwarded unchanged.
//
// Depends only on libc, libdl (through function pointers handed over by the runtime) and liblog;
// no libc++ (the hook must not drag a second C++ runtime into the namespace).
//
// The approach mirrors libadrenotools' hook (BSD-2-Clause, bylaws); independent implementation.

#include <android/dlext.h>
#include <android/log.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "vk_driver_hook_abi.hpp"
#include "vk_unique_dlopen.hpp"

using namespace machlator::gfx::vk;

namespace {

constexpr const char* kTag = "MLR_VKHOOK";

char g_driver_dir[512];
char g_driver_lib[256];
char g_hook_lib_dir[512];
VkHookParams g_params{};
bool g_inited = false;
int g_hal_loaded = 0;
char g_status[2048];
size_t g_status_len = 0;

__attribute__((format(printf, 2, 3))) void note(int prio, const char* fmt, ...) {
    char line[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    __android_log_print(prio, kTag, "%s", line);
    if (g_status_len + 3 < sizeof(g_status)) {
        int n = snprintf(g_status + g_status_len, sizeof(g_status) - g_status_len, "%s%s",
                         g_status_len ? " | " : "", line);
        if (n > 0) g_status_len = strlen(g_status);
    }
}

void copy_str(char* dst, size_t cap, const char* src) {
    snprintf(dst, cap, "%s", src ? src : "");
}

bool is_vulkan_hal_name(const char* filename) {
    if (!filename) return false;
    const char* base = strrchr(filename, '/');
    base = base ? base + 1 : filename;
    return strncmp(base, "vulkan.", 7) == 0;
}

// ---- KGSL fault report for drivers without VK_EXT_device_fault (Turnip) ----------------------------------------------
// The kernel keeps the page faults of a context (address, read / write) and returns them once the context is lost
// (IOCTL_KGSL_GET_FAULT_REPORT), but only when the context was created with KGSL_CONTEXT_FAULT_INFO. Turnip does not set
// it, so a DEVICE_LOST named the draw and never the address (Resident Evil Village, 2026-12-10: twice the same draw).
// The driver's own `ioctl` import is redirected here: the flag is added at context creation and the context id is kept
// for mlr_vkhook_kgsl_contexts. Every other ioctl passes through. UAPI: msm_kgsl.h.

struct KgslDrawctxtCreate {
    unsigned int flags;
    unsigned int drawctxt_id;
};
constexpr unsigned int kIoctlDrawctxtCreate = _IOWR(0x09, 0x13, KgslDrawctxtCreate);
constexpr unsigned int kKgslContextFaultInfo = 0x40000000u;

using IoctlFn = int (*)(int, int, ...);
IoctlFn g_real_ioctl = nullptr;
VkHookKgslContext g_kgsl_ctx[kVkHookMaxKgslContexts];
int g_kgsl_ctx_count = 0;

int driver_ioctl(int fd, int request, void* arg) {
    if (static_cast<unsigned int>(request) != kIoctlDrawctxtCreate || !arg) return g_real_ioctl(fd, request, arg);
    auto* c = static_cast<KgslDrawctxtCreate*>(arg);
    const unsigned int want = c->flags;
    c->flags = want | kKgslContextFaultInfo;
    int r = g_real_ioctl(fd, request, arg);
    const bool with_info = r == 0;
    if (r != 0 && errno != EINTR && errno != EAGAIN) {  // an older kernel without the flag: the driver's own request
        c->flags = want;
        r = g_real_ioctl(fd, request, arg);
    } else if (r != 0) {
        c->flags = want;  // the driver repeats the call itself
    }
    if (with_info) {
        const int i = __atomic_fetch_add(&g_kgsl_ctx_count, 1, __ATOMIC_ACQ_REL);
        if (i < kVkHookMaxKgslContexts) {
            g_kgsl_ctx[i].fd = fd;
            __atomic_store_n(&g_kgsl_ctx[i].id, c->drawctxt_id, __ATOMIC_RELEASE);
        }
    }
    return r;
}

// Points the driver's GOT slot of `ioctl` at driver_ioctl. `anchor`: any address inside the driver.
void redirect_driver_ioctl(const void* anchor) {
    Dl_info info{};
    if (!anchor || !dladdr(anchor, &info) || !info.dli_fbase) {
        note(ANDROID_LOG_WARN, "KGSL fault report: driver image not found");
        return;
    }
    const auto base = reinterpret_cast<uintptr_t>(info.dli_fbase);
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(base);
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0 || eh->e_ident[EI_CLASS] != ELFCLASS64) return;
    const auto* ph = reinterpret_cast<const Elf64_Phdr*>(base + eh->e_phoff);
    uintptr_t bias = base;
    const Elf64_Phdr* dynamic = nullptr;
    const Elf64_Phdr* relro = nullptr;
    bool first_load = true;
    for (int i = 0; i < eh->e_phnum; ++i) {
        if (ph[i].p_type == PT_LOAD && first_load) {
            bias = base - (ph[i].p_vaddr & ~uintptr_t{0xFFF});
            first_load = false;
        }
        if (ph[i].p_type == PT_DYNAMIC) dynamic = &ph[i];
        if (ph[i].p_type == PT_GNU_RELRO) relro = &ph[i];
    }
    if (!dynamic) return;
    const Elf64_Sym* symtab = nullptr;
    const char* strtab = nullptr;
    const Elf64_Rela* rel[2] = {};
    size_t rel_bytes[2] = {};
    for (const auto* d = reinterpret_cast<const Elf64_Dyn*>(bias + dynamic->p_vaddr); d->d_tag != DT_NULL; ++d) {
        if (d->d_tag == DT_SYMTAB) symtab = reinterpret_cast<const Elf64_Sym*>(bias + d->d_un.d_ptr);
        if (d->d_tag == DT_STRTAB) strtab = reinterpret_cast<const char*>(bias + d->d_un.d_ptr);
        if (d->d_tag == DT_JMPREL) rel[0] = reinterpret_cast<const Elf64_Rela*>(bias + d->d_un.d_ptr);
        if (d->d_tag == DT_PLTRELSZ) rel_bytes[0] = d->d_un.d_val;
        if (d->d_tag == DT_RELA) rel[1] = reinterpret_cast<const Elf64_Rela*>(bias + d->d_un.d_ptr);
        if (d->d_tag == DT_RELASZ) rel_bytes[1] = d->d_un.d_val;
    }
    if (!symtab || !strtab) return;
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    int patched = 0;
    for (int t = 0; t < 2; ++t) {
        if (!rel[t]) continue;
        for (size_t i = 0; i < rel_bytes[t] / sizeof(Elf64_Rela); ++i) {
            const Elf64_Rela& r = rel[t][i];
            const uint32_t type = static_cast<uint32_t>(ELF64_R_TYPE(r.r_info));
            if (type != R_AARCH64_JUMP_SLOT && type != R_AARCH64_GLOB_DAT) continue;
            if (strcmp(strtab + symtab[ELF64_R_SYM(r.r_info)].st_name, "ioctl") != 0) continue;
            auto* slot = reinterpret_cast<void**>(bias + r.r_offset);
            const uintptr_t at = reinterpret_cast<uintptr_t>(slot);
            const uintptr_t pg = at & ~(page - 1);
            void* cur = *slot;
            if (!cur || cur == reinterpret_cast<void*>(&driver_ioctl)) continue;
            if (mprotect(reinterpret_cast<void*>(pg), page, PROT_READ | PROT_WRITE) != 0) continue;
            g_real_ioctl = reinterpret_cast<IoctlFn>(cur);
            __atomic_store_n(slot, reinterpret_cast<void*>(&driver_ioctl), __ATOMIC_RELEASE);
            // Back to read-only where the linker had made it so (the RELRO segment).
            if (relro && at >= bias + relro->p_vaddr && at < bias + relro->p_vaddr + relro->p_memsz) {
                mprotect(reinterpret_cast<void*>(pg), page, PROT_READ);
            }
            ++patched;
        }
    }
    note(patched ? ANDROID_LOG_INFO : ANDROID_LOG_WARN, "KGSL fault report: %s",
         patched ? "on (contexts are created with fault info)" : "off (the driver's ioctl import was not found)");
}

void* load_custom_driver(const char* requested, int flags, android_namespace_t* parent) {
    android_namespace_t* driver_ns =
        g_params.create_namespace("mlr-vk-driver", g_driver_dir, g_hook_lib_dir, kNamespaceTypeShared,
                                  nullptr, parent, g_params.caller_addr);
    if (!driver_ns) {
        const char* e = dlerror();
        note(ANDROID_LOG_ERROR, "create_namespace(driver dir %s, parent %p) failed: %s", g_driver_dir,
             static_cast<void*>(parent), e ? e : "?");
        return nullptr;
    }
    if (g_params.link_namespaces) {
        if (!g_params.link_namespaces(driver_ns, nullptr, "libandroid.so")) {
            const char* e = dlerror();
            note(ANDROID_LOG_WARN, "link_namespaces(driver -> default, libandroid.so) failed (non-fatal): %s",
                 e ? e : "?");
        }
    }
    char path[800];
    snprintf(path, sizeof(path), "%s/%s", g_driver_dir, g_driver_lib);
    char err[512];
    void* h = unique_dlopen::load_private_copy(path, nullptr, "drv", driver_ns, flags, g_params.real_dlopen_ext,
                                               err, sizeof(err));
    if (!h) {
        note(ANDROID_LOG_ERROR, "custom HAL for '%s' failed: %s", requested, err);
        return nullptr;
    }
    note(ANDROID_LOG_INFO, "custom HAL for '%s': %s", requested, err);
    g_hal_loaded = 1;
    redirect_driver_ioctl(dlsym(h, "HMI"));  // HMI: the HAL module record every Android Vulkan driver exports
    return h;
}

void* hook_dlopen_ext(const char* filename, int flags, const android_dlextinfo* extinfo) {
    if (!g_inited) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "android_dlopen_ext(%s) before mlr_vkhook_init",
                            filename ? filename : "(null)");
        return nullptr;
    }
    if (is_vulkan_hal_name(filename)) {
        android_namespace_t* parent = nullptr;
        if (extinfo && (extinfo->flags & ANDROID_DLEXT_USE_NAMESPACE)) parent = extinfo->library_namespace;
        if (!parent) parent = g_params.get_exported_namespace("sphal");
        note(ANDROID_LOG_INFO, "Vulkan loader requested HAL '%s' (flags 0x%x, parent ns %p)", filename, flags,
             static_cast<void*>(parent));
        if (!parent) {
            note(ANDROID_LOG_ERROR, "no parent namespace (sphal not exported)");
            return nullptr;
        }
        // No silent fallback to the vendor HAL here: the runtime sees hal_loaded == 0 and switches to the
        // system loader explicitly.
        return load_custom_driver(filename, flags, parent);
    }
    return g_params.real_dlopen_ext(filename, flags, extinfo);
}

}  // namespace

extern "C" {

__attribute__((visibility("default"))) int mlr_vkhook_init(const VkHookParams* p) {
    if (!p || p->abi_version != kVkHookAbiVersion || !p->real_dlopen_ext || !p->create_namespace ||
        !p->get_exported_namespace || !p->driver_lib || !p->driver_dir) {
        __android_log_print(ANDROID_LOG_ERROR, kTag, "mlr_vkhook_init: bad params (abi %u)",
                            p ? p->abi_version : 0u);
        return -1;
    }
    g_params = *p;
    copy_str(g_driver_dir, sizeof(g_driver_dir), p->driver_dir);
    copy_str(g_driver_lib, sizeof(g_driver_lib), p->driver_lib);
    copy_str(g_hook_lib_dir, sizeof(g_hook_lib_dir), p->hook_lib_dir);
    g_params.driver_dir = g_driver_dir;
    g_params.driver_lib = g_driver_lib;
    g_params.hook_lib_dir = g_hook_lib_dir;
    g_hal_loaded = 0;
    g_status_len = 0;
    g_status[0] = 0;
    g_inited = true;
    note(ANDROID_LOG_INFO, "hook ready: driver %s/%s", g_driver_dir, g_driver_lib);
    return 0;
}

__attribute__((visibility("default"))) const char* mlr_vkhook_status(int* hal_loaded) {
    if (hal_loaded) *hal_loaded = g_hal_loaded;
    return g_status;
}

__attribute__((visibility("default"))) int mlr_vkhook_kgsl_contexts(VkHookKgslContext* out, int max) {
    int n = __atomic_load_n(&g_kgsl_ctx_count, __ATOMIC_ACQUIRE);
    if (n > kVkHookMaxKgslContexts) n = kVkHookMaxKgslContexts;
    if (n > max) n = max;
    for (int i = 0; i < n; ++i) {
        out[i].id = __atomic_load_n(&g_kgsl_ctx[i].id, __ATOMIC_ACQUIRE);
        out[i].fd = g_kgsl_ctx[i].fd;
    }
    return n;
}

// libvndksupport: void* android_load_sphal_library(const char* name, int flag)
__attribute__((visibility("default"))) void* android_load_sphal_library(const char* filename, int flags) {
    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_namespace = g_inited ? g_params.get_exported_namespace("sphal") : nullptr;
    if (g_inited && !is_vulkan_hal_name(filename)) {
        note(ANDROID_LOG_WARN, "android_load_sphal_library(%s): not a Vulkan HAL, forwarding to sphal",
             filename ? filename : "(null)");
    }
    return hook_dlopen_ext(filename, flags, &ext);
}

__attribute__((visibility("default"))) void* android_dlopen_ext(const char* filename, int flags,
                                                                const android_dlextinfo* extinfo) {
    return hook_dlopen_ext(filename, flags, extinfo);
}

}  // extern "C"
