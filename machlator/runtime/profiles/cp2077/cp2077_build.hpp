#pragma once

// Every address and instruction word of this profile is written for the GOG 2.5.0 build. Another store's build of the
// same version is the same code linked in another order (Steam: K1rAQu/CyPort-Android pull request 29; Epic: the 0.3.21
// log of issue 6): functions sit elsewhere, and instructions that address something relative to themselves hold other
// values. detect() finds each place the profile uses by a signature of its code (cp2077_sites.inc, written by
// tools/cp2077_signatures.py), at() and word() translate. The GOG build passes through unchanged and nothing is searched.

#include <cstddef>
#include <cstdint>
#include <string>

namespace machlator::game::build {

// Before the first patch is written: later the words are no longer the build's own. `text_size`: bytes from the image
// base to the end of the code; `span`: the whole image.
void detect(uintptr_t image_base, size_t text_size, size_t span);

// The GOG build: nothing is translated.
bool is_gog();

// Offset in the running build of what is at `gog_off` in the GOG build. 0 when its place was not found exactly once:
// the Mach-O header is there, which no expected instruction word equals, so whatever checks before it writes refuses.
uint64_t at(uint64_t gog_off);

// The word the running build has where the GOG build has `gog_word`: its own for an instruction that addresses
// something relative to itself (the code around it is verified by the signature), `gog_word` for any other.
uint32_t word(uint64_t gog_off, uint32_t gog_word);

// The running build's word at `gog_off` is the one that corresponds to `gog_word`.
bool word_is(uint64_t gog_off, uint32_t gog_word);

// "26 of 26 code places found" and the names of those that were not, for the log.
std::string summary();

}  // namespace machlator::game::build
