#pragma once

// Verified instruction patches of a guest image: a word is written only where the expected word is found. Used by the
// core's CPU compatibility patches (cpu_compat.cpp) and by game profiles.

#include <cstddef>
#include <cstdint>
#include <string>

namespace machlator::game {

struct VerifiedInsnPatch {
    const char* name;
    uint64_t vm_off;       // offset from the image base
    uint32_t expected;
    uint32_t replacement;
};

// Writes one group of verified instruction words, whole or not at all: every word is compared first, then every
// page the group touches is made writable before the first word changes, so a refused mprotect leaves the code as
// it was instead of half-patched. Every mismatch and every mprotect failure is logged.
bool apply_patch_group(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group);

// The same while the program runs: other threads may be executing the very pages, so none of them may stop being
// executable for a moment, as above. Each page is copied, the copy is changed and then put in the place of the original in
// one step of the kernel (mremap); a thread that comes to the page meanwhile waits for it. The program's code lies in
// anonymous memory (macho_mapper.cpp), so a copy is as good as the original.
bool apply_patch_group_live(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group);

// mkdir -p.
void ensure_dir(const std::string& path);

}  // namespace machlator::game
