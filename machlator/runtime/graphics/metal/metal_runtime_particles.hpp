// The kernels of Unreal Engine's particles (Niagara GPU emitters), built before the game dispatches them: simulation,
// sorting, and putting mesh particles into the scene.
//
// Why: the engine creates such a kernel at the moment an effect first plays, or dispatches it only then, in the same
// frame. Each is large (25 000 - 40 000 words of SPIR-V, 0.5 s in the driver): the frame waits for it. Nothing the game
// does announces the kernel, but the files its shaders are in lie in the bundle, and the kernels can be told there:
//   * the argument names stay in the AIR, and each family has names no other kernel has;
//   * the thread group size is not in the AIR (Metal gets it with the dispatch). All but the simulations have it as a
//     constant of the engine. A simulation adds up a running index over the group in threadgroup arrays, and the largest
//     of those has one element per thread.
//
// This file: these tests and the file the built pipelines are kept in. No Vulkan here, so tests/test_metal_logic runs
// it on a PC; metal_runtime_particles.inl uses it.
#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace machlator::gfx::metal {

struct PipelineWarmupResult;  // metal_api.hpp

// --- What the launcher and the runner call (metal_runtime.cpp) ---
// Builds what is not built yet, before the game starts, in this order:
//   1. recorded pipelines the game would stand still for: their work cannot be left out until they are there;
//   2. the kernels of this file in `shader_files` (the game's .metallib files that lie in its bundle), five minutes of one
//      start at most when the game follows: one thread then goes on while it runs;
//   3. the other recorded pipelines: the game goes on without them until they are there.
// How much of it (a setting of the game in the launcher, LiveSettings.START_*):
enum class StartupBuild : int {
    kLeast = 0,       // part 1; what else the game needs is built when it asks for it
    kEffects = 1,     // parts 1 and 2
    kRestInGame = 2,  // parts 1 and 2, and part 3 while the game runs: on the slowest cores, after all it asks for itself
    kAll = 3,         // all three, then the game
};
PipelineWarmupResult build_before_start(const std::vector<std::string>& shader_files, StartupBuild how, bool game_follows);
// The start screen's "Skip compiling", for part 3: the shaders and pipelines in work are finished and kept, the game
// starts, and the others are built while it runs. False = it is not the time for it, or it was asked for already: nothing
// happens.
bool skip_startup_compiling();
// The start-up stages of parts 2 and 1, with a count (the values of StartupStage end at 4; part 3 has 1 and 2).
constexpr int kStartupStageParticles = 5;
constexpr int kStartupStageFirst = 6;
// Threads of the game that stand still at this moment until a pipeline is built.
uint32_t pipelines_holding_frame();

// --- Recognising a kernel ---
inline bool bytes_contain(const uint8_t* p, size_t n, const char* text) {
    return n != 0 && memmem(p, n, text, std::strlen(text)) != nullptr;
}
enum class KernelKind : uint8_t {
    None,
    Sort,       // the radix sort of particles: every effect whose sprites are drawn far to near needs it
    SortKeys,   // what that sorts by
    IntoScene,  // effects made of meshes: their instances go into the scene's buffers
    Particles,  // the simulation of one effect
};
inline KernelKind kernel_kind(const uint8_t* bitcode, size_t size) {
    const auto has = [bitcode, size](const char* name) { return bytes_contain(bitcode, size, name); };
    if (has("RWInstanceCounts")) {
        return has("RWOutputFloat") || has("RWOutputHalf") || has("RWOutputInt") ? KernelKind::Particles : KernelKind::None;
    }
    if (has("RadixSortUB")) return KernelKind::Sort;
    if (has("OutParticleIndices")) return has("OutKeys") ? KernelKind::SortKeys : KernelKind::None;
    return has("GPUSceneInstancePayloadDataRW") ? KernelKind::IntoScene : KernelKind::None;
}
inline const char* kernel_kind_name(KernelKind k) {
    switch (k) {
        case KernelKind::Sort: return "particle sorting";
        case KernelKind::SortKeys: return "particle sort keys";
        case KernelKind::IntoScene: return "mesh particles into the scene";
        case KernelKind::Particles: return "a particle simulation";
        case KernelKind::None: break;
    }
    return "no particle kernel";
}
// The engine's constant for the kind; 0 = the kernel itself tells it (threadgroup_array_length).
inline uint32_t kernel_kind_threads(KernelKind k) {
    if (k == KernelKind::Sort) return 128;
    return k == KernelKind::SortKeys || k == KernelKind::IntoScene ? 64 : 0;
}
// For the log, what the AIR says of a kernel's arguments: their names and types as they lie there, with nothing between.
inline std::string argument_text(const uint8_t* bitcode, size_t size, size_t most) {
    static constexpr char kMark[] = "air.arg_name";
    std::string text;
    const auto* at = size ? static_cast<const uint8_t*>(memmem(bitcode, size, kMark, sizeof(kMark) - 1)) : nullptr;
    if (!at) return text;
    for (at += sizeof(kMark) - 1; at != bitcode + size && text.size() < most && *at > 0x20 && *at < 0x7f; ++at) {
        text += static_cast<char>(*at);
    }
    return text;
}

// The length of the longest threadgroup array of a translated kernel, when it can be a group size; else 0.
inline uint32_t threadgroup_array_length(const std::vector<uint32_t>& spirv) {
    constexpr uint32_t kOpTypeArray = 28, kOpTypePointer = 32, kOpConstant = 43, kOpVariable = 59, kOpFunction = 54;
    constexpr uint32_t kWorkgroup = 4;
    std::unordered_map<uint32_t, uint32_t> constants, array_length, pointee;  // by result id
    uint32_t longest = 0;
    for (size_t i = 5; i < spirv.size();) {
        const uint32_t len = spirv[i] >> 16, op = spirv[i] & 0xffff;
        if (len == 0 || i + len > spirv.size() || op == kOpFunction) break;
        const uint32_t* w = &spirv[i];
        if (op == kOpConstant && len == 4) {
            constants[w[2]] = w[3];
        } else if (op == kOpTypeArray && len == 4) {
            if (const auto c = constants.find(w[3]); c != constants.end()) array_length[w[1]] = c->second;
        } else if (op == kOpTypePointer && len == 4 && w[2] == kWorkgroup) {
            pointee[w[1]] = w[3];
        } else if (op == kOpVariable && len >= 4 && w[3] == kWorkgroup) {
            const auto p = pointee.find(w[1]);
            const auto a = p != pointee.end() ? array_length.find(p->second) : array_length.end();
            if (a != array_length.end()) longest = std::max(longest, a->second);
        }
        i += len;
    }
    const bool power_of_two = longest != 0 && (longest & (longest - 1)) == 0;
    return power_of_two && longest >= 32 && longest <= 1024 ? longest : 0;
}

// --- The file of built pipelines ---
// One per driver, next to its VkPipelineCache. Each record holds the cache data of a single pipeline, read when a
// dispatch needs it: thousands of them in the VkPipelineCache itself would stay in memory for the whole run (100 KiB
// each). Records are only ever appended; one that was cut off (the process was killed) is dropped with what follows it.
class PipelinePack {
public:
    struct Size {
        uint32_t x = 0, y = 0, z = 0;
        bool operator==(const Size& o) const { return x == o.x && y == o.y && z == o.z; }
    };

    ~PipelinePack() { close(); }

    // Reads the index of the file, making the file when there is none.
    bool open(const std::string& path) {
        std::lock_guard lock(mtx_);
        close();
        fd_ = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        struct stat st{};
        if (::fstat(fd_, &st) != 0) {
            close();
            return false;
        }
        const auto size = static_cast<uint64_t>(st.st_size);
        uint64_t magic = 0;
        if (size >= sizeof(magic) && ::pread(fd_, &magic, sizeof(magic), 0) == sizeof(magic) && magic == kFileMagic) {
            end_ = sizeof(magic);
        } else {
            end_ = 0;
        }
        while (end_ != 0) {
            Record r;
            if (end_ + sizeof(r) > size || ::pread(fd_, &r, sizeof(r), static_cast<off_t>(end_)) != sizeof(r)) break;
            if (r.magic != kRecordMagic || r.check != check_of(r) || end_ + sizeof(r) + r.bytes > size) break;
            note(r, end_ + sizeof(r));
            end_ += sizeof(r) + r.bytes;
        }
        if (end_ == 0) {
            if (::ftruncate(fd_, 0) != 0 || ::pwrite(fd_, &kFileMagic, sizeof(kFileMagic), 0) != sizeof(kFileMagic)) {
                close();
                return false;
            }
            end_ = sizeof(kFileMagic);
        } else if (end_ < size && ::ftruncate(fd_, static_cast<off_t>(end_)) != 0) {
            close();
            return false;
        }
        return true;
    }

    bool is_open() const {
        std::lock_guard lock(mtx_);
        return fd_ >= 0;
    }
    uint64_t bytes() const {
        std::lock_guard lock(mtx_);
        return end_;
    }
    size_t pipelines() const {
        std::lock_guard lock(mtx_);
        size_t n = 0;
        for (const auto& [k, e] : entries_) n += e.bytes != 0;
        return n;
    }

    bool has(uint64_t fn, Size s) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() && it->second.bytes != 0 && it->second.size == s;
    }

    // Nothing left to do for this kernel: it is built, cannot be, or was being built both times the process ended.
    bool settled(uint64_t fn) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(fn);
        return it != entries_.end() && (it->second.bytes != 0 || it->second.unusable || it->second.begun >= 2);
    }

    // The pipeline's cache data; empty when there is none or the file does not give back what was written.
    std::vector<uint8_t> read(uint64_t fn, Size s) const {
        Entry e;
        int fd = -1;
        {
            std::lock_guard lock(mtx_);
            const auto it = entries_.find(fn);
            if (it == entries_.end() || it->second.bytes == 0 || !(it->second.size == s)) return {};
            e = it->second;
            fd = fd_;  // stays open for the whole run
        }
        std::vector<uint8_t> data(e.bytes);
        if (::pread(fd, data.data(), data.size(), static_cast<off_t>(e.at)) != static_cast<ssize_t>(data.size())) return {};
        if (hash(data.data(), data.size()) != e.sum) return {};
        return data;
    }

    // A thread starts on the kernel: a driver whose compiler takes the process down does it only twice.
    void begin(uint64_t fn) { append(kBegun, fn, {}, nullptr, 0); }
    void unusable(uint64_t fn) { append(kUnusable, fn, {}, nullptr, 0); }
    bool add(uint64_t fn, Size s, const std::vector<uint8_t>& data) {
        return !data.empty() && append(kPipeline, fn, s, data.data(), data.size());
    }

    // A shader file whose kernels are all settled, except `unknown` of them, whose group size nothing told. `states`: how
    // many compute pipelines the game was known to use then; with more of them another reading may tell that size.
    void file_done(uint64_t file, uint32_t unknown, uint32_t states) {
        append(kFileDone, file, {unknown, states, 0}, nullptr, 0);
    }
    bool file_is_done(uint64_t file, uint32_t* unknown, uint32_t* states) const {
        std::lock_guard lock(mtx_);
        const auto it = files_.find(file);
        if (it == files_.end()) return false;
        *unknown = it->second.x;
        *states = it->second.y;
        return true;
    }

    static uint64_t hash(const void* data, size_t n, uint64_t h = 0xcbf29ce484222325ULL) {
        const auto* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
        return h;
    }

private:
    static constexpr uint64_t kFileMagic = 0x3130'4B43'4150'4C4DULL;  // "MLPACK01"
    static constexpr uint32_t kRecordMagic = 0x4345524B;              // "KREC"
    enum Kind : uint32_t { kPipeline = 1, kBegun = 2, kUnusable = 3, kFileDone = 4 };
    struct Record {
        uint32_t magic = kRecordMagic;
        uint32_t kind = 0;
        uint64_t key = 0;
        Size size;
        uint32_t bytes = 0;  // of data after the record
        uint64_t sum = 0;    // of that data
        uint64_t check = 0;  // of the record itself
    };
    static_assert(sizeof(Record) == 48);
    struct Entry {
        uint64_t at = 0, sum = 0;
        uint32_t bytes = 0;
        uint32_t begun = 0;
        bool unusable = false;
        Size size;
    };

    static uint64_t check_of(const Record& r) { return hash(&r, offsetof(Record, check)); }

    void close() {
        if (fd_ >= 0) ::close(fd_);
        fd_ = -1;
        end_ = 0;
        entries_.clear();
        files_.clear();
    }

    void note(const Record& r, uint64_t data_at) {
        if (r.kind == kFileDone) {
            files_[r.key] = r.size;
            return;
        }
        Entry& e = entries_[r.key];
        if (r.kind == kBegun) ++e.begun;
        if (r.kind == kUnusable) e.unusable = true;
        if (r.kind == kPipeline) {
            e.at = data_at;
            e.sum = r.sum;
            e.bytes = r.bytes;
            e.size = r.size;
        }
    }

    bool append(Kind kind, uint64_t key, Size size, const uint8_t* data, size_t n) {
        Record r;
        r.kind = kind;
        r.key = key;
        r.size = size;
        r.bytes = static_cast<uint32_t>(n);
        r.sum = n ? hash(data, n) : 0;
        r.check = check_of(r);
        std::vector<uint8_t> all(sizeof(r) + n);
        std::memcpy(all.data(), &r, sizeof(r));
        if (n) std::memcpy(all.data() + sizeof(r), data, n);
        std::lock_guard lock(mtx_);
        if (fd_ < 0) return false;
        if (::pwrite(fd_, all.data(), all.size(), static_cast<off_t>(end_)) != static_cast<ssize_t>(all.size())) {
            (void)!::ftruncate(fd_, static_cast<off_t>(end_));  // no room: what is there stays readable
            return false;
        }
        note(r, end_ + sizeof(r));
        end_ += all.size();
        return true;
    }

    mutable std::mutex mtx_;
    int fd_ = -1;
    uint64_t end_ = 0;
    std::unordered_map<uint64_t, Entry> entries_;
    std::unordered_map<uint64_t, Size> files_;
};

}  // namespace machlator::gfx::metal
