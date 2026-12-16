// Render pipelines built without stopping the frame. Included by metal_runtime_pso_library.inl after the pipeline
// libraries (metal_runtime_pso_gpl.inl), before dev_new_render_pso. The queue and the two decisions below are in
// metal_runtime_pso_wait.hpp, with a test on the PC.
//
// A pipeline the driver does not have in its cache takes 20 ms to several seconds to compile (Oceanhorn 3 on Adreno 825:
// 3.1 s for one vertex shader of 30 000 words). Somebody has to wait for that, and up to 0.3.80 it was the thread that
// drew the frame: it compiled the pipeline itself at the first draw, or it waited for the thread that was inside
// newRenderPipelineState. Unless "do not wait for shader compiles" is switched off (set_render_pipelines_no_wait, on the
// launcher's Debug tab):
//   1. Pipelines are built by 2-4 threads of our own on the middle cores, up to 6 on the middle and fast ones while a
//      pass waits or the game loads. What the driver's cache has is taken at once (1-2 ms). What a pass cannot do without
//      is built first, then what a draw was left out for, then what the game made ahead (BuildRank).
//   2. newRenderPipelineState still returns a finished pipeline as long as frames keep coming, as the game expects of
//      it: the loading threads of a game create pipelines ahead of their use. It returns early when the frame waits for
//      it, and while the game loads when a thread is free for the build (PsoCreateWait). Returning early always was tried
//      in 0.1.267: the waiting only moved into the frame.
//   3. A draw whose pipeline is not there yet is left out if its pass draws the same scene again in the next frame
//      (PassHistory; draw_waits_because in metal_runtime_rec_cmd_buffer.inl has all the conditions). The object appears
//      a moment later.
//   4. Every other draw is put off to the end of its pass, which waits there for all the pipelines it lacks at once
//      (metal_runtime_rec_postponed.inl): full-screen passes, passes rendered once and kept, occlusion queries. Nothing
//      is missing from their pictures. Who waited, and in which pass: note_draw_wait.
//   5. The same for the pipelines made at a draw: other pass formats, static depth clamp. Points and lines are not put off:
//      their draws are left out or wait.
//   6. Releasing a pipeline state never waits for a build.
// Compute pipelines are not part of this: what a skipped dispatch would have computed may be needed for good.
// Off: every pipeline is finished when newRenderPipelineState returns, built on the calling thread.

std::atomic<bool> g_gfx_no_wait{false};
inline bool gfx_no_wait() { return g_gfx_no_wait.load(std::memory_order_relaxed); }
std::atomic<uint64_t> g_gfx_skipped_draws{0};

// Why a draw waits for its pipeline instead of being left out (draw_waits_because).
enum class DrawWait : uint8_t { kNo, kSwitch, kFetch, kBuffersOnly, kQuery, kScreen, kNoDepth, kKept, kDebugVs, kNoVariant, kCount };
constexpr const char* kDrawWaitWhy[] = {
    "-", "draws wait for their pipelines (launcher switch)", "it reads the colours under it", "it only writes buffers",
    "an occlusion query is counting", "it draws on the screen directly", "a pass without a depth buffer",
    "a pass that may be rendered once and kept", "the debug vertex stage", "its pipeline for this pass could not be made"};
static_assert(std::size(kDrawWaitWhy) == static_cast<size_t>(DrawWait::kCount));
std::atomic<uint64_t> g_draw_waits[std::size(kDrawWaitWhy)]{}, g_draw_wait_ns[std::size(kDrawWaitWhy)]{};
// `enc` stood for `ns` (metal_runtime_rec_cmd_buffer.inl, where the encoder is known): for the pipeline of one draw, or at
// its end for `pipelines` of them, with `draws` put off until then.
void note_draw_wait(const MlrMTLRenderCommandEncoder* enc, const MlrMTLRenderPipelineState* pso, DrawWait why, int64_t ns,
                    size_t pipelines = 1, size_t draws = 0);
// Can such a draw be put off to the end of its pass? The others wait where they stand.
constexpr bool can_be_put_off(DrawWait why) {
    return why != DrawWait::kNo && why != DrawWait::kSwitch && why != DrawWait::kDebugVs && why != DrawWait::kNoVariant;
}
std::atomic<uint64_t> g_put_off_draws{0}, g_put_off_passes{0};
PassHistory g_pass_history;

// Present count + 1 at the last render pass this thread began (0 = it never did).
thread_local uint64_t t_pass_frame = 0;
void note_pass_thread() { t_pass_frame = g_present_count.load(std::memory_order_relaxed) + 1; }

using PsoPool = CompilePool<GfxBuild, VkPipeline>;
// What gfx_slot_pipeline answers when the pipeline is still being built and the draw does not wait for it.
struct PendingPipeline {
    bool missing = false;
    PsoPool::Slot* slot = nullptr;  // the draw is to be put off until it is here; null = it can be left out
    DrawWait why = DrawWait::kNo;
};
thread_local PendingPipeline t_gfx_pending;
namespace {
uint32_t g_pso_pool_threads = 0;  // written once, before the threads start
std::atomic<uint64_t> g_pso_released_early{0}, g_pso_create_waits{0}, g_pso_create_wait_ns{0};
std::atomic<uint64_t> g_pso_released_loading{0};  // of those released early: while the game loads

void pso_pool_start(PsoPool& pool) {
    // The cores the process may use, two left for the game's render thread and the rest of the app; at most 4: more
    // compiles at once add heat for little. While a pass waits the frame stands still and its cores are free: 6 then.
    const unsigned hc = static_cast<unsigned>(device::usable_cpu_count());
    const unsigned usual = std::clamp<unsigned>(hc > 2 ? hc - 2 : 1, 2u, 4u);
    g_pso_pool_threads = std::max(usual, std::min(hc > 1 ? hc - 1 : 1u, 6u));
    pool.set_limits(usual, g_pso_pool_threads);
    for (uint32_t i = 0; i < g_pso_pool_threads; ++i) {
        std::thread([&pool, i, extra = i >= usual] {
            char name[16];
            std::snprintf(name, sizeof(name), "mlr-pso-%u", i);
            pthread_setname_np(pthread_self(), name);
            // Normal priority: a frame may be waiting. The threads beyond the usual number only work while one is: on the
            // fastest core too, whose thread is the one that waits.
            darwin::apply_compile_thread_policy(extra ? CompileCores::kFast : CompileCores::kMiddle, name, 0);
            pool.work(i);
        }).detach();
    }
    MLR_LOGI(kTag, "Render pipelines: %u background threads, %u while a pass waits or the game loads", usual,
             g_pso_pool_threads);
}
}  // namespace

// The pipeline if the driver's cache has it, else null; b.not_cached then says that it was asked.
VkPipeline gfx_build_from_cache(GfxBuild& b) {
    if (b.tess || b.debug_vs || !g_vk || !g_vk->supports_cache_control()) return VK_NULL_HANDLE;
    const int64_t t0 = steady_now_ns();
    const VkPipeline p = gfx_build_full(b, /*cache_only=*/true, false);
    g_gpl_cache_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
    if (p != VK_NULL_HANDLE) g_gpl_cache_hits.fetch_add(1, std::memory_order_relaxed);
    b.not_cached = p == VK_NULL_HANDLE;
    return p;
}

// Builds it on this thread: from the cache, else linked from libraries (b.linked), else the full compile.
VkPipeline gfx_build_compile(GfxBuild& b) {
    b.linked = false;
    if (b.tess) {
        return compile_tess_pipeline(b.vs.fn, b.fs.fn, b.sig, b.blend, b.layout, b.rp, b.vin, b.clamp, b.tess_cfg);
    }
    if (!b.debug_vs && b.topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
        if (const VkPipeline p = gpl_fast_pipeline(b, &b.linked)) return p;
    }
    return gfx_build_full(b, false, false);
}

// The pipeline has its place: a linked one gets its full compile in the background. `owner`: the pipeline state, which
// then draws with the full one (queued at its first draw: gpl_want_full_compile); null = a variant, made at its first
// draw, whose full compile only fills the cache for the next run.
void gfx_build_published(GfxBuild& b, void* owner) {
    if (!b.linked) return;
    if (owner) {
        gpl_want_full_compile(static_cast<MlrMTLRenderPipelineState*>(owner), b);
    } else {
        gpl_queue_cache_fill(b);
    }
}

// Built for a pipeline state that is gone: never bound, so nothing can be using it. The driver's cache keeps the work.
void gfx_build_discard(VkPipeline p) {
    if (p != VK_NULL_HANDLE && g_vk && g_vk->device() != VK_NULL_HANDLE) vkDestroyPipeline(g_vk->device(), p, nullptr);
}

PsoPool g_pso_pool{PsoPool::Hooks{&gfx_build_compile, &gfx_build_published, &gfx_build_discard, &pso_pool_start}};
// Is a pipeline being built that the game has asked for?
bool pso_pool_busy() {
    return g_pso_pool.busy() || g_cs_game_waits.load(std::memory_order_relaxed) > 0 || mvk::late::busy();
}

// newRenderPipelineState with background builds on.
void pso_create_in_background(MlrMTLRenderPipelineState* pso, GfxBuild&& b) {
    if (const VkPipeline p = gfx_build_from_cache(b)) {
        pso->main.value = p;
        return;
    }
    PsoCreateWait w;
    w.start = steady_now_ns();
    w.not_cached = b.not_cached;
    w.draws = t_pass_frame != 0 && g_present_count.load(std::memory_order_relaxed) + 1 - t_pass_frame <= 1;
    if (!g_pso_pool.submit(pso->main, std::move(b), pso, /*background=*/true)) {
        g_pso_pool.wait(pso->main);  // the app is closing: no more threads
        return;
    }
    bool early = false, loading = false;
    for (;;) {
        const uint32_t fps_x10 = g_fps_x10.load(std::memory_order_relaxed);
        const int64_t frame = fps_x10 ? 10'000'000'000 / fps_x10 : 33'000'000;
        const int64_t last = g_last_present_ns.load(std::memory_order_relaxed);
        loading = w.loading(last);
        g_pso_pool.hurry(loading);  // until the next picture (note_frame_gap)
        const int64_t ns = w.more(steady_now_ns(), last, frame, g_pso_pool.unfinished() <= g_pso_pool_threads);
        early = ns <= 0;
        if (early || g_pso_pool.wait_for(pso->main, ns)) break;
        if (loading && g_pso_pool.take_over(pso->main)) break;
    }
    const int64_t waited = steady_now_ns() - w.start;
    g_pso_create_waits.fetch_add(1, std::memory_order_relaxed);
    g_pso_create_wait_ns.fetch_add(static_cast<uint64_t>(waited), std::memory_order_relaxed);
    if (!early) return;
    const uint64_t n = g_pso_released_early.fetch_add(1, std::memory_order_relaxed) + 1;
    if (loading) g_pso_released_loading.fetch_add(1, std::memory_order_relaxed);
    if (n <= 4 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Render pipeline #%llu goes on in the background, the game's call returned after %.1f ms: %s "
                 "(vs=%s fs=%s)", static_cast<unsigned long long>(n), static_cast<double>(waited) * 1e-6,
                 w.draws ? "made by the thread that draws" : loading ? "the game loads and a thread is free"
                                                                    : "a frame is waiting",
                 fn_tag(pso->vertex_fn), fn_tag(pso->fragment_fn));
    }
}

// The pipeline in `slot`. Null with t_gfx_pending.missing set: it is still being built, and the draw can be left out or put
// off. Otherwise the draw waits for it, or builds it here when no thread has begun.
VkPipeline gfx_slot_pipeline(PsoPool::Slot& slot, const MlrMTLRenderCommandEncoder* enc, DrawWait why) {
    t_gfx_pending = {};
    if (!slot.pending()) return slot.value;
    const bool left_out = why == DrawWait::kNo;
    if (left_out || (can_be_put_off(why) && !enc->draws_wait)) {
        if (!g_pso_pool.missing(slot, left_out ? BuildRank::kWanted : BuildRank::kNeeded)) return slot.value;
        t_gfx_pending = {true, left_out ? nullptr : &slot, why};
        return VK_NULL_HANDLE;
    }
    const int64_t t0 = steady_now_ns();
    const VkPipeline p = g_pso_pool.wait(slot);
    note_draw_wait(enc, enc->active_pso, why, steady_now_ns() - t0);
    return p;
}

// A draw left out because its pipeline is still being built.
void note_skipped_draw(const MlrMTLRenderPipelineState* pso) {
    const uint64_t n = g_gfx_skipped_draws.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Draw left out until its pipeline is built (%llu so far; vs=%s fs=%s)",
                 static_cast<unsigned long long>(n), fn_tag(pso->vertex_fn), fn_tag(pso->fragment_fn));
    }
}

// shutdown_flush: no new background builds; running ones end first, so none is inside the driver when the device goes
// away. At most 5 s: the Vulkan context is never destroyed (game_runner keeps it until the process ends), and the
// launcher kills the process 6 s after nativeShutdown, so a longer wait would only lose the pipeline cache save.
void pso_pool_stop() {
    const size_t dropped = g_pso_pool.stop(std::chrono::seconds(5));
    const auto& s = g_pso_pool.stats;
    if (s.submitted.load() == 0) return;
    MLR_LOGI(kTag, "Render pipeline builds stopped: %llu builds, %llu by the background threads, %llu by the thread that "
             "needed them, %llu outlived their pipeline state, %zu queued ones dropped; %llu creating calls returned "
             "early (%llu while the game loaded), %llu draws left out, %llu put off to the end of their %llu passes, %llu "
             "waits for another thread's build (%.0f ms)",
             static_cast<unsigned long long>(s.submitted.load()), static_cast<unsigned long long>(s.by_pool.load()),
             static_cast<unsigned long long>(s.by_caller.load()), static_cast<unsigned long long>(s.orphaned.load()), dropped,
             static_cast<unsigned long long>(g_pso_released_early.load()),
             static_cast<unsigned long long>(g_pso_released_loading.load()),
             static_cast<unsigned long long>(g_gfx_skipped_draws.load()),
             static_cast<unsigned long long>(g_put_off_draws.load()),
             static_cast<unsigned long long>(g_put_off_passes.load()), static_cast<unsigned long long>(s.waits.load()),
             static_cast<double>(s.wait_ns.load()) * 1e-6);
}

// "Render pipelines" line of the perf log (10 s windows), for windows with new builds or draws left out.
void log_pso_pool_window(double secs) {
    struct Snap {
        uint64_t jobs, pool, caller, waits, wait_ns, early, create_ns, skipped, put_off, passes;
    };
    static Snap prev{};
    const auto& s = g_pso_pool.stats;
    const Snap cur{s.submitted.load(),  s.by_pool.load(), s.by_caller.load(),           s.waits.load(),
                   s.wait_ns.load(), g_pso_released_early.load(), g_pso_create_wait_ns.load(), g_gfx_skipped_draws.load(),
                   g_put_off_draws.load(), g_put_off_passes.load()};
    const Snap d{cur.jobs - prev.jobs,       cur.pool - prev.pool,   cur.caller - prev.caller,       cur.waits - prev.waits,
                 cur.wait_ns - prev.wait_ns, cur.early - prev.early, cur.create_ns - prev.create_ns, cur.skipped - prev.skipped,
                 cur.put_off - prev.put_off, cur.passes - prev.passes};
    prev = cur;
    if (d.jobs + d.skipped + d.waits == 0) return;
    MLR_LOGI(kTag, "Render pipelines %.1fs: %llu to build, %llu built by %u background threads, %llu by the thread that needed "
             "them | creating calls: %llu returned early, waited %.0f ms in all | draws: %llu left out, %llu put off to the "
             "end of %llu passes, %llu waits for another thread's build (%.0f ms) | %u queued now, at most %u", secs,
             static_cast<unsigned long long>(d.jobs),
             static_cast<unsigned long long>(d.pool), g_pso_pool_threads, static_cast<unsigned long long>(d.caller),
             static_cast<unsigned long long>(d.early), static_cast<double>(d.create_ns) * 1e-6,
             static_cast<unsigned long long>(d.skipped), static_cast<unsigned long long>(d.put_off),
             static_cast<unsigned long long>(d.passes), static_cast<unsigned long long>(d.waits),
             static_cast<double>(d.wait_ns) * 1e-6, s.queued.load(), s.max_queued.load());
    // Why they could not be left out.
    static uint64_t s_n[std::size(kDrawWaitWhy)]{}, s_ns[std::size(kDrawWaitWhy)]{};
    std::string why;
    for (size_t i = 1; i < std::size(kDrawWaitWhy); ++i) {
        const uint64_t n = g_draw_waits[i].load(std::memory_order_relaxed), ns = g_draw_wait_ns[i].load(std::memory_order_relaxed);
        if (n != s_n[i]) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "%s%s: %llu (%.0f ms)", why.empty() ? "" : "; ", kDrawWaitWhy[i],
                          static_cast<unsigned long long>(n - s_n[i]), static_cast<double>(ns - s_ns[i]) * 1e-6);
            why += buf;
        }
        s_n[i] = n;
        s_ns[i] = ns;
    }
    if (!why.empty()) MLR_LOGI(kTag, "Render pipelines: waits of draws and passes, by reason | %s", why.c_str());
}