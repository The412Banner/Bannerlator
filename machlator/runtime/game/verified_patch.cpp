#include "verified_patch.hpp"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#include "../core/logger.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

// Every word is where it is expected and reads as expected; anything else is logged.
bool all_words_match(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group) {
    uintptr_t readable_page = 1;  // the last page found readable
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t at = base + patches[i].vm_off;
        // Another (shorter) build of the game may have nothing at this address: refused like any other mismatch. The
        // kernel does the read, so an unmapped address is an error and not a crash.
        if (const uintptr_t page = at & ~static_cast<uintptr_t>(getpagesize() - 1); page != readable_page) {
            uint32_t word = 0;
            iovec to{&word, sizeof(word)}, from{reinterpret_cast<void*>(at), sizeof(word)};
            if ((at & 3) != 0 || (process_vm_readv(getpid(), &to, 1, &from, 1, 0) < 0 && errno == EFAULT)) {
                MLR_LOGW(kTag, "Skipped patch %s: 0x%llx is not inside the game's image%s%s", patches[i].name,
                         static_cast<unsigned long long>(patches[i].vm_off), count > 1 ? "; nothing of group " : "",
                         count > 1 ? group : "");
                return false;
            }
            readable_page = page;
        }
        const uint32_t found = *reinterpret_cast<const uint32_t*>(at);
        if (found != patches[i].expected) {
            MLR_LOGW(kTag, "Skipped patch %s (found 0x%08x != expected 0x%08x)%s%s", patches[i].name, found,
                     patches[i].expected, count > 1 ? "; nothing of group " : "", count > 1 ? group : "");
            return false;
        }
    }
    return true;
}

std::vector<uintptr_t> pages_of(uintptr_t base, const VerifiedInsnPatch* patches, size_t count) {
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    std::vector<uintptr_t> pages;
    for (size_t i = 0; i < count; ++i) {
        const uintptr_t pg = (base + patches[i].vm_off) & ~(page_sz - 1);
        if (std::find(pages.begin(), pages.end(), pg) == pages.end()) pages.push_back(pg);
    }
    return pages;
}

void log_applied(uintptr_t base, const VerifiedInsnPatch* patches, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        MLR_LOGI(kTag, "Applied verified patch: %s @ 0x%llx", patches[i].name,
                 static_cast<unsigned long long>(base + patches[i].vm_off));
    }
}

}  // namespace

void ensure_dir(const std::string& path) {
    if (path.empty()) return;
    std::string cur;
    cur.reserve(path.size());
    for (size_t i = 0; i < path.size(); ++i) {
        cur.push_back(path[i]);
        if ((path[i] == '/' || i + 1 == path.size()) && cur.size() > 1) {
            ::mkdir(cur.c_str(), 0755);
        }
    }
}

// Writes one group of verified instruction words, whole or not at all: every word is compared first, then every
// page the group touches is made writable before the first word changes, so a refused mprotect leaves the code as
// it was instead of half-patched (the FSR 3 group spans four pages). Every mprotect failure is logged.
bool apply_patch_group(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group) {
    if (!all_words_match(base, patches, count, group)) return false;
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    const std::vector<uintptr_t> pages = pages_of(base, patches, count);
    size_t opened = 0;
    for (; opened < pages.size(); ++opened) {
        if (mprotect(reinterpret_cast<void*>(pages[opened]), page_sz, PROT_READ | PROT_WRITE) != 0) {
            MLR_LOGE(kTag, "Patch %s: mprotect(0x%llx, RW) failed (errno %d); none of its %zu words written", group,
                     static_cast<unsigned long long>(pages[opened]), errno, count);
            break;
        }
    }
    const bool writable = opened == pages.size();
    if (writable) {
        for (size_t i = 0; i < count; ++i) {
            auto* insn_ptr = reinterpret_cast<uint32_t*>(base + patches[i].vm_off);
            *insn_ptr = patches[i].replacement;
            __builtin___clear_cache(reinterpret_cast<char*>(insn_ptr), reinterpret_cast<char*>(insn_ptr + 1));
        }
    }
    for (size_t i = 0; i < opened; ++i) {
        if (mprotect(reinterpret_cast<void*>(pages[i]), page_sz, PROT_READ | PROT_EXEC) != 0) {
            MLR_LOGE(kTag, "Patch %s: restoring r-x on page 0x%llx failed (errno %d); running code there will fault",
                     group, static_cast<unsigned long long>(pages[i]), errno);
        }
    }
    if (writable) log_applied(base, patches, count);
    return writable;
}

bool apply_patch_group_live(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group) {
    if (!all_words_match(base, patches, count, group)) return false;
    const uintptr_t page_sz = static_cast<uintptr_t>(getpagesize());
    const std::vector<uintptr_t> pages = pages_of(base, patches, count);
    const auto failed = [&](const char* what, uintptr_t page) {
        MLR_LOGE(kTag, "Patch %s in the running program: %s failed for page 0x%llx (errno %d)", group, what,
                 static_cast<unsigned long long>(page), errno);
    };
    // All copies first: what can be refused is refused before the program is touched.
    std::vector<void*> copies;
    bool ready = true;
    for (const uintptr_t page : pages) {
        void* copy = mmap(nullptr, page_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (copy == MAP_FAILED) {
            failed("mmap", page);
            ready = false;
            break;
        }
        copies.push_back(copy);
        std::memcpy(copy, reinterpret_cast<const void*>(page), page_sz);
        for (size_t i = 0; i < count; ++i) {
            const uintptr_t at = base + patches[i].vm_off;
            if (at - page < page_sz) std::memcpy(static_cast<char*>(copy) + (at - page), &patches[i].replacement, sizeof(uint32_t));
        }
        __builtin___clear_cache(static_cast<char*>(copy), static_cast<char*>(copy) + page_sz);
        if (mprotect(copy, page_sz, PROT_READ | PROT_EXEC) != 0) {
            failed("mprotect(R-X)", page);
            ready = false;
            break;
        }
    }
    size_t placed = 0;
    for (; ready && placed < pages.size(); ++placed) {
        void* const at = reinterpret_cast<void*>(pages[placed]);
        if (mremap(copies[placed], page_sz, page_sz, MREMAP_MAYMOVE | MREMAP_FIXED, at) != at) {
            failed("mremap", pages[placed]);
            ready = false;
            break;
        }
        __builtin___clear_cache(static_cast<char*>(at), static_cast<char*>(at) + page_sz);
    }
    for (size_t i = placed; i < copies.size(); ++i) munmap(copies[i], page_sz);
    if (ready) log_applied(base, patches, count);
    return ready;
}

}  // namespace machlator::game
