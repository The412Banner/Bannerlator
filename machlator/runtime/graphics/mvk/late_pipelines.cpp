#include "late_pipelines.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../metal/metal_runtime_pso_wait.hpp"

namespace machlator::gfx::mvk::late {
namespace {

using metal::BuildRank;

// Pipelines the game drew with right after their call had returned, while it had gone on drawing without them.
constexpr uint32_t kEvidence = 6;
constexpr uint64_t kFramesOn = 3;  // frames presented during a call: the game does not stand still for it
constexpr uint64_t kSoon = 3;      // frames from the end of the call to the first draw with it
constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kStart = 60 * kSecond;          // menus and the first place: everything asked for is as good as needed
constexpr int64_t kNoPicture = 3 * kSecond / 2;   // nothing presented for so long: the game loads

// --- the driver, or what stands before it ---

#define MLR_LATE_DRAWS(X)       \
    X(CmdDraw)                  \
    X(CmdDrawIndexed)           \
    X(CmdDrawIndirect)          \
    X(CmdDrawIndexedIndirect)   \
    X(CmdDrawIndirectCount)     \
    X(CmdDrawIndexedIndirectCount) \
    X(CmdDrawIndirectByteCountEXT) \
    X(CmdDrawMultiEXT)          \
    X(CmdDrawMultiIndexedEXT)
#define MLR_LATE_OTHERS(X) \
    X(BeginCommandBuffer)  \
    X(EndCommandBuffer)    \
    X(CmdBindPipeline)     \
    X(DestroyPipeline)

// For the size of the scene only: any of them may be missing.
#define MLR_LATE_SIZES(X) \
    X(CmdSetViewport)     \
    X(CmdBeginRenderPass) \
    X(CmdBeginRenderPass2) \
    X(CmdBeginRendering)

#define X(n) PFN_vk##n g_next_##n = nullptr;
MLR_LATE_DRAWS(X)
MLR_LATE_OTHERS(X)
MLR_LATE_SIZES(X)
#undef X

VkDevice g_device = VK_NULL_HANDLE;
Hooks g_hooks;
std::atomic<bool> g_on{false};

void say(const std::string& text) {
    if (g_hooks.log) g_hooks.log(false, text.c_str());
}
bool allowed() { return !g_hooks.allowed || g_hooks.allowed(); }
int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::atomic<uint64_t> g_frame{0};
std::atomic<int64_t> g_presented{0}, g_begun{0};  // the last present; the first pipeline
std::atomic<uint64_t> g_frame_draws{0};

std::atomic<uint64_t> g_cached{0}, g_put_off{0}, g_built{0}, g_failed{0}, g_left_out{0};
std::atomic<uint64_t> g_seen{0}, g_seen_ns{0}, g_seen_max{0};

// --- pipelines that are not there yet ---

struct Late;
struct Build {
    book::Later what;
    book::Id id;
    const std::atomic<uint64_t>* urgent = nullptr;  // Late::urgent: only read while the build is queued
    BuildRank rank = BuildRank::kCreated;

    uint64_t urgency() const { return urgent->load(std::memory_order_relaxed); }
    void begun(BuildRank r) { rank = r; }
};
using Pool = metal::CompilePool<Build, VkPipeline>;

struct Late {
    Pool::Slot slot{};                 // without a value once built: the driver refused it
    std::atomic<uint64_t> urgent{0};   // frames / 8 at the last draw left out << 32 | draws left out in those frames
    std::atomic<int64_t> missed{0};    // the first draw left out
    std::atomic<bool> used{false};
    book::Id id;
};

// The handle the game gets: no pointer of a 64-bit process looks like that, and no handle that is a number.
constexpr uint64_t kTag = 0x4D4C5250;  // "MLRP"
constexpr uint32_t kChunk = 256, kChunks = 4096;
struct Chunk {
    Late late[kChunk];
};
std::atomic<Chunk*> g_chunks[kChunks]{};  // never freed: a handle is looked up without a lock
std::mutex g_late_mtx;
std::vector<uint32_t> g_free;  // under g_late_mtx
uint32_t g_last = 0;           // under g_late_mtx

bool is_late(VkPipeline p) { return (uint64_t)p >> 32 == kTag; }
uint32_t index_of(VkPipeline p) { return static_cast<uint32_t>((uint64_t)p); }
Late& late_of(uint32_t index) { return g_chunks[index / kChunk].load(std::memory_order_acquire)->late[index % kChunk]; }

bool new_late(uint32_t& index) {
    std::lock_guard lock(g_late_mtx);
    if (!g_free.empty()) {
        index = g_free.back();
        g_free.pop_back();
        return true;
    }
    if (g_last == kChunk * kChunks) return false;
    index = g_last++;
    auto& chunk = g_chunks[index / kChunk];
    if (!chunk.load(std::memory_order_relaxed)) chunk.store(new Chunk, std::memory_order_release);
    return true;
}

thread_local int t_index = -1;  // of a thread of the pool
thread_local int t_urgency = -1;

VkPipeline compile(Build& b) {
    if (t_index >= 0 && g_hooks.thread) {
        const int urgency = static_cast<int>(b.rank);
        if (urgency != t_urgency) g_hooks.thread(static_cast<uint32_t>(t_index), t_urgency = urgency);
    }
    const int64_t t0 = now_ns();
    VkPipeline p = VK_NULL_HANDLE;
    const VkResult r = b.what.build(g_hooks.create, g_hooks.cache, &p);
    if (r != VK_SUCCESS) p = VK_NULL_HANDLE;
    (p != VK_NULL_HANDLE ? g_built : g_failed).fetch_add(1, std::memory_order_relaxed);
    if (g_hooks.built) g_hooks.built(b.id, r, now_ns() - t0);
    return p;
}

void published(Build&, void* owner) {
    const int64_t missed = static_cast<Late*>(owner)->missed.load(std::memory_order_relaxed);
    if (missed == 0) return;
    const auto ns = static_cast<uint64_t>(std::max<int64_t>(now_ns() - missed, 0));
    g_seen.fetch_add(1, std::memory_order_relaxed);
    g_seen_ns.fetch_add(ns, std::memory_order_relaxed);
    uint64_t most = g_seen_max.load(std::memory_order_relaxed);
    while (ns > most && !g_seen_max.compare_exchange_weak(most, ns, std::memory_order_relaxed)) {}
}

void discard(VkPipeline p) {
    if (p != VK_NULL_HANDLE) g_next_DestroyPipeline(g_device, p, nullptr);
}

void start_threads(Pool& pool) {
    for (uint32_t i = 0; i < g_hooks.most; ++i) {
        std::thread([&pool, i] {
            t_index = static_cast<int>(i);
            if (g_hooks.thread) g_hooks.thread(i, t_urgency = 0);
            pool.work(i);
        }).detach();
    }
}

Pool& pool() {  // never destroyed: its threads are detached
    static Pool* const p = new Pool(Pool::Hooks{&compile, &published, &discard, &start_threads});
    return *p;
}

// --- does the game go on without a pipeline? ---

std::atomic<bool> g_goes_on{false};
thread_local bool t_beside = false;  // this thread of the game compiles beside its frames
std::atomic<uint32_t> g_watched{0};
std::mutex g_watch_mtx;
std::unordered_map<uint64_t, uint64_t> g_watch;  // pipeline -> the frame its call ended in; under g_watch_mtx
uint32_t g_evidence = 0;                         // under g_watch_mtx

void watch_bind(VkPipeline p) {
    std::lock_guard lock(g_watch_mtx);
    const auto it = g_watch.find((uint64_t)p);
    if (it == g_watch.end()) return;
    const bool soon = g_frame.load(std::memory_order_relaxed) - it->second <= kSoon;
    g_watch.erase(it);
    if (soon && ++g_evidence == kEvidence) {
        g_goes_on.store(true, std::memory_order_release);
        g_watch.clear();
        say("The game draws its frames without a pipeline that is still being built, and uses it as soon as it is there: from "
            "now on the runtime builds those of the scene on up to " + std::to_string(g_hooks.usual) + " threads, what is on the "
            "screen first");
    }
    g_watched.store(static_cast<uint32_t>(g_watch.size()), std::memory_order_relaxed);
}

// --- command buffers being recorded ---

constexpr uint64_t pack(uint32_t w, uint32_t h) { return static_cast<uint64_t>(w) << 32 | h; }

struct Commands {
    Late* missing = nullptr;  // bound, and not there
    bool once = false;        // submitted once
    bool depth = false;       // the pass has a depth buffer
    uint32_t draws = 0;
    // Size of what is drawn into, and how many draws each got in passes with a depth buffer.
    uint64_t area = 0, view = 0;  // of the pass; the viewport
    uint64_t target = 0;          // the pass' framebuffer while no draw of it was left out
    uint32_t counted = 0;         // of `draws`
    struct {
        uint64_t size = 0;
        uint32_t draws = 0;
    } sizes[8];

    void count() {  // before the pass or the viewport changes
        const uint32_t n = draws - counted;
        counted = draws;
        if (n == 0 || !depth) return;
        const uint64_t size = view == 0 ? area : pack(std::min(static_cast<uint32_t>(view >> 32), static_cast<uint32_t>(area >> 32)),
                                                      std::min(static_cast<uint32_t>(view), static_cast<uint32_t>(area)));
        for (auto& s : sizes) {
            if (s.size != size && s.size != 0) continue;
            s.size = size;
            s.draws += n;
            return;
        }
    }
};
// Entries stay for good (a driver gives freed handles out again), so a pointer found once stays valid.
std::shared_mutex g_commands_mtx;
std::unordered_map<uint64_t, std::unique_ptr<Commands>> g_commands;

Commands* commands(VkCommandBuffer cb, bool create) {
    thread_local uint64_t t_cb = 0;
    thread_local Commands* t_c = nullptr;
    const uint64_t h = (uint64_t)cb;
    if (t_cb == h && t_c) return t_c;
    Commands* c = nullptr;
    {
        std::shared_lock lock(g_commands_mtx);
        if (auto it = g_commands.find(h); it != g_commands.end()) c = it->second.get();
    }
    if (!c) {
        if (!create) return nullptr;
        std::unique_lock lock(g_commands_mtx);
        auto& slot = g_commands[h];
        if (!slot) slot = std::make_unique<Commands>();
        c = slot.get();
    }
    t_cb = h;
    t_c = c;
    return c;
}

// --- the size of the scene ---

constexpr uint64_t kSceneFrames = 8;  // looked at together: command buffers of two frames overlap
std::mutex g_sizes_mtx;
std::unordered_map<uint64_t, uint64_t> g_sizes;         // size -> draws; under g_sizes_mtx
std::atomic<uint64_t> g_scene{0};                       // now
uint64_t g_scene_least = 0, g_scene_most = 0, g_shown = 0;  // since the last summary; the frame. Under g_sizes_mtx

void count_sizes(Commands& c) {
    c.count();
    if (c.sizes[0].size == 0) return;
    std::lock_guard lock(g_sizes_mtx);
    for (const auto& s : c.sizes) {
        if (s.size != 0) g_sizes[s.size] += s.draws;
    }
}

void look_at_sizes(uint32_t width, uint32_t height) {
    std::lock_guard lock(g_sizes_mtx);
    uint64_t scene = 0, most = 0;
    for (const auto& [size, draws] : g_sizes) {
        const uint64_t w = size >> 32, h = static_cast<uint32_t>(size);
        const uint64_t a = w * height, b = h * width;
        if (w < 64 || h < 64 || (a > b ? a - b : b - a) * 32 > std::max(a, b)) continue;  // shadow maps are square
        if (draws > most || (draws == most && size > scene)) {
            scene = size;
            most = draws;
        }
    }
    g_sizes.clear();
    g_scene.store(scene, std::memory_order_relaxed);
    g_shown = pack(width, height);
    if (scene == 0) return;
    if (g_scene_least == 0 || scene < g_scene_least) g_scene_least = scene;
    g_scene_most = std::max(g_scene_most, scene);
}

// Passes that lack a draw, until they are drawn again.
constexpr uint64_t kAgain = 300;  // frames without it: it was the last time
std::mutex g_lacking_mtx;
std::unordered_map<uint64_t, uint64_t> g_lacking;  // framebuffer -> frame; under g_lacking_mtx
std::atomic<size_t> g_lacking_n{0};
std::atomic<uint64_t> g_not_again{0};

void lacks(Commands& c) {
    const uint64_t target = std::exchange(c.target, 0);
    if (target == 0) return;
    std::lock_guard lock(g_lacking_mtx);
    g_lacking[target] = g_frame.load(std::memory_order_relaxed);
    g_lacking_n.store(g_lacking.size(), std::memory_order_relaxed);
}
void look_at_lacking(uint64_t frame) {
    if (g_lacking_n.load(std::memory_order_relaxed) == 0) return;
    std::lock_guard lock(g_lacking_mtx);
    g_not_again.fetch_add(std::erase_if(g_lacking, [frame](const auto& l) { return frame - l.second > kAgain; }),
                          std::memory_order_relaxed);
    g_lacking_n.store(g_lacking.size(), std::memory_order_relaxed);
}

void begin_pass(VkCommandBuffer cb, bool depth, const VkExtent2D& area, uint64_t target) {
    if (g_lacking_n.load(std::memory_order_relaxed) != 0) {
        std::lock_guard lock(g_lacking_mtx);
        g_lacking.erase(target);
        g_lacking_n.store(g_lacking.size(), std::memory_order_relaxed);
    }
    Commands* c = commands(cb, false);
    if (!c) return;
    c->count();
    c->depth = depth;
    c->area = pack(area.width, area.height);
    c->target = target;
}
VKAPI_ATTR void VKAPI_CALL begin_render_pass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, VkSubpassContents contents) {
    begin_pass(cb, book::has_depth(bi->renderPass), bi->renderArea.extent, (uint64_t)bi->framebuffer);
    g_next_CmdBeginRenderPass(cb, bi, contents);
}
VKAPI_ATTR void VKAPI_CALL begin_render_pass2(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* si) {
    begin_pass(cb, book::has_depth(bi->renderPass), bi->renderArea.extent, (uint64_t)bi->framebuffer);
    g_next_CmdBeginRenderPass2(cb, bi, si);
}
VKAPI_ATTR void VKAPI_CALL begin_rendering(VkCommandBuffer cb, const VkRenderingInfo* ri) {
    const uint64_t depth = ri->pDepthAttachment ? (uint64_t)ri->pDepthAttachment->imageView : 0;
    begin_pass(cb, depth != 0, ri->renderArea.extent, depth);
    g_next_CmdBeginRendering(cb, ri);
}
VKAPI_ATTR void VKAPI_CALL set_viewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
    if (first == 0 && n != 0) {
        if (Commands* c = commands(cb, false)) {
            const float h = v->height < 0 ? -v->height : v->height;  // turned upside down
            const uint64_t size = v->width >= 1 && h >= 1 ? pack(static_cast<uint32_t>(v->width), static_cast<uint32_t>(h)) : 0;
            if (size != c->view) {
                c->count();
                c->view = size;
            }
        }
    }
    g_next_CmdSetViewport(cb, first, n, v);
}

VKAPI_ATTR VkResult VKAPI_CALL begin_commands(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    Commands& c = *commands(cb, true);
    c = {};
    c.once = (bi->flags & VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT) != 0;
    return g_next_BeginCommandBuffer(cb, bi);
}
VKAPI_ATTR VkResult VKAPI_CALL end_commands(VkCommandBuffer cb) {
    if (Commands* c = commands(cb, false)) {
        count_sizes(*c);
        g_frame_draws.fetch_add(c->draws, std::memory_order_relaxed);
        *c = {};
    }
    return g_next_EndCommandBuffer(cb);
}

// The game draws with it: from here on the book knows when it was needed.
void note_used(Late& l) {
    if (!l.used.load(std::memory_order_relaxed) && !l.used.exchange(true, std::memory_order_relaxed)) book::drawn(l.id);
}

VKAPI_ATTR void VKAPI_CALL bind_pipeline(VkCommandBuffer cb, VkPipelineBindPoint at, VkPipeline p) {
    if (at == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        Commands* c = commands(cb, false);
        if (is_late(p)) {
            Late& l = late_of(index_of(p));
            if (!c) c = commands(cb, true);
            c->missing = &l;
            if (l.slot.pending() || l.slot.value == VK_NULL_HANDLE) return;  // looked at again by each draw
            p = l.slot.value;
            note_used(l);
        } else if (g_watched.load(std::memory_order_relaxed) != 0) {
            watch_bind(p);
        }
        if (c) c->missing = nullptr;
    }
    g_next_CmdBindPipeline(cb, at, p);
}

// Is the draw's pipeline bound?
bool ready(VkCommandBuffer cb) {
    Commands* c = commands(cb, false);
    if (!c) return true;
    ++c->draws;
    if (!c->missing) return true;
    Late& l = *c->missing;
    note_used(l);
    if (l.slot.pending()) {
        if (c->once && allowed()) {
            const uint64_t when = g_frame.load(std::memory_order_relaxed) >> 3;
            uint64_t u = l.urgent.load(std::memory_order_relaxed);
            l.urgent.store(u >> 32 == when ? u + 1 : when << 32 | 1, std::memory_order_relaxed);  // a lost count does no harm
            int64_t never = 0;
            if (l.missed.load(std::memory_order_relaxed) == 0) l.missed.compare_exchange_strong(never, now_ns());
            if (pool().missing(l.slot, BuildRank::kWanted)) {
                lacks(*c);
                g_left_out.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        } else {
            (void)pool().wait(l.slot);
        }
    }
    const VkPipeline p = l.slot.value;
    if (p == VK_NULL_HANDLE) {  // the driver refused it
        g_left_out.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    c->missing = nullptr;
    g_next_CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
    return true;
}

template <auto* Next, typename Fn>
struct Draw;
template <auto* Next, typename... A>
struct Draw<Next, void(VKAPI_PTR*)(VkCommandBuffer, A...)> {
    static VKAPI_ATTR void VKAPI_CALL call(VkCommandBuffer cb, A... a) {
        if (ready(cb)) (*Next)(cb, a...);
    }
};

VKAPI_ATTR void VKAPI_CALL destroy_pipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks* a) {
    if (!is_late(p)) {
        if (g_watched.load(std::memory_order_relaxed) != 0) {
            std::lock_guard lock(g_watch_mtx);
            g_watch.erase((uint64_t)p);
            g_watched.store(static_cast<uint32_t>(g_watch.size()), std::memory_order_relaxed);
        }
        g_next_DestroyPipeline(d, p, a);
        return;
    }
    const uint32_t index = index_of(p);
    Late& l = late_of(index);
    pool().cancel(l.slot);
    discard(std::exchange(l.slot.value, VkPipeline{VK_NULL_HANDLE}));
    l.urgent.store(0, std::memory_order_relaxed);
    l.missed.store(0, std::memory_order_relaxed);
    l.used.store(false, std::memory_order_relaxed);
    std::lock_guard lock(g_late_mtx);
    g_free.push_back(index);
}

// --- the game's calls ---

bool fits(const VkGraphicsPipelineCreateInfo& ci) {
    constexpr VkPipelineCreateFlags kFlags = VK_PIPELINE_CREATE_DISABLE_OPTIMIZATION_BIT |
                                             VK_PIPELINE_CREATE_ALLOW_DERIVATIVES_BIT | VK_PIPELINE_CREATE_DERIVATIVE_BIT;
    if (ci.flags & ~kFlags) return false;
    for (auto* n = static_cast<const VkBaseInStructure*>(ci.pNext); n; n = n->pNext) {
        if (n->sType != VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO) return false;
    }
    for (uint32_t i = 0; i < ci.stageCount; ++i) {
        if (ci.pStages[i].stage & ~VkShaderStageFlags{VK_SHADER_STAGE_ALL_GRAPHICS}) return false;
    }
    if (!ci.pRasterizationState || ci.pRasterizationState->rasterizerDiscardEnable) return false;
    for (uint32_t i = 0; ci.pDynamicState && i < ci.pDynamicState->dynamicStateCount; ++i) {
        if (ci.pDynamicState->pDynamicStates[i] == VK_DYNAMIC_STATE_RASTERIZER_DISCARD_ENABLE) return false;
    }
    const book::Attachments a = book::attachments(ci);
    return a.known && a.depth && !a.input;
}

// How many threads may build what nothing has drawn with yet.
void set_limits(int64_t now, uint64_t draws) {
    static std::atomic<uint64_t> s_most_draws{0};
    static std::atomic<uint32_t> s_ahead{0};
    uint64_t most = s_most_draws.load(std::memory_order_relaxed);
    if (draws > most) s_most_draws.store(most = draws, std::memory_order_relaxed);
    const int64_t begun = g_begun.load(std::memory_order_relaxed);
    // A loading screen has few draws.
    const bool all = (begun != 0 && now - begun < kStart) || draws * 8 < most;
    static std::atomic<int> s_heat{0};
    if (g_hooks.heat && g_frame.load(std::memory_order_relaxed) % 64 == 0) s_heat.store(g_hooks.heat(), std::memory_order_relaxed);
    const int heat = s_heat.load(std::memory_order_relaxed);
    const uint32_t ahead = heat >= 3 ? 1 : all && heat <= 1 ? g_hooks.usual : std::min(2u, g_hooks.usual);
    if (s_ahead.exchange(ahead, std::memory_order_relaxed) != ahead) pool().set_limits(g_hooks.usual, g_hooks.most, ahead);
}

}  // namespace

bool start(VkDevice device, const Hooks& hooks) {
    g_on = false;
    g_device = device;
    g_hooks = hooks;
    if (!hooks.next || !hooks.create) return false;
    g_hooks.usual = std::max(hooks.usual, 1u);
    g_hooks.most = std::max(hooks.most, g_hooks.usual);
#define X(n) g_next_##n = reinterpret_cast<PFN_vk##n>(hooks.next("vk" #n));
    MLR_LATE_DRAWS(X)
    MLR_LATE_OTHERS(X)
    MLR_LATE_SIZES(X)
#undef X
#define X(n) && g_next_##n
    if (!(true MLR_LATE_OTHERS(X)) || !g_next_CmdDraw || !g_next_CmdDrawIndexed) return false;
#undef X
    pool().set_limits(g_hooks.usual, g_hooks.most, std::min(2u, g_hooks.usual));
    g_goes_on = hooks.goes_on;
    g_on = true;
    return true;
}

bool on() { return g_on.load(std::memory_order_relaxed); }

PFN_vkVoidFunction function(std::string_view name) {
    if (!g_on.load(std::memory_order_relaxed)) return nullptr;
#define X(n)                                                                                                             \
    if (name == "vk" #n) {                                                                                               \
        return g_next_##n ? reinterpret_cast<PFN_vkVoidFunction>(&Draw<&g_next_##n, PFN_vk##n>::call) : nullptr;         \
    }
    MLR_LATE_DRAWS(X)
#undef X
    if (name == "vkBeginCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&begin_commands);
    if (name == "vkEndCommandBuffer") return reinterpret_cast<PFN_vkVoidFunction>(&end_commands);
    if (name == "vkCmdBindPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&bind_pipeline);
    if (name == "vkDestroyPipeline") return reinterpret_cast<PFN_vkVoidFunction>(&destroy_pipeline);
    if (name == "vkCmdSetViewport" && g_next_CmdSetViewport) return reinterpret_cast<PFN_vkVoidFunction>(&set_viewport);
    if (name == "vkCmdBeginRenderPass" && g_next_CmdBeginRenderPass) return reinterpret_cast<PFN_vkVoidFunction>(&begin_render_pass);
    if (name == "vkCmdBeginRenderPass2" && g_next_CmdBeginRenderPass2) return reinterpret_cast<PFN_vkVoidFunction>(&begin_render_pass2);
    if (name == "vkCmdBeginRendering" && g_next_CmdBeginRendering) return reinterpret_cast<PFN_vkVoidFunction>(&begin_rendering);
    return nullptr;
}

Made create(const VkGraphicsPipelineCreateInfo& ci, VkPipeline* out) {
    if (!g_on.load(std::memory_order_relaxed)) return Made::kNo;
    const int64_t now = now_ns();
    int64_t none = 0;
    g_begun.compare_exchange_strong(none, now, std::memory_order_relaxed);
    if (!g_goes_on.load(std::memory_order_acquire) || !t_beside || !allowed() || !fits(ci)) return Made::kNo;

    if (g_hooks.cache_only) {
        VkGraphicsPipelineCreateInfo ask = ci;
        ask.flags = (ask.flags & ~VkPipelineCreateFlags{VK_PIPELINE_CREATE_DERIVATIVE_BIT}) |
                    VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        ask.basePipelineHandle = VK_NULL_HANDLE;
        ask.basePipelineIndex = -1;
        *out = VK_NULL_HANDLE;
        if (g_hooks.create(g_device, g_hooks.cache, 1, &ask, nullptr, out) == VK_SUCCESS && *out != VK_NULL_HANDLE) {
            g_cached.fetch_add(1, std::memory_order_relaxed);
            return Made::kCached;
        }
    }
    Build b;
    b.id = book::made(ci, /*ahead=*/true);
    if (!b.id || (!g_hooks.cache_only && g_hooks.cached && g_hooks.cached(b.id))) return Made::kNo;
    b.what = book::keep(ci);
    uint32_t index = 0;
    if (!b.what || !new_late(index)) return Made::kNo;
    Late& l = late_of(index);
    l.id = b.id;
    b.urgent = &l.urgent;
    const int64_t presented = g_presented.load(std::memory_order_relaxed);
    pool().hurry(now - presented > kNoPicture);  // until the next picture
    g_put_off.fetch_add(1, std::memory_order_relaxed);
    *out = (VkPipeline)(kTag << 32 | index);
    if (!pool().submit(l.slot, std::move(b), &l, /*background=*/true)) (void)pool().wait(l.slot);  // the process ends
    return Made::kLate;
}

uint64_t frames() { return g_frame.load(std::memory_order_relaxed); }

void made_by_call(const VkGraphicsPipelineCreateInfo& ci, VkPipeline pipeline, uint64_t frame_before) {
    if (!g_on.load(std::memory_order_relaxed) || pipeline == VK_NULL_HANDLE) return;
    const uint64_t frame = frames();
    if (frame - frame_before < kFramesOn) return;
    t_beside = true;
    if (g_goes_on.load(std::memory_order_relaxed) || !fits(ci)) return;
    std::lock_guard lock(g_watch_mtx);
    if (g_evidence >= kEvidence) return;
    g_watch[(uint64_t)pipeline] = frame;
    g_watched.store(static_cast<uint32_t>(g_watch.size()), std::memory_order_relaxed);
}

Size scene() {
    const uint64_t s = g_scene.load(std::memory_order_relaxed);
    return {static_cast<uint32_t>(s >> 32), static_cast<uint32_t>(s)};
}

std::string scene_summary() {
    std::lock_guard lock(g_sizes_mtx);
    const uint64_t least = std::exchange(g_scene_least, 0), most = std::exchange(g_scene_most, 0);
    if (most == 0) return {};
    char text[160];
    auto w = [](uint64_t s) { return static_cast<uint32_t>(s >> 32); };
    auto h = [](uint64_t s) { return static_cast<uint32_t>(s); };
    if (least == most) std::snprintf(text, sizeof(text), "the game draws its scene at %ux%u, its frame is %ux%u", w(most), h(most),
                                     w(g_shown), h(g_shown));
    else std::snprintf(text, sizeof(text), "the game draws its scene at %ux%u to %ux%u, its frame is %ux%u", w(least), h(least),
                       w(most), h(most), w(g_shown), h(g_shown));
    return text;
}

void note_frame(uint32_t width, uint32_t height) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const int64_t now = now_ns();
    g_presented.store(now, std::memory_order_relaxed);
    const uint64_t frame = g_frame.fetch_add(1, std::memory_order_relaxed);
    if (frame % kSceneFrames == kSceneFrames - 1) {
        look_at_sizes(width, height);
        look_at_lacking(frame);
    }
    pool().hurry(false);
    set_limits(now, g_frame_draws.exchange(0, std::memory_order_relaxed));
}

void stop(std::chrono::milliseconds limit) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    const size_t dropped = pool().stop(limit);
    if (const Stats s = stats(); s.put_off != 0) {
        char text[300];
        std::snprintf(text, sizeof(text), "Pipelines of the scene: %llu put off, %llu built, %llu refused by the driver, %zu not "
                      "built any more; %llu were in the driver's cache; %llu draws left out meanwhile",
                      static_cast<unsigned long long>(s.put_off), static_cast<unsigned long long>(s.built),
                      static_cast<unsigned long long>(s.failed), dropped, static_cast<unsigned long long>(s.cached),
                      static_cast<unsigned long long>(s.draws_left_out));
        say(text);
    }
}

Stats stats() {
    const auto& p = pool().stats;
    constexpr auto r = std::memory_order_relaxed;
    Stats s;
    s.cached = g_cached.load(r);
    s.put_off = g_put_off.load(r);
    s.built = g_built.load(r);
    s.failed = g_failed.load(r);
    s.draws_left_out = g_left_out.load(r);
    s.waits = p.waits.load(r);
    s.wait_ns = p.stood_ns.load(r);
    s.seen_late = g_seen.load(r);
    s.seen_late_ns = g_seen_ns.load(r);
    s.not_again = g_not_again.load(r);
    s.queued = p.queued.load(r);
    s.wanted = p.wanted.load(r);
    s.running = p.running.load(r);
    return s;
}

bool busy() { return g_on.load(std::memory_order_relaxed) && pool().busy(); }

std::string summary() {
    if (!g_on.load(std::memory_order_relaxed)) return {};
    static std::mutex mtx;
    static Stats last;
    std::lock_guard lock(mtx);
    const Stats s = stats();
    const Stats d = std::exchange(last, s);
    const uint64_t longest = g_seen_max.exchange(0, std::memory_order_relaxed);
    if (s.cached == d.cached && s.put_off == d.put_off && s.draws_left_out == d.draws_left_out && s.not_again == d.not_again &&
        s.queued + s.running == 0) {
        return {};
    }
    const uint64_t seen = s.seen_late - d.seen_late;
    char text[600];
    std::snprintf(text, sizeof(text), "pipelines of the scene: %llu in the driver's cache, %llu put off, %llu built (%llu refused) | "
                  "%llu were on the screen before they were ready: %.0f ms on average, %.0f ms at most; %llu draws left out, %.0f ms "
                  "waited, %llu passes not drawn again without them | now %u on the screen wait, %u more are built ahead, %u in "
                  "work",
                  static_cast<unsigned long long>(s.cached - d.cached), static_cast<unsigned long long>(s.put_off - d.put_off),
                  static_cast<unsigned long long>(s.built - d.built), static_cast<unsigned long long>(s.failed - d.failed),
                  static_cast<unsigned long long>(seen),
                  seen ? static_cast<double>(s.seen_late_ns - d.seen_late_ns) / static_cast<double>(seen) / 1e6 : 0.0,
                  static_cast<double>(longest) / 1e6, static_cast<unsigned long long>(s.draws_left_out - d.draws_left_out),
                  static_cast<double>(s.wait_ns - d.wait_ns) / 1e6, static_cast<unsigned long long>(s.not_again - d.not_again), s.wanted, s.queued - std::min(s.queued, s.wanted), s.running);
    return text;
}

}  // namespace machlator::gfx::mvk::late
