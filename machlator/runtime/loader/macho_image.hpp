#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "macho_types.hpp"

namespace machlator::loader {

// The bytes of a Mach-O file while it is parsed and mapped. Normally a private read-only mapping of the whole file:
// the segments are copied out of the page cache and __LINKEDIT is mapped from the same descriptor, so the file never
// sits in anonymous memory (until the runtime audit of 2026-11-30 it was read into a zero-filled 157 MiB vector).
// When the file cannot be mapped it is read into a heap buffer that is not zero-filled first. Move-only; unmaps and
// closes the descriptor on reset() and destruction.
class FileBytes {
public:
    FileBytes() = default;
    ~FileBytes() { reset(); }
    FileBytes(FileBytes&& o) noexcept { *this = std::move(o); }
    FileBytes& operator=(FileBytes&& o) noexcept;
    FileBytes(const FileBytes&) = delete;
    FileBytes& operator=(const FileBytes&) = delete;

    // False with out_error set ("Cannot open Mach-O file: <path>" when it cannot be opened).
    bool open(const std::string& path, std::string& out_error);
    void adopt(std::vector<uint8_t> bytes);  // bytes already in memory (parse_macho_bytes): no descriptor
    void reset();

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }
    int fd() const { return fd_; }  // the open file while it is held, -1 otherwise
    bool file_mapped() const { return map_ != nullptr; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    int fd_ = -1;
    void* map_ = nullptr;                // mmap of the whole file
    std::unique_ptr<uint8_t[]> heap_;    // read fallback when mmap fails
    std::vector<uint8_t> vec_;           // adopt()
};

struct ParsedSection {
    std::string segname;
    std::string sectname;
    uint64_t addr = 0;
    uint64_t size = 0;
    uint32_t offset = 0;
    uint32_t align = 0;
    uint32_t flags = 0;
    uint32_t reserved1 = 0;
    uint32_t reserved2 = 0;
};

struct ParsedSegment {
    std::string segname;
    uint64_t vmaddr = 0;
    uint64_t vmsize = 0;
    uint64_t fileoff = 0;
    uint64_t filesize = 0;
    uint32_t maxprot = 0;
    uint32_t initprot = 0;
    uint32_t flags = 0;
    std::vector<ParsedSection> sections;
};

struct ParsedDylib {
    uint32_t cmd = 0;
    std::string name;
    bool weak = false;
    bool reexport = false;
};

struct ParsedImage {
    std::string path;
    FileBytes file;
    uint64_t slice_offset = 0;
    uint64_t slice_size = 0;

    macho::MachHeader64 header{};
    uint64_t preferred_base = 0;  // __TEXT vmaddr
    bool has_main = false;
    uint64_t main_entryoff = 0;
    uint64_t main_stacksize = 0;

    std::vector<ParsedSegment> segments;
    std::vector<ParsedDylib> dylibs;
    std::vector<std::string> rpaths;

    bool has_symtab = false;
    macho::SymtabCommand symtab{};
    bool has_dysymtab = false;
    macho::DysymtabCommand dysymtab{};
    bool has_dyld_info = false;
    macho::DyldInfoCommand dyld_info{};
    bool has_chained_fixups = false;
    macho::LinkeditDataCommand chained_fixups{};
    macho::LinkeditDataCommand data_in_code{};  // LC_DATA_IN_CODE; datasize 0: none
    macho::LinkeditDataCommand function_starts{};  // LC_FUNCTION_STARTS; datasize 0: none
    bool has_exports_trie = false;
    macho::LinkeditDataCommand exports_trie{};

    // Once the segments are mapped the file is let go (release_file_bytes): from then on only file offsets inside
    // __LINKEDIT may be read through slice_data() (fixup opcodes / chains, exports trie, symbol and string tables),
    // and they come from the mapped segment, as in dyld. linkedit_bias = mapped __LINKEDIT start - its file offset.
    const uint8_t* linkedit_bias = nullptr;

    const uint8_t* slice_data() const { return linkedit_bias ? linkedit_bias : file.data() + slice_offset; }
    bool file_bytes_released() const { return linkedit_bias != nullptr; }
    // Drops `file`. `mapped_linkedit` is the host address of the mapped __LINKEDIT segment. Returns false (and keeps
    // the file) when a table read during or after mapping is not inside __LINKEDIT.
    bool release_file_bytes(const uint8_t* mapped_linkedit);
    const ParsedSection* find_section(const char* seg, const char* sect) const;

    // Looks up an exported symbol offset (relative to preferred_base) in export trie or symtab.
    bool find_export(const std::string& symbol_name, uint64_t& out_vm_offset, bool& out_is_weak) const;
    // Enumerates all non-reexport symbols in the dyld exports trie (relative to preferred_base).
    void for_each_trie_export(const std::function<void(const std::string& name, uint64_t vm_offset, bool is_weak)>& cb) const;
};

bool parse_macho_file(const std::string& path, ParsedImage& out_image, std::string& out_error);
bool parse_macho_bytes(const std::string& name, std::vector<uint8_t> bytes, ParsedImage& out_image, std::string& out_error);

uint64_t read_uleb128(const uint8_t*& p, const uint8_t* end);
int64_t read_sleb128(const uint8_t*& p, const uint8_t* end);

}  // namespace machlator::loader
