#pragma once

// Named semaphores for Valve's Steam client on Android.
//
// The client's semaphore class (CThreadSemaphore, src/tier0/threadtools.cpp) makes every semaphore with
// sem_open("<address of the object>", O_CREAT | O_EXCL, 0700, initial value), the way it must on macOS. Android's C
// library has no named semaphores: sem_open always fails with ENOSYS. The object then stays unusable, and the first
// wait on it prints "Thread synchronization object is unuseable" and never returns. Seen 2026-12-13 (Saleblazers,
// client 1794536281): the game asked for the favourite and history server lists, CSteamMatchMaking::RunFrame waited on
// its semaphore, and the game's main thread stood there for good - a black screen with the sound going on. Any game
// that reaches a semaphore of the client is hit the same way.
//
// Here: sem_open / sem_close for those libraries, kept inside the process (a table of names; the semaphores themselves
// are the C library's own unnamed ones, so the client's sem_wait / sem_post / sem_trywait work on them as they are).
// The names the client uses are object addresses, never shared with another process. patch_library() points a loaded
// library's two import slots at these functions; nothing of the library's file is touched.
//
// Header-only and free of the runtime's own headers: the game's process (steam_bridge.cpp) and the Steam host
// (android-app/src/main/cpp/steam_host/steam_host.cpp) both use it.

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace mlr_sem_compat {

struct Named {
    sem_t sem;  // first: the pointer handed to the client is this object's
    int refs = 0;
};

inline std::mutex& table_mutex() {
    static std::mutex m;
    return m;
}
inline std::map<std::string, Named*>& table() {
    static auto* t = new std::map<std::string, Named*>();  // never destroyed: the client may close after exit handlers
    return *t;
}

inline sem_t* named_sem_open(const char* name, int oflag, ...) {
    if (!name || !*name) {
        errno = EINVAL;
        return SEM_FAILED;
    }
    unsigned value = 0;
    if (oflag & O_CREAT) {
        va_list ap;
        va_start(ap, oflag);
        (void)va_arg(ap, unsigned);  // mode
        value = va_arg(ap, unsigned);
        va_end(ap);
    }
    std::lock_guard<std::mutex> lock(table_mutex());
    auto it = table().find(name);
    if (it != table().end()) {
        if ((oflag & O_CREAT) && (oflag & O_EXCL)) {
            errno = EEXIST;
            return SEM_FAILED;
        }
        ++it->second->refs;
        return &it->second->sem;
    }
    if (!(oflag & O_CREAT)) {
        errno = ENOENT;
        return SEM_FAILED;
    }
    auto* n = new Named();
    if (sem_init(&n->sem, 0, value) != 0) {
        const int e = errno;
        delete n;
        errno = e;
        return SEM_FAILED;
    }
    n->refs = 1;
    table()[name] = n;
    return &n->sem;
}

// The last close of a name takes the semaphore away with its name: the next object at that address makes a new one
// with its own initial value (the client never unlinks a name).
inline int named_sem_close(sem_t* sem) {
    std::lock_guard<std::mutex> lock(table_mutex());
    for (auto it = table().begin(); it != table().end(); ++it) {
        if (&it->second->sem != sem) continue;
        if (--it->second->refs <= 0) {
            sem_destroy(sem);
            delete it->second;
            table().erase(it);
        }
        return 0;
    }
    errno = EINVAL;
    return -1;
}

struct PatchRequest {
    const char* basename;
    int changed;
};

inline int patch_callback(struct dl_phdr_info* info, size_t, void* data) {
    auto* req = static_cast<PatchRequest*>(data);
    const char* path = info->dlpi_name;
    if (!path) return 0;
    const char* slash = std::strrchr(path, '/');
    if (std::strcmp(slash ? slash + 1 : path, req->basename) != 0) return 0;
    const ElfW(Dyn)* dyn = nullptr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        if (info->dlpi_phdr[i].p_type == PT_DYNAMIC) dyn = reinterpret_cast<const ElfW(Dyn)*>(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
    }
    req->changed = 0;
    if (!dyn) return 1;
    const ElfW(Rela)* rela = nullptr;
    size_t rela_bytes = 0;
    const ElfW(Sym)* syms = nullptr;
    const char* strs = nullptr;
    for (const ElfW(Dyn)* d = dyn; d->d_tag != DT_NULL; ++d) {
        // Android's linker leaves these as offsets from the load address.
        if (d->d_tag == DT_JMPREL) rela = reinterpret_cast<const ElfW(Rela)*>(info->dlpi_addr + d->d_un.d_ptr);
        else if (d->d_tag == DT_PLTRELSZ) rela_bytes = d->d_un.d_val;
        else if (d->d_tag == DT_SYMTAB) syms = reinterpret_cast<const ElfW(Sym)*>(info->dlpi_addr + d->d_un.d_ptr);
        else if (d->d_tag == DT_STRTAB) strs = reinterpret_cast<const char*>(info->dlpi_addr + d->d_un.d_ptr);
    }
    if (!rela || !syms || !strs) return 1;
    const long page = sysconf(_SC_PAGESIZE);
    for (size_t i = 0; i < rela_bytes / sizeof(ElfW(Rela)); ++i) {
        if (ELF64_R_TYPE(rela[i].r_info) != R_AARCH64_JUMP_SLOT) continue;
        const char* name = strs + syms[ELF64_R_SYM(rela[i].r_info)].st_name;
        void* to = std::strcmp(name, "sem_open") == 0    ? reinterpret_cast<void*>(&named_sem_open)
                   : std::strcmp(name, "sem_close") == 0 ? reinterpret_cast<void*>(&named_sem_close)
                                                         : nullptr;
        if (!to) continue;
        auto* slot = reinterpret_cast<void**>(info->dlpi_addr + rela[i].r_offset);
        void* start = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(slot) & ~static_cast<uintptr_t>(page - 1));
        // The slots are bound at load and read-only since (BIND_NOW + RELRO): writable for the one store.
        if (mprotect(start, static_cast<size_t>(page), PROT_READ | PROT_WRITE) != 0) continue;
        *slot = to;
        mprotect(start, static_cast<size_t>(page), PROT_READ);
        ++req->changed;
    }
    return 1;
}

// Points the loaded library's sem_open and sem_close at the functions above. Returns how many import slots were
// changed (2 for a library that imports both, 0 for one that imports neither), -1 when no library of that file name
// is loaded. Call right after the library's dlopen, before anything of it runs.
inline int patch_library(const char* basename) {
    PatchRequest req{basename, -1};
    dl_iterate_phdr(&patch_callback, &req);
    return req.changed;
}

}  // namespace mlr_sem_compat
