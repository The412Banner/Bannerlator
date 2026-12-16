// metal_runtime.cpp, part: Skinning, LRZ stencil and compute threadgroup statistics.
// skin_stats, lrz_stats, cs_tg_stats: counted per draw / dispatch, one log line each every 10 s.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Vertices drawn by skinned vertex shaders (spirv_vs_skinned) against all others, by kind of pass: G-buffer (depth
// and three or more colour targets), depth-only (shadows, depth prepass) and the rest. Counted per encoder and added
// once per pass; one log line every 10 s with per-frame averages. It tells whether skinning the characters once per
// frame and reusing the result in the later passes could pay: only the vertices of the second and later passes of a
// mesh would be saved.
namespace skin_stats {
std::atomic<uint64_t> g_skin_v[3], g_static_v[3], g_skin_d[3];
inline void count_draw(MlrMTLRenderCommandEncoder* enc, uint64_t verts) {
    const MlrMTLFunction* vs = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
    if (vs && vs->skinned) {
        enc->skin_verts += verts;
        ++enc->skin_draws;
    } else {
        enc->static_verts += verts;
    }
}
inline void add_pass(const MlrMTLRenderCommandEncoder* enc) {
    const int k = enc->pass_kind < 3 ? enc->pass_kind : 0;
    if (enc->skin_verts) g_skin_v[k].fetch_add(enc->skin_verts, std::memory_order_relaxed);
    if (enc->static_verts) g_static_v[k].fetch_add(enc->static_verts, std::memory_order_relaxed);
    if (enc->skin_draws) g_skin_d[k].fetch_add(enc->skin_draws, std::memory_order_relaxed);
}
// Called from the present path under its statistics lock, once per game frame (generated frames are not counted).
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t sv[3], st[3], sd[3];
    for (int k = 0; k < 3; ++k) {
        sv[k] = g_skin_v[k].exchange(0, std::memory_order_relaxed);
        st[k] = g_static_v[k].exchange(0, std::memory_order_relaxed);
        sd[k] = g_skin_d[k].exchange(0, std::memory_order_relaxed);
    }
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    MLR_LOGI(kTag, "Skinning %.1fs, per game frame: skinned vertices G-buffer %.0fk (%.0f draws), depth-only %.0fk "
             "(%.0f draws), other %.0fk (%.0f draws); static vertices G-buffer %.0fk, depth-only %.0fk, other %.0fk",
             secs, sv[1] / frames / 1e3, sd[1] / frames, sv[2] / frames / 1e3, sd[2] / frames, sv[0] / frames / 1e3,
             sd[0] / frames, st[1] / frames / 1e3, st[2] / frames / 1e3, st[0] / frames / 1e3);
}
}  // namespace skin_stats

// Geometry per mesh (0.2.16, performance diagnostics only): Palworld draws ~27 M indices a frame at its Low settings
// (13.7 M in G-buffer passes, 13.7 M depth-only) and is vertex-bound. Each indexed draw is keyed by index buffer +
// offset + index count + vertex shader (one mesh section at one LOD: UE gives every LOD its own index range), counted
// with its instances; every 10 s the top meshes by indices with their pass kinds, and for each one's index buffer the
// other index ranges drawn from it (a buffer drawn with one large count only, near and far alike, suggests LOD 0
// everywhere). Plus the share of instanced draws (foliage / HISM) in the total.
namespace geo_stats {
struct Key {
    const void* ib;
    uint64_t off;
    uint32_t count;
    const void* vs;
    bool operator==(const Key& o) const { return ib == o.ib && off == o.off && count == o.count && vs == o.vs; }
};
struct KeyHash {
    size_t operator()(const Key& k) const {
        uint64_t h = reinterpret_cast<uintptr_t>(k.ib) * 0x9E3779B97F4A7C15ull;
        h ^= (k.off + 0x632BE59BD9B4E019ull + (h << 6) + (h >> 2));
        h ^= (static_cast<uint64_t>(k.count) * 0xC2B2AE3D27D4EB4Full + (h << 6) + (h >> 2));
        h ^= (reinterpret_cast<uintptr_t>(k.vs) + (h << 6) + (h >> 2));
        return static_cast<size_t>(h);
    }
};
struct Agg {
    uint64_t draws = 0, inst = 0, idx = 0, max_inst = 0;
    uint64_t idx_kind[3]{};
    uint64_t ib_addr = 0;
    std::string vs_tag;
};
std::mutex g_mtx;
std::unordered_map<Key, Agg, KeyHash> g_map;  // guarded by g_mtx; emptied by every log
uint64_t g_dropped = 0;                      // guarded by g_mtx: draws of new keys past kMaxKeys

inline void count_indexed(const MlrMTLRenderCommandEncoder* enc, const MlrMTLBuffer* ib, uint64_t off, uint64_t count,
                          uint64_t inst) {
    if (!g_perf_diag || !ib) return;
    constexpr size_t kMaxKeys = 20000;
    const MlrMTLFunction* vs = enc->active_pso ? enc->active_pso->vertex_fn : nullptr;
    const uint64_t n = std::max<uint64_t>(1, inst);
    const int k = enc->pass_kind < 3 ? enc->pass_kind : 0;
    const Key key{ib, off, static_cast<uint32_t>(count), vs};
    std::lock_guard lk(g_mtx);
    auto it = g_map.find(key);
    if (it == g_map.end()) {
        if (g_map.size() >= kMaxKeys) {
            ++g_dropped;
            return;
        }
        it = g_map.emplace(key, Agg{}).first;
        it->second.ib_addr = ib->vk_buf.device_address;
        it->second.vs_tag = vs ? trace_fn_tag(vs) : std::string("vs:?");
    }
    Agg& a = it->second;
    ++a.draws;
    a.inst += n;
    a.idx += count * n;
    a.idx_kind[k] += count * n;
    a.max_inst = std::max(a.max_inst, n);
}

void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    std::vector<std::pair<Key, Agg>> v;
    uint64_t dropped = 0;
    {
        std::lock_guard lk(g_mtx);
        v.reserve(g_map.size());
        for (auto& [k, a] : g_map) v.emplace_back(k, std::move(a));
        g_map.clear();
        dropped = g_dropped;
        g_dropped = 0;
    }
    if (v.empty() || !g_perf_diag) return;
    uint64_t total = 0, inst_idx = 0, draws = 0, kind[3]{};
    // Per index buffer: its index ranges (count -> draws), to see whether more than one LOD of a mesh is drawn.
    std::unordered_map<const void*, std::map<uint32_t, uint64_t>> per_ib;
    for (const auto& [k, a] : v) {
        total += a.idx;
        draws += a.draws;
        if (a.max_inst > 1) inst_idx += a.idx;
        for (int i = 0; i < 3; ++i) kind[i] += a.idx_kind[i];
        per_ib[k.ib][k.count] += a.draws;
    }
    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second.idx > y.second.idx; });
    uint64_t top_sum = 0;
    for (size_t i = 0; i < v.size() && i < 16; ++i) top_sum += v[i].second.idx;
    MLR_LOGI(kTag, "Geometry %.1fs, per frame: %.0fk indices in %.0f indexed draws of %zu meshes (index range + vertex "
             "shader) | G-buffer %.0fk, depth-only %.0fk, other %.0fk | instanced draws carry %.0f%% | top 16 meshes "
             "%.0f%% of all%s", secs, total / frames / 1e3, draws / frames, v.size(), kind[1] / frames / 1e3,
             kind[2] / frames / 1e3, kind[0] / frames / 1e3, total ? 100.0 * inst_idx / total : 0.0,
             total ? 100.0 * top_sum / total : 0.0, dropped ? " (some draws not counted: too many meshes)" : "");
    for (size_t i = 0; i < v.size() && i < 16; ++i) {
        const Key& k = v[i].first;
        const Agg& a = v[i].second;
        std::string ranges;
        const auto& r = per_ib[k.ib];
        size_t shown = 0;
        for (auto it = r.rbegin(); it != r.rend() && shown < 8; ++it, ++shown) {
            char item[48];
            std::snprintf(item, sizeof(item), "%s%u:%.1f", ranges.empty() ? "" : " ", it->first, it->second / frames);
            ranges += item;
        }
        if (r.size() > shown) ranges += " ...";
        MLR_LOGI(kTag, "  Geometry top %2zu: %7.0fk indices/frame (%4.1f%%) = %.1f draws x %.1f instances (max %llu) x "
                 "%u indices | %s | index buffer 0x%llx +%llu | G-buffer %.0f%% depth-only %.0f%% | ranges drawn from "
                 "this buffer (indices:draws/frame) %zu: %s", i + 1, a.idx / frames / 1e3,
                 total ? 100.0 * a.idx / total : 0.0, a.draws / frames,
                 a.draws ? static_cast<double>(a.inst) / a.draws : 0.0, static_cast<unsigned long long>(a.max_inst),
                 k.count, a.vs_tag.c_str(), static_cast<unsigned long long>(a.ib_addr),
                 static_cast<unsigned long long>(k.off), a.idx ? 100.0 * a.idx_kind[1] / a.idx : 0.0,
                 a.idx ? 100.0 * a.idx_kind[2] / a.idx : 0.0, r.size(), ranges.c_str());
    }
}
}  // namespace geo_stats

// Why Turnip turns LRZ writes off in the G-buffer pass (log 184010: "incompatible stencil writes based on depth test
// in s/r chain or secondary" from about draw 743 of ~1500). tu_lrz.cc keeps LRZ writes on in a render pass with
// depth-dependent stencil writes only while every depth-writing draw "tags" stencil: compare ALWAYS, pass REPLACE,
// depth-fail KEEP on BOTH faces, one write mask for the whole pass (tu_lrz_track_stencil_tag_state, merged across
// secondaries by tu_lrz_merge_stencil_tag_state_at_rp_boundary). Classes per draw, with the same rules
// (tu6_update_simplified_stencil_state, tu6_stencil_written_based_on_depth_test):
//   0 no depth write, no depth-dependent stencil write (neutral)
//   1 depth write without a depth-dependent stencil write (makes a pass with tags incompatible)
//   2 tag on both faces
//   3 tag on the front face only, back faces culled (or the reverse): the culled face's ops cannot matter, so
//     copying the tag onto it would keep LRZ writes without changing any result
//   4 any other depth-dependent stencil write
// One line every 10 s: G-buffer draws per game frame by class, and G-buffer passes with tags, how many of them
// lose LRZ writes, and how many would keep them if class 3 were tagged on both faces.
namespace lrz_stats {
std::atomic<uint64_t> g_cls[5], g_passes, g_tag_passes, g_off_passes, g_fixable_passes, g_mixed_mask_passes;
inline bool face_dep(const StencilFace& f) {
    if ((f.write_mask & 0xFFu) == 0 || (f.fail == 0 && f.depth_fail == 0 && f.pass == 0)) return false;
    if (f.cmp == 7) return f.depth_fail != 0 || f.pass != 0;  // ALWAYS
    if (f.cmp == 0) return f.fail != 0;                       // NEVER
    return true;
}
inline bool face_tag(const StencilFace& f) {
    return f.cmp == 7 && f.pass == 2 /* REPLACE */ && f.depth_fail == 0 && (f.write_mask & 0xFFu) != 0;
}
inline void count_draw(MlrMTLRenderCommandEncoder* enc) {
    if (!vk_format_has_stencil(enc->active_sig.ds)) return;
    const EncoderRasterState& r = enc->raster;
    const DepthStencilValues& ds = r.ds;
    const bool depth_write = vk_format_has_depth(enc->active_sig.ds) && ds.depth_write && ds.depth_cmp != 0;
    const bool test = ds.front.active() || ds.back.active();
    const bool dep = test && (face_dep(ds.front) || face_dep(ds.back));
    uint32_t cls = 0;
    uint8_t mask = 0;
    if (!dep) {
        cls = depth_write ? 1 : 0;
    } else if (face_tag(ds.front) && face_tag(ds.back) &&
               (ds.front.write_mask & 0xFFu) == (ds.back.write_mask & 0xFFu)) {
        cls = 2;
        mask = static_cast<uint8_t>(ds.front.write_mask);
    } else if ((face_tag(ds.front) && r.cull == 2 /* MTLCullModeBack */) ||
               (face_tag(ds.back) && r.cull == 1 /* MTLCullModeFront */)) {
        cls = 3;
        mask = static_cast<uint8_t>(face_tag(ds.front) ? ds.front.write_mask : ds.back.write_mask);
    } else {
        cls = 4;
        // Which stencil states make a G-buffer pass lose LRZ writes (Stray 0.1.94: 71 such draws a frame, 103 of 228
        // passes): the first distinct ones, once each. Ops: 0 Keep 1 Zero 2 Replace 3 IncrClamp 4 DecrClamp 5 Invert
        // 6 IncrWrap 7 DecrWrap; compare 0 Never .. 7 Always (Metal numbering).
        static std::atomic<uint32_t> s_logged{0};
        if (enc->pass_kind == 1 && s_logged.load(std::memory_order_relaxed) < 12) {
            static std::mutex s_mtx;
            static std::unordered_set<uint64_t> s_seen;
            auto pack = [](const StencilFace& f) -> uint64_t {
                return (static_cast<uint64_t>(f.cmp & 7u)) | (static_cast<uint64_t>(f.fail & 7u) << 3) |
                       (static_cast<uint64_t>(f.depth_fail & 7u) << 6) | (static_cast<uint64_t>(f.pass & 7u) << 9) |
                       (static_cast<uint64_t>(f.write_mask & 0xFFu) << 12);
            };
            const uint64_t key = pack(ds.front) | (pack(ds.back) << 20) | (static_cast<uint64_t>(r.cull & 3u) << 40) |
                                 (static_cast<uint64_t>(depth_write) << 42);
            bool fresh = false;
            {
                std::lock_guard lk(s_mtx);
                fresh = s_seen.insert(key).second;
            }
            if (fresh && s_logged.fetch_add(1, std::memory_order_relaxed) < 12) {
                MLR_LOGI(kTag, "LRZ stencil: G-buffer draw state that turns LRZ writes off: front cmp=%u fail=%u "
                         "zfail=%u pass=%u wmask=0x%02x | back cmp=%u fail=%u zfail=%u pass=%u wmask=0x%02x | cull=%u "
                         "depth write=%d | vs=%s fs=%s", ds.front.cmp, ds.front.fail, ds.front.depth_fail,
                         ds.front.pass, ds.front.write_mask & 0xFFu, ds.back.cmp, ds.back.fail, ds.back.depth_fail,
                         ds.back.pass, ds.back.write_mask & 0xFFu, static_cast<unsigned>(r.cull), depth_write ? 1 : 0,
                         enc->active_pso ? trace_fn_tag(enc->active_pso->vertex_fn).c_str() : "-",
                         enc->active_pso ? trace_fn_tag(enc->active_pso->fragment_fn).c_str() : "-");
            }
        }
    }
    ++enc->lrz_cls[cls];
    if (mask != 0) {
        if (enc->lrz_tag_mask == 0) enc->lrz_tag_mask = mask;
        else if (enc->lrz_tag_mask != mask) enc->lrz_mask_mixed = true;
    }
}
inline void merge(MlrMTLRenderCommandEncoder* root, const MlrMTLRenderCommandEncoder* sub) {
    for (int k = 0; k < 5; ++k) root->lrz_cls[k] += sub->lrz_cls[k];
    root->lrz_mask_mixed = root->lrz_mask_mixed || sub->lrz_mask_mixed;
    if (sub->lrz_tag_mask != 0) {
        if (root->lrz_tag_mask == 0) root->lrz_tag_mask = sub->lrz_tag_mask;
        else if (root->lrz_tag_mask != sub->lrz_tag_mask) root->lrz_mask_mixed = true;
    }
}
inline void add_pass(const MlrMTLRenderCommandEncoder* enc) {
    if (enc->pass_kind != 1) return;
    for (int k = 0; k < 5; ++k) {
        if (enc->lrz_cls[k]) g_cls[k].fetch_add(enc->lrz_cls[k], std::memory_order_relaxed);
    }
    g_passes.fetch_add(1, std::memory_order_relaxed);
    const bool tags = enc->lrz_cls[2] + enc->lrz_cls[3] + enc->lrz_cls[4] != 0;
    if (!tags) return;
    g_tag_passes.fetch_add(1, std::memory_order_relaxed);
    if (enc->lrz_mask_mixed) g_mixed_mask_passes.fetch_add(1, std::memory_order_relaxed);
    const bool off_now = enc->lrz_cls[1] != 0 || enc->lrz_cls[3] != 0 || enc->lrz_cls[4] != 0 || enc->lrz_mask_mixed;
    const bool off_fixed = enc->lrz_cls[1] != 0 || enc->lrz_cls[4] != 0 || enc->lrz_mask_mixed;
    if (off_now) g_off_passes.fetch_add(1, std::memory_order_relaxed);
    if (off_now && !off_fixed) g_fixable_passes.fetch_add(1, std::memory_order_relaxed);
}
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t c[5];
    for (int k = 0; k < 5; ++k) c[k] = g_cls[k].exchange(0, std::memory_order_relaxed);
    const uint64_t passes = g_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t tag = g_tag_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t off = g_off_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t fix = g_fixable_passes.exchange(0, std::memory_order_relaxed);
    const uint64_t mixed = g_mixed_mask_passes.exchange(0, std::memory_order_relaxed);
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    if (passes == 0) return;
    MLR_LOGI(kTag, "LRZ stencil %.1fs, G-buffer draws per game frame: no depth write %.0f, depth write without "
             "stencil tag %.0f, tag on both faces %.0f, tag on the front face only with back faces culled %.0f, other "
             "depth-dependent stencil %.0f | G-buffer passes %llu: %llu with stencil tags, %llu of them lose LRZ "
             "writes (%llu would keep them with the front tag copied to the culled face, %llu mix write masks)",
             secs, c[0] / frames, c[1] / frames, c[2] / frames, c[3] / frames, c[4] / frames,
             static_cast<unsigned long long>(passes), static_cast<unsigned long long>(tag),
             static_cast<unsigned long long>(off), static_cast<unsigned long long>(fix),
             static_cast<unsigned long long>(mixed));
}
}  // namespace lrz_stats

// Compute threadgroup-size statistics (docs/optimization-audit-8.md, item 1): Adreno 825 executes 64-lane waves
// (minSubgroupSize = maxSubgroupSize = 64), so a workgroup of < 64 threads (e.g. 32, one Metal SIMD-group) occupies a
// full 64-lane wave with half its lanes idle. Counts dispatches (direct + indirect), groups and threads per game frame
// by threads-per-threadgroup bucket every 10 s, to see whether sub-64 workgroups are worth 2-groups-per-wave packing.
namespace cs_tg_stats {
enum Bucket : uint32_t {
    kB1_16 = 0,
    kB17_31 = 1,
    kB32 = 2,
    kB33_63 = 3,
    kB64 = 4,
    kB65_128 = 5,
    kB129_256 = 6,
    kB257_512 = 7,
    kB513Plus = 8,
    kBuckets = 9
};
constexpr const char* kLabels[kBuckets] = {"<=16", "17..31", "32", "33..63", "64", "65..128", "129..256", "257..512", ">512"};
// Counted per thread (HotStat kHotTgDirect0 / kHotTgIndirect0 / kHotTgGroups0 / kHotTgThreads0 / kHotTgWaves0 +
// bucket), summed by maybe_log.
static_assert(kBuckets == kHotTgBuckets, "HotStat threadgroup ranges must match cs_tg_stats::Bucket");

inline uint64_t tg_threads(MTLSize tg) {
    return std::max<uint64_t>(1, tg.width) * std::max<uint64_t>(1, tg.height) * std::max<uint64_t>(1, tg.depth);
}
inline uint32_t bucket_of(uint64_t t) {
    if (t <= 16) return kB1_16;
    if (t < 32) return kB17_31;
    if (t == 32) return kB32;
    if (t < 64) return kB33_63;
    if (t == 64) return kB64;
    if (t <= 128) return kB65_128;
    if (t <= 256) return kB129_256;
    if (t <= 512) return kB257_512;
    return kB513Plus;
}
inline void count_direct(uint32_t gx, uint32_t gy, uint32_t gz, MTLSize tg) {
    const uint64_t t = tg_threads(tg);
    const uint64_t grp = static_cast<uint64_t>(gx) * gy * gz;
    const uint32_t b = bucket_of(t);
    ThreadStatSlot* s = thread_stat();
    s->add(s->hot[kHotTgDirect0 + b], 1);
    s->add(s->hot[kHotTgGroups0 + b], grp);
    s->add(s->hot[kHotTgThreads0 + b], grp * t);
    s->add(s->hot[kHotTgWaves0 + b], grp * ((t + 63) / 64));
}
inline void count_indirect(MTLSize tg) {
    hot_add(kHotTgIndirect0 + bucket_of(tg_threads(tg)));
}
void maybe_log(int64_t now_ns, uint64_t present_count) {
    static int64_t s_last_ns = 0;
    static uint64_t s_last_frames = 0;
    if (s_last_ns == 0) {
        s_last_ns = now_ns;
        s_last_frames = present_count;
        return;
    }
    if (now_ns - s_last_ns < 10'000'000'000LL) return;
    const double frames = static_cast<double>(std::max<uint64_t>(1, present_count - s_last_frames));
    uint64_t dir[kBuckets], ind[kBuckets], grp[kBuckets], thr[kBuckets], wav[kBuckets];
    uint64_t tot_dir = 0, tot_ind = 0, tot_grp = 0, tot_thr = 0, tot_wav = 0;
    uint64_t sub64_dir = 0, sub64_ind = 0, sub64_grp = 0, sub64_thr = 0;
    // The per-thread counters only grow: the window is the difference to the previous log (was exchange(0) of
    // shared counters up to 0.1.214; the first window still covers everything since the start).
    static uint64_t s_prev[5][kBuckets] = {};
    auto window = [](uint32_t base, uint32_t b, uint64_t& prev) {
        const uint64_t v = hot_sum(base + b);
        const uint64_t d = v - prev;
        prev = v;
        return d;
    };
    for (uint32_t b = 0; b < kBuckets; ++b) {
        dir[b] = window(kHotTgDirect0, b, s_prev[0][b]);
        ind[b] = window(kHotTgIndirect0, b, s_prev[1][b]);
        grp[b] = window(kHotTgGroups0, b, s_prev[2][b]);
        thr[b] = window(kHotTgThreads0, b, s_prev[3][b]);
        wav[b] = window(kHotTgWaves0, b, s_prev[4][b]);
        tot_dir += dir[b];
        tot_ind += ind[b];
        tot_grp += grp[b];
        tot_thr += thr[b];
        tot_wav += wav[b];
        if (b < kB64) {
            sub64_dir += dir[b];
            sub64_ind += ind[b];
            sub64_grp += grp[b];
            sub64_thr += thr[b];
        }
    }
    const double secs = static_cast<double>(now_ns - s_last_ns) / 1e9;
    s_last_ns = now_ns;
    s_last_frames = present_count;
    if (tot_dir + tot_ind == 0) return;
    std::string by_size;
    for (uint32_t b = 0; b < kBuckets; ++b) {
        if (dir[b] == 0 && ind[b] == 0) continue;
        char item[128];
        std::snprintf(item, sizeof(item), "%s%s: %.1f+%.1f disp, %.0f grp, %.1fk thr",
                      by_size.empty() ? "" : " | ", kLabels[b], dir[b] / frames, ind[b] / frames,
                      grp[b] / frames, thr[b] / frames / 1e3);
        by_size += item;
    }
    const uint64_t wave_lanes = tot_wav * 64;
    const double idle_pct = wave_lanes > tot_thr ? 100.0 * static_cast<double>(wave_lanes - tot_thr) / static_cast<double>(wave_lanes) : 0.0;
    MLR_LOGI(kTag, "Compute threadgroups %.1fs, per frame: dispatches %.1f (%.1f direct, %.1f indirect), direct groups %.1fk, "
             "threads %.0fk, waves64 %.1fk (idle wave lanes %.1f%%; tg<64: %.1f+%.1f disp, %.0f grp, %.1fk thr) | "
             "by tg size (direct+indirect/f, direct grp/f, thr/f): %s",
             secs, (tot_dir + tot_ind) / frames, tot_dir / frames, tot_ind / frames, tot_grp / frames / 1e3,
             tot_thr / frames / 1e3, tot_wav / frames / 1e3, idle_pct, sub64_dir / frames, sub64_ind / frames,
             sub64_grp / frames, sub64_thr / frames / 1e3, by_size.c_str());
}
}  // namespace cs_tg_stats
