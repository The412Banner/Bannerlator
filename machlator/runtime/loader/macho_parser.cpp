#include "macho_image.hpp"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <new>
#include <string_view>

#include "../core/logger.hpp"
#include "../vfs/net_vfs.hpp"

namespace machlator::loader {
namespace {

constexpr const char* kTag = "MLR_MAP";

bool parse_file_bytes(const std::string& name, FileBytes bytes, ParsedImage& out_image, std::string& out_error);

uint32_t bswap32(uint32_t v) {
    return ((v & 0xFFu) << 24) | ((v & 0xFF00u) << 8) | ((v & 0xFF0000u) >> 8) | ((v >> 24) & 0xFFu);
}

std::string read_fixed_str(const char* s, size_t max_len) {
    size_t len = 0;
    while (len < max_len && s[len] != '\0') {
        ++len;
    }
    return std::string(s, len);
}

bool walk_export_trie(
    const uint8_t* trie_start,
    const uint8_t* trie_end,
    const std::string& target,
    uint64_t& out_offset,
    bool& out_is_weak) {
    const uint8_t* node = trie_start;
    size_t matched = 0;

    while (node < trie_end) {
        const uint8_t* p = node;
        uint64_t terminal_size = read_uleb128(p, trie_end);
        if (matched == target.size()) {
            if (terminal_size == 0) {
                return false;
            }
            uint64_t flags = read_uleb128(p, trie_end);
            // EXPORT_SYMBOL_FLAGS_REEXPORT = 0x08, EXPORT_SYMBOL_FLAGS_STUB_AND_RESOLVER = 0x10
            if (flags & 0x08u) {
                return false;  // reexport handled separately if needed
            }
            out_offset = read_uleb128(p, trie_end);
            out_is_weak = (flags & 0x04u) != 0;  // EXPORT_SYMBOL_FLAGS_WEAK_DEFINITION
            return true;
        }

        const uint8_t* children = p + terminal_size;
        if (children >= trie_end) {
            return false;
        }
        uint8_t child_count = *children++;
        bool found_child = false;
        for (uint8_t i = 0; i < child_count && children < trie_end; ++i) {
            const char* edge = reinterpret_cast<const char*>(children);
            size_t edge_len = 0;
            while (children + edge_len < trie_end && edge[edge_len] != '\0') {
                ++edge_len;
            }
            if (children + edge_len >= trie_end) return false;  // edge without its NUL
            children += edge_len + 1;
            uint64_t child_off = read_uleb128(children, trie_end);
            // An empty edge or an offset outside the trie: a damaged trie (an empty edge back to the node looped).
            if (edge_len == 0 || child_off >= static_cast<uint64_t>(trie_end - trie_start)) return false;
            if (matched + edge_len <= target.size() &&
                std::memcmp(target.data() + matched, edge, edge_len) == 0) {
                matched += edge_len;
                node = trie_start + child_off;
                found_child = true;
                break;
            }
        }
        if (!found_child) {
            return false;
        }
    }
    return false;
}

void enumerate_export_trie(
    const uint8_t* trie_start,
    const uint8_t* trie_end,
    const uint8_t* node,
    std::string& prefix,
    int depth,
    const std::function<void(const std::string& name, uint64_t vm_offset, bool is_weak)>& cb) {
    if (!node || node < trie_start || node >= trie_end || depth > 256) return;
    const uint8_t* p = node;
    uint64_t terminal_size = read_uleb128(p, trie_end);
    const uint8_t* children = p + terminal_size;
    if (children > trie_end) return;

    if (terminal_size > 0 && !prefix.empty()) {
        const uint8_t* tp = p;
        uint64_t flags = read_uleb128(tp, children);
        if ((flags & 0x08u) == 0) {  // skip re-exports
            uint64_t kind = flags & 0x03u;
            if (kind == 0 /* EXPORT_SYMBOL_FLAGS_KIND_REGULAR */) {
                uint64_t vm_off = read_uleb128(tp, children);
                bool is_weak = (flags & 0x04u) != 0;
                cb(prefix, vm_off, is_weak);
            }
        }
    }

    if (children >= trie_end) return;
    uint8_t child_count = *children++;
    const size_t saved_len = prefix.size();
    for (uint8_t i = 0; i < child_count && children < trie_end; ++i) {
        const char* edge = reinterpret_cast<const char*>(children);
        size_t edge_len = 0;
        while (children + edge_len < trie_end && edge[edge_len] != '\0') {
            ++edge_len;
        }
        if (children + edge_len >= trie_end) break;
        children += edge_len + 1;
        uint64_t child_off = read_uleb128(children, trie_end);
        prefix.append(edge, edge_len);
        enumerate_export_trie(trie_start, trie_end, trie_start + child_off, prefix, depth + 1, cb);
        prefix.resize(saved_len);
    }
}

}  // namespace

FileBytes& FileBytes::operator=(FileBytes&& o) noexcept {
    if (this == &o) return *this;
    reset();
    data_ = o.data_;
    size_ = o.size_;
    fd_ = o.fd_;
    map_ = o.map_;
    heap_ = std::move(o.heap_);
    vec_ = std::move(o.vec_);
    o.data_ = nullptr;
    o.size_ = 0;
    o.fd_ = -1;
    o.map_ = nullptr;
    return *this;
}

void FileBytes::reset() {
    if (map_) munmap(map_, size_);
    if (fd_ >= 0) close(fd_);
    data_ = nullptr;
    size_ = 0;
    fd_ = -1;
    map_ = nullptr;
    heap_.reset();
    std::vector<uint8_t>().swap(vec_);
}

void FileBytes::adopt(std::vector<uint8_t> bytes) {
    reset();
    vec_ = std::move(bytes);
    data_ = vec_.data();
    size_ = vec_.size();
}

bool FileBytes::open(const std::string& path, std::string& out_error) {
    reset();
    // A network game (runtime/vfs): the whole image is on the phone and stays there while it is mapped.
    if (!vfs::ensure_file(path)) {
        out_error = "Mach-O file not delivered by the PC: " + path;
        return false;
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        out_error = "Cannot open Mach-O file: " + path;
        return false;
    }
    struct stat st {};
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        out_error = "Failed reading Mach-O file: " + path + " (not a regular file)";
        close(fd);
        return false;
    }
    fd_ = fd;
    size_ = static_cast<size_t>(st.st_size);
    if (size_ == 0) return true;  // the parser reports the file as too small

    void* m = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd, 0);
    if (m != MAP_FAILED) {
        madvise(m, size_, MADV_SEQUENTIAL);  // the segments are copied front to back; a hint only
        map_ = m;
        data_ = static_cast<const uint8_t*>(m);
        return true;
    }
    MLR_LOGW(kTag, "mmap of %s (%zu KiB) failed (errno %d): reading it into the heap instead", path.c_str(),
             size_ / 1024, errno);
    heap_.reset(new (std::nothrow) uint8_t[size_]);  // default-initialised: not zero-filled before the read
    if (!heap_) {
        out_error = "Failed reading Mach-O file: " + path + " (no memory for " + std::to_string(size_) + " bytes)";
        reset();
        return false;
    }
    size_t done = 0;
    while (done < size_) {
        const ssize_t n = pread(fd, heap_.get() + done, size_ - done, static_cast<off_t>(done));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            out_error = "Failed reading Mach-O file: " + path;
            reset();
            return false;
        }
        done += static_cast<size_t>(n);
    }
    data_ = heap_.get();
    return true;
}

uint64_t read_uleb128(const uint8_t*& p, const uint8_t* end) {
    uint64_t result = 0;
    uint32_t shift = 0;
    while (p < end) {
        uint8_t byte = *p++;
        if (shift < 64) result |= static_cast<uint64_t>(byte & 0x7Fu) << shift;  // bits past 64 are dropped (no UB)
        if ((byte & 0x80u) == 0) {
            break;
        }
        shift += 7;
    }
    return result;
}

int64_t read_sleb128(const uint8_t*& p, const uint8_t* end) {
    int64_t result = 0;
    uint32_t shift = 0;
    uint8_t byte = 0;
    while (p < end) {
        byte = *p++;
        if (shift < 64) result |= static_cast<int64_t>(static_cast<uint64_t>(byte & 0x7Fu) << shift);
        shift += 7;
        if ((byte & 0x80u) == 0) {
            break;
        }
    }
    if ((shift < 64) && (byte & 0x40u) != 0) {
        result |= -(int64_t{1} << shift);
    }
    return result;
}

const ParsedSection* ParsedImage::find_section(const char* seg, const char* sect) const {
    for (const auto& s : segments) {
        if (s.segname == seg) {
            for (const auto& sec : s.sections) {
                if (sec.sectname == sect) {
                    return &sec;
                }
            }
        }
    }
    return nullptr;
}

bool ParsedImage::release_file_bytes(const uint8_t* mapped_linkedit) {
    if (!mapped_linkedit || linkedit_bias) return false;
    const ParsedSegment* le = nullptr;
    for (const auto& s : segments) {
        if (s.segname == "__LINKEDIT") le = &s;
    }
    if (!le || le->filesize == 0) return false;
    auto inside = [&](uint64_t off, uint64_t size) {
        return size == 0 || (off >= le->fileoff && off + size <= le->fileoff + le->filesize);
    };
    // Everything read through slice_data() from here on: the fixups (the file is released before they run), the
    // exports and the symbol table.
    bool ok = true;
    if (has_chained_fixups) ok = ok && inside(chained_fixups.dataoff, chained_fixups.datasize);
    if (has_exports_trie) ok = ok && inside(exports_trie.dataoff, exports_trie.datasize);
    if (has_dyld_info) {
        ok = ok && inside(dyld_info.rebase_off, dyld_info.rebase_size) && inside(dyld_info.bind_off, dyld_info.bind_size) &&
             inside(dyld_info.weak_bind_off, dyld_info.weak_bind_size) &&
             inside(dyld_info.lazy_bind_off, dyld_info.lazy_bind_size) &&
             inside(dyld_info.export_off, dyld_info.export_size);
    }
    if (has_symtab) {
        ok = ok && inside(symtab.symoff, uint64_t{symtab.nsyms} * sizeof(macho::Nlist64)) &&
             inside(symtab.stroff, symtab.strsize);
    }
    if (!ok) return false;
    linkedit_bias = reinterpret_cast<const uint8_t*>(reinterpret_cast<uintptr_t>(mapped_linkedit) -
                                                      static_cast<uintptr_t>(le->fileoff));
    file.reset();
    return true;
}

bool ParsedImage::find_export(const std::string& symbol_name, uint64_t& out_vm_offset, bool& out_is_weak) const {
    uint32_t exp_off = 0;
    uint32_t exp_size = 0;
    if (has_exports_trie && exports_trie.datasize > 0) {
        exp_off = exports_trie.dataoff;
        exp_size = exports_trie.datasize;
    } else if (has_dyld_info && dyld_info.export_size > 0) {
        exp_off = dyld_info.export_off;
        exp_size = dyld_info.export_size;
    }
    if (exp_size > 0 && static_cast<uint64_t>(exp_off) + exp_size <= slice_size) {
        const uint8_t* start = slice_data() + exp_off;
        if (walk_export_trie(start, start + exp_size, symbol_name, out_vm_offset, out_is_weak)) {
            return true;
        }
    }

    // Fallback to defined external symbols in LC_SYMTAB
    if (has_symtab && symtab.nsyms > 0 &&
        static_cast<uint64_t>(symtab.symoff) + uint64_t{symtab.nsyms} * sizeof(macho::Nlist64) <= slice_size &&
        static_cast<uint64_t>(symtab.stroff) + symtab.strsize <= slice_size) {
        const auto* syms = reinterpret_cast<const macho::Nlist64*>(slice_data() + symtab.symoff);
        const char* strs = reinterpret_cast<const char*>(slice_data() + symtab.stroff);
        for (uint32_t i = 0; i < symtab.nsyms; ++i) {
            const auto& sym = syms[i];
            if ((sym.n_type & macho::kNStab) != 0) continue;
            if ((sym.n_type & macho::kNType) != macho::kNSect) continue;
            if ((sym.n_type & macho::kNExt) == 0) continue;
            if (sym.n_strx < symtab.strsize &&
                std::string_view(strs + sym.n_strx, ::strnlen(strs + sym.n_strx, symtab.strsize - sym.n_strx)) ==
                    symbol_name) {
                out_vm_offset = sym.n_value - preferred_base;
                out_is_weak = (sym.n_desc & macho::kNWeakDef) != 0;
                return true;
            }
        }
    }
    return false;
}

void ParsedImage::for_each_trie_export(
    const std::function<void(const std::string& name, uint64_t vm_offset, bool is_weak)>& cb) const {
    if (!cb) return;
    uint32_t exp_off = 0;
    uint32_t exp_size = 0;
    if (has_exports_trie && exports_trie.datasize > 0) {
        exp_off = exports_trie.dataoff;
        exp_size = exports_trie.datasize;
    } else if (has_dyld_info && dyld_info.export_size > 0) {
        exp_off = dyld_info.export_off;
        exp_size = dyld_info.export_size;
    }
    if (exp_size == 0 || static_cast<uint64_t>(exp_off) + exp_size > slice_size) return;
    const uint8_t* start = slice_data() + exp_off;
    std::string prefix;
    prefix.reserve(256);
    enumerate_export_trie(start, start + exp_size, start, prefix, 0, cb);
}

bool parse_macho_file(const std::string& path, ParsedImage& out_image, std::string& out_error) {
    FileBytes file;
    if (!file.open(path, out_error)) return false;
    return parse_file_bytes(path, std::move(file), out_image, out_error);
}

bool parse_macho_bytes(const std::string& name, std::vector<uint8_t> bytes, ParsedImage& out_image, std::string& out_error) {
    FileBytes file;
    file.adopt(std::move(bytes));
    return parse_file_bytes(name, std::move(file), out_image, out_error);
}

namespace {

bool parse_file_bytes(const std::string& name, FileBytes bytes, ParsedImage& out_image, std::string& out_error) {
    out_image = ParsedImage{};
    out_image.path = name;
    out_image.file = std::move(bytes);
    const uint8_t* const file_data = out_image.file.data();
    const size_t file_size = out_image.file.size();
    if (file_size < sizeof(macho::MachHeader64)) {
        out_error = "File too small for Mach-O header";
        return false;
    }

    uint32_t magic = 0;
    std::memcpy(&magic, file_data, sizeof(magic));
    out_image.slice_offset = 0;
    out_image.slice_size = file_size;

    if (magic == macho::kFatMagic || magic == macho::kFatCigam) {
        bool swap = (magic == macho::kFatCigam);
        uint32_t nfat = 0;
        std::memcpy(&nfat, file_data + 4, 4);
        if (swap) nfat = bswap32(nfat);
        size_t pos = 8;
        bool found = false;
        for (uint32_t i = 0; i < nfat && pos + 20 <= file_size; ++i) {
            uint32_t cputype = 0, cpusubtype = 0, off = 0, sz = 0;
            std::memcpy(&cputype, file_data + pos, 4);
            std::memcpy(&cpusubtype, file_data + pos + 4, 4);
            std::memcpy(&off, file_data + pos + 8, 4);
            std::memcpy(&sz, file_data + pos + 12, 4);
            if (swap) {
                cputype = bswap32(cputype);
                off = bswap32(off);
                sz = bswap32(sz);
            }
            if (cputype == macho::kCpuTypeArm64 && static_cast<uint64_t>(off) + sz <= file_size) {
                out_image.slice_offset = off;
                out_image.slice_size = sz;
                found = true;
                break;
            }
            pos += 20;
        }
        if (!found) {
            out_error = "Fat Mach-O has no ARM64 slice";
            return false;
        }
    }

    const uint8_t* data = out_image.slice_data();
    if (out_image.slice_size < sizeof(macho::MachHeader64)) {
        out_error = "Slice too small";
        return false;
    }
    std::memcpy(&out_image.header, data, sizeof(macho::MachHeader64));
    if (out_image.header.magic != macho::kMhMagic64 || out_image.header.cputype != macho::kCpuTypeArm64) {
        out_error = "Not an ARM64 64-bit Mach-O binary";
        return false;
    }

    size_t pos = sizeof(macho::MachHeader64);
    for (uint32_t i = 0; i < out_image.header.ncmds; ++i) {
        if (pos + sizeof(macho::LoadCommand) > out_image.slice_size) {
            out_error = "Truncated load commands";
            return false;
        }
        macho::LoadCommand lc{};
        std::memcpy(&lc, data + pos, sizeof(lc));
        if (lc.cmdsize < sizeof(macho::LoadCommand) || pos + lc.cmdsize > out_image.slice_size) {
            out_error = "Invalid load command size";
            return false;
        }

        if (lc.cmd == macho::kLcSegment64 && lc.cmdsize >= sizeof(macho::SegmentCommand64)) {
            macho::SegmentCommand64 sc{};
            std::memcpy(&sc, data + pos, sizeof(sc));
            ParsedSegment seg;
            seg.segname = read_fixed_str(sc.segname, 16);
            seg.vmaddr = sc.vmaddr;
            seg.vmsize = sc.vmsize;
            seg.fileoff = sc.fileoff;
            seg.filesize = sc.filesize;
            seg.maxprot = sc.maxprot;
            seg.initprot = sc.initprot;
            seg.flags = sc.flags;
            if (seg.segname == "__TEXT") {
                out_image.preferred_base = seg.vmaddr;
            }
            size_t spos = pos + sizeof(macho::SegmentCommand64);
            for (uint32_t j = 0; j < sc.nsects && spos + sizeof(macho::Section64) <= pos + lc.cmdsize; ++j) {
                macho::Section64 raw_sec{};
                std::memcpy(&raw_sec, data + spos, sizeof(raw_sec));
                ParsedSection ps;
                ps.sectname = read_fixed_str(raw_sec.sectname, 16);
                ps.segname = read_fixed_str(raw_sec.segname, 16);
                ps.addr = raw_sec.addr;
                ps.size = raw_sec.size;
                ps.offset = raw_sec.offset;
                ps.align = raw_sec.align;
                ps.flags = raw_sec.flags;
                ps.reserved1 = raw_sec.reserved1;
                ps.reserved2 = raw_sec.reserved2;
                seg.sections.push_back(std::move(ps));
                spos += sizeof(macho::Section64);
            }
            out_image.segments.push_back(std::move(seg));
        } else if ((lc.cmd == macho::kLcLoadDylib || lc.cmd == macho::kLcLoadWeakDylib ||
                    lc.cmd == macho::kLcReexportDylib || lc.cmd == macho::kLcLazyLoadDylib ||
                    lc.cmd == macho::kLcLoadUpwardDylib) &&
                   lc.cmdsize >= sizeof(macho::DylibCommand)) {
            macho::DylibCommand dc{};
            std::memcpy(&dc, data + pos, sizeof(dc));
            if (dc.dylib.name_offset < lc.cmdsize) {
                const char* str = reinterpret_cast<const char*>(data + pos + dc.dylib.name_offset);
                size_t maxlen = lc.cmdsize - dc.dylib.name_offset;
                ParsedDylib dl;
                dl.cmd = lc.cmd;
                dl.name = read_fixed_str(str, maxlen);
                dl.weak = (lc.cmd == macho::kLcLoadWeakDylib);
                dl.reexport = (lc.cmd == macho::kLcReexportDylib);
                out_image.dylibs.push_back(std::move(dl));
            }
        } else if (lc.cmd == macho::kLcRpath && lc.cmdsize >= 12) {
            uint32_t off = 0;
            std::memcpy(&off, data + pos + 8, 4);
            if (off < lc.cmdsize) {
                out_image.rpaths.push_back(read_fixed_str(reinterpret_cast<const char*>(data + pos + off), lc.cmdsize - off));
            }
        } else if (lc.cmd == macho::kLcMain && lc.cmdsize >= sizeof(macho::EntryPointCommand)) {
            macho::EntryPointCommand ep{};
            std::memcpy(&ep, data + pos, sizeof(ep));
            out_image.has_main = true;
            out_image.main_entryoff = ep.entryoff;
            out_image.main_stacksize = ep.stacksize;
        } else if (lc.cmd == macho::kLcSymtab && lc.cmdsize >= sizeof(macho::SymtabCommand)) {
            std::memcpy(&out_image.symtab, data + pos, sizeof(macho::SymtabCommand));
            out_image.has_symtab = true;
        } else if (lc.cmd == macho::kLcDysymtab && lc.cmdsize >= sizeof(macho::DysymtabCommand)) {
            std::memcpy(&out_image.dysymtab, data + pos, sizeof(macho::DysymtabCommand));
            out_image.has_dysymtab = true;
        } else if ((lc.cmd == macho::kLcDyldInfo || lc.cmd == macho::kLcDyldInfoOnly) &&
                   lc.cmdsize >= sizeof(macho::DyldInfoCommand)) {
            std::memcpy(&out_image.dyld_info, data + pos, sizeof(macho::DyldInfoCommand));
            out_image.has_dyld_info = true;
        } else if (lc.cmd == macho::kLcDyldChainedFixups && lc.cmdsize >= sizeof(macho::LinkeditDataCommand)) {
            std::memcpy(&out_image.chained_fixups, data + pos, sizeof(macho::LinkeditDataCommand));
            out_image.has_chained_fixups = true;
        } else if (lc.cmd == macho::kLcDataInCode && lc.cmdsize >= sizeof(macho::LinkeditDataCommand)) {
            std::memcpy(&out_image.data_in_code, data + pos, sizeof(macho::LinkeditDataCommand));
        } else if (lc.cmd == macho::kLcFunctionStarts && lc.cmdsize >= sizeof(macho::LinkeditDataCommand)) {
            std::memcpy(&out_image.function_starts, data + pos, sizeof(macho::LinkeditDataCommand));
        } else if (lc.cmd == macho::kLcDyldExportsTrie && lc.cmdsize >= sizeof(macho::LinkeditDataCommand)) {
            std::memcpy(&out_image.exports_trie, data + pos, sizeof(macho::LinkeditDataCommand));
            out_image.has_exports_trie = true;
        }

        pos += lc.cmdsize;
    }

    return true;
}

}  // namespace

}  // namespace machlator::loader
