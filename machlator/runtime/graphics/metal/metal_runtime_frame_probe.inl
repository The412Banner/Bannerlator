// Part of metal_runtime.cpp: frame probe (per-frame CPU / GPU pacing diagnostics).
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- Frame probe -------------------------------------------------------------------------------------------
// Black-screen bisection, on demand (see below). Every render pass started during the probed
// frame copies a kGrid x kGrid grid of texels of its attachments into a host-visible buffer -- before the pass for
// attachments it loads (what earlier compute/render work left there) and after it for all of them -- and a
// swapchain pass also samples the textures its fragment shader reads (the image that is put on screen). Once the
// GPU has finished those command buffers, every sample set is logged in queue order ("PROBE ..." lines) with
// per-channel min/max/mean of the finite values and NaN/Inf/all-zero counts: the first pass whose output turns
// black or NaN is where the picture is lost.
//
// How the grid is read. A colour image is blitted (nearest) into a kGrid x kGrid staging image of its own format
// and that image goes to the buffer as one copy region; destination texel (i, j) of such a blit reads source texel
// floor((2i+1)*w/(2*kGrid)), floor((2j+1)*h/(2*kGrid)), the same grid the direct path addresses. Depth / stencil images, and
// formats the driver cannot blit, are read directly with one 1x1 copy region per texel. Up to 0.1.126 everything
// was read directly, and on the Qualcomm system driver (driverVersion 0x8032004d) vkCmdCopyImageToBuffer from a
// B8G8R8A8 or A2R10G10B10 image keeps a temporary the size of the whole image for EVERY region until the command
// buffer is freed: 64 regions of a 1280x720 G-buffer target took 220 MiB per sample set, a probed frame never
// finished and the device ran out of memory. Measured with tools/qgl_probe/copy_probe.cpp (docs/workarounds.md,
// item 20), which also shows the staged path costing no memory on any colour format the game uses.
//
// On demand (0.1.186): the file <log dir>/machlator_probe probes the next frame and is then deleted; its first line
// is a label for the result. Such a probe also writes every sampled texel to <log dir>/machlator_probe_f<frame>_<label>.txt
// (tools/probe_diff.py compares two of them: a frame showing a defect and a clean frame at the same spot). Up to 0.1.185
// the grid was 8x8.
//
// A probe changes what it measures: every sample set is a full barrier (on Turnip a wait for idle plus a cache
// flush), ~2700 of them in a world frame, and render passes of the probed frame end under the exclusive recording
// lock. The 0.1.186 run (log 222940) showed the idle black silhouettes on screen before and after the probed frame
// while the probed frame itself rendered clean, and for a while after it the picture stayed clean. So since 0.1.187
// there are no automatic probes (up to 0.1.186 four per run, one every 20 s; their code was removed in 0.1.232): they
// would hide exactly such hazards. Read a clean probe of a broken picture as "the probe's synchronization fixes it".
// --- Pass skipping (0.1.96, white outline hunt) -------------------------------------------------------------------------
// <log dir>/machlator_skip_passes: words (spaces / lines; '#' starts a comment) naming shaders whose work is dropped:
// a draw whose fragment or vertex function, or a dispatch whose kernel, has that name ("materialPS") or whose tag starts
// with the word ("fs:7249ab", the tags of PROBEBIND / GPU profile lines). Read again when the file changes (checked
// twice a second by the probe's poll thread), so suspects can be switched on and off while the game runs; deleting the
// file ends the skipping. The first skip of every (word, shader) pair is logged with the shader's name and tag, and the
// counts every 5 s ("SKIP 5s" lines). Diagnostic only: the picture is wrong on purpose.
namespace pass_skip {
constexpr const char* kFile = "machlator_skip_passes";
std::atomic<bool> g_on{false};
std::mutex g_mtx;                                    // a leaf lock
std::vector<std::string> g_words;                    // guarded by g_mtx
std::unordered_set<std::string> g_logged;            // "<word>|<tag>" pairs already logged, guarded by g_mtx
std::unordered_map<std::string, uint64_t> g_counts;  // word -> skips since the last report, guarded by g_mtx
uint64_t g_total_draws = 0, g_total_dispatches = 0;  // guarded by g_mtx
std::string g_path;
time_t g_mtime = 0;
off_t g_size = -1;

// Whether `fn` matches a word; the word in `hit`. Caller holds g_mtx.
bool match_locked(const MlrMTLFunction* fn, std::string& hit) {
    if (!fn) return false;
    const std::string tag = trace_fn_tag(fn);
    for (const std::string& w : g_words) {
        if (fn->meta.name == w || tag.rfind(w, 0) == 0) {
            hit = w;
            return true;
        }
    }
    return false;
}

// True = drop this draw / dispatch. `a` / `b`: the functions to test (fragment + vertex, or the kernel).
bool skip(const MlrMTLFunction* a, const MlrMTLFunction* b, const char* what, bool dispatch) {
    if (!g_on.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(g_mtx);
    std::string w;
    const MlrMTLFunction* f = match_locked(a, w) ? a : (match_locked(b, w) ? b : nullptr);
    if (!f) return false;
    ++g_counts[w];
    ++(dispatch ? g_total_dispatches : g_total_draws);
    const std::string tag = trace_fn_tag(f);
    if (g_logged.insert(w + "|" + tag).second) {
        MLR_LOGW(kTag, "SKIP: %s of %s %s dropped (matches \"%s\" in %s) at frame %llu", what, f->meta.name.c_str(),
                 tag.c_str(), w.c_str(), kFile,
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)));
    }
    return true;
}

// Poll thread, twice a second: (re)reads the file when it appears, changes or goes; every 10th call reports counts.
void poll(const std::string& dir) {
    static uint32_t s_tick = 0;
    if (g_path.empty()) g_path = dir + "/" + kFile;
    struct stat st {};
    const bool exists = ::stat(g_path.c_str(), &st) == 0;
    if (!exists) {
        if (g_size >= 0) {
            std::lock_guard lock(g_mtx);
            g_words.clear();
            g_on.store(false, std::memory_order_relaxed);
            g_size = -1;
            MLR_LOGW(kTag, "SKIP: %s removed: nothing is skipped any more (%llu draws, %llu dispatches skipped in all)",
                     kFile, static_cast<unsigned long long>(g_total_draws),
                     static_cast<unsigned long long>(g_total_dispatches));
        }
    } else if (st.st_mtime != g_mtime || st.st_size != g_size) {
        g_mtime = st.st_mtime;
        g_size = st.st_size;
        std::vector<std::string> words;
        if (FILE* f = std::fopen(g_path.c_str(), "r")) {
            char line[512];
            while (std::fgets(line, sizeof(line), f)) {
                if (char* c = std::strchr(line, '#')) *c = '\0';
                char* save = nullptr;
                for (char* tok = strtok_r(line, " \t\r\n,;", &save); tok; tok = strtok_r(nullptr, " \t\r\n,;", &save)) {
                    if (words.size() < 64) words.emplace_back(tok);
                }
            }
            std::fclose(f);
        }
        std::string list;
        for (const auto& w : words) list += (list.empty() ? "" : " ") + w;
        std::lock_guard lock(g_mtx);
        g_words = std::move(words);
        g_logged.clear();
        g_on.store(!g_words.empty(), std::memory_order_relaxed);
        MLR_LOGW(kTag, "SKIP: %s read: %zu word(s)%s%s -- matching draws and dispatches are DROPPED (diagnostic)",
                 g_path.c_str(), g_words.size(), g_words.empty() ? "" : ": ", list.c_str());
    }
    if (++s_tick % 10 != 0) return;
    std::lock_guard lock(g_mtx);
    if (g_counts.empty()) return;
    std::string s;
    for (const auto& [w, n] : g_counts) s += " " + w + "=" + std::to_string(n);
    g_counts.clear();
    MLR_LOGI(kTag, "SKIP 5s: dropped per word:%s (run total %llu draws, %llu dispatches)", s.c_str(),
             static_cast<unsigned long long>(g_total_draws), static_cast<unsigned long long>(g_total_dispatches));
}
}  // namespace pass_skip

// Sampled-texture dump (machlator_texdump), defined at the end of this file: polled by the probe's poll thread, its
// finished dumps logged from frame_probe::on_present.
namespace tex_dump {
void poll(const std::string& dir);
void on_present(uint64_t fnum);
}  // namespace tex_dump
// A game profile's scheduled watch (metal_runtime_diag_watch.inl, included after this file): its windows and logging.
namespace diag_watch {
void on_present(uint64_t fnum);
}  // namespace diag_watch

namespace frame_probe {
constexpr uint32_t kGrid = 16;
constexpr uint32_t kSamples = kGrid * kGrid;
constexpr uint32_t kSampleStride = 16;  // largest texel (RGBA32) -- keeps every region offset texel-aligned
constexpr uint32_t kRecBytes = kSamples * kSampleStride;
constexpr uint32_t kMaxRecs = 6144;     // a probed world frame has ~2500-3000 sample sets (24 MiB buffer)
constexpr uint32_t kMaxOnDemand = 64;
constexpr const char* kCommandFile = "machlator_probe";
// Storage textures at least this large are snapshotted after every compute encoder of a probed frame (compute
// outputs: lighting, upscaling, post-processing); those sample sets are logged only when they changed.
constexpr uint32_t kWatchMinW = 480, kWatchMinH = 270;

struct Rec {
    const void* cb = nullptr;
    uint64_t submit_seq = 0;
    std::string what;
    uint64_t tex_id = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, mip = 0, layer = 0;
    uint32_t texel = 4;               // bytes of one texel
    uint32_t stride = kSampleStride;  // distance between two samples in the buffer (staged path: packed, = texel)
    bool changes_only = false;  // compute snapshot: logged only when it differs from the texture's previous one
};
// Staging image of one format (see "How the grid is read"); `usable` false = the driver cannot blit the format.
struct Stage {
    vk::VkAllocatedImage img{};
    bool usable = false;
};
std::mutex g_mtx;  // lock order: g_vk_cmd_mtx -> g_submit_mtx -> g_mtx (a leaf)
std::vector<MlrMTLTexture*> g_watch;
std::unordered_map<int, Stage> g_stage;  // by VkFormat
vk::VkAllocatedBuffer g_buf{};
std::vector<Rec> g_recs;
std::atomic<uint64_t> g_frame{~0ULL};  // g_present_count value while the probed frame is recorded
bool g_armed = false;                  // records accepted until the probe is flushed
uint32_t g_pass_seq = 0;
uint64_t g_prev_draws = 0;
// On-demand probes. The command file is polled by its own thread (a stat on /sdcard can take milliseconds; on_present
// runs under the recording lock). g_req_* are guarded by g_req_mtx, g_on_demand / g_label by g_mtx.
std::mutex g_req_mtx;
bool g_req_pending = false;
std::string g_req_label;
bool g_on_demand = false;  // the armed probe came from the command file: its samples also go to a dump file
std::string g_label;
// A probe a diagnostic asked for itself (request_auto, ui_audit): no dump file, at most g_log_cap sample sets in the
// log. g_req_auto_cap is guarded by g_req_mtx (0 = the pending request is the command file's), g_log_cap by g_mtx.
uint32_t g_req_auto_cap = 0;
uint32_t g_log_cap = UINT32_MAX;
uint32_t g_on_demand_n = 0;
std::string g_dir;  // log folder, set once by the poll thread

bool active() { return g_frame.load(std::memory_order_relaxed) == g_present_count.load(std::memory_order_relaxed); }

// --- Per-draw sample counts (0.2.13, Palworld: the player is in no attachment of the frame -- drawn and every pixel
// lost, or never drawn?) ------------------------------------------------------------------------------------------------
// In a probed frame every draw of a render pass at least kDpMinW wide (not while the game's own occlusion query is
// active: queries of one type never nest; not a parallel encoder: its draws are in secondary command buffers)
// is wrapped in a VK_QUERY_TYPE_OCCLUSION query (precise where the device can) of a pool of the pass's own, reset in
// the pass's command buffer before the pass begins. When the frame is done, "PIXELS" lines list per pass each draw's
// shaders, its vertex / index count x instances and the samples that passed the depth / stencil tests and the fragment
// shader: 0 = the draw was issued and lost every pixel (outside the view, clipped, rejected by depth / stencil or
// discarded); a draw that is not listed was never issued. Pools of a frame not completed in time are never destroyed.
struct DpDraw {
    std::string what;
    uint64_t count = 0;  // vertices or indices x instances (0: indirect)
};
struct DpPass {
    VkQueryPool pool = VK_NULL_HANDLE;
    const void* cb = nullptr;
    uint64_t submit_seq = 0;
    uint32_t pass = 0, w = 0, h = 0;
    std::vector<DpDraw> draws;
};
constexpr uint32_t kDpQueries = 128;  // draws counted per pass
constexpr uint32_t kDpMaxPasses = 256;
constexpr uint32_t kDpMinW = 256;
std::vector<DpPass> g_dp;  // guarded by g_mtx
uint32_t g_dp_leaked = 0;  // guarded by g_mtx

// Before the pass of `enc` begins (outside it, in cb->cmd; the caller holds the probe's exclusive recording lock).
void dp_pass_begin(MlrMTLRenderCommandEncoder* enc, MlrMTLCommandBuffer* cb, bool parallel, uint32_t w, uint32_t h) {
    // A pass with a visibilityResultBuffer is counted too (UE5 sets one on every pass and only ever calls Disabled):
    // its draws are skipped while the game's own query is active (dp_draw_begin), so the two never nest.
    if (!enc->probe_pass || parallel || w < kDpMinW || !cb || cb->cmd == VK_NULL_HANDLE || !g_vk) return;
    std::lock_guard lock(g_mtx);
    if (!g_armed || !g_on_demand || g_dp.size() >= kDpMaxPasses) return;  // not in a diagnostic's own probes
    VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qci.queryType = VK_QUERY_TYPE_OCCLUSION;
    qci.queryCount = kDpQueries;
    VkQueryPool qp = VK_NULL_HANDLE;
    if (vkCreateQueryPool(g_vk->device(), &qci, nullptr, &qp) != VK_SUCCESS) return;
    vkCmdResetQueryPool(cb->cmd, qp, 0, kDpQueries);
    DpPass p;
    p.pool = qp;
    p.cb = cb;
    p.pass = enc->probe_pass;
    p.w = w;
    p.h = h;
    g_dp.push_back(std::move(p));
    enc->dp_pass = static_cast<uint32_t>(g_dp.size());
    enc->dp_pool = qp;
}

// Around one draw, inside the pass, under enc->rec's recording lock.
void dp_draw_begin(MlrMTLRenderCommandEncoder* enc, const char* what, uint64_t count) {
    if (!enc->dp_pass || enc->parallel_child || enc->vis_active || enc->dp_active || !enc->rec ||
        enc->rec->cmd == VK_NULL_HANDLE) {
        return;
    }
    std::lock_guard lock(g_mtx);
    if (enc->dp_pass > g_dp.size()) return;
    DpPass& p = g_dp[enc->dp_pass - 1];
    if (p.pool != enc->dp_pool || p.draws.size() >= kDpQueries) return;
    const uint32_t q = static_cast<uint32_t>(p.draws.size());
    DpDraw d;
    d.what = std::string(what) + " " + (enc->active_pso ? trace_fn_tag(enc->active_pso->vertex_fn) : "vs:-") + "+" +
             (enc->active_pso ? trace_fn_tag(enc->active_pso->fragment_fn) : "fs:-");
    d.count = count;
    p.draws.push_back(std::move(d));
    vkCmdBeginQuery(enc->rec->cmd, p.pool, q, g_vk->occlusion_precise_enabled() ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    enc->dp_active = q + 1;
}
void dp_draw_end(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->dp_active) return;
    vkCmdEndQuery(enc->rec->cmd, enc->dp_pool, enc->dp_active - 1);
    enc->dp_active = 0;
}

uint32_t next_pass() {
    std::lock_guard lock(g_mtx);
    return ++g_pass_seq;
}

void watch_add(MlrMTLTexture* t) {
    if (!t || t->vk_img.width < kWatchMinW || t->vk_img.height < kWatchMinH) return;
    std::lock_guard lock(g_mtx);
    g_watch.push_back(t);
}
void watch_remove(MlrMTLTexture* t) {
    std::lock_guard lock(g_mtx);
    auto it = std::find(g_watch.begin(), g_watch.end(), t);
    if (it != g_watch.end()) g_watch.erase(it);
}

// The probe records into the command buffer being probed and shares its staging images and readback buffer across
// command buffers: every recording function below needs g_vk_cmd_mtx held exclusively.
void record(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex, uint32_t mip, uint32_t layer, const std::string& what,
            bool changes_only, uint32_t slice) MLR_REQUIRES(g_vk_cmd_mtx);

// Texture ids a stage can reach through the game's descriptor tables (Metal shader converter layout): every
// qword of the top-level argument buffer (index 2) that points into an MTLBuffer is read as a table of 24-byte
// {address, resource id, metadata} entries, and the live bindless texture ids found there are listed as
// "+<top-level offset>[<entry>]=<id>:<VkFormat>:<w>x<h>". The argument buffers bind almost every texture the
// game uses, so this is what shows which images a dispatch or draw reads and writes. Diagnostics only: the CPU
// view of the tables at encode time. Caller holds no Vulkan or bindless lock.
std::string bound_textures(const StageArgs& a) {
    const uint64_t top = a.buffers[2];
    if (!top) return " (no top-level argument buffer)";
    std::string out;
    std::vector<uint64_t> seen;
    for (uint32_t q = 0; q < 16 && out.size() < 900; ++q) {
        uint64_t table = 0;
        if (!read_gpu_qword(top + 8ull * q, table)) break;
        if (!table) continue;
        for (uint32_t i = 0; i < 32 && out.size() < 900; ++i) {
            uint64_t id = 0;
            if (!read_gpu_qword(table + 24ull * i + 8, id)) break;
            if (id < 0x10000001ULL || id - 0x10000001ULL >= kMaxBindlessTextures) continue;
            SlotDiag d;
            {
                std::lock_guard lock(g_bindless_mtx);
                const SlotDiag* p = slot_diag_locked(id);
                if (!p || p->state != 1) continue;
                d = *p;
            }
            const uint64_t key = (static_cast<uint64_t>(q) << 40) ^ id;
            if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue;
            seen.push_back(key);
            char b[80];
            std::snprintf(b, sizeof(b), " +%u[%u]=%llx:%u:%ux%u", 8 * q, i, static_cast<unsigned long long>(id), d.vk_fmt,
                          d.w, d.h);
            out += b;
        }
    }
    return out.empty() ? " (no live texture ids in the descriptor tables)" : out;
}

// Caller holds g_vk_cmd_mtx; the compute encoder has finished recording (outside any render pass).
void after_compute(MlrMTLCommandBuffer* cb, uint32_t pass, const char* tags, uint32_t ndisp)
    MLR_REQUIRES(g_vk_cmd_mtx) {
    std::vector<MlrMTLTexture*> watch;
    {
        std::lock_guard lock(g_mtx);
        if (!g_armed) return;
        watch = g_watch;
    }
    char d[320];
    std::snprintf(d, sizeof(d), "cs#%u AFTER compute encoder (%u dispatches: %s)", pass, ndisp, tags);
    for (MlrMTLTexture* t : watch) record(cb, t, 0, 0, d, true, ~0u);
}

// The staging image of a colour format, created on first use; null when the driver cannot blit the format (the
// caller then reads the texels directly). Caller holds g_mtx.
Stage* stage_for(VkFormat fmt) {
    auto [it, fresh] = g_stage.try_emplace(static_cast<int>(fmt));
    Stage& s = it->second;
    if (fresh) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), fmt, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        s.usable = (fp.optimalTilingFeatures & need) == need &&
                   g_vk->create_image(kGrid, kGrid, 1, 1, fmt,
                                      VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT, s.img);
        if (!s.usable) {
            MLR_LOGI(kTag, "PROBE: VkFormat %d has no blit path on this driver (features 0x%x): its texels are "
                     "read with one copy region each", static_cast<int>(fmt), fp.optimalTilingFeatures);
        }
    }
    return s.usable ? &s : nullptr;
}

// Caller holds g_vk_cmd_mtx; `cmd` is outside a render pass. `mip` / `layer` are absolute (image) indices. A 3D image
// (0.2.27) is read one depth slice at a time through the blit path: `slice` is the slice of the mip level (~0u = the
// middle one), and the sample set lists it as its layer, with " [3D z=<slice>/<depth>]" added to `what`.
void record(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex, uint32_t mip, uint32_t layer, const std::string& what,
            bool changes_only = false, uint32_t slice = ~0u) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!cb || cb->cmd == VK_NULL_HANDLE || !tex || tex->vk_img.image == VK_NULL_HANDLE || tex->is_swapchain_image ||
        tex->tbuf_vk != VK_NULL_HANDLE ||
        (tex->vk_usage != 0 && !(tex->vk_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))) {
        return;
    }
    const VkImageLayout cur = tex->vk_img.current_layout;
    if (cur == VK_IMAGE_LAYOUT_UNDEFINED) return;  // contents undefined: nothing to sample
    const VkFormat fmt = tex->vk_img.format;
    uint32_t blk_bytes = 4, blk_dim = 1;
    vk_format_block_info(fmt, blk_bytes, blk_dim);
    const bool is3d = tex->img_3d || tex->vk_img.depth > 1;
    if (is3d) {
        if (slice == ~0u && layer > 0) slice = layer;  // an attachment slice of a 3D render target
        layer = 0;
    }
    if (blk_dim != 1 || blk_bytes > kSampleStride || mip >= tex->vk_img.mip_levels || layer >= tex->vk_img.array_layers) {
        return;
    }
    const uint32_t md = is3d ? std::max(1u, tex->vk_img.depth >> mip) : 1u;
    const uint32_t z = is3d ? (slice == ~0u ? md / 2 : std::min(slice, md - 1)) : 0u;
    std::lock_guard lock(g_mtx);
    if (!g_armed || g_recs.size() >= kMaxRecs) return;
    if (g_buf.buffer == VK_NULL_HANDLE) {
        if (!g_vk->create_buffer(static_cast<VkDeviceSize>(kMaxRecs) * kRecBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_buf) ||
            !g_buf.mapped) {
            MLR_LOGW(kTag, "PROBE: host-visible probe buffer unavailable, this probe records nothing");
            g_armed = false;
            return;
        }
    }
    const uint32_t mw = std::max(1u, tex->vk_img.width >> mip);
    const uint32_t mh = std::max(1u, tex->vk_img.height >> mip);
    const uint64_t base = static_cast<uint64_t>(g_recs.size()) * kRecBytes;
    std::memset(static_cast<uint8_t*>(g_buf.mapped) + base, 0, kRecBytes);
    const VkImageAspectFlags aspect = vk_format_is_depth(fmt)
                                          ? (fmt == VK_FORMAT_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : VK_IMAGE_ASPECT_DEPTH_BIT)
                                          : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageAspectFlags bar_aspect = aspect;
    if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT) {
        bar_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    Stage* stage = aspect == VK_IMAGE_ASPECT_COLOR_BIT ? stage_for(fmt) : nullptr;
    if (is3d && !stage) return;  // a 3D image is read through the blit path only (a 2D staging image of its format)
    VkCommandBuffer cmd = cb->cmd;
    // Only the sampled subresource changes layout (other mips/layers may rest in other layouts), and it returns
    // to the layout it was in, so the probe leaves the tracked state untouched.
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = tex->vk_img.image;
    ib.subresourceRange = {bar_aspect, mip, 1, layer, 1};
    ib.oldLayout = cur;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    if (stage) {
        // The staging image is rewritten whole, so it starts from UNDEFINED; the barrier still orders this write
        // after the previous sample set's read of it (an earlier command buffer runs first on the one queue).
        VkImageMemoryBarrier sb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        sb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.image = stage->img.image;
        sb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        sb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        sb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        sb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &sb);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
        blit.srcOffsets[0] = {0, 0, static_cast<int32_t>(z)};
        blit.srcOffsets[1] = {static_cast<int32_t>(mw), static_cast<int32_t>(mh), static_cast<int32_t>(z + 1)};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(kGrid), static_cast<int32_t>(kGrid), 1};
        vkCmdBlitImage(cmd, tex->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stage->img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        sb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        sb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &sb);
        VkBufferImageCopy whole{};  // tightly packed: kGrid texels per row, kGrid rows
        whole.bufferOffset = base;
        whole.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        whole.imageExtent = {kGrid, kGrid, 1};
        vkCmdCopyImageToBuffer(cmd, stage->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_buf.buffer, 1, &whole);
    } else {
        VkBufferImageCopy regions[kSamples];
        for (uint32_t j = 0; j < kGrid; ++j) {
            for (uint32_t i = 0; i < kGrid; ++i) {
                VkBufferImageCopy& r = regions[j * kGrid + i];
                r = {};
                r.bufferOffset = base + static_cast<uint64_t>(j * kGrid + i) * kSampleStride;
                r.imageSubresource = {aspect, mip, layer, 1};
                r.imageOffset = {static_cast<int32_t>(std::min(mw - 1, (2 * i + 1) * mw / (2 * kGrid))),
                                 static_cast<int32_t>(std::min(mh - 1, (2 * j + 1) * mh / (2 * kGrid))), 0};
                r.imageExtent = {1, 1, 1};
            }
        }
        vkCmdCopyImageToBuffer(cmd, tex->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_buf.buffer, kSamples,
                               regions);
    }
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.newLayout = cur;
    ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    VkMemoryBarrier mb2{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb2.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb2, 0, nullptr, 0,
                         nullptr);
    Rec rec;
    rec.cb = cb;
    rec.what = what;
    if (is3d) rec.what += " [3D z=" + std::to_string(z) + "/" + std::to_string(md) + "]";
    rec.tex_id = tex->gpu_id;
    rec.fmt = fmt;
    rec.w = mw;
    rec.h = mh;
    rec.mip = mip;
    rec.layer = is3d ? z : layer;
    rec.texel = blk_bytes;
    rec.stride = stage ? blk_bytes : kSampleStride;
    rec.changes_only = changes_only;
    g_recs.push_back(std::move(rec));
}

// --- What a pass reads (0.2.27, Frostpunk 2: only the interface is drawn, the world is black) ---------------------------
// In an on-demand probe, the textures and samplers a stage can reach (direct bindings and the descriptor tables of the
// top-level argument buffer) are collected at the first draw of every render pass and at every dispatch of a compute
// encoder. When a render pass ends with at most kPostMaxDraws draws (a full-screen pass: tonemapper, LUT, bloom,
// upscale, the UI composite...) one "PROBETEX" line describes them -- per texture where it is bound, the Metal texture
// type, size (with depth), format, mips / layers, the view, the bindless binding its slot was written to ("b3" = the 3D
// table) and its tracked layout; per sampler its filters and address modes -- and every texture is sampled like an
// attachment (16x16 grid; a 3D texture at k3dSlices depth slices). A compute encoder gets the same line and the same
// samples of its textures (only the sets that changed since the texture's previous set are logged).
constexpr uint32_t kPostMaxDraws = 4;
constexpr uint32_t kPostMaxPasses = 96;
constexpr uint32_t kBoundMax = 12;          // textures noted per pass / compute encoder
constexpr uint32_t kCsBoundMaxRecs = 1500;  // sample sets of compute-bound textures per probe
constexpr uint32_t k3dSlices = 3;
struct Bound {
    uint32_t slot = 0, generation = 0;
    const MlrMTLTexture* obj = nullptr;  // dereferenced only after the slot is checked live again
    std::string where;
};
struct BoundSet {
    std::vector<Bound> tex;
    std::string desc;     // the PROBETEX text: textures and samplers
    std::string shaders;  // stage tags
    std::vector<std::string> cbufs;  // PROBECB lines: the fragment stage's constant buffers (render passes only)
};
std::unordered_map<const void*, BoundSet> g_bound;  // by encoder; guarded by g_mtx
uint32_t g_post_passes = 0, g_cs_bound_recs = 0;   // guarded by g_mtx

const char* mtl_tex_type_name(uint32_t t) {
    static const char* kNames[] = {"1D", "1DArray", "2D", "2DArray", "2DMS", "Cube", "CubeArray", "3D", "2DMSArray",
                                   "TexBuffer"};
    return t < 10 ? kNames[t] : "?";
}

// Whether the armed probe takes PROBETEX notes (an on-demand probe only).
bool bound_on() {
    if (!active()) return false;
    std::lock_guard lock(g_mtx);
    return g_armed && g_on_demand;
}

// Adds what `a` reaches to `set` (the slots not already in it). Caller holds no Vulkan, bindless or probe lock.
void collect_bound(const StageArgs& a, const char* stage, BoundSet& set) {
    std::vector<std::pair<uint32_t, std::string>> tex;   // slot, where
    std::vector<std::pair<uint32_t, std::string>> smps;  // sampler slot, where
    auto add = [](std::vector<std::pair<uint32_t, std::string>>& v, uint32_t s, std::string w) {
        for (const auto& e : v) {
            if (e.first == s) return;
        }
        if (v.size() < 24) v.emplace_back(s, std::move(w));
    };
    const std::string st(stage);
    for (uint32_t i = 0; i < 64; ++i) {
        if (a.textures[i] != 0) add(tex, a.textures[i], st + "t" + std::to_string(i));
    }
    for (uint32_t i = 0; i < 16; ++i) {
        if (a.samplers[i] != 0) add(smps, a.samplers[i], st + "s" + std::to_string(i));
    }
    if (const uint64_t top = a.buffers[2]) {
        for (uint32_t q = 0; q < 16; ++q) {
            uint64_t table = 0;
            if (!read_gpu_qword(top + 8ull * q, table)) break;
            if (!table) continue;
            for (uint32_t i = 0; i < 32; ++i) {
                uint64_t id = 0;
                if (!read_gpu_qword(table + 24ull * i + 8, id)) break;
                const std::string w = st + "+" + std::to_string(8 * q) + "[" + std::to_string(i) + "]";
                if (id >= 0x10000001ULL && id - 0x10000001ULL < kMaxBindlessTextures) {
                    add(tex, static_cast<uint32_t>(id - 0x10000001ULL), w);
                } else if (id >= 0x20000001ULL && id - 0x20000001ULL < kMaxBindlessSamplers) {
                    add(smps, static_cast<uint32_t>(id - 0x20000001ULL), w);
                }
            }
        }
    }
    static const char* kLayoutShort[] = {"UNDEF", "GENERAL", "COLOR_ATT", "DS_ATT", "DS_RO", "SHADER_RO", "XFER_SRC",
                                         "XFER_DST", "PREINIT"};
    std::lock_guard lock(g_bindless_mtx);
    for (auto& [slot, where] : tex) {
        bool dup = false;
        for (const Bound& b : set.tex) dup = dup || b.slot == slot;
        if (dup) continue;
        const SlotDiag* d = slot_diag_locked(0x10000001ULL + slot);
        char b[320];
        if (!d || d->state != 1 || !d->obj) {
            std::snprintf(b, sizeof(b), " | %s slot %u %s", where.c_str(), slot,
                          !d ? "OUT-OF-TABLE" : d->state == 2 ? "RELEASED" : d->state == 3 ? "reset" : "never registered");
            if (set.desc.size() < 3000) set.desc += b;
            continue;
        }
        const MlrMTLTexture* t = d->obj;
        const auto& img = t->vk_img;
        const bool is3d = t->img_3d || img.depth > 1;
        auto bind = [](uint8_t v) -> std::string {
            if (v == 0) return "-";
            if (v == 0xFF) return "OVER-TABLE";
            return "b" + std::to_string(v - 1);
        };
        const int lay = static_cast<int>(img.current_layout);
        std::snprintf(b, sizeof(b),
                      " | %s id=%llx MTL %s(type %u fmt %u) vk %s fmt %d %ux%ux%u mips %u layers %u view@%u+%u%s "
                      "sampled %s storage %s layout %s%s",
                      where.c_str(), static_cast<unsigned long long>(0x10000001ULL + slot),
                      mtl_tex_type_name(static_cast<uint32_t>(t->texture_type)), static_cast<unsigned>(t->texture_type),
                      static_cast<unsigned>(t->mtl_pixel_format), is3d ? "3D" : (img.array_layers > 1 ? "2Darr" : "2D"),
                      static_cast<int>(img.format), img.width, img.height, std::max(1u, img.depth), img.mip_levels,
                      img.array_layers, t->view_base_mip, t->view_levels,
                      t->tbuf_bpp || t->tbuf_vk != VK_NULL_HANDLE ? " TEXBUF" : "", bind(d->sampled_binding).c_str(),
                      bind(d->storage_binding).c_str(),
                      lay >= 0 && lay <= 8 ? kLayoutShort[lay] : std::to_string(lay).c_str(),
                      d->generation > 1 ? (" gen" + std::to_string(d->generation)).c_str() : "");
        if (set.desc.size() < 3000) set.desc += b;
        if (set.tex.size() < kBoundMax) set.tex.push_back({slot, d->generation, t, std::move(where)});
    }
    for (auto& [slot, where] : smps) {
        const SamplerDiag* s = sampler_diag_locked(0x20000001ULL + slot);
        char b[200];
        if (!s || !s->used) {
            std::snprintf(b, sizeof(b), " | %s sampler slot %u (no state recorded)", where.c_str(), slot);
        } else {
            static const char* kAddr[] = {"clamp", "mirrorclamp", "repeat", "mirror", "zero", "border"};
            auto an = [](uint8_t v) { return v < 6 ? kAddr[v] : "?"; };
            std::snprintf(b, sizeof(b), " | %s sampler %u min/mag/mip %u/%u/%u addr %s/%s/%s cmp %u aniso %u%s",
                          where.c_str(), slot, s->min_filter, s->mag_filter, s->mip_filter, an(s->s_addr),
                          an(s->t_addr), an(s->r_addr), s->compare_fn, s->aniso, s->cmp_twin ? " +cmp" : "");
        }
        if (set.desc.size() < 3000) set.desc += b;
    }
}

// --- Constant buffers of a full-screen pass (0.2.67, Palworld: distance fog much weaker than on the Mac/Windows) ------
// The fragment stage's buffer slots 0..15 as the shader sees them (the translator's rule: a slot value whose high word
// is below 256 and that is not a small offset is an address; a small one, below 2^19 with a zero high word, is an offset
// from the null buffer's address), and the first kCbFloats words of each as floats, read on the CPU at encode time. The game
// writes a pass's uniforms before it encodes the pass, so these are the values the draw reads. With the fragment shader
// (work/air_corpus) this lets a full-screen pass (fog, tonemapper) be recomputed by hand from the probed inputs.
constexpr uint32_t kCbFloats = 320;     // 1280 bytes of each buffer
constexpr uint32_t kCbLineFloats = 64;  // per PROBECB line
std::vector<std::string> fs_constant_buffers(const StageArgs& a) {
    std::vector<std::string> out;
    const uint64_t base = g_null_bda;  // the shaders' base for small slot values (PushConstantsData::null_bda)
    for (uint32_t i = 0; i < 16; ++i) {
        const uint64_t v = a.buffers[i];
        if (!v) continue;
        const uint32_t lo = static_cast<uint32_t>(v), hi = static_cast<uint32_t>(v >> 32);
        const bool direct = hi < 256 && (hi != 0 || lo >= 524288u);
        const uint64_t addr = direct ? v
                                     : ((base & 0xFFFFFFFF00000000ULL) |
                                        static_cast<uint32_t>(static_cast<uint32_t>(base) + (lo & 524287u)));
        std::string label;
        uint64_t q = 0;
        char b[96];
        std::snprintf(b, sizeof(b), "fsb%u=%llx%s", i, static_cast<unsigned long long>(v), direct ? "" : "(+null)");
        std::string line = b;
        if (!read_gpu_qword(addr, q, &label)) {
            line += " not in a mapped buffer";
            out.push_back(std::move(line));
            continue;
        }
        line += " '" + label.substr(0, 40) + "'";
        for (uint32_t k = 0; k < kCbFloats; k += 2) {
            if (k % kCbLineFloats == 0) {
                if (k) {
                    out.push_back(std::move(line));
                    line = "fsb" + std::to_string(i);
                }
                std::snprintf(b, sizeof(b), " +%u:", 4 * k);
                line += b;
            }
            if (!read_gpu_qword(addr + 4ull * k, q)) break;
            float f[2];
            std::memcpy(f, &q, 8);
            std::snprintf(b, sizeof(b), " %g %g", static_cast<double>(f[0]), static_cast<double>(f[1]));
            line += b;
        }
        out.push_back(std::move(line));
    }
    return out;
}

// The first draw of a probed render pass (probe_log_draw): its fragment stage's textures and samplers.
void note_pass(const void* enc, const StageArgs& fs, const std::string& shaders) {
    if (!bound_on()) return;
    {
        std::lock_guard lock(g_mtx);
        if (g_bound.count(enc) || g_post_passes >= kPostMaxPasses) return;
    }
    BoundSet set;
    set.shaders = shaders;
    collect_bound(fs, "fs", set);
    set.cbufs = fs_constant_buffers(fs);
    std::lock_guard lock(g_mtx);
    g_bound.emplace(enc, std::move(set));
}

// Every dispatch of a compute encoder in the probed frame: the textures and samplers it binds, merged per encoder.
void note_dispatch(const void* enc, const StageArgs& cs, const std::string& tag) {
    if (!bound_on()) return;
    BoundSet add;
    {
        std::lock_guard lock(g_mtx);
        auto it = g_bound.find(enc);
        if (it != g_bound.end()) {
            if (it->second.shaders.find(tag) != std::string::npos) return;  // this kernel was seen in this encoder
            add.tex = it->second.tex;  // so that collect_bound skips the slots already there
        }
    }
    const size_t had = add.tex.size();
    collect_bound(cs, "cs", add);
    std::lock_guard lock(g_mtx);
    BoundSet& set = g_bound[enc];
    set.shaders += (set.shaders.empty() ? "" : " ") + tag;
    for (size_t i = had; i < add.tex.size() && set.tex.size() < kBoundMax; ++i) set.tex.push_back(add.tex[i]);
    if (set.desc.size() < 3000) set.desc += add.desc;
}

// Takes the notes of `enc` and samples them into `cb` (outside any pass). `post` false = a render pass that is not
// full-screen: its notes are dropped. Caller holds g_vk_cmd_mtx exclusively.
void sample_bound(MlrMTLCommandBuffer* cb, const void* enc, bool compute, uint32_t pass, uint32_t draws, bool post,
                  const std::string& pd) MLR_REQUIRES(g_vk_cmd_mtx) {
    BoundSet set;
    std::vector<MlrMTLTexture*> watch;
    {
        std::lock_guard lock(g_mtx);
        auto it = g_bound.find(enc);
        if (it == g_bound.end()) return;
        set = std::move(it->second);
        g_bound.erase(it);
        if (!g_armed || !post) return;
        if (!compute) ++g_post_passes;
        if (compute && g_cs_bound_recs >= kCsBoundMaxRecs) return;
        watch = g_watch;
    }
    MLR_LOGI(kTag, "PROBETEX f=%llu %s#%u (%u %s) %s:%s", static_cast<unsigned long long>(g_frame.load()),
             compute ? "cs" : "pass", pass, draws, compute ? "dispatches" : "draws", set.shaders.c_str(),
             set.desc.empty() ? " (nothing bound)" : set.desc.c_str());
    for (const std::string& cb : set.cbufs) {
        MLR_LOGI(kTag, "PROBECB f=%llu pass#%u %s", static_cast<unsigned long long>(g_frame.load()), pass, cb.c_str());
    }
    {
        // Still the same live textures (the game cannot release them while the pass is recorded, but check).
        std::lock_guard lock(g_bindless_mtx);
        set.tex.erase(std::remove_if(set.tex.begin(), set.tex.end(),
                                     [](const Bound& b) {
                                         const SlotDiag* d = slot_diag_locked(0x10000001ULL + b.slot);
                                         return !d || d->state != 1 || d->generation != b.generation || d->obj != b.obj;
                                     }),
                      set.tex.end());
    }
    uint32_t n = 0;
    for (const Bound& b : set.tex) {
        auto* t = const_cast<MlrMTLTexture*>(b.obj);
        if (compute && std::find(watch.begin(), watch.end(), t) != watch.end()) continue;  // the watch samples it
        const bool is3d = t->img_3d || t->vk_img.depth > 1;
        const std::string what = (compute ? "cs#" : "pass#") + std::to_string(pass) + " INPUT " + b.where + " " +
                                 (compute ? set.shaders : pd);
        if (is3d) {
            const uint32_t md = std::max(1u, t->vk_img.depth >> t->view_base_mip);
            for (uint32_t k = 0; k < k3dSlices; ++k) {
                record(cb, t, t->view_base_mip, 0, what, compute, (2 * k + 1) * md / (2 * k3dSlices));
                ++n;
            }
        } else {
            record(cb, t, t->view_base_mip, t->view_base_layer, what, compute);
            ++n;
        }
    }
    if (compute) {
        std::lock_guard lock(g_mtx);
        g_cs_bound_recs += n;
    }
}

// --- Render-target dump (0.1.96, white outline hunt in Control / Lies of P) ------------------------------------------
// <log dir>/machlator_rtdump: like machlator_probe (its first line is the label) it probes the next frame, and in
// addition copies WHOLE images into one host-visible buffer: every colour attachment after each render pass (and the
// fragment textures of the swapchain pass), and after each compute encoder the large storage textures (the probe's
// watch list) that its dispatches bind. Full resolution; halved (nearest) above kRdHalfAbove bytes or with the word
// "half". When the frame is done the copies are written in queue order to <log dir>/machlator_rtdump_f<frame>_<label>/
// as NNN_<rp|cs><pass>_<what>.mrt (RdFileHeader + raw texels in the image's own VkFormat; a compute copy identical to
// the previous copy of the same texture is listed in index.txt but not written); tools/rtdump_view.py makes PNGs and
// an HTML page of them. Words after the first line, any order: "depth" (depth attachments too), "half", "nocs" / "norp"
// (no compute / render pass copies), "from=N" "to=N" (probe pass numbers: pass#N / cs#N of the PROBE lines),
// "max=N" (copies, default 64, at most 256), "minw=N" (narrower images are skipped, default 128).
constexpr const char* kRdCommandFile = "machlator_rtdump";
constexpr uint64_t kRdHalfAbove = 8ull << 20;
struct RdOpts {
    bool depth = false, half = false, cs = true, rp = true;
    uint32_t from = 0, to = ~0u, max = 64, min_w = 128;
};
struct RdRec {
    const void* cb = nullptr;
    uint64_t submit_seq = 0;
    uint64_t off = 0, bytes = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, src_w = 0, src_h = 0, texel = 0, pass = 0, mip = 0, layer = 0;
    bool depth = false, halved = false, compute = false;
    uint64_t tex_id = 0;
    std::string what;
};
// Written in front of the texels of every .mrt file (little endian, 256 bytes).
struct RdFileHeader {
    char magic[4];             // "MLRT"
    uint32_t version;          // 1
    uint32_t header_bytes;     // sizeof(RdFileHeader)
    uint32_t vk_format;        // VkFormat of the texels (depth: the depth aspect, 4 bytes = float or D24 in 32 bits)
    uint32_t width, height;    // of the texels in the file
    uint32_t texel_bytes;      // rows are width * texel_bytes, tightly packed
    uint32_t flags;            // 1 = depth aspect, 2 = halved (nearest), 4 = compute snapshot
    uint32_t src_width, src_height, mip, layer;
    uint32_t pass;             // probe pass number (pass#N / cs#N)
    uint32_t index;            // position in queue order
    uint64_t submit_seq;
    uint64_t tex_id;           // bindless texture id
    char what[184];            // description, NUL-terminated
};
static_assert(sizeof(RdFileHeader) == 256, "RdFileHeader layout");
std::atomic<bool> g_rd_on{false};  // the armed probe also dumps (set / cleared under g_mtx)
RdOpts g_rd_opts;                  // guarded by g_mtx
std::vector<RdRec> g_rd_recs;      // guarded by g_mtx
vk::VkAllocatedBuffer g_rd_buf{};  // guarded by g_mtx
uint64_t g_rd_used = 0;
uint32_t g_rd_over_count = 0, g_rd_over_budget = 0;
bool g_rd_alloc_failed = false;
std::unordered_map<uint64_t, Stage> g_rd_half;  // halving staging images by (VkFormat, w, h), guarded by g_mtx
std::atomic<bool> g_rd_writing{false};          // the writer thread still reads g_rd_buf
bool g_rd_free_pending = false;                 // g_rd_buf / g_rd_half are freed once the writer is done (g_mtx)
bool g_req_rd = false;                          // guarded by g_req_mtx
RdOpts g_req_rd_opts;

bool rd_on() { return g_rd_on.load(std::memory_order_relaxed) && active(); }

// Halving staging image of a colour format; null when the driver cannot blit the format. Caller holds g_mtx.
Stage* rd_half_stage(VkFormat fmt, uint32_t w, uint32_t h) {
    const uint64_t key = (static_cast<uint64_t>(fmt) << 40) ^ (static_cast<uint64_t>(w) << 20) ^ h;
    auto [it, fresh] = g_rd_half.try_emplace(key);
    Stage& s = it->second;
    if (fresh) {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(g_vk->physical_device(), fmt, &fp);
        const VkFormatFeatureFlags need = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        s.usable = g_rd_half.size() <= 32 && (fp.optimalTilingFeatures & need) == need &&
                   g_vk->create_image(w, h, 1, 1, fmt, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT, s.img);
    }
    return s.usable ? &s : nullptr;
}

// Copies the whole subresource (mip, layer) of `tex` into the dump buffer. Caller holds g_vk_cmd_mtx exclusively and
// is outside a render pass (as for record()).
void rd_capture(MlrMTLCommandBuffer* cb, MlrMTLTexture* tex, uint32_t mip, uint32_t layer, uint32_t pass,
                const std::string& what, bool compute) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!cb || cb->cmd == VK_NULL_HANDLE || !tex || tex->vk_img.image == VK_NULL_HANDLE || tex->is_swapchain_image ||
        tex->tbuf_vk != VK_NULL_HANDLE || tex->vk_img.depth > 1 ||
        (tex->vk_usage != 0 && !(tex->vk_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))) {
        return;
    }
    const VkImageLayout cur = tex->vk_img.current_layout;
    if (cur == VK_IMAGE_LAYOUT_UNDEFINED) return;
    const VkFormat fmt = tex->vk_img.format;
    if (fmt == VK_FORMAT_S8_UINT) return;
    const bool depth = vk_format_is_depth(fmt);
    uint32_t blk_bytes = 4, blk_dim = 1;
    vk_format_block_info(fmt, blk_bytes, blk_dim);
    if (blk_dim != 1 || mip >= tex->vk_img.mip_levels || layer >= tex->vk_img.array_layers) return;
    const uint32_t texel =
        depth ? ((fmt == VK_FORMAT_D16_UNORM || fmt == VK_FORMAT_D16_UNORM_S8_UINT) ? 2u : 4u) : blk_bytes;
    if (texel == 0 || texel > 16) return;
    const uint32_t mw = std::max(1u, tex->vk_img.width >> mip);
    const uint32_t mh = std::max(1u, tex->vk_img.height >> mip);
    std::lock_guard lock(g_mtx);
    if (!g_armed || !g_rd_on.load(std::memory_order_relaxed)) return;
    const RdOpts& o = g_rd_opts;
    if ((depth && !o.depth) || (compute ? !o.cs : !o.rp) || mw < o.min_w || mh < 16 || pass < o.from || pass > o.to) {
        return;
    }
    if (g_rd_recs.size() >= o.max) {
        ++g_rd_over_count;
        return;
    }
    if (g_rd_buf.buffer == VK_NULL_HANDLE) {
        if (g_rd_alloc_failed) return;
        for (uint64_t mib : {256ull, 160ull, 96ull, 48ull}) {
            if (g_vk->create_buffer(mib << 20, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                    g_rd_buf) &&
                g_rd_buf.mapped) {
                break;
            }
            if (g_rd_buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_rd_buf);
            g_rd_buf = {};
        }
        if (g_rd_buf.buffer == VK_NULL_HANDLE) {
            g_rd_alloc_failed = true;
            MLR_LOGW(kTag, "RTDUMP: no host-visible buffer of 48 MiB or more: this dump copies nothing");
            return;
        }
        MLR_LOGI(kTag, "RTDUMP: %llu MiB dump buffer", static_cast<unsigned long long>(g_rd_buf.size >> 20));
    }
    bool halve = !depth && mw >= 2 && mh >= 2 &&
                 (o.half || static_cast<uint64_t>(mw) * mh * texel > kRdHalfAbove);
    Stage* hs = halve ? rd_half_stage(fmt, mw / 2, mh / 2) : nullptr;
    if (!hs) halve = false;
    const uint32_t ow = halve ? mw / 2 : mw, oh = halve ? mh / 2 : mh;
    // Buffer offsets: a multiple of the texel size (vkCmdCopyImageToBuffer) and of 16.
    uint64_t align = 16;
    while (align % texel != 0) align += 16;
    const uint64_t off = (g_rd_used + align - 1) / align * align;
    const uint64_t bytes = static_cast<uint64_t>(ow) * oh * texel;
    if (off + bytes > g_rd_buf.size) {
        ++g_rd_over_budget;
        return;
    }
    const VkImageAspectFlags aspect = depth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageAspectFlags bar_aspect = aspect;
    if (fmt == VK_FORMAT_D24_UNORM_S8_UINT || fmt == VK_FORMAT_D32_SFLOAT_S8_UINT || fmt == VK_FORMAT_D16_UNORM_S8_UINT) {
        bar_aspect = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }
    VkCommandBuffer cmd = cb->cmd;
    VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    ib.image = tex->vk_img.image;
    ib.subresourceRange = {bar_aspect, mip, 1, layer, 1};
    ib.oldLayout = cur;
    ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    VkBufferImageCopy region{};
    region.bufferOffset = off;
    region.imageExtent = {ow, oh, 1};
    if (halve) {
        VkImageMemoryBarrier sb{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        sb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        sb.image = hs->img.image;
        sb.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        sb.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        sb.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        sb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &sb);
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, mip, layer, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(ow * 2), static_cast<int32_t>(oh * 2), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(ow), static_cast<int32_t>(oh), 1};
        vkCmdBlitImage(cmd, tex->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, hs->img.image,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_NEAREST);
        sb.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        sb.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        sb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        sb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                             nullptr, 1, &sb);
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        vkCmdCopyImageToBuffer(cmd, hs->img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_rd_buf.buffer, 1, &region);
    } else {
        region.imageSubresource = {aspect, mip, layer, 1};
        vkCmdCopyImageToBuffer(cmd, tex->vk_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_rd_buf.buffer, 1,
                               &region);
    }
    ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    ib.newLayout = cur;
    ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &ib);
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                         nullptr);
    RdRec r;
    r.cb = cb;
    r.off = off;
    r.bytes = bytes;
    r.fmt = fmt;
    r.w = ow;
    r.h = oh;
    r.src_w = mw;
    r.src_h = mh;
    r.texel = texel;
    r.pass = pass;
    r.mip = mip;
    r.layer = layer;
    r.depth = depth;
    r.halved = halve;
    r.compute = compute;
    r.tex_id = tex->gpu_id;
    r.what = what;
    g_rd_recs.push_back(std::move(r));
    g_rd_used = off + bytes;
}

// Appends `name` to a fixed list of distinct names ("a b c"); quietly stops when full.
void rd_add_name(char* list, size_t cap, const std::string& name) {
    if (name.empty() || std::strstr(list, name.c_str())) return;
    const size_t used = std::strlen(list);
    if (used + name.size() + 2 > cap) return;
    std::snprintf(list + used, cap - used, "%s%s", used ? " " : "", name.c_str());
}
std::string rd_fn_name(const MlrMTLFunction* fn) {
    if (!fn) return std::string();
    std::string tag = trace_fn_tag(fn);
    const size_t colon = tag.find(':');
    if (colon != std::string::npos) tag = tag.substr(colon + 1, 6);  // short hash
    return (fn->meta.name.empty() ? std::string("fn") : fn->meta.name.substr(0, 40)) + "-" + tag;
}

// Bindless slots of the textures in the descriptor tables of `a` (as bound_textures). Diagnostics only.
void rd_table_slots(const StageArgs& a, uint32_t* slots, uint32_t& n, uint32_t cap) {
    auto add = [&](uint32_t s) {
        for (uint32_t i = 0; i < n; ++i) {
            if (slots[i] == s) return;
        }
        if (n < cap) slots[n++] = s;
    };
    for (uint32_t i = 0; i < 64; ++i) {
        if (a.textures[i] != 0) add(a.textures[i]);
    }
    const uint64_t top = a.buffers[2];
    if (!top) return;
    for (uint32_t q = 0; q < 16; ++q) {
        uint64_t table = 0;
        if (!read_gpu_qword(top + 8ull * q, table)) break;
        if (!table) continue;
        for (uint32_t i = 0; i < 32; ++i) {
            uint64_t id = 0;
            if (!read_gpu_qword(table + 24ull * i + 8, id)) break;
            if (id < 0x10000001ULL || id - 0x10000001ULL >= kMaxBindlessTextures) continue;
            add(static_cast<uint32_t>(id - 0x10000001ULL));
        }
    }
}

// After a compute encoder of a dumped frame: the watched storage textures its dispatches bind. Caller holds
// g_vk_cmd_mtx exclusively (cenc_end_encoding).
void rd_after_compute(MlrMTLCommandBuffer* cb, uint32_t pass, const char* names, const uint32_t* slots, uint32_t n)
    MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!rd_on() || n == 0) return;
    std::vector<MlrMTLTexture*> watch;
    {
        std::lock_guard lock(g_mtx);
        watch = g_watch;
    }
    for (MlrMTLTexture* t : watch) {
        const uint32_t slot = static_cast<uint32_t>(t->gpu_id - 0x10000001ULL);
        bool bound = false;
        for (uint32_t i = 0; i < n && !bound; ++i) bound = slots[i] == slot;
        if (!bound) continue;
        char d[64];
        std::snprintf(d, sizeof(d), "cs%u_%ux%u_", pass, t->vk_img.width, t->vk_img.height);
        rd_capture(cb, t, 0, 0, pass, d + std::string(names), true);
    }
}

uint64_t rd_hash(const uint8_t* p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint64_t i = 0; i < n; i += 8) {
        uint64_t v = 0;
        std::memcpy(&v, p + i, std::min<uint64_t>(8, n - i));
        h = (h ^ v) * 0x100000001b3ULL;
    }
    return h;
}

// Writer thread: one .mrt file per copy, in queue order, and index.txt. Reads the mapped dump buffer, which on_present
// frees after g_rd_writing went false.
void rd_write(std::string dir, uint64_t frame, std::string label, std::vector<RdRec> recs, const uint8_t* data,
              uint32_t over_count, uint32_t over_budget) {
    ::mkdir(dir.c_str(), 0775);
    FILE* idx = std::fopen((dir + "/index.txt").c_str(), "w");
    if (idx) {
        std::fprintf(idx, "# machlator rtdump: frame %llu, label %s, %zu copies in queue order (%u over the count limit, "
                     "%u over the buffer); columns: index file pass kind VkFormat w h src_w src_h what\n",
                     static_cast<unsigned long long>(frame), label.c_str(), recs.size(), over_count, over_budget);
    }
    std::unordered_map<uint64_t, uint64_t> last_hash;  // tex id -> hash of its previous copy
    uint32_t written = 0, same = 0;
    for (uint32_t i = 0; i < recs.size(); ++i) {
        const RdRec& r = recs[i];
        const uint8_t* p = data + r.off;
        const uint64_t h = rd_hash(p, r.bytes);
        auto [it, fresh] = last_hash.try_emplace(r.tex_id, h);
        const bool unchanged = !fresh && it->second == h && r.compute;
        it->second = h;
        std::string name;
        for (char c : r.what) {
            const unsigned char u = static_cast<unsigned char>(c);
            name += (std::isalnum(u) || c == '-' || c == '_') ? c : '_';
            if (name.size() >= 90) break;
        }
        char fname[160];
        std::snprintf(fname, sizeof(fname), "%03u_%s.mrt", i, name.c_str());
        if (idx) {
            std::fprintf(idx, "%u %s %u %s %d %u %u %u %u %s%s\n", i, unchanged ? "=" : fname, r.pass,
                         r.compute ? "cs" : (r.depth ? "depth" : "rp"), static_cast<int>(r.fmt), r.w, r.h, r.src_w,
                         r.src_h, r.what.c_str(), unchanged ? " (unchanged since its previous copy: not written)" : "");
        }
        if (unchanged) {
            ++same;
            continue;
        }
        RdFileHeader hd{};
        std::memcpy(hd.magic, "MLRT", 4);
        hd.version = 1;
        hd.header_bytes = sizeof(RdFileHeader);
        hd.vk_format = static_cast<uint32_t>(r.fmt);
        hd.width = r.w;
        hd.height = r.h;
        hd.texel_bytes = r.texel;
        hd.flags = (r.depth ? 1u : 0u) | (r.halved ? 2u : 0u) | (r.compute ? 4u : 0u);
        hd.src_width = r.src_w;
        hd.src_height = r.src_h;
        hd.mip = r.mip;
        hd.layer = r.layer;
        hd.pass = r.pass;
        hd.index = i;
        hd.submit_seq = r.submit_seq;
        hd.tex_id = r.tex_id;
        std::snprintf(hd.what, sizeof(hd.what), "%s", r.what.c_str());
        FILE* f = std::fopen((dir + "/" + fname).c_str(), "wb");
        if (!f) {
            MLR_LOGW(kTag, "RTDUMP: cannot write %s/%s (errno %d)", dir.c_str(), fname, errno);
            continue;
        }
        std::fwrite(&hd, sizeof(hd), 1, f);
        std::fwrite(p, 1, r.bytes, f);
        std::fclose(f);
        ++written;
    }
    if (idx) std::fclose(idx);
    MLR_LOGI(kTag, "RTDUMP f=%llu: %u files written to %s (%u unchanged compute copies left out, %u copies over the "
             "count limit, %u over the buffer) -- adb pull the folder, then tools/rtdump_view.py <folder>",
             static_cast<unsigned long long>(frame), written, dir.c_str(), same, over_count, over_budget);
    g_rd_writing.store(false, std::memory_order_release);
}

// Caller holds g_submit_mtx (cb_commit, after submit_seq was assigned; in either mode of g_vk_cmd_mtx since
// 2026-11-30: commits while the probed frame is recorded still hold it exclusively, later ones of that frame's
// command buffers may not). Bookkeeping under g_mtx only.
void on_commit(MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_submit_mtx) {
    std::lock_guard lock(g_mtx);
    if (!g_armed) return;
    for (Rec& r : g_recs) {
        if (r.cb == cb && r.submit_seq == 0) r.submit_seq = cb->submit_seq;
    }
    for (RdRec& r : g_rd_recs) {
        if (r.cb == cb && r.submit_seq == 0) r.submit_seq = cb->submit_seq;
    }
    for (DpPass& p : g_dp) {
        if (p.cb == cb && p.submit_seq == 0) p.submit_seq = cb->submit_seq;
    }
}

// The probed frame is done (caller holds g_mtx): one PIXELS line per 16 draws of every counted pass, in queue order.
void dp_flush(uint64_t frame, uint64_t done) {
    if (g_dp.empty()) return;
    std::stable_sort(g_dp.begin(), g_dp.end(), [](const DpPass& a, const DpPass& b) {
        return (a.submit_seq ? a.submit_seq : ~0ULL) < (b.submit_seq ? b.submit_seq : ~0ULL);
    });
    uint32_t passes = 0, draws = 0, zero = 0, late = 0;
    std::vector<uint64_t> res;
    for (DpPass& p : g_dp) {
        if (p.submit_seq == 0 || p.submit_seq > done) {
            ++late;
            ++g_dp_leaked;  // the GPU may still write it: never destroyed
            continue;
        }
        const uint32_t n = static_cast<uint32_t>(p.draws.size());
        if (n) {
            res.assign(n, 0);
            const VkResult vr = vkGetQueryPoolResults(g_vk->device(), p.pool, 0, n, n * sizeof(uint64_t), res.data(),
                                                      sizeof(uint64_t), VK_QUERY_RESULT_64_BIT);
            ++passes;
            uint32_t pz = 0;
            for (uint32_t i = 0; i < n; ++i) pz += res[i] == 0;
            draws += n;
            zero += pz;
            std::string line;
            char b[64];
            for (uint32_t i = 0; i < n; ++i) {
                line += " | #" + std::to_string(i + 1) + " " + p.draws[i].what;
                if (p.draws[i].count) {
                    std::snprintf(b, sizeof(b), " n=%llu", static_cast<unsigned long long>(p.draws[i].count));
                    line += b;
                }
                std::snprintf(b, sizeof(b), " -> %llu", static_cast<unsigned long long>(res[i]));
                line += b;
                if ((i + 1) % 16 == 0 || i + 1 == n) {
                    MLR_LOGI(kTag, "PIXELS f=%llu pass#%u %ux%u draws %u-%u of %u (%u with 0 samples)%s%s",
                             static_cast<unsigned long long>(frame), p.pass, p.w, p.h, i / 16 * 16 + 1, i + 1, n, pz,
                             vr == VK_SUCCESS ? "" : " [results not ready]", line.c_str());
                    line.clear();
                }
            }
        }
        vkDestroyQueryPool(g_vk->device(), p.pool, nullptr);
    }
    MLR_LOGI(kTag, "PIXELS f=%llu: %u passes, %u draws counted, %u of them with 0 samples; %u passes not completed in "
             "time (their pools are kept: %u in the run)", static_cast<unsigned long long>(frame), passes, draws, zero,
             late, g_dp_leaked);
    g_dp.clear();
}

float half_to_f(uint16_t h) {
    const uint32_t s = (h >> 15) & 1, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    float v;
    if (e == 0) v = std::ldexp(static_cast<float>(m), -24);
    else if (e == 31) v = m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    else v = std::ldexp(static_cast<float>(m | 0x400), static_cast<int>(e) - 25);
    return s ? -v : v;
}
// Unsigned small floats of B10G11R11 (5-bit exponent, `mb` mantissa bits).
float ufloat_to_f(uint32_t bits, uint32_t mb) {
    const uint32_t e = bits >> mb, m = bits & ((1u << mb) - 1);
    if (e == 0) return std::ldexp(static_cast<float>(m), -14 - static_cast<int>(mb));
    if (e == 31) return m ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    return std::ldexp(static_cast<float>(m | (1u << mb)), static_cast<int>(e) - 15 - static_cast<int>(mb));
}

// Decodes one texel into up to 4 channels; returns the channel count (0 = format not decoded).
uint32_t decode(VkFormat f, const uint8_t* p, float out[4]) {
    uint32_t u32 = 0;
    std::memcpy(&u32, p, 4);
    auto u8 = [&](int i) { return static_cast<float>(p[i]); };
    auto s8 = [&](int i) { return static_cast<float>(static_cast<int8_t>(p[i])); };
    auto u16 = [&](int i) { uint16_t v; std::memcpy(&v, p + 2 * i, 2); return v; };
    auto s16 = [&](int i) { int16_t v; std::memcpy(&v, p + 2 * i, 2); return static_cast<float>(v); };
    auto f32 = [&](int i) { float v; std::memcpy(&v, p + 4 * i, 4); return v; };
    auto u32i = [&](int i) { uint32_t v; std::memcpy(&v, p + 4 * i, 4); return static_cast<float>(v); };
    auto s32i = [&](int i) { int32_t v; std::memcpy(&v, p + 4 * i, 4); return static_cast<float>(v); };
    switch (f) {
        case VK_FORMAT_R8_UNORM: case VK_FORMAT_R8_SRGB: out[0] = u8(0) / 255.f; return 1;
        case VK_FORMAT_R8_SNORM: out[0] = s8(0) / 127.f; return 1;
        case VK_FORMAT_R8_UINT: case VK_FORMAT_S8_UINT: out[0] = u8(0); return 1;
        case VK_FORMAT_R8_SINT: out[0] = s8(0); return 1;
        case VK_FORMAT_R8G8_UNORM: case VK_FORMAT_R8G8_SRGB: for (int i = 0; i < 2; ++i) out[i] = u8(i) / 255.f; return 2;
        case VK_FORMAT_R8G8_SNORM: for (int i = 0; i < 2; ++i) out[i] = s8(i) / 127.f; return 2;
        case VK_FORMAT_R8G8_UINT: for (int i = 0; i < 2; ++i) out[i] = u8(i); return 2;
        case VK_FORMAT_R8G8_SINT: for (int i = 0; i < 2; ++i) out[i] = s8(i); return 2;
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: for (int i = 0; i < 4; ++i) out[i] = u8(i) / 255.f; return 4;
        case VK_FORMAT_R8G8B8A8_SNORM: for (int i = 0; i < 4; ++i) out[i] = s8(i) / 127.f; return 4;
        case VK_FORMAT_R8G8B8A8_UINT: for (int i = 0; i < 4; ++i) out[i] = u8(i); return 4;
        case VK_FORMAT_R8G8B8A8_SINT: for (int i = 0; i < 4; ++i) out[i] = s8(i); return 4;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB:
            out[0] = u8(2) / 255.f; out[1] = u8(1) / 255.f; out[2] = u8(0) / 255.f; out[3] = u8(3) / 255.f; return 4;
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
            out[0] = (u32 & 0x3FF) / 1023.f; out[1] = ((u32 >> 10) & 0x3FF) / 1023.f;
            out[2] = ((u32 >> 20) & 0x3FF) / 1023.f; out[3] = (u32 >> 30) / 3.f; return 4;
        case VK_FORMAT_A2B10G10R10_UINT_PACK32:
            out[0] = static_cast<float>(u32 & 0x3FF); out[1] = static_cast<float>((u32 >> 10) & 0x3FF);
            out[2] = static_cast<float>((u32 >> 20) & 0x3FF); out[3] = static_cast<float>(u32 >> 30); return 4;
        case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
            out[2] = (u32 & 0x3FF) / 1023.f; out[1] = ((u32 >> 10) & 0x3FF) / 1023.f;
            out[0] = ((u32 >> 20) & 0x3FF) / 1023.f; out[3] = (u32 >> 30) / 3.f; return 4;
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
            out[0] = ufloat_to_f(u32 & 0x7FF, 6); out[1] = ufloat_to_f((u32 >> 11) & 0x7FF, 6);
            out[2] = ufloat_to_f(u32 >> 22, 5); return 3;
        case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: {
            const float sc = std::ldexp(1.0f, static_cast<int>(u32 >> 27) - 15 - 9);
            out[0] = (u32 & 0x1FF) * sc; out[1] = ((u32 >> 9) & 0x1FF) * sc; out[2] = ((u32 >> 18) & 0x1FF) * sc; return 3;
        }
        case VK_FORMAT_R16_UNORM: case VK_FORMAT_D16_UNORM: out[0] = u16(0) / 65535.f; return 1;
        case VK_FORMAT_R16_SNORM: out[0] = s16(0) / 32767.f; return 1;
        case VK_FORMAT_R16_UINT: out[0] = u16(0); return 1;
        case VK_FORMAT_R16_SINT: out[0] = s16(0); return 1;
        case VK_FORMAT_R16_SFLOAT: out[0] = half_to_f(u16(0)); return 1;
        case VK_FORMAT_R16G16_UNORM: for (int i = 0; i < 2; ++i) out[i] = u16(i) / 65535.f; return 2;
        case VK_FORMAT_R16G16_SNORM: for (int i = 0; i < 2; ++i) out[i] = s16(i) / 32767.f; return 2;
        case VK_FORMAT_R16G16_UINT: for (int i = 0; i < 2; ++i) out[i] = u16(i); return 2;
        case VK_FORMAT_R16G16_SINT: for (int i = 0; i < 2; ++i) out[i] = s16(i); return 2;
        case VK_FORMAT_R16G16_SFLOAT: for (int i = 0; i < 2; ++i) out[i] = half_to_f(u16(i)); return 2;
        case VK_FORMAT_R16G16B16A16_UNORM: for (int i = 0; i < 4; ++i) out[i] = u16(i) / 65535.f; return 4;
        case VK_FORMAT_R16G16B16A16_SNORM: for (int i = 0; i < 4; ++i) out[i] = s16(i) / 32767.f; return 4;
        case VK_FORMAT_R16G16B16A16_UINT: for (int i = 0; i < 4; ++i) out[i] = u16(i); return 4;
        case VK_FORMAT_R16G16B16A16_SINT: for (int i = 0; i < 4; ++i) out[i] = s16(i); return 4;
        case VK_FORMAT_R16G16B16A16_SFLOAT: for (int i = 0; i < 4; ++i) out[i] = half_to_f(u16(i)); return 4;
        case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: case VK_FORMAT_D32_SFLOAT_S8_UINT: out[0] = f32(0); return 1;
        case VK_FORMAT_D24_UNORM_S8_UINT: out[0] = (u32 & 0xFFFFFF) / 16777215.f; return 1;
        case VK_FORMAT_R32_UINT: out[0] = u32i(0); return 1;
        case VK_FORMAT_R32_SINT: out[0] = s32i(0); return 1;
        case VK_FORMAT_R32G32_SFLOAT: for (int i = 0; i < 2; ++i) out[i] = f32(i); return 2;
        case VK_FORMAT_R32G32_UINT: for (int i = 0; i < 2; ++i) out[i] = u32i(i); return 2;
        case VK_FORMAT_R32G32_SINT: for (int i = 0; i < 2; ++i) out[i] = s32i(i); return 2;
        case VK_FORMAT_R32G32B32A32_SFLOAT: for (int i = 0; i < 4; ++i) out[i] = f32(i); return 4;
        case VK_FORMAT_R32G32B32A32_UINT: for (int i = 0; i < 4; ++i) out[i] = u32i(i); return 4;
        case VK_FORMAT_R32G32B32A32_SINT: for (int i = 0; i < 4; ++i) out[i] = s32i(i); return 4;
        default: return 0;
    }
}

std::string rec_stats(const Rec& r, const uint8_t* data) {
    float mn[4], mx[4];
    double sum[4] = {0, 0, 0, 0};
    uint32_t fin[4] = {0, 0, 0, 0};
    for (int c = 0; c < 4; ++c) { mn[c] = std::numeric_limits<float>::infinity(); mx[c] = -mn[c]; }
    uint32_t nch = 0, zero = 0, same = 0, nan = 0, inf = 0;
    for (uint32_t s = 0; s < kSamples; ++s) {
        const uint8_t* p = data + s * r.stride;
        float v[4] = {0, 0, 0, 0};
        nch = decode(r.fmt, p, v);
        if (nch == 0) break;
        bool all_zero = true;
        for (uint32_t c = 0; c < nch; ++c) {
            if (std::isnan(v[c])) { ++nan; all_zero = false; continue; }
            if (std::isinf(v[c])) { ++inf; all_zero = false; continue; }
            if (v[c] != 0.0f) all_zero = false;
            mn[c] = std::min(mn[c], v[c]);
            mx[c] = std::max(mx[c], v[c]);
            sum[c] += v[c];
            ++fin[c];
        }
        if (all_zero) ++zero;
        if (s > 0 && std::memcmp(p, data, r.texel) == 0) ++same;
    }
    char stats[256];
    if (nch == 0) {
        std::snprintf(stats, sizeof(stats), "VkFormat %d not decoded, first texel %02x%02x%02x%02x%02x%02x%02x%02x",
                      static_cast<int>(r.fmt), data[0], data[1], data[2], data[3], data[4], data[5], data[6], data[7]);
    } else {
        int n = std::snprintf(stats, sizeof(stats), "zero=%u same=%u nan=%u inf=%u", zero, same + 1, nan, inf);
        static constexpr char kCh[4] = {'R', 'G', 'B', 'A'};
        for (uint32_t c = 0; c < nch && n > 0 && n < static_cast<int>(sizeof(stats)); ++c) {
            if (fin[c] == 0) {
                n += std::snprintf(stats + n, sizeof(stats) - n, " %c[-]", kCh[c]);
            } else {
                n += std::snprintf(stats + n, sizeof(stats) - n, " %c[%.4g..%.4g ~%.4g]", kCh[c], mn[c], mx[c],
                                   sum[c] / fin[c]);
            }
        }
    }
    return stats;
}

void log_rec(uint64_t frame, uint32_t idx, const Rec& r, const std::string& stats) {
    MLR_LOGI(kTag, "PROBE f=%llu #%u q=%llu tex=0x%llx fmt=%d %ux%u mip=%u layer=%u: %s | %s",
             static_cast<unsigned long long>(frame), idx, static_cast<unsigned long long>(r.submit_seq),
             static_cast<unsigned long long>(r.tex_id), static_cast<int>(r.fmt), r.w, r.h, r.mip, r.layer,
             stats.c_str(), r.what.c_str());
}

// Log folder: the parent of the shader dump folder (as for machlator_breadcrumbs_next_run); empty while unknown.
std::string log_dir() {
    std::string dir;
    {
        std::lock_guard dlock(g_dump_mtx);
        dir = g_debug_opts.dump_dir;
    }
    const size_t slash = dir.rfind('/');
    return slash != std::string::npos && slash > 0 ? dir.substr(0, slash) : std::string();
}

// Watches <log dir>/machlator_probe twice a second: takes its first line as the label, deletes the file and asks
// on_present for a probe.
void poll_thread() {
    std::string dir;
    for (int i = 0; i < 600 && dir.empty(); ++i) {  // the dump folder is configured while the runtime starts
        dir = log_dir();
        if (dir.empty()) std::this_thread::sleep_for(std::chrono::seconds(1));
    }
    if (dir.empty()) {
        MLR_LOGW(kTag, "PROBE: log folder unknown, %s is not watched", kCommandFile);
        return;
    }
    {
        std::lock_guard lock(g_req_mtx);
        g_dir = dir;
    }
    const std::string path = dir + "/" + kCommandFile;
    const std::string rd_path = dir + "/" + kRdCommandFile;
    MLR_LOGI(kTag, "PROBE: on-demand frame probes: create %s (first line = label of the result); whole render targets "
             "of a frame: %s; shaders to drop while the game runs: %s/%s", path.c_str(), rd_path.c_str(), dir.c_str(),
             pass_skip::kFile);
    bool stopped = false;
    for (uint32_t n = 0;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        pass_skip::poll(dir);
        tex_dump::poll(dir);
        if (stopped) continue;
        if (n >= kMaxOnDemand) {
            MLR_LOGW(kTag, "PROBE: %u on-demand probes done, %s and %s are no longer watched", kMaxOnDemand,
                     kCommandFile, kRdCommandFile);
            stopped = true;
            continue;
        }
        bool rd = false;
        FILE* f = std::fopen(path.c_str(), "r");
        if (!f) {
            f = std::fopen(rd_path.c_str(), "r");
            rd = f != nullptr;
        }
        if (!f) continue;
        {
            std::lock_guard lock(g_req_mtx);
            if (g_req_pending) {  // the previous request is not armed yet (or a dump is still being written)
                std::fclose(f);
                continue;
            }
        }
        if (rd && g_rd_writing.load(std::memory_order_acquire)) {
            std::fclose(f);
            continue;
        }
        char line[96] = {};
        if (!std::fgets(line, sizeof(line), f)) line[0] = '\0';
        RdOpts ro;
        if (rd) {
            // Words count on every line, the first (the label) included.
            char wbuf[512];
            std::snprintf(wbuf, sizeof(wbuf), "%s", line);
            for (bool first = true; first || std::fgets(wbuf, sizeof(wbuf), f); first = false) {
                char* save = nullptr;
                for (char* w = strtok_r(wbuf, " \t\r\n,;", &save); w; w = strtok_r(nullptr, " \t\r\n,;", &save)) {
                    const std::string s(w);
                    auto num = [&](const char* key, uint32_t& out) {
                        const size_t k = std::strlen(key);
                        if (s.compare(0, k, key) == 0) out = static_cast<uint32_t>(std::strtoul(s.c_str() + k, nullptr, 10));
                    };
                    if (s == "depth") ro.depth = true;
                    if (s == "half") ro.half = true;
                    if (s == "nocs") ro.cs = false;
                    if (s == "norp") ro.rp = false;
                    num("from=", ro.from);
                    num("to=", ro.to);
                    num("max=", ro.max);
                    num("minw=", ro.min_w);
                }
            }
            ro.max = std::clamp<uint32_t>(ro.max, 1, 256);
        }
        std::fclose(f);
        const std::string& used = rd ? rd_path : path;
        if (std::remove(used.c_str()) != 0) {
            MLR_LOGW(kTag, "PROBE: cannot delete %s (errno %d): on-demand probes stop", used.c_str(), errno);
            stopped = true;  // it would fire twice a second otherwise
            continue;
        }
        if (rd) {
            MLR_LOGI(kTag, "RTDUMP: requested: depth %s, half %s, render passes %s, compute %s, passes %u..%u, at most %u "
                     "copies, images narrower than %u skipped", ro.depth ? "yes" : "no", ro.half ? "always" : "above 8 MiB",
                     ro.rp ? "yes" : "no", ro.cs ? "yes" : "no", ro.from, ro.to, ro.max, ro.min_w);
        }
        std::string label;
        for (const char* p = line; *p && *p != '\n' && *p != '\r' && label.size() < 40; ++p) {
            const unsigned char c = static_cast<unsigned char>(*p);
            if (std::isalnum(c) || c == '-' || c == '_') {
                label += static_cast<char>(c);
            } else if (!label.empty() && label.back() != '_') {
                label += '_';
            }
        }
        while (!label.empty() && label.back() == '_') label.pop_back();
        if (label.empty()) label = rd ? "rtdump" : "probe";
        std::lock_guard lock(g_req_mtx);
        g_req_pending = true;
        g_req_label = label;
        g_req_rd = rd;
        g_req_rd_opts = ro;
        g_req_auto_cap = 0;
        ++n;
    }
}

// A probe a diagnostic asks for itself (ui_audit): the next frame with draws is probed like a command-file probe, but
// writes no dump file and logs at most `max_logged` sample sets (the rest are counted in the "end" line). False when a
// request is already pending.
bool request_auto(const std::string& label, uint32_t max_logged) {
    std::lock_guard lock(g_req_mtx);
    if (g_req_pending) return false;
    g_req_pending = true;
    g_req_label = label;
    g_req_rd = false;
    g_req_auto_cap = std::max(1u, max_logged);
    return true;
}

// The game panel's "Probe the next frame" (0.2.27): an on-demand probe like the command file's, asked for directly, so
// that it works without the Debug tab's performance diagnostics (the command file is watched only with them). `dir` =
// the folder of this run's log, where the dump file goes. False when a request is already pending.
bool request_on_demand(const std::string& raw_label, const std::string& dir) {
    std::string label;
    for (char ch : raw_label) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (label.size() >= 40 || c == '\n' || c == '\r') break;
        if (std::isalnum(c) || c == '-' || c == '_') {
            label += static_cast<char>(c);
        } else if (!label.empty() && label.back() != '_') {
            label += '_';
        }
    }
    while (!label.empty() && label.back() == '_') label.pop_back();
    if (label.empty()) label = "probe";
    const std::string folder = dir.empty() ? log_dir() : dir;
    std::lock_guard lock(g_req_mtx);
    if (g_req_pending) return false;
    if (g_dir.empty()) g_dir = folder;
    g_req_pending = true;
    g_req_label = label;
    g_req_rd = false;
    g_req_auto_cap = 0;
    MLR_LOGI(kTag, "PROBE: \"%s\" requested from the game panel: the next frame with draws is probed (PROBE / PROBETEX / "
             "PIXELS lines here, texels in %s/machlator_probe_f<frame>_%s.txt)", label.c_str(), g_dir.c_str(),
             label.c_str());
    return true;
}

// One sample set of an on-demand probe for the dump file. `logged` = its "#" index in the log, ~0u = not logged (a
// compute snapshot with the statistics of the previous one). `data` empty = texels identical to the previous set of
// the texture (still listed, so that two dumps align set by set).
struct DumpRec {
    Rec rec;
    uint32_t logged = ~0u;
    std::vector<uint8_t> data;
};

// Runs on its own thread (a few MiB of text on /sdcard).
void write_dump(std::string path, uint64_t frame, std::string label, std::vector<DumpRec> recs) {
    FILE* f = std::fopen(path.c_str(), "w");
    if (!f) {
        MLR_LOGW(kTag, "PROBE f=%llu: cannot write %s (errno %d)", static_cast<unsigned long long>(frame), path.c_str(),
                 errno);
        return;
    }
    std::fprintf(f, "# machlator frame probe dump: frame %llu, label %s, grid %ux%u, %zu sample sets in queue order\n",
                 static_cast<unsigned long long>(frame), label.c_str(), kGrid, kGrid, recs.size());
    std::fprintf(f, "# texel (i, j) of a set is image texel x = floor((2i+1)*w/%u), y = floor((2j+1)*h/%u)\n", 2 * kGrid,
                 2 * kGrid);
    std::fprintf(f, "# R <log #, - = unchanged compute snapshot> <submit seq> <tex id> <VkFormat> <w> <h> <mip> <layer> "
                 "| <where>\n# V <texel (0,0)> <texel (1,0)> ... row by row, channels comma-separated (= : unchanged)\n");
    std::string line;
    char b[64];
    for (const DumpRec& d : recs) {
        const Rec& r = d.rec;
        if (d.logged == ~0u) {
            std::fputs("R - ", f);
        } else {
            std::fprintf(f, "R %u ", d.logged);
        }
        std::fprintf(f, "%llu 0x%llx %d %u %u %u %u | %s\n", static_cast<unsigned long long>(r.submit_seq),
                     static_cast<unsigned long long>(r.tex_id), static_cast<int>(r.fmt), r.w, r.h, r.mip, r.layer,
                     r.what.c_str());
        if (d.data.empty()) {
            std::fputs("V =\n", f);
            continue;
        }
        line = "V";
        for (uint32_t s = 0; s < kSamples; ++s) {
            const uint8_t* p = d.data.data() + static_cast<size_t>(s) * r.stride;
            float c[4] = {0, 0, 0, 0};
            const uint32_t k = decode(r.fmt, p, c);
            line += ' ';
            if (k == 0) {
                std::snprintf(b, sizeof(b), "x%02x%02x%02x%02x", p[0], p[1], p[2], p[3]);
                line += b;
                continue;
            }
            for (uint32_t ch = 0; ch < k; ++ch) {
                std::snprintf(b, sizeof(b), ch ? ",%.4g" : "%.4g", c[ch]);
                line += b;
            }
        }
        line += '\n';
        std::fputs(line.c_str(), f);
    }
    std::fclose(f);
    MLR_LOGI(kTag, "PROBE f=%llu: %zu sample sets written to %s", static_cast<unsigned long long>(frame), recs.size(),
             path.c_str());
}

// Called after a present, outside g_vk_cmd_mtx (serialised by the presenting thread's statistics lock; the probe
// state it touches is under g_mtx). Arms a probe, or logs a finished one.
void on_present(uint64_t fnum, uint64_t total_draws) {
    // The command files (machlator_probe, _rtdump, _texdump, _skip_passes) are debugging tools: watched only when the
    // launcher's Debug tab turned on performance diagnostics or shader debugging (2026-12-08 clean-up: a normal run
    // has no thread polling the log folder).
    if (g_perf_diag || g_debug_opts.dump_all_fallback_air) {
        static std::once_flag s_poll;
        std::call_once(s_poll, [] {
            MLR_LOGI(kTag, "Frame probe: command files in the log folder are watched (Debug tab diagnostics on)");
            std::thread(poll_thread).detach();
        });
    }
    tex_dump::on_present(fnum);    // its own lock, before g_mtx
    diag_watch::on_present(fnum);  // likewise
    std::lock_guard lock(g_mtx);
    const uint64_t draws = total_draws - g_prev_draws;
    g_prev_draws = total_draws;
    // A finished dump's buffer and halving images, once its writer is done with them.
    if (g_rd_free_pending && !g_rd_writing.load(std::memory_order_acquire)) {
        if (g_rd_buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_rd_buf);
        g_rd_buf = {};
        for (auto& [k, s] : g_rd_half) {
            if (s.usable) g_vk->destroy_image(s.img);
        }
        g_rd_half.clear();
        g_rd_free_pending = false;
    }
    if (g_armed) {
        const uint64_t frame = g_frame.load(std::memory_order_relaxed);
        if (fnum < frame + 4) return;
        const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
        bool ready = true;
        for (const Rec& r : g_recs) {
            if (r.submit_seq == 0 || r.submit_seq > done) ready = false;
        }
        for (const RdRec& r : g_rd_recs) {
            if (r.submit_seq == 0 || r.submit_seq > done) ready = false;
        }
        for (const DpPass& p : g_dp) {
            if (p.submit_seq == 0 || p.submit_seq > done) ready = false;
        }
        if (!ready && fnum < frame + 120) return;
        dp_flush(frame, done);
        if (g_rd_on.load(std::memory_order_relaxed)) {
            // Queue order (submission sequence, then recording order); copies not completed in time are left out.
            std::vector<RdRec> recs;
            uint32_t late = 0;
            for (RdRec& r : g_rd_recs) {
                if (r.submit_seq == 0 || r.submit_seq > done) {
                    ++late;
                    continue;
                }
                recs.push_back(std::move(r));
            }
            std::stable_sort(recs.begin(), recs.end(),
                             [](const RdRec& a, const RdRec& b) { return a.submit_seq < b.submit_seq; });
            std::string dir;
            {
                std::lock_guard rl(g_req_mtx);
                dir = g_dir;
            }
            char name[160];
            std::snprintf(name, sizeof(name), "/machlator_rtdump_f%llu_%s", static_cast<unsigned long long>(frame),
                          g_label.c_str());
            MLR_LOGI(kTag, "RTDUMP f=%llu: %zu copies (%llu MiB) done, %u not completed in time; writing them to %s%s",
                     static_cast<unsigned long long>(frame), recs.size(),
                     static_cast<unsigned long long>(g_rd_used >> 20), late, dir.c_str(), name);
            if (g_rd_buf.buffer != VK_NULL_HANDLE && !recs.empty()) {
                g_rd_writing.store(true, std::memory_order_release);
                std::thread(rd_write, dir + name, frame, g_label, std::move(recs),
                            static_cast<const uint8_t*>(g_rd_buf.mapped), g_rd_over_count, g_rd_over_budget)
                    .detach();
            }
            g_rd_free_pending = true;
            g_rd_recs.clear();
            g_rd_used = 0;
            g_rd_over_count = g_rd_over_budget = 0;
            g_rd_alloc_failed = false;
            g_rd_on.store(false, std::memory_order_relaxed);
        }
        std::vector<uint32_t> order(g_recs.size());
        for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
        // Queue order (submission sequence), recording order inside a command buffer.
        std::stable_sort(order.begin(), order.end(), [](uint32_t a, uint32_t b) {
            const uint64_t sa = g_recs[a].submit_seq ? g_recs[a].submit_seq : ~0ULL;
            const uint64_t sb = g_recs[b].submit_seq ? g_recs[b].submit_seq : ~0ULL;
            return sa < sb;
        });
        MLR_LOGI(kTag, "PROBE f=%llu: %zu sample sets (%ux%u texel grid each; zero/same/nan/inf = texel counts of %u; "
                 "channel ranges over finite values)", static_cast<unsigned long long>(frame), g_recs.size(), kGrid,
                 kGrid, kSamples);
        uint32_t n = 0, skipped = 0, unchanged = 0, capped = 0;
        std::unordered_map<uint64_t, std::string> last;  // (tex id, mip, layer) -> latest stats
        std::unordered_map<uint64_t, const uint8_t*> last_raw;  // (tex id, mip, layer) -> latest texels (dump)
        std::vector<DumpRec> dump;
        if (g_on_demand) dump.reserve(g_recs.size());
        constexpr uint32_t kZeroDumps = 48;
        uint32_t zero_dumps = 0;
        std::unordered_set<std::string> zero_tags;
        std::vector<std::string> zero_list;
        for (uint32_t i : order) {
            const Rec& r = g_recs[i];
            if (r.submit_seq == 0 || r.submit_seq > done) {
                ++skipped;
                continue;
            }
            const uint8_t* data = static_cast<const uint8_t*>(g_buf.mapped) + static_cast<uint64_t>(i) * kRecBytes;
            const std::string st = rec_stats(r, data);
            std::string& prev = last[(r.tex_id << 16) ^ (static_cast<uint64_t>(r.mip) << 8) ^ r.layer];
            const bool same_snapshot = r.changes_only && prev == st;
            if (g_on_demand) {
                // The dump compares the texels themselves: equal statistics can hide a change at a few points.
                DumpRec d;
                d.rec = r;
                if (!same_snapshot) d.logged = n;
                const size_t bytes = static_cast<size_t>(kSamples) * r.stride;
                const uint8_t*& prev_raw = last_raw[(r.tex_id << 16) ^ (static_cast<uint64_t>(r.mip) << 8) ^ r.layer];
                if (!r.changes_only || !prev_raw || std::memcmp(prev_raw, data, bytes) != 0) {
                    d.data.assign(data, data + bytes);
                }
                prev_raw = data;
                dump.push_back(std::move(d));
            }
            if (same_snapshot) {
                ++unchanged;
                continue;
            }
            prev = st;
            if (n >= g_log_cap) {  // a diagnostic's own probe: bounded log
                ++capped;
                continue;
            }
            log_rec(frame, n++, r, st);
            // An output that is zero at every sample after real work (Frostpunk 2 on Turnip, probe f4077: the
            // tonemapper pass#74 wrote exact zeros over a lit scene): its shaders go to the dump folder, so their AIR
            // can be read off the phone. Fragment and compute shaders of the unit; at most kZeroDumps per probe.
            if (g_on_demand && zero_dumps < kZeroDumps && st.rfind("zero=" + std::to_string(kSamples) + " ", 0) == 0) {
                for (const char* stage : {"fs:", "cs:"}) {
                    for (size_t p = r.what.find(stage); p != std::string::npos; p = r.what.find(stage, p + 3)) {
                        if (p + 15 > r.what.size()) break;
                        const std::string tag = r.what.substr(p, 15);
                        if (tag.find_first_not_of("0123456789abcdef", 3) != std::string::npos) continue;
                        if (!zero_tags.insert(tag).second || zero_dumps >= kZeroDumps) continue;
                        ++zero_dumps;
                        zero_list.push_back(tag);
                    }
                }
            }
        }
        MLR_LOGI(kTag, "PROBE f=%llu end (%u logged, %u unchanged compute snapshots, %u not submitted/completed in time, "
                 "%u over the log cap)", static_cast<unsigned long long>(frame), n, unchanged, skipped, capped);
        g_log_cap = UINT32_MAX;
        for (const std::string& tag : zero_list) dump_shader_by_tag(tag, "probe: its pass output is all zero");
        if (g_on_demand) {
            std::string dir;
            {
                std::lock_guard rl(g_req_mtx);
                dir = g_dir;
            }
            char name[128];
            std::snprintf(name, sizeof(name), "/machlator_probe_f%llu_%s.txt", static_cast<unsigned long long>(frame),
                          g_label.c_str());
            std::thread(write_dump, dir + name, frame, g_label, std::move(dump)).detach();
        }
        g_on_demand = false;
        g_recs.clear();
        g_bound.clear();
        g_post_passes = g_cs_bound_recs = 0;
        g_armed = false;
        g_frame.store(~0ULL, std::memory_order_relaxed);
        return;
    }
    // On demand: the next frame with any draws.
    std::string label;
    uint32_t auto_cap = 0;
    {
        std::lock_guard rl(g_req_mtx);
        if (!g_req_pending || draws == 0) return;
        if (g_req_rd && g_rd_free_pending) return;  // the previous dump is still being written
        label = g_req_label;
        auto_cap = g_req_auto_cap;
        g_req_auto_cap = 0;
        g_req_pending = false;
        if (g_req_rd) {
            g_rd_opts = g_req_rd_opts;
            g_rd_recs.clear();
            g_rd_used = 0;
            g_rd_over_count = g_rd_over_budget = 0;
            g_rd_alloc_failed = false;
            g_rd_on.store(true, std::memory_order_relaxed);
        }
        g_req_rd = false;
    }
    g_on_demand = auto_cap == 0;
    g_log_cap = auto_cap ? auto_cap : UINT32_MAX;
    g_label = label;
    if (g_on_demand) ++g_on_demand_n;
    g_armed = true;
    g_recs.clear();
    g_bound.clear();
    g_post_passes = g_cs_bound_recs = 0;
    g_frame.store(fnum, std::memory_order_relaxed);
    if (auto_cap) {
        MLR_LOGI(kTag, "PROBE: probing frame %llu for a diagnostic (\"%s\", %llu draws in the previous frame; no dump "
                 "file, at most %u sample sets logged)", static_cast<unsigned long long>(fnum), label.c_str(),
                 static_cast<unsigned long long>(draws), auto_cap);
        return;
    }
    MLR_LOGI(kTag, "PROBE: probing frame %llu on demand (\"%s\", %llu draws in the previous frame, on-demand probe "
             "%u)", static_cast<unsigned long long>(fnum), label.c_str(), static_cast<unsigned long long>(draws),
             g_on_demand_n);
}
}  // namespace frame_probe

// --- Sampled-texture dump (Palworld landscape hunt, 2026-12-07) ---------------------------------------------------------
// <log dir>/machlator_texdump: its first word is a shader tag as the PROBEBIND / GPU profile lines print it
// ("vs:11eff5722f97", a prefix of it, or the bare hex part). The file is read and deleted. Then, at most once per
// frame, the first draw whose vertex or fragment function matches has the textures of that stage read back right after
// its render pass: every texture the stage can reach (direct bindings and the descriptor tables of the top-level argument
// buffer, as PROBEBIND lists them) with ALL mip levels of its first layer, and the first values of every texture buffer.
// Everything goes to the log as "TEXDUMP" lines, nothing to files and no texels: per texture its format, size, levels,
// usage, storage mode and tracked layout; per level min / max / mean per channel (all texels, or every k-th above 1M),
// the share of all-zero texels and a hash of the level's bytes; per texture buffer its first N values and min / max /
// zero share over up to 64K elements. Words after the tag: "max=N" dumps (default 2, at most 16, one per frame),
// "vals=N" values per texture buffer (default 16, at most 256). Diagnostic: a dump adds barriers and copies to the
// command buffer of the draw, and that render pass ends under the exclusive recording lock.
namespace tex_dump {
constexpr const char* kFile = "machlator_texdump";
constexpr uint32_t kMaxItems = 32;           // textures + texture buffers per dump
constexpr uint64_t kBudget = 96ull << 20;    // readback bytes per dump
constexpr uint64_t kTbufMaxElems = 65536;    // texture buffer elements read (statistics)
constexpr uint64_t kStatUnits = 1ull << 20;  // texels (blocks) of a level above which every k-th one is decoded

struct Item {
    uint32_t slot = 0, generation = 0;
    const MlrMTLTexture* obj = nullptr;
    std::string where;  // "t3": direct binding 3, "+16[2]": entry 2 of the descriptor table at top-level offset 16
};
struct Level {
    uint32_t mip = 0, w = 0, h = 0, d = 1;
    uint64_t off = 0, bytes = 0;
};
struct ImgRec {
    const MlrMTLTexture* obj = nullptr;  // used while recording only
    std::string where, note;             // note: why nothing / not everything was read
    uint64_t tex_id = 0, mtl_fmt = 0, usage = 0, options = 0, type = 0;
    VkImage image = VK_NULL_HANDLE;  // key of its write history (tex_hist); never dereferenced after recording
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t w = 0, h = 0, d = 0, mips = 0, layers = 0, layer = 0, view_mip = 0, view_levels = 0;
    uint32_t unit = 0, blk = 1;  // bytes of a texel (block) and the block side
    int layout = 0;
    std::vector<Level> levels;
};
struct TbufRec {
    const MlrMTLTexture* obj = nullptr;  // used while recording only
    std::string where, note;
    uint64_t tex_id = 0, mtl_fmt = 0, bytes = 0, elems = 0, off = 0;
    VkFormat fmt = VK_FORMAT_UNDEFINED;
    uint32_t bpp = 0;
    bool gpu = false;          // read back at `off` (else `cpu`: the CPU view when the render pass ended)
    std::vector<uint8_t> cpu;
};

std::atomic<bool> g_on{false};
std::atomic<const void*> g_pend_cb{nullptr};  // command buffer of the matched draw, until its render pass ends
std::mutex g_mtx;                             // a leaf; never held together with g_bindless_mtx
std::string g_path;                           // poll thread only
bool g_stopped = false;                       // poll thread only
// Guarded by g_mtx.
std::string g_tag;
uint32_t g_left = 0, g_vals = 16, g_seq = 0;
uint64_t g_last_frame = ~0ULL;
std::string g_pend_what;
std::vector<Item> g_pend;
bool g_inflight = false;
const void* g_cb = nullptr;
uint64_t g_frame = 0, g_submit_seq = 0;
std::string g_what;
std::vector<ImgRec> g_imgs;
std::vector<TbufRec> g_tbufs;
vk::VkAllocatedBuffer g_buf{};

void poll(const std::string& dir) {
    if (g_stopped) return;
    if (g_path.empty()) {
        g_path = dir + "/" + kFile;
        MLR_LOGI(kTag, "TEXDUMP: textures a shader samples, read back on demand: create %s (first word = shader tag, "
                 "e.g. vs:11eff5722f97; then max=N vals=N)", g_path.c_str());
    }
    FILE* f = std::fopen(g_path.c_str(), "r");
    if (!f) return;
    std::string tag;
    uint32_t max = 2, vals = 16;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        char* save = nullptr;
        for (char* w = strtok_r(line, " \t\r\n,;", &save); w; w = strtok_r(nullptr, " \t\r\n,;", &save)) {
            const std::string s(w);
            if (s.rfind("max=", 0) == 0) {
                max = static_cast<uint32_t>(std::strtoul(s.c_str() + 4, nullptr, 10));
            } else if (s.rfind("vals=", 0) == 0) {
                vals = static_cast<uint32_t>(std::strtoul(s.c_str() + 5, nullptr, 10));
            } else if (tag.empty()) {
                tag = s;
            }
        }
    }
    std::fclose(f);
    if (std::remove(g_path.c_str()) != 0) {
        MLR_LOGW(kTag, "TEXDUMP: cannot delete %s (errno %d): it is no longer watched", g_path.c_str(), errno);
        g_stopped = true;  // it would fire twice a second otherwise
    }
    if (tag.empty()) {
        MLR_LOGW(kTag, "TEXDUMP: %s has no shader tag on its first line: nothing armed", kFile);
        return;
    }
    max = std::clamp<uint32_t>(max, 1, 16);
    vals = std::clamp<uint32_t>(vals, 1, 256);
    std::lock_guard lock(g_mtx);
    g_tag = tag;
    g_left = max;
    g_vals = vals;
    g_on.store(true, std::memory_order_relaxed);
    MLR_LOGI(kTag, "TEXDUMP: armed for %s: %u dump(s), at most one per frame, %u values per texture buffer", tag.c_str(),
             max, vals);
}

// Armed without a file (diag_watch, a schedule a game profile set): `max` more dumps of the textures of `tag`.
void arm_auto(const std::string& tag, uint32_t max, const char* why) {
    if (tag.empty()) return;
    std::lock_guard lock(g_mtx);
    g_tag = tag;
    g_left = std::clamp<uint32_t>(g_left + max, 1, 16);
    g_on.store(true, std::memory_order_relaxed);
    MLR_LOGI(kTag, "TEXDUMP: armed automatically for %s (%s): %u dump(s) left", tag.c_str(), why ? why : "", g_left);
}

bool matches(const MlrMTLFunction* fn, const std::string& want) {
    if (!fn || want.empty()) return false;
    const std::string tag = trace_fn_tag(fn);
    if (tag.rfind(want, 0) == 0) return true;
    const size_t colon = tag.find(':');
    return colon != std::string::npos && tag.compare(colon + 1, want.size(), want) == 0;
}

// Every draw while armed (probe_log_draw). Notes the textures of the matching stage; the copies are recorded when the
// render pass ends (after_pass). Caller records `enc` and holds no Vulkan or bindless lock.
void on_draw(MlrMTLRenderCommandEncoder* enc, const char* what) {
    if (!g_on.load(std::memory_order_relaxed) || !enc || !enc->active_pso || !enc->cmd_buf) return;
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    std::string want;
    {
        std::lock_guard lock(g_mtx);
        if (g_left == 0 || g_inflight || g_pend_cb.load(std::memory_order_relaxed) || g_last_frame == frame) return;
        want = g_tag;
    }
    const MlrMTLFunction* vs = enc->active_pso->vertex_fn;
    const MlrMTLFunction* fs = enc->active_pso->fragment_fn;
    const bool mv = matches(vs, want);
    if (!mv && !matches(fs, want)) return;
    const StageArgs& a = mv ? enc->vs_args : enc->fs_args;
    std::vector<std::pair<uint32_t, std::string>> slots;
    auto add = [&](uint32_t s, std::string where) {
        if (slots.size() >= kMaxItems) return;
        for (const auto& sw : slots) {
            if (sw.first == s) return;
        }
        slots.emplace_back(s, std::move(where));
    };
    for (uint32_t i = 0; i < 64; ++i) {
        if (a.textures[i] != 0) add(a.textures[i], "t" + std::to_string(i));
    }
    if (const uint64_t top = a.buffers[2]) {
        for (uint32_t q = 0; q < 16; ++q) {
            uint64_t table = 0;
            if (!read_gpu_qword(top + 8ull * q, table)) break;
            if (!table) continue;
            for (uint32_t i = 0; i < 32; ++i) {
                uint64_t id = 0;
                if (!read_gpu_qword(table + 24ull * i + 8, id)) break;
                if (id < 0x10000001ULL || id - 0x10000001ULL >= kMaxBindlessTextures) continue;
                add(static_cast<uint32_t>(id - 0x10000001ULL),
                    "+" + std::to_string(8 * q) + "[" + std::to_string(i) + "]");
            }
        }
    }
    std::vector<Item> items;
    {
        std::lock_guard lock(g_bindless_mtx);
        for (auto& sw : slots) {
            const SlotDiag* d = slot_diag_locked(0x10000001ULL + sw.first);
            if (!d || d->state != 1 || !d->obj) continue;
            items.push_back({sw.first, d->generation, d->obj, std::move(sw.second)});
        }
    }
    char w[224];
    std::snprintf(w, sizeof(w), "%s %s+%s (matched the %s) cb=%p, %zu bound slots, %zu live", what,
                  trace_fn_tag(vs).c_str(), trace_fn_tag(fs).c_str(), mv ? "vs" : "fs",
                  static_cast<const void*>(enc->cmd_buf), slots.size(), items.size());
    {
        std::lock_guard lock(g_mtx);
        if (g_left == 0 || g_inflight || g_pend_cb.load(std::memory_order_relaxed) || g_last_frame == frame) return;
        g_last_frame = frame;
        g_pend = std::move(items);
        g_pend_what = w;
        g_pend_cb.store(enc->cmd_buf, std::memory_order_relaxed);
    }
    // The matched draw's shaders go to the dump folder too (once per shader), so their AIR can be read off the phone
    // (Frostpunk 2's tonemapper, 2026-12-09: the probe's own zero-output dumps had run out before it).
    static std::mutex s_dumped_mtx;
    static std::unordered_set<std::string> s_dumped;
    for (const std::string& tag : {trace_fn_tag(vs), trace_fn_tag(fs)}) {
        if (tag.size() < 4) continue;
        {
            std::lock_guard dl(s_dumped_mtx);
            if (!s_dumped.insert(tag).second) continue;
        }
        dump_shader_by_tag(tag, "texdump: the matched draw's shader");
    }
}

bool pending_for(const MlrMTLCommandBuffer* cb) { return cb && g_pend_cb.load(std::memory_order_relaxed) == cb; }

// After the render pass of the matched draw ended: records the readback copies into `cb`. Every touched subresource
// returns to the layout it was in, so the tracked layouts stay right. Caller holds g_vk_cmd_mtx exclusively.
void after_pass(MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_vk_cmd_mtx) {
    std::vector<Item> items;
    std::string what;
    {
        std::lock_guard lock(g_mtx);
        if (!cb || g_pend_cb.load(std::memory_order_relaxed) != cb) return;
        items = std::move(g_pend);
        g_pend.clear();
        what = std::move(g_pend_what);
        g_pend_cb.store(nullptr, std::memory_order_relaxed);
    }
    {
        // The game cannot have released them while the pass was recorded (the GPU still uses them), but check.
        std::lock_guard lock(g_bindless_mtx);
        items.erase(std::remove_if(items.begin(), items.end(),
                                   [](const Item& it) {
                                       const SlotDiag* d = slot_diag_locked(0x10000001ULL + it.slot);
                                       return !d || d->state != 1 || d->generation != it.generation || d->obj != it.obj;
                                   }),
                    items.end());
    }
    std::vector<ImgRec> imgs;
    std::vector<TbufRec> tbufs;
    uint64_t used = 0;
    auto place = [&](uint64_t bytes, uint32_t unit, uint64_t& off) {
        uint64_t align = 16;
        while (unit && align % unit != 0) align += 16;
        off = (used + align - 1) / align * align;
        if (off + bytes > kBudget) return false;
        used = off + bytes;
        return true;
    };
    std::vector<std::pair<VkImage, uint32_t>> seen;  // (image, layer) already read in this dump
    for (const Item& it : items) {
        const MlrMTLTexture* t = it.obj;
        if (t->tbuf_bpp || t->tbuf_vk != VK_NULL_HANDLE || t->tbuf_host) {
            TbufRec r;
            r.obj = t;
            r.where = it.where;
            r.tex_id = t->gpu_id;
            r.mtl_fmt = t->mtl_pixel_format;
            r.fmt = mtl_pixel_format_to_vk(t->mtl_pixel_format);
            r.bytes = t->tbuf_bytes;
            r.bpp = t->tbuf_bpp ? t->tbuf_bpp : 4;
            r.elems = std::min<uint64_t>(t->tbuf_bytes / r.bpp, kTbufMaxElems);
            if (r.elems == 0) {
                r.note = "empty";
            } else if (t->tbuf_vk != VK_NULL_HANDLE && place(r.elems * r.bpp, 1, r.off)) {
                r.gpu = true;
            } else if (t->tbuf_host) {
                r.cpu.assign(t->tbuf_host, t->tbuf_host + r.elems * r.bpp);
            } else {
                r.note = "no readable memory";
                r.elems = 0;
            }
            tbufs.push_back(std::move(r));
            continue;
        }
        const auto& img = t->vk_img;
        ImgRec r;
        r.obj = t;
        r.where = it.where;
        r.tex_id = t->gpu_id;
        r.mtl_fmt = t->mtl_pixel_format;
        r.usage = t->usage;
        r.options = t->resource_options;
        r.type = t->texture_type;
        r.fmt = img.format;
        r.image = img.image;
        r.w = img.width;
        r.h = img.height;
        r.d = std::max(1u, img.depth);
        r.mips = img.mip_levels;
        r.layers = img.array_layers;
        r.view_mip = t->view_base_mip;
        r.view_levels = t->view_levels;
        const bool is_3d = img.depth > 1 || t->img_3d;
        r.layer = is_3d ? 0u : t->view_base_layer;
        const VkImageLayout cur = layout_now(img);
        r.layout = static_cast<int>(cur);
        vk_format_block_info(img.format, r.unit, r.blk);
        if (img.image == VK_NULL_HANDLE) {
            r.note = "no image";
        } else if (t->is_swapchain_image) {
            r.note = "swapchain image: not read";
        } else if (vk_format_is_depth(img.format)) {
            r.note = "depth / stencil: not read";
        } else if (t->vk_usage != 0 && !(t->vk_usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT)) {
            r.note = "image has no TRANSFER_SRC usage: not read";
        } else if (cur == VK_IMAGE_LAYOUT_UNDEFINED) {
            r.note = "tracked layout UNDEFINED (never written): not read";
        } else if (r.unit == 0 || r.blk == 0) {
            r.note = "unknown texel size: not read";
        } else if (std::find(seen.begin(), seen.end(), std::make_pair(img.image, r.layer)) != seen.end()) {
            r.note = "same image and layer as an earlier entry: not read again";
        } else {
            seen.emplace_back(img.image, r.layer);
            for (uint32_t m = 0; m < img.mip_levels; ++m) {
                Level l;
                l.mip = m;
                l.w = std::max(1u, img.width >> m);
                l.h = std::max(1u, img.height >> m);
                l.d = is_3d ? std::max(1u, img.depth >> m) : 1u;
                l.bytes = static_cast<uint64_t>((l.w + r.blk - 1) / r.blk) * ((l.h + r.blk - 1) / r.blk) * r.unit * l.d;
                if (!place(l.bytes, r.unit, l.off)) {
                    r.note = "levels from " + std::to_string(m) + " on not read (readback budget)";
                    break;
                }
                r.levels.push_back(l);
            }
        }
        imgs.push_back(std::move(r));
    }
    vk::VkAllocatedBuffer buf{};
    if (used > 0 &&
        (!g_vk->create_buffer(used, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                              VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, buf) ||
         !buf.mapped)) {
        if (buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(buf);
        MLR_LOGW(kTag, "TEXDUMP: no host-visible readback buffer of %llu KiB: only CPU-visible texture buffers are read",
                 static_cast<unsigned long long>(used >> 10));
        buf = {};
        for (ImgRec& r : imgs) {
            if (!r.levels.empty()) r.note = "readback buffer unavailable";
            r.levels.clear();
        }
        for (TbufRec& r : tbufs) {
            if (!r.gpu) continue;
            r.note = "readback buffer unavailable";
            r.gpu = false;
            r.elems = 0;
        }
    }
    if (buf.buffer != VK_NULL_HANDLE) {
        VkCommandBuffer cmd = cb->cmd;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0,
                             nullptr, 0, nullptr);
        for (const ImgRec& r : imgs) {
            if (r.levels.empty()) continue;
            const VkImage image = r.obj->vk_img.image;
            const auto cur = static_cast<VkImageLayout>(r.layout);
            const uint32_t nlev = static_cast<uint32_t>(r.levels.size());
            VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
            ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            ib.image = image;
            ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, nlev, r.layer, 1};
            ib.oldLayout = cur;
            ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ib.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &ib);
            std::vector<VkBufferImageCopy> regions(nlev);
            for (uint32_t l = 0; l < nlev; ++l) {
                VkBufferImageCopy& c = regions[l];
                c = {};
                c.bufferOffset = r.levels[l].off;
                c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, r.levels[l].mip, r.layer, 1};
                c.imageExtent = {r.levels[l].w, r.levels[l].h, r.levels[l].d};
            }
            vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf.buffer, nlev, regions.data());
            ib.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            ib.newLayout = cur;
            ib.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            ib.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr,
                                 0, nullptr, 1, &ib);
        }
        for (const TbufRec& r : tbufs) {
            if (!r.gpu) continue;
            const VkBufferCopy bc{r.obj->tbuf_vk_off, r.off, r.elems * r.bpp};
            vkCmdCopyBuffer(cmd, r.obj->tbuf_vk, buf.buffer, 1, &bc);
        }
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, nullptr, 0,
                             nullptr);
    }
    for (ImgRec& r : imgs) r.obj = nullptr;  // not used past this point
    for (TbufRec& r : tbufs) r.obj = nullptr;
    std::lock_guard lock(g_mtx);
    g_inflight = true;
    g_cb = cb;
    g_frame = g_present_count.load(std::memory_order_relaxed);
    g_submit_seq = 0;
    g_what = std::move(what);
    g_imgs = std::move(imgs);
    g_tbufs = std::move(tbufs);
    g_buf = buf;
    if (g_left) --g_left;
}

// Commit of a command buffer (cb_number_locked, after submit_seq was assigned). Caller holds g_submit_mtx.
void on_commit(MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_submit_mtx) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    if (g_inflight && g_cb == cb && g_submit_seq == 0) g_submit_seq = cb->submit_seq;
    if (g_pend_cb.load(std::memory_order_relaxed) == cb) {  // its render pass did not end through after_pass
        g_pend_cb.store(nullptr, std::memory_order_relaxed);
        g_pend.clear();
        g_last_frame = ~0ULL;
        MLR_LOGW(kTag, "TEXDUMP: the matched draw's command buffer was committed before its render pass ended: nothing "
                 "read, the next matching draw is taken");
    }
}

const char* storage_name(uint64_t options) {
    switch ((options >> 4) & 0xF) {
        case 0: return "Shared";
        case 1: return "Managed";
        case 2: return "Private";
        case 3: return "Memoryless";
        default: return "?";
    }
}

// Statistics of `bytes` bytes of units (texels, blocks or texture buffer elements) of `unit` bytes: the share of
// all-zero units, "uniform" when every unit equals the first, decoded channel ranges (decodable formats) and a hash.
std::string unit_stats(VkFormat fmt, uint32_t unit, bool decodable, const uint8_t* p, uint64_t bytes) {
    const uint64_t n = unit ? bytes / unit : 0;
    if (n == 0) return "no data";
    uint64_t zero = 0, same = 0;
    for (uint64_t i = 0; i < n; ++i) {
        const uint8_t* u = p + i * unit;
        bool z = true;
        for (uint32_t b = 0; b < unit && z; ++b) z = u[b] == 0;
        if (z) ++zero;
        if (std::memcmp(u, p, unit) == 0) ++same;
    }
    char out[384];
    int k = std::snprintf(out, sizeof(out), "zero %.1f%%%s", 100.0 * static_cast<double>(zero) / static_cast<double>(n),
                          same == n ? " uniform" : "");
    auto room = [&]() { return k > 0 && k < static_cast<int>(sizeof(out)); };
    if (decodable) {
        const uint64_t step = std::max<uint64_t>(1, (n + kStatUnits - 1) / kStatUnits);
        float mn[4], mx[4];
        double sum[4] = {0, 0, 0, 0};
        uint64_t fin[4] = {0, 0, 0, 0}, bad = 0;
        for (int c = 0; c < 4; ++c) {
            mn[c] = std::numeric_limits<float>::infinity();
            mx[c] = -mn[c];
        }
        uint32_t nch = 0;
        for (uint64_t i = 0; i < n; i += step) {
            float v[4] = {0, 0, 0, 0};
            nch = frame_probe::decode(fmt, p + i * unit, v);
            if (nch == 0) break;
            for (uint32_t c = 0; c < nch; ++c) {
                if (!std::isfinite(v[c])) {
                    ++bad;
                    continue;
                }
                mn[c] = std::min(mn[c], v[c]);
                mx[c] = std::max(mx[c], v[c]);
                sum[c] += v[c];
                ++fin[c];
            }
        }
        static constexpr char kCh[4] = {'R', 'G', 'B', 'A'};
        for (uint32_t c = 0; c < nch && room(); ++c) {
            k += fin[c] ? std::snprintf(out + k, sizeof(out) - k, " %c[%.5g..%.5g ~%.5g]", kCh[c], mn[c], mx[c],
                                        sum[c] / static_cast<double>(fin[c]))
                        : std::snprintf(out + k, sizeof(out) - k, " %c[-]", kCh[c]);
        }
        if (nch == 0 && room()) {
            k += std::snprintf(out + k, sizeof(out) - k, " (VkFormat %d not decoded)", static_cast<int>(fmt));
        }
        if (bad && room()) {
            k += std::snprintf(out + k, sizeof(out) - k, " nan/inf %llu", static_cast<unsigned long long>(bad));
        }
        if (step > 1 && room()) {
            k += std::snprintf(out + k, sizeof(out) - k, " (ranges: every %llu-th)", static_cast<unsigned long long>(step));
        }
    }
    if (room()) {
        std::snprintf(out + k, sizeof(out) - k, " hash %016llx",
                      static_cast<unsigned long long>(frame_probe::rd_hash(p, bytes)));
    }
    return out;
}

// After a present (frame_probe::on_present, outside its lock): logs a dump whose command buffer has completed.
void on_present(uint64_t fnum) {
    if (!g_on.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    if (!g_inflight) return;
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    if (g_submit_seq == 0 || g_submit_seq > done) {
        if (fnum < g_frame + 240) return;
        // The GPU may still write the buffer: it is left allocated (a diagnostic leak).
        MLR_LOGW(kTag, "TEXDUMP: the dump of frame %llu was %s within 240 frames: dropped",
                 static_cast<unsigned long long>(g_frame), g_submit_seq ? "not completed" : "not committed");
        g_buf = {};
    } else {
        const uint32_t n = ++g_seq;
        const uint8_t* data = static_cast<const uint8_t*>(g_buf.mapped);
        MLR_LOGI(kTag, "TEXDUMP #%u f=%llu q=%llu: %s | %zu textures, %zu texture buffers, %llu KiB read back", n,
                 static_cast<unsigned long long>(g_frame), static_cast<unsigned long long>(g_submit_seq),
                 g_what.c_str(), g_imgs.size(), g_tbufs.size(),
                 static_cast<unsigned long long>(g_buf.buffer != VK_NULL_HANDLE ? g_buf.size >> 10 : 0));
        for (const ImgRec& r : g_imgs) {
            MLR_LOGI(kTag, "TEXDUMP #%u %s id=0x%llx VkFormat %d (MTL %llu) type %llu %ux%ux%u mips %u layers %u "
                     "(layer %u read) view@%u+%u usage 0x%llx storage %s (options 0x%llx) layout %d%s%s", n,
                     r.where.c_str(), static_cast<unsigned long long>(r.tex_id), static_cast<int>(r.fmt),
                     static_cast<unsigned long long>(r.mtl_fmt), static_cast<unsigned long long>(r.type), r.w, r.h, r.d,
                     r.mips, r.layers, r.layer, r.view_mip, r.view_levels, static_cast<unsigned long long>(r.usage),
                     storage_name(r.options), static_cast<unsigned long long>(r.options), r.layout,
                     r.note.empty() ? "" : " | ", r.note.c_str());
            if (r.image != VK_NULL_HANDLE) {
                for (const std::string& h : tex_hist::describe(r.image)) {
                    MLR_LOGI(kTag, "TEXHIST #%u %s %s", n, r.where.c_str(), h.c_str());
                }
            }
            if (!data) continue;
            for (const Level& l : r.levels) {
                const std::string st = unit_stats(r.fmt, r.unit, r.blk == 1, data + l.off, l.bytes);
                MLR_LOGI(kTag, "TEXDUMP #%u %s   mip %u %ux%u%s: %s", n, r.where.c_str(), l.mip, l.w, l.h,
                         l.d > 1 ? (std::string("x") + std::to_string(l.d)).c_str() : "", st.c_str());
            }
        }
        for (const TbufRec& r : g_tbufs) {
            const uint8_t* p = r.gpu ? (data ? data + r.off : nullptr) : (r.cpu.empty() ? nullptr : r.cpu.data());
            std::string vals, st = r.note.empty() ? std::string("no data") : r.note;
            if (p && r.elems) {
                char b[64];
                for (uint64_t i = 0; i < std::min<uint64_t>(r.elems, g_vals); ++i) {
                    float v[4] = {0, 0, 0, 0};
                    const uint32_t k = frame_probe::decode(r.fmt, p + i * r.bpp, v);
                    vals += ' ';
                    if (k == 0) {
                        for (uint32_t j = 0; j < std::min<uint32_t>(r.bpp, 8); ++j) {
                            std::snprintf(b, sizeof(b), "%02x", p[i * r.bpp + j]);
                            vals += b;
                        }
                        continue;
                    }
                    for (uint32_t c = 0; c < k; ++c) {
                        std::snprintf(b, sizeof(b), c ? ",%.5g" : "%.5g", v[c]);
                        vals += b;
                    }
                }
                st = unit_stats(r.fmt, r.bpp, true, p, r.elems * r.bpp);
            }
            MLR_LOGI(kTag, "TEXDUMP #%u %s texture buffer id=0x%llx VkFormat %d (MTL %llu) %llu bytes, %llu elements of "
                     "%u B read (%s): first%s | %s", n, r.where.c_str(), static_cast<unsigned long long>(r.tex_id),
                     static_cast<int>(r.fmt), static_cast<unsigned long long>(r.mtl_fmt),
                     static_cast<unsigned long long>(r.bytes), static_cast<unsigned long long>(r.elems), r.bpp,
                     r.gpu ? "GPU view after the pass" : "CPU view when the pass ended", vals.c_str(), st.c_str());
        }
        if (g_buf.buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_buf);
        g_buf = {};
    }
    g_inflight = false;
    g_cb = nullptr;
    g_imgs.clear();
    g_tbufs.clear();
    if (g_left == 0) {
        g_on.store(false, std::memory_order_relaxed);
        MLR_LOGI(kTag, "TEXDUMP: done (%u dumps logged so far); create %s for more", g_seq, kFile);
    }
}
}  // namespace tex_dump
