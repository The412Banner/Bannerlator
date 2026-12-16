#include "cp2077_build.hpp"

#include <array>
#include <bitset>
#include <vector>

namespace machlator::game::build {
namespace {

// What a word keeps in the signature (tools/cp2077_signatures.py, masks_of).
constexpr uint32_t kMask[4] = {
    0xFFFFFFFFu,  // 0: everything
    0x9F00001Fu,  // 1: ADR / ADRP without the distance
    0xFC000000u,  // 2: B / BL without the distance
    0xFFC003FFu,  // 3: ADD / LDR / STR on a page address without the 12-bit offset
};

struct Relative {
    uint32_t index;
    uint32_t kind;
};
struct Block {
    const char* name;
    uint64_t gog_off;
    uint32_t words;
    uint32_t anchor;       // index of a word that is rare in the game's code
    uint32_t anchor_word;
    uint64_t hash;         // FNV-1a over the kept bits of every word
    Relative relative[16];  // unused entries: kind 0
};
constexpr Block kBlocks[] = {
#include "cp2077_sites.inc"
};
constexpr size_t kBlockCount = sizeof(kBlocks) / sizeof(kBlocks[0]);

// Data the profile reads, each addressed by an ADRP of a block and the ADD or 64-bit LDR after it.
struct Global {
    uint64_t gog_off;
    uint64_t gog_adrp;
};
constexpr Global kGlobals[] = {
    {0x077a6a08, 0x012c3f60},  // GOT slot of the global that holds the config system
    {0x09d239a8, 0x0458c6b4},  // the renderer
    {0x09a281a8, 0x03a73618},  // the device pointer the frame generation accessor reads
};
constexpr size_t kGlobalCount = sizeof(kGlobals) / sizeof(kGlobals[0]);

// The first words of the config variable base constructor: nothing patches it.
constexpr uint64_t kGogCtor = 0x012be4a4;
constexpr uint32_t kGogCtorWords[7] = {0xd0032de8u, 0x91066108u, 0xa9000808u, 0xa901fc1fu,
                                       0xf9000801u, 0x3900a003u, 0xd65f03c0u};

uintptr_t g_base = 0;
bool g_gog = true;
std::array<uint64_t, kBlockCount> g_found{};                // offset in the running build, 0 = not found
std::array<uint32_t, kBlockCount> g_matches{};
std::array<std::vector<uint32_t>, kBlockCount> g_words;     // the block's words before any patch
std::array<uint64_t, kGlobalCount> g_globals{};

uint32_t read(uint64_t off) { return *reinterpret_cast<const uint32_t*>(g_base + off); }

uint32_t mask_at(const Block& b, uint32_t index) {
    for (const Relative& r : b.relative) {
        if (r.kind != 0 && r.index == index) return kMask[r.kind];
    }
    return kMask[0];
}

bool matches(const Block& b, const uint32_t* w) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t i = 0; i < b.words; ++i) h = (h ^ (w[i] & mask_at(b, i))) * 0x100000001b3ULL;
    return h == b.hash;
}

// The address an ADRP at `off` and the ADD / LDR (64-bit) right after it form, as an image offset; 0 = not such a pair.
uint64_t page_address(uint64_t off, size_t span) {
    const uint32_t adrp = read(off), next = read(off + 4);
    if ((adrp & 0x9f000000u) != 0x90000000u || ((next >> 5) & 31u) != (adrp & 31u)) return 0;
    const uint64_t imm = (static_cast<uint64_t>((adrp >> 5) & 0x7ffffu) << 2) | ((adrp >> 29) & 3u);
    const int64_t pages = static_cast<int64_t>(imm << 43) >> 43;  // 21 bits, signed
    uint64_t low = (next >> 10) & 0xfffu;
    if ((next & 0xffc00000u) == 0xf9400000u) low *= 8;
    else if ((next & 0xffc00000u) != 0x91000000u) return 0;
    // The image is mapped at a page boundary like its link address, so offsets can stand for addresses.
    const uint64_t target = (off & ~0xfffULL) + static_cast<uint64_t>(pages * 4096) + low;
    return span >= 8 && target <= span - 8 ? target : 0;
}

}  // namespace

void detect(uintptr_t image_base, size_t text_size, size_t span) {
    g_base = image_base;
    g_gog = text_size >= kGogCtor + sizeof(kGogCtorWords);
    for (size_t i = 0; g_gog && i < 7; ++i) g_gog = read(kGogCtor + 4 * i) == kGogCtorWords[i];
    if (g_gog) return;

    g_found.fill(0);
    g_matches.fill(0);
    g_globals.fill(0);
    // One pass over the code: a small filter on the anchor words, then the block's hash.
    const auto slot = [](uint32_t w) { return (w * 0x9e3779b1u) >> 16; };
    static std::bitset<65536> filter;
    filter.reset();
    for (const Block& b : kBlocks) filter.set(slot(b.anchor_word));
    const auto* text = reinterpret_cast<const uint32_t*>(image_base);
    const size_t count = text_size / 4;
    for (size_t i = 0; i < count; ++i) {
        const uint32_t w = text[i];
        if (!filter.test(slot(w))) continue;
        for (size_t k = 0; k < kBlockCount; ++k) {
            const Block& b = kBlocks[k];
            if (w != b.anchor_word || i < b.anchor || i - b.anchor + b.words > count) continue;
            const uint32_t* first = text + (i - b.anchor);
            if (!matches(b, first)) continue;
            if (++g_matches[k] == 1) {
                g_found[k] = static_cast<uint64_t>(i - b.anchor) * 4;
                g_words[k].assign(first, first + b.words);
            }
        }
    }
    for (size_t k = 0; k < kBlockCount; ++k) {
        if (g_matches[k] != 1) g_found[k] = 0;
    }
    for (size_t k = 0; k < kGlobalCount; ++k) {
        if (const uint64_t adrp = at(kGlobals[k].gog_adrp)) g_globals[k] = page_address(adrp, span);
    }
}

bool is_gog() { return g_gog; }

uint64_t at(uint64_t gog_off) {
    if (g_gog) return gog_off;
    for (size_t k = 0; k < kBlockCount; ++k) {
        const Block& b = kBlocks[k];
        if (gog_off >= b.gog_off && gog_off < b.gog_off + 4ull * b.words) {
            return g_found[k] ? g_found[k] + (gog_off - b.gog_off) : 0;
        }
    }
    for (size_t k = 0; k < kGlobalCount; ++k) {
        if (kGlobals[k].gog_off == gog_off) return g_globals[k];
    }
    return 0;
}

uint32_t word(uint64_t gog_off, uint32_t gog_word) {
    if (g_gog) return gog_word;
    for (size_t k = 0; k < kBlockCount; ++k) {
        const Block& b = kBlocks[k];
        if (gog_off < b.gog_off || gog_off >= b.gog_off + 4ull * b.words || !g_found[k]) continue;
        const auto index = static_cast<uint32_t>((gog_off - b.gog_off) / 4);
        const uint32_t mask = mask_at(b, index);
        const uint32_t own = g_words[k][index];
        return mask != kMask[0] && (own & mask) == (gog_word & mask) ? own : gog_word;
    }
    return gog_word;
}

bool word_is(uint64_t gog_off, uint32_t gog_word) { return read(at(gog_off)) == word(gog_off, gog_word); }

std::string summary() {
    size_t found = 0;
    std::string missing;
    for (size_t k = 0; k < kBlockCount; ++k) {
        if (g_found[k]) {
            ++found;
            continue;
        }
        missing += (missing.empty() ? "" : ", ") + std::string(kBlocks[k].name) + " (" + std::to_string(g_matches[k]) + " matches)";
    }
    std::string out = std::to_string(found) + " of " + std::to_string(kBlockCount) + " code places found";
    if (!missing.empty()) out += "; not found: " + missing;
    return out;
}

}  // namespace machlator::game::build
