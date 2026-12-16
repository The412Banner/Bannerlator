// Pipeline libraries and background pipeline compiles (0.1.270). Included by metal_runtime_pso_library.inl after
// compile_graphics_pipeline_for_rp, before dev_new_render_pso.
//
// Why: the game creates every render PSO on its loader thread and waits for it, and on a cold pipeline cache that
// thread compiled without a break (log 102856: 9.5-10.7 s of compiling per 10 s window). Mesa Turnip keys a full
// pipeline's shaders by ALL its stages together (tu_pipeline.cc, tu_hash_shaders), so one vertex shader paired with
// ten fragment shaders is compiled ten times. Three ideas taken from DXVK / vkd3d-proton:
//  1. FAIL_ON_PIPELINE_COMPILE_REQUIRED: ask the pipeline cache for the full pipeline first; a hit costs ~1 ms and
//     gives the same pipeline as before (warm runs change nothing).
//  2. On a miss: link the pipeline from four VK_EXT_graphics_pipeline_library parts (vertex input, vertex shader,
//     fragment shader, colour output). Each shader is compiled once per run (and its library is a cache hit on later
//     runs); the link without link-time optimisation compiles nothing (Turnip: "goto done").
//  3. A low-priority background thread compiles the full, optimised pipeline and publishes it in pso->optimized;
//     render_pso_main_pipeline() prefers it from then on, and the pipeline cache has it for the next run. Since 0.4.7
//     that compile is queued at the PSO's first draw, not when it is made (gpl_want_full_compile): a game's pipeline
//     precache makes thousands that are never drawn with. For the same reason a linked pipeline goes into the PSO
//     library (what the warm-up of later starts builds) at its first draw too, not when it is made (gpl_record_drawn).
// Background queue jobs also precompile compute pipelines (dev_new_compute_pso).
// Rollback: marker file machlator_no_pipeline_library (MetalDebugOptions::pipeline_library).

// --- Background queue -------------------------------------------------------------------------------------------
// What nobody waits for yet, by rank. The threads run on the middle cores for the first and on the slowest class for the
// others, of which one runs at a time (heat) and none begins while pipelines the game has asked for are being built
// (pso_pool_busy): those come first.
// Each job has an owner (a compute PSO, a render PSO's FullCompileTicket, or null); bg_cancel_owner() drops the owner's
// queued jobs and waits for its running ones, so a job never touches a released PSO.
enum class BgRank : uint8_t {
    kRecord,    // linked pipelines the game has begun to draw with, into the PSO library (a few file writes, no compile)
    kDispatch,  // compute pipelines a dispatch will soon need
    kReplace,   // full compiles that replace linked pipelines, and cache fills
    kRest,      // recorded pipelines the start has left for the running game (StartupBuild::kRestInGame)
    kCount
};
// Short jobs: on the middle cores, beside the one slow job, never held back.
constexpr bool bg_quick(BgRank r) { return r == BgRank::kRecord || r == BgRank::kDispatch; }
struct BgJob {
    const void* owner = nullptr;
    BgRank rank = BgRank::kDispatch;
    std::function<void()> run;
};
constexpr size_t kBgRanks = static_cast<size_t>(BgRank::kCount);

namespace {
std::mutex g_bg_mtx;
std::condition_variable g_bg_work_cv;
std::condition_variable g_bg_done_cv;
std::deque<BgJob> g_bg_queues[kBgRanks] MLR_GUARDED_BY(g_bg_mtx);
std::unordered_multiset<const void*> g_bg_running_owners MLR_GUARDED_BY(g_bg_mtx);
uint32_t g_bg_running MLR_GUARDED_BY(g_bg_mtx) = 0;
bool g_bg_slow_job MLR_GUARDED_BY(g_bg_mtx) = false;  // one of the ranks after kDispatch is running
bool g_bg_started MLR_GUARDED_BY(g_bg_mtx) = false;
bool g_bg_stopped MLR_GUARDED_BY(g_bg_mtx) = false;
thread_local bool t_bg_worker = false;
std::atomic<uint64_t> g_bg_jobs[kBgRanks]{}, g_bg_done[kBgRanks]{};
std::atomic<uint64_t> g_bg_busy_ns{0}, g_bg_cancelled{0}, g_bg_max_queue{0};

// Queue length for the HUD (g_hud_q_background): copied after every change, under g_bg_mtx.
void bg_publish_sizes_locked() MLR_REQUIRES(g_bg_mtx) {
    size_t n = 0;
    for (const auto& q : g_bg_queues) n += q.size();
    g_hud_q_background.store(static_cast<uint32_t>(n), std::memory_order_relaxed);
}

// The queue a free thread takes its next job from; null = there is none for it.
std::deque<BgJob>* bg_next_locked() MLR_REQUIRES(g_bg_mtx) {
    for (auto& q : g_bg_queues) {
        if (!q.empty() && (bg_quick(q.front().rank) || !g_bg_slow_job)) return &q;
    }
    return nullptr;
}

}  // namespace
bool pso_pool_busy();  // metal_runtime_pso_compile_pool.inl
namespace {
void bg_worker(uint32_t index) {
    char name[16];
    std::snprintf(name, sizeof(name), "mlr-bgpso-%u", index);
    pthread_setname_np(pthread_self(), name);
    t_bg_worker = true;
    const auto set_policy = [&name](BgRank rank) {  // all below the game's threads
        darwin::apply_compile_thread_policy(bg_quick(rank) ? CompileCores::kMiddle : CompileCores::kSlow, name,
                                            rank == BgRank::kRest ? 19 : 10);
    };
    BgRank policy = BgRank::kDispatch;  // the same thread policy as kRecord
    set_policy(policy);
    for (;;) {
        BgJob job;
        {
            UniqueLock lock(g_bg_mtx);
            std::deque<BgJob>* from = nullptr;
            for (;;) {
                g_bg_work_cv.wait(lock.std_lock(), []() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_bg_stopped || bg_next_locked(); });
                if (g_bg_stopped) return;
                from = bg_next_locked();
                if (bg_quick(from->front().rank) || !pso_pool_busy()) break;
                g_bg_work_cv.wait_for(lock.std_lock(), std::chrono::milliseconds(50));  // nobody says when it is idle
            }
            job = std::move(from->front());
            from->pop_front();
            if (!bg_quick(job.rank)) g_bg_slow_job = true;
            ++g_bg_running;
            g_bg_running_owners.insert(job.owner);
            bg_publish_sizes_locked();
        }
        const bool quick = bg_quick(job.rank);
        if (job.rank != policy) set_policy(policy = job.rank);
        const int64_t t0 = steady_now_ns();
        if (quick) {
            job.run();
        } else {
            // It waits for the compile governor when the phone is hot (compile_governor.hpp). Compute jobs a dispatch may
            // wait for, and records, never do.
            compile_gov::Slot slot;
            job.run();
        }
        g_bg_busy_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        g_bg_done[static_cast<size_t>(job.rank)].fetch_add(1, std::memory_order_relaxed);
        job.run = nullptr;  // what it holds goes here, under no lock, and before its owner may go on
        {
            std::lock_guard lock(g_bg_mtx);
            --g_bg_running;
            if (!quick) g_bg_slow_job = false;
            g_bg_running_owners.erase(g_bg_running_owners.find(job.owner));
        }
        g_bg_done_cv.notify_all();
        g_bg_work_cv.notify_all();  // the next of those that run one at a time
    }
}
}  // namespace

// Queues `run`; false = the queue is stopped (the caller does without).
bool bg_submit(const void* owner, BgRank rank, std::function<void()> run) {
    const auto r = static_cast<size_t>(rank);
    size_t depth = 0;
    {
        std::lock_guard lock(g_bg_mtx);
        if (g_bg_stopped) return false;
        if (!g_bg_started) {
            g_bg_started = true;
            for (uint32_t i = 0; i < 2; ++i) std::thread(bg_worker, i).detach();
            MLR_LOGI(kTag, "Background pipeline compiles: 2 threads (compute pipelines ahead of their first "
                     "dispatch; on the slowest cores, one at a time: full compiles that replace pipelines linked from "
                     "libraries, then what the start has left)");
        }
        g_bg_queues[r].push_back(BgJob{owner, rank, std::move(run)});
        bg_publish_sizes_locked();
        depth = g_hud_q_background.load(std::memory_order_relaxed);
    }
    g_bg_jobs[r].fetch_add(1, std::memory_order_relaxed);
    uint64_t m = g_bg_max_queue.load(std::memory_order_relaxed);
    while (depth > m && !g_bg_max_queue.compare_exchange_weak(m, depth, std::memory_order_relaxed)) {
    }
    g_bg_work_cv.notify_one();
    return true;
}

// The owner goes away: its queued jobs are dropped, its running ones finish first (unless `wait` is off: they do not
// touch the owner). Free when it has none.
void bg_cancel_owner(const void* owner, bool wait = true) {
    if (!owner) return;
    std::vector<BgJob> dropped;  // destroyed after the lock: they release what they hold
    UniqueLock lock(g_bg_mtx);
    if (!g_bg_started) return;
    for (auto& q : g_bg_queues) {
        for (BgJob& j : q) {
            if (j.owner == owner) dropped.push_back(std::move(j));
        }
        std::erase_if(q, [owner](const BgJob& j) { return j.owner == owner; });
    }
    g_bg_cancelled.fetch_add(dropped.size(), std::memory_order_relaxed);
    bg_publish_sizes_locked();
    if (!wait) return;
    g_bg_done_cv.wait(lock.std_lock(), [owner]() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_bg_running_owners.count(owner) == 0; });
}

// What the game has asked for, not what the start has left.
size_t bg_queued() {
    std::lock_guard lock(g_bg_mtx);
    return g_bg_queues[static_cast<size_t>(BgRank::kDispatch)].size() + g_bg_queues[static_cast<size_t>(BgRank::kReplace)].size();
}

// shutdown_flush: no new jobs, queued ones dropped, running ones waited for (at most 5 s), so no background thread is
// inside the driver when the device goes away.
void bg_stop() {
    std::deque<BgJob> dropped;  // destroyed after the lock: they release what they hold
    std::deque<BgJob> records;  // written here, after the lock: a few lines and files, no compile
    {
        UniqueLock lock(g_bg_mtx);
        if (g_bg_stopped) return;
        g_bg_stopped = true;
        records.swap(g_bg_queues[static_cast<size_t>(BgRank::kRecord)]);
        for (auto& q : g_bg_queues) {
            std::move(q.begin(), q.end(), std::back_inserter(dropped));
            q.clear();
        }
        bg_publish_sizes_locked();
        g_bg_work_cv.notify_all();
        g_bg_done_cv.wait_for(lock.std_lock(), std::chrono::seconds(5), []() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_bg_running == 0; });
        if (g_bg_started) {
            const auto done = [](BgRank r) { return static_cast<unsigned long long>(g_bg_done[static_cast<size_t>(r)].load()); };
            MLR_LOGI(kTag, "Background pipeline compiles stopped: %llu compute + %llu full compiles + %llu left by the start done, "
                     "%llu pipelines recorded at their first draw (+%zu now), %llu cancelled with their PSO, %zu queued dropped, "
                     "%.1f s busy in all", done(BgRank::kDispatch), done(BgRank::kReplace), done(BgRank::kRest),
                     done(BgRank::kRecord), records.size(), static_cast<unsigned long long>(g_bg_cancelled.load()),
                     dropped.size(), static_cast<double>(g_bg_busy_ns.load()) * 1e-9);
        }
    }
    for (BgJob& j : records) j.run();
}

// --- Pipeline libraries -----------------------------------------------------------------------------------------
namespace {
std::mutex g_gpl_mtx;
std::unordered_map<std::string, VkPipeline> g_gpl_libs MLR_GUARDED_BY(g_gpl_mtx);
// Parts a thread is making right now. Another pipeline that needs the same part waits for it instead of compiling the
// shader a second time next to it (one vertex shader goes with many fragment shaders, and several threads build).
std::unordered_set<std::string> g_gpl_making MLR_GUARDED_BY(g_gpl_mtx);
std::condition_variable g_gpl_made_cv;
constexpr size_t kGplMaxLibs = 6000;  // then the map starts over (linked pipelines stay valid without their libraries)
// Library parts dropped when the map started over. Another thread inside gpl_link may still hold one of them (it took
// the raw handle from the map and links with it after building the other parts, which can take long), so they go to
// the retire queue only once no gpl_link is running (GplUse). Until 2026-12-09 they were retired at once.
std::vector<VkPipeline> g_gpl_dropped MLR_GUARDED_BY(g_gpl_mtx);
std::atomic<uint32_t> g_gpl_active{0};  // gpl_link calls past their early returns

// Held by gpl_link while it uses library handles. The last one out retires the dropped parts: a gpl_link that starts
// later finds only parts that are in the map (the dropped ones left it before they were queued here).
struct GplUse {
    GplUse() { g_gpl_active.fetch_add(1); }
    ~GplUse() {
        if (g_gpl_active.fetch_sub(1) != 1) return;
        std::vector<VkPipeline> dropped;
        {
            std::lock_guard lock(g_gpl_mtx);
            if (g_gpl_active.load() != 0) return;  // another one started meanwhile: it retires them
            dropped.swap(g_gpl_dropped);
        }
        if (!dropped.empty()) retire_pipelines(std::move(dropped));
    }
    GplUse(const GplUse&) = delete;
    GplUse& operator=(const GplUse&) = delete;
};
// "Pipeline libraries" log line (perf log, every 10 s) and the totals.
std::atomic<uint64_t> g_gpl_cache_hits{0};   // full pipeline found in the cache (FAIL_ON_PIPELINE_COMPILE_REQUIRED)
std::atomic<uint64_t> g_gpl_cache_ns{0};
std::atomic<uint64_t> g_gpl_linked{0};       // pipelines linked from libraries
std::atomic<uint64_t> g_gpl_link_ns{0};
std::atomic<uint64_t> g_gpl_libs_made{0};    // library parts created (shader parts compile, or hit the cache)
std::atomic<uint64_t> g_gpl_libs_ns{0};
std::atomic<uint64_t> g_gpl_libs_reused{0};
std::atomic<uint64_t> g_gpl_failed{0};       // library path failed; the caller compiled in full
std::atomic<uint64_t> g_gpl_optimized{0};    // full compiles published in pso->optimized
std::atomic<uint64_t> g_gpl_opt_ns{0};
std::atomic<uint64_t> g_gpl_variant_fills{0};  // pass-format / depth-clamp variants: full compile only for the cache

bool gpl_on() {
    return g_debug_opts.pipeline_library && g_vk && g_vk->supports_pipeline_library() &&
           g_vk->pipeline_library_fast_linking() && g_vk->supports_cache_control() && !t_psolib_warmup &&
           !g_gbuffer_null_fs && !g_gbuffer_null_vs && !g_gbuffer_raster_discard;
}

// A stable name for a function's shader: the PSO library key (FNV of stage, name and AIR) when there is one.
std::string gpl_fn_key(MlrMTLFunction* fn) {
    char b[64];
    if (fn->lib_key) {
        std::snprintf(b, sizeof(b), "%016llx%s", static_cast<unsigned long long>(fn->lib_key), fn->is_fallback ? "s" : "");
    } else {
        std::snprintf(b, sizeof(b), "%s/%zu", trace_fn_tag(fn).c_str(), fn_words(fn));
    }
    return b;
}

// Is another thread making the part right now?
bool gpl_part_being_made(const std::string& key) {
    std::lock_guard lock(g_gpl_mtx);
    return g_gpl_making.count(key) != 0;
}

// The library part `key`, made by `fill` when this run has none yet. Created outside the lock. `fn`: the shader of a
// vertex / fragment part (null for the fixed ones), named by the crash report while the driver compiles it.
template <typename Fill>
VkPipeline gpl_lib(const std::string& key, VkGraphicsPipelineLibraryFlagsEXT part, MlrMTLFunction* fn, Fill&& fill) {
    {
        UniqueLock lock(g_gpl_mtx);
        for (;;) {
            if (auto it = g_gpl_libs.find(key); it != g_gpl_libs.end()) {
                g_gpl_libs_reused.fetch_add(1, std::memory_order_relaxed);
                return it->second;
            }
            if (g_gpl_making.insert(key).second) break;  // not there, or the other thread failed: made here
            g_gpl_made_cv.wait(lock.std_lock());
        }
    }
    struct Making {  // until this returns
        const std::string& key;
        ~Making() {
            {
                std::lock_guard lock(g_gpl_mtx);
                g_gpl_making.erase(key);
            }
            g_gpl_made_cv.notify_all();
        }
    } making{key};
    VkGraphicsPipelineLibraryCreateInfoEXT li{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_LIBRARY_CREATE_INFO_EXT};
    li.flags = part;
    VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g.pNext = &li;
    g.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
    std::vector<VkShaderModule> temp;
    VkPipeline lib = VK_NULL_HANDLE;
    const bool frag_part = (part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT) != 0;
    InflightPipeline* inflight = fn ? inflight_begin() : nullptr;
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "pipeline library, %s part: %s=%s(%zu w) %s",
                      frag_part ? "fragment" : "vertex", frag_part ? "fs" : "vs", fn_name_or(fn, "?"), fn_words(fn),
                      trace_fn_tag(fn).c_str());
        inflight_set_stage(inflight, frag_part ? 1 : 0, fn);
        inflight_set_stage(inflight, frag_part ? 0 : 1, nullptr);
    }
    const int64_t t0 = steady_now_ns();
    // fill(g, temp, by_id): 0 = failed, 1 = stage from its module, 2 = stage named by module identifier (asked of the
    // pipeline cache only; a miss fills again from the module, fn_stage_by_identifier).
    int filled = fill(g, temp, true);
    if (filled == 2) {
        g.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
        g_hud_building_gfx.fetch_add(1, std::memory_order_relaxed);
        const VkResult r = vkCreateGraphicsPipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &g, nullptr, &lib);
        g_hud_building_gfx.fetch_sub(1, std::memory_order_relaxed);
        g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
        (r == VK_SUCCESS ? g_stat_fn_id_hits : g_stat_fn_id_misses).fetch_add(1, std::memory_order_relaxed);
        if (r != VK_SUCCESS) {
            lib = VK_NULL_HANDLE;
            g.flags = VK_PIPELINE_CREATE_LIBRARY_BIT_KHR;
            filled = fill(g, temp, false);
        } else {
            filled = 0;  // made
        }
    }
    if (filled) {
        g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
        g_hud_building_gfx.fetch_add(1, std::memory_order_relaxed);
        if (vkCreateGraphicsPipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &g, nullptr, &lib) != VK_SUCCESS) {
            lib = VK_NULL_HANDLE;
        }
        g_hud_building_gfx.fetch_sub(1, std::memory_order_relaxed);
        g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
    }
    inflight_end(inflight);
    for (VkShaderModule m : temp) vkDestroyShaderModule(g_vk->device(), m, nullptr);
    const int64_t dt = steady_now_ns() - t0;
    g_gpl_libs_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    if (dt >= kSlowPipelineNs && note_slow_pipeline()) {
        char thread[32] = "?";
        pthread_getname_np(pthread_self(), thread, sizeof(thread));
        MLR_LOGI(kTag, "Slow pipeline compile: %.0f ms, the %s part of a render pipeline, on thread '%s'", static_cast<double>(dt) * 1e-6,
                 part & VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT ? "fragment"
                 : part & VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT ? "vertex" : "fixed",
                 thread);
    }
    if (lib == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    g_gpl_libs_made.fetch_add(1, std::memory_order_relaxed);
    // A part is compile work the driver's cache keeps, like a whole pipeline: it counts for the next save of the cache.
    // Until 0.4.6 only whole pipelines did, so a game that got its pipelines linked from parts (RoboCop: 12 000 of them
    // in 12 min, from about 11 000 parts) never reached a save, and the low memory killer took all that work with it.
    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
    size_t dropped = 0;
    {
        std::lock_guard lock(g_gpl_mtx);
        if (auto it = g_gpl_libs.find(key); it != g_gpl_libs.end()) {
            vkDestroyPipeline(g_vk->device(), lib, nullptr);
            return it->second;
        }
        if (g_gpl_libs.size() >= kGplMaxLibs) {
            // Pipelines already linked from them do not need them (VK_KHR_pipeline_library); a gpl_link running now
            // may, so they wait for the last one to end (GplUse) and then go through the retire queue.
            dropped = g_gpl_libs.size();
            for (auto& kv : g_gpl_libs) g_gpl_dropped.push_back(kv.second);
            g_gpl_libs.clear();
        }
        g_gpl_libs.emplace(key, lib);
    }
    if (dropped != 0) MLR_LOGI(kTag, "Pipeline libraries: %zu parts made this run, the map starts over", dropped);
    return lib;
}
}  // namespace

// The pipeline linked from libraries for this state; null = the caller compiles in full. Only the plain case: both game
// stages present, rasterisation on, no debug / experiment stages.
VkPipeline gpl_link(MlrMTLFunction* vs_fn, MlrMTLFunction* fs_fn, bool raster, const RtSignature& sig,
                    const BlendStates& blend, VkPipelineLayout layout, VkRenderPass rp, const VertexInputState* vin,
                    bool depth_clamp) {
    // States this path does not take compile in full. Counted by reason and logged at 1, 2, 4,
    // 8... of each: with Lies of P (UE4) nearly every new pipeline went this way and stalled the frame (log of
    // 0.1.17: 4517 new pipelines, 100 s of compile stalls in 8 minutes, 3 linked), and the log did not say why.
    auto not_taken = [&](int reason) -> VkPipeline {
        static const char* const kWhy[] = {"rasterisation off or no render pass", "no vertex function / its module is gone",
                                           "no fragment function (depth-only)", "the fragment function's module is gone",
                                           "the vertex function is a stub (its pipeline leaves the fragment function out)",
                                           "the fragment function reads varyings the vertex function does not write"};
        static std::atomic<uint64_t> s_n[std::size(kWhy)];
        const uint64_t n = s_n[reason].fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Pipeline libraries: not used, %s: %llu so far (vs=%s fs=%s); compiled in full",
                     kWhy[reason], static_cast<unsigned long long>(n), fn_name_or(vs_fn, "none"), fn_name_or(fs_fn, "none"));
        }
        return VK_NULL_HANDLE;
    };
    if (!raster || rp == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) return not_taken(0);
    // The libraries are built with the shared layout: a framebuffer fetch pipeline (g_fetch_pipeline_layout) is
    // compiled in full.
    if (layout != g_shared_pipeline_layout) return VK_NULL_HANDLE;
    if (!vs_fn || vs_fn->isa != g_cls_function || !fn_has_module(vs_fn)) return not_taken(1);
    if (!fs_fn || fs_fn->isa != g_cls_function) return not_taken(2);
    if (!fn_has_module(fs_fn)) return not_taken(3);
    if (vs_fn->is_fallback && !fs_fn->is_fallback) return not_taken(4);  // see stub_vs_alone in the full compile
    if (varying_gap(vs_fn, fs_fn) != 0) return not_taken(5);              // see note_varying_gap
    depth_clamp = depth_clamp && g_vk->depth_clamp_enabled();
    const GplUse gpl_use;  // the library handles below stay alive until this returns
    // Vertex input state goes into its own part only: the others are keyed without it.
    GfxFixedState fx(raster, sig, blend, nullptr, depth_clamp);
    GfxFixedState fx_vin(raster, sig, blend, vin, depth_clamp);
    char rpb[32];
    std::snprintf(rpb, sizeof(rpb), "%llx", static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(rp)));

    const std::string vi_key = std::string("V|") + (vin ? vin->key : "-") + (vin && vin->dyn_stride_mask ? "|d" : "");
    const VkPipeline vi_lib = gpl_lib(vi_key, VK_GRAPHICS_PIPELINE_LIBRARY_VERTEX_INPUT_INTERFACE_BIT_EXT, nullptr,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>&, bool) -> int {
                                          g.pVertexInputState = &fx_vin.vi;
                                          g.pInputAssemblyState = &fx_vin.ia;
                                          g.pDynamicState = &fx_vin.dyn;
                                          return true;
                                      });
    const std::string pr_key = "P|" + gpl_fn_key(vs_fn) + "|" + rpb + (depth_clamp ? "|c" : "");
    const auto make_pr = [&] {
        return gpl_lib(pr_key, VK_GRAPHICS_PIPELINE_LIBRARY_PRE_RASTERIZATION_SHADERS_BIT_EXT, vs_fn,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>& temp,
                                          bool by_id) -> int {
                                          static thread_local VkPipelineShaderStageCreateInfo s;
                                          static thread_local VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci;
                                          s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                                          s.stage = VK_SHADER_STAGE_VERTEX_BIT;
                                          s.pName = "main";
                                          by_id = by_id && fn_has_identifier(vs_fn);
                                          if (by_id) {
                                              fn_stage_by_identifier(vs_fn, s, idci);
                                          } else {
                                              s.module = fn_module_for_compile(vs_fn, temp);
                                              if (s.module == VK_NULL_HANDLE) return 0;
                                          }
                                          g.stageCount = 1;
                                          g.pStages = &s;
                                          g.pViewportState = &fx.vps;
                                          g.pRasterizationState = &fx.rs;
                                          g.pDynamicState = &fx.dyn;
                                          g.layout = layout;
                                          g.renderPass = rp;
                                          return by_id ? 2 : 1;
                                      });
    };
    // The multisample state (alphaToCoverage) is part of both the fragment-shader and the fragment-output parts, and
    // the two must agree: both keys carry it.
    const char* const a2c = fx.ms.alphaToCoverageEnable ? "|a2c" : "";
    const std::string fs_key = "F|" + gpl_fn_key(fs_fn) + "|" + rpb + a2c;
    const auto make_fs = [&] {
        return gpl_lib(fs_key, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_SHADER_BIT_EXT, fs_fn,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>& temp,
                                          bool by_id) -> int {
                                          static thread_local VkPipelineShaderStageCreateInfo s;
                                          static thread_local VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci;
                                          s = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                                          s.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                                          s.pName = "main";
                                          s.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_FRAGMENT_BIT);
                                          by_id = by_id && fn_has_identifier(fs_fn);
                                          if (by_id) {
                                              fn_stage_by_identifier(fs_fn, s, idci);
                                          } else {
                                              s.module = fn_module_for_compile(fs_fn, temp);
                                              if (s.module == VK_NULL_HANDLE) return 0;
                                          }
                                          g.stageCount = 1;
                                          g.pStages = &s;
                                          g.pDepthStencilState = &fx.dss;
                                          g.pMultisampleState = &fx.ms;
                                          g.pDynamicState = &fx.dyn;
                                          g.layout = layout;
                                          g.renderPass = rp;
                                          return by_id ? 2 : 1;
                                      });
    };
    // One vertex shader goes with many fragment shaders, and their pipelines are asked for together: while another thread
    // compiles the vertex shader this one compiles its own fragment shader instead of standing by.
    VkPipeline pr_lib = VK_NULL_HANDLE, fs_lib = VK_NULL_HANDLE;
    if (gpl_part_being_made(pr_key)) {
        fs_lib = make_fs();
        pr_lib = make_pr();
    } else {
        pr_lib = make_pr();
        fs_lib = make_fs();
    }
    std::string fo_key = std::string("O|") + rpb + a2c + "|";
    fo_key.append(reinterpret_cast<const char*>(fx.cbas.data()),
                  fx.n_color * sizeof(VkPipelineColorBlendAttachmentState));
    const VkPipeline fo_lib = gpl_lib(fo_key, VK_GRAPHICS_PIPELINE_LIBRARY_FRAGMENT_OUTPUT_INTERFACE_BIT_EXT, nullptr,
                                      [&](VkGraphicsPipelineCreateInfo& g, std::vector<VkShaderModule>&, bool) -> int {
                                          g.pColorBlendState = &fx.cb;
                                          g.pMultisampleState = &fx.ms;
                                          g.pDynamicState = &fx.dyn;
                                          g.renderPass = rp;
                                          return true;
                                      });
    if (!vi_lib || !pr_lib || !fs_lib || !fo_lib) {
        if (g_gpl_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Pipeline libraries: a part failed (vi=%d vs=%d fs=%d out=%d) for vs=%s fs=%s; compiled in "
                     "full", vi_lib ? 1 : 0, pr_lib ? 1 : 0, fs_lib ? 1 : 0, fo_lib ? 1 : 0, fn_tag(vs_fn), fn_tag(fs_fn));
        }
        return VK_NULL_HANDLE;
    }
    const VkPipeline libs[4] = {vi_lib, pr_lib, fs_lib, fo_lib};
    VkPipelineLibraryCreateInfoKHR lci{VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR};
    lci.libraryCount = 4;
    lci.pLibraries = libs;
    VkGraphicsPipelineCreateInfo g{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
    g.pNext = &lci;
    g.layout = layout;
    g.renderPass = rp;
    VkPipeline pipe = VK_NULL_HANDLE;
    InflightPipeline* inflight = inflight_begin();
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "graphics linked from pipeline libraries vs=%s(%zu w) %s "
                      "fs=%s(%zu w) %s", fn_name_or(vs_fn, "?"), fn_words(vs_fn), trace_fn_tag(vs_fn).c_str(),
                      fn_name_or(fs_fn, "?"), fn_words(fs_fn), trace_fn_tag(fs_fn).c_str());
        inflight_set_stage(inflight, 0, vs_fn);
        inflight_set_stage(inflight, 1, fs_fn);
    }
    const int64_t t0 = steady_now_ns();
    const VkResult r = vkCreateGraphicsPipelines(g_vk->device(), VK_NULL_HANDLE, 1, &g, nullptr, &pipe);
    inflight_end(inflight);
    const int64_t dt = steady_now_ns() - t0;
    g_gpl_link_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    if (r != VK_SUCCESS) {
        if (g_gpl_failed.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "Pipeline libraries: link failed (%d) for vs=%s fs=%s; compiled in full",
                     static_cast<int>(r), fn_tag(vs_fn), fn_tag(fs_fn));
        }
        return VK_NULL_HANDLE;
    }
    const uint64_t n = g_gpl_linked.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 3) {
        MLR_LOGI(kTag, "Pipeline libraries: linked pipeline #%llu in %.2f ms (vs=%s fs=%s); the full compile follows "
                 "in the background", static_cast<unsigned long long>(n), static_cast<double>(dt) * 1e-6,
                 fn_tag(vs_fn), fn_tag(fs_fn));
    }
    return pipe;
}

// A pipeline for this build without a full compile on the calling thread: the full pipeline when the cache has it
// (*linked = false), else one linked from libraries (*linked = true; the caller queues the full compile). Null = the
// path is off or failed: the caller compiles in full.
VkPipeline gpl_fast_pipeline(const GfxBuild& b, bool* linked) {
    *linked = false;
    if (!gpl_on()) return VK_NULL_HANDLE;
    if (!b.not_cached) {
        const int64_t t0 = steady_now_ns();
        const VkPipeline p = gfx_build_full(b, /*cache_only=*/true, false);
        g_gpl_cache_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (p != VK_NULL_HANDLE) {
            g_gpl_cache_hits.fetch_add(1, std::memory_order_relaxed);
            return p;
        }
    }
    const VkPipeline p = gpl_link(b.vs.fn, b.fs.fn, b.raster, b.sig, b.blend, b.layout, b.rp, b.vin, b.clamp);
    // Not recorded in the PSO library here: at its first draw (gpl_full_compile_on_draw). Until 0.4.9 every linked
    // pipeline was recorded when made, so a game's own pipeline precache (RoboCop: ~12 000 PSOs behind "Loading PSO",
    // most never drawn with) went into the library whole, and our warm-up compiled all of them in full at the next
    // starts, before and beside the game's own precache of the same list.
    if (p != VK_NULL_HANDLE) *linked = true;
    return p;
}

// Where the full compile of a PSO's linked pipeline goes. The job and the PSO share it: the PSO can go away while the
// compile runs (gpl_forget_pso), and nobody waits. Until 0.3.80 releasing a pipeline state waited for its full compile,
// up to seconds on the game's thread.
struct FullCompileTicket {
    std::mutex mtx;
    MlrMTLRenderPipelineState* pso MLR_GUARDED_BY(mtx) = nullptr;
};

// The full compile of a PSO that got a linked pipeline; published in pso->optimized.
void gpl_queue_full_compile(MlrMTLRenderPipelineState* pso, const GfxBuild& b) {
    auto ticket = std::make_shared<FullCompileTicket>();
    {
        std::lock_guard lock(ticket->mtx);
        ticket->pso = pso;
    }
    pso->full_compile = new std::shared_ptr<FullCompileTicket>(ticket);
    bg_submit(ticket.get(), BgRank::kReplace, [ticket, b] {
        const int64_t t0 = steady_now_ns();
        const VkPipeline p = gfx_build_full(b, false, /*no_stub_retry=*/true);
        g_gpl_opt_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (p == VK_NULL_HANDLE) return;  // the linked pipeline stays
        {
            std::lock_guard lock(ticket->mtx);
            if (ticket->pso) {
                ticket->pso->optimized.store(p, std::memory_order_release);
                g_gpl_optimized.fetch_add(1, std::memory_order_relaxed);
                return;
            }
        }
        vkDestroyPipeline(g_vk->device(), p, nullptr);  // the PSO is gone; the cache entry stays for the next one
    });
}

// Linked pipelines whose full compile waits for their first draw ("Pipeline libraries" line).
std::atomic<int64_t> g_gpl_full_unused{0};

// A linked pipeline the game has begun to draw with goes into the PSO library (states.txt, and the files of shaders it
// has not seen), for the warm-up of the next starts; on a background thread (BgRank::kRecord), not the one recording the
// draw: it writes files. Its full compile records it again, but may be dropped with its PSO.
void gpl_record_drawn(const GfxBuild& b) {
    const bool clamp = b.clamp && g_vk->depth_clamp_enabled();
    auto record = [b, clamp] {
        psolib_record_graphics(b.vs.fn, b.fs.fn, b.raster, b.sig, b.blend, b.vin, clamp, /*in_cache=*/false);
    };
    if (!bg_submit(nullptr, BgRank::kRecord, record)) record();  // the queue is stopped: the game is ending
}

// A PSO got a linked pipeline: its full compile is kept for its first draw (gpl_full_compile_on_draw). Until 0.4.6 it was
// queued at once: RoboCop's pipeline precache makes 12 000 PSOs that are mostly never drawn with, and their full compiles
// kept the background threads busy for the whole run (12 487 queued after 12 min, done at about one a second) after the
// game's own compiling had ended, each one more pipeline in memory.
void gpl_want_full_compile(MlrMTLRenderPipelineState* pso, const GfxBuild& b) {
    if (GfxBuild* old = pso->full_wanted.exchange(new GfxBuild(b), std::memory_order_acq_rel)) {
        delete old;
    } else {
        g_gpl_full_unused.fetch_add(1, std::memory_order_relaxed);
    }
}

// A draw with the PSO's linked pipeline: its full compile is queued now (once).
void gpl_full_compile_on_draw(MlrMTLRenderPipelineState* pso) {
    if (pso->full_wanted.load(std::memory_order_relaxed) == nullptr) return;
    GfxBuild* b = pso->full_wanted.exchange(nullptr, std::memory_order_acq_rel);
    if (!b) return;
    g_gpl_full_unused.fetch_sub(1, std::memory_order_relaxed);
    // Into the PSO library now that it is drawn with: a linked pipeline never drawn with stays out of it, so the warm-up
    // of the next starts builds only what the game draws, not its whole pipeline precache.
    gpl_record_drawn(*b);
    if (!pso->full_compile) gpl_queue_full_compile(pso, *b);
    delete b;
}

// The PSO goes away: its full compile is dropped if it has not begun, and left to itself if it has.
void gpl_forget_pso(MlrMTLRenderPipelineState* pso) {
    if (GfxBuild* b = pso->full_wanted.exchange(nullptr, std::memory_order_acq_rel)) {
        g_gpl_full_unused.fetch_sub(1, std::memory_order_relaxed);
        delete b;
    }
    if (!pso->full_compile) return;
    {
        std::lock_guard lock((*pso->full_compile)->mtx);
        (*pso->full_compile)->pso = nullptr;
    }
    bg_cancel_owner(pso->full_compile->get(), /*wait=*/false);
    delete pso->full_compile;
    pso->full_compile = nullptr;
}

// A pass-format / depth-clamp variant that got a linked pipeline: it keeps it for this run, and the full compile only
// fills the pipeline cache for the next one. Variants are made at their first draw: recorded at once.
void gpl_queue_cache_fill(const GfxBuild& b) {
    gpl_record_drawn(b);
    bg_submit(nullptr, BgRank::kReplace, [b] {
        const VkPipeline p = gfx_build_full(b, false, /*no_stub_retry=*/true);
        if (p != VK_NULL_HANDLE) {
            vkDestroyPipeline(g_vk->device(), p, nullptr);  // never bound: only the cache entry is wanted
            g_gpl_variant_fills.fetch_add(1, std::memory_order_relaxed);
        }
    });
}

// "Pipeline libraries" line of the perf log (10 s windows); nothing when the window had no new pipeline.
void log_gpl_window(double secs) {
    struct Snap {
        uint64_t hits, hit_ns, linked, link_ns, made, made_ns, reused, failed, opt, opt_ns, fills;
        uint64_t jh, jl, dh, dl, rest, busy, rec;
    };
    static Snap prev{};
    const auto jobs = [](BgRank r) { return g_bg_jobs[static_cast<size_t>(r)].load(); };
    const auto done = [](BgRank r) { return g_bg_done[static_cast<size_t>(r)].load(); };
    const Snap cur{g_gpl_cache_hits.load(), g_gpl_cache_ns.load(), g_gpl_linked.load(), g_gpl_link_ns.load(),
                   g_gpl_libs_made.load(), g_gpl_libs_ns.load(), g_gpl_libs_reused.load(), g_gpl_failed.load(),
                   g_gpl_optimized.load(), g_gpl_opt_ns.load(), g_gpl_variant_fills.load(),
                   jobs(BgRank::kDispatch), jobs(BgRank::kReplace), done(BgRank::kDispatch), done(BgRank::kReplace),
                   done(BgRank::kRest), g_bg_busy_ns.load(), jobs(BgRank::kRecord)};
    const Snap d{cur.hits - prev.hits, cur.hit_ns - prev.hit_ns, cur.linked - prev.linked, cur.link_ns - prev.link_ns,
                 cur.made - prev.made, cur.made_ns - prev.made_ns, cur.reused - prev.reused, cur.failed - prev.failed,
                 cur.opt - prev.opt, cur.opt_ns - prev.opt_ns, cur.fills - prev.fills, cur.jh - prev.jh,
                 cur.jl - prev.jl, cur.dh - prev.dh, cur.dl - prev.dl, cur.rest - prev.rest, cur.busy - prev.busy,
                 cur.rec - prev.rec};
    prev = cur;
    if (d.hits + d.linked + d.made + d.opt + d.jh + d.jl + d.dh + d.dl + d.rest + d.rec == 0) return;
    auto ms = [](uint64_t ns) { return static_cast<double>(ns) * 1e-6; };
    MLR_LOGI(kTag,
             "Pipeline libraries %.1fs: %llu PSOs from the cache (%.0f ms), %llu linked (%.0f ms) from %llu new parts "
             "(%.0f ms; %llu parts reused), %llu failed -> full | background: %llu full compiles published (%.0f ms), "
             "%llu variant cache fills, compute queued %llu done %llu, full queued %llu done %llu, left by the start done "
             "%llu, busy %.0f ms, queued now %u; %lld linked ones not drawn with yet (their full compile waits, and they "
             "stay out of the PSO library); %llu linked ones drawn with for the first time, recorded for the warm-up",
             secs, static_cast<unsigned long long>(d.hits), ms(d.hit_ns), static_cast<unsigned long long>(d.linked),
             ms(d.link_ns), static_cast<unsigned long long>(d.made), ms(d.made_ns),
             static_cast<unsigned long long>(d.reused), static_cast<unsigned long long>(d.failed),
             static_cast<unsigned long long>(d.opt), ms(d.opt_ns), static_cast<unsigned long long>(d.fills),
             static_cast<unsigned long long>(d.jh), static_cast<unsigned long long>(d.dh),
             static_cast<unsigned long long>(d.jl), static_cast<unsigned long long>(d.dl),
             static_cast<unsigned long long>(d.rest), ms(d.busy), g_hud_q_background.load(std::memory_order_relaxed),
             static_cast<long long>(g_gpl_full_unused.load(std::memory_order_relaxed)), static_cast<unsigned long long>(d.rec));
}
