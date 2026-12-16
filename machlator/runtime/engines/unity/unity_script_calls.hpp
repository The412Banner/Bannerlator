// Finds native functions of Unity's player (UnityPlayer.dylib) by the name a script calls them under, e.g.
// "UnityEngine.SystemInfo::SupportsShadows". The player keeps two arrays of equal length in its data, one after the
// other: the names and the functions. The names are part of Unity's script interface, so this needs no address and no
// version table. Checked on the players of Unity 2020.3.12 and 6000.3.19 (tests/test_unity).
//
// Nothing here calls the game or touches the system: the test runs it on a player file.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <vector>

namespace machlator::engines::unity {

// The parts of the image the search reads. Addresses are those the image's own code and pointers use: the mapped ones
// in a running game.
struct PlayerImage {
    struct Range {
        uint64_t addr = 0;
        const uint8_t* bytes = nullptr;
        uint64_t size = 0;
        bool has(uint64_t a, uint64_t n) const { return a >= addr && n <= size && a - addr <= size - n; }
    };
    Range text;                // __TEXT,__text
    Range strings;             // __TEXT,__cstring
    std::vector<Range> data;   // the data segments' sections
    uint64_t (*pointer)(uint64_t stored) = nullptr;  // what a stored pointer points at (null: the value itself)

    uint64_t target(uint64_t stored) const { return pointer ? pointer(stored) : stored; }
};

namespace detail {
inline uint64_t load64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}
// Is `addr` the start of a script call's name ("Namespace.Class::Method...")?
inline bool is_call_name(const PlayerImage& img, uint64_t addr) {
    if (!img.strings.has(addr, 4)) return false;
    const auto* s = reinterpret_cast<const char*>(img.strings.bytes + (addr - img.strings.addr));
    const size_t room = static_cast<size_t>(img.strings.size - (addr - img.strings.addr));
    bool colons = false;
    for (size_t i = 0; i < room && i < 400; ++i) {
        if (s[i] == 0) return colons;
        if (s[i] < 0x20 || s[i] > 0x7e) return false;
        if (i > 0 && s[i] == ':' && s[i - 1] == ':') colons = true;
    }
    return false;
}
inline bool instr(const PlayerImage& img, uint64_t addr, uint32_t& w) {
    if ((addr & 3) != 0 || !img.text.has(addr, 4)) return false;
    std::memcpy(&w, img.text.bytes + (addr - img.text.addr), 4);
    return true;
}
inline bool is_bl(uint32_t w) { return (w & 0xFC000000u) == 0x94000000u; }
inline bool is_b(uint32_t w) { return (w & 0xFC000000u) == 0x14000000u; }
constexpr uint32_t kRet = 0xD65F03C0u;
inline uint64_t branch_target(uint64_t at, uint32_t w) {
    const int64_t off = static_cast<int64_t>(static_cast<int32_t>(w << 6) >> 6) * 4;
    return at + static_cast<uint64_t>(off);
}
}  // namespace detail

// The native function behind a script call, 0 when the player does not have it or its tables look different.
inline uint64_t find_script_call(const PlayerImage& img, std::string_view name) {
    // The name as a whole string.
    const std::string_view all(reinterpret_cast<const char*>(img.strings.bytes), static_cast<size_t>(img.strings.size));
    uint64_t str = 0;
    for (size_t at = all.find(name); at != std::string_view::npos; at = all.find(name, at + 1)) {
        if (at > 0 && all[at - 1] == 0 && at + name.size() < all.size() && all[at + name.size()] == 0) {
            str = img.strings.addr + at;
            break;
        }
    }
    if (str == 0) return 0;
    for (const PlayerImage::Range& r : img.data) {
        const uint64_t n = r.size / 8;
        auto at = [&](uint64_t i) { return img.target(detail::load64(r.bytes + i * 8)); };
        for (uint64_t i = 0; i < n; ++i) {
            if (at(i) != str) continue;
            uint64_t first = i, last = i;
            while (first > 0 && detail::is_call_name(img, at(first - 1))) --first;
            while (last + 1 < n && detail::is_call_name(img, at(last + 1))) ++last;
            const uint64_t count = last - first + 1;
            if (count < 100 || last + count >= n) continue;  // not the table (the player has thousands)
            const uint64_t fn = at(last + 1 + (i - first));
            if (!img.text.has(fn, 4) || !img.text.has(at(last + 1), 4) || !img.text.has(at(last + count), 4)) continue;
            return fn;
        }
    }
    return 0;
}

// A yes / no capability of the graphics device: a byte at `offset` of the structure `caps_fn` returns.
struct CapFlag {
    uint64_t caps_fn = 0;
    uint32_t offset = 0;
};

// Reads where a "does the GPU support X" script call takes its answer from. The call is a chain of plain calls that
// ends in  bl <caps_fn>; ldrb w0, [x0, #offset].  False for any other shape.
inline bool read_cap_flag(const PlayerImage& img, uint64_t call, CapFlag& out) {
    uint64_t f = call;
    for (int depth = 0; depth < 4 && f != 0; ++depth) {
        uint64_t next = 0;
        for (int i = 0; i < 8; ++i) {
            const uint64_t at = f + 4u * static_cast<uint64_t>(i);
            uint32_t w = 0, w2 = 0;
            if (!detail::instr(img, at, w) || w == detail::kRet) break;
            if (!detail::is_bl(w) && !detail::is_b(w)) continue;
            next = detail::branch_target(at, w);
            // ldrb w0, [x0, #imm12]
            if (detail::is_bl(w) && detail::instr(img, at + 4, w2) && (w2 & 0xFFC003FFu) == 0x39400000u) {
                // caps_fn only loads the structure's address: it may be called at any time, from any thread.
                for (int k = 0; k < 4; ++k) {
                    uint32_t c = 0;
                    if (!detail::instr(img, next + 4u * static_cast<uint64_t>(k), c)) return false;
                    if (c == detail::kRet) {
                        if (k == 0) return false;
                        out = {next, (w2 >> 10) & 0xFFFu};
                        return true;
                    }
                    const bool adrp = (c & 0x9F000000u) == 0x90000000u, adr = (c & 0x9F000000u) == 0x10000000u;
                    const bool add = (c & 0xFF800000u) == 0x91000000u, ldr = (c & 0xFFC00000u) == 0xF9400000u;
                    if (!adrp && !adr && !add && !ldr) return false;
                }
                return false;
            }
            break;
        }
        f = next;
    }
    return false;
}

}  // namespace machlator::engines::unity
