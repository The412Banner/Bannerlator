// metal_runtime.cpp, part: GPU fault forensics and GPU timing.
// Shader traces of command buffers, driver statistics and hot pipelines, GPU timestamps per render target,
// breadcrumbs (DEVICE_LOST hunting), the recent-submits dump.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- GPU fault forensics ---------------------------------------------------------------------
// Each command buffer records the shaders it binds (consecutive duplicates collapsed). The traces of the
// last few submissions are kept, and dumped once when vkQueueSubmit first fails (DEVICE_LOST): the
// faulting work is in one of the command buffers that were in flight at that time.
// Phase 2 item 4 A/B switch (MetalDebugOptions::legacy_record_paths, set_debug_options; docs/runtime-audit.md R3 R4 R5
// R6 R10): true = the per-draw / per-dispatch paths of 0.1.224 (args ring under g_bindless_mtx per allocation, all
// raster state re-sent on any change, a recording lock per pipeline / viewport / scissor call and two per dispatch,
// command buffers freed and allocated, retired fences polled, semaphores created and destroyed per present, the global
// trace / cbsync / compute-variant mutexes per encoder or dispatch). Read at each site; both paths leave the shared
// state consistent, so it may change at run time.
std::atomic<bool> g_legacy_record_paths{false};
inline bool legacy_record_paths() { return g_legacy_record_paths.load(std::memory_order_relaxed); }
// Phase 3 M2 A/B switch (MetalDebugOptions::legacy_private_mapped): Private MTLBuffers mapped as up to 0.1.226.
std::atomic<bool> g_legacy_private_mapped{false};
// MetalDebugOptions::uncached_buffers: the memory of Shared / Managed MTLBuffers (new_mtl_buffer).
std::atomic<bool> g_uncached_buffers{false};

std::mutex g_trace_mtx;
std::unordered_map<const void*, std::string> g_cb_trace;  // legacy_record_paths only (otherwise MlrMTLCommandBuffer::trace)
std::atomic<bool> g_cb_trace_used{false};  // g_cb_trace got an entry in this run (queue_command_buffer drops stale ones)
std::array<std::string, 8> g_recent_submits;
uint64_t g_recent_submit_seq = 0;

void trace_append(std::string& t, std::string_view item) {
    if (t.size() > 6000) return;
    size_t last = t.rfind(' ');
    if (std::string_view(t).substr(last == std::string::npos ? 0 : last + 1) == item) return;
    if (!t.empty()) t.push_back(' ');
    t += item;
}
// Adds `item` to the fault trace of `cb`. Since 2026-11-30 (R10) in the command buffer itself under its own flag (the
// parallel sub-encoders of one command buffer are the only writers that can meet); the global map under g_trace_mtx
// with legacy_record_paths.
void trace_cb(MlrMTLCommandBuffer* cb, std::string_view item) {
    if (!cb) return;
    if (legacy_record_paths()) {
        g_cb_trace_used.store(true, std::memory_order_relaxed);
        std::lock_guard lock(g_trace_mtx);
        trace_append(g_cb_trace[cb], item);
        return;
    }
    while (cb->trace_busy.exchange(true, std::memory_order_acquire)) {
        while (cb->trace_busy.load(std::memory_order_relaxed)) {}
    }
    if (!cb->trace) cb->trace = new std::string();
    trace_append(*cb->trace, item);
    cb->trace_busy.store(false, std::memory_order_release);
}
// The trace a command buffer built in itself (empty if none); the command buffer no longer has one afterwards.
std::string take_cb_trace(MlrMTLCommandBuffer* cb) {
    std::string t;
    if (!cb) return t;
    while (cb->trace_busy.exchange(true, std::memory_order_acquire)) {
        while (cb->trace_busy.load(std::memory_order_relaxed)) {}
    }
    std::string* own = cb->trace;
    cb->trace = nullptr;
    cb->trace_busy.store(false, std::memory_order_release);
    if (own) {
        t = std::move(*own);
        delete own;
    }
    return t;
}

// Shader tag ("cs:<12 hex>") -> the newest function object with that tag, for dumping the shader GPU forensics blame
// (dump_blamed_shader). Frostpunk 2 0.1.95: cs:43fa85d13d67 hung the GPU and only its tag was known; its AIR and
// SPIR-V were nowhere to analyse. Entries are never removed: dump_blamed_shader checks the object (valid_fn and its
// trace_tag) before using it.
std::mutex g_fn_by_tag_mtx;
std::unordered_map<std::string, MlrMTLFunction*> g_fn_by_tag;

// Called once when a function object is complete (meta and is_fallback set), before it is shared.
void set_fn_trace_tag(MlrMTLFunction* fn) {
    std::snprintf(fn->trace_tag, sizeof(fn->trace_tag), "%s:%s%s", shader_stage_tag(fn->meta.stage),
                  shader_hash_hex(fn->meta, 6).c_str(), fn->is_fallback ? "(stub)" : "");
    if (!fn->is_fallback) {
        std::lock_guard lock(g_fn_by_tag_mtx);
        g_fn_by_tag[fn->trace_tag] = fn;
    }
}

void forget_fn_trace_tag(MlrMTLFunction* fn) {
    if (!fn || !fn->trace_tag[0]) return;
    std::lock_guard lock(g_fn_by_tag_mtx);
    auto it = g_fn_by_tag.find(fn->trace_tag);
    if (it != g_fn_by_tag.end() && it->second == fn) g_fn_by_tag.erase(it);
}

// Writes the AIR and SPIR-V of the function behind `tag` to the shader dump folder (defined with the shader dumps).
void dump_blamed_shader(const std::string& tag);
void dump_shader_by_tag(const std::string& tag, const char* why);

// The heaviest shaders of the GPU profile (rows of >= 2 ms a frame among the first 6) are dumped (AIR + SPIR-V, the
// log names them): their cost on a GPU without driver statistics (ARM Mali: no VK_KHR_pipeline_executable_properties)
// is analysed off the phone with the vendor's offline compiler. At most 16 shaders a run, each once.
void dump_heavy_shaders(const std::string& key, double ms_per_frame) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_done;
    if (ms_per_frame < 2.0) return;
    size_t pos = 0;
    while (pos < key.size()) {
        size_t end = key.find_first_of(" +", pos);  // render passes name "vs:<hash>+fs:<hash>" pairs
        if (end == std::string::npos) end = key.size();
        const std::string tok = key.substr(pos, end - pos);
        pos = end + 1;
        if (tok.rfind("vs:", 0) != 0 && tok.rfind("fs:", 0) != 0 && tok.rfind("cs:", 0) != 0) continue;
        {
            std::lock_guard lk(s_mtx);
            if (s_done.size() >= 16 || !s_done.insert(tok).second) continue;
        }
        char why[64];
        std::snprintf(why, sizeof(why), "GPU profile: %.1f ms a frame", ms_per_frame);
        dump_shader_by_tag(tok, why);
    }
}

std::string trace_fn_tag(const MlrMTLFunction* fn) {
    if (!fn) return "-";
    if (fn->trace_tag[0]) return fn->trace_tag;
    return shader_stage_tag(fn->meta.stage) + std::string(":") + shader_hash_hex(fn->meta, 6) +
           (fn->is_fallback ? "(stub)" : "");
}

// GPU breadcrumbs: after every compute dispatch, render pass and acceleration-structure operation (build, refit, copy,
// compacted-size query; since 2026-12-01) the GPU writes that unit's sequence number into its own slot of a
// host-visible buffer (vkCmdFillBuffer behind an execution barrier).
//
// Sequence numbers are handed out at RECORD time, and the game records several command buffers in parallel
// (redDispatcher threads), so they are not in GPU execution order. Each command buffer therefore keeps the
// list of its breadcrumbs; at commit the list joins a ring of submissions in QUEUE order. After DEVICE_LOST
// the first breadcrumb (in queue order) whose slot never received its number is the first unit of work that
// did not finish -- the suspect.
//
// Cost: the slot write is a transfer command behind an execution barrier after EVERY dispatch / render pass, which
// splits the driver's merged barriers and drains the GPU hundreds of times per frame. It is therefore only on in
// forensic mode (MetalDebugOptions::gpu_breadcrumbs: the launcher's Debug switch only; up to 0.2.22 also one run after
// a lost device); otherwise breadcrumbs only carry GPU timestamps, and only in one frame out of kProfileEvery
// (MlrMTLCommandBuffer::profiled).
constexpr uint32_t kBcSlots = 16384;
constexpr uint32_t kProfileEvery = 8;
bool g_bc_forensic = false;  // set by set_debug_options()
// What the DEVICE_LOST dump did to the suspect shader (dump_breadcrumbs, under g_trace_mtx; read by the submit path
// right after it, on the same thread): 0 = nothing was blamed, otherwise its strike count (kGpuFaultStrikes or more =
// it runs as a stub from the next launch). The closing DEVICE_LOST line says only what really happened
// (2026-12-08: a run without breadcrumbs told the player "the shader blamed above runs as a stub" with none blamed).
uint32_t g_fault_blame_strikes = 0;
// Launcher switch "performance diagnostics" (MetalDebugOptions::perf_diagnostics): sampled GPU timestamps
// ("GPU profile" / "GPU top"), driver shader statistics and ir3 dumps. Off = none of them (and no HUD GPU load
// fallback). Forensic breadcrumbs still bring their own timestamps.
bool g_perf_diag = false;  // set by set_debug_options()
// MetalDebugOptions::force_shader_quirks (marker machlator_shader_quirks): translation variants forced on top of what
// the device needs; applied where the device's own needs are decided (driver self-test, subgroup properties).
std::atomic<uint32_t> g_force_shader_quirks{0};
// Experiment (MetalDebugOptions::gbuffer_null_fs): G-buffer pipelines get build_null_fs_spirv instead of the game's
// fragment shader; g_null_fs_pipelines counts the pipelines built that way (shown in the "GPU per render target" line).
bool g_gbuffer_null_fs = false;
// MetalDebugOptions::gbuffer_null_vs: the same pipelines also get build_null_vs_spirv (and a null FS without inputs).
bool g_gbuffer_null_vs = false;
// MetalDebugOptions::gbuffer_raster_discard: the same pipelines keep the game's stages with rasterizerDiscardEnable.
bool g_gbuffer_raster_discard = false;
// MetalDebugOptions::clear_new_cubes (marker machlator_clear_new_cubes, A/B since 0.1.69, off by default): new colour
// cube textures are cleared to zero in the init batch instead of leaving UNDEFINED with zeroed memory behind them.
// LoP's level allocates its reflection-capture array for 194 cubes and uploads 136 (coverage, log 233602). The clear
// did NOT remove the colour noise / floor rectangles: run 235749 (marker on) still showed both, so the unwritten slots
// are not what the shading reads there.
bool g_clear_new_cubes = false;
bool g_clear_new_textures = false;  // MetalDebugOptions::clear_new_textures (launcher Debug, 0.1.60)
std::atomic<uint64_t> g_stat_cleared_cubes{0};
std::atomic<uint32_t> g_null_fs_pipelines{0};  // pipelines built for any of the three experiments
vk::VkAllocatedBuffer g_breadcrumb_buf{};
std::atomic<uint32_t> g_bc_seq{0};
std::array<std::string, kBcSlots> g_bc_desc;                     // guarded by g_trace_mtx
std::unordered_map<const void*, std::vector<uint32_t>> g_cb_bc;  // command buffer -> its breadcrumbs, in order
struct SubmittedBreadcrumbs {
    uint64_t submit_no = 0;
    uint64_t frame = 0;
    int64_t submit_ns = 0;  // mono_now_ns() at commit (split chunks went to the queue earlier)
    std::vector<uint32_t> seqs;
};
// 512 submissions = about 11 frames at the ~45 command buffers per frame of the open world (2026-12-05: with 64,
// a realme 8 Elite log failed its fence wait 2 submissions BEFORE the window, so nothing could be blamed). Must stay
// well under kBcSlots breadcrumbs (~250 per frame).
std::array<SubmittedBreadcrumbs, 512> g_submit_bc;  // guarded by g_trace_mtx, indexed by submit_no
std::unordered_map<const void*, std::string> g_pass_trace;  // render encoder -> PSOs bound in the pass

// Per-draw breadcrumbs (forensic mode, drivers with VK_AMD_buffer_marker; 2026-12-03). vkCmdFillBuffer is not allowed
// inside a render pass, so the unit breadcrumbs above end at the pass: they name a pass, not the draw. The friend's
// AYN Odin3 (Adreno 830) lost the device in a cascaded shadow pass of 177-528 draws on both drivers, and the pass
// binds too many pipelines to blame one. vkCmdWriteBufferMarkerAMD is allowed inside a render pass: after every draw
// the GPU writes the draw's sequence number into its slot once all earlier work has finished (BOTTOM_OF_PIPE; Turnip
// waits for RB_DONE_TS). Each render-pass breadcrumb keeps its draws in recording order (a parallel encoder's
// sub-encoders in creation order, which is how vkCmdExecuteCommands runs them). After DEVICE_LOST the dump names the
// first draw of the suspect pass whose marker never landed, with the buffers it was given and whether they still
// exist (a freed buffer = use after free). Turnip renders in sysmem by default; in GMEM a pass replays its draws per
// tile, so a landed marker would only mean "done in some tile".
constexpr uint32_t kDrawBcSlots = 65536;
bool g_draw_bc_on = false;  // set with g_draw_bc_buf (ensure_bindless_infra): forensic mode + VK_AMD_buffer_marker
// ARM Mali (no VK_AMD_buffer_marker): forensic runs still record every draw's DrawBcInfo on the CPU, without the GPU
// marker (g_draw_bc_buf stays empty, so dump_pass_draws cannot tell finished draws). What it gives: a DEVICE_LOST fault
// address that the fault-pointer scan finds in game memory is traced to the recorded draws whose bound buffers held
// it (name_draws_holding). Mediatek Mali-G615, CyPort 0.1.283 (log 20261207_123449): TRANSLATION_FAULT at
// 0x1100000000 = a qword stored in the game's 40 MiB argument-buffer ring, but nothing said which draw / shader read
// it. Off with the marker machlator_no_mali_draw_records.
bool g_draw_bc_record_only = false;
vk::VkAllocatedBuffer g_draw_bc_buf{};
std::atomic<uint32_t> g_draw_bc_seq{0};
struct DrawBcBuf {
    uint8_t stage = 0;  // 0 vertex, 1 fragment
    uint8_t slot = 0;   // [[buffer(n)]]
    uint64_t base = 0;  // device address of the bound MTLBuffer (args ring for set*Bytes)
    uint64_t addr = 0;  // address the shader gets (base + offset)
};
struct DrawBcInfo {
    std::string desc;  // kind, pipeline, counts
    uint64_t frame = 0;
    std::vector<DrawBcBuf> bufs;
    uint64_t ib_base = 0, ib_size = 0, ib_off = 0, ib_count = 0;  // indexed draws: index buffer and range
    uint32_t ib_type_bytes = 0;
    int64_t base_vertex = 0;
    uint64_t indirect = 0;  // indirect draws: GPU address of the arguments (the counts above are 0)
};
// Defined with the buffer-range registry: the `words` argument words of an indirect draw as they are in memory now.
bool read_indirect_draw_args(uint64_t addr, uint32_t words, uint32_t* out, std::string* label);
std::mutex g_draw_bc_mtx;
std::vector<DrawBcInfo>* g_draw_bc_info = nullptr;           // kDrawBcSlots entries, guarded by g_draw_bc_mtx
std::array<std::vector<uint32_t>, kBcSlots> g_bc_pass_draws;  // render-pass breadcrumb -> its draws (g_trace_mtx)
// Defined with the buffer-range registry (metal_runtime_core_state.inl).
std::string describe_draw_buffer(uint64_t base, uint64_t addr);
int64_t mono_now_ns();  // metal_runtime_submit_completion.inl

// When each breadcrumb LANDED (forensic mode, 2026-12-07). Frostpunk 2 0.1.97 on the Qualcomm driver lost the device
// four times after kgsl's ~2 s hangcheck with no fault address, and every time the first unfinished unit was a
// different trivial dispatch (cs:48cae2d6f652 = 1x1x1 clear of 1 uint per indirect draw, cs:915d6519fb4c,
// cs:a0c3cc6d6b3a that runs 4x per frame at 0.5 ms). "First unfinished" says where the GPU WAS, not how long it had
// been there: the completion thread samples the breadcrumb slots (bc_sample_landings, ~100 ms resolution while it
// waits for a fence) and keeps the host time each slot was first seen landed (0 = not seen yet). The dump then names
// the slowest steps and how long the GPU sat on the suspect before it stopped.
std::array<std::atomic<int64_t>, kBcSlots> g_bc_land_ns{};
std::atomic<uint32_t> g_bc_scan_lo{1};       // oldest breadcrumb not seen landed yet (completion thread)
std::atomic<int64_t> g_bc_last_scan_ns{0};
// Resources a dispatch was given (forensic mode): its bound buffers and the texture buffers behind its texture slots
// (address and element count from the texture-buffer table at record time). The dump checks them against the live /
// freed buffer registry: a write into freed or unmapped memory stalls Adreno until the hangcheck as well (stall on
// fault), which looks exactly like a shader that never ends.
struct BcRes {
    char kind = 'b';      // 'b' buffer slot, 't' texture-buffer texture slot
    uint8_t idx = 0;      // [[buffer(n)]] / [[texture(n)]]
    uint32_t tex_id = 0;  // 't': texture id
    uint32_t elems = 0;   // 't': elements in the table entry
    uint32_t bpp = 0;     // 't': bytes per element
    uint64_t base = 0;    // 'b': bound buffer start; 't': table entry address
    uint64_t addr = 0;    // 'b': address the shader gets (base + offset); 't': = base
};
std::array<std::vector<BcRes>, kBcSlots> g_bc_res;  // guarded by g_trace_mtx

// Completion thread (and the dump). Cheap outside forensic mode: returns at once.
void bc_sample_landings(bool force = false) {
    if (!g_bc_forensic || !g_breadcrumb_buf.mapped) return;
    const int64_t now = mono_now_ns();
    if (!force && now - g_bc_last_scan_ns.load(std::memory_order_relaxed) < 10'000'000) return;
    g_bc_last_scan_ns.store(now, std::memory_order_relaxed);
    const auto* slots = static_cast<const uint32_t*>(g_breadcrumb_buf.mapped);
    const uint32_t issued = g_bc_seq.load(std::memory_order_acquire);
    uint32_t lo = g_bc_scan_lo.load(std::memory_order_relaxed);
    if (issued - lo >= kBcSlots) lo = issued - kBcSlots + 1;
    bool advancing = true;
    for (uint32_t s = lo; s != issued + 1; ++s) {
        if (s == 0) continue;
        if (__atomic_load_n(&slots[s % kBcSlots], __ATOMIC_ACQUIRE) == s) {
            std::atomic<int64_t>& t = g_bc_land_ns[s % kBcSlots];
            if (t.load(std::memory_order_relaxed) == 0) t.store(now, std::memory_order_relaxed);
            if (advancing) lo = s + 1;
        } else {
            advancing = false;  // recorded but not executed yet (or never submitted): keep scanning from here
        }
    }
    g_bc_scan_lo.store(lo, std::memory_order_relaxed);
}
std::string describe_index_range(uint64_t ib_base, uint64_t ib_off, uint64_t count, uint32_t type_bytes,
                                 int64_t base_vertex);

void trace_submit(MlrMTLCommandBuffer* cb, uint64_t frame) {
    std::string own = take_cb_trace(cb);
    std::lock_guard lock(g_trace_mtx);
    auto it = g_cb_trace.find(cb);
    std::string t = it != g_cb_trace.end() ? std::move(it->second) : std::string();
    if (it != g_cb_trace.end()) g_cb_trace.erase(it);
    if (!own.empty()) t = t.empty() ? std::move(own) : t + " " + own;  // a mode switch while it was recorded
    g_recent_submits[g_recent_submit_seq % g_recent_submits.size()] =
        "#" + std::to_string(g_recent_submit_seq) + " frame=" + std::to_string(frame) + ": " + (t.empty() ? "(no shaders)" : t);
    SubmittedBreadcrumbs& sb = g_submit_bc[g_recent_submit_seq % g_submit_bc.size()];
    sb.submit_no = g_recent_submit_seq;
    sb.frame = frame;
    sb.submit_ns = mono_now_ns();
    sb.seqs.clear();
    if (auto bit = g_cb_bc.find(cb); bit != g_cb_bc.end()) {
        sb.seqs = std::move(bit->second);
        g_cb_bc.erase(bit);
    }
    ++g_recent_submit_seq;
}

// --- GPU timing ---------------------------------------------------------------------------------
// Every breadcrumb also writes a GPU timestamp into query slot (seq % kBcSlots); each command buffer
// starts with one ("command buffer start"). When the command buffer completes, the completion thread
// turns consecutive timestamps into per-unit GPU durations: the frame-pacing log then names the slowest
// dispatches / render passes of the window and the real GPU execution time (not submit->done latency).
VkQueryPool g_ts_pool = VK_NULL_HANDLE;
double g_ts_period_ns = 1.0;
uint64_t g_ts_mask = ~0ULL;
std::mutex g_ts_mtx;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_ts_pending;  // submit_seq -> breadcrumb seqs
struct SlowUnit {
    double max_ms = 0.0;
    double sum_ms = 0.0;
    uint32_t count = 0;
    std::string desc;
};
std::vector<SlowUnit> g_ts_slowest;  // top distinct units of the current window (guarded by g_ts_mtx)
double g_ts_window_gpu_ms = 0.0;      // sum of command buffer GPU spans (guarded by g_ts_mtx)
uint64_t g_ts_window_cbs = 0;
double g_ts_window_max_cb_ms = 0.0;
std::atomic<uint64_t> g_gpu_busy_ns_total{0};  // all command buffer GPU spans (HUD GPU load when kgsl is closed)
// Per-shader aggregate of EVERY timed unit of the window (not only the slowest ones): where the GPU time goes.
struct ProfileAgg {
    double sum_ms = 0.0;
    double max_ms = 0.0;
    uint64_t count = 0;
    uint64_t draws = 0;   // render passes: summed "{d=..}"
    uint64_t verts = 0;   // render passes: summed "{v=..}"
    std::string example;  // description of the slowest instance
};
std::unordered_map<std::string, ProfileAgg> g_ts_agg;  // guarded by g_ts_mtx

// Driver compile statistics (VK_KHR_pipeline_executable_properties) per shader combination, keyed like the GPU
// profile tokens ("vs:<hash>+fs:<hash>", "cs:<hash>"). First pipeline of a combination wins (variants for other
// render pass signatures compile the same code). Printed once, under the first "GPU top" row that uses them.
std::mutex g_drv_stats_mtx;
std::unordered_map<std::string, std::string> g_drv_stats;  // key -> stats text
std::unordered_set<std::string> g_drv_stats_logged;         // keys already printed

int64_t steady_now_ns();

// Returns the statistics when this call recorded them (first pipeline of `key`), empty otherwise.
std::string note_driver_stats(const std::string& key, VkPipeline pipe) {
    if (!g_perf_diag || !g_vk || !g_vk->supports_executable_stats() || pipe == VK_NULL_HANDLE) return {};
    {
        std::lock_guard<std::mutex> lk(g_drv_stats_mtx);
        if (g_drv_stats.count(key)) return {};
        g_drv_stats[key];  // reserve: a concurrent compile of the same key skips the query
    }
    std::string s = g_vk->pipeline_executable_stats(pipe);
    std::lock_guard<std::mutex> lk(g_drv_stats_mtx);
    g_drv_stats[key] = s;
    return s;
}

// Value of statistic `stat` ("lc", "sc", ...) of executable `exe` ("VS", "FS", "Binning VS") in a
// pipeline_executable_stats() string; -1 when absent.
long long driver_stat(const std::string& stats, const char* exe, const char* stat) {
    const std::string head = std::string(exe) + "[";
    size_t p = std::string::npos;
    for (size_t s = stats.find(head); s != std::string::npos; s = stats.find(head, s + 1)) {
        const bool word_start = s == 0 || stats[s - 1] == ' ';
        const bool in_binning = s >= 8 && stats.compare(s - 8, 8, "Binning ") == 0;  // "VS[" inside "Binning VS["
        if (word_start && !in_binning) {
            p = s + head.size();
            break;
        }
    }
    if (p == std::string::npos) return -1;
    const size_t end = std::min(stats.find(']', p), stats.size());
    for (size_t t = p; t < end;) {
        size_t sp = stats.find(' ', t);
        if (sp == std::string::npos || sp > end) sp = end;
        const size_t eq = stats.find('=', t);
        if (eq < sp && stats.compare(t, eq - t, stat) == 0 && std::strlen(stat) == eq - t) {
            return std::atoll(stats.c_str() + eq + 1);
        }
        t = sp + 1;
    }
    return -1;
}

// Vertex shaders that spill heavily (driver statistic LDP >= kIrDumpMinLdp): the pipeline is compiled a second
// time with VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR (no cache) and the driver's final
// assembly of VS / Binning VS goes to the log ("IR3 <tag> | ..."), at most kIrDumpMax shaders per session.
// Shows where the register allocator spills (docs/performance.md).
constexpr long long kIrDumpMinLdp = 150;
constexpr int kIrDumpMax = 2;
std::atomic<int> g_ir_dumps{0};

// Hot pipelines across sessions: every GPU timing window records the "vs:..+fs:.." combinations of its heaviest
// render passes with their ms/frame (g_hot_ms, session maximum); the top kHotKeep are written to
// <pipeline cache>.hot. The next session reads that file and dumps the full driver assembly (VS, Binning VS, FS)
// of those pipelines when they are created (at most kHotDumpMax), so the costliest shaders of the last run can be
// inspected without knowing them in advance.
constexpr size_t kHotKeep = 4;   // per category (render pipelines, compute pipelines)
constexpr int kHotDumpMax = 24;  // 8 until 0.1.51: the carried-over list is longer, render keys were never reached
std::mutex g_hot_mtx;
std::unordered_map<std::string, double> g_hot_ms;      // pipeline key -> max ms/frame seen this session
std::unordered_set<std::string> g_hot_wanted;          // keys from the previous session's .hot file
std::atomic<int> g_hot_dumps{0};

std::string hot_file_path();         // <shader_cache>/hot_pipelines.txt, defined after g_debug_opts
std::string legacy_hot_file_path();  // <pipeline cache>.hot (0.1.68 / 0.1.69)

// Pipeline keys of a .hot / .hot.done file, one "vs:..+fs:.." per line.
std::vector<std::string> read_hot_keys(const std::string& path) {
    std::vector<std::string> keys;
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return keys;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        std::string k(line);
        while (!k.empty() && (k.back() == '\n' || k.back() == '\r' || k.back() == ' ')) k.pop_back();
        if ((k.rfind("vs:", 0) == 0 && k.find("+fs:") != std::string::npos) || k.rfind("cs:", 0) == 0) {
            keys.push_back(std::move(k));
        }
    }
    std::fclose(f);
    return keys;
}

// Dumped keys of the current translator version: a new kShaderCacheVersion changes the code of the same keys, so
// they are dumped again.
std::string hot_done_path(const std::string& hot_path) {
    return hot_path + ".v" + std::to_string(kShaderCacheVersion) + ".done";
}

// Each hot pipeline is dumped once per translator version: dumped keys go to hot_done_path() and are skipped later.
void load_hot_pipelines() {
    const std::string path = hot_file_path();
    if (path.empty()) return;
    const std::vector<std::string> done = read_hot_keys(hot_done_path(path));
    std::vector<std::string> keys = read_hot_keys(path);
    if (keys.empty()) keys = read_hot_keys(legacy_hot_file_path());  // 0.1.68/0.1.69 location
    std::string list;
    std::lock_guard<std::mutex> lk(g_hot_mtx);
    for (auto& k : keys) {
        if (std::find(done.begin(), done.end(), k) != done.end()) continue;
        if (g_hot_wanted.insert(k).second) list += " " + k;
    }
    if (!list.empty()) {
        MLR_LOGI(kTag, "Hot pipelines of the previous session (driver assembly dumped once, when created):%s",
                 list.c_str());
    } else {
        MLR_LOGI(kTag, "Hot pipelines: nothing to dump (%zu recorded in %s, %zu already dumped)", keys.size(),
                 path.c_str(), done.size());
    }
}

void mark_hot_dumped(const std::string& key) {
    const std::string path = hot_file_path();
    if (path.empty()) return;
    if (FILE* f = std::fopen(hot_done_path(path).c_str(), "a")) {
        std::fprintf(f, "%s\n", key.c_str());
        std::fclose(f);
    }
}

// Called per GPU timing window with a render-pass row key and its ms/frame.
void note_hot_pipelines(const std::string& row_key, double ms_per_frame) {
    std::lock_guard<std::mutex> lk(g_hot_mtx);
    size_t pos = 0;
    while (pos < row_key.size()) {
        size_t end = row_key.find(' ', pos);
        if (end == std::string::npos) end = row_key.size();
        const std::string tok = row_key.substr(pos, end - pos);
        pos = end + 1;
        // "vs:..+fs:.." and, since 0.2.16, depth-only "vs:..+-".
        if ((tok.rfind("vs:", 0) != 0 || (tok.find("+fs:") == std::string::npos && tok.find("+-") == std::string::npos)) &&
            tok.rfind("cs:", 0) != 0) {
            continue;
        }
        double& m = g_hot_ms[tok];
        m = std::max(m, ms_per_frame);
    }
}

// The file keeps this session's top kHotKeep render pipelines AND top kHotKeep compute pipelines (one shared top 4
// let render passes crowd out dispatches: cs:9e8b, the #1 GPU row of 0.1.77, was never dumped), plus the previous
// session's keys that were not dumped yet: a short session (menu only) no longer erases them.
void save_hot_pipelines() {
    const std::string path = hot_file_path();
    if (path.empty()) return;
    std::vector<std::pair<std::string, double>> v;
    std::vector<std::string> carried;
    {
        std::lock_guard<std::mutex> lk(g_hot_mtx);
        v.assign(g_hot_ms.begin(), g_hot_ms.end());
        carried.assign(g_hot_wanted.begin(), g_hot_wanted.end());
    }
    if (v.empty() && carried.empty()) return;
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
    std::vector<std::string> out;
    size_t n_render = 0, n_compute = 0;
    for (const auto& [key, ms] : v) {
        size_t& n = key.rfind("cs:", 0) == 0 ? n_compute : n_render;
        if (n < kHotKeep) {
            out.push_back(key);
            ++n;
        }
    }
    std::sort(carried.begin(), carried.end());
    for (auto& k : carried) {
        if (std::find(out.begin(), out.end(), k) == out.end()) out.push_back(std::move(k));
    }
    const std::string tmp = path + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "w");
    if (!f) return;
    for (const auto& k : out) std::fprintf(f, "%s\n", k.c_str());
    std::fclose(f);
    std::rename(tmp.c_str(), path.c_str());
}

// Whether `key` ("vs:..+fs:.." or "cs:..") is a hot pipeline of the previous session still waiting for its dump.
bool hot_pipeline_wanted(const std::string& key) {
    if (g_hot_dumps.load(std::memory_order_relaxed) >= kHotDumpMax) return false;
    std::lock_guard<std::mutex> lk(g_hot_mtx);
    return g_hot_wanted.count(key) != 0;
}

void maybe_dump_driver_ir(const std::string& key, const std::string& stats, VkGraphicsPipelineCreateInfo gpci) {
    bool hot = false;
    {
        std::lock_guard<std::mutex> lk(g_hot_mtx);
        hot = g_hot_wanted.erase(key) != 0;
    }
    if (hot) {
        if (g_hot_dumps.fetch_add(1, std::memory_order_relaxed) >= kHotDumpMax) hot = false;
    }
    if (!hot) {
        if (driver_stat(stats, "VS", "lc") < kIrDumpMinLdp) return;
        if (g_ir_dumps.fetch_add(1, std::memory_order_relaxed) >= kIrDumpMax) return;
    }
    gpci.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR | VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkPipeline p = VK_NULL_HANDLE;
    const int64_t t0 = steady_now_ns();
    if (vkCreateGraphicsPipelines(g_vk->device(), VK_NULL_HANDLE, 1, &gpci, nullptr, &p) != VK_SUCCESS) {
        MLR_LOGW(kTag, "IR dump %s: recompiling with CAPTURE_INTERNAL_REPRESENTATIONS failed", key.c_str());
        return;
    }
    const auto irs = g_vk->pipeline_executable_ir(p, "Assembly");
    MLR_LOGI(kTag, "IR dump %s%s (recompiled in %.0f ms, %zu representations; stats %s)", key.c_str(),
             hot ? " [hot pipeline of the previous session]" : "",
             static_cast<double>(steady_now_ns() - t0) * 1e-6, irs.size(), stats.c_str());
    const std::string vs_tag = hot ? key : key.substr(0, key.find('+'));
    for (const auto& ir : irs) {
        // Spill dumps: VS and Binning VS only; hot pipelines: every stage.
        if (!hot && ir.executable.find("VS") == std::string::npos) continue;
        size_t pos = 0, n = 0;
        while (pos < ir.text.size()) {
            size_t e = ir.text.find('\n', pos);
            if (e == std::string::npos) e = ir.text.size();
            if (e > pos) MLR_LOGI(kTag, "IR3 %s %s | %s", vs_tag.c_str(), ir.executable.c_str(), ir.text.substr(pos, e - pos).c_str());
            pos = e + 1;
            ++n;
        }
        MLR_LOGI(kTag, "IR3 %s %s: end (%zu lines)", vs_tag.c_str(), ir.executable.c_str(), n);
    }
    vkDestroyPipeline(g_vk->device(), p, nullptr);
    if (hot) mark_hot_dumped(key);
}

// Compute counterpart of maybe_dump_driver_ir for hot "cs:<hash>" keys (cs:9e8b, 0.1.76: 31-40 ms per frame):
// recompiles with CAPTURE_INTERNAL_REPRESENTATIONS and logs the driver assembly plus statistics once per
// translator version. Also runs for pipelines built by the PSO warm-up, which otherwise record no statistics.
void maybe_dump_compute_ir(const std::string& key, VkComputePipelineCreateInfo cpci) {
    if (!g_perf_diag || !g_vk || !g_vk->supports_executable_stats()) return;
    {
        std::lock_guard<std::mutex> lk(g_hot_mtx);
        if (g_hot_wanted.erase(key) == 0) return;
    }
    if (g_hot_dumps.fetch_add(1, std::memory_order_relaxed) >= kHotDumpMax) return;
    cpci.flags |= VK_PIPELINE_CREATE_CAPTURE_INTERNAL_REPRESENTATIONS_BIT_KHR | VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    VkPipeline p = VK_NULL_HANDLE;
    const int64_t t0 = steady_now_ns();
    if (vkCreateComputePipelines(g_vk->device(), VK_NULL_HANDLE, 1, &cpci, nullptr, &p) != VK_SUCCESS) {
        MLR_LOGW(kTag, "IR dump %s: recompiling with CAPTURE_INTERNAL_REPRESENTATIONS failed", key.c_str());
        return;
    }
    const std::string stats = g_vk->pipeline_executable_stats(p);
    const auto irs = g_vk->pipeline_executable_ir(p, "Assembly");
    MLR_LOGI(kTag, "IR dump %s [hot pipeline of the previous session] (recompiled in %.0f ms, %zu representations; "
             "stats %s)", key.c_str(), static_cast<double>(steady_now_ns() - t0) * 1e-6, irs.size(), stats.c_str());
    for (const auto& ir : irs) {
        size_t pos = 0, n = 0;
        while (pos < ir.text.size()) {
            size_t e = ir.text.find('\n', pos);
            if (e == std::string::npos) e = ir.text.size();
            if (e > pos) MLR_LOGI(kTag, "IR3 %s %s | %s", key.c_str(), ir.executable.c_str(), ir.text.substr(pos, e - pos).c_str());
            pos = e + 1;
            ++n;
        }
        MLR_LOGI(kTag, "IR3 %s %s: end (%zu lines)", key.c_str(), ir.executable.c_str(), n);
    }
    vkDestroyPipeline(g_vk->device(), p, nullptr);
    mark_hot_dumped(key);
    std::lock_guard<std::mutex> lk(g_drv_stats_mtx);
    if (g_drv_stats[key].empty()) g_drv_stats[key] = stats;
}

// Under a "GPU top" row: driver statistics of the shader combinations named in its key that were not printed yet.
void log_driver_stats_for_key(const std::string& key) {
    size_t pos = 0;
    while (pos < key.size()) {
        size_t end = key.find(' ', pos);
        if (end == std::string::npos) end = key.size();
        const std::string tok = key.substr(pos, end - pos);
        pos = end + 1;
        if (tok.rfind("vs:", 0) != 0 && tok.rfind("cs:", 0) != 0) continue;
        std::string stats;
        {
            std::lock_guard<std::mutex> lk(g_drv_stats_mtx);
            auto it = g_drv_stats.find(tok);
            if (it == g_drv_stats.end() || it->second.empty() || !g_drv_stats_logged.insert(tok).second) continue;
            stats = it->second;
        }
        MLR_LOGI(kTag, "      driver stats %s: %s", tok.c_str(), stats.c_str());
    }
}
double g_ts_cat_ms[3]{};                               // render passes, compute, other (guarded by g_ts_mtx)
uint64_t g_ts_cat_n[3]{};

// Render-pass GPU time per first attachment (texture id + mip + size), whatever pipelines drew into it: shows what
// a render target costs when the game splits its work into many short passes (0.1.85, log 172512: ~35 passes per
// frame on one 1080p HDR target, each loading and storing it). Guarded by g_ts_mtx.
struct RtAgg {
    double sum_ms = 0.0;
    uint64_t passes = 0;
    uint64_t loads = 0;  // passes whose first attachment had MTLLoadActionLoad
    uint64_t draws = 0;
    uint32_t fmt = 0, n_color = 0;
    int ds = 0;
};
std::unordered_map<std::string, RtAgg> g_ts_rt;

// "render pass: [rt id=0x.. fmt=.. WxH mip=a/b layer=c/d load=L n=N ds=D] {d=.. v=..} ..." -> per-target row.
void note_render_target_time(const std::string& d, double ms) {
    const size_t b = d.find("[rt id=0x");
    if (b == std::string::npos) return;
    unsigned long long id = 0, load = 0;
    int fmt = 0, ds = 0;
    unsigned w = 0, h = 0, mip = 0, mips = 0, layer = 0, layers = 0, n = 0;
    if (std::sscanf(d.c_str() + b, "[rt id=0x%llx fmt=%d %ux%u mip=%u/%u layer=%u/%u load=%llu n=%u ds=%d]", &id, &fmt,
                    &w, &h, &mip, &mips, &layer, &layers, &load, &n, &ds) != 11) {
        return;
    }
    char key[96];
    std::snprintf(key, sizeof(key), "0x%llx %ux%u mip%u", id, w, h, mip);
    RtAgg& a = g_ts_rt[key];
    a.sum_ms += ms;
    a.passes += 1;
    if (load == 1) a.loads += 1;
    if (const size_t p = d.find("{d="); p != std::string::npos) {
        unsigned dr = 0;
        if (std::sscanf(d.c_str() + p, "{d=%u", &dr) == 1) a.draws += dr;
    }
    a.fmt = static_cast<uint32_t>(fmt);
    a.n_color = std::max(a.n_color, n);
    a.ds |= ds;
}

// Aggregation key of a breadcrumb description: render passes by attachment signature + first two pipelines,
// dispatches by kind + compute shader tag; `cat` = 0 render pass, 1 compute, 2 other.
std::string profile_unit_key(const std::string& d, int& cat) {
    auto token_end = [&](size_t p) {
        const size_t e = d.find(' ', p);
        return e == std::string::npos ? d.size() : e;
    };
    if (d.rfind("render pass", 0) == 0 || d.rfind("draw", 0) == 0) {
        cat = 0;
        const size_t rb = d.find(']');
        size_t p = rb == std::string::npos ? token_end(0) : rb + 1;
        std::string key = d.substr(0, p);
        for (int k = 0; k < 2 && p < d.size();) {
            while (p < d.size() && d[p] == ' ') ++p;
            if (p < d.size() && d[p] == '{') {  // "{d=.. v=..}" draw counts are not part of the key
                const size_t close = d.find('}', p);
                p = close == std::string::npos ? d.size() : close + 1;
                continue;
            }
            const size_t e = token_end(p);
            if (e > p) {
                key += " " + d.substr(p, e - p);
                ++k;
            }
            p = e;
        }
        return key;
    }
    if (d.rfind("dispatch", 0) == 0) {
        cat = 1;
        const size_t e1 = token_end(0);
        const size_t e2 = e1 < d.size() ? token_end(e1 + 1) : e1;
        std::string key = d.substr(0, e2);
        if (const size_t tg = d.find(" tg=", e2); tg != std::string::npos) {
            key += d.substr(tg, token_end(tg + 1) - tg);
        }
        return key;
    }
    cat = 2;
    if (d.rfind("accel ", 0) == 0) {  // "accel <kind> <level> id=..." (rt::accel_unit_locked): one row per kind
        const size_t e1 = token_end(6);
        return d.substr(0, e1 < d.size() ? token_end(e1 + 1) : e1);
    }
    return d.substr(0, std::min<size_t>(d.size(), 60));
}

void init_gpu_timestamps(VkDevice dev) {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(g_vk->physical_device(), &nq, qf.data());
    const uint32_t fam = g_vk->graphics_queue_family();
    const uint32_t bits = fam < nq ? qf[fam].timestampValidBits : 0;
    if (bits == 0 || props.limits.timestampPeriod <= 0.0f) {
        MLR_LOGW(kTag, "GPU timestamps unsupported on the graphics queue: no per-unit GPU timing");
        return;
    }
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qci.queryCount = kBcSlots;
    if (vkCreateQueryPool(dev, &qci, nullptr, &g_ts_pool) != VK_SUCCESS) {
        g_ts_pool = VK_NULL_HANDLE;
        return;
    }
    g_ts_period_ns = props.limits.timestampPeriod;
    g_ts_mask = bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
    MLR_LOGI(kTag, "GPU timestamps on: period %.3f ns, %u valid bits", g_ts_period_ns, bits);
}

// Completion thread, after the command buffer's fence signalled.
void gpu_timing_collect(uint64_t submit_seq) {
    if (g_ts_pool == VK_NULL_HANDLE || !g_vk) return;
    std::vector<uint32_t> seqs;
    {
        std::lock_guard lock(g_ts_mtx);
        auto it = g_ts_pending.find(submit_seq);
        if (it == g_ts_pending.end()) return;
        seqs = std::move(it->second);
        g_ts_pending.erase(it);
    }
    if (seqs.size() < 2) return;
    std::vector<uint64_t> ts(seqs.size(), 0);
    for (size_t i = 0; i < seqs.size();) {
        const uint32_t first_slot = seqs[i] % kBcSlots;
        size_t run = 1;
        while (i + run < seqs.size() && (seqs[i + run] % kBcSlots) == first_slot + run) ++run;
        uint64_t stack_raw[64];
        std::vector<uint64_t> heap_raw;
        uint64_t* raw = stack_raw;
        if (run * 2 > 64) {
            heap_raw.resize(run * 2, 0);
            raw = heap_raw.data();
        }
        if (vkGetQueryPoolResults(g_vk->device(), g_ts_pool, first_slot, static_cast<uint32_t>(run),
                                  run * 2 * sizeof(uint64_t), raw, 2 * sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) != VK_SUCCESS) {
            return;  // slot reused or not written: skip this command buffer
        }
        for (size_t k = 0; k < run; ++k) {
            if (raw[k * 2 + 1] == 0) return;
            ts[i + k] = raw[k * 2] & g_ts_mask;
        }
        i += run;
    }
    auto span_ms = [](uint64_t a, uint64_t b) {
        return b >= a ? static_cast<double>(b - a) * g_ts_period_ns * 1e-6 : 0.0;
    };
    const double cb_ms = span_ms(ts.front(), ts.back());
    // Sampled profiling: one frame in kProfileEvery carries timestamps; scale to an every-frame estimate.
    const double sample_scale = g_bc_forensic ? 1.0 : static_cast<double>(kProfileEvery);
    g_gpu_busy_ns_total.fetch_add(static_cast<uint64_t>(cb_ms * 1e6 * sample_scale), std::memory_order_relaxed);
    std::vector<std::pair<double, uint32_t>> units;
    units.reserve(seqs.size() - 1);
    for (size_t i = 1; i < seqs.size(); ++i) units.emplace_back(span_ms(ts[i - 1], ts[i]), seqs[i]);
    // Every unit's description, for the per-shader aggregate (profile_unit_key).
    std::vector<std::pair<double, std::string>> all;
    all.reserve(units.size());
    {
        std::lock_guard lock(g_trace_mtx);
        for (const auto& [ms, s] : units) all.emplace_back(ms, g_bc_desc[s % kBcSlots].substr(0, 240));
    }
    std::vector<std::pair<double, std::string>> named;
    {
        std::vector<size_t> order(all.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return all[a].first > all[b].first; });
        for (size_t i = 0; i < std::min<size_t>(6, order.size()); ++i) named.push_back(all[order[i]]);
    }
    std::lock_guard lock(g_ts_mtx);
    g_ts_window_gpu_ms += cb_ms;
    g_ts_window_max_cb_ms = std::max(g_ts_window_max_cb_ms, cb_ms);
    ++g_ts_window_cbs;
    for (const auto& [ms, desc] : all) {
        int cat = 2;
        const std::string key = profile_unit_key(desc, cat);
        ProfileAgg& a = g_ts_agg[key];
        a.sum_ms += ms;
        a.count += 1;
        if (const size_t b = desc.find("{d="); b != std::string::npos) {
            unsigned dr = 0;
            unsigned long long vt = 0;
            if (std::sscanf(desc.c_str() + b, "{d=%u v=%llu}", &dr, &vt) == 2) {
                a.draws += dr;
                a.verts += vt;
            }
        }
        if (ms >= a.max_ms) {
            a.max_ms = ms;
            a.example = desc;
        }
        g_ts_cat_ms[cat] += ms;
        g_ts_cat_n[cat] += 1;
        if (cat == 0) note_render_target_time(desc, ms);
    }
    for (auto& [ms, desc] : named) {
        auto it = std::find_if(g_ts_slowest.begin(), g_ts_slowest.end(),
                               [&](const SlowUnit& x) { return x.desc == desc; });
        if (it != g_ts_slowest.end()) {
            it->max_ms = std::max(it->max_ms, ms);
            it->sum_ms += ms;
            it->count += 1;
        } else if (g_ts_slowest.size() < 48 || ms > g_ts_slowest.back().max_ms) {
            if (g_ts_slowest.size() >= 48) g_ts_slowest.pop_back();
            g_ts_slowest.push_back({ms, ms, 1, std::move(desc)});
        }
    }
    std::sort(g_ts_slowest.begin(), g_ts_slowest.end(),
              [](const SlowUnit& a, const SlowUnit& b) { return a.max_ms > b.max_ms; });
}

// Frame-pacing log: GPU execution time of the window and its slowest units; resets the window.
void log_gpu_timing_window(double secs, uint64_t frames) {
    if (g_ts_pool == VK_NULL_HANDLE) return;
    std::vector<SlowUnit> top;
    std::unordered_map<std::string, ProfileAgg> agg;
    std::unordered_map<std::string, RtAgg> rt;
    double gpu_ms, max_cb, cat_ms[3];
    uint64_t cbs, cat_n[3];
    {
        std::lock_guard lock(g_ts_mtx);
        top.swap(g_ts_slowest);
        agg.swap(g_ts_agg);
        rt.swap(g_ts_rt);
        gpu_ms = g_ts_window_gpu_ms;
        max_cb = g_ts_window_max_cb_ms;
        cbs = g_ts_window_cbs;
        for (int i = 0; i < 3; ++i) {
            cat_ms[i] = g_ts_cat_ms[i];
            cat_n[i] = g_ts_cat_n[i];
            g_ts_cat_ms[i] = 0.0;
            g_ts_cat_n[i] = 0;
        }
        g_ts_window_gpu_ms = 0.0;
        g_ts_window_max_cb_ms = 0.0;
        g_ts_window_cbs = 0;
    }
    // Timed frames of the window: every frame in forensic mode, else one in kProfileEvery.
    const double sample = g_bc_forensic ? 1.0 : static_cast<double>(kProfileEvery);
    const double fdiv = std::max(1.0, static_cast<double>(frames) / sample);
    MLR_LOGI(kTag, "GPU timing %.1fs (%s): executing %.0f%% of the time (%.1f ms/frame over %llu timed cmdbufs, longest "
             "cmdbuf %.1f ms)",
             secs, g_bc_forensic ? "every frame, forensic breadcrumbs" : "sampled 1 frame in 8",
             secs > 0 ? 100.0 * gpu_ms * sample / (secs * 1000.0) : 0.0, gpu_ms / fdiv,
             static_cast<unsigned long long>(cbs), max_cb);
    MLR_LOGI(kTag, "GPU profile per frame: render passes %.2f ms (%.1f units) | compute %.2f ms (%.1f dispatches) | "
             "other %.2f ms (%.1f units)",
             cat_ms[0] / fdiv, static_cast<double>(cat_n[0]) / fdiv, cat_ms[1] / fdiv,
             static_cast<double>(cat_n[1]) / fdiv, cat_ms[2] / fdiv, static_cast<double>(cat_n[2]) / fdiv);
    std::vector<std::pair<std::string, ProfileAgg>> rows(agg.begin(), agg.end());
    std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second.sum_ms > b.second.sum_ms; });
    const double total = cat_ms[0] + cat_ms[1] + cat_ms[2];
    for (size_t i = 0; i < std::min<size_t>(16, rows.size()); ++i) {
        const ProfileAgg& a = rows[i].second;
        char dv[96] = "";
        if (a.draws) {
            std::snprintf(dv, sizeof(dv), " draws=%.0f verts=%.0fk/frame", static_cast<double>(a.draws) / fdiv,
                          static_cast<double>(a.verts) / fdiv / 1000.0);
        }
        MLR_LOGI(kTag, "  GPU top %2zu: %6.2f ms/frame (%4.1f%%) x%.1f/frame max %.2f ms%s: %s", i + 1, a.sum_ms / fdiv,
                 total > 0 ? 100.0 * a.sum_ms / total : 0.0, static_cast<double>(a.count) / fdiv, a.max_ms, dv,
                 rows[i].first.c_str());
        if (i < 8) log_driver_stats_for_key(rows[i].first);
        if (i < 6) dump_heavy_shaders(rows[i].first, a.sum_ms / fdiv);
        note_hot_pipelines(rows[i].first, a.sum_ms / fdiv);  // all 16 rows: save_hot_pipelines picks per category
    }
    save_hot_pipelines();
    if (!rt.empty()) {
        std::vector<std::pair<std::string, RtAgg>> rows_rt(rt.begin(), rt.end());
        std::sort(rows_rt.begin(), rows_rt.end(),
                  [](const auto& a, const auto& b) { return a.second.sum_ms > b.second.sum_ms; });
        const uint32_t null_fs = g_null_fs_pipelines.load(std::memory_order_relaxed);
        const std::string null_note =
            (g_gbuffer_null_fs || g_gbuffer_null_vs || g_gbuffer_raster_discard)
                ? (std::string(g_gbuffer_null_vs   ? " EXPERIMENT: null vertex + fragment shader in "
                               : g_gbuffer_null_fs ? " EXPERIMENT: null fragment shader in "
                                                   : " EXPERIMENT: rasterizer discard in ") +
                   std::to_string(null_fs) + " G-buffer pipelines")
                : "";
        MLR_LOGI(kTag, "GPU per render target (render passes by first attachment, %zu targets)%s:", rows_rt.size(),
                 null_note.c_str());
        for (size_t i = 0; i < std::min<size_t>(8, rows_rt.size()); ++i) {
            const RtAgg& a = rows_rt[i].second;
            MLR_LOGI(kTag, "  GPU rt %2zu: %6.2f ms/frame (%4.1f%% of render passes) %5.1f passes/frame, %5.1f load it, "
                     "%4.0f draws/frame (%4.1f us/draw): %s fmt=%u n=%u%s",
                     i + 1, a.sum_ms / fdiv, cat_ms[0] > 0 ? 100.0 * a.sum_ms / cat_ms[0] : 0.0,
                     static_cast<double>(a.passes) / fdiv, static_cast<double>(a.loads) / fdiv,
                     static_cast<double>(a.draws) / fdiv, a.draws ? 1000.0 * a.sum_ms / static_cast<double>(a.draws) : 0.0,
                     rows_rt[i].first.c_str(), a.fmt, a.n_color,
                     a.ds ? " +ds" : "");
        }
    }
    for (size_t i = 0; i < std::min<size_t>(3, top.size()); ++i) {
        const SlowUnit& u = top[i];
        MLR_LOGI(kTag, "  slow GPU unit %8.2f ms (avg %.2f ms/frame, x%u): %s",
                 u.max_ms, u.sum_ms / fdiv, u.count, u.desc.c_str());
        log_driver_stats_for_key(u.desc);
    }
}

// cb_commit, right after trace_submit(): the just-submitted command buffer's breadcrumbs become its
// timestamp list, read back by gpu_timing_collect() on completion.
void gpu_timing_note_submit(uint64_t submit_seq) {
    if (g_ts_pool == VK_NULL_HANDLE) return;
    std::vector<uint32_t> seqs;
    {
        std::lock_guard lock(g_trace_mtx);
        if (g_recent_submit_seq == 0) return;
        seqs = g_submit_bc[(g_recent_submit_seq - 1) % g_submit_bc.size()].seqs;
    }
    if (seqs.size() < 2) return;
    std::lock_guard lock(g_ts_mtx);
    g_ts_pending[submit_seq] = std::move(seqs);
}

// GPU address of the indirect arguments of a dispatchIndirect breadcrumb (0 = none), guarded by g_trace_mtx.
// Every MTLBuffer is host-mapped, so a hang dump can show the group counts the GPU actually read.
std::array<uint64_t, kBcSlots> g_bc_indirect_addr{};
std::string describe_indirect_args(uint64_t addr);  // defined with the buffer-range registry

// True when `cb` records breadcrumbs (callers skip building the description and the pre-breadcrumb barrier otherwise).
bool bc_wanted(const MlrMTLCommandBuffer* cb) {
    return g_breadcrumb_buf.buffer != VK_NULL_HANDLE && cb && cb->profiled &&
           (g_bc_forensic || g_ts_pool != VK_NULL_HANDLE);
}

// Caller holds g_vk_cmd_mtx. In forensic mode it has recorded a barrier ordering the previous work before TRANSFER
// (bc_barrier_needed()). `owner` is the MlrMTLCommandBuffer that `cmd` belongs to (the key trace_submit uses).
// `draws`: a render pass's per-draw breadcrumbs (taken; null for other units).
uint32_t breadcrumb(const void* owner, VkCommandBuffer cmd, std::string desc, uint64_t indirect_addr = 0,
                    std::vector<uint32_t>* draws = nullptr, std::vector<BcRes>* res = nullptr) {
    if (cmd == VK_NULL_HANDLE || !bc_wanted(static_cast<const MlrMTLCommandBuffer*>(owner))) return 0;
    uint32_t seq = g_bc_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    if (seq == 0) seq = g_bc_seq.fetch_add(1, std::memory_order_relaxed) + 1;  // 0 means "never written"
    {
        std::lock_guard lock(g_trace_mtx);
        g_bc_desc[seq % kBcSlots] = std::move(desc);
        g_bc_indirect_addr[seq % kBcSlots] = indirect_addr;
        g_cb_bc[owner].push_back(seq);
        if (draws) {
            g_bc_pass_draws[seq % kBcSlots] = std::move(*draws);
        } else if (g_draw_bc_on) {
            g_bc_pass_draws[seq % kBcSlots].clear();  // the slot's previous owner was another unit
        }
        if (g_bc_forensic) {
            if (res) {
                g_bc_res[seq % kBcSlots] = std::move(*res);
            } else {
                g_bc_res[seq % kBcSlots].clear();
            }
        }
    }
    if (g_bc_forensic) {
        g_bc_land_ns[seq % kBcSlots].store(0, std::memory_order_relaxed);
        vkCmdFillBuffer(cmd, g_breadcrumb_buf.buffer, static_cast<VkDeviceSize>(seq % kBcSlots) * 4, 4, seq);
    }
    if (g_ts_pool != VK_NULL_HANDLE) {
        vkCmdResetQueryPool(cmd, g_ts_pool, seq % kBcSlots, 1);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts_pool, seq % kBcSlots);
    }
    return seq;
}

// Splits a breadcrumb description into its pipeline tags: "cs:<hash12>[(stub)]" or
// "vs:<hash12>[(stub)]+fs:<hash12>[(stub)]" (trace_fn_tag format; "-" for a missing stage).
std::vector<std::string> breadcrumb_shader_tokens(const std::string& d) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < d.size()) {
        size_t end = d.find(' ', pos);
        if (end == std::string::npos) end = d.size();
        const std::string tok = d.substr(pos, end - pos);
        if (tok.rfind("cs:", 0) == 0 || tok.rfind("vs:", 0) == 0) out.push_back(tok);
        pos = end + 1;
    }
    return out;
}

// One stage tag "<st>:<hash12>" if the token names a real (non-stub) shader of that stage, else "".
std::string breadcrumb_stage_tag(const std::string& tok, const char* stage) {
    const size_t p = tok.find(stage);
    if (p == std::string::npos || tok.size() < p + 15) return {};
    if (tok.compare(p + 15, 6, "(stub)") == 0) return {};
    return tok.substr(p, 15);
}

// Set once a suspect was picked while the GPU was still stuck (5 s watchdog). The DEVICE_LOST dump that usually
// follows seconds later sees a window of newer submissions that never started and must not blame those.
std::atomic<bool> g_bc_hang_dumped{false};

// Per-draw breadcrumbs of the suspect render pass `pass_seq` (caller holds g_trace_mtx): which draw did not finish,
// and the buffers that draw and the next one were given.
void dump_pass_draws(uint32_t pass_seq) {
    if (g_draw_bc_record_only && g_draw_bc_info) {
        // Mali: no GPU marker, so no "first unfinished draw"; list how many draws the pass had and its distinct draw
        // descriptions (pipelines), so name_draws_holding's results can be matched to this pass.
        const std::vector<uint32_t>& draws = g_bc_pass_draws[pass_seq % kBcSlots];
        MLR_LOGE("MLR_MTL", "  per-draw records of #%u (CPU only, no GPU marker on this driver): %zu draws", pass_seq,
                 draws.size());
        std::lock_guard dlock(g_draw_bc_mtx);
        std::vector<std::string> seen;
        for (size_t k = 0; k < draws.size() && seen.size() < 24; ++k) {
            const DrawBcInfo& in = (*g_draw_bc_info)[draws[k] % kDrawBcSlots];
            const std::string key = in.desc.substr(0, in.desc.find(" count="));
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            MLR_LOGE("MLR_MTL", "    draw %zu (#%u): %s", k + 1, draws[k], in.desc.c_str());
        }
        return;
    }
    if (!g_draw_bc_on || !g_draw_bc_buf.mapped || !g_draw_bc_info) return;
    const std::vector<uint32_t>& draws = g_bc_pass_draws[pass_seq % kBcSlots];
    if (draws.empty()) {
        MLR_LOGE("MLR_MTL", "  per-draw breadcrumbs: none recorded for #%u", pass_seq);
        return;
    }
    const auto* slots = static_cast<const uint32_t*>(g_draw_bc_buf.mapped);
    const uint32_t issued = g_draw_bc_seq.load(std::memory_order_relaxed);
    auto landed = [&](uint32_t s) {
        return issued - s >= kDrawBcSlots || __atomic_load_n(&slots[s % kDrawBcSlots], __ATOMIC_ACQUIRE) == s;
    };
    size_t done = 0, first_open = draws.size();
    for (size_t k = 0; k < draws.size(); ++k) {
        if (landed(draws[k])) {
            ++done;
        } else if (first_open == draws.size()) {
            first_open = k;
        }
    }
    MLR_LOGE("MLR_MTL", "  per-draw breadcrumbs of #%u: %zu draws, %zu finished", pass_seq, draws.size(), done);
    if (first_open == draws.size()) {
        MLR_LOGE("MLR_MTL", "  every draw of the pass finished: the fault is in the end of the pass (attachment store, "
                 "layout change) or in work overlapping it");
        return;
    }
    // The unfinished draw's shaders go to the dump folder (a pass with several pipelines is never blamed as a whole, so
    // dump_blamed_shader did not run for it and the report had only their tags).
    std::string sus_desc;
    {
        std::lock_guard dlock(g_draw_bc_mtx);
        sus_desc = (*g_draw_bc_info)[draws[first_open] % kDrawBcSlots].desc;
    }
    for (const std::string& tok : breadcrumb_shader_tokens(sus_desc)) {
        for (const char* stage : {"vs:", "fs:"}) {
            const std::string tag = breadcrumb_stage_tag(tok, stage);
            if (!tag.empty()) dump_shader_by_tag(tag, "first unfinished draw at a GPU fault");
        }
    }
    std::lock_guard dlock(g_draw_bc_mtx);
    const size_t from = first_open > 3 ? first_open - 3 : 0;
    const size_t to = std::min(draws.size(), first_open + 4);
    for (size_t k = from; k < to; ++k) {
        const uint32_t s = draws[k];
        const DrawBcInfo& in = (*g_draw_bc_info)[s % kDrawBcSlots];
        MLR_LOGE("MLR_MTL", "  %s draw %zu of %zu (#%u, frame %llu): %s",
                 k == first_open ? "FIRST UNFINISHED" : (landed(s) ? "finished        " : "not finished    "), k + 1,
                 draws.size(), s, static_cast<unsigned long long>(in.frame), in.desc.c_str());
        // Indirect draws: the counts are in GPU memory. What is there now may be a later frame's if the game reuses the
        // buffer and the GPU went on past the fault (the line below the list says so); the same draw of the next frame
        // differs little.
        uint64_t ib_off = in.ib_off, ib_count = in.ib_count;
        int64_t base_vertex = in.base_vertex;
        if (in.indirect) {
            uint32_t a[5] = {};
            std::string label;
            const bool indexed = in.ib_type_bytes != 0;
            if (!read_indirect_draw_args(in.indirect, indexed ? 5 : 4, a, &label)) {
                MLR_LOGE("MLR_MTL", "      indirect arguments at 0x%llx: not readable",
                         static_cast<unsigned long long>(in.indirect));
            } else if (indexed) {
                MLR_LOGE("MLR_MTL", "      indirect arguments at 0x%llx (%s): %u indices x %u instances, first index %u, "
                         "base vertex %d, first instance %u", static_cast<unsigned long long>(in.indirect), label.c_str(),
                         a[0], a[1], a[2], static_cast<int32_t>(a[3]), a[4]);
                ib_off += static_cast<uint64_t>(a[2]) * in.ib_type_bytes;
                ib_count = a[0];
                base_vertex = static_cast<int32_t>(a[3]);
            } else {
                MLR_LOGE("MLR_MTL", "      indirect arguments at 0x%llx (%s): %u vertices x %u instances, first vertex %u, "
                         "first instance %u", static_cast<unsigned long long>(in.indirect), label.c_str(), a[0], a[1], a[2],
                         a[3]);
            }
        }
        if (k < first_open || k > first_open + 1) continue;  // buffers: the first unfinished draw and the one after it
        if (in.ib_type_bytes) {
            MLR_LOGE("MLR_MTL", "      index buffer: %s",
                     describe_index_range(in.ib_base, ib_off, ib_count, in.ib_type_bytes, base_vertex).c_str());
        }
        for (const DrawBcBuf& b : in.bufs) {
            MLR_LOGE("MLR_MTL", "      %s buffer(%u): %s", b.stage ? "fragment" : "vertex", b.slot,
                     describe_draw_buffer(b.base, b.addr).c_str());
        }
    }
}

// DEVICE_LOST, after the fault-pointer scan (scan_buffers_for_fault_pointers): `hit` is the GPU address of a qword in
// game memory that holds the faulting pointer. Names the newest recorded draws (per-draw records: VK_AMD_buffer_marker
// drivers or g_draw_bc_record_only on Mali) whose bound vertex / fragment buffer covered `hit` within kWindow bytes from
// the address the shader got: the shader of such a draw read that buffer, and `+offset` is the field it read the
// pointer from (an argument buffer slot). Argument-buffer rings are reused, so only the newest users can have read the
// value that is there now. Caller holds no lock (takes g_draw_bc_mtx).
void name_draws_holding(uint64_t hit) {
    if (!g_draw_bc_info) return;
    constexpr uint64_t kWindow = 0x1000;
    struct Match {
        uint32_t seq;
        uint8_t stage, slot;
        uint64_t off;
    };
    std::vector<Match> m;
    std::lock_guard dlock(g_draw_bc_mtx);
    const uint32_t issued = g_draw_bc_seq.load(std::memory_order_relaxed);
    for (uint32_t k = 0; k < kDrawBcSlots && k < issued; ++k) {
        const uint32_t s = issued - k;  // newest first
        const DrawBcInfo& in = (*g_draw_bc_info)[s % kDrawBcSlots];
        for (const DrawBcBuf& b : in.bufs) {
            if (b.addr && hit >= b.addr && hit - b.addr < kWindow) m.push_back({s, b.stage, b.slot, hit - b.addr});
        }
        if (m.size() >= 4) break;
    }
    if (m.empty()) {
        MLR_LOGE("MLR_MTL", "    0x%llx: no recorded draw (last %u) was given a buffer covering it",
                 static_cast<unsigned long long>(hit), std::min(issued, kDrawBcSlots));
        return;
    }
    for (const Match& x : m) {
        const DrawBcInfo& in = (*g_draw_bc_info)[x.seq % kDrawBcSlots];
        MLR_LOGE("MLR_MTL", "    0x%llx = %s buffer(%u) +0x%llx of draw #%u (frame %llu, %u draws before the newest): %s",
                 static_cast<unsigned long long>(hit), x.stage ? "fragment" : "vertex", x.slot,
                 static_cast<unsigned long long>(x.off), x.seq, static_cast<unsigned long long>(in.frame),
                 issued - x.seq, in.desc.c_str());
    }
}

// The resources unit `s` was given (caller holds g_trace_mtx), checked against the live / freed buffer registry. Texture
// buffers are always listed; buffer slots only when they are not plainly live (the shader may not read every bound
// slot: a stale binding to a freed buffer is harmless when the shader does not read it). True = a texture buffer of
// the unit lies outside every live buffer or runs past the end of its buffer.
bool dump_unit_resources(uint32_t s) {
    const std::vector<BcRes>& rs = g_bc_res[s % kBcSlots];
    if (rs.empty()) return false;
    auto bad_text = [](const std::string& d) {
        return d.find("NOT IN ANY LIVE BUFFER") != std::string::npos || d.find("PAST THE END") != std::string::npos;
    };
    bool bad = false;
    size_t live_bufs = 0;
    for (const BcRes& r : rs) {
        if (r.kind == 't') {
            if (!r.base) {
                MLR_LOGE("MLR_MTL", "    texture(%u) id=0x%x: texture buffer without a table entry (released? reads 0, "
                         "writes dropped)", r.idx, r.tex_id);
                continue;
            }
            const uint64_t bytes = static_cast<uint64_t>(r.elems) * r.bpp;
            const std::string first = describe_draw_buffer(r.base, r.base);
            const std::string last = bytes ? describe_draw_buffer(r.base, r.base + bytes - 1) : std::string("(0 elements)");
            const bool b = bad_text(first) || bad_text(last);
            bad = bad || b;
            MLR_LOGE("MLR_MTL", "    texture(%u) id=0x%x texture buffer %u x %u B%s: first byte %s; last byte %s", r.idx,
                     r.tex_id, r.elems, r.bpp, b ? " -> OUTSIDE LIVE MEMORY" : "", first.c_str(), last.c_str());
            continue;
        }
        const std::string d = describe_draw_buffer(r.base, r.addr);
        if (!bad_text(d)) {
            ++live_bufs;
            continue;
        }
        // Not counted in the result: nothing here says the shader reads this slot.
        MLR_LOGE("MLR_MTL", "    buffer(%u) %s (bound; the shader may not read this slot)", r.idx, d.c_str());
    }
    MLR_LOGE("MLR_MTL", "    + %zu bound buffers inside live buffers", live_bufs);
    return bad;
}

void dump_breadcrumbs(bool from_hang_watchdog = false) {
    if (!g_breadcrumb_buf.mapped) return;
    if (!g_bc_forensic) {
        // Since the 2026-12-08 clean-up nothing turns them on by itself after a crash (0.2.22 and older left a marker
        // for one forensic run): only the launcher's switch does.
        MLR_LOGW(kTag, "GPU breadcrumbs are off: no faulting-unit report, and starting again does not turn them on. "
                       "Turn on the launcher's Debug -> \"GPU breadcrumbs\" and reproduce.");
        return;
    }
    bc_sample_landings(true);
    const auto* slots = static_cast<const uint32_t*>(g_breadcrumb_buf.mapped);
    const uint32_t issued = g_bc_seq.load(std::memory_order_relaxed);
    // A slot is reused kBcSlots breadcrumbs later; anything that old is treated as completed.
    auto landed = [&](uint32_t s) {
        return issued - s >= kBcSlots || __atomic_load_n(&slots[s % kBcSlots], __ATOMIC_ACQUIRE) == s;
    };
    std::lock_guard lock(g_trace_mtx);
    const uint64_t total = g_recent_submit_seq;
    const uint64_t n = std::min<uint64_t>(total, g_submit_bc.size());
    const SubmittedBreadcrumbs* sus_sb = nullptr;
    size_t sus_idx = 0;
    uint64_t complete_cbs = 0, untouched_cbs = 0, partial_cbs = 0;
    for (uint64_t i = total - n; i < total; ++i) {
        const SubmittedBreadcrumbs& sb = g_submit_bc[i % g_submit_bc.size()];
        if (sb.seqs.empty()) continue;
        size_t done = 0, first_open = sb.seqs.size();
        for (size_t k = 0; k < sb.seqs.size(); ++k) {
            if (landed(sb.seqs[k])) {
                ++done;
            } else if (first_open == sb.seqs.size()) {
                first_open = k;
            }
        }
        if (done == sb.seqs.size()) {
            ++complete_cbs;
        } else if (done == 0) {
            ++untouched_cbs;
        } else {
            ++partial_cbs;
        }
        if (!sus_sb && first_open < sb.seqs.size()) {
            sus_sb = &sb;
            sus_idx = first_open;
        }
    }
    MLR_LOGE("MLR_MTL", "GPU breadcrumbs%s (%u recorded): of the last %llu submitted command buffers with breadcrumbs, "
             "%llu completed, %llu partially, %llu not started", from_hang_watchdog ? " [GPU stuck for 5 s]" : "", issued,
             static_cast<unsigned long long>(n), static_cast<unsigned long long>(complete_cbs),
             static_cast<unsigned long long>(partial_cbs), static_cast<unsigned long long>(untouched_cbs));
    // Nothing in the window started: the stuck work was submitted before it (the queue executes in order), so
    // the first unit of the window is not the culprit.
    const bool window_untouched = complete_cbs == 0 && partial_cbs == 0;
    if (!sus_sb) {
        MLR_LOGE("MLR_MTL", "  every breadcrumb of the last %llu submissions landed: the fault is in work without "
                 "breadcrumbs (blit/copy/present) or in an older submission", static_cast<unsigned long long>(n));
        return;
    }
    const auto& seqs = sus_sb->seqs;
    MLR_LOGE("MLR_MTL", "  first unfinished work is in command buffer #%llu (frame %llu), unit %zu of %zu:",
             static_cast<unsigned long long>(sus_sb->submit_no), static_cast<unsigned long long>(sus_sb->frame),
             sus_idx + 1, seqs.size());
    const size_t from = sus_idx > 2 ? sus_idx - 2 : 0;
    const size_t to = std::min(seqs.size(), sus_idx + 6);
    for (size_t k = from; k < to; ++k) {
        const uint32_t s = seqs[k];
        const uint64_t ia = g_bc_indirect_addr[s % kBcSlots];
        MLR_LOGE("MLR_MTL", "  %s #%u: %s%s", k == sus_idx ? "SUSPECT  " : (landed(s) ? "completed" : "pending  "), s,
                 g_bc_desc[s % kBcSlots].c_str(), ia ? (" " + describe_indirect_args(ia)).c_str() : "");
    }
    if (g_bc_desc[seqs[sus_idx] % kBcSlots].rfind("render pass", 0) == 0) {
        dump_pass_draws(seqs[sus_idx]);
    } else if (g_draw_bc_on && sus_idx + 1 < seqs.size() &&
               g_bc_desc[seqs[sus_idx + 1] % kBcSlots].rfind("render pass", 0) == 0) {
        dump_pass_draws(seqs[sus_idx + 1]);  // a pass right after an unfinished non-draw unit
    }

    // Timing (bc_sample_landings): when the GPU reached the suspect, how long it stayed there, and where the time of
    // the window went. Only breadcrumbs younger than kBcSlots have their own landing time.
    const int64_t now = mono_now_ns();
    auto land_ns = [&](uint32_t s) -> int64_t {
        if (issued - s >= kBcSlots || !landed(s)) return 0;
        return g_bc_land_ns[s % kBcSlots].load(std::memory_order_relaxed);
    };
    int64_t pred_land = 0, after_first = 0;
    uint32_t after_landed = 0, timed = 0;
    struct Step {
        int64_t ns = 0;
        uint32_t seq = 0;
    };
    std::array<Step, 5> slow{};
    {
        int64_t prev = 0;
        bool past = false;
        for (uint64_t i = total - n; i < total; ++i) {
            const SubmittedBreadcrumbs& sb = g_submit_bc[i % g_submit_bc.size()];
            for (size_t k = 0; k < sb.seqs.size(); ++k) {
                if (&sb == sus_sb && k == sus_idx) {
                    past = true;
                    continue;
                }
                const int64_t t = land_ns(sb.seqs[k]);
                if (t == 0) continue;
                ++timed;
                if (!past) {
                    pred_land = std::max(pred_land, t);
                } else {
                    ++after_landed;
                    if (after_first == 0 || t < after_first) after_first = t;
                }
                // GPU time of this step: from the later of the previous landing and its command buffer's commit.
                const int64_t from = std::max(prev, sb.submit_ns);
                if (prev != 0 && t > from) {
                    Step st{t - from, sb.seqs[k]};
                    for (Step& x : slow) {
                        if (st.ns > x.ns) std::swap(st, x);
                    }
                }
                prev = std::max(prev, t);
            }
        }
    }
    // -1 = unknown (no landing time seen before the suspect).
    int64_t stuck_ns = -1;
    if (pred_land != 0) {
        const int64_t start = std::max(pred_land, sus_sb->submit_ns);
        stuck_ns = (after_first != 0 ? after_first : now) - start;
        MLR_LOGE("MLR_MTL", "  timing (host samples, ~0.1 s resolution, %u timed units): the GPU reached the suspect "
                 "%.0f ms before this dump and %s %.0f ms on it%s", timed, static_cast<double>(now - start) * 1e-6,
                 after_first != 0 ? "left its command buffer after" : "has been", static_cast<double>(stuck_ns) * 1e-6,
                 after_first != 0 ? " (later units landed: the driver dropped the rest of that command buffer)" : "");
        if (after_landed != 0) {
            MLR_LOGE("MLR_MTL", "  %u units queued after the suspect landed: the GPU went on past it", after_landed);
        }
        for (const Step& st : slow) {
            if (st.ns < 50'000'000) continue;
            MLR_LOGE("MLR_MTL", "  slow step %.0f ms: #%u %s", static_cast<double>(st.ns) * 1e-6, st.seq,
                     g_bc_desc[st.seq % kBcSlots].c_str());
        }
    } else {
        MLR_LOGE("MLR_MTL", "  timing: no landing time recorded before the suspect (%u timed units)", timed);
    }
    MLR_LOGE("MLR_MTL", "  resources of the suspect #%u:", seqs[sus_idx]);
    const bool sus_data_bad = dump_unit_resources(seqs[sus_idx]);

    if (window_untouched) {
        MLR_LOGE("MLR_MTL", "  none of these %llu command buffers started: the stuck work is older than the breadcrumb "
                 "window%s; nothing auto-disabled", static_cast<unsigned long long>(n),
                 g_bc_hang_dumped.load() ? " (see the [GPU stuck for 5 s] dump above)" : "");
        return;
    }
    if (!from_hang_watchdog && g_bc_hang_dumped.load()) {
        MLR_LOGE("MLR_MTL", "  a suspect was already picked while the GPU was stuck (dump above): nothing auto-disabled");
        return;
    }
    if (from_hang_watchdog) g_bc_hang_dumped.store(true);

    // Pick the culprit to disable on the next launch. Work that binds no shader (a clear-only render pass)
    // cannot fault by itself: the GPU overlaps consecutive passes, so blame the next unfinished unit of the
    // same command buffer that does run shaders.
    // Acceleration-structure work ("accel ...", rt::accel_unit_locked) is the exception: the driver builds, refits and
    // copies structures with compute shaders of its own, and that is where DD-Turnip v1.0.0 lost the device
    // (docs/workarounds.md, section 23). A stub of the game's next shader would not help and would break its picture.
    size_t pick = seqs.size();
    std::vector<std::string> toks;
    for (size_t k = sus_idx; k < seqs.size() && k < sus_idx + 8; ++k) {
        if (k != sus_idx && landed(seqs[k])) continue;
        if (g_bc_desc[seqs[k] % kBcSlots].rfind("accel ", 0) == 0) {
            MLR_LOGE("MLR_MTL", "  #%u is the driver's own acceleration-structure work: no game shader to blame, "
                     "nothing auto-disabled", seqs[k]);
            return;
        }
        toks = breadcrumb_shader_tokens(g_bc_desc[seqs[k] % kBcSlots]);
        if (!toks.empty()) {
            pick = k;
            break;
        }
    }
    if (pick == seqs.size()) {
        MLR_LOGE("MLR_MTL", "  no shader-running work near the suspect: nothing auto-disabled");
        return;
    }
    const std::string& d = g_bc_desc[seqs[pick] % kBcSlots];
    if (pick != sus_idx) {
        MLR_LOGE("MLR_MTL", "  suspect #%u runs no shaders; blaming the next unfinished unit #%u instead", seqs[sus_idx],
                 seqs[pick]);
    }
    // A dispatch names exactly one shader. A render pass is only auto-disabled when it binds one PSO:
    // its fragment shader first, its vertex shader if the fragment shader is already a stub.
    std::string tag;
    if (toks.size() != 1) {
        MLR_LOGE("MLR_MTL", "  #%u binds %zu pipelines: not auto-disabled (see the tags above)", seqs[pick], toks.size());
        return;
    }
    if (d.rfind("dispatch", 0) == 0) {
        tag = breadcrumb_stage_tag(toks[0], "cs:");
    } else {
        tag = breadcrumb_stage_tag(toks[0], "fs:");
        if (tag.empty()) tag = breadcrumb_stage_tag(toks[0], "vs:");
    }
    if (tag.empty()) {
        MLR_LOGE("MLR_MTL", "  #%u already runs only stubs: nothing left to disable", seqs[pick]);
        return;
    }
    dump_blamed_shader(tag);  // its AIR / SPIR-V: the evidence for finding why it faulted
    bool data_bad = sus_data_bad;
    if (pick != sus_idx) {
        MLR_LOGE("MLR_MTL", "  resources of #%u:", seqs[pick]);
        data_bad = dump_unit_resources(seqs[pick]) || data_bad;
    }
    // No strike (2026-12-07, Frostpunk 2 0.1.97: four innocent one-line dispatches were struck, one became a stub):
    //  * the GPU stayed on the suspect less than kMinStuckNs (until the dump, or until later units landed because the
    //    driver dropped the rest of the command buffer): kgsl's ~2 s hangcheck cannot have been spent on it; the time
    //    went into the slow steps listed above;
    //  * a texture buffer it was given lies outside live memory: the data is wrong (a write into freed memory stalls
    //    the GPU on fault), not the shader -- a stub would hide the bug.
    constexpr int64_t kMinStuckNs = 1'000'000'000;
    if (stuck_ns >= 0 && stuck_ns < kMinStuckNs) {
        MLR_LOGW(kTag, "Shader %s NOT blamed: the GPU was on it for only %.0f ms (a hang of the shader itself keeps "
                 "it there until the ~2 s hangcheck); see the slow steps above", tag.c_str(),
                 static_cast<double>(stuck_ns) * 1e-6);
        return;
    }
    if (data_bad) {
        MLR_LOGW(kTag, "Shader %s NOT blamed: a texture buffer it was given lies outside live memory (see above): "
                 "suspected use after free / stale texture-buffer table entry", tag.c_str());
        return;
    }
    const uint32_t strikes = record_gpu_fault_shader(tag, "breadcrumb #" + std::to_string(seqs[pick]) + ": " + d);
    g_fault_blame_strikes = strikes;
    if (strikes >= kGpuFaultStrikes) {
        MLR_LOGE("MLR_MTL", "Shader %s blamed for GPU fault #%u with this driver: it runs as a STUB from the next "
                 "launch, the picture will be incomplete (list: shader_cache/v<N>/gpu_faults.txt, kept across "
                 "versions; the launcher resets it)", tag.c_str(), strikes);
    } else if (strikes != 0) {
        MLR_LOGE("MLR_MTL", "Shader %s blamed for GPU fault #%u with this driver: it still runs for real on the next "
                 "launch, a stub after %u (list: shader_cache/v<N>/gpu_faults.txt)", tag.c_str(), strikes,
                 kGpuFaultStrikes);
    }
}

void dump_recent_submits() {
    std::lock_guard lock(g_trace_mtx);
    const size_t n = std::min<uint64_t>(g_recent_submit_seq, g_recent_submits.size());
    MLR_LOGE("MLR_MTL", "Last %zu submitted command buffers before the failure (oldest first):", n);
    for (uint64_t i = g_recent_submit_seq - n; i < g_recent_submit_seq; ++i) {
        const std::string& s = g_recent_submits[i % g_recent_submits.size()];
        for (size_t off = 0; off < s.size(); off += 1800) {
            MLR_LOGE("MLR_MTL", "  %s%s", off ? "... " : "", s.substr(off, 1800).c_str());
        }
    }
}
