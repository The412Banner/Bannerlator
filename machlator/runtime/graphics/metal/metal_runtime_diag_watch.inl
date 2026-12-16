// --- Scheduled shader-input watch (diagnostic a game profile sets up, 2026-12-07, Palworld occlusion) ------------------
// add_diag_watch / set_diag_schedule (metal_api.hpp). During short windows of frames (the first at a present number
// or when the profile asks -- request_diag_window --, the second some seconds later, at most four) the draws and dispatches of the watched shaders have selected fields of one
// of their buffers read: draws on the CPU at the draw (the buffer's host mapping: what the GPU will read, the game does
// not change a buffer the GPU still uses), dispatches by a GPU copy right after the dispatch into a readback buffer of
// the window (setBytes data, written once, from its CPU mapping). Each frame is logged once all its copies completed,
// as "DIAGWATCH" lines: per hit the shader, the dispatch size, the buffer and, per element, every field, compared with
// the field of the same name of the reference watch's first hit in that frame ("=ref", or the largest difference and
// the values), a field "Prev<X>" with <X> of the reference in the frame before. A window also arms one texture dump
// (tex_dump::arm_auto) and the write history of textures (tex_hist) is on from the schedule on. Off without a schedule:
// the hooks then cost one relaxed atomic load.
namespace diag_watch {
constexpr size_t kMaxWatches = 16;
constexpr uint32_t kMaxElements = 4;
constexpr uint32_t kMaxPerFrame = 8;
constexpr uint32_t kMaxFrames = 8;
constexpr size_t kMaxPending = 512;
constexpr uint64_t kPoolBytes = 1ull << 20;  // readback bytes per window

struct Hit {
    uint64_t frame = 0;
    uint32_t watch = 0, n = 0;  // n: hit number of the watch in its frame
    std::string what, src, tex;
    uint32_t elements = 0, stride = 0;  // bytes of element e at e * stride
    std::vector<uint8_t> bytes;         // CPU read (or filled from the pool once the copy completed)
    bool gpu = false;
    const void* cb = nullptr;  // GPU read: its command buffer until it is committed
    uint64_t seq = 0;
    uint32_t pool = 0;
    uint64_t pool_off = 0;
};

constexpr uint32_t kMaxWindows = 4;
std::atomic<bool> g_configured{false}, g_open{false}, g_frozen{false};
std::atomic<bool> g_requested{false};  // request_diag_window: a window at the next present
std::mutex g_mtx;  // a leaf: never held with g_bindless_mtx, g_buf_range_mtx or tex_dump::g_mtx
std::vector<DiagWatch> g_w;       // fixed from the first frame on
std::vector<uint32_t> g_span;     // per watch: bytes of an element read (end of its last field)
std::unordered_map<std::string, std::vector<uint32_t>> g_by_tag;  // "cs:3b6aff00c43e" -> watches
int g_ref = -1;
DiagSchedule g_sched;
bool g_sched_set = false;
// Guarded by g_mtx.
uint32_t g_windows = 0, g_frames_left = 0;
std::chrono::steady_clock::time_point g_t0;
uint64_t g_count_frame = ~0ULL;
uint32_t g_count[kMaxWatches] = {};
uint32_t g_window_hits[kMaxWatches] = {};
std::vector<Hit> g_hits;  // in recording order
vk::VkAllocatedBuffer g_pool[2]{};
uint64_t g_pool_used[2] = {0, 0};
bool g_pool_leak[2] = {false, false};  // a copy into it never completed: left allocated
uint64_t g_ref_prev_frame = ~0ULL;
std::vector<uint8_t> g_ref_prev;  // element 0 of the reference in g_ref_prev_frame
uint64_t g_dropped = 0;

uint32_t field_bytes(const DiagField& f) {
    return f.kind == DiagKind::Mat4 ? 64u : 4u * std::clamp<uint32_t>(f.count, 1, 8);
}
uint32_t field_values(const DiagField& f) { return f.kind == DiagKind::Mat4 ? 16u : std::clamp<uint32_t>(f.count, 1, 8); }

void add(DiagWatch w) {
    std::lock_guard lock(g_mtx);
    if (g_frozen.load(std::memory_order_relaxed) || g_w.size() >= kMaxWatches) {
        MLR_LOGW(kTag, "DIAGWATCH: watch '%s' ignored (%s)", w.label.c_str(),
                 g_w.size() >= kMaxWatches ? "16 watches already" : "frames are already rendered");
        return;
    }
    w.elements = std::clamp<uint32_t>(w.elements, 1, kMaxElements);
    w.per_frame = std::clamp<uint32_t>(w.per_frame, 1, kMaxPerFrame);
    uint32_t span = 0;
    for (const DiagField& f : w.fields) span = std::max(span, f.offset + field_bytes(f));
    const uint32_t idx = static_cast<uint32_t>(g_w.size());
    for (const std::string& t : w.tags) g_by_tag[t].push_back(idx);
    if (w.reference && g_ref < 0) g_ref = static_cast<int>(idx);
    MLR_LOGI(kTag, "DIAGWATCH: watch %u '%s': %zu shader(s), %c buffer %d, %zu fields (%u bytes), %u element(s) of "
             "stride %u%s%s", idx, w.label.c_str(), w.tags.size(), w.stage, w.buffer == ~0u ? -1 : static_cast<int>(w.buffer),
             w.fields.size(), span, w.elements, w.stride, w.textures ? ", bound textures" : "",
             w.reference ? ", the reference" : "");
    g_span.push_back(span);
    g_w.push_back(std::move(w));
    g_configured.store(true, std::memory_order_release);
}

void schedule(const DiagSchedule& s) {
    {
        std::lock_guard lock(g_mtx);
        g_sched = s;
        g_sched.frames = std::clamp<uint32_t>(g_sched.frames, 1, kMaxFrames);
        g_sched_set = true;
    }
    if (s.tex_history) tex_hist::g_on.store(true, std::memory_order_relaxed);
    char first[48];
    if (s.first_frame) {
        std::snprintf(first, sizeof(first), "at present %u", s.first_frame);
    } else {
        std::snprintf(first, sizeof(first), "when the profile asks");
    }
    MLR_LOGI(kTag, "DIAGWATCH: windows of %u frame(s) %s and %u s later; texture dump of %s at each; "
             "texture write history %s", std::clamp<uint32_t>(s.frames, 1, kMaxFrames), first, s.again_after_s,
             s.tex_dump_tag.empty() ? "nothing" : s.tex_dump_tag.c_str(), s.tex_history ? "on" : "off");
}

void request(const char* why) {
    if (!g_configured.load(std::memory_order_acquire)) return;
    if (!g_requested.exchange(true, std::memory_order_acq_rel)) {
        MLR_LOGI(kTag, "DIAGWATCH: window requested (%s)", why ? why : "");
    }
}

// Watches of `fn` for `stage` (empty when none). No lock: g_by_tag is fixed while a window is open.
const std::vector<uint32_t>* match(const MlrMTLFunction* fn) {
    if (!fn) return nullptr;
    std::string tag = trace_fn_tag(fn);
    if (tag.size() > 15) tag.resize(15);  // "cs:" + 12 hex digits; drops "(stub)"
    auto it = g_by_tag.find(tag);
    return it == g_by_tag.end() ? nullptr : &it->second;
}

// Reserves a hit of watch `wi` in the frame being recorded: its number in the frame, or -1 past the cap.
int reserve_locked(uint32_t wi, uint64_t frame) {
    if (g_count_frame != frame) {
        g_count_frame = frame;
        std::fill(std::begin(g_count), std::end(g_count), 0u);
    }
    if (g_count[wi] >= g_w[wi].per_frame || g_hits.size() >= kMaxPending) return -1;
    ++g_window_hits[wi];
    return static_cast<int>(g_count[wi]++);
}

// Bound textures of a stage: "t3=0x1000012a img ..c3f0 512x256 m9 v@2+1 f97". Takes g_bindless_mtx.
std::string textures_of(const StageArgs& a) {
    std::string s;
    char b[128];
    std::lock_guard lock(g_bindless_mtx);
    for (uint32_t i = 0; i < 64; ++i) {
        if (a.textures[i] == 0) continue;
        const SlotDiag* d = slot_diag_locked(0x10000001ULL + a.textures[i]);
        if (!d || d->state != 1 || !d->obj) {
            std::snprintf(b, sizeof(b), " t%u=slot%u(not live)", i, a.textures[i]);
        } else {
            const MlrMTLTexture* t = d->obj;
            std::snprintf(b, sizeof(b), " t%u=0x%llx img..%06llx %ux%u m%u v@%u+%u f%d", i,
                          static_cast<unsigned long long>(t->gpu_id),
                          static_cast<unsigned long long>(reinterpret_cast<uint64_t>(t->vk_img.image) & 0xFFFFFF),
                          t->vk_img.width, t->vk_img.height, t->vk_img.mip_levels, t->view_base_mip, t->view_levels,
                          static_cast<int>(t->vk_img.format));
        }
        s += b;
        if (s.size() > 700) {
            s += " ...";
            break;
        }
    }
    return s.empty() ? " none" : s;
}

struct Source {
    bool found = false;
    uint64_t base = 0, size = 0;
    std::string label;
    const void* mapped = nullptr;
    VkBuffer vkbuf = VK_NULL_HANDLE;
    uint64_t vk_addr = 0;
};
Source find_source(uint64_t addr) {
    Source s;
    if (!addr) return s;
    std::lock_guard lock(g_buf_range_mtx);
    auto it = g_buf_ranges.upper_bound(addr);
    if (it == g_buf_ranges.begin()) return s;
    --it;
    if (addr >= it->first + it->second.size) return s;
    s.found = true;
    s.base = it->first;
    s.size = it->second.size;
    s.label = it->second.label;
    s.mapped = it->second.mapped;
    if (it->second.vkb && it->second.vkb->buffer != VK_NULL_HANDLE) {
        s.vkbuf = it->second.vkb->buffer;
        s.vk_addr = it->second.vkb->device_address;
    }
    return s;
}

// Elements of watch `w` that fit in the buffer from `addr`, and the bytes to read.
uint32_t fit_elements(const DiagWatch& w, uint32_t span, const Source& s, uint64_t addr, uint32_t& stride, uint64_t& len) {
    stride = w.stride ? w.stride : span;
    const uint64_t room = s.base + s.size - addr;
    uint32_t n = w.elements;
    while (n > 0 && static_cast<uint64_t>(n - 1) * stride + span > room) --n;
    len = n ? static_cast<uint64_t>(n - 1) * stride + span : 0;
    return n;
}

std::string src_text(const char* how, uint32_t buffer, uint64_t addr, const Source& s) {
    char b[200];
    std::snprintf(b, sizeof(b), "%s b%u=0x%llx (%s +0x%llx)", how, buffer, static_cast<unsigned long long>(addr),
                  s.found ? s.label.c_str() : "no buffer", static_cast<unsigned long long>(s.found ? addr - s.base : 0));
    return b;
}

// A watched stage of a draw (probe_log_draw, before the draw is recorded): read on the CPU.
void note_draw_stage(uint32_t wi, const StageArgs& a, const std::string& what) {
    const DiagWatch& w = g_w[wi];
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    int n;
    {
        std::lock_guard lock(g_mtx);
        n = reserve_locked(wi, frame);
    }
    if (n < 0) return;
    Hit h;
    h.frame = frame;
    h.watch = wi;
    h.n = static_cast<uint32_t>(n);
    h.what = what;
    if (w.buffer < 32 && !w.fields.empty()) {
        const uint64_t addr = a.buffers[w.buffer];
        const Source s = find_source(addr);
        uint64_t len = 0;
        h.elements = s.found ? fit_elements(w, g_span[wi], s, addr, h.stride, len) : 0;
        if (h.elements && s.mapped) {
            h.src = src_text("cpu", w.buffer, addr, s);
            // Read under the range lock: the buffer cannot be unregistered while it is held.
            std::lock_guard lock(g_buf_range_mtx);
            auto it = g_buf_ranges.find(s.base);
            if (it != g_buf_ranges.end() && it->second.mapped) {
                const auto* p = static_cast<const uint8_t*>(it->second.mapped) + (addr - s.base);
                h.bytes.assign(p, p + len);
            }
        } else {
            h.src = src_text(s.found ? "unreadable (no host mapping)" : "unreadable", w.buffer, addr, s);
            h.elements = 0;
        }
        if (h.bytes.empty()) h.elements = 0;
    }
    if (w.textures) h.tex = textures_of(a);
    std::lock_guard lock(g_mtx);
    g_hits.push_back(std::move(h));
}

void on_draw(MlrMTLRenderCommandEncoder* enc) {
    if (!g_open.load(std::memory_order_relaxed) || !enc || !enc->active_pso) return;
    const MlrMTLFunction* vs = enc->active_pso->vertex_fn;
    const MlrMTLFunction* fs = enc->active_pso->fragment_fn;
    const auto* mv = match(vs);
    const auto* mf = match(fs);
    if (!mv && !mf) return;
    const std::string what = "draw " + trace_fn_tag(vs) + "+" + trace_fn_tag(fs);
    if (mv) {
        for (uint32_t wi : *mv) {
            if (g_w[wi].stage == 'v') note_draw_stage(wi, enc->vs_args, what);
        }
    }
    if (mf) {
        for (uint32_t wi : *mf) {
            if (g_w[wi].stage == 'f') note_draw_stage(wi, enc->fs_args, what);
        }
    }
}

// Right after a dispatch was recorded (the command buffer's recording lock held, no render pass): records the copy of
// the watched buffer into the window's readback pool. gx == 0: an indirect dispatch.
void after_dispatch(MlrMTLComputeCommandEncoder* enc, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (!g_open.load(std::memory_order_relaxed) || !enc || !enc->active_pso || !enc->cmd_buf) return;
    const auto* m = match(enc->active_pso->fn);
    if (!m) return;
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    char dims[64];
    if (gx) {
        std::snprintf(dims, sizeof(dims), " groups %ux%ux%u", gx, gy, gz);
    } else {
        std::snprintf(dims, sizeof(dims), " indirect");
    }
    for (uint32_t wi : *m) {
        const DiagWatch& w = g_w[wi];
        if (w.stage != 'c') continue;
        int n;
        {
            std::lock_guard lock(g_mtx);
            n = reserve_locked(wi, frame);
        }
        if (n < 0) continue;
        Hit h;
        h.frame = frame;
        h.watch = wi;
        h.n = static_cast<uint32_t>(n);
        h.what = trace_fn_tag(enc->active_pso->fn) + dims;
        if (w.textures) h.tex = textures_of(enc->cs_args);
        if (w.buffer < 32 && !w.fields.empty()) {
            const uint64_t addr = enc->cs_args.buffers[w.buffer];
            const Source s = find_source(addr);
            uint64_t len = 0;
            h.elements = s.found ? fit_elements(w, g_span[wi], s, addr, h.stride, len) : 0;
            if (h.elements && s.vkbuf != VK_NULL_HANDLE) {
                std::lock_guard lock(g_mtx);
                const uint32_t p = g_windows ? (g_windows - 1) & 1u : 0u;
                const uint64_t off = (g_pool_used[p] + 15) & ~15ull;
                if (g_pool[p].buffer == VK_NULL_HANDLE || !g_pool[p].mapped || off + len > g_pool[p].size) {
                    h.src = src_text("not read (readback pool full)", w.buffer, addr, s);
                    h.elements = 0;
                } else {
                    g_pool_used[p] = off + len;
                    VkCommandBuffer cmd = enc->cmd_buf->cmd;
                    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
                    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb,
                                         0, nullptr, 0, nullptr);
                    const VkBufferCopy bc{addr - s.vk_addr, off, len};
                    vkCmdCopyBuffer(cmd, s.vkbuf, g_pool[p].buffer, 1, &bc);
                    // Host read of the copy, and later writes of the source wait for the copy's read.
                    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                    mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                                         nullptr, 0, nullptr);
                    h.gpu = true;
                    h.cb = enc->cmd_buf;
                    h.pool = p;
                    h.pool_off = off;
                    h.bytes.resize(len);
                    h.src = src_text("gpu", w.buffer, addr, s);
                    g_hits.push_back(std::move(h));
                    continue;
                }
            } else if (h.elements && s.mapped) {
                h.src = src_text("cpu", w.buffer, addr, s);
                std::lock_guard lock(g_buf_range_mtx);
                auto it = g_buf_ranges.find(s.base);
                if (it != g_buf_ranges.end() && it->second.mapped) {
                    const auto* p = static_cast<const uint8_t*>(it->second.mapped) + (addr - s.base);
                    h.bytes.assign(p, p + len);
                }
                if (h.bytes.empty()) h.elements = 0;
            } else {
                h.src = src_text("unreadable", w.buffer, addr, s);
                h.elements = 0;
            }
        }
        std::lock_guard lock(g_mtx);
        g_hits.push_back(std::move(h));
    }
}

// Commit (cb_number_locked, after submit_seq was assigned). Caller holds g_submit_mtx.
void on_commit(MlrMTLCommandBuffer* cb) {
    if (!g_configured.load(std::memory_order_relaxed)) return;
    std::lock_guard lock(g_mtx);
    for (Hit& h : g_hits) {
        if (h.gpu && h.cb == cb && h.seq == 0) {
            h.seq = cb->submit_seq;
            h.cb = nullptr;
        }
    }
}

// --- Logging -----------------------------------------------------------------------------------------------------
void values_of(const DiagField& f, const uint8_t* p, double* out) {
    const uint32_t n = field_values(f);
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t u;
        std::memcpy(&u, p + f.offset + 4 * i, 4);
        if (f.kind == DiagKind::U32) {
            out[i] = u;
        } else if (f.kind == DiagKind::I32) {
            out[i] = static_cast<int32_t>(u);
        } else {
            float v;
            std::memcpy(&v, &u, 4);
            out[i] = v;
        }
    }
}

std::string values_text(const DiagField& f, const double* v) {
    const uint32_t n = field_values(f);
    std::string s = "(";
    char b[32];
    for (uint32_t i = 0; i < n; ++i) {
        if (f.kind == DiagKind::Mat4 && i && i % 4 == 0) s += '|';
        else if (i) s += ' ';
        if (f.kind == DiagKind::U32 || f.kind == DiagKind::I32) {
            std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(v[i]));
        } else {
            std::snprintf(b, sizeof(b), "%.9g", v[i]);  // all of a float (camera positions ~3e5 move by ~10 a frame)
        }
        s += b;
    }
    return s + ")";
}

// The field of the reference named `name` in `ref` (element 0): false when the reference has none.
bool ref_values(const std::string& name, const std::vector<uint8_t>& ref, double* out, uint32_t& n) {
    if (g_ref < 0 || ref.empty()) return false;
    for (const DiagField& f : g_w[static_cast<size_t>(g_ref)].fields) {
        if (name != f.name || f.offset + field_bytes(f) > ref.size()) continue;
        values_of(f, ref.data(), out);
        n = field_values(f);
        return true;
    }
    return false;
}

void log_hit(const Hit& h, const std::vector<uint8_t>& ref_now, uint64_t ref_frame_ok_prev) {
    const DiagWatch& w = g_w[h.watch];
    const bool is_ref = static_cast<int>(h.watch) == g_ref;
    MLR_LOGI(kTag, "DIAGWATCH f=%llu %s#%u %s | %s | %u element(s)%s", static_cast<unsigned long long>(h.frame),
             w.label.c_str(), h.n, h.what.c_str(), h.src.empty() ? "no buffer read" : h.src.c_str(), h.elements,
             is_ref ? " | the reference" : "");
    if (!h.tex.empty()) {
        MLR_LOGI(kTag, "DIAGWATCH f=%llu %s#%u textures:%s", static_cast<unsigned long long>(h.frame), w.label.c_str(),
                 h.n, h.tex.c_str());
    }
    for (uint32_t e = 0; e < h.elements; ++e) {
        const size_t base = static_cast<size_t>(e) * h.stride;
        if (base + g_span[h.watch] > h.bytes.size()) break;
        const uint8_t* p = h.bytes.data() + base;
        std::string line, full;
        for (const DiagField& f : w.fields) {
            double v[16], r[16];
            values_of(f, p, v);
            const uint32_t n = field_values(f);
            const std::string name = f.name;
            uint32_t rn = 0;
            bool have_ref = false;
            const char* vs = "ref";
            if (!is_ref) {
                if (name.rfind("Prev", 0) == 0 && name.size() > 4) {
                    have_ref = ref_frame_ok_prev && ref_values(name.substr(4), g_ref_prev, r, rn);
                    vs = "ref(f-1)";
                } else {
                    have_ref = ref_values(name, ref_now, r, rn);
                }
            }
            double d = 0, mag = 0;
            if (have_ref && rn == n) {
                for (uint32_t i = 0; i < n; ++i) {
                    d = std::max(d, std::fabs(v[i] - r[i]));
                    mag = std::max(mag, std::fabs(r[i]));
                }
            }
            char b[96];
            if (have_ref && rn == n && d <= 1e-5 * std::max(1.0, mag)) {
                std::snprintf(b, sizeof(b), " %s=%s", name.c_str(), vs);
                line += b;
                continue;
            }
            if (have_ref && rn == n) {
                std::snprintf(b, sizeof(b), " %s!=%s(max|d| %.4g)", name.c_str(), vs, d);
            } else {
                std::snprintf(b, sizeof(b), " %s", name.c_str());
            }
            if (f.kind == DiagKind::Mat4) {
                line += b;
                full += std::string(b) + values_text(f, v);
                if (have_ref && rn == n) full += " ref" + values_text(f, r);
                MLR_LOGI(kTag, "DIAGWATCH f=%llu %s#%u e%u%s", static_cast<unsigned long long>(h.frame), w.label.c_str(),
                         h.n, e, full.c_str());
                full.clear();
            } else {
                line += std::string(b) + values_text(f, v);
                if (have_ref && rn == n) line += "ref" + values_text(f, r);
            }
        }
        MLR_LOGI(kTag, "DIAGWATCH f=%llu %s#%u e%u:%s", static_cast<unsigned long long>(h.frame), w.label.c_str(), h.n,
                 e, line.c_str());
    }
}

// After a present (frame_probe::on_present, outside its lock).
void on_present(uint64_t fnum) {
    if (!g_configured.load(std::memory_order_acquire)) return;
    g_frozen.store(true, std::memory_order_relaxed);
    std::string arm_tag;
    {
        std::lock_guard lock(g_mtx);
        if (!g_sched_set) return;
        const auto now = std::chrono::steady_clock::now();
        if (g_open.load(std::memory_order_relaxed)) {
            if (g_frames_left > 0) --g_frames_left;
            if (g_frames_left == 0) {
                g_open.store(false, std::memory_order_relaxed);
                std::string s;
                for (size_t i = 0; i < g_w.size(); ++i) s += " " + g_w[i].label + "=" + std::to_string(g_window_hits[i]);
                MLR_LOGI(kTag, "DIAGWATCH window %u closed at f=%llu; hits per watch:%s", g_windows,
                         static_cast<unsigned long long>(fnum), s.c_str());
            }
        } else if (g_windows < kMaxWindows &&
                   (g_requested.exchange(false, std::memory_order_acq_rel) ||
                    (g_windows == 0 && g_sched.first_frame && fnum >= g_sched.first_frame) ||
                    (g_windows == 1 && g_sched.again_after_s &&
                     now - g_t0 >= std::chrono::seconds(g_sched.again_after_s)))) {
            const uint32_t p = g_windows & 1u;
            if (g_pool_leak[p]) {
                // A copy into this pool never completed (a third or fourth window would reuse it): no window.
                MLR_LOGW(kTag, "DIAGWATCH: window %u not opened: readback pool %u still has a copy that never completed",
                         g_windows + 1, p);
                g_windows = kMaxWindows;
                return;
            }
            if (g_pool[p].buffer == VK_NULL_HANDLE &&
                (!g_vk->create_buffer(kPoolBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      g_pool[p]) ||
                 !g_pool[p].mapped)) {
                if (g_pool[p].buffer != VK_NULL_HANDLE) g_vk->destroy_buffer(g_pool[p]);
                g_pool[p] = {};
                MLR_LOGW(kTag, "DIAGWATCH: no host-visible readback buffer: dispatches are not read in this window");
            }
            g_pool_used[p] = 0;
            if (g_windows == 0) g_t0 = now;
            ++g_windows;
            g_frames_left = g_sched.frames;
            std::fill(std::begin(g_window_hits), std::end(g_window_hits), 0u);
            g_open.store(true, std::memory_order_relaxed);
            arm_tag = g_sched.tex_dump_tag;
            MLR_LOGI(kTag, "DIAGWATCH window %u opens at f=%llu (%.1f s after the first) for %u frame(s)", g_windows,
                     static_cast<unsigned long long>(fnum),
                     std::chrono::duration<double>(now - g_t0).count(), g_sched.frames);
        }
        // Frames whose recording ended (frame ids below fnum) and whose copies completed, oldest first.
        const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
        while (!g_hits.empty()) {
            const uint64_t f = g_hits.front().frame;
            if (f >= fnum) break;
            bool ready = true;
            for (const Hit& h : g_hits) {
                if (h.frame == f && h.gpu && (h.seq == 0 || h.seq > done)) ready = false;
            }
            const bool expired = !ready && fnum >= f + 240;
            if (!ready && !expired) break;
            std::vector<Hit> frame_hits;
            std::vector<Hit> rest;
            for (Hit& h : g_hits) (h.frame == f ? frame_hits : rest).push_back(std::move(h));
            g_hits = std::move(rest);
            for (Hit& h : frame_hits) {
                if (!h.gpu) continue;
                const bool ok = h.seq != 0 && h.seq <= done && g_pool[h.pool].mapped;
                if (ok) {
                    std::memcpy(h.bytes.data(), static_cast<const uint8_t*>(g_pool[h.pool].mapped) + h.pool_off,
                                h.bytes.size());
                } else {
                    h.src += h.seq ? " (copy not completed in 240 frames)" : " (command buffer not committed)";
                    h.elements = 0;
                    g_pool_leak[h.pool] = true;
                    ++g_dropped;
                }
            }
            std::vector<uint8_t> ref_now;
            for (const Hit& h : frame_hits) {
                if (static_cast<int>(h.watch) == g_ref && h.elements && ref_now.empty()) {
                    ref_now.assign(h.bytes.begin(), h.bytes.begin() + std::min<size_t>(h.bytes.size(), g_span[h.watch]));
                }
            }
            const bool prev_ok = g_ref_prev_frame + 1 == f && !g_ref_prev.empty();
            MLR_LOGI(kTag, "DIAGWATCH f=%llu: %zu hit(s); reference %s; previous frame's reference %s",
                     static_cast<unsigned long long>(f), frame_hits.size(), ref_now.empty() ? "MISSING" : "read",
                     prev_ok ? "read" : "missing");
            for (const Hit& h : frame_hits) log_hit(h, ref_now, prev_ok);
            g_ref_prev = std::move(ref_now);
            g_ref_prev_frame = g_ref_prev.empty() ? ~0ULL : f;
        }
        // A window's pool is free once the window closed and none of its copies is pending.
        for (uint32_t p = 0; p < 2; ++p) {
            if (g_pool[p].buffer == VK_NULL_HANDLE || g_pool_leak[p]) continue;
            const bool current = g_open.load(std::memory_order_relaxed) && ((g_windows - 1) & 1u) == p;
            bool pending = false;
            for (const Hit& h : g_hits) pending = pending || (h.gpu && h.pool == p);
            if (!current && !pending) {
                g_vk->destroy_buffer(g_pool[p]);
                g_pool[p] = {};
            }
        }
    }
    if (!arm_tag.empty()) tex_dump::arm_auto(arm_tag, 1, "DIAGWATCH window");
}
}  // namespace diag_watch
