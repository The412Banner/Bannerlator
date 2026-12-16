#include "pipeline_book.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <utility>

namespace machlator::gfx::mvk::book {
namespace {

// --- the driver, or what stands before it ---

#define MLR_BOOK_CALLS(X)        \
    X(CreateShaderModule)        \
    X(DestroyShaderModule)       \
    X(CreateSampler)             \
    X(DestroySampler)            \
    X(CreateDescriptorSetLayout) \
    X(DestroyDescriptorSetLayout) \
    X(CreatePipelineLayout)      \
    X(DestroyPipelineLayout)     \
    X(CreateRenderPass)          \
    X(DestroyRenderPass)         \
    X(DestroyPipeline)

struct Next {
#define X(n) PFN_vk##n n = nullptr;
    MLR_BOOK_CALLS(X)
#undef X
} g_next;

VkDevice g_device = VK_NULL_HANDLE;
Log g_log = nullptr;
bool g_on = false;

void say(bool warning, const std::string& text) {
    if (g_log) g_log(warning, text.c_str());
}

template <typename T>
uint64_t bits(T handle) {  // a pointer or a number, by the platform
    return (uint64_t)handle;
}

// --- content and its name ---

enum class Kind : uint32_t { kShader = 1, kSampler, kSetLayout, kLayout, kPass, kGraphics, kCompute, kDrawn };
constexpr size_t kKinds = 8;  // those the game makes

struct IdHash {
    size_t operator()(const Id& id) const { return static_cast<size_t>(id.a); }
};

uint64_t turn(uint64_t v, int n) { return v << n | v >> (64 - n); }
uint64_t stir(uint64_t v) {
    v = (v ^ v >> 33) * 0xff51afd7ed558ccdULL;
    v = (v ^ v >> 33) * 0xc4ceb9fe1a85ec53ULL;
    return v ^ v >> 33;
}

Id id_of(Kind kind, std::string_view raw) {
    uint64_t a = 0x9E3779B97F4A7C15ULL + static_cast<uint64_t>(kind), b = 0xC2B2AE3D27D4EB4FULL ^ raw.size();
    auto mix = [&a, &b](uint64_t w) {
        a = turn(a ^ w * 0x87c37b91114253d5ULL, 31) * 0x4cf5ad432745937fULL;
        b = (turn(b + w * 0x9FB21C651E98DF25ULL, 29) ^ a) * 0x165667B19E3779F9ULL;
    };
    size_t i = 0;
    for (; i + 8 <= raw.size(); i += 8) {
        uint64_t w;
        std::memcpy(&w, raw.data() + i, 8);
        mix(w);
    }
    uint64_t last = 0;
    std::memcpy(&last, raw.data() + i, raw.size() - i);
    mix(last);
    Id id{stir(a + b), stir(b ^ turn(a, 17))};
    if (!id) id.a = 1;
    return id;
}
// The name of the record that says that a pipeline was drawn with, and back.
Id drawn_name(const Id& id) { return {id.a ^ 0x9E3779B97F4A7C15ULL, id.b ^ 0xD6E8FEB86659FD93ULL}; }

// --- the file ---

// Records are only ever added; one that was cut off (the process was killed) is dropped with what follows it.
class File {
public:
    ~File() { close(); }

    bool open(const std::string& path, Packing packing) {
        std::lock_guard lock(mtx_);
        close();
        packing_ = packing;
        uint64_t end = 0;
        std::error_code ec;
        const uint64_t size = std::filesystem::file_size(path, ec);
        if (!ec && (f_ = std::fopen(path.c_str(), "r+b"))) {
            uint64_t magic = 0;
            if (std::fread(&magic, sizeof(magic), 1, f_) == 1 && magic == kFileMagic) end = sizeof(magic);
            while (end != 0) {
                Record r;
                if (std::fseek(f_, static_cast<long>(end), SEEK_SET) != 0 || std::fread(&r, sizeof(r), 1, f_) != 1) break;
                if (r.magic != kRecordMagic || r.check != check_of(r) || end + sizeof(r) + r.stored > size) break;
                note(r, end + sizeof(r));
                end += sizeof(r) + r.stored;
            }
            if (end != size) {  // what is behind the last whole record goes
                std::fclose(f_);
                f_ = nullptr;
                std::filesystem::resize_file(path, end, ec);
                if (ec || !(f_ = std::fopen(path.c_str(), "r+b"))) return false;
            }
        } else {
            f_ = std::fopen(path.c_str(), "w+b");
        }
        if (!f_) return false;
        if (end == 0) {
            if (std::fwrite(&kFileMagic, sizeof(kFileMagic), 1, f_) != 1 || std::fflush(f_) != 0) {
                close();
                return false;
            }
            end = sizeof(kFileMagic);
        }
        end_ = end;
        return true;
    }

    bool is_open() const {
        std::lock_guard lock(mtx_);
        return f_ != nullptr;
    }
    bool has(const Id& id) const {
        std::lock_guard lock(mtx_);
        return entries_.count(id) != 0;
    }

    bool add(Kind kind, const Id& id, std::string_view raw, uint32_t second, uint32_t flags = 0) {
        Record r;
        r.kind = static_cast<uint32_t>(kind);
        r.flags = flags;
        r.size = static_cast<uint32_t>(raw.size());
        r.second = second;
        r.id = id;
        std::string all(sizeof(r) + raw.size(), '\0');
        size_t stored = 0;
        if (packing_.pack && raw.size() >= 256) {
            stored = packing_.pack(raw.data(), raw.size(), all.data() + sizeof(r), raw.size() - 1);
        }
        if (stored == 0 && !raw.empty()) std::memcpy(all.data() + sizeof(r), raw.data(), stored = raw.size());
        r.stored = static_cast<uint32_t>(stored);
        r.check = check_of(r);
        std::memcpy(all.data(), &r, sizeof(r));
        all.resize(sizeof(r) + stored);
        std::lock_guard lock(mtx_);
        if (!f_) return false;
        if (entries_.count(id)) return true;
        if (end_ + all.size() > kMost) return false;
        if (std::fseek(f_, static_cast<long>(end_), SEEK_SET) != 0 || std::fwrite(all.data(), all.size(), 1, f_) != 1 ||
            std::fflush(f_) != 0) {
            std::clearerr(f_);  // no room: what is there stays readable, the next start drops the rest
            return false;
        }
        note(r, end_ + sizeof(r));
        end_ += all.size();
        return true;
    }

    // Empty: not there, or the file does not give back what was written.
    std::string load(Kind kind, const Id& id) const {
        Entry e;
        std::string data;
        {
            std::lock_guard lock(mtx_);
            const auto it = entries_.find(id);
            if (!f_ || it == entries_.end() || it->second.kind != static_cast<uint32_t>(kind)) return {};
            e = it->second;
            data.resize(e.stored);
            if (std::fseek(f_, static_cast<long>(e.at), SEEK_SET) != 0 || std::fread(data.data(), 1, e.stored, f_) != e.stored) {
                std::clearerr(f_);
                return {};
            }
        }
        if (e.stored != e.size) {
            std::string raw(e.size, '\0');
            if (!packing_.unpack || !packing_.unpack(data.data(), data.size(), raw.data(), raw.size())) return {};
            data = std::move(raw);
        }
        return id_of(kind, data) == id ? data : std::string{};
    }

    Kind kind_of(const Id& id) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(id);
        return it == entries_.end() ? Kind{} : static_cast<Kind>(it->second.kind);
    }
    std::vector<Known> pipelines() const {
        std::lock_guard lock(mtx_);
        return pipelines_;
    }
    bool never_drawn(const Id& id) const {
        std::lock_guard lock(mtx_);
        const auto it = entries_.find(id);
        return it != entries_.end() && is_pipeline(it->second.kind) && pipelines_[it->second.index].second == Known::kNever;
    }
    static constexpr uint32_t kAhead = 1;  // Record::flags: its `second` is not the one it was needed in
    void count(size_t& pipelines, size_t& shaders, uint64_t& bytes) const {
        std::lock_guard lock(mtx_);
        pipelines = pipelines_.size();
        shaders = shaders_;
        bytes = end_;
    }

private:
    static constexpr uint64_t kFileMagic = 0x31304B4F4F424C4DULL;  // "MLBOOK01"
    static constexpr uint32_t kRecordMagic = 0x43455242;           // "BREC"
    static constexpr uint64_t kMost = 1u << 30;
    struct Record {
        uint32_t magic = kRecordMagic;
        uint32_t kind = 0;
        uint32_t stored = 0, size = 0;  // bytes after the record, and of the content; equal: not packed
        uint32_t second = 0;
        uint32_t flags = 0;
        Id id;
        uint64_t check = 0;  // of the record itself
    };
    static_assert(sizeof(Record) == 48);
    struct Entry {
        uint64_t at = 0;
        uint32_t kind = 0, stored = 0, size = 0;
        uint32_t index = 0;  // in pipelines_
    };
    static bool is_pipeline(uint32_t kind) {
        return kind == static_cast<uint32_t>(Kind::kGraphics) || kind == static_cast<uint32_t>(Kind::kCompute);
    }

    static uint64_t check_of(const Record& r) {
        return id_of(Kind{}, {reinterpret_cast<const char*>(&r), offsetof(Record, check)}).a;
    }
    void note(const Record& r, uint64_t at) {
        if (!entries_.emplace(r.id, Entry{at, r.kind, r.stored, r.size, static_cast<uint32_t>(pipelines_.size())}).second) return;
        shaders_ += r.kind == static_cast<uint32_t>(Kind::kShader);
        if (is_pipeline(r.kind)) pipelines_.push_back({r.id, r.flags & kAhead ? Known::kNever : r.second});
        if (r.kind != static_cast<uint32_t>(Kind::kDrawn)) return;
        const auto it = entries_.find(drawn_name(r.id));
        if (it != entries_.end() && is_pipeline(it->second.kind)) pipelines_[it->second.index].second = r.second;
    }
    void close() {
        if (f_) std::fclose(f_);
        f_ = nullptr;
        end_ = 0;
        shaders_ = 0;
        entries_.clear();
        pipelines_.clear();
    }

    mutable std::mutex mtx_;
    std::FILE* f_ = nullptr;
    Packing packing_;
    uint64_t end_ = 0;
    size_t shaders_ = 0;
    std::unordered_map<Id, Entry, IdHash> entries_;
    std::vector<Known> pipelines_;
};
File g_file;

// --- the game's objects ---

struct Item;
using ItemPtr = std::shared_ptr<Item>;
struct Item {
    Kind kind{};
    Id id;
    std::string why;              // not empty: it cannot be kept
    std::string raw;              // its content, until that is in the file; under g_write_mtx once the item is shared
    std::vector<ItemPtr> needs;
    std::vector<uint8_t> uses;    // of a render pass: kColor | kDepth | kInput of each subpass
    uint64_t handle = 0;
    bool allocator = false;       // made with allocation callbacks of the game
    uint32_t users = 0;           // builds that need the object to stay, under g_mtx
    bool gone = false;            // the game has destroyed it, under g_mtx
};
constexpr uint8_t kColor = 1, kDepth = 2, kInput = 4, kUnseen = 8;

std::shared_mutex g_mtx;
std::unordered_map<uint64_t, ItemPtr> g_items[kKinds];  // by handle
std::mutex g_write_mtx;
std::atomic<int64_t> g_first_ns{0};
std::atomic<uint32_t> g_new{0}, g_not_kept{0};
std::atomic<bool> g_full{false};

ItemPtr item_of(Kind kind, uint64_t handle) {  // under g_mtx
    const auto& all = g_items[static_cast<size_t>(kind)];
    const auto it = all.find(handle);
    return it == all.end() ? nullptr : it->second;
}

void destroy_object(Kind kind, uint64_t h) {
    switch (kind) {
        case Kind::kShader: g_next.DestroyShaderModule(g_device, (VkShaderModule)h, nullptr); break;
        case Kind::kSampler: g_next.DestroySampler(g_device, (VkSampler)h, nullptr); break;
        case Kind::kSetLayout: g_next.DestroyDescriptorSetLayout(g_device, (VkDescriptorSetLayout)h, nullptr); break;
        case Kind::kLayout: g_next.DestroyPipelineLayout(g_device, (VkPipelineLayout)h, nullptr); break;
        case Kind::kPass: g_next.DestroyRenderPass(g_device, (VkRenderPass)h, nullptr); break;
        default: break;
    }
}

// A build needs the object no more: what the game has destroyed meanwhile goes now.
void release(const ItemPtr& it) {
    {
        std::unique_lock lock(g_mtx);
        if (--it->users != 0 || !it->gone) return;
    }
    destroy_object(it->kind, it->handle);
}

// --- structures to bytes and back ---
//
// One description of each structure serves both ways: Save only reads it, as the game's may lie in read-only memory; Load
// fills one in memory of its own. Only whole members are copied: what lies between two of them is not the structure's, and
// would give the same content another name in every run.

class Save {
public:
    static constexpr bool kLoads = false;
    std::string s, why;
    std::vector<ItemPtr> needs;
    bool numbered = false;  // for this run only (Later): an object's name is its place in `needs`, from 1

    void raw(void* p, size_t n) { s.append(static_cast<const char*>(p), n); }
    void fail(const std::string& reason) {
        if (why.empty()) why = reason;
    }
    void need(const ItemPtr& it, const char* what) {
        Id id;
        if (!it) fail(std::string("a ") + what + " the runtime did not see");
        else if (!it->why.empty()) fail(it->why);
        else id = it->id;
        if (id) needs.push_back(it);
        if (id && numbered) id = {needs.size(), 0};
        raw(&id, sizeof(id));
    }
    template <typename T>
    void handle(Kind kind, T& h, const char* what) {  // under g_mtx
        if (h != VK_NULL_HANDLE) return need(item_of(kind, bits(h)), what);
        Id none;
        raw(&none, sizeof(none));
    }
};

class Load {
public:
    static constexpr bool kLoads = true;
    // The object with this name: 0 when it cannot be had.
    struct Objects {
        virtual uint64_t get(Kind kind, const Id& id) = 0;
        virtual ~Objects() = default;
    };

    Load(std::string_view from, Objects* objects) : s_(from), objects_(objects) {}
    bool bad = false;

    void raw(void* p, size_t n) {
        if (bad || n > s_.size() - at_) {
            bad = true;
            std::memset(p, 0, n);
            return;
        }
        std::memcpy(p, s_.data() + at_, n);
        at_ += n;
    }
    // Zeroed, and there as long as this object is.
    template <typename T>
    T* make(size_t n) {
        static_assert(alignof(T) <= 8);
        if (n > (64u << 20) / sizeof(T)) {
            bad = true;
            n = 1;
        }
        mem_.push_back(std::make_unique<uint64_t[]>(n * sizeof(T) / 8 + 1));
        return reinterpret_cast<T*>(mem_.back().get());
    }
    template <typename T>
    void handle(Kind kind, T& h, const char*) {
        Id id;
        raw(&id, sizeof(id));
        h = VK_NULL_HANDLE;
        if (!id || bad) return;
        h = (T)objects_->get(kind, id);
        if (h == VK_NULL_HANDLE) bad = true;
    }
    bool at_end() const { return at_ == s_.size(); }

private:
    std::string_view s_;
    size_t at_ = 0;
    Objects* objects_;
    std::vector<std::unique_ptr<uint64_t[]>> mem_;
};

template <class A, class T>
void value(A& a, T& v) {
    a.raw(&v, sizeof(v));
}
// The members from `first` to `last`, which lie next to each other without a gap.
template <class A, class F, class L>
void range(A& a, F& first, L& last) {
    char* b = reinterpret_cast<char*>(&first);
    a.raw(b, static_cast<size_t>(reinterpret_cast<char*>(&last + 1) - b));
}
// An array of structures without gaps.
template <class A, class T>
void list(A& a, uint32_t n, const T*& p) {
    uint8_t there = p != nullptr && n != 0;
    value(a, there);
    if constexpr (A::kLoads) {
        p = nullptr;
        if (!there || a.bad) return;
        T* q = a.template make<T>(n);
        if (!a.bad) a.raw(q, sizeof(T) * n);
        p = q;
    } else if (there) {
        a.raw(const_cast<T*>(p), sizeof(T) * n);
    }
}
// Structures described by `each`. `used` false: Vulkan says the pointer is ignored, it may be anything.
template <class A, class T, class F>
void array(A& a, uint32_t n, const T*& p, bool used, F&& each) {
    uint8_t there = used && p != nullptr && n != 0;
    value(a, there);
    if constexpr (A::kLoads) {
        p = nullptr;
        if (!there || a.bad) return;
        T* q = a.template make<T>(n);
        for (uint32_t i = 0; i < n && !a.bad; ++i) each(q[i]);
        p = q;
    } else if (there) {
        for (uint32_t i = 0; i < n; ++i) each(const_cast<T&>(p[i]));
    }
}
template <class A>
void text(A& a, const char*& p) {
    uint32_t n = 0;
    if constexpr (!A::kLoads) n = p ? static_cast<uint32_t>(std::strlen(p)) : 0;
    value(a, n);
    if constexpr (A::kLoads) {
        char* q = a.template make<char>(size_t{n} + 1);
        if (!a.bad) a.raw(q, n);
        p = q;
    } else {
        a.raw(const_cast<char*>(p), n);
    }
}

// Structures of a pNext chain that are plain values without a gap behind pNext: their bytes.
size_t flat_bytes(VkStructureType t) {
    switch (t) {
        case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO: return 4;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT: return 8;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_PROVOKING_VERTEX_STATE_CREATE_INFO_EXT: return 4;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT: return 14;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT: return 12;
        case VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO: return 4;
        case VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO: return 4;
        case VK_STRUCTURE_TYPE_SAMPLER_CUSTOM_BORDER_COLOR_CREATE_INFO_EXT: return 20;
        default: return 0;
    }
}
// Those that point to more: the size of the whole structure.
size_t other_size(VkStructureType t) {
    switch (t) {
        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: return sizeof(VkPipelineRenderingCreateInfo);
        case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT:
            return sizeof(VkPipelineVertexInputDivisorStateCreateInfoEXT);
        case VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO:
            return sizeof(VkDescriptorSetLayoutBindingFlagsCreateInfo);
        case VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO: return sizeof(VkRenderPassMultiviewCreateInfo);
        case VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO:
            return sizeof(VkRenderPassInputAttachmentAspectCreateInfo);
        default: return 0;
    }
}
// Reports and names: nothing a pipeline is made from. A shader in a stage's chain is taken care of there.
bool passed_over(VkStructureType t) {
    return t == VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO ||
           t == VK_STRUCTURE_TYPE_DEBUG_UTILS_OBJECT_NAME_INFO_EXT || t == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
}

template <class A>
void link(A& a, VkBaseOutStructure* n) {
    if (const size_t flat = flat_bytes(n->sType)) return a.raw(reinterpret_cast<char*>(n) + sizeof(VkBaseOutStructure), flat);
    switch (n->sType) {
        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
            auto& x = *reinterpret_cast<VkPipelineRenderingCreateInfo*>(n);
            range(a, x.viewMask, x.colorAttachmentCount);
            list(a, x.colorAttachmentCount, x.pColorAttachmentFormats);
            range(a, x.depthAttachmentFormat, x.stencilAttachmentFormat);
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT: {
            auto& x = *reinterpret_cast<VkPipelineVertexInputDivisorStateCreateInfoEXT*>(n);
            value(a, x.vertexBindingDivisorCount);
            list(a, x.vertexBindingDivisorCount, x.pVertexBindingDivisors);
            break;
        }
        case VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO: {
            auto& x = *reinterpret_cast<VkDescriptorSetLayoutBindingFlagsCreateInfo*>(n);
            value(a, x.bindingCount);
            list(a, x.bindingCount, x.pBindingFlags);
            break;
        }
        case VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO: {
            auto& x = *reinterpret_cast<VkRenderPassMultiviewCreateInfo*>(n);
            value(a, x.subpassCount);
            list(a, x.subpassCount, x.pViewMasks);
            value(a, x.dependencyCount);
            list(a, x.dependencyCount, x.pViewOffsets);
            value(a, x.correlationMaskCount);
            list(a, x.correlationMaskCount, x.pCorrelationMasks);
            break;
        }
        case VK_STRUCTURE_TYPE_RENDER_PASS_INPUT_ATTACHMENT_ASPECT_CREATE_INFO: {
            auto& x = *reinterpret_cast<VkRenderPassInputAttachmentAspectCreateInfo*>(n);
            value(a, x.aspectReferenceCount);
            list(a, x.aspectReferenceCount, x.pAspectReferences);
            break;
        }
        default: break;
    }
}

template <class A>
void chain(A& a, const void*& first) {
    static_assert(sizeof(VkBaseOutStructure) == 16 && sizeof(VkStructureType) == 4);
    constexpr uint32_t kEnd = 0xFFFFFFFF;
    if constexpr (A::kLoads) {
        const void** to = &first;
        first = nullptr;
        for (;;) {
            uint32_t t = 0;
            value(a, t);
            if (a.bad || t == kEnd) return;
            const auto type = static_cast<VkStructureType>(t);
            const size_t flat = flat_bytes(type), size = flat ? sizeof(VkBaseOutStructure) + flat : other_size(type);
            if (size == 0) {
                a.bad = true;
                return;
            }
            auto* n = reinterpret_cast<VkBaseOutStructure*>(a.template make<uint64_t>(size / 8 + 1));
            n->sType = type;
            link(a, n);
            *to = n;
            to = const_cast<const void**>(reinterpret_cast<void**>(&n->pNext));
        }
    } else {
        for (auto* n = static_cast<const VkBaseInStructure*>(first); n; n = n->pNext) {
            if (passed_over(n->sType)) continue;
            uint32_t t = static_cast<uint32_t>(n->sType);
            if (!flat_bytes(n->sType) && !other_size(n->sType)) return a.fail("structure type " + std::to_string(t));
            value(a, t);
            link(a, reinterpret_cast<VkBaseOutStructure*>(const_cast<VkBaseInStructure*>(n)));
        }
        uint32_t end = kEnd;
        value(a, end);
    }
}

template <class A>
void describe(A& a, VkSamplerCreateInfo& ci) {
    if constexpr (A::kLoads) ci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    range(a, ci.flags, ci.unnormalizedCoordinates);
    chain(a, ci.pNext);
}

template <class A>
void describe(A& a, VkDescriptorSetLayoutCreateInfo& ci) {
    if constexpr (A::kLoads) ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    range(a, ci.flags, ci.bindingCount);
    array(a, ci.bindingCount, ci.pBindings, true, [&a](VkDescriptorSetLayoutBinding& b) {
        range(a, b.binding, b.stageFlags);
        const bool samples = b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER ||
                             b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        array(a, b.descriptorCount, b.pImmutableSamplers, samples,
              [&a](VkSampler& s) { a.handle(Kind::kSampler, s, "sampler"); });
    });
    chain(a, ci.pNext);
}

template <class A>
void describe(A& a, VkPipelineLayoutCreateInfo& ci) {
    if constexpr (A::kLoads) ci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    range(a, ci.flags, ci.setLayoutCount);
    array(a, ci.setLayoutCount, ci.pSetLayouts, true,
          [&a](VkDescriptorSetLayout& l) { a.handle(Kind::kSetLayout, l, "descriptor set layout"); });
    value(a, ci.pushConstantRangeCount);
    list(a, ci.pushConstantRangeCount, ci.pPushConstantRanges);
    chain(a, ci.pNext);
}

template <class A>
void describe(A& a, VkRenderPassCreateInfo& ci) {
    if constexpr (A::kLoads) ci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    range(a, ci.flags, ci.attachmentCount);
    list(a, ci.attachmentCount, ci.pAttachments);
    value(a, ci.subpassCount);
    array(a, ci.subpassCount, ci.pSubpasses, true, [&a](VkSubpassDescription& s) {
        range(a, s.flags, s.inputAttachmentCount);
        list(a, s.inputAttachmentCount, s.pInputAttachments);
        value(a, s.colorAttachmentCount);
        list(a, s.colorAttachmentCount, s.pColorAttachments);
        list(a, s.colorAttachmentCount, s.pResolveAttachments);
        list(a, 1, s.pDepthStencilAttachment);
        value(a, s.preserveAttachmentCount);
        list(a, s.preserveAttachmentCount, s.pPreserveAttachments);
    });
    value(a, ci.dependencyCount);
    list(a, ci.dependencyCount, ci.pDependencies);
    chain(a, ci.pNext);
}

template <class A>
void describe_shader(A& a, VkShaderModuleCreateInfo& ci) {
    if constexpr (A::kLoads) ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    value(a, ci.flags);
    uint32_t words = static_cast<uint32_t>(ci.codeSize / 4);
    value(a, words);
    if constexpr (A::kLoads) ci.codeSize = size_t{words} * 4;
    list(a, words, ci.pCode);
    chain(a, ci.pNext);
}

// An object of the game's, under g_mtx when it can need others.
template <typename T>
ItemPtr take(Kind kind, const T& ci) {
    Save a;
    if constexpr (std::is_same_v<T, VkShaderModuleCreateInfo>) describe_shader(a, const_cast<T&>(ci));
    else describe(a, const_cast<T&>(ci));
    auto it = std::make_shared<Item>();
    it->kind = kind;
    it->why = std::move(a.why);
    if (!it->why.empty()) return it;
    it->needs = std::move(a.needs);
    it->id = id_of(kind, a.s);
    if (!g_file.has(it->id)) it->raw = std::move(a.s);
    return it;
}

template <class A>
void describe(A& a, VkPipelineShaderStageCreateInfo& s) {
    if constexpr (A::kLoads) s.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    range(a, s.flags, s.stage);
    ItemPtr own;
    if constexpr (!A::kLoads) {
        for (auto* n = static_cast<const VkBaseInStructure*>(s.pNext); n && s.module == VK_NULL_HANDLE; n = n->pNext) {
            if (n->sType != VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO) continue;
            own = take(Kind::kShader, *reinterpret_cast<const VkShaderModuleCreateInfo*>(n));
        }
        if (own) a.need(own, "shader");
        else if (s.module == VK_NULL_HANDLE) a.fail("a stage without a shader module");
    }
    if (!own) a.handle(Kind::kShader, s.module, "shader module");
    text(a, s.pName);
    array(a, 1, s.pSpecializationInfo, true, [&a](VkSpecializationInfo& i) {
        static_assert(sizeof(VkSpecializationMapEntry) == 16 && sizeof(size_t) == 8);
        value(a, i.mapEntryCount);
        list(a, i.mapEntryCount, i.pMapEntries);
        value(a, i.dataSize);
        const auto* data = static_cast<const uint8_t*>(i.pData);
        list(a, static_cast<uint32_t>(i.dataSize), data);
        if constexpr (A::kLoads) i.pData = data;
    });
    chain(a, s.pNext);
}

template <class A>
void describe(A& a, VkComputePipelineCreateInfo& ci) {
    if constexpr (A::kLoads) {
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.basePipelineIndex = -1;
    }
    value(a, ci.flags);
    describe(a, ci.stage);
    a.handle(Kind::kLayout, ci.layout, "pipeline layout");
    chain(a, ci.pNext);
}

// Which of the states Vulkan reads for this pipeline: the pointers to the others may be anything.
struct Used {
    bool vertices = true, tessellation = true, pixels = true, color = true, depth = true;
    bool viewports = true, scissors = true, blends = true;
};
uint8_t uses_of(const VkGraphicsPipelineCreateInfo& ci) {  // under g_mtx
    if (ci.renderPass != VK_NULL_HANDLE) {
        const ItemPtr pass = item_of(Kind::kPass, bits(ci.renderPass));
        return pass && ci.subpass < pass->uses.size() ? pass->uses[ci.subpass] : kColor | kDepth | kUnseen;
    }
    uint8_t uses = 0;
    for (auto* n = static_cast<const VkBaseInStructure*>(ci.pNext); n; n = n->pNext) {
        if (n->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) continue;
        const auto& r = *reinterpret_cast<const VkPipelineRenderingCreateInfo*>(n);
        if (r.colorAttachmentCount) uses |= kColor;
        if (r.depthAttachmentFormat != VK_FORMAT_UNDEFINED || r.stencilAttachmentFormat != VK_FORMAT_UNDEFINED) uses |= kDepth;
    }
    return uses;
}
Used used_by(const VkGraphicsPipelineCreateInfo& ci) {  // under g_mtx
    auto changes = [&ci](VkDynamicState s) {
        if (!ci.pDynamicState) return false;
        const VkDynamicState* b = ci.pDynamicState->pDynamicStates;
        const VkDynamicState* e = b + ci.pDynamicState->dynamicStateCount;
        return std::find(b, e, s) != e;
    };
    Used u;
    VkShaderStageFlags stages = 0;
    for (uint32_t i = 0; i < ci.stageCount; ++i) stages |= ci.pStages[i].stage;
    u.vertices = (stages & VK_SHADER_STAGE_MESH_BIT_EXT) == 0;
    u.tessellation = (stages & VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT) != 0;
    u.pixels = !ci.pRasterizationState || !ci.pRasterizationState->rasterizerDiscardEnable ||
               changes(VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE);
    const uint8_t uses = uses_of(ci);
    u.color = u.pixels && (uses & kColor);
    u.depth = u.pixels && (uses & kDepth);
    u.viewports = !changes(VK_DYNAMIC_STATE_VIEWPORT) && !changes(VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT);
    u.scissors = !changes(VK_DYNAMIC_STATE_SCISSOR) && !changes(VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT);
    u.blends = !changes(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT) || !changes(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT) ||
               !changes(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
    return u;
}

template <class A>
void describe(A& a, VkGraphicsPipelineCreateInfo& ci) {
    Used u;
    if constexpr (A::kLoads) {
        ci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
        ci.basePipelineIndex = -1;
    } else {
        u = used_by(ci);
    }
    auto begin = [](auto& s, VkStructureType t) {
        if constexpr (A::kLoads) s.sType = t;
        else (void)s, (void)t;
    };
    range(a, ci.flags, ci.stageCount);
    array(a, ci.stageCount, ci.pStages, true, [&a](VkPipelineShaderStageCreateInfo& s) { describe(a, s); });
    array(a, 1, ci.pVertexInputState, u.vertices, [&](VkPipelineVertexInputStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        range(a, s.flags, s.vertexBindingDescriptionCount);
        list(a, s.vertexBindingDescriptionCount, s.pVertexBindingDescriptions);
        value(a, s.vertexAttributeDescriptionCount);
        list(a, s.vertexAttributeDescriptionCount, s.pVertexAttributeDescriptions);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pInputAssemblyState, u.vertices, [&](VkPipelineInputAssemblyStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        range(a, s.flags, s.primitiveRestartEnable);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pTessellationState, u.tessellation, [&](VkPipelineTessellationStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO);
        range(a, s.flags, s.patchControlPoints);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pViewportState, u.pixels, [&](VkPipelineViewportStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        range(a, s.flags, s.viewportCount);
        array(a, s.viewportCount, s.pViewports, u.viewports, [&a](VkViewport& v) { value(a, v); });
        value(a, s.scissorCount);
        array(a, s.scissorCount, s.pScissors, u.scissors, [&a](VkRect2D& r) { value(a, r); });
        chain(a, s.pNext);
    });
    array(a, 1, ci.pRasterizationState, true, [&](VkPipelineRasterizationStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        range(a, s.flags, s.lineWidth);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pMultisampleState, u.pixels, [&](VkPipelineMultisampleStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        range(a, s.flags, s.minSampleShading);
        list(a, (static_cast<uint32_t>(s.rasterizationSamples) + 31) / 32, s.pSampleMask);
        range(a, s.alphaToCoverageEnable, s.alphaToOneEnable);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pDepthStencilState, u.depth, [&](VkPipelineDepthStencilStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        range(a, s.flags, s.maxDepthBounds);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pColorBlendState, u.color, [&](VkPipelineColorBlendStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        range(a, s.flags, s.attachmentCount);
        array(a, s.attachmentCount, s.pAttachments, u.blends, [&a](VkPipelineColorBlendAttachmentState& b) { value(a, b); });
        value(a, s.blendConstants);
        chain(a, s.pNext);
    });
    array(a, 1, ci.pDynamicState, true, [&](VkPipelineDynamicStateCreateInfo& s) {
        begin(s, VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        range(a, s.flags, s.dynamicStateCount);
        list(a, s.dynamicStateCount, s.pDynamicStates);
        chain(a, s.pNext);
    });
    a.handle(Kind::kLayout, ci.layout, "pipeline layout");
    a.handle(Kind::kPass, ci.renderPass, "render pass");
    value(a, ci.subpass);
    chain(a, ci.pNext);
}

// --- writing down ---

bool write(Item& it) {  // under g_write_mtx
    if (!g_file.has(it.id)) {
        for (const ItemPtr& n : it.needs) {
            if (!write(*n)) return false;
        }
        if (it.raw.empty() || !g_file.add(it.kind, it.id, it.raw, 0)) return false;
    }
    std::string().swap(it.raw);
    return true;
}

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

uint32_t second_of(int64_t now) {  // of this run
    int64_t first = 0;
    if (g_first_ns.compare_exchange_strong(first, now)) first = now;
    return static_cast<uint32_t>(std::max<int64_t>(now - first, 0) / 1'000'000'000);
}

template <typename T>
Id note(Kind kind, const T& ci, bool ahead) {
    if (!g_on) return {};
    Save a;
    {
        std::shared_lock lock(g_mtx);
        describe(a, const_cast<T&>(ci));
    }
    if (!a.why.empty()) {
        if (g_not_kept.fetch_add(1, std::memory_order_relaxed) < 10) {
            say(true, "A pipeline is not written down for the next starts: " + a.why);
        }
        return {};
    }
    const uint32_t second = second_of(now_ns());
    const Id id = id_of(kind, a.s);
    if (g_file.has(id) || g_full.load(std::memory_order_relaxed)) return id;
    std::lock_guard lock(g_write_mtx);
    bool ok = true;
    for (const ItemPtr& n : a.needs) ok = ok && write(*n);
    if (ok && g_file.add(kind, id, a.s, second, ahead ? File::kAhead : 0)) {
        g_new.fetch_add(1, std::memory_order_relaxed);
    } else if (!g_full.exchange(true)) {
        say(true, "The file of the game's pipelines takes no more (no room?): new ones are not written down");
    }
    return id;
}

// --- the game's calls ---

template <typename Info, typename H>
VkResult created(Kind kind, VkResult r, const Info* ci, const VkAllocationCallbacks* al, const H* out) {
    if (r != VK_SUCCESS) return r;
    ItemPtr it;
    {
        std::shared_lock lock(g_mtx);
        it = take(kind, *ci);
    }
    it->handle = bits(*out);
    it->allocator = al != nullptr;
    if constexpr (std::is_same_v<Info, VkRenderPassCreateInfo>) {
        for (uint32_t i = 0; i < ci->subpassCount; ++i) {
            const VkSubpassDescription& s = ci->pSubpasses[i];
            uint8_t uses = 0;
            for (uint32_t c = 0; c < s.colorAttachmentCount; ++c) {
                if (s.pColorAttachments[c].attachment != VK_ATTACHMENT_UNUSED) uses |= kColor;
            }
            if (s.pDepthStencilAttachment && s.pDepthStencilAttachment->attachment != VK_ATTACHMENT_UNUSED) uses |= kDepth;
            if (s.inputAttachmentCount != 0) uses |= kInput;
            it->uses.push_back(uses);
        }
    }
    std::unique_lock lock(g_mtx);
    g_items[static_cast<size_t>(kind)][bits(*out)] = std::move(it);
    return r;
}
// False: a build still needs it, and release() destroys it.
template <typename H>
bool drop(Kind kind, H h) {
    if (h == VK_NULL_HANDLE) return true;
    ItemPtr gone;  // freed after the lock
    std::unique_lock lock(g_mtx);
    auto& all = g_items[static_cast<size_t>(kind)];
    const auto it = all.find(bits(h));
    if (it == all.end()) return true;
    gone = std::move(it->second);
    all.erase(it);
    gone->gone = true;
    const bool now = gone->users == 0;
    lock.unlock();
    return now;
}

#define MLR_BOOK_PAIR(Object, Handle, kind)                                                                              \
    VKAPI_ATTR VkResult VKAPI_CALL create_##Object(VkDevice d, const Vk##Object##CreateInfo* ci,                          \
                                                   const VkAllocationCallbacks* al, Handle* out) {                       \
        return created(kind, g_next.Create##Object(d, ci, al, out), ci, al, out);                                         \
    }                                                                                                                    \
    VKAPI_ATTR void VKAPI_CALL destroy_##Object(VkDevice d, Handle h, const VkAllocationCallbacks* al) {                  \
        if (drop(kind, h)) g_next.Destroy##Object(d, h, al);                                                              \
    }
MLR_BOOK_PAIR(ShaderModule, VkShaderModule, Kind::kShader)
MLR_BOOK_PAIR(Sampler, VkSampler, Kind::kSampler)
MLR_BOOK_PAIR(DescriptorSetLayout, VkDescriptorSetLayout, Kind::kSetLayout)
MLR_BOOK_PAIR(PipelineLayout, VkPipelineLayout, Kind::kLayout)
MLR_BOOK_PAIR(RenderPass, VkRenderPass, Kind::kPass)
#undef MLR_BOOK_PAIR

}  // namespace

std::string Id::text() const {
    char s[33];
    std::snprintf(s, sizeof(s), "%016llx%016llx", static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
    return s;
}

bool open(VkDevice device, const std::string& path, GetProc next, Log log, Packing packing) {
    g_on = false;
    g_device = device;
    g_log = log;
#define X(n) g_next.n = reinterpret_cast<PFN_vk##n>(next("vk" #n));
    MLR_BOOK_CALLS(X)
#undef X
#define X(n) && g_next.n
    if (!(true MLR_BOOK_CALLS(X))) return false;
#undef X
    {
        std::unique_lock lock(g_mtx);
        for (auto& all : g_items) all.clear();
    }
    g_first_ns = 0;
    g_new = g_not_kept = 0;
    g_full = false;
    g_on = g_file.open(path, packing);
    return g_on;
}

PFN_vkVoidFunction function(std::string_view name) {
    if (!g_on) return nullptr;
#define MLR_BOOK_FN(Object)                                                                  \
    if (name == "vkCreate" #Object) return reinterpret_cast<PFN_vkVoidFunction>(&create_##Object); \
    if (name == "vkDestroy" #Object) return reinterpret_cast<PFN_vkVoidFunction>(&destroy_##Object);
    MLR_BOOK_FN(ShaderModule)
    MLR_BOOK_FN(Sampler)
    MLR_BOOK_FN(DescriptorSetLayout)
    MLR_BOOK_FN(PipelineLayout)
    MLR_BOOK_FN(RenderPass)
#undef MLR_BOOK_FN
    return nullptr;
}

Id made(const VkGraphicsPipelineCreateInfo& ci, bool ahead) { return note(Kind::kGraphics, ci, ahead); }
Id made(const VkComputePipelineCreateInfo& ci) { return note(Kind::kCompute, ci, false); }
void drawn(const Id& pipeline) {
    if (!g_on || !g_file.never_drawn(pipeline) || g_full.load(std::memory_order_relaxed)) return;
    (void)g_file.add(Kind::kDrawn, drawn_name(pipeline), {}, second_of(now_ns()));
}
std::vector<Known> pipelines() { return g_file.pipelines(); }

Attachments attachments(const VkGraphicsPipelineCreateInfo& ci) {
    if (!g_on) return {};
    std::shared_lock lock(g_mtx);
    const uint8_t uses = uses_of(ci);
    return {(uses & kColor) != 0, (uses & kDepth) != 0, (uses & kInput) != 0, (uses & kUnseen) == 0};
}

bool has_depth(VkRenderPass pass) {
    if (!g_on) return false;
    std::shared_lock lock(g_mtx);
    const ItemPtr it = item_of(Kind::kPass, bits(pass));
    return it && std::any_of(it->uses.begin(), it->uses.end(), [](uint8_t u) { return (u & kDepth) != 0; });
}

// --- a build after the game's call ---

struct Later::Impl {
    std::string raw;             // Save::numbered
    std::vector<ItemPtr> needs;  // shader modules are not held, only known

    ~Impl() {
        for (const ItemPtr& it : needs) {
            if (it->kind != Kind::kShader) release(it);
        }
    }
};
Later::Later() = default;
Later::Later(Later&&) noexcept = default;
Later& Later::operator=(Later&&) noexcept = default;
Later::~Later() = default;

Later keep(const VkGraphicsPipelineCreateInfo& ci) {
    Later l;
    if (!g_on) return l;
    Save a;
    a.numbered = true;
    std::unique_lock lock(g_mtx);
    describe(a, const_cast<VkGraphicsPipelineCreateInfo&>(ci));
    if (!a.why.empty()) return l;
    for (const ItemPtr& it : a.needs) {
        if (it->kind == Kind::kShader ? !g_file.has(it->id) : it->allocator) return l;
    }
    for (const ItemPtr& it : a.needs) it->users += it->kind != Kind::kShader;
    l.impl_ = std::make_unique<Later::Impl>();
    l.impl_->raw = std::move(a.s);
    l.impl_->needs = std::move(a.needs);
    return l;
}

VkResult Later::build(PFN_vkCreateGraphicsPipelines create, VkPipelineCache cache, VkPipeline* out) const {
    struct Objects final : Load::Objects {
        const std::vector<ItemPtr>& needs;
        std::vector<ItemPtr> held;
        std::vector<VkShaderModule> own;
        explicit Objects(const std::vector<ItemPtr>& n) : needs(n) {}
        ~Objects() override {
            for (const ItemPtr& it : held) release(it);
            for (VkShaderModule m : own) g_next.DestroyShaderModule(g_device, m, nullptr);
        }
        uint64_t get(Kind kind, const Id& id) override {
            const ItemPtr& it = needs[id.a - 1];
            if (kind != Kind::kShader) return it->handle;
            {
                std::unique_lock lock(g_mtx);
                if (it->handle != 0 && !it->gone) {
                    ++it->users;
                    held.push_back(it);
                    return it->handle;
                }
            }
            const std::string raw = g_file.load(kind, it->id);
            if (raw.empty()) return 0;
            Load a(raw, nullptr);
            VkShaderModuleCreateInfo ci{};
            describe_shader(a, ci);
            VkShaderModule m = VK_NULL_HANDLE;
            if (a.bad || !a.at_end() || g_next.CreateShaderModule(g_device, &ci, nullptr, &m) != VK_SUCCESS) return 0;
            own.push_back(m);
            return bits(m);
        }
    };
    *out = VK_NULL_HANDLE;
    Objects objects(impl_->needs);
    Load a(impl_->raw, &objects);
    VkGraphicsPipelineCreateInfo ci{};
    describe(a, ci);
    if (a.bad || !a.at_end()) return VK_ERROR_UNKNOWN;
    ci.flags &= ~VkPipelineCreateFlags{VK_PIPELINE_CREATE_DERIVATIVE_BIT};
    return create(g_device, cache, 1, &ci, nullptr, out);
}

std::string summary() {
    if (!g_on) return {};
    size_t pipelines = 0, shaders = 0;
    uint64_t bytes = 0;
    g_file.count(pipelines, shaders, bytes);
    char s[200];
    std::snprintf(s, sizeof(s), "written down for the next starts: %zu pipelines (%u of them new in this run), %zu shaders, %.1f MiB; "
                  "%u not kept", pipelines, g_new.load(), shaders, static_cast<double>(bytes) / 1048576.0, g_not_kept.load());
    return s;
}

// --- building again ---

struct Rebuild::Impl final : Load::Objects {
    struct Object {
        std::once_flag once;
        Kind kind{};
        uint64_t handle = 0;
        std::atomic<uint32_t> users{0};  // pipelines that still need it (shader modules)
    };
    struct Job {
        std::string raw;
        bool compute = false;
        std::vector<Id> shaders;
    };
    PFN_vkCreateGraphicsPipelines graphics = nullptr;
    PFN_vkCreateComputePipelines compute = nullptr;
    VkPipelineCache cache = VK_NULL_HANDLE;
    std::unordered_map<Id, Job, IdHash> jobs;  // as it is from the constructor on
    std::mutex mtx;
    std::unordered_map<Id, std::unique_ptr<Object>, IdHash> objects;  // under mtx; an object itself is not

    // Only says which objects a pipeline needs.
    struct Names final : Load::Objects {
        std::vector<Id> shaders;
        uint64_t get(Kind kind, const Id& id) override {
            if (kind == Kind::kShader) shaders.push_back(id);
            return 1;
        }
    };

    Object& object(Kind kind, const Id& id) {
        std::lock_guard lock(mtx);
        auto& o = objects[id];
        if (!o) {
            o = std::make_unique<Object>();
            o->kind = kind;
        }
        return *o;
    }

    uint64_t get(Kind kind, const Id& id) override {
        Object& o = object(kind, id);
        std::call_once(o.once, [&] {
            const std::string raw = g_file.load(kind, id);
            if (raw.empty()) return;
            Load a(raw, this);
            auto create = [&a, &o](auto ci, auto fn, auto handle) {
                if constexpr (std::is_same_v<decltype(ci), VkShaderModuleCreateInfo>) describe_shader(a, ci);
                else describe(a, ci);
                if (!a.bad && a.at_end() && fn(g_device, &ci, nullptr, &handle) == VK_SUCCESS) o.handle = bits(handle);
            };
            switch (kind) {
                case Kind::kShader:
                    create(VkShaderModuleCreateInfo{}, g_next.CreateShaderModule, VkShaderModule{});
                    break;
                case Kind::kSampler: create(VkSamplerCreateInfo{}, g_next.CreateSampler, VkSampler{}); break;
                case Kind::kSetLayout:
                    create(VkDescriptorSetLayoutCreateInfo{}, g_next.CreateDescriptorSetLayout, VkDescriptorSetLayout{});
                    break;
                case Kind::kLayout:
                    create(VkPipelineLayoutCreateInfo{}, g_next.CreatePipelineLayout, VkPipelineLayout{});
                    break;
                case Kind::kPass: create(VkRenderPassCreateInfo{}, g_next.CreateRenderPass, VkRenderPass{}); break;
                default: break;
            }
        });
        return o.handle;
    }

    void destroy(Object& o) {
        if (const uint64_t h = std::exchange(o.handle, 0)) destroy_object(o.kind, h);
    }

    void done(const Job& job) {
        for (const Id& id : job.shaders) {
            Object& o = object(Kind::kShader, id);
            if (o.users.fetch_sub(1, std::memory_order_acq_rel) == 1) destroy(o);
        }
    }
};

Rebuild::Rebuild(const std::vector<Id>& pipelines, PFN_vkCreateGraphicsPipelines graphics,
                 PFN_vkCreateComputePipelines compute, VkPipelineCache cache)
    : impl_(std::make_unique<Impl>()) {
    impl_->graphics = graphics;
    impl_->compute = compute;
    impl_->cache = cache;
    for (const Id& id : pipelines) {
        const Kind kind = g_file.kind_of(id);
        if (kind != Kind::kGraphics && kind != Kind::kCompute) continue;
        auto [it, added] = impl_->jobs.try_emplace(id);
        if (!added) continue;
        Impl::Job& job = it->second;
        job.raw = g_file.load(kind, id);
        job.compute = kind == Kind::kCompute;
        if (job.raw.empty()) continue;
        Impl::Names names;
        Load a(job.raw, &names);
        if (job.compute) {
            VkComputePipelineCreateInfo ci{};
            describe(a, ci);
        } else {
            VkGraphicsPipelineCreateInfo ci{};
            describe(a, ci);
        }
        job.shaders = std::move(names.shaders);
        for (const Id& s : job.shaders) impl_->object(Kind::kShader, s).users.fetch_add(1, std::memory_order_relaxed);
    }
}

Rebuild::~Rebuild() {
    for (const Kind kind : {Kind::kShader, Kind::kLayout, Kind::kPass, Kind::kSetLayout, Kind::kSampler}) {
        for (auto& [id, o] : impl_->objects) {
            if (o->kind == kind) impl_->destroy(*o);
        }
    }
}

Rebuild::Result Rebuild::build(const Id& pipeline) {
    const auto it = impl_->jobs.find(pipeline);
    if (it == impl_->jobs.end() || it->second.raw.empty()) return Result::kMissing;
    const Impl::Job& job = it->second;
    Load a(job.raw, impl_.get());
    VkPipeline pipe = VK_NULL_HANDLE;
    VkResult r = VK_ERROR_UNKNOWN;
    // Only the cache entry is wanted: nothing of an earlier pipeline to lean on, and compiling is the point.
    constexpr VkPipelineCreateFlags kNot = VK_PIPELINE_CREATE_DERIVATIVE_BIT |
                                           VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT |
                                           VK_PIPELINE_CREATE_EARLY_RETURN_ON_FAILURE_BIT;
    if (job.compute) {
        VkComputePipelineCreateInfo ci{};
        describe(a, ci);
        ci.flags &= ~kNot;
        if (!a.bad && a.at_end()) r = impl_->compute(g_device, impl_->cache, 1, &ci, nullptr, &pipe);
    } else {
        VkGraphicsPipelineCreateInfo ci{};
        describe(a, ci);
        ci.flags &= ~kNot;
        if (!a.bad && a.at_end()) r = impl_->graphics(g_device, impl_->cache, 1, &ci, nullptr, &pipe);
    }
    const bool whole = !a.bad && a.at_end();
    if (pipe != VK_NULL_HANDLE) g_next.DestroyPipeline(g_device, pipe, nullptr);
    impl_->done(job);
    return !whole ? Result::kMissing : r == VK_SUCCESS ? Result::kBuilt : Result::kFailed;
}

void Rebuild::leave(const Id& pipeline) {
    if (const auto it = impl_->jobs.find(pipeline); it != impl_->jobs.end()) impl_->done(it->second);
}

}  // namespace machlator::gfx::mvk::book
