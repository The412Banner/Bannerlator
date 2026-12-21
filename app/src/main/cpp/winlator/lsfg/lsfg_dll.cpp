// See lsfg_dll.h. PE resource walk + on-device SPIR-V cache for the Lossless
// Scaling frame-generation chain.
//
// Derived from WinNative's lsfg_dll.c (GPL-3.0-or-later), LSFG port credited to
// Camille LaVey / the Eden Emulator Project, following upstream lsfg-vk
// (PancakeTAS). Bannerlator is GPL-3.0.

#include "lsfg_dll.h"
#include "lsfg_dxbc.h"
#include "fp16/lsfg4_fp16.h"

#include <android/log.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>

#define LOG_TAG "LsfgDll"
#define LSFG_LOGI(...) __android_log_print(ANDROID_LOG_INFO,  LOG_TAG, __VA_ARGS__)
#define LSFG_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)

namespace lsfg {
namespace {

// ---- PE constants ---------------------------------------------------------
constexpr uint16_t kDosMagic       = 0x5A4Du;   // "MZ"
constexpr uint32_t kPeSignature    = 0x00004550u; // "PE\0\0"
constexpr uint16_t kPe32Magic      = 0x010Bu;
constexpr uint16_t kPe32PlusMagic  = 0x020Bu;

constexpr size_t kDosLfanewOffset        = 0x3Cu;
constexpr size_t kCoffHeaderSize         = 20u;
constexpr size_t kOptionalHeaderSizeOff  = 16u;
constexpr size_t kDataDirectoryEntrySize = 8u;
constexpr size_t kDataDirectoryOffPe32   = 96u;
constexpr size_t kDataDirectoryOffPe32P  = 112u;
constexpr size_t kResourceDirectoryIndex = 2u;
constexpr size_t kSectionHeaderSize      = 40u;

constexpr size_t   kResourceDirectorySize   = 16u;
constexpr size_t   kResourceNamedCountOff   = 12u;
constexpr size_t   kResourceIdCountOff      = 14u;
constexpr size_t   kResourceEntrySize       = 8u;
constexpr uint32_t kResourceSubdirectoryBit = 0x80000000u;
constexpr uint32_t kResourceTypeRcData      = 10u;

// ---- SPIR-V constants -----------------------------------------------------
constexpr uint32_t kSpirvMagic          = 0x07230203u;
constexpr size_t   kSpirvHeaderWords    = 5u;
constexpr uint32_t kSpirvWordCountShift = 16u;
constexpr uint32_t kSpirvOpcodeMask     = 0xFFFFu;
constexpr uint32_t kSpirvOpFunction     = 54u;
constexpr uint32_t kSpirvOpDecorate     = 71u;
constexpr uint32_t kDecorationBinding       = 33u;
constexpr uint32_t kDecorationDescriptorSet = 34u;
constexpr size_t   kDecorationLiteralWord   = 3u;

constexpr uint32_t kVariantFp16Offset = 49u;
constexpr uint32_t kVariantFp32Offset = 98u;

constexpr uint32_t kMaxResourceId = 512u;
constexpr size_t   kMaxSpirvWords = 16u * 1024u * 1024u;

constexpr uint32_t kCacheMagic   = 0x4C534642u;  // "BFSL" little-endian
// 3: as 2, and the list may also carry half-precision copies of the 3.1 chain
// (kLsfg31Fp16IdBase + id). 2: the header is followed by CacheExt and the module
// list may carry LSFG 4 (ids 401-432 and kLsfg4Fp16IdBase + id). 1: the 25
// modules of the 3.1 chain only.
constexpr uint32_t kCacheVersion   = 3u;
constexpr uint32_t kCacheVersionV2 = 2u;
constexpr uint32_t kCacheVersionV1 = 1u;

struct CacheHeader {
    uint32_t magic;
    uint32_t version;
    uint64_t sourceSize;
    uint64_t sourceHash;
    uint32_t moduleCount;
    uint32_t variant;
};

// Version 2 only, right after the header.
struct CacheExt {
    uint32_t lsfg4State;   // Lsfg4State
    uint32_t lsfg4Fp32;    // LSFG 4 modules at full precision (0 or 32)
    uint32_t lsfg4Fp16;    // stages that also have a half-precision module
    uint32_t fp16Abi;      // liblsfg4fp16.so ABI used, 0 = the library was not there
};
static_assert(sizeof(CacheHeader) == 32 && sizeof(CacheExt) == 16, "cache layout");

struct PeSection {
    uint32_t virtualAddress = 0;
    uint32_t virtualSize    = 0;
    uint32_t rawAddress     = 0;
    uint32_t rawSize        = 0;
};

// Read-only mapping of the DLL. Closes itself; the DLL is never executed.
class PeImage {
public:
    ~PeImage() { close(); }

    bool open(const std::string& path) {
        fd_ = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd_ < 0) return false;
        struct stat info{};
        if (fstat(fd_, &info) != 0 || info.st_size <= 0) { close(); return false; }
        size_ = (size_t)info.st_size;
        void* m = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (m == MAP_FAILED) { close(); return false; }
        data_ = (const uint8_t*)m;
        return true;
    }

    void close() {
        if (data_) { munmap((void*)data_, size_); data_ = nullptr; }
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
        size_ = 0;
        sections_.clear();
    }

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

    bool readU16(size_t off, uint16_t& out) const {
        if (off > size_ || size_ - off < sizeof(uint16_t)) return false;
        memcpy(&out, data_ + off, sizeof(uint16_t));
        return true;
    }
    bool readU32(size_t off, uint32_t& out) const {
        if (off > size_ || size_ - off < sizeof(uint32_t)) return false;
        memcpy(&out, data_ + off, sizeof(uint32_t));
        return true;
    }

    bool findPeHeader(size_t& outOffset) const {
        uint16_t dos = 0;
        if (!readU16(0, dos) || dos != kDosMagic) return false;
        uint32_t peOff = 0;
        if (!readU32(kDosLfanewOffset, peOff)) return false;
        uint32_t sig = 0;
        if (!readU32(peOff, sig) || sig != kPeSignature) return false;
        outOffset = (size_t)peOff;
        return true;
    }

    bool readSections(size_t peOffset) {
        uint16_t count = 0, optSize = 0;
        if (!readU16(peOffset + 4 + 2, count) ||
            !readU16(peOffset + 4 + kOptionalHeaderSizeOff, optSize)) return false;
        if (count == 0) return false;

        sections_.assign(count, PeSection{});
        const size_t table = peOffset + 4 + kCoffHeaderSize + optSize;
        for (uint16_t i = 0; i < count; i++) {
            const size_t off = table + (size_t)i * kSectionHeaderSize;
            PeSection& s = sections_[i];
            if (!readU32(off + 8,  s.virtualSize)    ||
                !readU32(off + 12, s.virtualAddress) ||
                !readU32(off + 16, s.rawSize)        ||
                !readU32(off + 20, s.rawAddress)) { sections_.clear(); return false; }
        }
        return true;
    }

    bool rvaToOffset(uint32_t rva, size_t& outOffset) const {
        for (const PeSection& s : sections_) {
            const uint32_t span = s.virtualSize > s.rawSize ? s.virtualSize : s.rawSize;
            if (span == 0 || rva < s.virtualAddress) continue;
            const uint32_t rel = rva - s.virtualAddress;
            if (rel < span) { outOffset = (size_t)s.rawAddress + rel; return true; }
        }
        return false;
    }

private:
    int             fd_   = -1;
    const uint8_t*  data_ = nullptr;
    size_t          size_ = 0;
    std::vector<PeSection> sections_;
};

// RCDATA id -> blob, for the ids we care about.
struct ResourceTable {
    const uint8_t* data[kMaxResourceId] = {};
    uint32_t       size[kMaxResourceId] = {};
};

uint64_t fnv1a64(const uint8_t* data, size_t size) {
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < size; i++) {
        hash ^= (uint64_t)data[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

bool resourceEntryCount(const PeImage& img, size_t dirOffset, size_t& outTotal) {
    uint16_t named = 0, ids = 0;
    if (!img.readU16(dirOffset + kResourceNamedCountOff, named) ||
        !img.readU16(dirOffset + kResourceIdCountOff, ids)) return false;
    outTotal = (size_t)named + (size_t)ids;
    return true;
}

bool resourceEntryAt(const PeImage& img, size_t dirOffset, size_t index,
                     uint32_t& outId, uint32_t& outOffset,
                     bool& outIsDirectory, bool& outIsNamed) {
    const size_t off = dirOffset + kResourceDirectorySize + index * kResourceEntrySize;
    uint32_t name = 0, data = 0;
    if (!img.readU32(off, name) || !img.readU32(off + 4, data)) return false;
    outId          = name & ~kResourceSubdirectoryBit;
    outOffset      = data & ~kResourceSubdirectoryBit;
    outIsDirectory = (data & kResourceSubdirectoryBit) != 0;
    outIsNamed     = (name & kResourceSubdirectoryBit) != 0;
    return true;
}

bool resourceReadLeaf(const PeImage& img, size_t leafOffset,
                      const uint8_t*& outData, uint32_t& outSize) {
    uint32_t rva = 0, size = 0;
    if (!img.readU32(leafOffset, rva) || !img.readU32(leafOffset + 4, size) || size == 0)
        return false;
    size_t dataOffset = 0;
    if (!img.rvaToOffset(rva, dataOffset)) return false;
    if (dataOffset > img.size() || img.size() - dataOffset < size) return false;
    outData = img.data() + dataOffset;
    outSize = size;
    return true;
}

// Walk type -> name -> language and keep the first language of every RCDATA id.
bool collectRcData(const PeImage& img, size_t resourceBase, ResourceTable& out) {
    size_t typeTotal = 0;
    if (!resourceEntryCount(img, resourceBase, typeTotal)) return false;

    for (size_t t = 0; t < typeTotal; t++) {
        uint32_t typeId = 0, typeOffset = 0;
        bool typeIsDir = false, typeIsNamed = false;
        if (!resourceEntryAt(img, resourceBase, t, typeId, typeOffset, typeIsDir, typeIsNamed))
            return false;
        if (typeIsNamed || typeId != kResourceTypeRcData || !typeIsDir) continue;

        const size_t nameBase = resourceBase + typeOffset;
        size_t nameTotal = 0;
        if (!resourceEntryCount(img, nameBase, nameTotal)) return false;

        for (size_t n = 0; n < nameTotal; n++) {
            uint32_t nameId = 0, nameOffset = 0;
            bool nameIsDir = false, nameIsNamed = false;
            if (!resourceEntryAt(img, nameBase, n, nameId, nameOffset, nameIsDir, nameIsNamed))
                return false;
            if (nameIsNamed || !nameIsDir || nameId >= kMaxResourceId) continue;

            const size_t langBase = resourceBase + nameOffset;
            size_t langTotal = 0;
            if (!resourceEntryCount(img, langBase, langTotal)) return false;

            for (size_t l = 0; l < langTotal; l++) {
                uint32_t langId = 0, langOffset = 0;
                bool langIsDir = false, langIsNamed = false;
                if (!resourceEntryAt(img, langBase, l, langId, langOffset, langIsDir, langIsNamed))
                    return false;
                if (langIsDir) continue;

                const uint8_t* blob = nullptr;
                uint32_t blobSize = 0;
                if (!resourceReadLeaf(img, resourceBase + langOffset, blob, blobSize)) continue;
                out.data[nameId] = blob;
                out.size[nameId] = blobSize;
                break;   // first language wins
            }
        }
    }
    return true;
}

DllStatus parseResources(PeImage& img, ResourceTable& table) {
    size_t peOffset = 0;
    if (!img.findPeHeader(peOffset)) return DllStatus::NotPortableExecutable;
    if (!img.readSections(peOffset)) return DllStatus::NotPortableExecutable;

    uint16_t optionalMagic = 0;
    const size_t optionalHeaderOffset = peOffset + 4 + kCoffHeaderSize;
    if (!img.readU16(optionalHeaderOffset, optionalMagic)) return DllStatus::NotPortableExecutable;

    size_t dataDirectory = 0;
    if (optionalMagic == kPe32Magic)          dataDirectory = optionalHeaderOffset + kDataDirectoryOffPe32;
    else if (optionalMagic == kPe32PlusMagic) dataDirectory = optionalHeaderOffset + kDataDirectoryOffPe32P;
    else return DllStatus::NotPortableExecutable;

    uint32_t resourceRva = 0;
    if (!img.readU32(dataDirectory + kResourceDirectoryIndex * kDataDirectoryEntrySize, resourceRva)
        || resourceRva == 0) {
        return DllStatus::MissingShaders;
    }

    size_t resourceBase = 0;
    if (!img.rvaToOffset(resourceRva, resourceBase)) return DllStatus::MissingShaders;
    if (!collectRcData(img, resourceBase, table)) return DllStatus::MissingShaders;
    return DllStatus::Ok;
}

// ---- SPIR-V adoption (precompiled-variant path) ---------------------------

bool isSpirvModule(const uint8_t* blob, uint32_t size) {
    if (!blob || size < kSpirvHeaderWords * sizeof(uint32_t)) return false;
    if (size % sizeof(uint32_t) != 0) return false;
    uint32_t magic = 0;
    memcpy(&magic, blob, sizeof(magic));
    return magic == kSpirvMagic;
}

uint32_t lookupDescriptorSet(const std::vector<uint32_t>& w, uint32_t targetId) {
    size_t off = kSpirvHeaderWords;
    while (off < w.size()) {
        const uint32_t length = w[off] >> kSpirvWordCountShift;
        const uint32_t opcode = w[off] & kSpirvOpcodeMask;
        if (length == 0 || off + length > w.size()) break;
        if (opcode == kSpirvOpFunction) break;
        if (opcode == kSpirvOpDecorate && length >= 4 &&
            w[off + 2] == kDecorationDescriptorSet && w[off + 1] == targetId) {
            return w[off + 3];
        }
        off += length;
    }
    return 0;
}

// Precompiled blobs are renumbered into set/binding order — that is the
// convention they were built with. The DXBC path uses encounter order instead
// (see lsfg_dxbc), which is what DXVK's output pairs with. Do not merge them.
bool renumberBindingsSetOrder(std::vector<uint32_t>& w) {
    struct Slot { uint32_t set; uint32_t binding; size_t literalOffset; };
    std::vector<Slot> slots;

    size_t off = kSpirvHeaderWords;
    while (off < w.size()) {
        const uint32_t length = w[off] >> kSpirvWordCountShift;
        const uint32_t opcode = w[off] & kSpirvOpcodeMask;
        if (length == 0 || off + length > w.size()) return false;
        if (opcode == kSpirvOpFunction) break;
        if (opcode == kSpirvOpDecorate && length >= 4 && w[off + 2] == kDecorationBinding) {
            slots.push_back(Slot{ lookupDescriptorSet(w, w[off + 1]),
                                  w[off + 3],
                                  off + kDecorationLiteralWord });
        }
        off += length;
    }
    if (slots.empty()) return true;

    std::sort(slots.begin(), slots.end(), [](const Slot& a, const Slot& b) {
        return a.set != b.set ? a.set < b.set : a.binding < b.binding;
    });
    for (size_t i = 0; i < slots.size(); i++) w[slots[i].literalOffset] = (uint32_t)i;
    return true;
}

bool adoptSpirv(const uint8_t* blob, uint32_t size, std::vector<uint32_t>& outWords) {
    if (!isSpirvModule(blob, size)) return false;
    const size_t wordCount = size / sizeof(uint32_t);
    if (wordCount > kMaxSpirvWords) return false;

    outWords.resize(wordCount);
    memcpy(outWords.data(), blob, wordCount * sizeof(uint32_t));
    if (!renumberBindingsSetOrder(outWords)) { outWords.clear(); return false; }
    return true;
}

bool hasNativeVariant(const ResourceTable& t, uint32_t variantOffset) {
    for (uint32_t id : shaderIds()) {
        const uint32_t vid = id + variantOffset;
        if (vid >= kMaxResourceId) return false;
        if (!isSpirvModule(t.data[vid], t.size[vid])) return false;
    }
    return true;
}

bool hasBaseChain(const ResourceTable& t) {
    for (uint32_t id : shaderIds()) {
        if (id >= kMaxResourceId || t.data[id] == nullptr) return false;
    }
    return true;
}

Variant selectVariant(const ResourceTable& t, bool preferFp16) {
    if (preferFp16 && hasNativeVariant(t, kVariantFp16Offset)) return Variant::SpirvFp16;
    if (hasNativeVariant(t, kVariantFp32Offset)) return Variant::SpirvFp32;
    if (hasNativeVariant(t, kVariantFp16Offset)) return Variant::SpirvFp16;
    return Variant::None;
}

uint32_t variantOffset(Variant v) {
    return v == Variant::SpirvFp16 ? kVariantFp16Offset : kVariantFp32Offset;
}

bool writeCache(const std::string& cachePath, const CacheHeader& header, const CacheExt& ext,
                const ModuleSet& set) {
    const std::string tempPath = cachePath + ".tmp";
    FILE* f = fopen(tempPath.c_str(), "wb");
    if (!f) return false;

    bool ok = fwrite(&header, sizeof(header), 1, f) == 1
           && fwrite(&ext, sizeof(ext), 1, f) == 1;
    for (size_t i = 0; ok && i < set.modules.size(); i++) {
        const Module& m = set.modules[i];
        const uint32_t wordCount = (uint32_t)m.words.size();
        ok = fwrite(&m.id, sizeof(m.id), 1, f) == 1
          && fwrite(&wordCount, sizeof(wordCount), 1, f) == 1
          && fwrite(m.words.data(), sizeof(uint32_t), wordCount, f) == wordCount;
    }
    if (ok) ok = fflush(f) == 0;
    if (ok) ok = fsync(fileno(f)) == 0;
    fclose(f);

    // Temp file + rename, so a failed or interrupted build can never leave a
    // half-written cache that would later be loaded as if it were complete.
    if (!ok || rename(tempPath.c_str(), cachePath.c_str()) != 0) {
        unlink(tempPath.c_str());
        return false;
    }
    return true;
}

bool readCacheHeader(const std::string& cachePath, CacheHeader& out) {
    FILE* f = fopen(cachePath.c_str(), "rb");
    if (!f) return false;
    const bool ok = fread(&out, sizeof(out), 1, f) == 1;
    fclose(f);
    return ok && out.magic == kCacheMagic
        && (out.version == kCacheVersion || out.version == kCacheVersionV2 || out.version == kCacheVersionV1);
}

// ---- LSFG 4 ---------------------------------------------------------------

// Lossless Scaling runs image preparation (401), synthesis (404) and the shared upsampling
// stage (432) at full precision; every other stage asks for reduced (MAKO keepsLsfg40Fp32,
// LSFG4-Android keeps_fp32).
bool lsfg4KeepsFp32(uint32_t id) { return id == 401u || id == 404u || id == 432u; }

// SPIR-V header version word, as LSFG4-Android sets it for the LSFG 4 modules: the translator
// writes 1.6 that uses the Vulkan memory model without an extension (core since 1.5) and
// scalar-condition OpSelect (since 1.4), so 1.5 is the lowest version valid for it.
constexpr uint32_t kLsfg4SpirvVersion = 0x00010500u;

struct Fp16Lib {
    lsfg4_fp16_version_fn  version  = nullptr;
    lsfg4_fp16_convert_fn  convert  = nullptr;
    lsfg4_fp16_validate_fn validate = nullptr;
    lsfg4_fp16_free_fn     release  = nullptr;
    int abi = 0;
};

// liblsfg4fp16.so from the app's native libraries, loaded once; abi 0 when it is not there.
const Fp16Lib& fp16Lib() {
    static const Fp16Lib lib = [] {
        Fp16Lib l;
        void* h = dlopen("liblsfg4fp16.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            LSFG_LOGI("LSFG 4: liblsfg4fp16.so not loaded (%s): no half precision, no validation", dlerror());
            return l;
        }
        auto abi = (lsfg4_fp16_abi_fn)dlsym(h, "lsfg4_fp16_abi");
        l.version  = (lsfg4_fp16_version_fn)dlsym(h, "lsfg4_fp16_version");
        l.convert  = (lsfg4_fp16_convert_fn)dlsym(h, "lsfg4_fp16_convert");
        l.validate = (lsfg4_fp16_validate_fn)dlsym(h, "lsfg4_fp16_validate");
        l.release  = (lsfg4_fp16_free_fn)dlsym(h, "lsfg4_fp16_free");
        if (!abi || abi() != LSFG4_FP16_ABI || !l.version || !l.convert || !l.validate || !l.release) {
            LSFG_LOGE("LSFG 4: liblsfg4fp16.so has the wrong interface; not used");
            return Fp16Lib{};
        }
        l.abi = LSFG4_FP16_ABI;
        LSFG_LOGI("LSFG 4: half precision by %s", l.version());
        return l;
    }();
    return lib;
}

struct Lsfg4Result {
    Lsfg4State state = Lsfg4State::Absent;
    std::vector<Module> fp32;   // ids 401-432
    std::vector<Module> fp16;   // ids kLsfg4Fp16IdBase + id
    uint32_t fp16Abi = 0;
};

uint32_t lsfg4Present(const ResourceTable& t) {
    uint32_t n = 0;
    for (uint32_t id = kLsfg4First; id <= kLsfg4Last; id++) n += t.data[id] != nullptr ? 1u : 0u;
    return n;
}

const char* fp16StatusName(int status) {
    switch (status) {
        case LSFG4_FP16_OK:              return "ok";
        case LSFG4_FP16_BAD_INPUT:       return "not SPIR-V";
        case LSFG4_FP16_RELAX_FAILED:    return "relax passes failed";
        case LSFG4_FP16_ANALYSIS_FAILED: return "precision analysis failed";
        case LSFG4_FP16_CONVERT_FAILED:  return "half conversion failed";
        case LSFG4_FP16_INVALID:         return "converted module invalid";
        case LSFG4_FP16_NO_HALF_MATH:    return "no half arithmetic";
    }
    return "unknown";
}

// Half precision of every module in `inputs` that `keep` does not exclude, spread over up to 8
// cores (half precision takes seconds of CPU time). Empty where a module was not converted;
// `status` says why.
std::vector<std::vector<uint32_t>> convertHalf(const Fp16Lib& lib, const std::vector<std::vector<uint32_t>>& inputs,
                                               const std::vector<bool>& keep, std::vector<int>& status) {
    std::vector<std::vector<uint32_t>> half(inputs.size());
    status.assign(inputs.size(), LSFG4_FP16_OK);
    std::atomic<size_t> next{0};
    const auto work = [&] {
        for (size_t i = next++; i < inputs.size(); i = next++) {
            if (keep[i]) continue;
            uint32_t* out = nullptr;
            size_t outCount = 0;
            status[i] = lib.convert(inputs[i].data(), inputs[i].size(), &out, &outCount);
            if (status[i] == LSFG4_FP16_OK && out && outCount >= 5) half[i].assign(out, out + outCount);
            if (out) lib.release(out);
        }
    };
    unsigned threads = std::thread::hardware_concurrency();
    threads = std::max(1u, std::min(threads, 8u));
    std::vector<std::thread> pool;
    for (unsigned i = 1; i < threads; i++) pool.emplace_back(work);
    work();
    for (auto& th : pool) th.join();
    return half;
}

Lsfg4Result buildLsfg4(const ResourceTable& t) {
    Lsfg4Result r;
    const uint32_t present = lsfg4Present(t);
    if (present == 0) return r;
    if (present != kLsfg4Count) {
        LSFG_LOGE("LSFG 4: the DLL has %u of the %u shaders; LSFG 4 left out", present, kLsfg4Count);
        r.state = Lsfg4State::Incomplete;
        return r;
    }
    const auto started = std::chrono::steady_clock::now();
    r.fp32.reserve(kLsfg4Count);
    for (uint32_t id = kLsfg4First; id <= kLsfg4Last; id++) {
        Module m;
        m.id = id;
        if (!translateDxbc(t.data[id], t.size[id], m.words) || m.words.size() < 5) {
            LSFG_LOGE("LSFG 4: shader %u failed DXBC->SPIR-V; LSFG 4 left out", id);
            r.fp32.clear();
            r.state = Lsfg4State::TranslationFailed;
            return r;
        }
        m.words[1] = kLsfg4SpirvVersion;
        r.fp32.push_back(std::move(m));
    }
    const Fp16Lib& lib = fp16Lib();
    if (lib.abi != 0) {
        for (const Module& m : r.fp32) {
            if (!lib.validate(m.words.data(), m.words.size())) {
                LSFG_LOGE("LSFG 4: shader %u is not valid SPIR-V after translation; LSFG 4 left out", m.id);
                r.fp32.clear();
                r.state = Lsfg4State::Invalid;
                return r;
            }
        }
    }
    r.state = Lsfg4State::Ready;
    const long long translatedMs = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    if (lib.abi == 0) {
        LSFG_LOGI("LSFG 4: %u shaders translated in %lld ms (full precision only)", kLsfg4Count, translatedMs);
        return r;
    }
    r.fp16Abi = (uint32_t)lib.abi;

    const auto halfStarted = std::chrono::steady_clock::now();
    std::vector<std::vector<uint32_t>> inputs;
    std::vector<bool> keep;
    for (const Module& m : r.fp32) {
        inputs.push_back(m.words);
        keep.push_back(lsfg4KeepsFp32(m.id));
    }
    std::vector<int> status;
    std::vector<std::vector<uint32_t>> half = convertHalf(lib, inputs, keep, status);

    uint32_t failed = 0;
    for (size_t i = 0; i < r.fp32.size(); i++) {
        if (lsfg4KeepsFp32(r.fp32[i].id)) continue;
        if (half[i].empty()) {
            failed++;
            LSFG_LOGI("LSFG 4: shader %u stays full precision (%s)", r.fp32[i].id, fp16StatusName(status[i]));
            continue;
        }
        Module h;
        h.id = kLsfg4Fp16IdBase + r.fp32[i].id;
        h.words = std::move(half[i]);
        r.fp16.push_back(std::move(h));
    }
    LSFG_LOGI("LSFG 4: %u shaders translated in %lld ms, %zu converted to half precision in %lld ms (%u kept full: 401/404/432 by design, %u not convertible)",
              kLsfg4Count, translatedMs, r.fp16.size(),
              (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - halfStarted).count(),
              3u + failed, failed);
    return r;
}

// Half-precision copies of the 3.1 chain (ids kLsfg31Fp16IdBase + id) for the Rust engine's
// BANNER_LSFG31_FP16=1. As MAKO converts 3.1 (lsfg_shader_set.cpp:118-135): image preparation
// (255, mipmaps) and colour reconstruction (256, generate) stay full precision. A copy above
// SPIR-V 1.5 is set to 1.5 for the converter (Vulkan 1.2 rules, as for LSFG 4).
std::vector<Module> buildLsfg31Half(const ModuleSet& set) {
    std::vector<Module> out;
    const Fp16Lib& lib = fp16Lib();
    if (lib.abi == 0) return out;
    const auto started = std::chrono::steady_clock::now();
    std::vector<std::vector<uint32_t>> inputs;
    std::vector<bool> keep;
    std::vector<uint32_t> ids;
    for (const Module& m : set.modules) {
        std::vector<uint32_t> w = m.words;
        if (w.size() >= 5 && w[1] > kLsfg4SpirvVersion) w[1] = kLsfg4SpirvVersion;
        inputs.push_back(std::move(w));
        keep.push_back(m.id == kShaderMipmaps || m.id == kShaderGenerate);
        ids.push_back(m.id);
    }
    std::vector<int> status;
    std::vector<std::vector<uint32_t>> half = convertHalf(lib, inputs, keep, status);
    uint32_t failed = 0;
    for (size_t i = 0; i < half.size(); i++) {
        if (keep[i]) continue;
        if (half[i].empty()) {
            failed++;
            LSFG_LOGI("LSFG 3.1: shader %u stays full precision (%s)", ids[i], fp16StatusName(status[i]));
            continue;
        }
        Module h;
        h.id = kLsfg31Fp16IdBase + ids[i];
        h.words = std::move(half[i]);
        out.push_back(std::move(h));
    }
    LSFG_LOGI("LSFG 3.1: %zu of %zu shaders converted to half precision in %lld ms (255/256 kept full by design, %u not convertible)",
              out.size(), set.modules.size() - 2,
              (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - started).count(),
              failed);
    return out;
}

} // namespace

// ---- public API -----------------------------------------------------------

const std::vector<uint32_t>& shaderIds() {
    static const std::vector<uint32_t> ids = [] {
        std::vector<uint32_t> v;
        v.reserve(kShaderCount);
        v.push_back(kShaderMipmaps);
        v.push_back(kShaderGenerate);
        for (uint32_t id = kShaderChainFirst; id <= kShaderChainLast; id++) v.push_back(id);
        return v;
    }();
    return ids;
}

const std::vector<uint32_t>* ModuleSet::find(uint32_t id) const {
    for (const Module& m : modules) if (m.id == id) return &m.words;
    return nullptr;
}

bool ModuleSet::complete() const {
    if (modules.size() != kShaderCount) return false;
    for (uint32_t id : shaderIds()) if (!find(id)) return false;
    return true;
}

const char* statusName(DllStatus s) {
    switch (s) {
        case DllStatus::Ok:                    return "ok";
        case DllStatus::NotInstalled:          return "not installed";
        case DllStatus::UnreadableFile:        return "unreadable file";
        case DllStatus::NotPortableExecutable: return "not a PE file";
        case DllStatus::MissingShaders:        return "missing shaders";
        case DllStatus::TranslationFailed:     return "shader translation failed";
        case DllStatus::CacheUnusable:         return "cache unusable";
    }
    return "unknown";
}

const char* variantName(Variant v) {
    switch (v) {
        case Variant::SpirvFp16:      return "spirv-fp16";
        case Variant::SpirvFp32:      return "spirv-fp32";
        case Variant::DxbcTranslated: return "dxbc-translated";
        case Variant::None:           return "none";
    }
    return "none";
}

const char* lsfg4StateName(Lsfg4State s) {
    switch (s) {
        case Lsfg4State::Absent:            return "absent";
        case Lsfg4State::Ready:             return "ready";
        case Lsfg4State::Incomplete:        return "incomplete";
        case Lsfg4State::TranslationFailed: return "translation failed";
        case Lsfg4State::Invalid:           return "invalid";
    }
    return "unknown";
}

DllStatus validateDll(const std::string& dllPath) {
    if (dllPath.empty()) return DllStatus::NotInstalled;

    PeImage img;
    if (!img.open(dllPath)) return DllStatus::NotInstalled;

    ResourceTable table;
    DllStatus status = parseResources(img, table);
    if (status == DllStatus::Ok && !hasBaseChain(table)) status = DllStatus::MissingShaders;
    return status;
}

Variant dllVariant(const std::string& dllPath, bool preferFp16) {
    if (dllPath.empty()) return Variant::None;

    PeImage img;
    if (!img.open(dllPath)) return Variant::None;

    ResourceTable table;
    if (parseResources(img, table) != DllStatus::Ok) return Variant::None;

    Variant v = selectVariant(table, preferFp16);
    if (v == Variant::None && hasBaseChain(table)) v = Variant::DxbcTranslated;
    return v;
}

uint64_t chainFingerprint(const std::string& dllPath) {
    if (dllPath.empty()) return 0;

    PeImage img;
    if (!img.open(dllPath)) return 0;

    ResourceTable table;
    if (parseResources(img, table) != DllStatus::Ok || !hasBaseChain(table)) return 0;

    // Each base module's id, size and bytes, in shaderIds() order, then the same for LSFG 4 when the
    // DLL has all of it: two DLLs with the same value run the same frame generation, whatever else they
    // carry (precompiled variants).
    uint64_t hash = 1469598103934665603ULL;
    const auto add = [&](uint32_t id) {
        const uint64_t parts[3] = { id, table.size[id], fnv1a64(table.data[id], table.size[id]) };
        hash ^= fnv1a64(reinterpret_cast<const uint8_t*>(parts), sizeof(parts));
        hash *= 1099511628211ULL;
    };
    for (uint32_t id : shaderIds()) add(id);
    if (lsfg4Present(table) == kLsfg4Count)
        for (uint32_t id = kLsfg4First; id <= kLsfg4Last; id++) add(id);
    return hash ? hash : 1;
}

DllStatus buildCache(const std::string& dllPath, const std::string& cachePath, bool preferFp16) {
    if (dllPath.empty() || cachePath.empty()) return DllStatus::NotInstalled;

    PeImage img;
    if (!img.open(dllPath)) return DllStatus::NotInstalled;

    ResourceTable table;
    DllStatus status = parseResources(img, table);
    if (status != DllStatus::Ok) return status;

    const Variant precompiled = selectVariant(table, preferFp16);
    const bool translate = precompiled == Variant::None;
    if (translate && !hasBaseChain(table)) return DllStatus::MissingShaders;

    ModuleSet set;
    set.variant = translate ? Variant::DxbcTranslated : precompiled;
    set.modules.reserve(kShaderCount);

    const uint32_t offset = translate ? 0u : variantOffset(precompiled);
    for (uint32_t id : shaderIds()) {
        const uint32_t resourceId = id + offset;
        if (resourceId >= kMaxResourceId) return DllStatus::MissingShaders;

        Module m;
        m.id = id;
        const bool ok = translate
            ? translateDxbc(table.data[resourceId], table.size[resourceId], m.words)
            : adoptSpirv(table.data[resourceId], table.size[resourceId], m.words);
        if (!ok || m.words.empty()) {
            LSFG_LOGE("shader %u (%s) failed", id, translate ? "dxbc" : "spirv");
            return DllStatus::TranslationFailed;
        }
        set.modules.push_back(std::move(m));
    }

    std::vector<Module> half31 = buildLsfg31Half(set);
    Lsfg4Result lsfg4 = buildLsfg4(table);
    CacheExt ext{};
    ext.lsfg4State = (uint32_t)lsfg4.state;
    ext.lsfg4Fp32  = (uint32_t)lsfg4.fp32.size();
    ext.lsfg4Fp16  = (uint32_t)lsfg4.fp16.size();
    ext.fp16Abi    = lsfg4.fp16Abi;
    const size_t baseModules = set.modules.size();
    for (Module& m : lsfg4.fp32) set.modules.push_back(std::move(m));
    for (Module& m : lsfg4.fp16) set.modules.push_back(std::move(m));
    const size_t half31Count = half31.size();
    for (Module& m : half31) set.modules.push_back(std::move(m));

    CacheHeader header{};
    header.magic       = kCacheMagic;
    header.version     = kCacheVersion;
    header.sourceSize  = (uint64_t)img.size();
    header.sourceHash  = fnv1a64(img.data(), img.size());
    header.moduleCount = (uint32_t)set.modules.size();
    header.variant     = (uint32_t)set.variant;

    if (!writeCache(cachePath, header, ext, set)) {
        LSFG_LOGE("cache write failed: %s", cachePath.c_str());
        return DllStatus::CacheUnusable;
    }

    size_t totalWords = 0;
    for (const Module& m : set.modules) totalWords += m.words.size();
    LSFG_LOGI("cached %zu LSFG 3.1 modules (%s, %zu half precision) and LSFG 4 %s (%u full, %u half precision), %zu SPIR-V words",
              baseModules, variantName(set.variant), half31Count, lsfg4StateName(lsfg4.state),
              ext.lsfg4Fp32, ext.lsfg4Fp16, totalWords);
    return DllStatus::Ok;
}

DllStatus cacheMatchesSource(const std::string& cachePath, const std::string& dllPath,
                             bool& outMatches) {
    outMatches = false;
    if (cachePath.empty() || dllPath.empty()) return DllStatus::CacheUnusable;

    CacheHeader header{};
    if (!readCacheHeader(cachePath, header)) return DllStatus::CacheUnusable;

    PeImage img;
    if (!img.open(dllPath)) return DllStatus::NotInstalled;

    // A version 1 cache predates LSFG 4: it is rebuilt so the DLL's LSFG 4 shaders get in.
    outMatches = header.version == kCacheVersion
              && header.sourceSize == (uint64_t)img.size()
              && header.sourceHash == fnv1a64(img.data(), img.size());
    return DllStatus::Ok;
}

DllStatus cacheVariant(const std::string& cachePath, Variant& outVariant) {
    outVariant = Variant::None;
    CacheHeader header{};
    if (!readCacheHeader(cachePath, header)) return DllStatus::CacheUnusable;
    if (header.variant > (uint32_t)Variant::DxbcTranslated) return DllStatus::CacheUnusable;
    outVariant = (Variant)header.variant;
    return DllStatus::Ok;
}

DllStatus loadModules(const std::string& cachePath, ModuleSet& outSet) {
    outSet.modules.clear();
    outSet.variant = Variant::None;
    if (cachePath.empty()) return DllStatus::CacheUnusable;

    FILE* f = fopen(cachePath.c_str(), "rb");
    if (!f) return DllStatus::NotInstalled;

    CacheHeader header{};
    CacheExt ext{};
    const bool v1 = fread(&header, sizeof(header), 1, f) == 1 && header.magic == kCacheMagic
                 && header.version == kCacheVersionV1 && header.moduleCount == kShaderCount;
    const bool v2 = !v1 && header.magic == kCacheMagic
                 && (header.version == kCacheVersion || header.version == kCacheVersionV2)
                 && header.moduleCount >= kShaderCount && fread(&ext, sizeof(ext), 1, f) == 1;
    if (!v1 && !v2) {
        fclose(f);
        return DllStatus::CacheUnusable;
    }
    outSet.variant = (Variant)header.variant;
    outSet.modules.reserve(kShaderCount);

    const std::vector<uint32_t>& base = shaderIds();
    DllStatus status = DllStatus::Ok;
    for (uint32_t i = 0; i < header.moduleCount; i++) {
        uint32_t id = 0, wordCount = 0;
        if (fread(&id, sizeof(id), 1, f) != 1 ||
            fread(&wordCount, sizeof(wordCount), 1, f) != 1 ||
            wordCount == 0 || wordCount > kMaxSpirvWords) {
            status = DllStatus::CacheUnusable;
            break;
        }
        // The C++ engines run the 3.1 chain only: LSFG 4 modules are skipped over.
        if (std::find(base.begin(), base.end(), id) == base.end()) {
            if (fseek(f, (long)wordCount * (long)sizeof(uint32_t), SEEK_CUR) != 0) {
                status = DllStatus::CacheUnusable;
                break;
            }
            continue;
        }
        Module m;
        m.id = id;
        m.words.resize(wordCount);
        if (fread(m.words.data(), sizeof(uint32_t), wordCount, f) != wordCount) {
            status = DllStatus::CacheUnusable;
            break;
        }
        outSet.modules.push_back(std::move(m));
    }
    fclose(f);

    if (status == DllStatus::Ok && !outSet.complete()) status = DllStatus::MissingShaders;
    if (status != DllStatus::Ok) { outSet.modules.clear(); outSet.variant = Variant::None; }
    return status;
}

// ---- SPIR-V version lowering (Vulkan 1.1/1.2 compat) ----------------------

namespace {

constexpr uint32_t kSpirvOpExtension    = 10u;
constexpr uint32_t kSpirvOpExtInstImport= 11u;
constexpr uint32_t kSpirvOpMemoryModel  = 14u;
constexpr uint32_t kSpirvOpCapability   = 17u;

// Capabilities that are core in the version the translator emits but not in
// the versions we lower to.
constexpr uint32_t kCapVulkanMemoryModel            = 5345u;  // core from 1.5
constexpr uint32_t kCapVulkanMemoryModelDeviceScope = 5346u;  // core from 1.5
constexpr uint32_t kCapDemoteToHelperInvocation     = 5379u;  // core from 1.6

std::vector<uint32_t> encodeOpExtension(const char* name) {
    const size_t len = strlen(name) + 1;                 // incl. NUL
    const size_t strWords = (len + 3) / 4;
    std::vector<uint32_t> ins(1 + strWords, 0u);
    ins[0] = ((uint32_t)(1 + strWords) << kSpirvWordCountShift) | kSpirvOpExtension;
    memcpy(&ins[1], name, len);
    return ins;
}

bool hasOpExtension(const std::vector<uint32_t>& w, const char* name) {
    size_t off = kSpirvHeaderWords;
    while (off < w.size()) {
        const uint32_t length = w[off] >> kSpirvWordCountShift;
        const uint32_t opcode = w[off] & kSpirvOpcodeMask;
        if (length == 0 || off + length > w.size()) return false;
        if (opcode == kSpirvOpFunction || opcode == kSpirvOpMemoryModel) break;
        if (opcode == kSpirvOpExtension && length >= 2) {
            const char* s = reinterpret_cast<const char*>(&w[off + 1]);
            if (strncmp(s, name, (length - 1) * 4) == 0) return true;
        }
        off += length;
    }
    return false;
}

} // namespace

bool downgradeSpirv(std::vector<uint32_t>& w, uint32_t targetVersion) {
    if (w.size() < kSpirvHeaderWords || w[0] != kSpirvMagic) return false;
    if (targetVersion < kSpirv14) return false;
    if (w[1] <= targetVersion) return true;             // already low enough

    // Walk the preamble first and only touch the module once it is known to
    // be lowerable: note which extension-gated capabilities are declared and
    // where the capability block ends (OpExtension must follow every
    // OpCapability and precede OpExtInstImport / OpMemoryModel).
    bool needMemoryModel = false;
    size_t insertAt = kSpirvHeaderWords;
    size_t off = kSpirvHeaderWords;
    while (off < w.size()) {
        const uint32_t length = w[off] >> kSpirvWordCountShift;
        const uint32_t opcode = w[off] & kSpirvOpcodeMask;
        if (length == 0 || off + length > w.size()) return false;
        if (opcode == kSpirvOpCapability && length >= 2) {
            const uint32_t cap = w[off + 1];
            if (cap == kCapVulkanMemoryModel || cap == kCapVulkanMemoryModelDeviceScope) needMemoryModel = true;
            // Core only in 1.6, and VK_EXT_shader_demote_to_helper_invocation
            // is never enabled on the compat path: refuse rather than hand the
            // driver a module that is not legal at the lowered version.
            if (cap == kCapDemoteToHelperInvocation) return false;
            insertAt = off + length;
        } else if (opcode == kSpirvOpExtension) {
            insertAt = off + length;
        } else if (opcode == kSpirvOpExtInstImport || opcode == kSpirvOpMemoryModel
                   || opcode == kSpirvOpFunction) {
            break;
        }
        off += length;
    }

    // 1.5 has the memory model as core; only 1.4 needs it declared.
    if (targetVersion < kSpirv15 && needMemoryModel
        && !hasOpExtension(w, "SPV_KHR_vulkan_memory_model")) {
        const auto e = encodeOpExtension("SPV_KHR_vulkan_memory_model");
        w.insert(w.begin() + (std::ptrdiff_t)insertAt, e.begin(), e.end());
    }
    w[1] = targetVersion;
    return true;
}

} // namespace lsfg
