#include "set_fold.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <type_traits>
#include <unordered_map>
#include <utility>

namespace machlator::gfx::mvk::fold {
namespace {

// --- the driver ---

#define MLR_FOLD_NEEDED(X)                                                                                              \
    X(CreateDescriptorSetLayout)                                                                                        \
    X(DestroyDescriptorSetLayout)                                                                                       \
    X(CreatePipelineLayout)                                                                                             \
    X(DestroyPipelineLayout)                                                                                            \
    X(CreateShaderModule)                                                                                               \
    X(DestroyShaderModule)                                                                                              \
    X(CreateGraphicsPipelines)                                                                                          \
    X(CreateComputePipelines)                                                                                           \
    X(CreateDescriptorPool)                                                                                             \
    X(AllocateDescriptorSets)                                                                                           \
    X(UpdateDescriptorSets)                                                                                             \
    X(AllocateCommandBuffers)                                                                                           \
    X(FreeCommandBuffers)                                                                                               \
    X(DestroyCommandPool)                                                                                               \
    X(ResetCommandPool)                                                                                                 \
    X(BeginCommandBuffer)                                                                                               \
    X(ResetCommandBuffer)                                                                                               \
    X(CmdBindPipeline)                                                                                                  \
    X(CmdBindDescriptorSets)                                                                                            \
    X(CmdDraw)                                                                                                          \
    X(CmdDrawIndexed)                                                                                                   \
    X(CmdDrawIndirect)                                                                                                  \
    X(CmdDrawIndexedIndirect)                                                                                           \
    X(CmdDispatch)                                                                                                      \
    X(CmdDispatchIndirect)
// Newer than Vulkan 1.0, or an extension's: not offered to the game when the driver has none.
#define MLR_FOLD_OPTIONAL(X)                                                                                            \
    X(UpdateDescriptorSetWithTemplate)                                                                                  \
    X(CmdDispatchBase)                                                                                                  \
    X(CmdDrawIndirectCount)                                                                                             \
    X(CmdDrawIndexedIndirectCount)

struct Driver {
#define X(n) PFN_vk##n n = nullptr;
    MLR_FOLD_NEEDED(X)
    MLR_FOLD_OPTIONAL(X)
#undef X
    PFN_vkCmdPushDescriptorSetKHR CmdPushDescriptorSet = nullptr;
};

Driver g_drv;
VkDevice g_device = VK_NULL_HANDLE;
Log g_log = nullptr;
bool g_on = false;        // start() went well
uint32_t g_max = 0;       // the driver's maximum
uint32_t g_first = 0;     // first of the game's sets that is folded: g_max - 1
// Set with the first shader or layout that has more than g_max sets, and never cleared. Until then every call goes straight
// through.
std::atomic<bool> g_active{false};

[[gnu::format(printf, 2, 3)]] void say(bool warning, const char* fmt, ...) {
    if (!g_log) return;
    char text[900];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(text, sizeof(text), fmt, ap);
    va_end(ap);
    g_log(warning, text);
}

template <typename H>
uint64_t bits(H h) {
    if constexpr (std::is_pointer_v<H>) return reinterpret_cast<uint64_t>(h);
    else return static_cast<uint64_t>(h);
}

bool dynamic(VkDescriptorType t) {
    return t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC || t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
}

uint32_t folded_binding(uint32_t set, uint32_t binding) { return binding * kMaxFolded + (set - g_first); }

// --- what the game's set layouts hold ---

struct Binding {
    uint32_t number = 0;
    VkDescriptorType type{};
    uint32_t count = 0;
    VkShaderStageFlags stages = 0;
    VkDescriptorBindingFlags flags = 0;
    std::vector<VkSampler> samplers;
};

struct SetLayout {
    VkDescriptorSetLayoutCreateFlags flags = 0;
    std::vector<Binding> bindings;  // by number, without the empty ones
    uint32_t dynamics = 0;          // dynamic offsets vkCmdBindDescriptorSets takes for it
};

// --- the sets made here ---

// Which of the game's sets, and in which state of theirs, one of ours is a copy of.
struct Key {
    uint32_t n = 0;
    std::array<uint64_t, 2 * kMaxFolded> v{};  // handle, generation
    void add(uint64_t set, uint64_t generation) {
        v[n++] = set;
        v[n++] = generation;
    }
    bool operator==(const Key& o) const { return n == o.n && std::equal(v.begin(), v.begin() + n, o.v.begin()); }
};
struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = 0x9E3779B97F4A7C15ull;
        for (uint32_t i = 0; i < k.n; ++i) {
            h = (h ^ k.v[i]) * 0xFF51AFD7ED558CCDull;
            h ^= h >> 32;
        }
        return static_cast<size_t>(h);
    }
};

struct Copy {
    VkDescriptorSet set = VK_NULL_HANDLE;
    std::atomic<uint32_t> refs{0};  // recordings of command buffers it is bound in: only reused at 0
    uint64_t used = 0;              // g_tick of the last bind, under Merged::mtx
};

// One per content: pipeline layouts with the same upper sets share it, and with it the copies.
struct Merged {
    VkDescriptorSetLayout layout = VK_NULL_HANDLE;
    std::vector<VkDescriptorPoolSize> sizes;  // for one set
    uint32_t inline_blocks = 0;
    std::mutex mtx;
    std::unordered_map<Key, Copy*, KeyHash> live;  // under mtx
    std::vector<Copy*> free;                       // under mtx
    uint32_t next_pool = 16;                       // under mtx
};

// Of the layouts with at least g_max sets. One with exactly that many stays as the game made it: the driver takes it. It is
// known here because the game may bind its last set with such a layout and use it with one that is folded, or the other way
// round (layouts are compatible up to the first set that differs).
struct PipelineLayout {
    VkPipelineLayout handle = VK_NULL_HANDLE;
    bool folded = false;
    std::vector<uint32_t> dynamics;  // of each of the game's sets
    Merged* merged = nullptr;        // null: no folded set holds anything
    std::vector<uint32_t> parts;     // the folded sets that do, counted from g_first
    struct From {
        uint32_t part, binding, to, count;
    };
    std::vector<From> copies;
    // Dynamic offsets go by binding number: (folded set, which of its offsets), in the order of the merged set.
    std::vector<std::pair<uint32_t, uint32_t>> offsets;
};
using LayoutPtr = std::shared_ptr<const PipelineLayout>;

// --- a command buffer being recorded ---

struct Bound {
    uint64_t set = 0, generation = 0;
    std::vector<uint32_t> offsets;
};

struct Point {
    LayoutPtr layout;  // of the bound pipeline, when it uses the driver's last set
    std::array<Bound, kMaxFolded> bound;
    Merged* merged = nullptr;  // `copy` is one of its
    Copy* copy = nullptr;
    bool sets_changed = true;  // since `copy` was chosen
    bool dirty = false;        // the driver's last set may have to be bound before the next draw / dispatch
    bool own = false;          // the driver's last set is the game's own, not a copy
};

struct Commands {
    std::atomic<uint64_t> pool{0};  // read for the buffers of all pools when one is reset
    std::array<Point, 2> point;  // graphics, compute
    std::vector<Copy*> used;
};

// --- tables ---

std::shared_mutex g_mtx;  // the five below
std::unordered_map<uint64_t, std::shared_ptr<const SetLayout>> g_set_layouts;
std::unordered_map<uint64_t, LayoutPtr> g_layouts;    // only those with g_max sets or more
std::unordered_map<uint64_t, LayoutPtr> g_pipelines;  // only those of such a layout
std::unordered_map<uint64_t, VkShaderModule> g_folded_shaders;  // a module the driver takes as it is -> the same, folded
std::unordered_map<std::string, std::unique_ptr<Merged>> g_merged;

// Every write to a descriptor set and every allocation gives the handle a new number: a copy of what it held is not used
// again, nor is one of a freed set whose handle came back.
std::shared_mutex g_gen_mtx;
std::unordered_map<uint64_t, uint64_t> g_generations;
uint64_t g_generation = 0;

// Entries stay for good (a driver gives freed handles out again), so a pointer found once stays valid.
std::shared_mutex g_cmd_mtx;
std::unordered_map<uint64_t, std::unique_ptr<Commands>> g_commands;

std::atomic<uint64_t> g_tick{0};  // command buffers begun
std::atomic<uint64_t> g_made{0}, g_copied{0}, g_binds{0};
std::atomic<uint32_t> g_highest{0};

Commands* commands(VkCommandBuffer cb, bool create) {
    thread_local uint64_t t_cb = 0;
    thread_local Commands* t_c = nullptr;
    const uint64_t h = bits(cb);
    if (t_cb == h && t_c) return t_c;
    Commands* c = nullptr;
    {
        std::shared_lock lock(g_cmd_mtx);
        if (auto it = g_commands.find(h); it != g_commands.end()) c = it->second.get();
    }
    if (!c) {
        if (!create) return nullptr;
        std::unique_lock lock(g_cmd_mtx);
        auto& slot = g_commands[h];
        if (!slot) slot = std::make_unique<Commands>();
        c = slot.get();
    }
    t_cb = h;
    t_c = c;
    return c;
}

// The recording is gone: the copies bound in it are free for others, once no other recording has them.
void forget(Commands& c) {
    for (Copy* p : c.used) p->refs.fetch_sub(1, std::memory_order_release);
    c.used.clear();
    for (Point& p : c.point) {
        p.layout.reset();
        for (Bound& b : p.bound) {
            b.set = b.generation = 0;
            b.offsets.clear();
        }
        p.merged = nullptr;
        p.copy = nullptr;
        p.sets_changed = true;
        p.dirty = p.own = false;
    }
}

void forget_pool(VkCommandPool pool) {
    std::shared_lock lock(g_cmd_mtx);
    for (auto& [h, c] : g_commands) {
        if (c->pool.load(std::memory_order_relaxed) == bits(pool)) forget(*c);
    }
}

// --- copies of the game's sets ---

// Under m.mtx.
bool grow(Merged& m) {
    const uint32_t n = m.next_pool;
    std::vector<VkDescriptorPoolSize> sizes = m.sizes;
    for (auto& s : sizes) s.descriptorCount *= n;
    VkDescriptorPoolInlineUniformBlockCreateInfo blocks{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_INLINE_UNIFORM_BLOCK_CREATE_INFO};
    blocks.maxInlineUniformBlockBindings = m.inline_blocks * n;
    VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    ci.pNext = m.inline_blocks ? &blocks : nullptr;
    ci.maxSets = n;
    ci.poolSizeCount = static_cast<uint32_t>(sizes.size());
    ci.pPoolSizes = sizes.data();
    VkDescriptorPool pool = VK_NULL_HANDLE;
    VkResult r = g_drv.CreateDescriptorPool(g_device, &ci, nullptr, &pool);
    std::vector<VkDescriptorSet> sets(n);
    if (r == VK_SUCCESS) {
        const std::vector<VkDescriptorSetLayout> layouts(n, m.layout);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = pool;
        ai.descriptorSetCount = n;
        ai.pSetLayouts = layouts.data();
        r = g_drv.AllocateDescriptorSets(g_device, &ai, sets.data());
    }
    if (r != VK_SUCCESS) {
        static std::atomic<uint32_t> s_said{0};
        if (s_said.fetch_add(1) < 5) say(true, "No memory for %u more folded descriptor sets: VkResult %d", n, static_cast<int>(r));
        return false;
    }
    for (VkDescriptorSet s : sets) {
        Copy* c = new Copy;  // with its pool, for the rest of the run
        c->set = s;
        m.free.push_back(c);
    }
    g_made.fetch_add(n, std::memory_order_relaxed);
    m.next_pool = std::min<uint32_t>(n * 2, 512);
    return true;
}

// Copies no recording has: of sets that were written again since, or not bound for a while. Under m.mtx.
void reclaim(Merged& m) {
    constexpr uint64_t kIdle = 256;
    const uint64_t now = g_tick.load(std::memory_order_relaxed);
    std::shared_lock lock(g_gen_mtx);
    auto stale = [](const Key& k) {
        for (uint32_t i = 0; i < k.n; i += 2) {
            const auto it = g_generations.find(k.v[i]);
            if (it != g_generations.end() && it->second != k.v[i + 1]) return true;
        }
        return false;
    };
    for (auto it = m.live.begin(); it != m.live.end();) {
        Copy* c = it->second;
        if (c->refs.load(std::memory_order_acquire) == 0 && (now - c->used > kIdle || stale(it->first))) {
            m.free.push_back(c);
            it = m.live.erase(it);
        } else {
            ++it;
        }
    }
}

Copy* acquire(const PipelineLayout& l, const Key& key, const std::array<Bound, kMaxFolded>& bound) {
    Merged& m = *l.merged;
    std::lock_guard lock(m.mtx);
    Copy* c = nullptr;
    if (auto it = m.live.find(key); it != m.live.end()) {
        c = it->second;
    } else {
        if (m.free.empty()) reclaim(m);
        if (m.free.empty() && !grow(m)) return nullptr;
        c = m.free.back();
        m.free.pop_back();
        std::vector<VkCopyDescriptorSet> copies;
        copies.reserve(l.copies.size());
        for (const auto& f : l.copies) {
            if (bound[f.part].set == 0) continue;
            VkCopyDescriptorSet d{VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET};
            d.srcSet = (VkDescriptorSet)bound[f.part].set;  // a pointer or a number, by the platform
            d.srcBinding = f.binding;
            d.dstSet = c->set;
            d.dstBinding = f.to;
            d.descriptorCount = f.count;
            copies.push_back(d);
        }
        g_drv.UpdateDescriptorSets(g_device, 0, nullptr, static_cast<uint32_t>(copies.size()), copies.data());
        m.live.emplace(key, c);
        g_copied.fetch_add(1, std::memory_order_relaxed);
    }
    c->refs.fetch_add(1, std::memory_order_relaxed);
    c->used = g_tick.load(std::memory_order_relaxed);
    return c;
}

void bind_last(VkCommandBuffer cb, Commands& c, VkPipelineBindPoint at, Point& p) {
    p.dirty = false;
    const PipelineLayout& l = *p.layout;
    if (!l.folded) {
        const Bound& b = p.bound[0];
        if (p.own || b.set == 0 || b.offsets.size() != l.dynamics[g_first]) return;
        const VkDescriptorSet set = (VkDescriptorSet)b.set;
        g_drv.CmdBindDescriptorSets(cb, at, l.handle, g_first, 1, &set, static_cast<uint32_t>(b.offsets.size()),
                                    b.offsets.data());
        p.own = true;
        return;
    }
    if (p.sets_changed || p.merged != l.merged || !p.copy) {
        Key key;
        bool any = false;
        for (uint32_t part : l.parts) {
            key.add(p.bound[part].set, p.bound[part].generation);
            any |= p.bound[part].set != 0;
        }
        if (!any) return;  // the game has bound none of them: nothing to copy yet
        Copy* copy = acquire(l, key, p.bound);
        if (!copy) return;
        c.used.push_back(copy);
        p.copy = copy;
        p.merged = l.merged;
        p.sets_changed = false;
    }
    uint32_t few[32];
    std::vector<uint32_t> many;
    uint32_t* offsets = few;
    if (l.offsets.size() > std::size(few)) {
        many.resize(l.offsets.size());
        offsets = many.data();
    }
    uint32_t n = 0;
    for (const auto& [part, i] : l.offsets) {
        const auto& have = p.bound[part].offsets;
        offsets[n++] = i < have.size() ? have[i] : 0;
    }
    g_drv.CmdBindDescriptorSets(cb, at, l.handle, g_first, 1, &p.copy->set, n, offsets);
    p.own = false;
    g_binds.fetch_add(1, std::memory_order_relaxed);
}

void before(VkCommandBuffer cb, VkPipelineBindPoint at) {
    if (!g_active.load(std::memory_order_relaxed)) return;
    Commands* c = commands(cb, false);
    if (!c) return;
    Point& p = c->point[at];
    if (p.dirty && p.layout) bind_last(cb, *c, at, p);
}

// --- layouts ---

VKAPI_ATTR VkResult VKAPI_CALL create_set_layout(VkDevice d, const VkDescriptorSetLayoutCreateInfo* ci,
                                                 const VkAllocationCallbacks* a, VkDescriptorSetLayout* out) {
    const VkResult r = g_drv.CreateDescriptorSetLayout(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    auto l = std::make_shared<SetLayout>();
    l->flags = ci->flags;
    const VkDescriptorBindingFlags* flags = nullptr;
    for (auto* n = static_cast<const VkBaseInStructure*>(ci->pNext); n; n = n->pNext) {
        if (n->sType != VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO) continue;
        const auto* f = reinterpret_cast<const VkDescriptorSetLayoutBindingFlagsCreateInfo*>(n);
        if (f->bindingCount == ci->bindingCount) flags = f->pBindingFlags;
    }
    for (uint32_t i = 0; i < ci->bindingCount; ++i) {
        const VkDescriptorSetLayoutBinding& b = ci->pBindings[i];
        if (b.descriptorCount == 0) continue;
        Binding o;
        o.number = b.binding;
        o.type = b.descriptorType;
        o.count = b.descriptorCount;
        o.stages = b.stageFlags;
        o.flags = flags ? flags[i] : 0;
        if (b.pImmutableSamplers &&
            (b.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLER || b.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
            o.samplers.assign(b.pImmutableSamplers, b.pImmutableSamplers + b.descriptorCount);
        }
        if (dynamic(o.type)) l->dynamics += o.count;
        l->bindings.push_back(std::move(o));
    }
    std::sort(l->bindings.begin(), l->bindings.end(), [](const Binding& x, const Binding& y) { return x.number < y.number; });
    std::unique_lock lock(g_mtx);
    g_set_layouts[bits(*out)] = std::move(l);
    return r;
}

VKAPI_ATTR void VKAPI_CALL destroy_set_layout(VkDevice d, VkDescriptorSetLayout l, const VkAllocationCallbacks* a) {
    if (l != VK_NULL_HANDLE) {
        std::unique_lock lock(g_mtx);
        g_set_layouts.erase(bits(l));
    }
    g_drv.DestroyDescriptorSetLayout(d, l, a);
}

// Under g_mtx (exclusive). `bindings`: numbered as in the merged set, in that order. Null: the driver refused it.
Merged* merged_for(const std::vector<Binding>& bindings) {
    std::string content;
    auto put = [&content](uint64_t v) { content.append(reinterpret_cast<const char*>(&v), sizeof(v)); };
    for (const Binding& b : bindings) {
        for (uint64_t v : {uint64_t{b.number}, uint64_t{static_cast<uint32_t>(b.type)}, uint64_t{b.count},
                           uint64_t{b.stages}, uint64_t{b.flags}, uint64_t{b.samplers.size()}}) {
            put(v);
        }
        for (VkSampler s : b.samplers) put(bits(s));
    }
    auto& slot = g_merged[content];
    if (slot) return slot.get();

    auto m = std::make_unique<Merged>();
    std::vector<VkDescriptorSetLayoutBinding> list;
    std::vector<VkDescriptorBindingFlags> flags;
    for (const Binding& b : bindings) {
        list.push_back({b.number, b.type, b.count, b.stages, b.samplers.empty() ? nullptr : b.samplers.data()});
        flags.push_back(b.flags);
        if (b.type == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK) ++m->inline_blocks;
        auto it = std::find_if(m->sizes.begin(), m->sizes.end(), [&b](const VkDescriptorPoolSize& s) { return s.type == b.type; });
        if (it == m->sizes.end()) m->sizes.push_back({b.type, b.count});
        else it->descriptorCount += b.count;
    }
    const bool any_flag = std::any_of(flags.begin(), flags.end(), [](VkDescriptorBindingFlags f) { return f != 0; });
    VkDescriptorSetLayoutBindingFlagsCreateInfo fi{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO};
    fi.bindingCount = static_cast<uint32_t>(flags.size());
    fi.pBindingFlags = flags.data();
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    ci.pNext = any_flag ? &fi : nullptr;
    ci.bindingCount = static_cast<uint32_t>(list.size());
    ci.pBindings = list.data();
    if (const VkResult r = g_drv.CreateDescriptorSetLayout(g_device, &ci, nullptr, &m->layout); r != VK_SUCCESS) {
        say(true, "The folded descriptor set of %zu bindings was refused: VkResult %d", list.size(), static_cast<int>(r));
        g_merged.erase(content);
        return nullptr;
    }
    slot = std::move(m);
    return slot.get();
}

// A set layout the game never made (or has destroyed) ends in a crash inside the driver: written down before that.
void check_set_layouts(const VkPipelineLayoutCreateInfo* ci) {
    uint32_t unknown = 0;
    {
        std::shared_lock lock(g_mtx);
        for (uint32_t s = 0; s < ci->setLayoutCount; ++s) {
            unknown += ci->pSetLayouts[s] != VK_NULL_HANDLE && !g_set_layouts.count(bits(ci->pSetLayouts[s]));
        }
    }
    static std::atomic<uint32_t> s_said{0};
    if (unknown && s_said.fetch_add(1) < 5) {
        say(true, "vkCreatePipelineLayout: %u of %u descriptor set layouts are not among those the game made", unknown,
            ci->setLayoutCount);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL create_pipeline_layout(VkDevice d, const VkPipelineLayoutCreateInfo* ci,
                                                      const VkAllocationCallbacks* a, VkPipelineLayout* out) {
    check_set_layouts(ci);
    uint32_t seen = g_highest.load(std::memory_order_relaxed);
    while (ci->setLayoutCount > seen && !g_highest.compare_exchange_weak(seen, ci->setLayoutCount)) {}
    const bool most = ci->setLayoutCount > seen;
    if (ci->setLayoutCount <= g_first) return g_drv.CreatePipelineLayout(d, ci, a, out);
    auto l = std::make_shared<PipelineLayout>();
    l->folded = ci->setLayoutCount > g_max;
    if (l->folded) g_active.store(true, std::memory_order_release);
    std::vector<Binding> upper;
    std::string shape;  // for the log: bindings in each set
    uint32_t odd = 0;
    std::unique_lock lock(g_mtx);
    for (uint32_t s = 0; s < ci->setLayoutCount; ++s) {
        const SetLayout* sl = nullptr;
        if (ci->pSetLayouts[s] != VK_NULL_HANDLE) {
            if (auto it = g_set_layouts.find(bits(ci->pSetLayouts[s])); it != g_set_layouts.end()) sl = it->second.get();
        }
        l->dynamics.push_back(sl ? sl->dynamics : 0);
        shape += (s ? " " : "") + std::to_string(sl ? sl->bindings.size() : 0);
        if (!l->folded || s < g_first || !sl || sl->bindings.empty()) continue;
        if (s - g_first >= kMaxFolded) {
            lock.unlock();
            say(true, "vkCreatePipelineLayout with %u descriptor sets: at most %u fit (the driver has %u)", ci->setLayoutCount,
                g_first + kMaxFolded, g_max);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        // Descriptors written after the bind, or pushed into the command buffer, would not reach the copy.
        if (sl->flags & (VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT |
                         VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR)) {
            ++odd;
        }
        l->parts.push_back(s - g_first);
        for (Binding b : sl->bindings) {
            l->copies.push_back({s - g_first, b.number, folded_binding(s, b.number), b.count});
            b.number = folded_binding(s, b.number);
            b.flags &= VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
            upper.push_back(std::move(b));
        }
    }
    std::sort(upper.begin(), upper.end(), [](const Binding& x, const Binding& y) { return x.number < y.number; });
    if (!upper.empty()) {
        l->merged = merged_for(upper);
        if (!l->merged) return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    // Which of its set's offsets each dynamic buffer takes.
    std::array<uint32_t, kMaxFolded> next{};
    for (const Binding& b : upper) {  // within one set the order of the numbers is the same as in the game's
        if (!dynamic(b.type)) continue;
        for (uint32_t i = 0; i < b.count; ++i) l->offsets.emplace_back(b.number % kMaxFolded, next[b.number % kMaxFolded]++);
    }

    std::vector<VkDescriptorSetLayout> sets(ci->pSetLayouts, ci->pSetLayouts + g_first);
    if (l->merged) sets.push_back(l->merged->layout);
    VkPipelineLayoutCreateInfo use = *ci;
    if (l->folded) {
        use.setLayoutCount = static_cast<uint32_t>(sets.size());
        use.pSetLayouts = sets.data();
    }
    const VkResult r = g_drv.CreatePipelineLayout(d, &use, a, out);
    if (r != VK_SUCCESS) return r;
    l->handle = *out;
    g_layouts[bits(*out)] = l;
    lock.unlock();
    if (!l->folded) return r;

    if (most) {
        say(false, "The game uses %u descriptor sets in a pipeline layout, the driver has %u: sets %u and up go into one "
            "(bindings in each set: %s)", ci->setLayoutCount, g_max, g_first, shape.c_str());
    }
    if (odd) {
        static std::atomic<uint32_t> s_said{0};
        if (s_said.fetch_add(1) < 5) {
            say(true, "A pipeline layout with folded sets: %u of them are written after they are bound, or pushed (what they "
                "hold may be missing)", odd);
        }
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL destroy_pipeline_layout(VkDevice d, VkPipelineLayout l, const VkAllocationCallbacks* a) {
    if (l != VK_NULL_HANDLE && g_active.load(std::memory_order_relaxed)) {
        // A game may destroy it while its pipelines live on, and the sets here are bound with it: never given back to the
        // driver (they are small).
        std::unique_lock lock(g_mtx);
        if (g_layouts.erase(bits(l)) != 0) return;
    } else if (l != VK_NULL_HANDLE) {
        std::unique_lock lock(g_mtx);
        g_layouts.erase(bits(l));
    }
    g_drv.DestroyPipelineLayout(d, l, a);
}

VKAPI_ATTR VkResult VKAPI_CALL create_shader(VkDevice d, const VkShaderModuleCreateInfo* ci, const VkAllocationCallbacks* a,
                                             VkShaderModule* out) {
    std::vector<uint32_t> changed;
    const int highest = fold_shader(ci->pCode, ci->codeSize / 4, g_first, changed);
    if (highest == -2) {
        static std::atomic<uint32_t> s_said{0};
        if (s_said.fetch_add(1) < 5) {
            say(true, "vkCreateShaderModule: a descriptor set above %u, the driver has %u", g_first + kMaxFolded - 1, g_max);
        }
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    if (changed.empty()) return g_drv.CreateShaderModule(d, ci, a, out);
    VkShaderModuleCreateInfo use = *ci;
    use.codeSize = changed.size() * 4;
    use.pCode = changed.data();
    if (highest >= static_cast<int>(g_max)) {  // only a folded layout can have it
        g_active.store(true, std::memory_order_release);
        return g_drv.CreateShaderModule(d, &use, a, out);
    }
    // The last set the driver has: which of the two is right depends on the layout it is used with.
    const VkResult r = g_drv.CreateShaderModule(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    VkShaderModule folded = VK_NULL_HANDLE;
    if (g_drv.CreateShaderModule(d, &use, nullptr, &folded) == VK_SUCCESS) {
        std::unique_lock lock(g_mtx);
        g_folded_shaders[bits(*out)] = folded;
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL destroy_shader(VkDevice d, VkShaderModule m, const VkAllocationCallbacks* a) {
    if (m != VK_NULL_HANDLE) {
        VkShaderModule folded = VK_NULL_HANDLE;
        {
            std::unique_lock lock(g_mtx);
            if (auto it = g_folded_shaders.find(bits(m)); it != g_folded_shaders.end()) {
                folded = it->second;
                g_folded_shaders.erase(it);
            }
        }
        if (folded != VK_NULL_HANDLE) g_drv.DestroyShaderModule(d, folded, nullptr);
    }
    g_drv.DestroyShaderModule(d, m, a);
}

// --- pipelines ---

bool folded_layout(VkPipelineLayout l) {  // under g_mtx
    const auto it = g_layouts.find(bits(l));
    return it != g_layouts.end() && it->second->folded;
}

void use_folded(VkPipelineShaderStageCreateInfo& s) {  // under g_mtx
    if (auto it = g_folded_shaders.find(bits(s.module)); it != g_folded_shaders.end()) s.module = it->second;
}

void pipeline_made(VkPipeline pipeline, VkPipelineLayout layout) {  // under g_mtx (exclusive)
    if (pipeline == VK_NULL_HANDLE) return;
    if (auto it = g_layouts.find(bits(layout)); it != g_layouts.end()) g_pipelines[bits(pipeline)] = it->second;
    else g_pipelines.erase(bits(pipeline));  // the handle of a destroyed one may have come back
}

VKAPI_ATTR VkResult VKAPI_CALL create_graphics(VkDevice d, VkPipelineCache c, uint32_t n,
                                               const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a,
                                               VkPipeline* out) {
    std::vector<VkGraphicsPipelineCreateInfo> use(ci, ci + n);
    std::vector<std::vector<VkPipelineShaderStageCreateInfo>> stages(n);
    {
        std::shared_lock lock(g_mtx);
        for (uint32_t i = 0; i < n; ++i) {
            if (!folded_layout(ci[i].layout)) continue;
            stages[i].assign(ci[i].pStages, ci[i].pStages + ci[i].stageCount);
            for (auto& s : stages[i]) use_folded(s);
            use[i].pStages = stages[i].data();
        }
    }
    const VkResult r = g_drv.CreateGraphicsPipelines(d, c, n, use.data(), a, out);
    std::unique_lock lock(g_mtx);
    for (uint32_t i = 0; i < n; ++i) pipeline_made(out[i], ci[i].layout);
    return r;
}

VKAPI_ATTR VkResult VKAPI_CALL create_compute(VkDevice d, VkPipelineCache c, uint32_t n,
                                              const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks* a,
                                              VkPipeline* out) {
    std::vector<VkComputePipelineCreateInfo> use(ci, ci + n);
    {
        std::shared_lock lock(g_mtx);
        for (auto& u : use) {
            if (folded_layout(u.layout)) use_folded(u.stage);
        }
    }
    const VkResult r = g_drv.CreateComputePipelines(d, c, n, use.data(), a, out);
    std::unique_lock lock(g_mtx);
    for (uint32_t i = 0; i < n; ++i) pipeline_made(out[i], ci[i].layout);
    return r;
}

// --- descriptor sets ---

void renew(uint64_t set) { g_generations[set] = ++g_generation; }  // under g_gen_mtx

VKAPI_ATTR VkResult VKAPI_CALL allocate_sets(VkDevice d, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    const VkResult r = g_drv.AllocateDescriptorSets(d, ai, out);
    if (r == VK_SUCCESS && g_active.load(std::memory_order_acquire)) {
        std::unique_lock lock(g_gen_mtx);
        for (uint32_t i = 0; i < ai->descriptorSetCount; ++i) renew(bits(out[i]));
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL update_sets(VkDevice d, uint32_t nw, const VkWriteDescriptorSet* w, uint32_t nc,
                                       const VkCopyDescriptorSet* c) {
    g_drv.UpdateDescriptorSets(d, nw, w, nc, c);
    if (!g_active.load(std::memory_order_acquire)) return;
    std::unique_lock lock(g_gen_mtx);
    for (uint32_t i = 0; i < nw; ++i) renew(bits(w[i].dstSet));
    for (uint32_t i = 0; i < nc; ++i) renew(bits(c[i].dstSet));
}

VKAPI_ATTR void VKAPI_CALL update_set_with_template(VkDevice d, VkDescriptorSet s, VkDescriptorUpdateTemplate t, const void* p) {
    g_drv.UpdateDescriptorSetWithTemplate(d, s, t, p);
    if (!g_active.load(std::memory_order_acquire)) return;
    std::unique_lock lock(g_gen_mtx);
    renew(bits(s));
}

// --- command buffers ---

VKAPI_ATTR VkResult VKAPI_CALL allocate_commands(VkDevice d, const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    const VkResult r = g_drv.AllocateCommandBuffers(d, ai, out);
    if (r != VK_SUCCESS) return r;
    for (uint32_t i = 0; i < ai->commandBufferCount; ++i) {
        Commands* c = commands(out[i], true);
        forget(*c);
        c->pool.store(bits(ai->commandPool), std::memory_order_relaxed);
    }
    return r;
}

VKAPI_ATTR void VKAPI_CALL free_commands(VkDevice d, VkCommandPool pool, uint32_t n, const VkCommandBuffer* cb) {
    for (uint32_t i = 0; i < n; ++i) {
        if (Commands* c = cb[i] ? commands(cb[i], false) : nullptr) {
            forget(*c);
            c->pool.store(0, std::memory_order_relaxed);
        }
    }
    g_drv.FreeCommandBuffers(d, pool, n, cb);
}

VKAPI_ATTR void VKAPI_CALL destroy_command_pool(VkDevice d, VkCommandPool pool, const VkAllocationCallbacks* a) {
    if (pool != VK_NULL_HANDLE) forget_pool(pool);
    g_drv.DestroyCommandPool(d, pool, a);
}

VKAPI_ATTR VkResult VKAPI_CALL reset_command_pool(VkDevice d, VkCommandPool pool, VkCommandPoolResetFlags f) {
    forget_pool(pool);
    return g_drv.ResetCommandPool(d, pool, f);
}

VKAPI_ATTR VkResult VKAPI_CALL begin_commands(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    g_tick.fetch_add(1, std::memory_order_relaxed);
    if (g_active.load(std::memory_order_relaxed)) {
        if (Commands* c = commands(cb, false)) forget(*c);
    }
    return g_drv.BeginCommandBuffer(cb, bi);
}

VKAPI_ATTR VkResult VKAPI_CALL reset_commands(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    if (g_active.load(std::memory_order_relaxed)) {
        if (Commands* c = commands(cb, false)) forget(*c);
    }
    return g_drv.ResetCommandBuffer(cb, f);
}

VKAPI_ATTR void VKAPI_CALL bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint at, VkPipeline p) {
    g_drv.CmdBindPipeline(cb, at, p);
    if (!g_active.load(std::memory_order_relaxed) || at > VK_PIPELINE_BIND_POINT_COMPUTE) return;
    LayoutPtr l;
    {
        std::shared_lock lock(g_mtx);
        if (auto it = g_pipelines.find(bits(p)); it != g_pipelines.end()) l = it->second;
    }
    Commands* c = commands(cb, l != nullptr);
    if (!c) return;
    Point& pt = c->point[at];
    if (pt.layout == l) return;
    pt.layout = std::move(l);
    pt.dirty = pt.layout != nullptr;
}

VKAPI_ATTR void VKAPI_CALL bind_sets(VkCommandBuffer cb, VkPipelineBindPoint at, VkPipelineLayout layout, uint32_t first,
                                     uint32_t n, const VkDescriptorSet* sets, uint32_t no, const uint32_t* offsets) {
    LayoutPtr l;
    if (first + n > g_first && g_active.load(std::memory_order_relaxed) && at <= VK_PIPELINE_BIND_POINT_COMPUTE) {
        std::shared_lock lock(g_mtx);
        if (auto it = g_layouts.find(bits(layout)); it != g_layouts.end()) l = it->second;
    }
    if (!l) {
        g_drv.CmdBindDescriptorSets(cb, at, layout, first, n, sets, no, offsets);
        return;
    }
    const uint32_t below = first < g_first ? g_first - first : 0;
    uint32_t used = 0;
    for (uint32_t i = 0; i < below; ++i) used += l->dynamics[first + i];
    used = std::min(used, no);
    if (!l->folded) g_drv.CmdBindDescriptorSets(cb, at, layout, first, n, sets, no, offsets);
    else if (below) g_drv.CmdBindDescriptorSets(cb, at, layout, first, below, sets, used, offsets);

    Point& p = commands(cb, true)->point[at];
    std::shared_lock lock(g_gen_mtx);
    for (uint32_t i = below; i < n; ++i) {
        const uint32_t s = first + i;
        if (s - g_first >= kMaxFolded || s >= l->dynamics.size()) break;
        const uint32_t dyn = std::min(l->dynamics[s], no - used);
        Bound& b = p.bound[s - g_first];
        const uint64_t h = bits(sets[i]);
        const auto it = g_generations.find(h);
        const uint64_t g = it != g_generations.end() ? it->second : 0;
        if (b.set != h || b.generation != g) {
            b.set = h;
            b.generation = g;
            p.sets_changed = true;
        }
        b.offsets.assign(offsets + used, offsets + used + dyn);
        used += dyn;
    }
    if (below < n && (!l->folded || first + below == g_first)) p.own = !l->folded;
    p.dirty = true;
}

VKAPI_ATTR void VKAPI_CALL push_set(VkCommandBuffer cb, VkPipelineBindPoint at, VkPipelineLayout layout, uint32_t set,
                                    uint32_t n, const VkWriteDescriptorSet* w) {
    if (set >= g_first && g_active.load(std::memory_order_relaxed)) {
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true)) say(true, "vkCmdPushDescriptorSet to set %u: not possible for a folded set", set);
        return;
    }
    g_drv.CmdPushDescriptorSet(cb, at, layout, set, n, w);
}

VKAPI_ATTR void VKAPI_CALL draw(VkCommandBuffer cb, uint32_t v, uint32_t i, uint32_t fv, uint32_t fi) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDraw(cb, v, i, fv, fi);
}
VKAPI_ATTR void VKAPI_CALL draw_indexed(VkCommandBuffer cb, uint32_t n, uint32_t i, uint32_t f, int32_t o, uint32_t fi) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDrawIndexed(cb, n, i, f, o, fi);
}
VKAPI_ATTR void VKAPI_CALL draw_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDrawIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL draw_indexed_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDrawIndexedIndirect(cb, b, o, n, s);
}
VKAPI_ATTR void VKAPI_CALL draw_count(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co,
                                      uint32_t n, uint32_t s) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDrawIndirectCount(cb, b, o, c, co, n, s);
}
VKAPI_ATTR void VKAPI_CALL draw_indexed_count(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkBuffer c, VkDeviceSize co,
                                              uint32_t n, uint32_t s) {
    before(cb, VK_PIPELINE_BIND_POINT_GRAPHICS);
    g_drv.CmdDrawIndexedIndirectCount(cb, b, o, c, co, n, s);
}
VKAPI_ATTR void VKAPI_CALL dispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    before(cb, VK_PIPELINE_BIND_POINT_COMPUTE);
    g_drv.CmdDispatch(cb, x, y, z);
}
VKAPI_ATTR void VKAPI_CALL dispatch_indirect(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o) {
    before(cb, VK_PIPELINE_BIND_POINT_COMPUTE);
    g_drv.CmdDispatchIndirect(cb, b, o);
}
VKAPI_ATTR void VKAPI_CALL dispatch_base(VkCommandBuffer cb, uint32_t bx, uint32_t by, uint32_t bz, uint32_t x, uint32_t y,
                                         uint32_t z) {
    before(cb, VK_PIPELINE_BIND_POINT_COMPUTE);
    g_drv.CmdDispatchBase(cb, bx, by, bz, x, y, z);
}

}  // namespace

int fold_shader(const uint32_t* code, size_t words, uint32_t first, std::vector<uint32_t>& out) {
    out.clear();
    if (!code || words < 5 || code[0] != 0x07230203u) return -1;
    constexpr uint32_t kOpFunction = 54, kOpDecorate = 71, kBinding = 33, kDescriptorSet = 34;
    struct At {
        size_t set = 0, binding = 0;  // word numbers; 0: no such decoration
    };
    std::unordered_map<uint32_t, At> vars;
    int highest = -1;
    for (size_t i = 5; i < words;) {
        const uint32_t n = code[i] >> 16, op = code[i] & 0xFFFF;
        if (n == 0 || i + n > words || op == kOpFunction) break;  // decorations come before the first function
        if (op == kOpDecorate && n >= 4) {
            if (code[i + 2] == kDescriptorSet) {
                vars[code[i + 1]].set = i + 3;
                highest = std::max(highest, static_cast<int>(std::min<uint32_t>(code[i + 3], 1u << 20)));
            } else if (code[i + 2] == kBinding) {
                vars[code[i + 1]].binding = i + 3;
            }
        }
        i += n;
    }
    if (highest < static_cast<int>(first)) return highest;
    if (highest >= static_cast<int>(first + kMaxFolded)) return -2;
    out.assign(code, code + words);
    for (const auto& [id, at] : vars) {
        if (!at.set || code[at.set] < first) continue;
        if (at.binding) out[at.binding] = code[at.binding] * kMaxFolded + (code[at.set] - first);
        out[at.set] = first;
    }
    return highest;
}

bool start(VkDevice device, uint32_t max_sets, GetProc get, Log log) {
    g_on = false;
    g_log = log;
    g_device = device;
    g_max = max_sets;
    if (!get || max_sets < 2) return false;
    g_first = max_sets - 1;
    const char* missing = nullptr;
#define X(n)                                                                                                            \
    if (!(g_drv.n = reinterpret_cast<PFN_vk##n>(get("vk" #n)))) missing = "vk" #n;
    MLR_FOLD_NEEDED(X)
#undef X
#define X(n)                                                                                                            \
    if (!(g_drv.n = reinterpret_cast<PFN_vk##n>(get("vk" #n)))) g_drv.n = reinterpret_cast<PFN_vk##n>(get("vk" #n "KHR"));
    MLR_FOLD_OPTIONAL(X)
#undef X
    g_drv.CmdPushDescriptorSet = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(get("vkCmdPushDescriptorSetKHR"));
    if (missing) {
        say(true, "The driver has no %s: a game with more than %u descriptor sets will not work", missing, max_sets);
        return false;
    }
    g_on = true;
    return true;
}

PFN_vkVoidFunction function(std::string_view name) {
    if (!g_on) return nullptr;
#define MLR_FOLD_FN(n, fn) {"vk" #n, {reinterpret_cast<PFN_vkVoidFunction>(g_drv.n), reinterpret_cast<PFN_vkVoidFunction>(&fn)}}
    static const std::unordered_map<std::string_view, std::pair<PFN_vkVoidFunction, PFN_vkVoidFunction>> table = {
        MLR_FOLD_FN(CreateDescriptorSetLayout, create_set_layout),
        MLR_FOLD_FN(DestroyDescriptorSetLayout, destroy_set_layout),
        MLR_FOLD_FN(CreatePipelineLayout, create_pipeline_layout),
        MLR_FOLD_FN(DestroyPipelineLayout, destroy_pipeline_layout),
        MLR_FOLD_FN(CreateShaderModule, create_shader),
        MLR_FOLD_FN(DestroyShaderModule, destroy_shader),
        MLR_FOLD_FN(CreateGraphicsPipelines, create_graphics),
        MLR_FOLD_FN(CreateComputePipelines, create_compute),
        MLR_FOLD_FN(AllocateDescriptorSets, allocate_sets),
        MLR_FOLD_FN(UpdateDescriptorSets, update_sets),
        MLR_FOLD_FN(UpdateDescriptorSetWithTemplate, update_set_with_template),
        MLR_FOLD_FN(AllocateCommandBuffers, allocate_commands),
        MLR_FOLD_FN(FreeCommandBuffers, free_commands),
        MLR_FOLD_FN(DestroyCommandPool, destroy_command_pool),
        MLR_FOLD_FN(ResetCommandPool, reset_command_pool),
        MLR_FOLD_FN(BeginCommandBuffer, begin_commands),
        MLR_FOLD_FN(ResetCommandBuffer, reset_commands),
        MLR_FOLD_FN(CmdBindPipeline, bind_pipeline),
        MLR_FOLD_FN(CmdBindDescriptorSets, bind_sets),
        MLR_FOLD_FN(CmdPushDescriptorSet, push_set),
        MLR_FOLD_FN(CmdDraw, draw),
        MLR_FOLD_FN(CmdDrawIndexed, draw_indexed),
        MLR_FOLD_FN(CmdDrawIndirect, draw_indirect),
        MLR_FOLD_FN(CmdDrawIndexedIndirect, draw_indexed_indirect),
        MLR_FOLD_FN(CmdDrawIndirectCount, draw_count),
        MLR_FOLD_FN(CmdDrawIndexedIndirectCount, draw_indexed_count),
        MLR_FOLD_FN(CmdDispatch, dispatch),
        MLR_FOLD_FN(CmdDispatchIndirect, dispatch_indirect),
        MLR_FOLD_FN(CmdDispatchBase, dispatch_base),
    };
#undef MLR_FOLD_FN
    const auto it = table.find(name);
    return it != table.end() && it->second.first ? it->second.second : nullptr;
}

uint32_t sets_offered(uint32_t driver_max) { return g_on ? std::max<uint32_t>(driver_max, 8) : driver_max; }

std::string summary() {
    const uint32_t most = g_highest.load(std::memory_order_relaxed);
    if (most == 0) return {};
    char text[300];
    if (!g_active.load(std::memory_order_relaxed)) {
        std::snprintf(text, sizeof(text), "descriptor sets: up to %u in a pipeline layout, the driver has %u", most, g_max);
        return text;
    }
    size_t layouts = 0, kinds = 0;
    {
        std::shared_lock lock(g_mtx);
        for (const auto& [h, l] : g_layouts) layouts += l->folded;
        kinds = g_merged.size();
    }
    std::snprintf(text, sizeof(text), "folded descriptor sets: up to %u sets in %u, %zu pipeline layouts, %zu kinds, %llu sets "
                  "made, filled %llu times, bound %llu times", most, g_max, layouts, kinds,
                  static_cast<unsigned long long>(g_made.load()), static_cast<unsigned long long>(g_copied.load()),
                  static_cast<unsigned long long>(g_binds.load()));
    return text;
}

}  // namespace machlator::gfx::mvk::fold
