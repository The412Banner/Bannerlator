#include "macho_functions.hpp"

#include <algorithm>
#include <cstring>

#include "macho_mapper.hpp"

namespace machlator::loader {

namespace {
// The bytes of a table of __LINKEDIT that stays mapped, or null when the file's numbers point elsewhere.
const uint8_t* linkedit_bytes(const ParsedImage& p, uint64_t off, uint64_t size) {
    for (const ParsedSegment& s : p.segments) {
        if (s.segname == "__LINKEDIT" && off >= s.fileoff && size <= s.filesize && off - s.fileoff <= s.filesize - size) {
            return p.slice_data() + off;
        }
    }
    return nullptr;
}
}  // namespace

std::vector<uint32_t> function_starts(const LoadedImage& img) {
    std::vector<uint32_t> out;
    const macho::LinkeditDataCommand& lc = img.parsed.function_starts;
    const uint8_t* p = lc.datasize ? linkedit_bytes(img.parsed, lc.dataoff, lc.datasize) : nullptr;
    if (!p) return out;
    const uint8_t* const end = p + lc.datasize;
    uint64_t at = 0;
    while (p < end) {
        const uint64_t delta = read_uleb128(p, end);
        if (delta == 0) break;  // the padding after the last one
        at += delta;
        if (at >= img.span_size || at > UINT32_MAX) break;
        out.push_back(static_cast<uint32_t>(at));
    }
    return out;
}

std::vector<std::pair<uint32_t, std::string>> function_names(const LoadedImage& img, const std::vector<uint32_t>& starts) {
    std::vector<std::pair<uint32_t, std::string>> out;
    const ParsedImage& p = img.parsed;
    auto add = [&](uint64_t off, std::string_view name) {
        if (off > UINT32_MAX || name.empty()) return;
        const auto o = static_cast<uint32_t>(off);
        if (std::binary_search(starts.begin(), starts.end(), o)) out.emplace_back(o, name);
    };
    if (p.has_symtab) {
        const uint8_t* table = linkedit_bytes(p, p.symtab.symoff, uint64_t{p.symtab.nsyms} * sizeof(macho::Nlist64));
        const auto* strs = reinterpret_cast<const char*>(linkedit_bytes(p, p.symtab.stroff, p.symtab.strsize));
        for (uint32_t i = 0; table && strs && i < p.symtab.nsyms; ++i) {
            macho::Nlist64 s;
            std::memcpy(&s, table + uint64_t{i} * sizeof(s), sizeof(s));
            // Defined in a section (N_SECT), not a debugger's entry (N_STAB).
            if ((s.n_type & 0xE0) != 0 || (s.n_type & 0x0E) != 0x0E || s.n_strx >= p.symtab.strsize) continue;
            if (s.n_value < p.preferred_base) continue;
            add(s.n_value - p.preferred_base, {strs + s.n_strx, strnlen(strs + s.n_strx, p.symtab.strsize - s.n_strx)});
        }
    }
    if (out.empty()) {
        p.for_each_trie_export([&](const std::string& name, uint64_t off, bool) { add(off, name); });
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first == b.first; }), out.end());
    out.shrink_to_fit();
    return out;
}

}  // namespace machlator::loader
