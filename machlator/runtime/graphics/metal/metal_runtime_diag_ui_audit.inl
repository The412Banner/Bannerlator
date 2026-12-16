// Part of metal_runtime.cpp: interface audit (UIAUDIT lines). Included there, inside namespace machlator::gfx::metal and
// its anonymous namespace, after the frame probe and the diagnostic watch: it is not a translation unit of its own.

// --- Interface audit (2026-12-07, Cyberpunk 2077 on Adreno 840: 3D on screen, no interface and no text) ----------------
// Turnip on the Adreno 840 (a8xx gen2) draws the game's world but none of its interface, on every driver build the
// tester tried, while the Adreno 825 / 830 show it. The draws are recorded (draws per frame as on the 825) and no
// shader, pipeline or GPU error is logged, so the question is what those draws do on the GPU. This audit puts in one log
// what decides that, without a second run:
//   * in a few frames (windows) every render pass is logged with its attachments (texture id, format, size, load /
//     store actions, clear values) and its draws grouped by state: shaders, per-attachment blending and write mask,
//     alpha to coverage, depth test / write / compare, stencil test (per face: compare, fail / pass / depth-fail ops,
//     read / write masks, reference), cull mode, winding, viewport and scissor. A state is written once per frame
//     ("S<n>" lines) and the passes name them with their draw counts. Compute encoders are listed with their kernels.
//   * a summary per audited frame: the largest colour target (the screen), the last pass that writes depth (the end of
//     the 3D work), and the interface candidates: passes after it with blended draws into a target of the screen's size
//     (or into the drawable), the passes that test stencil.
//   * the frame after (30 presents later) is audited again with the frame probe on (frame_probe::request_auto): every
//     attachment of every pass is read back after the pass (16x16 texels: per-channel ranges, zero counts; "PROBE" lines,
//     pass numbers as in the UIAUDIT lines). That shows whether an interface pass changed its target and whether its
//     alpha is zero. The probe synchronizes every pass (a full barrier each): a fault that comes from a missing barrier
//     can look fixed there; the first, unprobed frame of the window is the undisturbed one.
// On by itself on the Adreno 840 (device::gpu_model_code() == 0x840); on any other GPU with the file
// <log dir>/machlator_ui_audit, to compare with a phone that shows the interface. Words in that file: "off" (not even on
// the 840), "noprobe" (no probed frames), and up to 6 numbers = the window times in seconds after the first frame
// (default 25 60 150). Bounded: at most kMaxPassLines passes, kMaxStates states and kMaxCsLines compute encoders per
// frame, kProbeCap sample sets per probed frame, no probe in a frame with more than kProbeMaxPasses passes (a world frame
// has thousands of sample sets). Off = one relaxed atomic load per pass / draw / dispatch.
namespace ui_audit {
constexpr uint32_t kMaxPassLines = 96;
constexpr uint32_t kMaxStates = 64;
constexpr uint32_t kMaxCsLines = 32;
constexpr uint32_t kProbeCap = 400;
constexpr uint32_t kProbeMaxPasses = 150;
constexpr uint64_t kProbeAfter = 30;  // presents between a window's plain frame and its probed frame

struct PassRec {
    uint64_t frame = 0;
    uint32_t idx = 0, probe_pass = 0, w = 0, h = 0;
    std::string atts;
    std::vector<std::pair<uint32_t, uint32_t>> states;  // (state id, draws)
    uint32_t draws = 0, unlisted = 0;                   // unlisted: draws past kMaxStates distinct states
    bool blend = false, depth_write = false, stencil = false, swap = false;
    VkFormat c0 = VK_FORMAT_UNDEFINED;
    uint64_t c0_id = 0;
};
struct PassSum {
    uint32_t idx = 0, probe_pass = 0, w = 0, h = 0, draws = 0;
    bool blend = false, depth_write = false, stencil = false, swap = false;
    VkFormat c0 = VK_FORMAT_UNDEFINED;
    uint64_t c0_id = 0;
};
struct CsRec {
    uint32_t dispatches = 0;
    std::string tags;
};

std::atomic<bool> g_enabled{false};
std::atomic<uint64_t> g_frame{~0ULL};  // g_present_count value whose work is audited
std::atomic<uint32_t> g_open_n{0};     // passes / compute encoders being audited (fast path for draws)
std::mutex g_mtx;                      // a leaf lock
// Guarded by g_mtx.
std::unordered_map<const void*, PassRec> g_open;
std::unordered_map<const void*, CsRec> g_cs;
std::unordered_map<std::string, uint32_t> g_states;
std::vector<PassSum> g_sums;
uint32_t g_pass_n = 0, g_pass_lines = 0, g_cs_n = 0, g_cs_lines = 0, g_cs_dispatches = 0, g_draws = 0;
bool g_probed = false;
// Schedule (present thread only).
bool g_inited = false, g_probe_on = true;
std::vector<uint32_t> g_windows_s;
size_t g_next_window = 0;
std::chrono::steady_clock::time_point g_t0;
uint64_t g_probe_at = 0;          // present number at which the window's probe is requested (0 = none)
bool g_wait_probe = false;        // request_auto accepted: audit the frame the probe arms
uint64_t g_flush_at = ~0ULL;      // present number at which the audited frame's summary is logged
uint32_t g_last_passes = 0;       // passes of the last audited frame (probe budget)

bool on() { return g_frame.load(std::memory_order_relaxed) == g_present_count.load(std::memory_order_relaxed); }

const char* load_name(uint64_t a) { return a == 1 ? "load" : a == 2 ? "clear" : "dontcare"; }
const char* store_name(uint64_t a) {
    switch (a) {
        case 0: return "dontcare";
        case 1: return "store";
        case 2: return "resolve";
        case 3: return "store+resolve";
        default: return "unknown";
    }
}

// Pass begin (cb_render_encoder_impl, after the frame probe took its pass number): attachments of the pass.
void on_pass_begin(MlrMTLRenderCommandEncoder* enc, MlrMTLRenderPassColorAttachment* const* catts, const RtSignature& sig,
                   MlrMTLRenderPassColorAttachment* da, MlrMTLRenderPassColorAttachment* sa, MlrMTLTexture* ds_tex,
                   VkExtent2D ext) {
    if (!g_enabled.load(std::memory_order_relaxed) || !enc || !on()) return;
    PassRec r;
    r.frame = g_frame.load(std::memory_order_relaxed);
    r.probe_pass = enc->probe_pass;
    r.w = ext.width;
    r.h = ext.height;
    r.swap = enc->is_swapchain_pass;
    char b[256];
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        const MlrMTLRenderPassColorAttachment* a = catts[i];
        if (!a || !a->texture || sig.color[i] == VK_FORMAT_UNDEFINED) continue;
        const MlrMTLTexture* t = a->texture;
        if (r.c0 == VK_FORMAT_UNDEFINED) {
            r.c0 = sig.color[i];
            r.c0_id = t->gpu_id;
        }
        int n = std::snprintf(b, sizeof(b), " c%u=0x%llx %s(%d) %ux%u mip%llu %s", i,
                              static_cast<unsigned long long>(t->gpu_id), mtl_pixel_format_name(t->mtl_pixel_format),
                              static_cast<int>(sig.color[i]), t->vk_img.width, t->vk_img.height,
                              static_cast<unsigned long long>(t->view_base_mip + a->level), load_name(a->load_action));
        if (a->load_action == 2 && n > 0 && n < static_cast<int>(sizeof(b))) {
            n += std::snprintf(b + n, sizeof(b) - n, "(%.3g,%.3g,%.3g,%.3g)", a->clear_color.r, a->clear_color.g,
                               a->clear_color.b, a->clear_color.a);
        }
        if (n > 0 && n < static_cast<int>(sizeof(b))) {
            std::snprintf(b + n, sizeof(b) - n, "/%s%s", store_name(a->store_action), t->is_swapchain_image ? " SWAP" : "");
        }
        r.atts += b;
    }
    if (ds_tex && sig.ds != VK_FORMAT_UNDEFINED) {
        int n = std::snprintf(b, sizeof(b), " ds=0x%llx %s(%d) %ux%u",
                              static_cast<unsigned long long>(ds_tex->gpu_id),
                              mtl_pixel_format_name(ds_tex->mtl_pixel_format), static_cast<int>(sig.ds),
                              ds_tex->vk_img.width, ds_tex->vk_img.height);
        if (da && n > 0 && n < static_cast<int>(sizeof(b))) {
            n += std::snprintf(b + n, sizeof(b) - n, " depth %s", load_name(da->load_action));
            if (da->load_action == 2 && n > 0 && n < static_cast<int>(sizeof(b))) {
                n += std::snprintf(b + n, sizeof(b) - n, "(%.4g)", da->clear_depth);
            }
            if (n > 0 && n < static_cast<int>(sizeof(b))) n += std::snprintf(b + n, sizeof(b) - n, "/%s", store_name(da->store_action));
        }
        if (vk_format_has_stencil(sig.ds) && n > 0 && n < static_cast<int>(sizeof(b))) {
            if (sa) {
                n += std::snprintf(b + n, sizeof(b) - n, " stencil %s", load_name(sa->load_action));
                if (sa->load_action == 2 && n > 0 && n < static_cast<int>(sizeof(b))) {
                    n += std::snprintf(b + n, sizeof(b) - n, "(%u)", sa->clear_stencil);
                }
                if (n > 0 && n < static_cast<int>(sizeof(b))) std::snprintf(b + n, sizeof(b) - n, "/%s", store_name(sa->store_action));
            } else {
                // No stencil attachment descriptor: the pass's render pass keeps the stencil aspect as Load / Store
                // when the depth one loads, otherwise as the depth's actions (cb_render_encoder_impl).
                std::snprintf(b + n, sizeof(b) - n, " stencil (no descriptor)");
            }
        }
        r.atts += b;
    }
    if (r.atts.empty()) r.atts = " (no attachments)";
    std::lock_guard lock(g_mtx);
    r.idx = ++g_pass_n;
    g_open[enc] = std::move(r);
    g_open_n.fetch_add(1, std::memory_order_relaxed);
}

void blend_text(std::string& s, uint32_t slot, const VkPipelineColorBlendAttachmentState& a) {
    char b[160];
    if (!a.blendEnable) {
        std::snprintf(b, sizeof(b), " c%u[noblend wm=%x]", slot, a.colorWriteMask);
    } else {
        std::snprintf(b, sizeof(b), " c%u[rgb %u*s %u %u*d, a %u*s %u %u*d wm=%x]", slot, a.srcColorBlendFactor,
                      a.colorBlendOp, a.dstColorBlendFactor, a.srcAlphaBlendFactor, a.alphaBlendOp, a.dstAlphaBlendFactor,
                      a.colorWriteMask);
    }
    s += b;
}

void face_text(std::string& s, const char* name, const StencilFace& f, uint32_t ref) {
    char b[128];
    std::snprintf(b, sizeof(b), " %s[cmp=%u fail=%u pass=%u zfail=%u rmask=%x wmask=%x ref=%u]", name, f.cmp, f.fail,
                  f.pass, f.depth_fail, f.read_mask & 0xFF, f.write_mask & 0xFF, ref);
    s += b;
}

// Every draw (probe_log_draw): its state, counted in its pass. A sub-encoder of a parallel encoder counts in its root's
// pass. Blend factors / ops / masks are VkBlendFactor / VkBlendOp / VkColorComponentFlags numbers; compare functions and
// stencil operations are MTLCompareFunction / MTLStencilOperation numbers (the same as VkCompareOp / VkStencilOp).
void on_draw(MlrMTLRenderCommandEncoder* enc) {
    if (g_open_n.load(std::memory_order_relaxed) == 0 || !enc || !enc->active_pso) return;
    const void* root = (enc->parallel_child && enc->parallel_root) ? static_cast<const void*>(enc->parallel_root)
                                                                   : static_cast<const void*>(enc);
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    const RtSignature& sig = enc->active_sig;
    const bool has_d = vk_format_has_depth(sig.ds), has_s = vk_format_has_stencil(sig.ds);
    const EncoderRasterState& r = enc->raster;
    const DepthStencilValues& ds = r.ds;
    const bool depth_test = has_d && (ds.depth_cmp != 7 || ds.depth_write);
    const bool depth_write = has_d && ds.depth_write;
    const bool stencil = has_s && (ds.front.active() || ds.back.active());
    bool blend = false;
    std::string key = trace_fn_tag(pso->vertex_fn) + " " + (pso->fragment_fn ? trace_fn_tag(pso->fragment_fn) : "fs:none");
    if (!pso->rasterization_enabled) key += " NORASTER";
    if (!(pso->sig == sig)) key += " (pso built for other formats: variant)";
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        if (sig.color[i] == VK_FORMAT_UNDEFINED) continue;
        blend_text(key, i, pso->blend[i]);
        blend = blend || (pso->blend[i].blendEnable && pso->blend[i].colorWriteMask != 0);
    }
    if (pso->blend.alpha_to_coverage) key += " a2c";
    char b[200];
    if (has_d) {
        std::snprintf(b, sizeof(b), " depth[test=%d write=%d cmp=%u]", depth_test ? 1 : 0, depth_write ? 1 : 0, ds.depth_cmp);
        key += b;
    }
    if (has_s) {
        if (!stencil) {
            key += " stencil[off]";
        } else {
            key += " stencil[on";
            face_text(key, "front", ds.front, r.stencil_ref_front);
            face_text(key, "back", ds.back, r.stencil_ref_back);
            key += "]";
        }
    }
    std::snprintf(b, sizeof(b), " cull=%u wind=%u vp=%.0f,%.0f,%.0fx%.0f z%.2g..%.2g sc=%d,%d,%ux%u", r.cull, r.winding,
                  enc->cur_vp.x, enc->cur_vp.y, enc->cur_vp.width, enc->cur_vp.height, enc->cur_vp.minDepth,
                  enc->cur_vp.maxDepth, enc->cur_sc.offset.x, enc->cur_sc.offset.y, enc->cur_sc.extent.width,
                  enc->cur_sc.extent.height);
    key += b;
    std::lock_guard lock(g_mtx);
    auto it = g_open.find(root);
    if (it == g_open.end()) return;
    PassRec& p = it->second;
    ++p.draws;
    ++g_draws;
    p.blend = p.blend || blend;
    p.depth_write = p.depth_write || depth_write;
    p.stencil = p.stencil || stencil;
    auto st = g_states.find(key);
    if (st == g_states.end()) {
        if (g_states.size() >= kMaxStates) {
            ++p.unlisted;
            return;
        }
        st = g_states.emplace(key, static_cast<uint32_t>(g_states.size()) + 1).first;
        MLR_LOGI(kTag, "UIAUDIT f=%llu S%u: %s", static_cast<unsigned long long>(p.frame), st->second, key.c_str());
    }
    for (auto& [id, n] : p.states) {
        if (id == st->second) {
            ++n;
            return;
        }
    }
    p.states.emplace_back(st->second, 1u);
}

// Pass end (enc_end_encoding, the root or plain encoder): one line per pass.
void on_pass_end(MlrMTLRenderCommandEncoder* enc) {
    if (g_open_n.load(std::memory_order_relaxed) == 0 || !enc) return;
    std::lock_guard lock(g_mtx);
    auto it = g_open.find(enc);
    if (it == g_open.end()) return;
    PassRec p = std::move(it->second);
    g_open.erase(it);
    g_open_n.fetch_sub(1, std::memory_order_relaxed);
    PassSum s;
    s.idx = p.idx;
    s.probe_pass = p.probe_pass;
    s.w = p.w;
    s.h = p.h;
    s.draws = p.draws;
    s.blend = p.blend;
    s.depth_write = p.depth_write;
    s.stencil = p.stencil;
    s.swap = p.swap;
    s.c0 = p.c0;
    s.c0_id = p.c0_id;
    g_sums.push_back(s);
    if (g_pass_lines >= kMaxPassLines) return;
    ++g_pass_lines;
    std::string sts;
    char b[32];
    for (const auto& [id, n] : p.states) {
        std::snprintf(b, sizeof(b), " S%ux%u", id, n);
        sts += b;
    }
    if (p.unlisted) {
        std::snprintf(b, sizeof(b), " +%u unlisted", p.unlisted);
        sts += b;
    }
    char pp[32] = "";
    if (p.probe_pass) std::snprintf(pp, sizeof(pp), " (probe pass#%u)", p.probe_pass);
    MLR_LOGI(kTag, "UIAUDIT f=%llu pass %u%s %ux%u%s | draws=%u verts=%llu%s |%s%s%s%s",
             static_cast<unsigned long long>(p.frame), p.idx, pp, p.w, p.h, p.atts.c_str(), p.draws,
             static_cast<unsigned long long>(enc->prof_verts), sts.empty() ? " (no draws)" : sts.c_str(),
             p.blend ? " blend" : "", p.depth_write ? " depthwrite" : "", p.stencil ? " stenciltest" : "",
             p.swap ? " SWAPCHAIN" : "");
}

// Compute dispatches of the audited frame (cenc dispatch path) and the end of their encoder.
void on_dispatch(MlrMTLComputeCommandEncoder* enc, const uint32_t grid[3]) {
    if (!g_enabled.load(std::memory_order_relaxed) || !enc || !enc->active_pso || !on()) return;
    const std::string tag = trace_fn_tag(enc->active_pso->fn);
    std::lock_guard lock(g_mtx);
    auto [it, fresh] = g_cs.try_emplace(enc);
    if (fresh) g_open_n.fetch_add(1, std::memory_order_relaxed);
    CsRec& c = it->second;
    ++c.dispatches;
    ++g_cs_dispatches;
    if (c.tags.size() < 300 && c.tags.find(tag) == std::string::npos) {
        char b[48];
        std::snprintf(b, sizeof(b), "[%ux%ux%u]", grid[0], grid[1], grid[2]);
        c.tags += " " + tag + b;
    }
}
void on_compute_end(MlrMTLComputeCommandEncoder* enc) {
    if (g_open_n.load(std::memory_order_relaxed) == 0 || !enc) return;
    std::lock_guard lock(g_mtx);
    auto it = g_cs.find(enc);
    if (it == g_cs.end()) return;
    CsRec c = std::move(it->second);
    g_cs.erase(it);
    g_open_n.fetch_sub(1, std::memory_order_relaxed);
    ++g_cs_n;
    if (g_cs_lines >= kMaxCsLines) return;
    ++g_cs_lines;
    MLR_LOGI(kTag, "UIAUDIT f=%llu compute %u (after pass %u): %u dispatches:%s",
             static_cast<unsigned long long>(g_frame.load(std::memory_order_relaxed)), g_cs_n, g_pass_n, c.dispatches,
             c.tags.c_str());
}

// Summary of the audited frame; then the state is cleared. Caller: the present thread, g_mtx not held.
void flush(uint64_t frame) {
    g_frame.store(~0ULL, std::memory_order_relaxed);
    std::lock_guard lock(g_mtx);
    const uint32_t still_open = static_cast<uint32_t>(g_open.size() + g_cs.size());
    g_open.clear();
    g_cs.clear();
    g_open_n.store(0, std::memory_order_relaxed);
    std::sort(g_sums.begin(), g_sums.end(), [](const PassSum& a, const PassSum& b) { return a.idx < b.idx; });
    uint32_t big_w = 0, big_h = 0, last_depth = 0;
    for (const PassSum& s : g_sums) {
        if (s.c0 != VK_FORMAT_UNDEFINED && static_cast<uint64_t>(s.w) * s.h > static_cast<uint64_t>(big_w) * big_h) {
            big_w = s.w;
            big_h = s.h;
        }
        if (s.depth_write && s.draws) last_depth = s.idx;
    }
    std::string ui, sten;
    char b[160];
    uint32_t n_ui = 0;
    for (const PassSum& s : g_sums) {
        if (s.stencil && sten.size() < 600) {
            std::snprintf(b, sizeof(b), " %u", s.idx);
            sten += b;
        }
        const bool screen = s.swap || (s.w == big_w && s.h == big_h);
        if (s.idx > last_depth && s.blend && s.draws && screen) {
            ++n_ui;
            if (ui.size() < 900) {
                char pp[24] = "";
                if (s.probe_pass) std::snprintf(pp, sizeof(pp), "probe pass#%u, ", s.probe_pass);
                std::snprintf(b, sizeof(b), " %u(%s%u draws, c0 0x%llx VkFormat %d%s%s)", s.idx, pp, s.draws,
                              static_cast<unsigned long long>(s.c0_id), static_cast<int>(s.c0),
                              s.stencil ? ", stencil test" : "", s.swap ? ", swapchain" : "");
                ui += b;
            }
        }
    }
    MLR_LOGI(kTag, "UIAUDIT f=%llu summary%s: %u render passes (%u logged, %u still open at the summary), %u draws, %u "
             "states (%s), %u compute encoders with %u dispatches | largest colour target %ux%u | last pass writing "
             "depth: %u | interface candidates (blended draws into a %ux%u target after it): %u:%s | passes testing "
             "stencil:%s", static_cast<unsigned long long>(frame), g_probed ? " (probed frame)" : "", g_pass_n,
             g_pass_lines, still_open, g_draws, static_cast<uint32_t>(g_states.size()),
             g_states.size() >= kMaxStates ? "cap reached" : "all listed", g_cs_n, g_cs_dispatches, big_w, big_h,
             last_depth, big_w, big_h, n_ui, ui.empty() ? " none" : ui.c_str(), sten.empty() ? " none" : sten.c_str());
    g_last_passes = g_pass_n;
    g_states.clear();
    g_sums.clear();
    g_pass_n = g_pass_lines = g_cs_n = g_cs_lines = g_cs_dispatches = g_draws = 0;
    g_probed = false;
}

void start_frame(uint64_t fnum, bool probed) {
    {
        std::lock_guard lock(g_mtx);
        g_probed = probed;
    }
    g_frame.store(fnum, std::memory_order_relaxed);
    g_flush_at = fnum + 3;
    MLR_LOGI(kTag, "UIAUDIT f=%llu: auditing this frame%s", static_cast<unsigned long long>(fnum),
             probed ? " together with the frame probe (PROBE lines of the same frame)" : "");
}

// Reads the marker once and logs the plan. Present thread.
void init() {
    g_inited = true;
    g_t0 = std::chrono::steady_clock::now();
    const bool a840 = device::gpu_model_code() == 0x840;
    const std::string dir = frame_probe::log_dir();
    const std::string path = dir.empty() ? std::string() : dir + "/machlator_ui_audit";
    bool marker = false, off = false;
    std::vector<uint32_t> secs;
    if (!path.empty()) {
        if (FILE* f = std::fopen(path.c_str(), "r")) {
            marker = true;
            char line[256];
            while (std::fgets(line, sizeof(line), f)) {
                char* save = nullptr;
                for (char* w = strtok_r(line, " \t\r\n,;", &save); w; w = strtok_r(nullptr, " \t\r\n,;", &save)) {
                    if (std::strcmp(w, "off") == 0) off = true;
                    else if (std::strcmp(w, "noprobe") == 0) g_probe_on = false;
                    else if (std::isdigit(static_cast<unsigned char>(w[0])) && secs.size() < 6) {
                        secs.push_back(static_cast<uint32_t>(std::strtoul(w, nullptr, 10)));
                    }
                }
            }
            std::fclose(f);
        }
    }
    if (off || (!a840 && !marker)) {
        if (marker) MLR_LOGI(kTag, "UIAUDIT: %s says off: no interface audit", path.c_str());
        return;
    }
    if (secs.empty()) secs = {25, 60, 150};
    std::sort(secs.begin(), secs.end());
    g_windows_s = secs;
    std::string when;
    for (uint32_t s : secs) when += " " + std::to_string(s) + "s";
    g_enabled.store(true, std::memory_order_relaxed);
    MLR_LOGI(kTag, "UIAUDIT: interface audit on (%s): windows at%s after the first frame, each one plain frame and %s; "
             "lines UIAUDIT (passes, states, compute, summary)%s. Blend numbers: VkBlendFactor / VkBlendOp, wm = "
             "VkColorComponentFlags (r1 g2 b4 a8); compare / stencil ops: MTLCompareFunction / MTLStencilOperation",
             a840 && !marker ? "by itself on Adreno 840" : ("marker " + path).c_str(), when.c_str(),
             g_probe_on ? "a probed frame 30 presents later" : "no probed frame (noprobe)",
             g_probe_on ? " and PROBE (texels of every attachment after each pass)" : "");
}

// After every present (submit path, right after frame_probe::on_present).
void on_present(uint64_t fnum) {
    if (!g_inited) init();
    if (!g_enabled.load(std::memory_order_relaxed)) return;
    if (fnum >= g_flush_at) {
        flush(g_frame.load(std::memory_order_relaxed));
        g_flush_at = ~0ULL;
    }
    if (g_wait_probe && frame_probe::g_frame.load(std::memory_order_relaxed) == fnum) {
        g_wait_probe = false;
        if (g_flush_at == ~0ULL) start_frame(fnum, true);
        return;
    }
    if (g_probe_at && fnum >= g_probe_at && g_flush_at == ~0ULL && !g_wait_probe) {
        g_probe_at = 0;
        if (g_last_passes > kProbeMaxPasses) {
            MLR_LOGI(kTag, "UIAUDIT: no probed frame in this window: the audited frame had %u render passes (more than "
                     "%u: a world frame, too many sample sets)", g_last_passes, kProbeMaxPasses);
        } else if (frame_probe::request_auto("ui_audit", kProbeCap)) {
            g_wait_probe = true;
        } else {
            MLR_LOGI(kTag, "UIAUDIT: no probed frame in this window: another frame probe is pending");
        }
        return;
    }
    if (g_next_window >= g_windows_s.size() || g_flush_at != ~0ULL || g_wait_probe || g_probe_at) return;
    const auto el = std::chrono::steady_clock::now() - g_t0;
    if (el < std::chrono::seconds(g_windows_s[g_next_window])) return;
    ++g_next_window;
    start_frame(fnum, false);
    if (g_probe_on) g_probe_at = fnum + kProbeAfter;
}
}  // namespace ui_audit
