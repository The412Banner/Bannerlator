#pragma once

// Finds known pieces of a game's arm64 code in whatever build of it is installed. A game that is updated often keeps most
// of its source, so the same function is there again at another place: same instructions, other distances. A piece is
// therefore known by a hash over its words without what depends on the place: the distance of ADR / ADRP / B / BL and the
// low 12 bits that an ADD or a load puts on an ADRP's page. Everything else has to be the same: registers, constants,
// offsets inside structures. A piece counts only when it is there exactly once.
//
// Header only and free of the system, for the PC tests (tests/test_loader).

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace machlator::game::code {

constexpr bool is_adr(uint32_t w) { return (w & 0x1F000000u) == 0x10000000u; }       // ADR and ADRP
constexpr bool is_branch(uint32_t w) { return (w & 0x7C000000u) == 0x14000000u; }    // B and BL
constexpr bool is_add_imm(uint32_t w) { return (w & 0xFF800000u) == 0x91000000u; }   // ADD Xd, Xn, #imm
constexpr bool is_mem_imm(uint32_t w) { return (w & 0x3B000000u) == 0x39000000u; }   // load / store, unsigned offset

// Walks over the words of a piece from its first one and says what of each counts.
class Normaliser {
public:
    constexpr uint32_t next(uint32_t w) {
        const uint32_t rd = w & 31u, rn = (w >> 5) & 31u;
        if (is_adr(w)) {
            pages_ |= 1u << rd;
            return w & 0x9F00001Fu;
        }
        if (is_branch(w)) return w & 0xFC000000u;
        const bool add = is_add_imm(w), mem = is_mem_imm(w);
        if (!add && !mem) return w;
        const bool on_page = (pages_ >> rn & 1u) != 0;
        // The register holds no page any more once the sum or the loaded value is in it (a store changes none).
        const bool general = (w >> 26 & 1u) == 0, load = (w >> 22 & 3u) != 0;
        if (add || (general && load)) pages_ &= ~(1u << rd);
        return on_page ? w & 0xFFC003FFu : w;
    }

private:
    uint32_t pages_ = 0;  // registers that hold an ADRP's page
};

constexpr uint64_t hash(const uint32_t* words, size_t count) {
    uint64_t h = 0xcbf29ce484222325ULL;  // FNV-1a over whole words
    Normaliser n;
    for (size_t i = 0; i < count; ++i) h = (h ^ n.next(words[i])) * 0x100000001b3ULL;
    return h;
}

struct Piece {
    const char* name;
    uint32_t words;
    uint32_t anchor;       // index of a word that is rare and does not depend on the place
    uint32_t anchor_word;
    uint64_t hash;         // hash() of the whole piece
};

struct Found {
    uint32_t matches = 0;
    size_t at = 0;  // index of the first match's first word
    bool once() const { return matches == 1; }
};

// All pieces in one pass over the code.
template <size_t N>
void find(const uint32_t* text, size_t count, const Piece (&pieces)[N], Found (&found)[N]) {
    for (size_t k = 0; k < N; ++k) found[k] = Found{};
    for (size_t i = 0; i < count; ++i) {
        const uint32_t w = text[i];
        for (size_t k = 0; k < N; ++k) {
            const Piece& p = pieces[k];
            if (w != p.anchor_word || i < p.anchor || i - p.anchor + p.words > count) continue;
            const size_t first = i - p.anchor;
            if (hash(text + first, p.words) != p.hash) continue;
            if (++found[k].matches == 1) found[k].at = first;
        }
    }
}

// The address that the ADRP at words[i] and the ADD after it form; `pc` = the ADRP's own address. 0: no such pair.
inline uint64_t page_address(const uint32_t* words, size_t i, uint64_t pc) {
    const uint32_t adrp = words[i], add = words[i + 1];
    if ((adrp & 0x9F000000u) != 0x90000000u || !is_add_imm(add) || (add >> 22 & 1u) != 0) return 0;
    if ((add >> 5 & 31u) != (adrp & 31u)) return 0;
    const uint64_t imm = static_cast<uint64_t>(adrp >> 5 & 0x7FFFFu) << 2 | (adrp >> 29 & 3u);
    const int64_t pages = static_cast<int64_t>(imm << 43) >> 43;  // 21 bits, signed
    return (pc & ~0xFFFULL) + static_cast<uint64_t>(pages * 4096) + (add >> 10 & 0xFFFu);
}

// Where the B / BL `w` at `pc` goes; 0: not one.
constexpr uint64_t branch_target(uint32_t w, uint64_t pc) {
    if (!is_branch(w)) return 0;
    const int64_t words = static_cast<int64_t>(static_cast<uint64_t>(w & 0x3FFFFFFu) << 38) >> 38;
    return pc + static_cast<uint64_t>(words * 4);
}

}  // namespace machlator::game::code
