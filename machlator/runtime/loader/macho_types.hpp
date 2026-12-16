#pragma once

#include <cstdint>

namespace machlator::macho {

// Mach-O header magic & CPU types
inline constexpr uint32_t kMhMagic64 = 0xFEEDFACFu;
inline constexpr uint32_t kFatMagic = 0xCAFEBABEu;
inline constexpr uint32_t kFatCigam = 0xBEBAFECAu;
inline constexpr uint32_t kCpuTypeArm64 = 0x0100000Cu;

inline constexpr uint32_t kMhExecute = 0x2u;
inline constexpr uint32_t kMhDylib = 0x6u;
inline constexpr uint32_t kMhPie = 0x200000u;

// Load command IDs
inline constexpr uint32_t kLcReqDyld = 0x80000000u;
inline constexpr uint32_t kLcSymtab = 0x02u;
inline constexpr uint32_t kLcDysymtab = 0x0Bu;
inline constexpr uint32_t kLcLoadDylib = 0x0Cu;
inline constexpr uint32_t kLcIdDylib = 0x0Du;
inline constexpr uint32_t kLcLoadWeakDylib = 0x18u | kLcReqDyld;
inline constexpr uint32_t kLcSegment64 = 0x19u;
inline constexpr uint32_t kLcUuid = 0x1Bu;
inline constexpr uint32_t kLcRpath = 0x1Cu | kLcReqDyld;
inline constexpr uint32_t kLcReexportDylib = 0x1Fu | kLcReqDyld;
inline constexpr uint32_t kLcLazyLoadDylib = 0x20u;
inline constexpr uint32_t kLcDyldInfo = 0x22u;
inline constexpr uint32_t kLcDyldInfoOnly = 0x22u | kLcReqDyld;
inline constexpr uint32_t kLcLoadUpwardDylib = 0x23u | kLcReqDyld;
inline constexpr uint32_t kLcFunctionStarts = 0x26u;
inline constexpr uint32_t kLcMain = 0x28u | kLcReqDyld;
inline constexpr uint32_t kLcBuildVersion = 0x32u;
inline constexpr uint32_t kLcDyldExportsTrie = 0x33u | kLcReqDyld;
inline constexpr uint32_t kLcDyldChainedFixups = 0x34u | kLcReqDyld;
inline constexpr uint32_t kLcDataInCode = 0x29u;

// Section types (lower byte of section_64::flags)
inline constexpr uint32_t kSectionTypeMask = 0x000000FFu;
inline constexpr uint32_t kSZeroFill = 0x01u;
inline constexpr uint32_t kSThreadLocalRegular = 0x11u;
inline constexpr uint32_t kSThreadLocalZeroFill = 0x12u;
inline constexpr uint32_t kSThreadLocalVariables = 0x13u;
inline constexpr uint32_t kSModInitFuncPointers = 0x09u;
inline constexpr uint32_t kSModTermFuncPointers = 0x0Au;
inline constexpr uint32_t kSInitFuncOffsets = 0x16u;

// Protection flags
inline constexpr uint32_t kVmProtRead = 0x1u;
inline constexpr uint32_t kVmProtWrite = 0x2u;
inline constexpr uint32_t kVmProtExecute = 0x4u;

// Chained fixups pointer formats (from mach-o/fixup-chains.h)
inline constexpr uint16_t kDyldChainedPtrArm64e = 1;
inline constexpr uint16_t kDyldChainedPtr64 = 2;
inline constexpr uint16_t kDyldChainedPtr64Offset = 6;
inline constexpr uint16_t kDyldChainedPtrStartNone = 0xFFFFu;
inline constexpr uint16_t kDyldChainedPtrStartMulti = 0x8000u;

// Chained import formats
inline constexpr uint32_t kDyldChainedImport = 1;
inline constexpr uint32_t kDyldChainedImportAddend = 2;
inline constexpr uint32_t kDyldChainedImportAddend64 = 3;

// Special library ordinals (signed int8 in 8-bit format)
inline constexpr int32_t kOrdinalSelf = 0;
inline constexpr int32_t kOrdinalMainExecutable = -1;  // 0xFF
inline constexpr int32_t kOrdinalFlatLookup = -2;      // 0xFE
inline constexpr int32_t kOrdinalWeakLookup = -3;      // 0xFD

// nlist_64 flags
inline constexpr uint8_t kNStab = 0xE0u;
inline constexpr uint8_t kNType = 0x0Eu;
inline constexpr uint8_t kNExt = 0x01u;
inline constexpr uint8_t kNUndf = 0x00u;
inline constexpr uint8_t kNSect = 0x0Eu;
inline constexpr uint16_t kNWeakRef = 0x0040u;
inline constexpr uint16_t kNWeakDef = 0x0080u;

// Bind opcodes (classic LC_DYLD_INFO_ONLY, used by libBink2/libGalaxy/libREDGalaxy64)
inline constexpr uint8_t kBindOpcodeMask = 0xF0u;
inline constexpr uint8_t kBindImmediateMask = 0x0Fu;
inline constexpr uint8_t kBindOpcodeDone = 0x00u;
inline constexpr uint8_t kBindOpcodeSetDylibOrdinalImm = 0x10u;
inline constexpr uint8_t kBindOpcodeSetDylibOrdinalUleb = 0x20u;
inline constexpr uint8_t kBindOpcodeSetDylibSpecialImm = 0x30u;
inline constexpr uint8_t kBindOpcodeSetSymbolTrailingFlagsImm = 0x40u;
inline constexpr uint8_t kBindOpcodeSetTypeImm = 0x50u;
inline constexpr uint8_t kBindOpcodeSetAddendSleb = 0x60u;
inline constexpr uint8_t kBindOpcodeSetSegmentAndOffsetUleb = 0x70u;
inline constexpr uint8_t kBindOpcodeAddAddrUleb = 0x80u;
inline constexpr uint8_t kBindOpcodeDoBind = 0x90u;
inline constexpr uint8_t kBindOpcodeDoBindAddAddrUleb = 0xA0u;
inline constexpr uint8_t kBindOpcodeDoBindAddAddrImmScaled = 0xB0u;
inline constexpr uint8_t kBindOpcodeDoBindUlebTimesSkippingUleb = 0xC0u;

// Rebase opcodes
inline constexpr uint8_t kRebaseOpcodeMask = 0xF0u;
inline constexpr uint8_t kRebaseImmediateMask = 0x0Fu;
inline constexpr uint8_t kRebaseOpcodeDone = 0x00u;
inline constexpr uint8_t kRebaseOpcodeSetTypeImm = 0x10u;
inline constexpr uint8_t kRebaseOpcodeSetSegmentAndOffsetUleb = 0x20u;
inline constexpr uint8_t kRebaseOpcodeAddAddrUleb = 0x30u;
inline constexpr uint8_t kRebaseOpcodeAddAddrImmScaled = 0x40u;
inline constexpr uint8_t kRebaseOpcodeDoRebaseImmTimes = 0x50u;
inline constexpr uint8_t kRebaseOpcodeDoRebaseUlebTimes = 0x60u;
inline constexpr uint8_t kRebaseOpcodeDoRebaseAddAddrUleb = 0x70u;
inline constexpr uint8_t kRebaseOpcodeDoRebaseUlebTimesSkippingUleb = 0x80u;

#pragma pack(push, 1)

struct MachHeader64 {
    uint32_t magic;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint32_t flags;
    uint32_t reserved;
};

struct LoadCommand {
    uint32_t cmd;
    uint32_t cmdsize;
};

struct SegmentCommand64 {
    uint32_t cmd;
    uint32_t cmdsize;
    char segname[16];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t maxprot;
    uint32_t initprot;
    uint32_t nsects;
    uint32_t flags;
};

struct Section64 {
    char sectname[16];
    char segname[16];
    uint64_t addr;
    uint64_t size;
    uint32_t offset;
    uint32_t align;
    uint32_t reloff;
    uint32_t nreloc;
    uint32_t flags;
    uint32_t reserved1;
    uint32_t reserved2;
    uint32_t reserved3;
};

struct Dylib {
    uint32_t name_offset;
    uint32_t timestamp;
    uint32_t current_version;
    uint32_t compatibility_version;
};

struct DylibCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    Dylib dylib;
};

struct EntryPointCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint64_t entryoff;
    uint64_t stacksize;
};

struct SymtabCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
};

struct DysymtabCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t ilocalsym;
    uint32_t nlocalsym;
    uint32_t iextdefsym;
    uint32_t nextdefsym;
    uint32_t iundefsym;
    uint32_t nundefsym;
    uint32_t tocoff;
    uint32_t ntoc;
    uint32_t modtaboff;
    uint32_t nmodtab;
    uint32_t extrefsymoff;
    uint32_t nextrefsyms;
    uint32_t indirectsymoff;
    uint32_t nindirectsyms;
    uint32_t extreloff;
    uint32_t nextrel;
    uint32_t locreloff;
    uint32_t nlocrel;
};

struct DyldInfoCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t rebase_off;
    uint32_t rebase_size;
    uint32_t bind_off;
    uint32_t bind_size;
    uint32_t weak_bind_off;
    uint32_t weak_bind_size;
    uint32_t lazy_bind_off;
    uint32_t lazy_bind_size;
    uint32_t export_off;
    uint32_t export_size;
};

struct LinkeditDataCommand {
    uint32_t cmd;
    uint32_t cmdsize;
    uint32_t dataoff;
    uint32_t datasize;
};

struct Nlist64 {
    uint32_t n_strx;
    uint8_t n_type;
    uint8_t n_sect;
    uint16_t n_desc;
    uint64_t n_value;
};

struct DyldChainedFixupsHeader {
    uint32_t fixups_version;
    uint32_t starts_offset;
    uint32_t imports_offset;
    uint32_t symbols_offset;
    uint32_t imports_count;
    uint32_t imports_format;
    uint32_t symbols_format;
};

struct DyldChainedStartsInImage {
    uint32_t seg_count;
    // followed by uint32_t seg_info_offset[seg_count]
};

struct DyldChainedStartsInSegment {
    uint32_t size;
    uint16_t page_size;
    uint16_t pointer_format;
    uint64_t segment_offset;
    uint32_t max_valid_pointer;
    uint16_t page_count;
    // followed by uint16_t page_start[page_count]
};

struct TlvDescriptor {
    void* (*thunk)(TlvDescriptor*);
    uint64_t key;
    uint64_t offset;
};

#pragma pack(pop)

}  // namespace machlator::macho
