// metal_runtime.cpp, part: Recording guards and shared runtime state.
// sync_test (marker machlator_sync_test), RecGuard / RecOrExclusive / HeldExclusively, image layout tracking,
// resource query and render pass statistics, RetireTicket, pipelines in flight (crash report), device thermal
// state, hot pipeline files, the null-page guard buffer, the texture buffer table, 53f4 slot diagnostics, push
// constants, buffer ranges and fault address lookup, dynamic state entry points, pipeline cache saving, image
// view helpers.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

extern std::atomic<uint64_t> g_stat_cmd_pools_created;  // command pools of recording targets (defined with them)

// Recording into one target (see RecordingLock): g_vk_cmd_mtx shared, then the target's own lock. Functions named
// *_locked that only touch `rec`, its encoder and read-only globals may run under it.
// DIAGNOSTIC (marker machlator_sync_test, docs/optimization-audit-4.md P6, idle black silhouettes): the 0.1.186
// frame probe showed that a frame with a full barrier around every sampled image renders clean while the frames
// around it show the silhouettes, and a single CPU core makes them rarer. Both experiments are off by default:
//  - "barriers": a full barrier (all commands, all memory) before and after every render pass, before every dispatch
//    and before every blit copy. If the silhouettes go, a GPU hazard between passes is missing a barrier.
//  - "serial": all recording into command buffers (everything under RecGuard) is serialized by one global lock
//    instead of running per command buffer in parallel. If the silhouettes go, shared runtime state is raced.
// 0.1.191 run (log 231431, Turnip): "barriers" cured them (4 min idle clean, no fps loss). From 0.1.194 the words
// pick the sites one by one: "rpbegin", "rpend", "dispatch", "blit" ("barriers" = all four), and "depgap" adds at
// every render pass start only what its external dependency (deps[0] in the render pass cache) lacks: writes of the
// vertex shader as a source, and indirect arguments / vertex and index buffers as destinations.
namespace sync_test {
enum Site : uint32_t { kRpBegin = 1, kRpEnd = 2, kDispatch = 4, kBlit = 8, kAllSites = 15, kDepGap = 16 };
std::atomic<uint32_t> g_sites{0};
std::atomic<bool> g_serial{false};
std::recursive_mutex g_serial_mtx;  // taken before g_vk_cmd_mtx, never after it
std::atomic<uint64_t> g_full_barriers{0};

void full_barrier(VkCommandBuffer cmd, Site site) {
    const uint32_t sites = g_sites.load(std::memory_order_relaxed);
    if (cmd == VK_NULL_HANDLE) return;
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    if ((sites & site) != 0) {
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        g_full_barriers.fetch_add(1, std::memory_order_relaxed);
    } else if (site == kRpBegin && (sites & kDepGap) != 0) {
        mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT |
                           VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT |
                           VK_ACCESS_INDEX_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT |
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                                 VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                             VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_INPUT_BIT |
                                 VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
        g_full_barriers.fetch_add(1, std::memory_order_relaxed);
    }
}

std::string sites_text(uint32_t sites) {
    std::string s;
    const char* names[] = {"render pass start", "render pass end", "dispatch", "blit copy", "deps[0] gap at pass start"};
    for (uint32_t i = 0; i < 5; ++i) {
        if ((sites & (1u << i)) == 0) continue;
        if (!s.empty()) s += ", ";
        s += names[i];
    }
    return s;
}
}  // namespace sync_test

// The command buffers released objects wait for (RetireTicket below): each counts from the first thing recorded into it.
extern std::atomic<uint64_t> g_present_count;
extern OpenCmdBufs g_open_cbs;
inline void note_recording(MlrMTLCommandBuffer* rec) {
    g_open_cbs.touch(rec->open, g_present_count.load(std::memory_order_relaxed));
}

// For the thread-safety analysis RecGuard holds g_vk_cmd_mtx shared (the target's rec_mtx is not modelled, see
// RecordingLock); the bodies are not analysed (the sync-test lock is conditional).
class MLR_SCOPED_CAPABILITY RecGuard {
public:
    explicit RecGuard(MlrMTLCommandBuffer* rec) MLR_ACQUIRE_SHARED(g_vk_cmd_mtx) MLR_NO_THREAD_SAFETY_ANALYSIS
        : rec_(rec), serial_(sync_test::g_serial.load(std::memory_order_relaxed)) {
        if (serial_) sync_test::g_serial_mtx.lock();
        g_vk_cmd_mtx.lock_shared();
        rec_->rec_mtx.lock();
        note_recording(rec_);
    }
    ~RecGuard() MLR_RELEASE() MLR_NO_THREAD_SAFETY_ANALYSIS {
        rec_->rec_mtx.unlock();
        g_vk_cmd_mtx.unlock_shared();
        if (serial_) sync_test::g_serial_mtx.unlock();
    }
    RecGuard(const RecGuard&) = delete;
    RecGuard& operator=(const RecGuard&) = delete;

private:
    MlrMTLCommandBuffer* rec_;
    bool serial_;
};

// Recording into `rec` either in recording mode (exactly RecGuard) or, when `exclusive`, with g_vk_cmd_mtx held
// exclusively and nothing else (as every exclusive site did before; ExSite `site` is counted). Used where a site is
// exclusive only in some cases (frame probe, swapchain images, MetalDebugOptions::legacy_recording_lock). For the
// analysis it is the shared mode, the weaker of the two: code under it may only do what recording mode allows.
class MLR_SCOPED_CAPABILITY RecOrExclusive {
public:
    RecOrExclusive(MlrMTLCommandBuffer* rec, bool exclusive, ExSite site) MLR_ACQUIRE_SHARED(g_vk_cmd_mtx)
        MLR_NO_THREAD_SAFETY_ANALYSIS : rec_(rec), exclusive_(exclusive), serial_(false) {
        if (exclusive_) {
            g_vk_cmd_mtx.lock(site);
            note_recording(rec_);
            return;
        }
        serial_ = sync_test::g_serial.load(std::memory_order_relaxed);
        if (serial_) sync_test::g_serial_mtx.lock();
        g_vk_cmd_mtx.lock_shared();
        rec_->rec_mtx.lock();
        note_recording(rec_);
    }
    ~RecOrExclusive() MLR_RELEASE() MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (exclusive_) {
            g_vk_cmd_mtx.unlock();
            return;
        }
        rec_->rec_mtx.unlock();
        g_vk_cmd_mtx.unlock_shared();
        if (serial_) sync_test::g_serial_mtx.unlock();
    }
    bool exclusive() const { return exclusive_; }
    RecOrExclusive(const RecOrExclusive&) = delete;
    RecOrExclusive& operator=(const RecOrExclusive&) = delete;

private:
    MlrMTLCommandBuffer* rec_;
    bool exclusive_;
    bool serial_;
};

// A block inside a RecOrExclusive that is in exclusive mode (checked at run time): tells the analysis that
// g_vk_cmd_mtx is held exclusively for this scope. Nothing is locked or unlocked; the destructor returns the analysis'
// view to shared (the mode RecOrExclusive is analysed in).
class MLR_SCOPED_CAPABILITY HeldExclusively {
public:
    explicit HeldExclusively(const RecOrExclusive& l) MLR_RELEASE_SHARED(g_vk_cmd_mtx) MLR_ACQUIRE(g_vk_cmd_mtx)
        MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (!l.exclusive()) {
            MLR_LOGE(kTag, "HeldExclusively inside a RecOrExclusive in recording mode (thread %d): lock misuse",
                     static_cast<int>(gettid()));
            std::abort();
        }
    }
    ~HeldExclusively() MLR_RELEASE() MLR_NO_THREAD_SAFETY_ANALYSIS {}
    HeldExclusively(const HeldExclusively&) = delete;
    HeldExclusively& operator=(const HeldExclusively&) = delete;
};

// Blit encoder copies, buffer -> texture uploads and mipmap generation record in recording mode since 2026-11-30
// (docs/runtime-audit.md, step 2.1; up to 0.1.214 each took g_vk_cmd_mtx exclusively). What they touch besides their
// own command buffer is safe there: the statistics are atomics or per thread, the barrier helpers only record, and an
// image's tracked layout is read and set atomically (layout_now / set_layout). Why the tracked layout stays right with
// several recorders at once: in recording mode it is only ever set to the image's home layout (render pass end, every
// blit, upload runs, MetalFX), and each of these sites returns the image to its home layout inside the same command
// buffer before anything else of that command buffer runs (an upload run is closed by the next non-upload command,
// endEncoding or commit). So between command buffers a texture is always in the layout every recorder reads, whatever
// order the command buffers are submitted in. Exclusive still: a swapchain image (its layout and acquire semaphore
// change only under the exclusive lock: nextDrawable, presentDrawable:, a commit with swapchain work) and
// everything when MetalDebugOptions::legacy_recording_lock asks for the old behaviour.
inline bool blit_needs_exclusive(const MlrMTLTexture* a, const MlrMTLTexture* b = nullptr) {
    return legacy_recording_lock() || (a && a->is_swapchain_image) || (b && b->is_swapchain_image);
}
// Tracked layout (vk_img.current_layout) of an image that recording threads share. Several threads in recording mode
// (RecGuard) read and write it at once: render pass begin (in recording mode since 2026-11-28,
// docs/optimization-audit-7.md, 3.1) and the MetalFX / frame generation passes. These accesses are atomic; relaxed is
// enough, since the value orders no other memory and the GPU's order comes from submission. Code under the exclusive
// lock may keep plain access. NDK r26's libc++ has no std::atomic_ref; the clang builtins do the same.
inline VkImageLayout layout_now(const vk::VkAllocatedImage& img) {
    return __atomic_load_n(&img.current_layout, __ATOMIC_RELAXED);
}
inline void set_layout(vk::VkAllocatedImage& img, VkImageLayout l) {
    __atomic_store_n(&img.current_layout, l, __ATOMIC_RELAXED);
}
// Init batch (defined next to the command-buffer lifecycle code); callers hold g_init_mtx (since 2026-11-30; until then
// g_vk_cmd_mtx exclusively). flush_init_locked is called by commits inside their submission-order section.
VkCommandBuffer init_cmd_locked() MLR_REQUIRES(g_init_mtx);
void flush_init_locked(uint64_t seq) MLR_REQUIRES(g_submit_mtx, g_init_mtx);
void init_image_create_locked(VkImage img, VkImageAspectFlags aspect, uint32_t mips, uint32_t layers, VkImageLayout home,
                              bool clear = false, VkImageLayout from = VK_IMAGE_LAYOUT_UNDEFINED)
    MLR_REQUIRES(g_init_mtx);
extern std::vector<vk::VkAllocatedBuffer> g_init_staging MLR_GUARDED_BY(g_init_mtx);
// GPU completion tracking (defined with the completion thread).
extern std::atomic<uint64_t> g_completed_seq;
extern std::atomic<uint64_t> g_present_count;
std::atomic<uint64_t> g_last_submitted_seq{0};
extern std::atomic<uint64_t> g_stat_init_batches;
extern std::atomic<uint64_t> g_stat_init_ops;
extern std::atomic<uint64_t> g_stat_staging_new, g_stat_staging_reuse;
std::atomic<uint64_t> g_stat_new_buffers{0}, g_stat_new_buffer_bytes{0};
// newBuffer* by MTLResourceOptions: [storage mode Shared/Managed/Private/Memoryless][CPU cache Default/WriteCombined].
// Evidence for the memory type choice (every MTLBuffer is HOST_VISIBLE|HOST_COHERENT, uncached on Turnip).
std::atomic<uint64_t> g_stat_buf_opt_n[4][2]{}, g_stat_buf_opt_bytes[4][2]{};
std::atomic<uint64_t> g_stat_buf_gpu_zeroed{0};  // Private buffers zeroed by vkCmdFillBuffer instead of memset
std::atomic<uint64_t> g_stat_buf_heap_stale{0};  // MTLHeap buffers in memory the heap gave out before: not zeroed
// Textures in a range of the GPU allocator, zeroed in the init batch at creation (phase 3 M1).
std::atomic<uint64_t> g_stat_tex_gpu_zeroed{0}, g_stat_tex_gpu_zeroed_bytes{0};
// Memory queries of the game, for the "Memory queries" line (docs/runtime-audit.md, M2 / M5 / M8): whether it polls the
// device budget, reads Private buffers through -contents (Metal returns nil there; the runtime returns its mapping), and
// which purgeable states it asks for ([buffer / texture / heap][MTLPurgeableState 1 KeepCurrent .. 4 Empty; 0 = other]).
std::atomic<uint64_t> g_stat_q_cur_alloc{0}, g_stat_q_working_set{0}, g_stat_q_private_contents{0};
std::atomic<uint64_t> g_stat_q_purgeable[3][5]{};
// -setPurgeableState: on a buffer (0), texture (1) or heap (2). Counted and logged (first calls), otherwise a no-op: the
// runtime never discards contents, so every resource stays NonVolatile (2), which is what it returns as the old state.
uint64_t note_set_purgeable(uint32_t kind, const void* res, uint64_t state) {
    static const char* const kKinds[3] = {"buffer", "texture", "heap"};
    static const char* const kStates[5] = {"?", "KeepCurrent", "NonVolatile", "Volatile", "Empty"};
    const uint64_t s = state >= 1 && state <= 4 ? state : 0;
    g_stat_q_purgeable[kind][s].fetch_add(1, std::memory_order_relaxed);
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
        MLR_LOGI(kTag, "setPurgeableState: %s %p -> %llu (%s): not implemented (contents are kept), returns NonVolatile",
                 kKinds[kind], res, static_cast<unsigned long long>(state), kStates[s]);
    }
    return 2;
}
// Where the "image layout" barriers of the Barriers log line come from (audit 3, D1): layout transitions recorded by
// buffer->texture uploads, texture->buffer readbacks, texture->texture copies and mipmap generation, and how many
// uploads targeted the same image as the previous upload of their command buffer (those could share one transition
// pair instead of two each).
enum LayoutSite : size_t { kLaySiteUpload, kLaySiteReadback, kLaySiteTexCopy, kLaySiteMipmap, kLaySiteCount };
std::atomic<uint64_t> g_stat_layout_site[kLaySiteCount]{};
std::atomic<uint64_t> g_stat_uploads{0}, g_stat_uploads_same_image{0};
// Texture -> texture copies by kind, for the 10 s "Texture copies" line. Until 0.1.184 copyFromTexture:toTexture:
// copied level 0 to level 0 even when the textures differ in size (Metal pairs the levels of equal size: a texture
// grown by one level gets the old levels at level 1 and up), copied a single scaled level in that case, and every
// blit copy / buffer upload ignored the first mip and slice of a texture view.
enum TexCopyStat : size_t {
    kTcRegion,        // copyFromTexture:...sourceOrigin:sourceSize:...destinationOrigin:
    kTcSurfaces,      // copyFromTexture:...sliceCount:levelCount:
    kTcWhole,         // copyFromTexture:toTexture:
    kTcShifted,       // whole copies whose levels pair with an offset (source level n -> destination level n + k)
    kTcLevels,        // mip levels copied
    kTcViews,         // copies from or to a view that starts past mip 0 / slice 0 of its image
    kTcSizeMismatch,  // source and destination level of different size (invalid in Metal): the overlap is copied
    kTcBlit,          // format conversion or swapchain scaling by vkCmdBlitImage
    kTcSkipped,       // nothing copied (no level of equal size, outside the textures, formats neither copy nor blit)
    kTcUploadViews,   // buffer -> texture uploads into a view that starts past mip 0 / slice 0
    // 2026-12-07 (mip audit): kTcShifted counts only copyFromTexture:toTexture:; the per-level copies (UE's shared-mip
    // copy of a streamed texture) are region / surfaces copies, counted here when the levels differ.
    kTcLevelPairs,    // region / surfaces copies whose source level differs from the destination level
    kTcUploadMip0,    // buffer -> texture uploads and replaceRegion calls into image level 0
    kTcUploadMipN,    // ... into image level 1 and up
    kTcCount
};
std::atomic<uint64_t> g_stat_tex_copy[kTcCount]{};
// Texture -> texture copies by size ("Texture copy sizes" line): pixels of one level and slice copied in all, and the
// copies by area (under 16 K pixels, under 147 K, under 461 K, larger).
std::atomic<uint64_t> g_stat_tex_copy_px{0};
std::atomic<uint64_t> g_stat_tex_copy_area[4]{};
// Commits waiting for the queue mutex (audit 3, B1; until 2026-11-30 always with the recording lock held
// exclusively): the present holds that mutex for as long as vkQueuePresentKHR waits for the GPU. Waits above 50 us
// are counted.
std::atomic<uint64_t> g_stat_qlock_waits{0}, g_stat_qlock_wait_ns{0}, g_stat_qlock_wait_max_ns{0};
std::atomic<uint64_t> g_stat_rp_created{0}, g_stat_fb_created{0}, g_stat_rp_cache_hits{0};  // mirror of the newest submit_seq (set in cb_commit)
// Render pass statistics (cb_render_encoder_impl): passes begun, attachments, attachments loaded / cleared /
// stored, and passes that directly follow a pass of the same command buffer on the same attachments (no other
// encoder in between) - with no CLEAR such a pair could continue one VkRenderPass instead of a GMEM store+load.
std::atomic<uint64_t> g_stat_rp_begun{0}, g_stat_rp_atts{0}, g_stat_rp_att_load{0}, g_stat_rp_att_clear{0},
    g_stat_rp_att_store{0}, g_stat_rp_b2b_same{0}, g_stat_rp_b2b_mergeable{0};
// Store actions a game sets after its pass began (note_late_store_action): [colour, depth, stencil] x [0 = the game
// drops the attachment (MTLStoreActionDontCare), 1 = it keeps or resolves it]. Every one of them is stored today, so
// the first column is what is written to memory for nothing ("Late store actions" line).
std::atomic<uint64_t> g_stat_late_store[3][2]{};

// "Has the GPU finished everything that could still reference X?" for objects the CPU stops using
// at an arbitrary moment (released MTLBuffers/MTLTextures, args-ring chunks). Command buffers being
// recorded at that moment are committed later, so the ticket first waits 3 presents (or 256 submissions
// when nothing is presented, e.g. loading screens), then for completion of everything submitted by then.
//
// Since 0.3.8 also by the command buffers themselves: a command buffer still open when the ticket was made may hold the
// object however many frames later it is committed (a game's async upload buffer), so the ticket waits until each of
// those was committed or dropped (open_cmdbufs.hpp says which count). `open_mark`: the serial the next one to start
// recording gets; 0 = waits for none.
OpenCmdBufs g_open_cbs;
// One the game keeps recording into without ever committing it must not keep every later released object for ever.
constexpr uint64_t kOpenCbGiveUpPresents = 1800;

struct RetireTicket {
    uint64_t present = 0;
    uint64_t submits = 0;
    uint64_t seq_target = 0;
    uint64_t open_mark = 0;
};
RetireTicket make_retire_ticket() {
    return {g_present_count.load(std::memory_order_relaxed), g_last_submitted_seq.load(std::memory_order_relaxed), 0,
            g_open_cbs.mark()};
}
// Step 1: once the ticket is old enough (3 presents or 256 submissions after it was made), it takes the number of the
// last submitted command buffer. False: not old enough yet.
bool retire_ticket_arm(RetireTicket& t) {
    if (t.seq_target != 0) return true;
    const uint64_t presents = g_present_count.load(std::memory_order_relaxed);
    if (presents < t.present + 3 && g_last_submitted_seq.load(std::memory_order_relaxed) < t.submits + 256) return false;
    uint32_t dropped = 0;
    const bool waits = g_open_cbs.waits_for(t.open_mark, presents, &dropped);
    if (dropped != 0) {
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW(kTag, "%u command buffer(s) with recorded work not committed and not touched for %llu frames: "
                     "released resources no longer wait for them", dropped,
                     static_cast<unsigned long long>(OpenCmdBufs::kIdlePresents));
        }
    }
    if (waits) {
        if (presents < t.present + kOpenCbGiveUpPresents) return false;
        static std::atomic<uint32_t> s_log{0};
        if (s_log.fetch_add(1, std::memory_order_relaxed) < 3) {
            MLR_LOGW(kTag, "A command buffer stays uncommitted for more than %llu frames: released resources no longer "
                     "wait for it", static_cast<unsigned long long>(kOpenCbGiveUpPresents));
        }
    }
    // Read after the check above: it covers every command buffer that was open then.
    const uint64_t subs = g_last_submitted_seq.load(std::memory_order_acquire);
    t.seq_target = std::max<uint64_t>(subs, 1);
    return true;
}
// Step 2: ready when that command buffer has completed.
bool retire_ticket_ready(RetireTicket& t) {
    return retire_ticket_arm(t) && g_completed_seq.load(std::memory_order_acquire) >= t.seq_target;
}
std::mutex g_bindless_mtx;
std::atomic<uint64_t> g_present_count{0};
std::atomic<void (*)(uint64_t)> g_present_observers[4]{};  // add_present_observer, filled in order
std::atomic<int64_t> g_last_present_ns{0};       // steady_clock ns of the last present (stall sampler)
std::atomic<uint64_t> g_drawable_size{0};        // the picture the game presents: width << 32 | height (nextDrawable)
std::atomic<int32_t> g_pipeline_compile_depth{0};  // threads currently inside vkCreate*Pipelines

// Full-HUD "Pipelines" row (0.1.60, get_pipeline_hud_stats): what is being built, what waits, what is done. Atomics only,
// read every 0.5 s by the launcher. A pipeline counts as "from the cache" when the driver found it by module identifier
// or answered in under kHudCachedNs (a cache hit takes 0.1-2 ms here, a real compile 20-470 ms).
std::atomic<int32_t> g_hud_building_gfx{0}, g_hud_building_cs{0};
std::atomic<bool> g_skip_compiling{false};  // the player wants the game now (skip_startup_compiling)
std::atomic<int32_t> g_cs_game_waits{0};  // threads of the game whose dispatch waits for its pipeline (compute_variant)
std::atomic<uint64_t> g_hud_done_cached{0}, g_hud_done_compiled{0};
std::atomic<uint32_t> g_hud_q_background{0};
std::atomic<int64_t> g_hud_last_ms_x10{0};
constexpr int64_t kHudCachedNs = 3'000'000;
// The last compiled pipeline's name: two slots, the writer fills the one readers are not pointed at, then flips.
char g_hud_last_name[2][96] = {};
std::atomic<uint32_t> g_hud_last_slot{0};
std::atomic<uint64_t> g_hud_last_gen{0};

void hud_note_pipeline(bool compute, const char* name, int64_t dt_ns, bool known_cached) {
    const bool cached = known_cached || dt_ns < kHudCachedNs;
    (cached ? g_hud_done_cached : g_hud_done_compiled).fetch_add(1, std::memory_order_relaxed);
    if (cached) return;  // the HUD names the last real compile
    // One writer at a time: two compile threads finishing together wrote the same slot. Real compiles only (tens of
    // milliseconds each), so the lock costs nothing.
    static std::mutex s_writer_mtx;
    std::lock_guard writer_lock(s_writer_mtx);
    const uint32_t slot = (g_hud_last_slot.load(std::memory_order_relaxed) + 1) & 1;
    std::snprintf(g_hud_last_name[slot], sizeof(g_hud_last_name[slot]), "%s %s", compute ? "cs" : "gfx",
                  name && *name ? name : "?");
    g_hud_last_ms_x10.store(dt_ns / 100'000, std::memory_order_relaxed);
    g_hud_last_slot.store(slot, std::memory_order_release);
    g_hud_last_gen.fetch_add(1, std::memory_order_release);
}

// Pipelines being compiled right now, one slot per thread inside vkCreate*Pipelines. Read by the crash
// handler (report_pipelines_in_flight) when the driver's compiler faults: names the shaders and dumps
// their SPIR-V. Filled before the call and released after it; the SPIR-V pointers stay valid meanwhile
// because the MTLFunctions are held by the PSO being built.
struct InflightPipeline {
    std::atomic<int32_t> tid{0};
    char desc[448];
    const uint32_t* spv[2];
    size_t spv_words[2];
    const uint8_t* air[2];  // the AIR bitcode it was translated from (offline repro: air_corpus)
    size_t air_bytes[2];
    char spv_tag[2][32];
    // Where the SPIR-V / AIR can be read when the function no longer holds them in memory (drop_fn_sources).
    char spv_file[2][224];
    char air_file[2][224];
};
InflightPipeline g_inflight[8];
MlrMTLFunction* valid_fn(MlrMTLFunction* f);
extern MetalDebugOptions g_debug_opts;

InflightPipeline* inflight_begin() {
    const int32_t tid = static_cast<int32_t>(gettid());
    for (auto& s : g_inflight) {
        int32_t expected = 0;
        if (s.tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) return &s;
    }
    return nullptr;  // more than 8 concurrent compiles: not tracked
}
void inflight_set_stage(InflightPipeline* s, int i, MlrMTLFunction* f) {
    if (!s) return;
    f = valid_fn(f);
    s->spv[i] = (f && !f->spirv.empty()) ? f->spirv.data() : nullptr;
    s->spv_words[i] = f ? f->spirv.size() : 0;
    s->air[i] = (f && !f->meta.bitcode.empty()) ? f->meta.bitcode.data() : nullptr;
    s->air_bytes[i] = f ? f->meta.bitcode.size() : 0;
    s->spv_file[i][0] = '\0';
    s->air_file[i][0] = '\0';
    if (f) {
        std::snprintf(s->spv_tag[i], sizeof(s->spv_tag[i]), "%s_%s", shader_stage_tag(f->meta.stage),
                      shader_hash_hex(f->meta, 6).c_str());
        if (!s->spv[i]) std::snprintf(s->spv_file[i], sizeof(s->spv_file[i]), "%s", f->spv_cache_path.c_str());
        if (!s->air[i] && f->lib_key) {
            std::snprintf(s->air_file[i], sizeof(s->air_file[i]), "%s/fn_%016llx.bin",
                          g_debug_opts.pso_library_dir.c_str(), static_cast<unsigned long long>(f->lib_key));
        }
    } else {
        s->spv_tag[i][0] = '\0';
    }
}
void inflight_end(InflightPipeline* s) {
    if (!s) return;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    s->tid.store(0, std::memory_order_release);
}
std::atomic<uint64_t> g_total_draw_count{0};
std::atomic<uint64_t> g_swap_draw_count{0};
std::atomic<uint64_t> g_swap_pass_count{0};       // render passes into a drawable (flash_probe frame context)
// Compute dispatches recorded so far (flash_probe frame context): counted per thread (kHotDispatches).
uint64_t total_dispatch_count() { return hot_sum(kHotDispatches); }
std::atomic<uint32_t> g_fps_x10{0};
std::atomic<uint32_t> g_draws_per_sec{0};
std::atomic<uint64_t> g_draw_log_count{0};
std::atomic<uint64_t> g_swap_rp_log_count{0};
std::atomic<uint64_t> g_swap_draw_log_count{0};
std::atomic<uint64_t> g_copy_tex_log_count{0};
std::atomic<uint64_t> g_upload_log_count{0};
std::atomic<uint64_t> g_rp_log_count{0};

MetalDebugOptions g_debug_opts;



// Thermal state next to every frame-pacing line, so a slower window can be told apart from a heavier scene:
// Android's thermal status (AThermal, API 30, looked up at run time) and the GPU clock / its current cap from
// kgsl sysfs when the device lets an app read them ("n/a" otherwise).
long long read_sysfs_ll(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (!f) return -1;
    long long v = -1;
    if (std::fscanf(f, "%lld", &v) != 1) v = -1;
    std::fclose(f);
    return v;
}
void log_device_thermal_state() {
    using AcquireFn = void* (*)();
    using StatusFn = int (*)(void*);
    static void* s_mgr = nullptr;
    static StatusFn s_status = nullptr;
    static bool s_init = false;
    if (!s_init) {
        s_init = true;
        if (void* lib = dlopen("libandroid.so", RTLD_NOW)) {
            auto acq = reinterpret_cast<AcquireFn>(dlsym(lib, "AThermal_acquireManager"));
            s_status = reinterpret_cast<StatusFn>(dlsym(lib, "AThermal_getCurrentThermalStatus"));
            if (acq && s_status) s_mgr = acq();
        }
    }
    static const char* const kStatus[] = {"none", "light", "moderate", "severe", "critical", "emergency", "shutdown"};
    const int st = (s_mgr && s_status) ? s_status(s_mgr) : -1;
    auto mhz = [](long long hz) { return hz > 0 ? (hz > 100000 ? hz / 1000000 : hz) : -1; };  // Hz or MHz files
    long long cur = read_sysfs_ll("/sys/class/kgsl/kgsl-3d0/gpuclk");
    if (cur <= 0) cur = read_sysfs_ll("/sys/class/kgsl/kgsl-3d0/devfreq/cur_freq");
    long long cap = read_sysfs_ll("/sys/class/kgsl/kgsl-3d0/devfreq/max_freq");
    if (cap <= 0) cap = read_sysfs_ll("/sys/class/kgsl/kgsl-3d0/max_gpuclk");
    char clk[64] = "n/a", capb[64] = "n/a";
    if (mhz(cur) > 0) std::snprintf(clk, sizeof(clk), "%lld MHz", mhz(cur));
    if (mhz(cap) > 0) std::snprintf(capb, sizeof(capb), "%lld MHz", mhz(cap));
    // Thermal headroom (10 s forecast): 1.0 = the device starts throttling (severe), a forecast, not the status now.
    const float headroom = vk::perf_hint::thermal_headroom();
    char hb[24] = "n/a";
    if (!std::isnan(headroom)) std::snprintf(hb, sizeof(hb), "%.2f", headroom);
    MLR_LOGI(kTag, "Device state: thermal status %s, headroom %s | GPU clock %s (cap %s)",
             st >= 0 && st <= 6 ? kStatus[st] : "n/a", hb, clk, capb);
    // ARM Mali: load over the window since the previous line, from the GPU's own counters (vk/mali_counters.hpp).
    static vk::mali::Totals s_prev{};
    if (vk::mali::Totals t; vk::mali::totals(t)) {
        const uint64_t act = t.active_cycles - s_prev.active_cycles;
        const uint64_t avail = t.available_cycles - s_prev.available_cycles;
        if (avail > 0) {
            MLR_LOGI(kTag, "Mali GPU: busy %.0f%% over %llu s (hardware counters), clock %u MHz of %u MHz",
                     100.0 * static_cast<double>(act) / static_cast<double>(avail),
                     static_cast<unsigned long long>(t.samples - s_prev.samples), t.clock_mhz, t.max_mhz);
        }
        s_prev = t;
    }
}

// <shader_cache>/hot_pipelines.txt: the pipeline cache lives in a per-shader-cache-version directory
// (.../shader_cache/vNN/vk_pipeline_cache.bin), but the hot list holds AIR shader hashes, which survive a
// translator change; keeping it next to the cache lost it on every kShaderCacheVersion bump (0.1.69).
std::string hot_file_path() {
    const std::string& p = g_debug_opts.pipeline_cache_path;
    if (p.empty()) return std::string();
    const size_t f = p.find_last_of('/');
    if (f == std::string::npos || f == 0) return p + ".hot";
    const size_t v = p.find_last_of('/', f - 1);
    const std::string dir = (v != std::string::npos && p.compare(v + 1, 1, "v") == 0) ? p.substr(0, v) : p.substr(0, f);
    return dir + "/hot_pipelines.txt";
}
std::string legacy_hot_file_path() {
    return g_debug_opts.pipeline_cache_path.empty() ? std::string() : g_debug_opts.pipeline_cache_path + ".hot";
}
std::mutex g_dump_mtx;
uint32_t g_dump_seq = 0;            // guarded by g_dump_mtx
bool g_dump_dir_ready = false;      // guarded by g_dump_mtx
bool g_dump_dir_failed = false;     // guarded by g_dump_mtx
std::atomic<uint64_t> g_swap_debug_vs_overrides{0};
std::atomic<uint64_t> g_last_logged_shader_total{0};

// 65536 since 0.1.38: the open world keeps > 15000 textures live (8192 overflowed ~100 s into the game: ids past the
// table wrapped onto other slots / texture-buffer entries, then a GPU fault). Must match kBindlessTextureSlots in
// air_lower.hpp.
constexpr uint32_t kMaxBindlessTextures = 65536;
constexpr uint32_t kMaxBindlessSamplers = 1024;
constexpr VkDeviceSize kArgsRingBytes = 16ULL * 1024 * 1024;

// Null-page guard: translated shaders redirect buffer addresses below kNullGuardLimit (nil Metal buffer
// pointers + offset) into this zero-filled scratch buffer instead of faulting the GPU. Its address is
// passed in push-constant member 3 (air_lower.hpp: kNullGuardLimit must match).
constexpr VkDeviceSize kNullBufBytes = 1024 * 1024;
vk::VkAllocatedBuffer g_null_buf{};
uint64_t g_null_bda = 0;

// Texture buffers (MTLTextureTypeTextureBuffer) have no VkImage: translated shaders read/write/atomically
// update the backing MTLBuffer memory through BDA. This table, indexed by bindless texture slot, holds
// {u64 address, u32 element count, u32 meta = bytes_per_element | kind << 8} (air_lower.hpp kTexBufKind*).
// Its address is push-constant member 4.
struct TexBufEntry {
    uint64_t addr;
    uint32_t elems;
    uint32_t meta;
};
vk::VkAllocatedBuffer g_tbuf_table{};
uint64_t g_tbuf_table_bda = 0;
// Native texel-buffer views (metal_shaders.hpp kTexelBufferBinding): per slot the VkBufferView written to binding 8
// (VK_NULL_HANDLE = none, the entry has no kTexBufViewFlag and shaders take the device-address path; with
// texel_views_complete() there is no such path and the entry of a slot without a view says it has no elements). Unused
// slots point at g_tbuf_fallback_view (one R32_UINT element of the null buffer). Guarded by g_bindless_mtx.
// g_texel_writes_on: the same views also sit in binding kStorageTexelBufferBinding (texel_buffer_writes()).
bool g_texel_views_on = false, g_texel_writes_on = false;
std::vector<VkBufferView> g_tbuf_views;
VkBufferView g_tbuf_fallback_view = VK_NULL_HANDLE;
std::atomic<uint32_t> g_stat_tbuf_views{0}, g_stat_tbuf_no_view{0};
// Read-only buffer views (rbuf_views(), metal_shaders.hpp kRbufBinding): g_rbuf_views[slot] is the RGBA32_UINT view of
// the MTLBuffer that holds the slot (MlrMTLBuffer::rview), slots of released buffers go back to g_rbuf_free once the
// GPU is done with them; unused slots point at g_rbuf_fallback_view (16 zero bytes of the null buffer). Guarded by
// g_bindless_mtx. Statistics: views made, buffers without one, binds whose offset the view word cannot carry.
bool g_rbuf_on = false;
// 64-bit texture atomics (image_atomic64(), metal_shaders.hpp kR64Binding): binding kR64Binding holds the R64_UINT view
// of every RG32Uint / RG32Sint storage texture at its slot (MlrMTLTexture::r64_view), the 1x1 fallback elsewhere.
bool g_r64_on = false;
std::vector<VkBufferView> g_rbuf_views;
std::vector<uint32_t> g_rbuf_free;
uint32_t g_rbuf_next = 1;
VkBufferView g_rbuf_fallback_view = VK_NULL_HANDLE;
std::atomic<uint64_t> g_stat_rbuf_views{0}, g_stat_rbuf_no_view{0}, g_stat_rbuf_freed{0};

// What each bindless texture / sampler slot holds, for 53F4SLOT (cs:53f4e96f7f11 shadow-map fault diagnosis:
// is the shadow map a dispatch references live, released by the game, or a recycled slot?). Guarded by
// g_bindless_mtx; sized on first use.
struct SlotDiag {
    uint32_t vk_fmt = 0, mtl_fmt = 0, tex_type = 0;
    uint32_t w = 0, h = 0, layers = 0, mips = 0;
    uint8_t state = 0;        // 0 never registered, 1 live, 2 released by the game (GPU retire pending), 3 reset
    uint8_t depth_view = 0;   // binding 6 holds this texture's own depth view (else the D32 fallback)
    // Frame probe (PROBETEX): the sampled binding (0 2D array, 3 3D, 4 cube array) and the storage binding (2 / 5)
    // the slot was last written to, + 1; 0 = never written, 0xFF = the slot is beyond that binding's table.
    uint8_t sampled_binding = 0, storage_binding = 0;
    uint32_t generation = 0;  // registrations of this slot so far (> 1: recycled id)
    uint64_t live_frame = 0, released_frame = 0;
    // The live texture of the slot (state 1), for machlator_texdump (tex_dump in metal_runtime_frame_probe.inl):
    // set by note_slot_live, cleared when the game releases it. Diagnostics only, never dereferenced without state 1.
    const MlrMTLTexture* obj = nullptr;
};
std::vector<SlotDiag> g_slot_diag;
struct SamplerDiag {
    uint8_t used = 0, cmp_twin = 0;
    uint8_t compare_fn = 0, s_addr = 0, t_addr = 0, r_addr = 0, border = 0;
    uint8_t min_filter = 0, mag_filter = 0, mip_filter = 0, aniso = 0;
};
std::vector<SamplerDiag> g_sampler_diag;
SlotDiag* slot_diag_locked(uint64_t gpu_id) {
    if (gpu_id < 0x10000001ULL || gpu_id - 0x10000001ULL >= kMaxBindlessTextures) return nullptr;
    if (g_slot_diag.empty()) g_slot_diag.resize(kMaxBindlessTextures);
    return &g_slot_diag[gpu_id - 0x10000001ULL];
}
SamplerDiag* sampler_diag_locked(uint64_t gpu_id) {
    if (gpu_id < 0x20000001ULL || gpu_id - 0x20000001ULL >= kMaxBindlessSamplers) return nullptr;
    if (g_sampler_diag.empty()) g_sampler_diag.resize(kMaxBindlessSamplers);
    return &g_sampler_diag[gpu_id - 0x20000001ULL];
}
// set_dispatch_guard: written before the game starts, read by the recording threads.
uint8_t g_dispatch_guard_hash[6] = {};
DispatchGuardFn g_dispatch_guard_fn = nullptr;
namespace tex_hist {
void on_live(const MlrMTLTexture* t);  // metal_runtime_diag_texhist.inl (diagnostic, off unless a profile asks)
}  // namespace tex_hist
// Call before the texture's slot descriptors are written (register_bindless_depth_texture_id sets depth_view).
void note_slot_live(const MlrMTLTexture* t) {
    if (!t) return;
    tex_hist::on_live(t);
    std::lock_guard lock(g_bindless_mtx);
    SlotDiag* d = slot_diag_locked(t->gpu_id);
    if (!d) return;
    d->vk_fmt = static_cast<uint32_t>(t->vk_img.format);
    d->mtl_fmt = static_cast<uint32_t>(t->mtl_pixel_format);
    d->tex_type = static_cast<uint32_t>(t->texture_type);
    d->w = t->vk_img.width;
    d->h = t->vk_img.height;
    d->layers = t->vk_img.array_layers;
    d->mips = t->vk_img.mip_levels;
    d->state = 1;
    d->obj = t;
    d->depth_view = 0;
    ++d->generation;
    d->live_frame = g_present_count.load(std::memory_order_relaxed);
    d->released_frame = 0;
}

struct PushConstantsData {
    uint64_t vs_args_bda = 0;
    uint64_t fs_args_bda = 0;
    uint64_t cs_args_bda = 0;
    uint64_t null_bda = g_null_bda;
    uint64_t tbuf_table_bda = g_tbuf_table_bda;
    // [[buffer(0..7)]] of the vertex / compute stage (bufs_a) and the fragment stage (bufs_b), copies of the StageArgs
    // slots: the translator reads them here (kPcInlineBufs, metal_shaders.hpp), saving the table load per draw.
    uint64_t bufs_a[kPcInlineBufs]{};
    uint64_t bufs_b[kPcInlineBufs]{};
    // Read-only buffer view words of the same slots (rbuf_views(), metal_shaders.hpp; 0 = no view).
    uint32_t views_a[kPcInlineBufs]{};
    uint32_t views_b[kPcInlineBufs]{};
};
static_assert(offsetof(PushConstantsData, bufs_a) == kPcFirstInlineBuf * 8 &&
                  offsetof(PushConstantsData, bufs_b) == (kPcFirstInlineBuf + kPcInlineBufs) * 8 &&
                  offsetof(PushConstantsData, views_a) == kPcInlineViewOffset &&
                  offsetof(PushConstantsData, views_b) == kPcInlineViewOffset + 4 * kPcInlineBufs,
              "PushConstantsData layout must match the AIR->SPIR-V translator");
// Bytes of PushConstantsData a draw / dispatch pushes: the view words only where shaders read them (rbuf_views).
inline uint32_t pc_push_bytes() {
    return g_rbuf_on ? static_cast<uint32_t>(sizeof(PushConstantsData))
                     : static_cast<uint32_t>(offsetof(PushConstantsData, views_a));
}

// Push constants a draw or dispatch repeats are not sent again (2026-12-15). Games give many draws in a row the same
// arguments: RE Village pushed ~10-11k blocks a frame, 77-80 % of them the same bytes as the push before (the "Vulkan
// calls" lines of the performance diagnostics). A target keeps the bytes it last pushed with the shared layout
// (MlrMTLCommandBuffer::pc_sent) and a push that repeats them is left out: CPU time of the recording threads only.
// g_pc_epoch makes every kept copy stale when `cmd` may hold something else: any other vkCmdPushConstants of the
// process (internal passes: BCn decoding, FSR / MetalFX, frame generation, presentation, the network upscaler, the
// bindless self-test), any vkBeginCommandBuffer (a recording starts with undefined push constants) and
// vkCmdExecuteCommands (the primary's state is undefined after it). Engines that record through entry points of their
// own clear the copy where they clear graphics_desc_bound / compute_desc_bound. Binding a pipeline of another layout
// does not disturb push constants (Vulkan spec, push constant updates). The "Record paths" A/B switch
// (legacy_record_paths) sends every push as before.
std::atomic<uint64_t> g_pc_epoch{1};
PFN_vkCmdPushConstants g_pc_send = nullptr;  // where kept pushes go: the driver's entry (or the call accounting's)
PFN_vkBeginCommandBuffer g_pc_orig_begin = nullptr;
PFN_vkCmdExecuteCommands g_pc_orig_execute = nullptr;
static_assert(sizeof(PushConstantsData) <= sizeof(MlrMTLCommandBuffer::pc_sent), "pc_sent holds a whole block");

void VKAPI_PTR pc_other_push(VkCommandBuffer cmd, VkPipelineLayout layout, VkShaderStageFlags st, uint32_t off,
                             uint32_t size, const void* data) {
    g_pc_epoch.fetch_add(1, std::memory_order_relaxed);
    g_pc_send(cmd, layout, st, off, size, data);
}
VkResult VKAPI_PTR pc_begin(VkCommandBuffer cmd, const VkCommandBufferBeginInfo* bi) {
    g_pc_epoch.fetch_add(1, std::memory_order_relaxed);
    return g_pc_orig_begin(cmd, bi);
}
void VKAPI_PTR pc_execute(VkCommandBuffer cmd, uint32_t n, const VkCommandBuffer* secs) {
    g_pc_orig_execute(cmd, n, secs);
    g_pc_epoch.fetch_add(1, std::memory_order_relaxed);
}

// Once, after the device's entry points are loaded and before anything records (register_metal_framework, ahead of
// install_vk_call_accounting, which then counts the kept pushes through g_pc_send).
void install_push_constant_reuse() {
    if (g_pc_send || !vkCmdPushConstants || !vkBeginCommandBuffer || !vkCmdExecuteCommands) return;
    g_pc_orig_begin = vkBeginCommandBuffer;
    vkBeginCommandBuffer = &pc_begin;
    g_pc_orig_execute = vkCmdExecuteCommands;
    vkCmdExecuteCommands = &pc_execute;
    g_pc_send = vkCmdPushConstants;
    vkCmdPushConstants = &pc_other_push;
}
// push_shared_constants_locked: after g_shared_pipeline_layout below.

// GPU address ranges of every MTLBuffer (and runtime buffers), to explain VK_EXT_device_fault addresses.
std::mutex g_buf_range_mtx;
struct BufRange {
    uint64_t size = 0;
    std::string label;
    const void* mapped = nullptr;  // host mapping (MTLBuffer contents), for the fault-pointer scan
    // The MTLBuffer's Vulkan buffer (live while the range is registered): a Private buffer without a mapping is mapped
    // on demand (VkContext::map_lazily) when a DEVICE_LOST report reads its indices.
    vk::VkAllocatedBuffer* vkb = nullptr;
};
std::map<uint64_t, BufRange> g_buf_ranges;  // base -> range
// Ring of the most recently destroyed buffers (guarded by g_buf_range_mtx), for use-after-free diagnosis.
struct FreedRange {
    uint64_t base = 0, size = 0;
    std::string label;
    uint64_t released_frame = 0, destroyed_frame = 0;
};
constexpr size_t kFreedRangeHistory = 8192;
std::vector<FreedRange> g_freed_ranges;
size_t g_freed_ranges_next = 0;
void register_buffer_range(uint64_t base, uint64_t size, std::string label, const void* mapped = nullptr,
                           vk::VkAllocatedBuffer* vkb = nullptr) {
    if (!base || !size) return;
    // The translator's pointer guard (air_lower_memory.cpp) treats addresses >= 1 TiB as wild (reads go to the null
    // buffer).
    constexpr uint64_t kMaxGuardedBda = 1ULL << 40;
    if (base + size > kMaxGuardedBda) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
            MLR_LOGE("MLR_MTL", "Buffer '%s' at 0x%llx (+%llu) is above the shader pointer guard limit 0x%llx: "
                     "shaders will read zeros from it (raise kWildAddrLimit in air_lower.hpp)",
                     label.c_str(), static_cast<unsigned long long>(base), static_cast<unsigned long long>(size),
                     static_cast<unsigned long long>(kMaxGuardedBda));
        }
    }
    std::lock_guard lock(g_buf_range_mtx);
    g_buf_ranges[base] = {size, std::move(label), mapped, vkb};
}
// "args=(x,y,z) in <buffer>": the threadgroup counts at a dispatchIndirect argument address, read through the
// buffer's host mapping (what the GPU reads, once the writing work has finished).
std::string describe_indirect_args(uint64_t addr) {
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) return "args=(buffer gone)";
    --it;
    if (addr + 12 > it->first + it->second.size || !it->second.mapped) return "args=(buffer gone or unmapped)";
    uint32_t a[3];
    std::memcpy(a, static_cast<const uint8_t*>(it->second.mapped) + (addr - it->first), sizeof(a));
    char buf[96];
    std::snprintf(buf, sizeof(buf), "args=(%u,%u,%u)%s", a[0], a[1], a[2],
                  (a[0] > 65535 || a[1] > 65535 || a[2] > 65535) ? " EXCEEDS maxComputeWorkGroupCount" : "");
    return std::string(buf) + " in " + it->second.label + " +0x" + [&] {
        char o[24];
        std::snprintf(o, sizeof(o), "%llx", static_cast<unsigned long long>(addr - it->first));
        return std::string(o);
    }();
}
// The argument words of an indirect draw as they are in memory now (dump_pass_draws, at DEVICE_LOST). A Private buffer is
// mapped on demand.
bool read_indirect_draw_args(uint64_t addr, uint32_t words, uint32_t* out, std::string* label) {
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) return false;
    --it;
    BufRange& r = it->second;
    if (addr + words * 4ull > it->first + r.size) return false;
    if (!r.mapped && r.vkb && g_vk) r.mapped = g_vk->map_lazily(*r.vkb);
    if (!r.mapped) return false;
    std::memcpy(out, static_cast<const uint8_t*>(r.mapped) + (addr - it->first), words * 4ull);
    if (label) *label = r.label;
    return true;
}
// Reads a qword at GPU address `addr` through the owning buffer's host mapping (false: unknown/unmapped).
bool read_gpu_qword(uint64_t addr, uint64_t& out, std::string* label = nullptr) {
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) return false;
    --it;
    if (addr + 8 > it->first + it->second.size || !it->second.mapped) return false;
    std::memcpy(&out, static_cast<const uint8_t*>(it->second.mapped) + (addr - it->first), 8);
    if (label) *label = it->second.label;
    return true;
}
// Per-draw breadcrumbs (dump_pass_draws): one buffer argument of the unfinished draw, at DEVICE_LOST time. Names the
// live buffer that starts at `base` (size, and whether `addr` lies past its end), else the live buffer holding `addr`,
// and every destroyed buffer that held `addr` (released / destroyed frame: a buffer destroyed while the draw was still
// queued means the GPU read freed memory).
std::string describe_draw_buffer(uint64_t base, uint64_t addr) {
    char o[192];
    std::snprintf(o, sizeof(o), "0x%llx (bound 0x%llx +0x%llx)", static_cast<unsigned long long>(addr),
                  static_cast<unsigned long long>(base), static_cast<unsigned long long>(addr - base));
    std::string s = o;
    std::lock_guard lock(g_buf_range_mtx);
    if (auto it = g_buf_ranges.find(base); it != g_buf_ranges.end()) {
        std::snprintf(o, sizeof(o), " | live %s, size 0x%llx%s", it->second.label.c_str(),
                      static_cast<unsigned long long>(it->second.size),
                      addr - base >= it->second.size ? " -> OFFSET PAST THE END" : "");
        s += o;
    } else {
        auto it2 = g_buf_ranges.upper_bound(addr);
        if (it2 != g_buf_ranges.begin() && addr < std::prev(it2)->first + std::prev(it2)->second.size) {
            --it2;
            std::snprintf(o, sizeof(o), " | bound base is no live buffer start; addr is inside live %s [0x%llx, +0x%llx)",
                          it2->second.label.c_str(), static_cast<unsigned long long>(it2->first),
                          static_cast<unsigned long long>(it2->second.size));
            s += o;
        } else {
            s += " | NOT IN ANY LIVE BUFFER";
        }
    }
    uint32_t freed = 0;
    for (const FreedRange& f : g_freed_ranges) {
        if (f.base == 0 || addr < f.base || addr >= f.base + f.size) continue;
        if (++freed > 3) continue;
        std::snprintf(o, sizeof(o), " | was in FREED %s [0x%llx, +0x%llx): released at frame %llu, destroyed at frame %llu",
                      f.label.c_str(), static_cast<unsigned long long>(f.base), static_cast<unsigned long long>(f.size),
                      static_cast<unsigned long long>(f.released_frame),
                      static_cast<unsigned long long>(f.destroyed_frame));
        s += o;
    }
    if (freed > 3) s += " | (" + std::to_string(freed - 3) + " more freed ranges held it)";
    return s;
}
// Per-draw breadcrumbs: the index range of an indexed draw against its index buffer, and the largest index (+ base
// vertex) when the buffer is host-mapped: a vertex-pulling shader reads vertex buffer + index * stride, so an index
// beyond the vertex data reads past the vertex buffer.
std::string describe_index_range(uint64_t ib_base, uint64_t ib_off, uint64_t count, uint32_t type_bytes,
                                 int64_t base_vertex) {
    char o[224];
    const uint64_t end = ib_off + count * type_bytes;
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.find(ib_base);
    if (it == g_buf_ranges.end()) {
        std::snprintf(o, sizeof(o), "0x%llx +0x%llx, %llu x u%u: the index buffer is NOT A LIVE BUFFER any more",
                      static_cast<unsigned long long>(ib_base), static_cast<unsigned long long>(ib_off),
                      static_cast<unsigned long long>(count), type_bytes * 8);
        return o;
    }
    BufRange& r = it->second;
    if (!r.mapped && r.vkb && g_vk) r.mapped = g_vk->map_lazily(*r.vkb);  // Private: map on demand
    std::snprintf(o, sizeof(o), "0x%llx +0x%llx, %llu x u%u in live %s size 0x%llx%s", static_cast<unsigned long long>(ib_base),
                  static_cast<unsigned long long>(ib_off), static_cast<unsigned long long>(count), type_bytes * 8,
                  r.label.c_str(), static_cast<unsigned long long>(r.size), end > r.size ? " -> RANGE PAST THE END" : "");
    std::string s = o;
    if (!r.mapped || end > r.size || (type_bytes != 2 && type_bytes != 4)) {
        if (!r.mapped) s += " | indices not readable (GPU-only buffer)";
        return s;
    }
    uint32_t max_idx = 0;
    const auto* p = static_cast<const uint8_t*>(r.mapped) + ib_off;
    for (uint64_t i = 0; i < count; ++i) {
        uint32_t v = 0;
        if (type_bytes == 2) {
            uint16_t h;
            std::memcpy(&h, p + i * 2, 2);
            v = h;
        } else {
            std::memcpy(&v, p + i * 4, 4);
        }
        if (v != (type_bytes == 2 ? 0xFFFFu : 0xFFFFFFFFu)) max_idx = std::max(max_idx, v);  // restart index
    }
    std::snprintf(o, sizeof(o), " | largest index %u, + base vertex %lld = vertex %lld", max_idx,
                  static_cast<long long>(base_vertex), static_cast<long long>(max_idx) + base_vertex);
    s += o;
    return s;
}
// Returns true when addr is inside a known buffer.
bool describe_fault_address(uint64_t addr) {
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) {
        MLR_LOGE("MLR_MTL", "  addr 0x%llx: below every known buffer", static_cast<unsigned long long>(addr));
        return false;
    }
    --it;
    const uint64_t base = it->first, size = it->second.size;
    if (addr < base + size) {
        MLR_LOGE("MLR_MTL", "  addr 0x%llx: INSIDE %s [0x%llx, +0x%llx) at +0x%llx", static_cast<unsigned long long>(addr),
                 it->second.label.c_str(), static_cast<unsigned long long>(base), static_cast<unsigned long long>(size),
                 static_cast<unsigned long long>(addr - base));
        return true;
    }
    auto next = std::next(it);
    MLR_LOGE("MLR_MTL", "  addr 0x%llx: 0x%llx bytes PAST END of %s [0x%llx, +0x%llx)%s",
             static_cast<unsigned long long>(addr), static_cast<unsigned long long>(addr - (base + size)),
             it->second.label.c_str(), static_cast<unsigned long long>(base), static_cast<unsigned long long>(size),
             next != g_buf_ranges.end() ? "" : " (last buffer)");
    // Use after free? The address may belong to a buffer the runtime already destroyed.
    bool freed_hit = false;
    for (const FreedRange& f : g_freed_ranges) {
        if (f.base == 0 || addr < f.base || addr >= f.base + f.size) continue;
        MLR_LOGE("MLR_MTL", "  addr 0x%llx: inside FREED %s [0x%llx, +0x%llx) at +0x%llx: released at frame %llu, "
                 "destroyed at frame %llu (USE AFTER FREE)", static_cast<unsigned long long>(addr), f.label.c_str(),
                 static_cast<unsigned long long>(f.base), static_cast<unsigned long long>(f.size),
                 static_cast<unsigned long long>(addr - f.base), static_cast<unsigned long long>(f.released_frame),
                 static_cast<unsigned long long>(f.destroyed_frame));
        freed_hit = true;
    }
    if (!freed_hit) {
        MLR_LOGE("MLR_MTL", "  addr 0x%llx: not in any of the last %zu destroyed buffers either (image memory, or a "
                 "pointer computed past a buffer)", static_cast<unsigned long long>(addr), g_freed_ranges.size());
    }
    return false;
}
// A faulting address outside every buffer is usually `pointer + field offset`, where the pointer was read
// from game memory (argument buffers / descriptor tables). Scans every host-mapped MTLBuffer for 64-bit values
// in [addr - 64 KiB, addr] and logs where they live plus the neighbouring qwords, so the bad pointer can be
// traced to the code that wrote it. Runs once, at device loss (~0.5 s for ~500 MiB).
void scan_buffers_for_fault_pointers(std::vector<uint64_t> addrs) {
    std::sort(addrs.begin(), addrs.end());
    addrs.erase(std::unique(addrs.begin(), addrs.end()), addrs.end());
    if (addrs.size() > 8) addrs.resize(8);
    if (addrs.empty()) return;
    constexpr uint64_t kWindow = 0x10000;
    const uint64_t lo_all = addrs.front() > kWindow ? addrs.front() - kWindow : 0, hi_all = addrs.back();
    std::vector<uint64_t> hit_addrs;  // GPU addresses of the hits, for name_draws_holding (after the lock)
    std::unique_lock lock(g_buf_range_mtx);
    uint32_t hits = 0;
    uint64_t scanned = 0;
    for (const auto& [base, r] : g_buf_ranges) {
        if (!r.mapped || r.size < 8) continue;
        const auto* q = static_cast<const uint64_t*>(r.mapped);
        const size_t n = static_cast<size_t>(r.size / 8);
        scanned += r.size;
        for (size_t i = 0; i < n && hits < 16; ++i) {
            const uint64_t v = q[i];
            if (v < lo_all || v > hi_all) continue;
            for (uint64_t a : addrs) {
                if (v <= a && a - v <= kWindow) {
                    auto qw = [&](ptrdiff_t k) -> unsigned long long {
                        const ptrdiff_t j = static_cast<ptrdiff_t>(i) + k;
                        return (j >= 0 && static_cast<size_t>(j) < n) ? q[j] : 0ULL;
                    };
                    MLR_LOGE("MLR_MTL",
                             "  bad pointer 0x%llx (fault 0x%llx = ptr+0x%llx) stored in %s [0x%llx] at +0x%llx; qwords "
                             "[-2..+2]: %llx %llx [%llx] %llx %llx",
                             static_cast<unsigned long long>(v), static_cast<unsigned long long>(a),
                             static_cast<unsigned long long>(a - v), r.label.c_str(), static_cast<unsigned long long>(base),
                             static_cast<unsigned long long>(i * 8), qw(-2), qw(-1), qw(0), qw(1), qw(2));
                    ++hits;
                    if (hit_addrs.size() < 8) hit_addrs.push_back(base + i * 8);
                    break;
                }
            }
        }
    }
    MLR_LOGE("MLR_MTL", "  fault-pointer scan: %u hit(s) in %llu MiB of mapped buffers%s", hits,
             static_cast<unsigned long long>(scanned >> 20),
             hits ? "" : " (the pointer was computed by a shader or lives in GPU-only memory)");
    lock.unlock();  // name_draws_holding takes g_draw_bc_mtx (dump_pass_draws nests g_buf_range_mtx inside it)
    if (!hit_addrs.empty() && g_draw_bc_info && g_draw_bc_record_only) {  // Mali only for now (no Adreno change)
        MLR_LOGE("MLR_MTL", "  draws given those bad pointers (newest per-draw records whose bound buffers hold them; "
                 "+offset = the argument-buffer field):");
        for (uint64_t h : hit_addrs) name_draws_holding(h);
    }
}

VkDescriptorSetLayout g_bindless_set_layout = VK_NULL_HANDLE;
VkDescriptorPool g_bindless_pool = VK_NULL_HANDLE;
VkDescriptorSet g_bindless_set = VK_NULL_HANDLE;
VkPipelineLayout g_shared_pipeline_layout = VK_NULL_HANDLE;
// Framebuffer fetch (Metal [[color(n)]] fragment parameters, metal_shaders.hpp kFetchSet): the shared layout's sets
// plus set kFetchSet of 8 input attachments; only pipelines whose fragment function reads attachments use it, so every
// other pipeline (and the pipeline cache of games without fetch) is unchanged. g_fb_fetch_on: set by the first such
// pipeline state; from then on render passes with color attachments are fetch subpasses (RtSignature::fetch).
VkDescriptorSetLayout g_fetch_set_layout = VK_NULL_HANDLE;
VkPipelineLayout g_fetch_pipeline_layout = VK_NULL_HANDLE;

// Bytes [0, size) of a draw's or dispatch's PushConstantsData into cb->cmd, unless cb->cmd holds them already (push
// constant reuse, see g_pc_epoch).
void push_shared_constants_locked(MlrMTLCommandBuffer* cb, const PushConstantsData& pc, uint32_t size) {
    ThreadStatSlot* ts = thread_stat();
    if (g_pc_send == nullptr || legacy_record_paths()) {
        cb->pc_known = 0;
        (g_pc_send ? g_pc_send : vkCmdPushConstants)(cb->cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, size,
                                                     &pc);
        ts->add(ts->hot[kHotPcSent], 1);
        return;
    }
    const uint64_t epoch = g_pc_epoch.load(std::memory_order_relaxed);
    if (cb->pc_cmd != cb->cmd || cb->pc_epoch != epoch) {
        cb->pc_cmd = cb->cmd;
        cb->pc_epoch = epoch;
        cb->pc_known = 0;
    }
    if (size <= cb->pc_known && std::memcmp(cb->pc_sent, &pc, size) == 0) {
        ts->add(ts->hot[kHotPcSkipped], 1);
        return;
    }
    g_pc_send(cb->cmd, g_shared_pipeline_layout, VK_SHADER_STAGE_ALL, 0, size, &pc);
    std::memcpy(cb->pc_sent, &pc, size);
    if (size > cb->pc_known) cb->pc_known = size;
    ts->add(ts->hot[kHotPcSent], 1);
}
std::atomic<bool> g_fb_fetch_on{false};
// VK_EXT_rasterization_order_attachment_access (rasterizationOrderColorAttachmentAccess): fetch pipelines read what
// earlier fragments of the same pixel wrote, in primitive order, like Metal. Without it a by-region barrier separates
// draws of fetch pipelines (fetch_barrier_locked).
bool g_fetch_raster_order = false;
std::mutex g_fetch_pool_mtx;
std::vector<VkDescriptorPool> g_fetch_pools MLR_GUARDED_BY(g_fetch_pool_mtx);
// Framebuffer -> its input attachment set (allocated with the framebuffer, freed when it is destroyed).
std::unordered_map<VkFramebuffer, std::pair<VkDescriptorSet, VkDescriptorPool>> g_fetch_sets MLR_GUARDED_BY(g_fetch_pool_mtx);
vk::VkAllocatedBuffer g_args_ring{};
VkDeviceSize g_args_ring_cursor MLR_GUARDED_BY(g_bindless_mtx) = 0;
vk::VkAllocatedImage g_fallback_img{};
VkImageView g_fallback_view = VK_NULL_HANDLE;
vk::VkAllocatedImage g_fallback_img3d{};
VkImageView g_fallback_view3d = VK_NULL_HANDLE;
vk::VkAllocatedImage g_fallback_imgcube{};
VkImageView g_fallback_view_cube = VK_NULL_HANDLE;  // cube-array view of g_fallback_imgcube (binding 4)
vk::VkAllocatedImage g_fallback_img_r64{};
VkImageView g_fallback_view_r64 = VK_NULL_HANDLE;  // R64_UINT 2D-array view of g_fallback_img_r64 (binding kR64Binding)
VkSampler g_fallback_sampler = VK_NULL_HANDLE;
// Depth-compare tables (air.sample_compare_depth_2d*): binding 6 = depth 2D-array views (fallback: 1x1 D32
// cleared to 1.0), binding 7 = compareEnable samplers (fallback: LESS_OR_EQUAL). Same slot numbering as 0/1.
vk::VkAllocatedImage g_fallback_img_depth{};
VkImageView g_fallback_view_depth = VK_NULL_HANDLE;
VkSampler g_fallback_cmp_sampler = VK_NULL_HANDLE;
// Set once (release) at the end of ensure_bindless_infra: draws and dispatches test it without g_bindless_mtx.
std::atomic<bool> g_bindless_ready{false};
uint32_t g_max_bindless_storage = 0;  // binding 2 descriptor count (0 = no storage images)
uint32_t g_max_bindless_extra = 0;    // binding 3 (3D) and binding 4 (cube array) descriptor counts
uint32_t g_max_bindless_depth = 0;    // binding 6 (depth-compare views) descriptor count

// Metal passes the primitive type per draw; Vulkan bakes it into the pipeline unless the topology is
// dynamic (core in Vulkan 1.3). Pipelines are created as triangle lists with dynamic topology and
// primitive restart, and every draw sets list/strip explicitly.
bool g_dyn_topology = false;
PFN_vkCmdSetPrimitiveTopology g_pfn_set_topology = nullptr;
PFN_vkCmdSetPrimitiveRestartEnable g_pfn_set_restart = nullptr;
// Vulkan 1.3 core: per-draw vertex binding strides (VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE). Metal Shader
// Converter pipelines declare their vertex buffers with MTLBufferLayoutStrideDynamic and pass the stride with
// setVertexBuffer:offset:attributeStride:atIndex: on every draw.
PFN_vkCmdBindVertexBuffers2 g_pfn_bind_vb2 = nullptr;
PFN_vkResetCommandPool g_pfn_reset_cmd_pool = nullptr;  // set with the functions above (init_dynamic_topology)
// Vulkan 1.3 core extended dynamic state: depth/stencil/cull/winding come from the MTLDepthStencilState and the
// encoder setters, which Metal changes per draw without a new PSO.
struct DynDepthStencilFns {
    PFN_vkCmdSetCullMode cull = nullptr;
    PFN_vkCmdSetFrontFace front_face = nullptr;
    PFN_vkCmdSetDepthTestEnable depth_test = nullptr;
    PFN_vkCmdSetDepthWriteEnable depth_write = nullptr;
    PFN_vkCmdSetDepthCompareOp depth_cmp = nullptr;
    PFN_vkCmdSetDepthBoundsTestEnable depth_bounds = nullptr;
    PFN_vkCmdSetStencilTestEnable stencil_test = nullptr;
    PFN_vkCmdSetStencilOp stencil_op = nullptr;
    PFN_vkCmdSetDepthBiasEnable depth_bias_enable = nullptr;
    PFN_vkCmdSetDepthClampEnableEXT depth_clamp_enable = nullptr;
    bool ok = false;
};
DynDepthStencilFns g_dyn_ds;
// false = marker machlator_no_depth_clamp (MetalDebugOptions::depth_clamp): Clamp requests get VK_FALSE, as on a
// driver without dynamic depth clamp. HotStat kHotDepthClampStates counts raster-state flushes that asked for Clamp.
std::atomic<bool> g_depth_clamp_allowed{true};
// A driver with the depthClamp feature but without VK_EXT_extended_dynamic_state3's dynamic depth clamp (Qualcomm
// 891.17, 2026-12-01: depthClamp=1, dynDepthClamp=0): an encoder in setDepthClipMode:Clamp draws with a pipeline variant
// built with depthClampEnable (resolve_pso_pipeline), recorded in the PSO library with a "DC" token so the warm-up
// builds it too. Up to 0.1.233 such drivers dropped the request and clipped what lies beyond the depth range (the user
// saw broken lighting in the benchmark's bar on that driver). Set by init_dynamic_topology.
bool g_static_depth_clamp = false;
std::atomic<uint64_t> g_clamp_variants_built{0};

void init_dynamic_topology() {
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    if (props.apiVersion >= VK_API_VERSION_1_3) {
        auto load = [](const char* n) { return vkGetDeviceProcAddr(g_vk->device(), n); };
        g_dyn_ds.cull = reinterpret_cast<PFN_vkCmdSetCullMode>(load("vkCmdSetCullMode"));
        g_dyn_ds.front_face = reinterpret_cast<PFN_vkCmdSetFrontFace>(load("vkCmdSetFrontFace"));
        g_dyn_ds.depth_test = reinterpret_cast<PFN_vkCmdSetDepthTestEnable>(load("vkCmdSetDepthTestEnable"));
        g_dyn_ds.depth_write = reinterpret_cast<PFN_vkCmdSetDepthWriteEnable>(load("vkCmdSetDepthWriteEnable"));
        g_dyn_ds.depth_cmp = reinterpret_cast<PFN_vkCmdSetDepthCompareOp>(load("vkCmdSetDepthCompareOp"));
        g_dyn_ds.depth_bounds = reinterpret_cast<PFN_vkCmdSetDepthBoundsTestEnable>(load("vkCmdSetDepthBoundsTestEnable"));
        g_dyn_ds.stencil_test = reinterpret_cast<PFN_vkCmdSetStencilTestEnable>(load("vkCmdSetStencilTestEnable"));
        g_dyn_ds.stencil_op = reinterpret_cast<PFN_vkCmdSetStencilOp>(load("vkCmdSetStencilOp"));
        g_dyn_ds.depth_bias_enable = reinterpret_cast<PFN_vkCmdSetDepthBiasEnable>(load("vkCmdSetDepthBiasEnable"));
        if (g_vk->depth_clamp_dynamic_enabled()) {
            g_dyn_ds.depth_clamp_enable =
                reinterpret_cast<PFN_vkCmdSetDepthClampEnableEXT>(load("vkCmdSetDepthClampEnableEXT"));
        }
        g_dyn_ds.ok = g_dyn_ds.cull && g_dyn_ds.front_face && g_dyn_ds.depth_test && g_dyn_ds.depth_write &&
                      g_dyn_ds.depth_cmp && g_dyn_ds.depth_bounds && g_dyn_ds.stencil_test && g_dyn_ds.stencil_op &&
                      g_dyn_ds.depth_bias_enable;
    }
    g_static_depth_clamp = !g_dyn_ds.depth_clamp_enable && g_vk->depth_clamp_enabled();
    MLR_LOGI(kTag, "Dynamic depth/stencil/cull state: %s (depthClampDyn=%s)",
             g_dyn_ds.ok ? "on" : "OFF (depth test, stencil and culling disabled)",
             g_dyn_ds.depth_clamp_enable ? "on"
             : g_static_depth_clamp     ? "off: setDepthClipMode:Clamp uses pipeline variants with depthClampEnable"
                                        : "off, no depthClamp feature: Clamp requests are clipped");
    if (props.apiVersion >= VK_API_VERSION_1_3) {
        g_pfn_set_topology = reinterpret_cast<PFN_vkCmdSetPrimitiveTopology>(
            vkGetDeviceProcAddr(g_vk->device(), "vkCmdSetPrimitiveTopology"));
        g_pfn_set_restart = reinterpret_cast<PFN_vkCmdSetPrimitiveRestartEnable>(
            vkGetDeviceProcAddr(g_vk->device(), "vkCmdSetPrimitiveRestartEnable"));
        g_pfn_bind_vb2 = reinterpret_cast<PFN_vkCmdBindVertexBuffers2>(
            vkGetDeviceProcAddr(g_vk->device(), "vkCmdBindVertexBuffers2"));
    }
    // Vulkan 1.0 core, but not in the dispatch table (vk_dispatch.hpp): R6 resets retired recording pools with it
    // (cmd_pool_release_locked; null = their command buffers are freed, as with legacy_record_paths).
    g_pfn_reset_cmd_pool =
        reinterpret_cast<PFN_vkResetCommandPool>(vkGetDeviceProcAddr(g_vk->device(), "vkResetCommandPool"));
    if (!g_pfn_reset_cmd_pool) {
        MLR_LOGW(kTag, "vkResetCommandPool not resolved: retired command pools free their command buffers");
    }
    MLR_LOGI(kTag, "Dynamic vertex binding strides: %s", g_pfn_bind_vb2 ? "on" : "OFF (dynamic strides read as 0)");
    g_dyn_topology = g_pfn_set_topology != nullptr && g_pfn_set_restart != nullptr;
    MLR_LOGI(kTag, "Dynamic primitive topology: %s (device api %u.%u)", g_dyn_topology ? "on" : "OFF (strips drawn as lists)",
             VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion));
}

// The Vulkan topology of an MTLPrimitiveType. Points and lines are another topology class than the triangles the game's
// pipelines are built for: PrimitiveClassScope (rec_cmd_buffer.inl) draws them with a variant of the pipeline.
VkPrimitiveTopology primitive_topology(uint64_t prim) {
    switch (prim) {
        case 0: return VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        case 1: return VK_PRIMITIVE_TOPOLOGY_LINE_LIST;
        case 2: return VK_PRIMITIVE_TOPOLOGY_LINE_STRIP;
        case 4: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
        default: return VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    }
}

// Applies Metal's MTLPrimitiveType for the next draw. Returns false when the draw must be skipped (an unknown type).
// `no_raster`: the bound PSO has rasterizationEnabled = NO (vertex shader used for buffer writes, e.g.
// the engine's CopyBufferRender / ClearBufferRender drawn as points). Such pipelines are built as point
// lists so every vertex runs exactly once, whatever MTLPrimitiveType the draw uses.
bool cmd_set_primitive_type(MlrMTLCommandBuffer* cb, uint64_t prim, bool no_raster) {
    static std::atomic<uint32_t> seen_mask{0};
    if (prim < 32) {
        uint32_t bit = 1u << prim;
        // Read first: after the first draw of each type the mask never changes, and a fetch_or on every draw from
        // every recording thread kept its cache line moving between cores (R2, docs/runtime-audit.md).
        if ((seen_mask.load(std::memory_order_relaxed) & bit) == 0 &&
            (seen_mask.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
            MLR_LOGI(kTag, "First draw with MTLPrimitiveType %llu%s", static_cast<unsigned long long>(prim),
                     no_raster ? " (rasterization disabled)" : "");
        }
    }
    if (!no_raster && prim > 4) {
        static std::atomic<uint32_t> warn{0};
        if (warn.fetch_add(1, std::memory_order_relaxed) < 10) {
            MLR_LOGW(kTag, "draw with unknown MTLPrimitiveType %llu skipped",
                     static_cast<unsigned long long>(prim));
        }
        return false;
    }
    if (!g_dyn_topology) return true;
    const VkPrimitiveTopology topo =
        no_raster ? VK_PRIMITIVE_TOPOLOGY_POINT_LIST : primitive_topology(prim);
    const VkBool32 restart = (!no_raster && (prim == 4 || prim == 2)) ? VK_TRUE : VK_FALSE;
    if (cb->cur_prim_topology != static_cast<int32_t>(topo)) {
        g_pfn_set_topology(cb->cmd, topo);
        cb->cur_prim_topology = static_cast<int32_t>(topo);
    }
    if (cb->cur_prim_restart != static_cast<int32_t>(restart)) {
        // Metal always restarts strips at 0xFFFF / 0xFFFFFFFF indices.
        g_pfn_set_restart(cb->cmd, restart);
        cb->cur_prim_restart = static_cast<int32_t>(restart);
    }
    return true;
}

// The topology and restart cmd_set_primitive_type gives a draw (or the pipeline's, without dynamic topology: strips
// are then drawn as lists), for draw_split::plan.
inline draw_split::Topology draw_topology(uint64_t prim, bool no_raster, bool* restart) {
    if (no_raster) {
        *restart = false;
        return draw_split::Topology::PointList;
    }
    if (prim <= 2) {  // drawn by a variant of their own topology
        *restart = prim == 2;
        return prim == 0 ? draw_split::Topology::PointList
                         : (prim == 1 ? draw_split::Topology::LineList : draw_split::Topology::LineStrip);
    }
    const bool strip = prim == 4 && g_dyn_topology;
    *restart = strip;  // Metal always restarts strips (cmd_set_primitive_type)
    return strip ? draw_split::Topology::TriangleStrip : draw_split::Topology::TriangleList;
}

// Mesa issue 17166 (indexed_draw_split.hpp): direct indexed draws above g_split_threshold indices are recorded as
// chunks (0 = off). g_split_wait: an execution barrier VERTEX_SHADER -> VERTEX_SHADER between chunks, which Turnip
// records as CP_WAIT_FOR_IDLE (tu_barrier: a barrier whose source stage is not earlier than its destination stage sets
// TU_CMD_FLAG_WAIT_FOR_IDLE). Legal inside the pass because every game render pass (begin_render_pass) and every
// pipeline-compatibility render pass (compat_render_pass) then declares the self-dependency kSplitSelfDep. Both are
// fixed before the first render pass is created (init_indexed_draw_split, from register_metal_framework).
uint32_t g_split_threshold = 0;
bool g_split_wait = false;
constexpr VkPipelineStageFlags kSplitWaitStages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
// Subpass 0 -> subpass 0, execution only (no access masks), not BY_REGION: vertex-stage source and destination are
// not framebuffer-space stages, and the source is not logically later than the destination (VUID 00867 / 02285).
constexpr VkSubpassDependency kSplitSelfDep{0, 0, kSplitWaitStages, kSplitWaitStages, 0, 0, 0};

void init_indexed_draw_split(const MetalDebugOptions& opts) {
    uint32_t driver_version = 0;
    char driver_info[VK_MAX_DRIVER_INFO_SIZE] = "?";
    bool turnip = false;
    if (g_vk) {
        VkPhysicalDeviceDriverProperties drv{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        p2.pNext = &drv;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &p2);
        driver_version = p2.properties.driverVersion;
        std::snprintf(driver_info, sizeof(driver_info), "%s", drv.driverInfo);
        turnip = g_vk->is_mesa_turnip();
    }
    const auto marker = opts.split_indexed_draws == 1   ? draw_split::Marker::Off
                        : opts.split_indexed_draws >= 2 ? draw_split::Marker::On
                                                        : draw_split::Marker::Absent;
    const uint32_t model = device::gpu_model_code();
    const draw_split::Decision d =
        draw_split::decide(marker, opts.split_indexed_draws == 3, turnip, model, driver_version);
    uint32_t threshold = opts.split_indexed_threshold ? opts.split_indexed_threshold : draw_split::kDefaultThreshold;
    threshold = std::max(threshold, draw_split::kMinThreshold);
    g_split_threshold = d.mode == draw_split::Mode::Off ? 0 : threshold;
    g_split_wait = d.mode == draw_split::Mode::SplitWait;
    char fixed[48];
    if (draw_split::kTurnipFixedVersion == UINT32_MAX) {
        std::snprintf(fixed, sizeof(fixed), "none yet (every version)");
    } else {
        std::snprintf(fixed, sizeof(fixed), "Mesa %u.%u.%u", VK_API_VERSION_MAJOR(draw_split::kTurnipFixedVersion),
                      VK_API_VERSION_MINOR(draw_split::kTurnipFixedVersion),
                      VK_API_VERSION_PATCH(draw_split::kTurnipFixedVersion));
    }
    MLR_LOGI(kTag, "Indexed draw split (Mesa issue 17166, Adreno 830 + Turnip GPU hang): %s -- %s | GPU model 0x%x, "
             "Turnip %s, driverVersion %u.%u.%u (0x%08x, info '%s'), first fixed Turnip: %s | threshold %u indices%s",
             d.mode == draw_split::Mode::Off     ? "OFF"
             : d.mode == draw_split::Mode::Split ? "ON, chunks WITHOUT a wait between them"
                                                 : "ON, chunks with a vertex-stage barrier (wait for idle) between them",
             d.why, model, turnip ? "yes" : "no", VK_API_VERSION_MAJOR(driver_version),
             VK_API_VERSION_MINOR(driver_version), VK_API_VERSION_PATCH(driver_version), driver_version, driver_info,
             fixed, threshold,
             g_split_wait ? "; render passes declare a vertex-stage self-dependency" : "");
}

// Persistent pipeline cache: saved in the background once enough new pipelines were compiled.
std::atomic<uint64_t> g_pipelines_created{0};
std::atomic<uint64_t> g_pipeline_compile_ns{0};  // time spent inside vkCreate*Pipelines (blocks the caller)
std::atomic<uint64_t> g_shader_translate_ns{0};  // time spent in AIR->SPIR-V (newFunctionWithName:)
std::atomic<uint64_t> g_pipelines_at_last_save{0};
std::atomic<bool> g_cache_save_busy{false};
std::atomic<int64_t> g_last_cache_save_ns{0};
std::atomic<bool> g_gpu_device_lost{false};
std::atomic<bool> g_pipeline_cache_loaded{false};  // the persisted VkPipelineCache was accepted at startup

int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// Pipeline compiles slower than this are logged by name (first 80): they stall the calling game thread.
constexpr int64_t kSlowPipelineNs = 150'000'000LL;
bool note_slow_pipeline() {
    static std::atomic<uint32_t> s_logged{0};
    return s_logged.fetch_add(1, std::memory_order_relaxed) < 80;
}

// The whole VkPipelineCache blob is rewritten on every save (57 MiB in log 204307, 132 MiB earlier), and
// vkGetPipelineCacheData serialises it under the driver's cache lock. Until 0.1.95 a save was due 5 s after 16 new
// pipelines or 30 s after one: while the game streams new materials (68 pipelines per 10 s in that log) the file
// was rewritten every 5 s. Nothing is lost by saving rarely: every pipeline state is in the PSO library as soon as
// it is created, and the warm-up of the next start rebuilds what the saved cache lacks. Saves now happen
//   - 2 min after the last one when at least 256 pipelines are new (a cold first run), or 10 min after one;
//   - when the app goes to the background (on_app_background) and on an orderly exit (shutdown_flush);
//   - on DEVICE_LOST and after the PSO warm-up (unchanged).
constexpr int64_t kCacheSaveBulkNs = 120'000'000'000LL;
constexpr int64_t kCacheSaveIdleNs = 600'000'000'000LL;
constexpr uint64_t kCacheSaveBulkPipelines = 256;

// Saves the cache, then lists the pipelines it got during this run as built, so that the next warm-up leaves them out
// (metal_runtime_pso_library.inl).
bool save_pipeline_cache_and_list(const std::string& path);

// `force`: save whenever a pipeline is new. `wait`: on the calling thread (shutdown), else on a worker thread.
void save_pipeline_cache_now(bool force, bool wait) {
    const std::string& path = g_debug_opts.pipeline_cache_path;
    if (path.empty() || !g_vk || g_gpu_device_lost.load(std::memory_order_relaxed)) return;
    const uint64_t created = g_pipelines_created.load(std::memory_order_relaxed);
    const uint64_t fresh = created - g_pipelines_at_last_save.load(std::memory_order_relaxed);
    if (fresh == 0) return;
    const int64_t now = steady_now_ns();
    int64_t last = g_last_cache_save_ns.load(std::memory_order_relaxed);
    if (last == 0) {
        // First new pipeline of the run: the intervals count from here (the loaded cache is on disk already).
        g_last_cache_save_ns.compare_exchange_strong(last, now, std::memory_order_relaxed);
        last = now;
    }
    const int64_t since = now - last;
    const bool due = force || (fresh >= kCacheSaveBulkPipelines && since >= kCacheSaveBulkNs) || since >= kCacheSaveIdleNs;
    if (!due) return;
    bool expected = false;
    if (!g_cache_save_busy.compare_exchange_strong(expected, true)) {
        if (!wait) return;
        // A background save is running: let it finish (it holds the newest blob or close to it).
        for (int i = 0; i < 500 && g_cache_save_busy.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return;
    }
    g_pipelines_at_last_save.store(created, std::memory_order_relaxed);
    g_last_cache_save_ns.store(now, std::memory_order_relaxed);
    if (wait) {
        save_pipeline_cache_and_list(path);
        g_cache_save_busy.store(false, std::memory_order_release);
        return;
    }
    std::thread([path] {
        pthread_setname_np(pthread_self(), "mlr-pcache-save");
        // Serialising and writing 300+ MiB: not urgent.
        darwin::apply_compile_thread_policy(CompileCores::kSlow, "mlr-pcache-save", 19);
        save_pipeline_cache_and_list(path);
        g_cache_save_busy.store(false, std::memory_order_release);
    }).detach();
}

// Called after every pipeline compile and every present; cheap when there is nothing to do.
void maybe_save_pipeline_cache() { save_pipeline_cache_now(/*force=*/false, /*wait=*/false); }

std::mutex g_pso_variant_mtx;
std::unordered_map<uint64_t, VkPipeline> g_pso_variants;

VkImageView create_2d_array_view(VkImage img, VkFormat fmt, VkImageAspectFlags aspect, uint32_t mips, uint32_t layers,
                                 uint32_t base_mip = 0, uint32_t base_layer = 0,
                                 VkImageViewType view_type = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                 VkImageUsageFlags view_usage = 0 /* 0 = image usage */,
                                 bool alpha_only = false /* MTLPixelFormatA8Unorm stored as R8: sample (0,0,0,R) */,
                                 const VkComponentMapping* swizzle = nullptr /* MTLTextureSwizzleChannels of a view */) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE || img == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = img;
    ivci.viewType = view_type;
    ivci.format = fmt;
    if (alpha_only) {
        ivci.components = {VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                           VK_COMPONENT_SWIZZLE_R};
    }
    if (swizzle) ivci.components = *swizzle;
    ivci.subresourceRange = {aspect, base_mip, std::max(1u, mips), base_layer, std::max(1u, layers)};
    VkImageViewUsageCreateInfo ivuci{VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO};
    if (view_usage != 0) {
        ivuci.usage = view_usage;
        ivci.pNext = &ivuci;
    }
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(g_vk->device(), &ivci, nullptr, &view) != VK_SUCCESS) {
        return VK_NULL_HANDLE;
    }
    return view;
}
