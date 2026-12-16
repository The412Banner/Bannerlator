#pragma once

// Loads a private copy of an ELF shared library into a linker namespace: the file is copied into a
// memfd, the first three characters of its DT_SONAME are replaced by a 3-digit counter (so the copy
// never aliases an already loaded library with the same soname, e.g. the system libvulkan.so or the
// vendor vulkan.adreno.so HWUI may have loaded), and the memfd is opened with
// ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_NAMESPACE under a unique name.
//
// Header-only and free of libc++ so that it can be compiled both into libmachlator.so and into the
// libmlr_vkhook.so hook library (which must stay a tiny libc/libdl/liblog-only object).
//
// Idea of the approach (private loader copy + memfd + soname patch) follows libadrenotools /
// liblinkernsbypass (BSD-2-Clause, bylaws); this is an independent implementation.

#include <android/dlext.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace machlator::gfx::vk::unique_dlopen {

using DlopenExtFn = void* (*)(const char*, int, const android_dlextinfo*);

// Reads a whole file into a malloc'd buffer. Returns nullptr and fills err on failure.
inline unsigned char* read_file(const char* path, size_t* out_size, char* err, size_t err_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        snprintf(err, err_len, "open(%s) failed: %s", path, strerror(errno));
        return nullptr;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        snprintf(err, err_len, "fstat(%s) failed or empty", path);
        close(fd);
        return nullptr;
    }
    size_t size = static_cast<size_t>(st.st_size);
    auto* buf = static_cast<unsigned char*>(malloc(size));
    if (!buf) {
        snprintf(err, err_len, "malloc(%zu) failed for %s", size, path);
        close(fd);
        return nullptr;
    }
    size_t done = 0;
    while (done < size) {
        ssize_t n = read(fd, buf + done, size - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            snprintf(err, err_len, "read(%s) failed at %zu/%zu", path, done, size);
            free(buf);
            close(fd);
            return nullptr;
        }
        done += static_cast<size_t>(n);
    }
    close(fd);
    *out_size = size;
    return buf;
}

// Translates a virtual address of the image into a file offset through the PT_LOAD segments.
inline bool vaddr_to_offset(const unsigned char* buf, size_t size, uint64_t vaddr, uint64_t* out) {
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(buf);
    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(buf + eh->e_phoff + i * sizeof(Elf64_Phdr));
        if (ph->p_type != PT_LOAD) continue;
        if (vaddr >= ph->p_vaddr && vaddr < ph->p_vaddr + ph->p_filesz) {
            uint64_t off = vaddr - ph->p_vaddr + ph->p_offset;
            if (off >= size) return false;
            *out = off;
            return true;
        }
    }
    return false;
}

// Locates DT_SONAME in an ELF64 AArch64 image. Returns a pointer into buf (NUL-terminated inside
// the string table) or nullptr with err filled.
inline char* find_soname(unsigned char* buf, size_t size, char* err, size_t err_len) {
    if (size < sizeof(Elf64_Ehdr) || memcmp(buf, ELFMAG, SELFMAG) != 0 || buf[EI_CLASS] != ELFCLASS64) {
        snprintf(err, err_len, "not an ELF64 image");
        return nullptr;
    }
    const auto* eh = reinterpret_cast<const Elf64_Ehdr*>(buf);
    if (eh->e_machine != EM_AARCH64) {
        snprintf(err, err_len, "ELF machine %u is not AArch64", eh->e_machine);
        return nullptr;
    }
    if (eh->e_phoff + static_cast<uint64_t>(eh->e_phnum) * sizeof(Elf64_Phdr) > size) {
        snprintf(err, err_len, "program headers out of file bounds");
        return nullptr;
    }
    const Elf64_Phdr* dyn_ph = nullptr;
    for (unsigned i = 0; i < eh->e_phnum; ++i) {
        const auto* ph = reinterpret_cast<const Elf64_Phdr*>(buf + eh->e_phoff + i * sizeof(Elf64_Phdr));
        if (ph->p_type == PT_DYNAMIC) dyn_ph = ph;
    }
    if (!dyn_ph || dyn_ph->p_offset + dyn_ph->p_filesz > size) {
        snprintf(err, err_len, "no PT_DYNAMIC");
        return nullptr;
    }
    uint64_t strtab = 0, strsz = 0, soname = UINT64_MAX;
    const auto* dyn = reinterpret_cast<const Elf64_Dyn*>(buf + dyn_ph->p_offset);
    for (size_t i = 0; i < dyn_ph->p_filesz / sizeof(Elf64_Dyn) && dyn[i].d_tag != DT_NULL; ++i) {
        if (dyn[i].d_tag == DT_STRTAB) strtab = dyn[i].d_un.d_ptr;
        else if (dyn[i].d_tag == DT_STRSZ) strsz = dyn[i].d_un.d_val;
        else if (dyn[i].d_tag == DT_SONAME) soname = dyn[i].d_un.d_val;
    }
    if (soname == UINT64_MAX) {
        snprintf(err, err_len, "no DT_SONAME");
        return nullptr;
    }
    uint64_t strtab_off = 0;
    if (!strtab || !vaddr_to_offset(buf, size, strtab, &strtab_off) || soname >= strsz ||
        strtab_off + strsz > size) {
        snprintf(err, err_len, "DT_STRTAB/DT_SONAME outside the file");
        return nullptr;
    }
    char* s = reinterpret_cast<char*>(buf + strtab_off + soname);
    if (!memchr(s, 0, strsz - soname)) {
        snprintf(err, err_len, "DT_SONAME not terminated");
        return nullptr;
    }
    return s;
}

// Loads `path` as a private copy into `ns`. expected_soname: when non-null, the DT_SONAME must read
// exactly this before it is patched (binary patches verify the bytes they replace). `tag` is a
// short prefix for the unique load name. On success returns the handle; err gets a description of
// what happened either way.
inline void* load_private_copy(const char* path, const char* expected_soname, const char* tag,
                               android_namespace_t* ns, int flags, DlopenExtFn dlopen_ext,
                               char* err, size_t err_len) {
    static unsigned counter = 0;
    size_t size = 0;
    unsigned char* buf = read_file(path, &size, err, err_len);
    if (!buf) return nullptr;
    char* soname = find_soname(buf, size, err, err_len);
    if (!soname) {
        free(buf);
        return nullptr;
    }
    char old_soname[128];
    snprintf(old_soname, sizeof(old_soname), "%s", soname);
    if (expected_soname && strcmp(soname, expected_soname) != 0) {
        snprintf(err, err_len, "%s: DT_SONAME is '%s', expected '%s'; not patching", path, soname, expected_soname);
        free(buf);
        return nullptr;
    }
    if (strlen(soname) < 4) {
        snprintf(err, err_len, "%s: DT_SONAME '%s' too short to patch", path, soname);
        free(buf);
        return nullptr;
    }
    unsigned id = __atomic_fetch_add(&counter, 1u, __ATOMIC_RELAXED) % 1000u;
    char digits[8];
    snprintf(digits, sizeof(digits), "%03u", id);
    memcpy(soname, digits, 3);  // no NUL: the rest of the original name stays

    char load_name[96];
    snprintf(load_name, sizeof(load_name), "mlr_%s_%03u.so", tag, id);
    int fd = memfd_create(load_name, MFD_CLOEXEC);
    if (fd < 0) {
        snprintf(err, err_len, "memfd_create failed: %s", strerror(errno));
        free(buf);
        return nullptr;
    }
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, buf + done, size - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            snprintf(err, err_len, "write(memfd) failed at %zu/%zu: %s", done, size, strerror(errno));
            free(buf);
            close(fd);
            return nullptr;
        }
        done += static_cast<size_t>(n);
    }
    free(buf);
    lseek(fd, 0, SEEK_SET);

    android_dlextinfo ext{};
    ext.flags = ANDROID_DLEXT_USE_LIBRARY_FD | ANDROID_DLEXT_USE_NAMESPACE;
    ext.library_fd = fd;
    ext.library_namespace = ns;
    void* h = dlopen_ext(load_name, flags, &ext);
    if (!h) {
        const char* e = dlerror();
        snprintf(err, err_len, "dlopen(%s as %s, soname '%s'->'%s') failed: %s", path, load_name, old_soname,
                 soname, e ? e : "?");
    } else {
        snprintf(err, err_len, "loaded %s as %s (soname '%s'->'%.3s%s')", path, load_name, old_soname, digits,
                 old_soname + 3);
    }
    close(fd);
    return h;
}

}  // namespace machlator::gfx::vk::unique_dlopen
