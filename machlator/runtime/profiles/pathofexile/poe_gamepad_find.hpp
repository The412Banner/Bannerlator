#pragma once

// Where Path of Exile for macOS keeps its controller support. The Mac program holds all of
// it - the settings, the interface for a controller, the skills on its buttons - but its Mac build is compiled with a
// device driver that has no devices and with "a controller can be chosen" answered no. Both places are found by their code
// (game/code_signature.hpp), so an update of the game that leaves them alone changes nothing here, and one that does not
// leaves the game as it is.
//
// Header only, nothing here touches the system or runs the game's code: the PC test (tests/test_loader/
// run_poe_gamepad_test.py) runs it on the player's copy of the program.

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include "../../game/code_signature.hpp"

namespace machlator::profiles::pathofexile {

// The image as its own code addresses it: mapped addresses in a running game, link addresses in the test.
struct Program {
    uint64_t text_at = 0;            // __TEXT,__text
    const uint32_t* text = nullptr;
    size_t text_words = 0;
    // The pointer stored at an address of the image; 0 when there is none.
    uint64_t (*pointer)(void* ctx, uint64_t at) = nullptr;
    // The UTF-32 text (the Mac's wchar_t) at an address of the image, at most `n` characters.
    std::u32string (*wide)(void* ctx, uint64_t at, size_t n) = nullptr;
    void* ctx = nullptr;
};

// The driver's virtual methods that are replaced, as places in its table.
enum DriverSlot : uint32_t { kDevices = 9, kConnected = 10, kType = 11, kState = 12 };

struct CodeWrite {
    uint64_t at = 0;
    uint32_t expected = 0;
    uint32_t replacement = 0;
};

struct Places {
    std::string missing;             // what was not found; empty = everything below is set
    uint64_t driver_table = 0;       // address of the driver's virtual methods
    uint64_t allocate = 0;           // the game's allocator: (tag, bytes, alignment, 0, 1)
    uint32_t allocate_tag = 0;       // what the game allocates its driver under
    std::array<CodeWrite, 8> code{};
};

namespace detail {

enum { kModes, kManager, kDriver, kPieceCount };

// Offsets in words from the start of each piece.
constexpr size_t kModesConfigKey = 14;      // adrp + add: L"user_input_mode"
constexpr size_t kModesGamepadText = 60;    // adrp + add: L"gamepad"
constexpr size_t kModesReturn = 88;         // `mov w0, #1` at the end of the path that frees the long text
constexpr size_t kModesAnswer = 100;        // IsInputModeAvailable: cmp w0, #1; cset w0, eq; ret
constexpr size_t kManagerAllocate = 21;     // bl allocate(0x6a, 0x108, 0x10, 0, 1)
constexpr size_t kManagerTag = 16;          // mov w0, #tag
constexpr size_t kManagerDriverTable = 36;  // adrp + add: the driver's table
constexpr size_t kDriverDevices = 76;       // stp xzr, xzr, [x8]; str xzr, [x8, #0x10]; ret
constexpr size_t kDriverConnected = 79;     // mov w0, #0; ret
constexpr size_t kDriverType = 81;          // mov x0, #0; ret
constexpr size_t kDriverState = 83;         // strb wzr, [x8]; strb wzr, [x8, #0x1c]; ret

// Written down by `run_poe_gamepad_test.py --print` from the program of 2026-12-14.
constexpr game::code::Piece kPieces[kPieceCount] = {
    {"input modes", 103, 47, 0x52800242u, 0x3b660cc52e581952ull},
    {"controller manager", 46, 17, 0x52802101u, 0x74ee7d226979515aull},
    {"controller driver", 90, 14, 0xF9402521u, 0xfdbcebd4e762770cull},
};

}  // namespace detail

inline Places find_places(const Program& p) {
    using namespace detail;
    namespace code = game::code;
    Places out;
    code::Found found[kPieceCount];
    code::find(p.text, p.text_words, kPieces, found);
    for (size_t k = 0; k < kPieceCount; ++k) {
        if (found[k].once()) continue;
        out.missing += (out.missing.empty() ? "" : ", ") + std::string(kPieces[k].name) + " (" +
                       std::to_string(found[k].matches) + " matches)";
    }
    if (!out.missing.empty()) return out;

    const auto at = [&](size_t piece, size_t word) { return p.text_at + 4 * (found[piece].at + word); };
    const auto word = [&](size_t piece, size_t w) { return p.text[found[piece].at + w]; };
    const auto page = [&](size_t piece, size_t w) {
        return code::page_address(p.text, found[piece].at + w, at(piece, w));
    };
    // The hash leaves out what the addresses point at: read it.
    if (p.wide(p.ctx, page(kModes, kModesConfigKey), 16) != U"user_input_mode" ||
        p.wide(p.ctx, page(kModes, kModesGamepadText), 8) != U"gamepad") {
        out.missing = "the names of the input modes";
        return out;
    }
    out.driver_table = page(kManager, kManagerDriverTable);
    const uint64_t devices = p.pointer(p.ctx, out.driver_table + 8 * kDevices);
    if (devices != at(kDriver, kDriverDevices) ||
        p.pointer(p.ctx, out.driver_table + 8 * kConnected) != at(kDriver, kDriverConnected) ||
        p.pointer(p.ctx, out.driver_table + 8 * kType) != at(kDriver, kDriverType) ||
        p.pointer(p.ctx, out.driver_table + 8 * kState) != at(kDriver, kDriverState)) {
        out.missing = "the driver's methods in their table";
        return out;
    }
    out.allocate = code::branch_target(word(kManager, kManagerAllocate), at(kManager, kManagerAllocate));
    out.allocate_tag = word(kManager, kManagerTag) >> 5 & 0xFFFFu;

    // "Can this input mode be chosen": yes for 1 (mouse and keyboard) and for 2 (controller), no for 0 (none) and 3
    // (touch); the bits of the mode as a Gray code, the lowest one counts.
    //     eor w0, w0, w0, lsr #1 ; and w0, w0, #1 ; ret
    out.code[0] = {at(kModes, kModesAnswer), 0x7100041Fu, 0x4A400400u};
    out.code[1] = {at(kModes, kModesAnswer + 1), 0x1A9F17E0u, 0x12000000u};
    out.code[2] = {at(kModes, kModesAnswer + 2), 0xD65F03C0u, 0xD65F03C0u};
    // The mode the settings name is compared with every name and then answered as 1 all the same. The end of the path
    // that a long name takes has room for the missing answer, 2 when the name has the 7 letters of "gamepad" (the other
    // names have 4, 5 and 18), and goes on through the other path's end.
    //     ldr w8, [sp, #0x10] ; cmp w8, #7 ; cset w0, eq ; add w0, w0, #1 ; b <ldp x29, x30 ...>
    constexpr uint32_t kOld[5] = {0x52800020u, 0xA9437BFDu, 0xA9424FF4u, 0x910103FFu, 0xD65F03C0u};
    constexpr uint32_t kNew[5] = {0xB94013E8u, 0x71001D1Fu, 0x1A9F17E0u, 0x11000400u, 0x17FFFFF6u};
    for (size_t i = 0; i < 5; ++i) out.code[3 + i] = {at(kModes, kModesReturn + i), kOld[i], kNew[i]};
    for (const CodeWrite& w : out.code) {
        const uint32_t now = p.text[(w.at - p.text_at) / 4];
        if (now != w.expected) {
            out.missing = "the words to change";
            return out;
        }
    }
    return out;
}

}  // namespace machlator::profiles::pathofexile
