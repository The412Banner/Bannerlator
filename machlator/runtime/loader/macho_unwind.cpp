#include "macho_unwind.hpp"

#include <cstring>
#include <mutex>
#include <vector>

#include "../core/logger.hpp"

// LLVM libunwind (linked into this library with libc++abi): registration of frame information that no loaded ELF
// module describes.
extern "C" void __unw_add_dynamic_eh_frame_section(uintptr_t eh_frame_start);
extern "C" void __unw_add_dynamic_fde(uintptr_t fde);

namespace machlator::loader {
namespace {

constexpr const char* kTag = "MLR_UNW";

// Darwin compact unwind, arm64 (mach-o/compact_unwind_encoding.h).
constexpr uint32_t kModeMask = 0x0F000000u;
constexpr uint32_t kModeFrameless = 0x02000000u;  // CFA = sp + size, return address in lr
constexpr uint32_t kModeDwarf = 0x03000000u;      // described by an FDE in __eh_frame
constexpr uint32_t kModeFrame = 0x04000000u;      // fp / lr pair on the stack, CFA = fp + 16
constexpr uint32_t kHasLsda = 0x40000000u;
constexpr uint32_t kPersonalityShift = 28;
constexpr uint32_t kPersonalityMask = 0x3u;

struct Func {
    uint32_t off;   // from the image's Mach-O header
    uint32_t enc;
    uint32_t lsda;  // 0 = none
};

struct Reader {
    const uint8_t* p;
    size_t n;
    bool ok(uint64_t off, uint64_t len) const { return off + len <= n; }
    uint32_t u32(uint64_t off) const {
        uint32_t v = 0;
        if (ok(off, 4)) std::memcpy(&v, p + off, 4);
        return v;
    }
    uint16_t u16(uint64_t off) const {
        uint16_t v = 0;
        if (ok(off, 2)) std::memcpy(&v, p + off, 2);
        return v;
    }
};

struct Out {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u32(uint32_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); }
    void u64(uint64_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8); }
    void uleb(uint64_t v) {
        do {
            uint8_t byte = v & 0x7Fu;
            v >>= 7;
            if (v) byte |= 0x80u;
            u8(byte);
        } while (v);
    }
    void pad4() {
        while (b.size() & 3u) u8(0x00);  // DW_CFA_nop
    }
    void patch32(size_t pos, uint32_t v) { std::memcpy(b.data() + pos, &v, 4); }
};

// Every function entry of __unwind_info, in address order, with its encoding and LSDA.
bool read_compact_table(Reader ui, std::vector<Func>& funcs, std::vector<uint32_t>& personality_got, uint32_t& end_off) {
    if (!ui.ok(0, 28) || ui.u32(0) != 1) return false;
    const uint32_t common_off = ui.u32(4), common_cnt = ui.u32(8);
    const uint32_t pers_off = ui.u32(12), pers_cnt = ui.u32(16);
    const uint32_t index_off = ui.u32(20), index_cnt = ui.u32(24);
    if (index_cnt < 2 || !ui.ok(common_off, uint64_t{common_cnt} * 4) || !ui.ok(pers_off, uint64_t{pers_cnt} * 4) ||
        !ui.ok(index_off, uint64_t{index_cnt} * 12)) {
        return false;
    }
    for (uint32_t k = 0; k < pers_cnt && k < 3; ++k) personality_got.push_back(ui.u32(pers_off + k * 4));
    end_off = ui.u32(index_off + (index_cnt - 1) * 12);  // the last index entry only marks the end

    for (uint32_t i = 0; i + 1 < index_cnt; ++i) {
        const uint64_t ie = index_off + uint64_t{i} * 12;
        const uint32_t page_fn_base = ui.u32(ie), page_off = ui.u32(ie + 4), lsda_off = ui.u32(ie + 8);
        const uint32_t lsda_end = ui.u32(ie + 12 + 8);
        if (page_off == 0 || !ui.ok(page_off, 8)) continue;
        const uint32_t lsda_cnt = (lsda_end > lsda_off && ui.ok(lsda_off, lsda_end - lsda_off)) ? (lsda_end - lsda_off) / 8 : 0;
        uint32_t lsda_cur = 0;

        const uint32_t kind = ui.u32(page_off);
        const uint32_t entry_off = page_off + ui.u16(page_off + 4);
        const uint32_t entry_cnt = ui.u16(page_off + 6);
        uint32_t enc_off = 0, enc_cnt = 0;
        if (kind == 2) {  // regular: { function offset, encoding }
            if (!ui.ok(entry_off, uint64_t{entry_cnt} * 8)) continue;
        } else if (kind == 3) {  // compressed: 24-bit offset from the page's first function, 8-bit encoding index
            enc_off = page_off + ui.u16(page_off + 8);
            enc_cnt = ui.u16(page_off + 10);
            if (!ui.ok(entry_off, uint64_t{entry_cnt} * 4) || !ui.ok(enc_off, uint64_t{enc_cnt} * 4)) continue;
        } else {
            continue;
        }
        for (uint32_t j = 0; j < entry_cnt; ++j) {
            Func f{};
            if (kind == 2) {
                f.off = ui.u32(entry_off + j * 8);
                f.enc = ui.u32(entry_off + j * 8 + 4);
            } else {
                const uint32_t w = ui.u32(entry_off + j * 4);
                f.off = page_fn_base + (w & 0x00FFFFFFu);
                const uint32_t idx = w >> 24;
                f.enc = idx < common_cnt ? ui.u32(common_off + idx * 4)
                                         : (idx - common_cnt < enc_cnt ? ui.u32(enc_off + (idx - common_cnt) * 4) : 0u);
            }
            while (lsda_cur < lsda_cnt && ui.u32(lsda_off + lsda_cur * 8) < f.off) ++lsda_cur;
            if (lsda_cur < lsda_cnt && ui.u32(lsda_off + lsda_cur * 8) == f.off) f.lsda = ui.u32(lsda_off + lsda_cur * 8 + 4);
            funcs.push_back(f);
        }
    }
    return !funcs.empty();
}

// Frame information lives as long as the process: images are never unmapped while it runs.
std::mutex g_tables_mtx;
std::vector<std::vector<uint8_t>*> g_tables;

}  // namespace

void register_image_unwind(const LoadedImage& img) {
    const char* name = img.parsed.path.c_str();
    if (const char* slash = std::strrchr(name, '/')) name = slash + 1;
    const uintptr_t span_end = img.span_start + img.span_size;
    auto host = [&](uint64_t vmaddr, uint64_t size) -> const uint8_t* {
        const uintptr_t a = img.span_start + static_cast<uintptr_t>(vmaddr - img.min_vm);
        return (vmaddr >= img.min_vm && a + size <= span_end) ? reinterpret_cast<const uint8_t*>(a) : nullptr;
    };

    size_t compact_entries = 0, synthesized = 0, dwarf_mode = 0, native = 0, bytes = 0, lsda_dropped = 0;
    uint32_t first_dropped_off = 0;
    const char* first_dropped_why = "";

    const ParsedSection* us = img.parsed.find_section("__TEXT", "__unwind_info");
    const uint8_t* ui = us ? host(us->addr, us->size) : nullptr;
    std::vector<Func> funcs;
    std::vector<uint32_t> pers_got;
    uint32_t end_off = 0;
    if (ui && read_compact_table(Reader{ui, static_cast<size_t>(us->size)}, funcs, pers_got, end_off)) {
        compact_entries = funcs.size();
        // Personality routines: the image's GOT slots, already bound by the loader.
        std::vector<uintptr_t> pers;
        for (uint32_t got : pers_got) {
            uintptr_t fn = 0;
            if (img.base + got + sizeof(fn) <= span_end) std::memcpy(&fn, reinterpret_cast<void*>(img.base + got), sizeof(fn));
            pers.push_back(fn);
        }
        // CIE group of a function: 0 = no language data, k = uses personality k (1-based) and has an LSDA;
        // UINT32_MAX = nothing to synthesize (no unwind information, or described by __eh_frame).
        auto group_of = [&](size_t i) -> uint32_t {
            const Func& f = funcs[i];
            const uint32_t mode = f.enc & kModeMask;
            const uint32_t next = i + 1 < funcs.size() ? funcs[i + 1].off : end_off;
            if ((mode != kModeFrameless && mode != kModeFrame) || next <= f.off) return UINT32_MAX;
            const uint32_t p = (f.enc >> kPersonalityShift) & kPersonalityMask;
            const bool lsda = (f.enc & kHasLsda) && f.lsda != 0 && p >= 1 && p <= pers.size() && pers[p - 1] != 0;
            return lsda ? p : 0u;
        };
        // Functions whose encoding says "has an LSDA" but that get none: no LSDA in the index, no personality index,
        // or an unbound personality slot. Exceptions then pass through them without running their cleanups or
        // catch clauses (std::terminate at worst), so they are counted and the first one is named.
        for (size_t i = 0; i < funcs.size(); ++i) {
            const Func& f = funcs[i];
            if (!(f.enc & kHasLsda) || group_of(i) != 0) continue;
            if (lsda_dropped++ == 0) {
                const uint32_t p = (f.enc >> kPersonalityShift) & kPersonalityMask;
                first_dropped_off = f.off;
                first_dropped_why = f.lsda == 0                    ? "no LSDA in the index"
                                    : (p < 1 || p > pers.size())   ? "no personality"
                                                                   : "personality slot not bound";
            }
        }
        auto* table = new std::vector<uint8_t>();
        Out out;
        out.b.reserve(funcs.size() * 48 + 256);
        // libunwind's section walk checks every FDE against the CIE it parsed last, so each group's FDEs follow
        // their CIE directly.
        for (uint32_t group = 0; group <= pers.size(); ++group) {
            bool any = false;
            for (size_t i = 0; i < funcs.size() && !any; ++i) any = group_of(i) == group;
            if (!any) continue;

            const size_t cie = out.b.size();
            out.u32(0);                      // length, patched below
            out.u32(0);                      // CIE id
            out.u8(1);                       // version
            if (group == 0) {
                out.b.insert(out.b.end(), {'z', 'R', 0});
            } else {
                out.b.insert(out.b.end(), {'z', 'P', 'L', 'R', 0});
            }
            out.u8(1);                       // code alignment factor
            out.u8(0x78);                    // data alignment factor -8
            out.u8(30);                      // return address register: lr
            if (group == 0) {
                out.u8(1);                   // augmentation data: R
                out.u8(0x00);                // FDE addresses are absolute pointers
            } else {
                out.u8(11);                  // augmentation data: P (1 + 8), L, R
                out.u8(0x00);
                out.u64(pers[group - 1]);
                out.u8(0x00);                // LSDA pointer: absolute
                out.u8(0x00);
            }
            out.pad4();
            out.patch32(cie, static_cast<uint32_t>(out.b.size() - (cie + 4)));

            for (size_t i = 0; i < funcs.size(); ++i) {
                if (group_of(i) != group) continue;
                const Func& f = funcs[i];
                const uint32_t next = i + 1 < funcs.size() ? funcs[i + 1].off : end_off;
                const size_t fde = out.b.size();
                out.u32(0);                  // length, patched below
                out.u32(static_cast<uint32_t>(out.b.size() - cie));
                out.u64(img.base + f.off);
                out.u64(next - f.off);
                if (group == 0) {
                    out.u8(0);
                } else {
                    out.u8(8);
                    out.u64(img.base + f.lsda);
                }
                uint32_t slot = 0;           // saved registers go down from the CFA in 8-byte slots
                if ((f.enc & kModeMask) == kModeFrame) {
                    out.b.insert(out.b.end(), {0x0c, 29, 16});              // DW_CFA_def_cfa fp, 16
                    out.b.insert(out.b.end(), {0x80 | 30, 1, 0x80 | 29, 2});  // lr at CFA-8, fp at CFA-16
                    slot = 2;
                } else {
                    out.u8(0x0c);            // DW_CFA_def_cfa sp, stack size
                    out.u8(31);
                    out.uleb(((f.enc >> 12) & 0xFFFu) * 16u);
                }
                for (uint32_t pair = 0; pair < 5; ++pair) {  // x19/x20 .. x27/x28
                    if (!(f.enc & (1u << pair))) continue;
                    out.u8(static_cast<uint8_t>(0x80 | (19 + 2 * pair)));
                    out.uleb(++slot);
                    out.u8(static_cast<uint8_t>(0x80 | (20 + 2 * pair)));
                    out.uleb(++slot);
                }
                for (uint32_t pair = 0; pair < 4; ++pair) {  // d8/d9 .. d14/d15 (DWARF registers 72..79)
                    if (!(f.enc & (0x100u << pair))) continue;
                    out.u8(0x05);            // DW_CFA_offset_extended
                    out.uleb(72 + 2 * pair);
                    out.uleb(++slot);
                    out.u8(0x05);
                    out.uleb(73 + 2 * pair);
                    out.uleb(++slot);
                }
                out.pad4();
                out.patch32(fde, static_cast<uint32_t>(out.b.size() - (fde + 4)));
                ++synthesized;
            }
        }
        for (const Func& f : funcs) dwarf_mode += (f.enc & kModeMask) == kModeDwarf;
        // End mark: libunwind's walk does not stop at a zero length (its CIE parser accepts it without advancing),
        // so the table ends with a record that is neither a valid FDE nor a valid CIE.
        out.u32(4);
        out.u32(4);
        if (synthesized) {
            *table = std::move(out.b);
            bytes = table->size();
            {
                std::lock_guard lock(g_tables_mtx);
                g_tables.push_back(table);
            }
            __unw_add_dynamic_eh_frame_section(reinterpret_cast<uintptr_t>(table->data()));
        } else {
            delete table;
        }
    }

    // Functions the compact table hands to DWARF, and images that only have __eh_frame.
    if (const ParsedSection* es = img.parsed.find_section("__TEXT", "__eh_frame")) {
        if (const uint8_t* eh = host(es->addr, es->size)) {
            for (uint64_t off = 0; off + 8 <= es->size;) {
                uint32_t len = 0, id = 0;
                std::memcpy(&len, eh + off, 4);
                if (len == 0 || len == 0xFFFFFFFFu || off + 4 + len > es->size) break;
                std::memcpy(&id, eh + off + 4, 4);
                if (id != 0) {  // an FDE (a CIE has id 0)
                    __unw_add_dynamic_fde(reinterpret_cast<uintptr_t>(eh + off));
                    ++native;
                }
                off += 4 + uint64_t{len};
            }
        }
    }
    MLR_LOGI(kTag, "Unwind tables for %s: %zu compact entries -> %zu frame descriptions (%zu KiB), %zu left to "
             "__eh_frame, %zu __eh_frame entries registered, %zu language-data (LSDA) entries dropped", name,
             compact_entries, synthesized, bytes / 1024, dwarf_mode, native, lsda_dropped);
    if (lsda_dropped > 0) {
        MLR_LOGW(kTag, "Unwind tables for %s: %zu functions lose their exception tables (first at image offset 0x%x: "
                 "%s); a C++ exception passing through them skips their cleanups and catch clauses", name,
                 lsda_dropped, first_dropped_off, first_dropped_why);
    }
}

}  // namespace machlator::loader
