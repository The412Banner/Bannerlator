#include "macho_mapper.hpp"
#include "macho_unwind.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <unordered_set>

#include "../core/controller_use.hpp"
#include "../core/logger.hpp"

namespace machlator::loader {
namespace {

constexpr const char* kTag = "MLR_MAP";

uintptr_t align_down(uintptr_t v, size_t a) {
    return v & ~(static_cast<uintptr_t>(a) - 1);
}

uintptr_t align_up(uintptr_t v, size_t a) {
    return (v + a - 1) & ~(static_cast<uintptr_t>(a) - 1);
}

int to_posix_prot(uint32_t mach_prot) {
    int p = 0;
    if (mach_prot & macho::kVmProtRead) p |= PROT_READ;
    if (mach_prot & macho::kVmProtWrite) p |= PROT_WRITE;
    if (mach_prot & macho::kVmProtExecute) p |= PROT_EXEC;
    return p;
}

std::string read_cstr_safe(const uint8_t* base, size_t max_len, uint32_t off) {
    if (off >= max_len) return "";
    const char* s = reinterpret_cast<const char*>(base + off);
    size_t len = 0;
    while (off + len < max_len && s[len] != '\0') {
        ++len;
    }
    return std::string(s, len);
}

// The names an image calls through its __stubs (S_SYMBOL_STUBS) or lazy pointers (S_LAZY_SYMBOL_POINTERS), from the
// indirect symbol table: those are functions. A bound name outside this set is only ever loaded as an address (__got,
// __const, __cfstring, __objc_data ...): data, or a function used as a pointer (see ImportUse).
class ImportUses {
public:
    explicit ImportUses(const ParsedImage& p) {
        if (!p.has_symtab || !p.has_dysymtab || p.dysymtab.nindirectsyms == 0) return;
        const uint64_t ind_end = uint64_t{p.dysymtab.indirectsymoff} + uint64_t{4} * p.dysymtab.nindirectsyms;
        if (ind_end > p.slice_size || uint64_t{p.symtab.symoff} + uint64_t{16} * p.symtab.nsyms > p.slice_size ||
            uint64_t{p.symtab.stroff} + p.symtab.strsize > p.slice_size) {
            return;
        }
        const uint8_t* slice = p.slice_data();
        const auto* ind = reinterpret_cast<const uint32_t*>(slice + p.dysymtab.indirectsymoff);
        const auto* syms = reinterpret_cast<const macho::Nlist64*>(slice + p.symtab.symoff);
        const char* strs = reinterpret_cast<const char*>(slice + p.symtab.stroff);
        for (const auto& seg : p.segments) {
            for (const auto& s : seg.sections) {
                const uint32_t type = s.flags & 0xFFu;
                uint64_t entry = 0;
                if (type == 0x8 /* S_SYMBOL_STUBS */) entry = s.reserved2;
                else if (type == 0x7 /* S_LAZY_SYMBOL_POINTERS */) entry = 8;
                if (entry == 0) continue;
                const uint64_t n = s.size / entry;
                for (uint64_t i = 0; i < n; ++i) {
                    const uint64_t k = uint64_t{s.reserved1} + i;
                    if (k >= p.dysymtab.nindirectsyms) break;
                    const uint32_t si = ind[k];
                    if ((si & 0xC0000000u) != 0 || si >= p.symtab.nsyms) continue;  // LOCAL / ABS entries
                    const uint32_t strx = syms[si].n_strx;
                    if (strx >= p.symtab.strsize) continue;
                    called_.emplace(strs + strx, strnlen(strs + strx, p.symtab.strsize - strx));
                }
            }
        }
        known_ = true;
    }
    // kUnknown when the image has no indirect symbol table to tell.
    ImportUse use_of(const std::string& name) const {
        if (!known_) return ImportUse::kUnknown;
        return called_.count(name) ? ImportUse::kCall : ImportUse::kAddress;
    }

private:
    bool known_ = false;
    std::unordered_set<std::string> called_;
};

struct ChainedImportEntry {
    std::string name;
    std::string lib_name;
    bool weak = false;
    bool weak_lookup = false;  // BIND_SPECIAL_DYLIB_WEAK_LOOKUP: coalesced over all images
    int64_t addend = 0;
    void* resolved = nullptr;
};

int32_t sign_extend_ord8(uint8_t v) {
    return static_cast<int8_t>(v);
}

int32_t sign_extend_ord16(uint16_t v) {
    return static_cast<int16_t>(v);
}

bool valid_lib_ordinal(const ParsedImage& parsed, int32_t ord) {
    return ord == macho::kOrdinalSelf || ord == macho::kOrdinalMainExecutable || ord == macho::kOrdinalFlatLookup ||
           ord == macho::kOrdinalWeakLookup || (ord >= 1 && static_cast<size_t>(ord) <= parsed.dylibs.size());
}

std::string lib_name_from_ordinal(const ParsedImage& parsed, int32_t ord) {
    if (ord == macho::kOrdinalSelf) return "<SELF>";
    if (ord == macho::kOrdinalMainExecutable) return "<MAIN_EXECUTABLE>";
    if (ord == macho::kOrdinalFlatLookup) return "<FLAT_LOOKUP>";
    if (ord == macho::kOrdinalWeakLookup) return "<WEAK_LOOKUP>";
    if (ord >= 1 && static_cast<size_t>(ord) <= parsed.dylibs.size()) {
        return parsed.dylibs[ord - 1].name;
    }
    return "<UNKNOWN_ORDINAL>";
}

std::string hex_str(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(v));
    return buf;
}

// Every table offset and count of LC_DYLD_CHAINED_FIXUPS is checked against the blob, and every link of a chain
// against the segment that the chain starts in, before anything is read or written: a damaged or unexpected binary
// fails to load with a message instead of writing outside its segments. Out-of-range bind ordinals and library
// ordinals are errors, as in dyld.
bool apply_chained_fixups(
    LoadedImage& img,
    SymbolResolver& resolver,
    std::string& out_error) {
    const auto& cf = img.parsed.chained_fixups;
    const uint8_t* slice = img.parsed.slice_data();
    if (static_cast<uint64_t>(cf.dataoff) + cf.datasize > img.parsed.slice_size ||
        cf.datasize < sizeof(macho::DyldChainedFixupsHeader)) {
        out_error = "Invalid LC_DYLD_CHAINED_FIXUPS bounds";
        return false;
    }

    const uint8_t* base = slice + cf.dataoff;
    const uint64_t blob_size = cf.datasize;
    macho::DyldChainedFixupsHeader hdr{};
    std::memcpy(&hdr, base, sizeof(hdr));

    uint64_t import_size = 0;
    switch (hdr.imports_format) {
        case macho::kDyldChainedImport: import_size = 4; break;
        case macho::kDyldChainedImportAddend: import_size = 8; break;
        case macho::kDyldChainedImportAddend64: import_size = 16; break;
        default:
            out_error = "Unsupported dyld chained imports format " + std::to_string(hdr.imports_format);
            return false;
    }
    if (hdr.imports_offset + import_size * hdr.imports_count > blob_size || hdr.symbols_offset > blob_size ||
        static_cast<uint64_t>(hdr.starts_offset) + 4 > blob_size) {
        out_error = "LC_DYLD_CHAINED_FIXUPS tables outside the blob (imports " + std::to_string(hdr.imports_count) +
                    " at " + std::to_string(hdr.imports_offset) + ", symbols at " + std::to_string(hdr.symbols_offset) +
                    ", starts at " + std::to_string(hdr.starts_offset) + ", size " + std::to_string(blob_size) + ")";
        return false;
    }

    // 1. Parse and resolve imports table
    std::vector<ChainedImportEntry> imports;
    imports.reserve(hdr.imports_count);
    const ImportUses uses(img.parsed);
    const uint8_t* sym_pool = base + hdr.symbols_offset;
    size_t sym_pool_len = (cf.datasize > hdr.symbols_offset) ? (cf.datasize - hdr.symbols_offset) : 0;
    const uint8_t* imp_ptr = base + hdr.imports_offset;
    const bool speaks_for_game = !names_controllers_for_itself(img.parsed.path);

    for (uint32_t i = 0; i < hdr.imports_count; ++i) {
        ChainedImportEntry entry;
        int32_t ord = 0;
        uint32_t name_off = 0;

        if (hdr.imports_format == macho::kDyldChainedImport) {
            uint32_t raw = 0;
            std::memcpy(&raw, imp_ptr, 4);
            imp_ptr += 4;
            ord = sign_extend_ord8(static_cast<uint8_t>(raw & 0xFFu));
            entry.weak = ((raw >> 8) & 1u) != 0;
            name_off = (raw >> 9) & 0x7FFFFFu;
        } else if (hdr.imports_format == macho::kDyldChainedImportAddend) {
            uint32_t raw = 0;
            int32_t addend = 0;
            std::memcpy(&raw, imp_ptr, 4);
            std::memcpy(&addend, imp_ptr + 4, 4);
            imp_ptr += 8;
            ord = sign_extend_ord8(static_cast<uint8_t>(raw & 0xFFu));
            entry.weak = ((raw >> 8) & 1u) != 0;
            name_off = (raw >> 9) & 0x7FFFFFu;
            entry.addend = addend;
        } else if (hdr.imports_format == macho::kDyldChainedImportAddend64) {
            uint64_t raw = 0;
            int64_t addend = 0;
            std::memcpy(&raw, imp_ptr, 8);
            std::memcpy(&addend, imp_ptr + 8, 8);
            imp_ptr += 16;
            ord = sign_extend_ord16(static_cast<uint16_t>(raw & 0xFFFFu));
            entry.weak = ((raw >> 16) & 1u) != 0;
            name_off = static_cast<uint32_t>((raw >> 32) & 0xFFFFFFFFu);
            entry.addend = addend;
        } else {
            out_error = "Unsupported dyld chained imports format";
            return false;
        }

        if (!valid_lib_ordinal(img.parsed, ord)) {
            out_error = "Chained import " + std::to_string(i) + " (" + read_cstr_safe(sym_pool, sym_pool_len, name_off) +
                        ") has library ordinal " + std::to_string(ord) + ", the image names " +
                        std::to_string(img.parsed.dylibs.size()) + " libraries";
            return false;
        }
        entry.name = read_cstr_safe(sym_pool, sym_pool_len, name_off);
        if (speaks_for_game) note_controller_api(entry.name);
        entry.lib_name = lib_name_from_ordinal(img.parsed, ord);
        entry.weak_lookup = ord == macho::kOrdinalWeakLookup;
        entry.resolved = resolver.resolve(entry.lib_name, entry.name, entry.weak, uses.use_of(entry.name));
        imports.push_back(std::move(entry));
    }

    // 2. Walk starts_in_image -> starts_in_segment -> pages
    const uint8_t* starts_base = base + hdr.starts_offset;
    uint32_t seg_count = 0;
    std::memcpy(&seg_count, starts_base, 4);
    if (hdr.starts_offset + 4 + uint64_t{4} * seg_count > blob_size) {
        out_error = "Chained starts table of " + std::to_string(seg_count) + " segments outside the blob";
        return false;
    }

    const uintptr_t span_end = img.span_start + img.span_size;
    size_t rebased = 0;
    size_t bound = 0;

    for (uint32_t s = 0; s < seg_count; ++s) {
        uint32_t seg_info_off = 0;
        std::memcpy(&seg_info_off, starts_base + 4 + s * 4, 4);
        if (seg_info_off == 0) continue;

        const uint64_t seg_info_at = uint64_t{hdr.starts_offset} + seg_info_off;
        if (seg_info_at + sizeof(macho::DyldChainedStartsInSegment) > blob_size) {
            out_error = "Chained starts of segment " + std::to_string(s) + " outside the blob";
            return false;
        }
        const uint8_t* seg_info_ptr = starts_base + seg_info_off;
        macho::DyldChainedStartsInSegment seg_starts{};
        std::memcpy(&seg_starts, seg_info_ptr, sizeof(seg_starts));
        // page_start[page_count] and, for multi-start pages, the chain_starts after it lie inside starts_in_segment
        // (its .size field) and inside the blob.
        const uint64_t seg_info_end = seg_info_at + std::max<uint64_t>(seg_starts.size, sizeof(seg_starts));
        if (seg_info_end > blob_size ||
            seg_info_at + sizeof(seg_starts) + uint64_t{2} * seg_starts.page_count > seg_info_end) {
            out_error = "Chained page starts of segment " + std::to_string(s) + " outside the blob";
            return false;
        }
        if (seg_starts.pointer_format != macho::kDyldChainedPtr64 &&
            seg_starts.pointer_format != macho::kDyldChainedPtr64Offset) {
            out_error = "Unsupported chained pointer_format: " + std::to_string(seg_starts.pointer_format);
            return false;
        }
        // Every link must stay inside the pages this segment's chains describe, and inside the mapped image.
        const uintptr_t seg_lo = img.base + static_cast<uintptr_t>(seg_starts.segment_offset);
        const uintptr_t seg_hi = seg_lo + static_cast<uintptr_t>(seg_starts.page_count) * seg_starts.page_size;
        if (seg_lo < img.span_start || seg_hi > span_end || seg_hi < seg_lo) {
            out_error = "Chained segment " + std::to_string(s) + " (offset " + hex_str(seg_starts.segment_offset) + ", " +
                        std::to_string(seg_starts.page_count) + " pages of " + std::to_string(seg_starts.page_size) +
                        ") lies outside the mapped image";
            return false;
        }

        const auto* page_starts = seg_info_ptr + sizeof(macho::DyldChainedStartsInSegment);
        auto u16_at = [&](uint64_t index) {
            uint16_t v = 0;
            std::memcpy(&v, page_starts + index * 2, 2);
            return v;
        };
        const uint64_t u16_count = (seg_info_end - (seg_info_at + sizeof(seg_starts))) / 2;

        for (uint16_t p = 0; p < seg_starts.page_count; ++p) {
            uint16_t ps_val = u16_at(p);
            if (ps_val == macho::kDyldChainedPtrStartNone) continue;

            std::vector<uint16_t> offsets_in_page;
            if (ps_val & macho::kDyldChainedPtrStartMulti) {
                // As in dyld: the overflow index counts from page_start[0] (the overflow entries follow the
                // page_count regular ones). Only 32-bit pointer formats use multi-start pages.
                uint64_t idx = ps_val & 0x7FFFu;
                while (true) {
                    if (idx >= u16_count) {
                        out_error = "Chained multi-start list of page " + std::to_string(p) + " outside the blob";
                        return false;
                    }
                    uint16_t sub = u16_at(idx++);
                    offsets_in_page.push_back(sub & 0x7FFFu);
                    if (sub & 0x8000u) break;
                }
            } else {
                offsets_in_page.push_back(ps_val);
            }

            for (uint16_t off_in_page : offsets_in_page) {
                uintptr_t chain_addr = seg_lo + static_cast<uintptr_t>(p) * seg_starts.page_size + off_in_page;

                while (true) {
                    if (chain_addr < seg_lo || chain_addr + 8 > seg_hi) {
                        out_error = "Chained fixup at " + hex_str(chain_addr - img.base) + " (image offset) outside its "
                                    "segment " + hex_str(seg_lo - img.base) + ".." + hex_str(seg_hi - img.base);
                        return false;
                    }
                    uint64_t raw = *reinterpret_cast<const uint64_t*>(chain_addr);
                    // dyld_chained_ptr_64_bind: ordinal:24 addend:8 reserved:19 next:12 bind:1;
                    // dyld_chained_ptr_64_rebase: target:36 high8:8 reserved:7 next:12 bind:0.
                    const bool is_bind = ((raw >> 63) & 1ULL) != 0;
                    const uint64_t next = (raw >> 51) & 0xFFFULL;
                    if (is_bind) {
                        uint32_t ordinal = static_cast<uint32_t>(raw & 0xFFFFFFULL);
                        uint64_t inline_addend = (raw >> 24) & 0xFFULL;
                        if (ordinal >= imports.size()) {
                            out_error = "Chained bind at " + hex_str(chain_addr - img.base) + " (image offset) uses import " +
                                        std::to_string(ordinal) + ", the table has " + std::to_string(imports.size());
                            return false;
                        }
                        const auto& imp = imports[ordinal];
                        uintptr_t target = reinterpret_cast<uintptr_t>(imp.resolved);
                        uint64_t val = (target == 0)
                                           ? 0
                                           : static_cast<uint64_t>(static_cast<int64_t>(target) +
                                                                   static_cast<int64_t>(inline_addend) +
                                                                   imp.addend);
                        *reinterpret_cast<uint64_t*>(chain_addr) = val;
                        ++bound;
                        if (imp.weak_lookup && img.parsed.header.filetype != macho::kMhExecute) {
                            img.weak_bind_sites.push_back({reinterpret_cast<uintptr_t>(chain_addr), imp.name,
                                                           static_cast<int64_t>(inline_addend) + imp.addend});
                        }
                    } else {
                        // As dyld's unpackedTarget(): the top byte (high8) goes back into bits 56..63, then the
                        // slide (vmaddr targets) or the image base (offset targets) is added. Apple's libc++ sets
                        // bit 63 of type_info name pointers of non-unique RTTI this way (the game has 180 such).
                        const uint64_t unpacked = (((raw >> 36) & 0xFFULL) << 56) | (raw & 0xFFFFFFFFFULL);
                        if (seg_starts.pointer_format == macho::kDyldChainedPtr64Offset) {
                            *reinterpret_cast<uint64_t*>(chain_addr) = unpacked + img.base;
                        } else {
                            *reinterpret_cast<uint64_t*>(chain_addr) = unpacked + static_cast<uint64_t>(img.slide);
                        }
                        ++rebased;
                    }

                    if (next == 0) break;
                    chain_addr += next * 4;
                }
            }
        }
    }

    MLR_LOGI(kTag, "Applied chained fixups: %zu rebased, %zu bound (%zu imports)",
             rebased, bound, imports.size());
    return true;
}

// Classic (LC_DYLD_INFO) fixups: a slot outside its segment, a pointer type other than REBASE/BIND_TYPE_POINTER
// (the only one arm64 uses), an unknown opcode or library ordinal stop the load with a message, as in dyld.
bool slot_in_segment(const LoadedImage& img, int seg_idx, uint64_t seg_offset, const char* what,
                     std::string& out_error) {
    if (seg_idx < 0 || static_cast<size_t>(seg_idx) >= img.parsed.segments.size() ||
        seg_offset > img.parsed.segments[seg_idx].vmsize || img.parsed.segments[seg_idx].vmsize - seg_offset < 8) {
        out_error = std::string(what) + " slot at segment " + std::to_string(seg_idx) + " + " + hex_str(seg_offset) +
                    " lies outside the segment";
        return false;
    }
    return true;
}

bool apply_dyld_info_rebase(LoadedImage& img, std::string& out_error) {
    const auto& di = img.parsed.dyld_info;
    if (di.rebase_off == 0 || di.rebase_size == 0) return true;
    if (uint64_t{di.rebase_off} + di.rebase_size > img.parsed.slice_size) {
        out_error = "Rebase opcodes outside the file";
        return false;
    }

    const uint8_t* slice = img.parsed.slice_data();
    const uint8_t* p = slice + di.rebase_off;
    const uint8_t* end = p + di.rebase_size;

    uint8_t type = 0;
    int seg_idx = 0;
    uint64_t seg_offset = 0;
    size_t count = 0;
    bool ok = true;

    auto do_rebase_at = [&](uint64_t off) {
        if (!ok) return;
        if (!slot_in_segment(img, seg_idx, off, "Rebase", out_error)) {
            ok = false;
            return;
        }
        if (type != 1 /* REBASE_TYPE_POINTER */) {
            out_error = "Rebase type " + std::to_string(type) + " is not supported (arm64 uses only pointers)";
            ok = false;
            return;
        }
        uint64_t vm = img.parsed.segments[seg_idx].vmaddr + off;
        if (void* ptr = img.vm_to_host(vm)) {
            uint64_t val = *reinterpret_cast<uint64_t*>(ptr);
            *reinterpret_cast<uint64_t*>(ptr) = static_cast<uint64_t>(static_cast<int64_t>(val) + img.slide);
            ++count;
        }
    };

    while (p < end && ok) {
        uint8_t opcode = *p & macho::kRebaseOpcodeMask;
        uint8_t imm = *p & macho::kRebaseImmediateMask;
        ++p;

        switch (opcode) {
            case macho::kRebaseOpcodeDone:
                p = end;
                break;
            case macho::kRebaseOpcodeSetTypeImm:
                type = imm;
                break;
            case macho::kRebaseOpcodeSetSegmentAndOffsetUleb:
                seg_idx = imm;
                seg_offset = read_uleb128(p, end);
                break;
            case macho::kRebaseOpcodeAddAddrUleb:
                seg_offset += read_uleb128(p, end);
                break;
            case macho::kRebaseOpcodeAddAddrImmScaled:
                seg_offset += static_cast<uint64_t>(imm) * 8;
                break;
            case macho::kRebaseOpcodeDoRebaseImmTimes:
                for (uint8_t i = 0; i < imm; ++i) {
                    do_rebase_at(seg_offset);
                    seg_offset += 8;
                }
                break;
            case macho::kRebaseOpcodeDoRebaseUlebTimes: {
                uint64_t times = read_uleb128(p, end);
                for (uint64_t i = 0; i < times; ++i) {
                    do_rebase_at(seg_offset);
                    seg_offset += 8;
                }
                break;
            }
            case macho::kRebaseOpcodeDoRebaseAddAddrUleb:
                do_rebase_at(seg_offset);
                seg_offset += 8 + read_uleb128(p, end);
                break;
            case macho::kRebaseOpcodeDoRebaseUlebTimesSkippingUleb: {
                uint64_t times = read_uleb128(p, end);
                uint64_t skip = read_uleb128(p, end);
                for (uint64_t i = 0; i < times && ok; ++i) {
                    do_rebase_at(seg_offset);
                    seg_offset += 8 + skip;
                }
                break;
            }
            default:
                out_error = "Unknown rebase opcode 0x" + hex_str(opcode).substr(2) + " at offset " +
                            std::to_string((p - 1) - (slice + di.rebase_off));
                ok = false;
                break;
        }
    }
    if (!ok) return false;
    MLR_LOGI(kTag, "Applied classic rebase: %zu pointers", count);
    return true;
}

bool apply_dyld_info_bind_region(
    LoadedImage& img,
    SymbolResolver& resolver,
    uint32_t off,
    uint32_t size,
    bool is_lazy,
    bool force_weak,
    std::string& out_error) {
    if (off == 0 || size == 0) return true;
    const char* const region = is_lazy ? "lazy bind" : (force_weak ? "weak bind" : "bind");
    if (uint64_t{off} + size > img.parsed.slice_size) {
        out_error = std::string("Classic ") + region + " opcodes outside the file";
        return false;
    }
    const uint8_t* slice = img.parsed.slice_data();
    const uint8_t* p = slice + off;
    const uint8_t* end = p + size;

    int32_t lib_ord = 0;
    std::string sym_name;
    bool weak_sym = force_weak;
    int64_t addend = 0;
    int seg_idx = 0;
    uint64_t seg_offset = 0;
    size_t bound = 0;
    bool ok = true;
    // Weak binds (coalescing) name exports that exist; only ordinary and lazy binds need to say how a name is used.
    std::unique_ptr<ImportUses> uses;
    if (!force_weak && !is_lazy) uses = std::make_unique<ImportUses>(img.parsed);
    const bool speaks_for_game = !force_weak && !names_controllers_for_itself(img.parsed.path);

    auto do_bind = [&]() {
        if (!ok) return;
        if (!slot_in_segment(img, seg_idx, seg_offset, "Bind", out_error)) {
            out_error += " (symbol " + sym_name + ")";
            ok = false;
            return;
        }
        if (speaks_for_game) note_controller_api(sym_name);
        std::string lib_name = lib_name_from_ordinal(img.parsed, lib_ord);
        const ImportUse use = is_lazy ? ImportUse::kCall : (uses ? uses->use_of(sym_name) : ImportUse::kUnknown);
        void* resolved = resolver.resolve(lib_name, sym_name, weak_sym, use);
        // A lazy-bind slot is only ever called through (__stubs), so a missing weak import there is a function. From a
        // system library it gets a logging stub (see resolve_missing_weak_call); a library the game ships keeps the
        // real weak meaning, null, since that library decides what exists.
        if (resolved == nullptr && weak_sym && is_lazy && !force_weak &&
            (lib_name.rfind("/System/", 0) == 0 || lib_name.rfind("/usr/lib/", 0) == 0)) {
            resolved = resolver.resolve_missing_weak_call(lib_name, sym_name);
        }
        uint64_t vm = img.parsed.segments[seg_idx].vmaddr + seg_offset;
        if (void* ptr = img.vm_to_host(vm)) {
            uint64_t val = (resolved == nullptr)
                               ? 0
                               : static_cast<uint64_t>(reinterpret_cast<intptr_t>(resolved) + addend);
            *reinterpret_cast<uint64_t*>(ptr) = val;
            ++bound;
        }
    };
    auto check_ordinal = [&]() {
        if (force_weak || valid_lib_ordinal(img.parsed, lib_ord)) return;  // weak binds name no library
        out_error = std::string("Classic ") + region + " uses library ordinal " + std::to_string(lib_ord) +
                    ", the image names " + std::to_string(img.parsed.dylibs.size()) + " libraries";
        ok = false;
    };

    while (p < end && ok) {
        uint8_t opcode = *p & macho::kBindOpcodeMask;
        uint8_t imm = *p & macho::kBindImmediateMask;
        ++p;

        switch (opcode) {
            case macho::kBindOpcodeDone:
                if (!is_lazy) p = end;
                break;
            case macho::kBindOpcodeSetDylibOrdinalImm:
                lib_ord = imm;
                check_ordinal();
                break;
            case macho::kBindOpcodeSetDylibOrdinalUleb:
                lib_ord = static_cast<int32_t>(read_uleb128(p, end));
                check_ordinal();
                break;
            case macho::kBindOpcodeSetDylibSpecialImm:
                lib_ord = (imm == 0) ? 0 : sign_extend_ord8(static_cast<uint8_t>(imm | 0xF0u));
                check_ordinal();
                break;
            case macho::kBindOpcodeSetSymbolTrailingFlagsImm: {
                weak_sym = force_weak || ((imm & 0x1u) != 0);
                const char* s = reinterpret_cast<const char*>(p);
                size_t len = 0;
                while (p + len < end && s[len] != '\0') ++len;
                sym_name.assign(s, len);
                p += len + (p + len < end ? 1 : 0);
                break;
            }
            case macho::kBindOpcodeSetTypeImm:
                if (imm != 1 /* BIND_TYPE_POINTER */) {
                    out_error = std::string("Classic ") + region + " type " + std::to_string(imm) +
                                " is not supported (arm64 uses only pointers)";
                    ok = false;
                }
                break;
            case macho::kBindOpcodeSetAddendSleb:
                addend = read_sleb128(p, end);
                break;
            case macho::kBindOpcodeSetSegmentAndOffsetUleb:
                seg_idx = imm;
                seg_offset = read_uleb128(p, end);
                break;
            case macho::kBindOpcodeAddAddrUleb:
                seg_offset += read_uleb128(p, end);
                break;
            case macho::kBindOpcodeDoBind:
                do_bind();
                seg_offset += 8;
                break;
            case macho::kBindOpcodeDoBindAddAddrUleb:
                do_bind();
                seg_offset += 8 + read_uleb128(p, end);
                break;
            case macho::kBindOpcodeDoBindAddAddrImmScaled:
                do_bind();
                seg_offset += 8 + static_cast<uint64_t>(imm) * 8;
                break;
            case macho::kBindOpcodeDoBindUlebTimesSkippingUleb: {
                uint64_t times = read_uleb128(p, end);
                uint64_t skip = read_uleb128(p, end);
                for (uint64_t i = 0; i < times && ok; ++i) {
                    do_bind();
                    seg_offset += 8 + skip;
                }
                break;
            }
            default:
                out_error = std::string("Unknown ") + region + " opcode 0x" + hex_str(opcode).substr(2) + " at offset " +
                            std::to_string((p - 1) - (slice + off));
                ok = false;
                break;
        }
    }
    if (!ok) return false;
    MLR_LOGI(kTag, "Applied classic bind (%s): %zu slots", is_lazy ? "lazy" : "eager", bound);
    return true;
}

bool is_defined_external(const macho::Nlist64& sym) {
    return (sym.n_type & macho::kNStab) == 0 && (sym.n_type & macho::kNType) == macho::kNSect &&
           (sym.n_type & macho::kNExt) != 0;
}

// names_in_image: the string table is read from the mapped __LINKEDIT (the file is already released), so the
// resolver keeps views of the names instead of copies.
void register_all_exports(const LoadedImage& img, SymbolResolver& resolver, bool names_in_image) {
    std::string img_base = dylib_basename(img.parsed.path);
    const auto& p = img.parsed;
    // No image links against the main executable by library ordinal (imports from it come through <SELF>, flat or
    // weak lookup, which use the global tables), so its ~73k exports are not copied into a per-library table too.
    const bool by_lib = p.header.filetype != macho::kMhExecute;

    // Register defined external symbols from LC_SYMTAB
    if (p.has_symtab && p.symtab.nsyms > 0) {
        const uint8_t* slice = p.slice_data();
        const auto* syms = reinterpret_cast<const macho::Nlist64*>(slice + p.symtab.symoff);
        const char* strs = reinterpret_cast<const char*>(slice + p.symtab.stroff);
        // The game's executable defines 73 388: all but one weak.
        size_t strong = 0, weak = 0;
        for (uint32_t i = 0; i < p.symtab.nsyms; ++i) {
            if (!is_defined_external(syms[i]) || syms[i].n_strx >= p.symtab.strsize) continue;
            ((syms[i].n_desc & macho::kNWeakDef) != 0 ? weak : strong) += 1;
        }
        resolver.reserve_macho_exports(strong, weak);
        for (uint32_t i = 0; i < p.symtab.nsyms; ++i) {
            const auto& sym = syms[i];
            if (!is_defined_external(sym)) continue;
            if (sym.n_strx >= p.symtab.strsize) continue;
            const char* s = strs + sym.n_strx;
            const std::string_view name(s, strnlen(s, p.symtab.strsize - sym.n_strx));
            void* addr = img.vm_to_host(sym.n_value);
            if (addr) {
                bool is_weak = (sym.n_desc & macho::kNWeakDef) != 0;
                resolver.register_macho_export(img_base, name, addr, is_weak, by_lib, names_in_image);
            }
        }
    }

    // Register stripped/hidden-symtab exports from dyld exports trie (e.g. libBink2MacArm64.dylib)
    size_t trie_count = 0;
    p.for_each_trie_export([&](const std::string& name, uint64_t vm_off, bool is_weak) {
        void* addr = img.vm_to_host(p.preferred_base + vm_off);
        if (addr) {
            resolver.register_macho_export(img_base, name, addr, is_weak, by_lib);
            ++trie_count;
        }
    });
    if (trie_count > 0) {
        MLR_LOGI(kTag, "Registered %zu trie exports for %s", trie_count, img_base.c_str());
    }
}

// __LINKEDIT is only read after the fixups (exports trie and symbol table for dlsym), so its whole pages are mapped
// from the file instead of copied into anonymous memory: clean page-cache pages the kernel can drop and read again,
// where the copy was 30 MiB of dirty anonymous memory (swapped out under pressure) for the game. MAP_PRIVATE and
// writable until the final protections, like the copy: a write would get a private page. The last partial page is
// still copied, so the bytes after the segment's file size read as zeros, as before. `mapped` = bytes mapped from
// the file (0: the caller copies the whole segment). False only when the anonymous pages could not be put back
// after a failed mapping.
bool map_linkedit_from_file(const ParsedImage& parsed, const ParsedSegment& s, uint8_t* dst, size_t ps,
                            size_t& mapped, std::string& out_error) {
    mapped = 0;
    const int fd = parsed.file.fd();
    const size_t whole = static_cast<size_t>(align_down(static_cast<uintptr_t>(s.filesize), ps));
    if (fd < 0 || whole == 0) return true;  // bytes from parse_macho_bytes (no file), or less than a page
    const uint64_t file_off = parsed.slice_offset + s.fileoff;
    if (file_off % ps != 0 || reinterpret_cast<uintptr_t>(dst) % ps != 0) {
        MLR_LOGW(kTag, "%s: __LINKEDIT (file offset 0x%llx, address %p) is not aligned to the %zu-byte page: copied "
                 "into anonymous memory", parsed.path.c_str(), static_cast<unsigned long long>(file_off),
                 static_cast<void*>(dst), ps);
        return true;
    }
    void* got = mmap(dst, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, static_cast<off_t>(file_off));
    if (got == dst) {
        mapped = whole;
        return true;
    }
    const int map_errno = errno;
    // A failed MAP_FIXED may already have unmapped the reservation's pages there: put anonymous ones back.
    void* back = mmap(dst, whole, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    MLR_LOGW(kTag, "%s: mapping __LINKEDIT (%zu KiB at file offset 0x%llx) from the file failed (errno %d): copied "
             "into anonymous memory", parsed.path.c_str(), whole / 1024, static_cast<unsigned long long>(file_off),
             map_errno);
    if (back != dst) {
        out_error = "__LINKEDIT: mapping it from the file failed (errno " + std::to_string(map_errno) +
                    ") and restoring anonymous pages failed (errno " + std::to_string(errno) + ")";
        return false;
    }
    return true;
}

}  // namespace

LoadedImage::~LoadedImage() {
    if (span_start != 0 && span_size > 0) {
        if (keep_span_mapped) {
            MLR_LOGW(kTag, "%s: failed while being bound; its %zu KiB stay mapped (the symbol tables hold views of "
                     "its export names)", parsed.path.c_str(), span_size / 1024);
            return;
        }
        munmap(reinterpret_cast<void*>(span_start), span_size);
    }
}

void* LoadedImage::entry_point() const {
    if (!parsed.has_main) return nullptr;
    return reinterpret_cast<void*>(base + parsed.main_entryoff);
}

void* LoadedImage::vm_to_host(uint64_t vmaddr) const {
    if (vmaddr < min_vm) return nullptr;
    uint64_t rel = vmaddr - min_vm;
    if (rel >= span_size) return nullptr;
    return reinterpret_cast<void*>(span_start + rel);
}

void LoadedImage::run_initializers() {
    if (initialized) return;
    initialized = true;

    using InitFn = void (*)(int argc, const char** argv, const char** envp, const char** apple);
    // A section that is not wholly inside the mapped image is skipped with an error (a damaged load command made
    // vm_to_host return null or the loop read past the image; until 2026-12-09 unchecked).
    auto section_inside = [this](const ParsedSection* sec) {
        const bool ok = sec->size == 0 ||
                        (vm_to_host(sec->addr) != nullptr && sec->addr + sec->size >= sec->addr &&
                         vm_to_host(sec->addr + sec->size - 1) != nullptr);
        if (!ok) {
            MLR_LOGE(kTag, "%s: initializer section %s outside the image (addr 0x%llx size 0x%llx): skipped",
                     parsed.path.c_str(), sec->sectname.c_str(), static_cast<unsigned long long>(sec->addr),
                     static_cast<unsigned long long>(sec->size));
        }
        return ok;
    };

    // 1. __mod_init_func (64-bit pointers)
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = parsed.find_section(seg_name, "__mod_init_func"); sec && section_inside(sec)) {
            auto* fns = reinterpret_cast<uintptr_t*>(vm_to_host(sec->addr));
            size_t count = sec->size / sizeof(uintptr_t);
            for (size_t i = 0; i < count; ++i) {
                if (fns[i] != 0) {
                    const char* empty_args[] = {parsed.path.c_str(), nullptr};
                    const char* empty_env[] = {nullptr};
                    reinterpret_cast<InitFn>(fns[i])(1, empty_args, empty_env, empty_env);
                }
            }
        }
    }

    // 2. __init_offsets (32-bit offsets from image base, used on modern ARM64 macOS)
    if (const auto* sec = parsed.find_section("__TEXT", "__init_offsets"); sec && section_inside(sec)) {
        auto* offs = reinterpret_cast<const uint32_t*>(vm_to_host(sec->addr));
        size_t count = sec->size / sizeof(uint32_t);
        for (size_t i = 0; i < count; ++i) {
            if (offs[i] != 0) {
                const char* empty_args[] = {parsed.path.c_str(), nullptr};
                const char* empty_env[] = {nullptr};
                reinterpret_cast<InitFn>(base + offs[i])(1, empty_args, empty_env, empty_env);
            }
        }
    }
}

std::unique_ptr<LoadedImage> map_macho_image(
    uint64_t image_id,
    ParsedImage parsed,
    SymbolResolver& resolver,
    std::string& out_error) {
    const size_t ps = static_cast<size_t>(getpagesize());

    uint64_t min_vm = UINT64_MAX;
    uint64_t max_vm = 0;
    uint64_t text_vm = 0;
    for (const auto& s : parsed.segments) {
        if (s.segname == "__PAGEZERO" || s.vmsize == 0) continue;
        min_vm = std::min(min_vm, s.vmaddr);
        max_vm = std::max(max_vm, s.vmaddr + s.vmsize);
        if (s.segname == "__TEXT") text_vm = s.vmaddr;
    }
    if (min_vm == UINT64_MAX || max_vm <= min_vm) {
        out_error = "No mappable segments in Mach-O";
        return nullptr;
    }

    min_vm = align_down(min_vm, ps);
    max_vm = align_up(max_vm, ps);
    size_t span = static_cast<size_t>(max_vm - min_vm);

    // Try hinted address for non-PIE or preferred base; OS may relocate if PIE/occupied
    void* hint = reinterpret_cast<void*>(min_vm);
    void* reserved = mmap(hint, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (reserved == MAP_FAILED) {
        reserved = mmap(nullptr, span, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    }
    if (reserved == MAP_FAILED) {
        out_error = "mmap reserve failed";
        return nullptr;
    }

    auto img = std::make_unique<LoadedImage>();
    img->id = image_id;
    img->parsed = std::move(parsed);
    img->span_start = reinterpret_cast<uintptr_t>(reserved);
    img->span_size = span;
    img->min_vm = min_vm;
    img->base = img->span_start + static_cast<uintptr_t>(text_vm - min_vm);
    img->slide = static_cast<intptr_t>(img->span_start) - static_cast<intptr_t>(min_vm);

    // __TEXT stays a copy in anonymous memory: Android allows no PROT_EXEC on a mapping of a file in shared storage.
    // The __DATA segments are written by the fixups. __LINKEDIT is mapped from the file (map_linkedit_from_file).
    const uint8_t* slice = img->parsed.slice_data();
    const uint8_t* mapped_linkedit = nullptr;
    for (const auto& s : img->parsed.segments) {
        if (s.segname == "__PAGEZERO" || s.vmsize == 0) continue;
        uintptr_t seg_start = img->span_start + static_cast<uintptr_t>(align_down(s.vmaddr - min_vm, ps));
        uintptr_t seg_end = img->span_start + static_cast<uintptr_t>(align_up((s.vmaddr - min_vm) + s.vmsize, ps));
        size_t seg_len = seg_end - seg_start;

        if (mprotect(reinterpret_cast<void*>(seg_start), seg_len, PROT_READ | PROT_WRITE) != 0) {
            out_error = "mprotect RW failed for segment " + s.segname;
            return nullptr;
        }
        // No memset: the reservation is a fresh anonymous mapping, which reads as zeros. Writing zeros made every
        // zero-fill page (__DATA bss, segment padding) resident for the whole run.
        if (s.filesize > 0 && (s.fileoff + s.filesize > img->parsed.slice_size || s.filesize > s.vmsize)) {
            out_error = "Segment " + s.segname + " file range " + hex_str(s.fileoff) + "+" + hex_str(s.filesize) +
                        " lies outside the file (" + hex_str(img->parsed.slice_size) + " bytes) or its vmsize";
            return nullptr;
        }
        if (s.filesize > 0) {
            auto* dst = reinterpret_cast<uint8_t*>(img->span_start + static_cast<uintptr_t>(s.vmaddr - min_vm));
            size_t from_file = 0;
            if (s.segname == "__LINKEDIT") {
                if (!map_linkedit_from_file(img->parsed, s, dst, ps, from_file, out_error)) return nullptr;
                mapped_linkedit = dst;
                img->memory.linkedit_size += static_cast<size_t>(s.filesize);
                img->memory.linkedit_file_backed += from_file;
            }
            if (s.filesize > from_file) {
                std::memcpy(dst + from_file, slice + s.fileoff + from_file, static_cast<size_t>(s.filesize) - from_file);
            }
        }
        img->mapped_segments.push_back({s.segname, seg_start, seg_len, s.initprot});
    }

    // The file was only needed for the segments (157 MiB for the game executable): the fixups, the exports and
    // later dlsym read their tables from the mapped __LINKEDIT, as dyld does.
    img->memory.file_size = img->parsed.file.size();
    img->memory.file_mapped = img->parsed.file.file_mapped();
    img->memory.file_released = img->parsed.release_file_bytes(mapped_linkedit);
    if (!img->memory.file_released) {
        MLR_LOGW(kTag, "%s: a fixup, export or symbol table lies outside __LINKEDIT (or there is none): the file "
                 "(%zu KiB, %s) stays with the image", img->parsed.path.c_str(), img->memory.file_size / 1024,
                 img->memory.file_mapped ? "file-mapped" : "heap copy");
    }

    // Register exports before resolving fixups (supports self-imports / weak coalescing). The executable's export
    // names stay in its __LINKEDIT (views): only for the executable, whose failed load ends the run, while a dylib
    // that fails to load at run time is unmapped again. Should the executable fail from here on, its span stays
    // mapped (keep_span_mapped) so that the resolver's views stay readable.
    const bool names_in_image = img->memory.file_released && img->parsed.header.filetype == macho::kMhExecute;
    img->keep_span_mapped = names_in_image;
    register_all_exports(*img, resolver, names_in_image);

    // Apply fixups / bindings while segments are still RW
    if (img->parsed.has_chained_fixups) {
        if (!apply_chained_fixups(*img, resolver, out_error)) {
            return nullptr;
        }
    } else if (img->parsed.has_dyld_info) {
        const auto& di = img->parsed.dyld_info;
        if (!apply_dyld_info_rebase(*img, out_error) ||
            !apply_dyld_info_bind_region(*img, resolver, di.bind_off, di.bind_size, false, false, out_error) ||
            !apply_dyld_info_bind_region(*img, resolver, di.weak_bind_off, di.weak_bind_size, false, true, out_error) ||
            !apply_dyld_info_bind_region(*img, resolver, di.lazy_bind_off, di.lazy_bind_size, true, false, out_error)) {
            return nullptr;
        }
    }

    // Initialize Darwin TLS descriptors (__thread_vars)
    register_image_tls(img->id, img->parsed, img->span_start, min_vm, img->tls_template);

    // Enforce final W^X segment protections
    for (const auto& ms : img->mapped_segments) {
        int prot = to_posix_prot(ms.initprot);
        if (mprotect(reinterpret_cast<void*>(ms.start), ms.size, prot) != 0) {
            out_error = "mprotect final failed for segment " + ms.segname;
            return nullptr;
        }
        if (prot & PROT_EXEC) {
            __builtin___clear_cache(reinterpret_cast<char*>(ms.start), reinterpret_cast<char*>(ms.start + ms.size));
        }
    }

    // Loaded: images are never unmapped while the game runs, the span goes with the DyldRuntime.
    img->keep_span_mapped = false;

    const ImageMemoryStats& m = img->memory;
    MLR_LOGI(kTag, "Mapped %s at 0x%llx (slide=0x%llx, span=%zu, file %zu KiB %s, %s; __LINKEDIT %zu KiB, %zu KiB of "
             "it file-backed)",
             img->parsed.path.c_str(),
             static_cast<unsigned long long>(img->base),
             static_cast<unsigned long long>(img->slide),
             img->span_size, m.file_size / 1024, m.file_mapped ? "read through a file mapping" : "read into the heap",
             m.file_released ? "released" : "KEPT (tables outside __LINKEDIT)", m.linkedit_size / 1024,
             m.linkedit_file_backed / 1024);
    register_image_unwind(*img);
    return img;
}

// dyld coalesces weak definitions over all images, the main executable's first: a game that defines operator new /
// delete (Unreal's FMemory) has them used by every dylib that weak-binds them. Here the dylibs are mapped and bound
// before the executable, so their weak binds found libc++'s (the host's) while the libc++ bridge allocates with the
// executable's. Palworld 0.1.60 (logs 154811/154832/154859): libdiscord_partner_sdk freed a string the bridge had grown
// with FMemory through the host's operator delete -> abort in WebSocketClient, every start. Run once the executable's
// exports are registered and before any initializer.
int rebind_weak_imports(LoadedImage& img, SymbolResolver& resolver) {
    const bool from_info = img.parsed.has_dyld_info && img.parsed.dyld_info.weak_bind_size != 0;
    if (!from_info && img.weak_bind_sites.empty()) return 0;
    // Only the data segments (never code: other threads may run it) are made writable for the rewrite.
    std::vector<const MappedSegment*> opened;
    for (const auto& ms : img.mapped_segments) {
        if ((ms.initprot & 0x4u /* VM_PROT_EXECUTE */) || ms.initprot == 0 || ms.size == 0 || ms.segname == "__LINKEDIT") {
            continue;
        }
        if (mprotect(reinterpret_cast<void*>(ms.start), ms.size, PROT_READ | PROT_WRITE) != 0) {
            // A bind into this segment would fault: none is written at all (until 2026-12-09 the rewrite went on).
            const int e = errno;
            for (const MappedSegment* o : opened) mprotect(reinterpret_cast<void*>(o->start), o->size, to_posix_prot(o->initprot));
            MLR_LOGW(kTag, "%s: weak binds not coalesced: segment %s cannot be made writable (errno %d)",
                     img.parsed.path.c_str(), ms.segname.c_str(), e);
            return -1;
        }
        opened.push_back(&ms);
    }
    std::string err;
    const auto& di = img.parsed.dyld_info;
    const bool ok = !from_info ||
                    apply_dyld_info_bind_region(img, resolver, di.weak_bind_off, di.weak_bind_size, false, true, err);
    // An image linked with chained fixups (macOS 12 and later) has no bind opcodes to run again: the places its weak
    // lookups went to were kept when the chains were walked.
    for (const WeakBindSite& s : img.weak_bind_sites) {
        void* now = resolver.resolve(lib_name_from_ordinal(img.parsed, macho::kOrdinalWeakLookup), s.name, true);
        if (now) {
            *reinterpret_cast<uint64_t*>(s.at) = static_cast<uint64_t>(reinterpret_cast<intptr_t>(now) + s.addend);
        }
    }
    img.weak_bind_sites = {};
    for (const MappedSegment* ms : opened) mprotect(reinterpret_cast<void*>(ms->start), ms->size, to_posix_prot(ms->initprot));
    if (!ok) {
        MLR_LOGW(kTag, "%s: weak binds not coalesced with the executable: %s", img.parsed.path.c_str(), err.c_str());
        return -1;
    }
    MLR_LOGI(kTag, "%s: weak binds resolved again with the executable's exports (dyld weak coalescing)",
             dylib_basename(img.parsed.path).c_str());
    return 1;
}

}  // namespace machlator::loader
