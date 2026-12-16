// metal_runtime.cpp, part: Swapchain textures, frame pacing and -nextDrawable.
// Swapchain texture wrappers, the FPS limit / battery saver pacing, layer_next_drawable.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

void drawable_dtor(objc::ObjcObject* o);  // with the completion tracking below

// MTLTexture wrapper of swapchain image `idx`: one object per image of the current swapchain, reset to the state of
// a fresh texture at every acquire. (Until 0.1.95 every nextDrawable allocated a new wrapper that nothing freed.)
// An image is only acquired again after its previous frame was presented, so nothing of that frame still records
// through the wrapper; render pass descriptors that keep pointing at it stay valid. Wrappers of a replaced
// swapchain are abandoned (a handful per surface change).
MlrMTLTexture* swapchain_texture_wrapper(uint32_t idx, uint64_t swap_gen) {
    static std::mutex s_mtx;
    static std::vector<MlrMTLTexture*> s_wrappers;
    static uint64_t s_gen = ~0ULL;
    std::lock_guard lock(s_mtx);
    if (s_gen != swap_gen) {
        s_wrappers.clear();
        s_gen = swap_gen;
    }
    if (s_wrappers.size() <= idx) s_wrappers.resize(idx + 1, nullptr);
    MlrMTLTexture*& t = s_wrappers[idx];
    if (!t) {
        t = alloc_with_defaults<MlrMTLTexture>(g_cls_texture);
    } else {
        construct_defaults(t);
    }
    return t;
}

// Frame rate limit (launcher / in-game panel, set_fps_limit): game frames start at least 1/limit apart. The wait
// sits in nextDrawable, where a CAMetalLayer makes its client wait too: the game blocks before it starts a frame, so
// the limit adds no latency between rendering and showing it. An even frame period is also what frame generation
// needs to place its frames evenly. A game slower than the limit never sleeps here.
std::atomic<uint32_t> g_fps_limit{0};  // frames per second, 0 = off
// The present period pace_next_drawable aims at (limit or battery saver, per drawable), 0 = no pacing. ADPF's target
// (perf_hint::on_present, docs/runtime-audit.md V2).
std::atomic<int64_t> g_paced_period_ns{0};

// Battery saver of the game's frame generation (MetalDebugOptions::mtlfx_fg_eco): the game frame period it asks for
// now, 0 = none. Defined after the GPU statistics it reads.
namespace fg_eco {
std::atomic<bool> g_on{false};
int64_t game_period_ns(int64_t now);
}  // namespace fg_eco

// Thermal guard (0.1.73). Thresholds from Lies of P on the OPPO K13 Turbo Pro (0.1.71, 2026-12-06, 10 min at
// ~45 fps, GPU 100 %): the 10 s headroom forecast rose 0.26 -> 0.91 in 3 min with the frame rate 43 -> 40, the status
// went light at 0.95 and severe at 1.01 (minute 4), where the frame rate fell to ~26 fps; it then stayed near 1.0.
// Holding game frames to 30 fps from 0.90 cuts the GPU's work by about a third before the system throttles it
// harder; released at 0.75 so that it does not flap. A game slower than 30 fps is not touched (pacing never sleeps).
namespace thermal_guard {
std::atomic<bool> g_on{true};  // launcher: game settings -> "Thermal guard" (nativeSetThermalGuard)
constexpr float kEngage = 0.90f;
constexpr float kRelease = 0.75f;
constexpr uint32_t kCapFps = 30;
std::atomic<bool> g_capped{false};

// While the hold is on, the GPU turbo the player chose (max clock / keep awake) is suspended as well: Control 0.1.90
// and 0.1.92 engaged the hold at 0.90 with MAX CLOCK on, and the GPU still went 100.8 -> 104.0 C (104.8 C) at 30 fps.
int64_t game_period_ns(int64_t now) {
    static std::atomic<int64_t> s_checked{0};
    if (!g_on.load(std::memory_order_relaxed)) {
        if (g_capped.exchange(false, std::memory_order_relaxed)) {
            vk::gpu_turbo_thermal_hold(false);
            MLR_LOGI(kTag, "Thermal guard turned off: the %u fps hold is lifted", kCapFps);
        }
        return 0;
    }
    if (now - s_checked.load(std::memory_order_relaxed) >= 2'000'000'000LL) {
        s_checked.store(now, std::memory_order_relaxed);
        const float h = vk::perf_hint::thermal_headroom();
        if (!std::isnan(h)) {
            const bool capped = g_capped.load(std::memory_order_relaxed);
            if (!capped && h >= kEngage) {
                g_capped.store(true, std::memory_order_relaxed);
                MLR_LOGW(kTag, "Thermal guard: headroom %.2f >= %.2f, game frames held to %u fps", h, kEngage, kCapFps);
                vk::gpu_turbo_thermal_hold(true);
            } else if (capped && h <= kRelease) {
                g_capped.store(false, std::memory_order_relaxed);
                MLR_LOGI(kTag, "Thermal guard: headroom %.2f <= %.2f, the %u fps hold is lifted", h, kRelease, kCapFps);
                vk::gpu_turbo_thermal_hold(false);
            }
        }
    }
    return g_capped.load(std::memory_order_relaxed) ? 1'000'000'000LL / kCapFps : 0;
}
}  // namespace thermal_guard

// What the game does with drawables ("Drawables 10.0s" log line). The game's own frame generation (FSR 3) shows two
// drawables per rendered frame, the second one through presentDrawable:afterMinimumDuration:; these counters say
// whether it asks for them and whether a present is lost on the way (two on one command buffer keep the last).
std::atomic<uint64_t> g_stat_next_drawable{0}, g_stat_next_drawable_failed{0};
std::atomic<uint64_t> g_stat_present_plain{0}, g_stat_present_min_duration{0}, g_stat_present_at_time{0};
std::atomic<uint64_t> g_stat_present_replaced{0};
std::atomic<uint64_t> g_stat_present_duration_max_us{0};  // largest afterMinimumDuration since the last log line

// set_external_frame_gen_query: whether the game's FSR 3 frame generation presents (two drawables per game frame).
// The answer is kept for 100 ms: the query reads game memory through a pipe (two system calls).
namespace external_fg {
std::atomic<ExternalFrameGenQuery> g_query{nullptr};
std::atomic<int64_t> g_checked_ns{0};
std::atomic<bool> g_on{false};

bool active(int64_t now) {
    const ExternalFrameGenQuery q = g_query.load(std::memory_order_acquire);
    if (!q) return false;
    const int64_t checked = g_checked_ns.load(std::memory_order_relaxed);
    if (checked == 0 || now - checked >= 100'000'000) {
        g_checked_ns.store(now, std::memory_order_relaxed);
        g_on.store(q(), std::memory_order_relaxed);
    }
    return g_on.load(std::memory_order_relaxed);
}
}  // namespace external_fg

void pace_next_drawable() {
    static std::mutex s_mtx;      // nextDrawable comes from one thread; the lock only keeps the statics honest
    static int64_t s_target_ns = 0;
    static int64_t s_period_seen = 0;
    static frameworks::vsync::ShownGrid s_shown;
    const uint32_t limit = g_fps_limit.load(std::memory_order_relaxed);
    const int64_t now0 = mono_now_ns();
    // Two drawables per game frame: the game's MetalFX frame interpolation (seen in this layer) or its FSR 3 frame
    // generation (asked from the runner, only when a limit needs it).
    const bool mtlfx_fg = game_fg::active(now0);
    const bool fsr3_fg = limit != 0 && !mtlfx_fg && external_fg::active(now0);
    const bool fg = mtlfx_fg || fsr3_fg;
    const int64_t eco_period = std::max<int64_t>(mtlfx_fg ? fg_eco::game_period_ns(now0) : 0,
                                                 thermal_guard::game_period_ns(now0));
    int64_t sleep_ns = 0;
    {
        std::lock_guard lock(s_mtx);
        {
            // The panel's slider passes through every value on its way: one line a second at most.
            static uint32_t s_logged = 0;
            static int64_t s_logged_ns = 0;
            const int64_t t = mono_now_ns();
            if (limit != s_logged && t - s_logged_ns > 1'000'000'000LL) {
                if (limit) {
                    MLR_LOGI(kTag, "Frame rate limit: %u fps (%.2f ms per game frame; was %u)", limit, 1000.0 / limit,
                             s_logged);
                } else {
                    MLR_LOGI(kTag, "Frame rate limit: off (was %u fps)", s_logged);
                }
                s_logged = limit;
                s_logged_ns = t;
            }
            // Which frame generation the limit counts with (one line per change while a limit is set).
            static int s_fg_kind = 0;  // 0 none, 1 MetalFX frame interpolation, 2 FSR 3 frame generation
            const int kind = mtlfx_fg ? 1 : fsr3_fg ? 2 : 0;
            if (limit && kind != s_fg_kind) {
                MLR_LOGI(kTag, "Frame rate limit %u fps: %s -> %u presents per second", limit,
                         kind == 1   ? "the game's MetalFX frame interpolation shows two drawables per game frame"
                         : kind == 2 ? "the game's FSR 3 frame generation shows two drawables per game frame"
                                     : "no frame generation, one drawable per game frame",
                         kind ? 2 * limit : limit);
                s_fg_kind = kind;
            }
        }
        // The battery saver's or the thermal guard's period, when longer, wins.
        const int64_t game_period = std::max<int64_t>(limit ? 1'000'000'000LL / limit : 0, eco_period);
        // A game that only shows its frames here, from the display link's callback (Unity's player): waiting here would
        // hold back the picture and not the game. The timer that starts its frames is held instead, and here the frames
        // are only spread evenly.
        const bool by_timer = frameworks::on_display_link_thread() && frameworks::hold_frame_timer(game_period);
        if (!by_timer) s_shown.reset();
        if (game_period == 0) {
            s_target_ns = 0;
            s_period_seen = 0;
            s_shown.reset();
            g_paced_period_ns.store(0, std::memory_order_relaxed);
            return;
        }
        const int64_t now = mono_now_ns();
        // The game's own frame generation takes two drawables per game frame: the limit is about game frames.
        // Whole refreshes of the panel where the limit is nearly that: a game paced by its display link runs at the
        // panel's beat (60 fps = 2 x 8.279 ms), and a limit of 16.667 ms next to it loses a tick again and again.
        const int64_t panel = frameworks::panel_refresh_period_ns();
        const int64_t period = frameworks::vsync::limit_period(game_period / (fg ? 2 : 1), panel);
        g_paced_period_ns.store(period, std::memory_order_relaxed);
        if (by_timer) {
            static bool s_said = false;
            if (!std::exchange(s_said, true)) {
                MLR_LOGI(kTag, "Frame rate limit: the game starts its frames from a timer of its run loop and shows them "
                         "from the display link: the timer is held (%.2f ms now), not only the picture",
                         static_cast<double>(period) / 1e6);
            }
            s_target_ns = 0;
            s_period_seen = 0;
            sleep_ns = s_shown.slot(now, period, panel) - now;
        } else {
            // A new limit, the first frame or a long gap (loading, pause): start the grid at "now" rather than racing
            // to catch up with frames that never happened.
            // The panel's period is an estimate that moves by some ns from frame to frame: not a new limit.
            const bool changed = std::abs(period - s_period_seen) * 50 > period;
            if (changed || s_target_ns == 0 || now - s_target_ns > 4 * period) {
                s_period_seen = period;
                s_target_ns = now;
                return;
            }
            s_target_ns = frameworks::vsync::limit_slot(s_target_ns, period, now, fg ? 0 : period);
            sleep_ns = s_target_ns - now;
        }
    }
    if (sleep_ns > 0) {
        const int64_t t0 = mono_now_ns();
        std::this_thread::sleep_for(std::chrono::nanoseconds(sleep_ns));
        stage0::note_pace(stage0::kPaceFpsLimit, t0, mono_now_ns());
    }
}

namespace enqueue_order {
void release_all();  // metal_runtime_submit_completion.inl
}
// `own`: the frame is drawn into this texture of the caller's and not into one of the layer's (a game that calls Vulkan
// itself, metal_runtime_vk_direct.inl); it is always composited into the swapchain image.
MlrCAMetalDrawable* next_drawable(MlrCAMetalLayer* l, MlrMTLTexture* own, const void* caller) {
    enqueue_order::release_all();  // a present held behind an earlier-enqueued buffer goes before the acquire below
    if (static std::atomic<int> s_n{0}; s_n.fetch_add(1, std::memory_order_relaxed) < 6) {
        MLR_LOGI(kTag, "nextDrawable #%d on thread %d (caller %p)", s_n.load(std::memory_order_relaxed),
                 static_cast<int>(gettid()), caller);
    }
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return nullptr;
    if (g_hdr_reeval.exchange(false, std::memory_order_acq_rel)) update_layer_hdr(l);
    apply_surface_changes();
    if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) {
        // No surface: wait for one up to 1 s like Metal, then nil (wait_for_surface).
        if (!wait_for_surface()) return nullptr;
        apply_surface_changes();
        if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) return nullptr;
    }
    g_stat_next_drawable.fetch_add(1, std::memory_order_relaxed);
    pace_next_drawable();
    VkSemaphore acq_sem = acquire_semaphore(g_vk->device());  // reused or new (R6)
    uint32_t img_idx = 0;
    VkResult acq_res = VK_SUCCESS;
    const int64_t acq_t0 = mono_now_ns();
    AcquiredFrom from;
    bool acquired = acquire_drawable_image(img_idx, acq_sem, acq_res, from);
    const int64_t acq_t1 = mono_now_ns();
    game_fg::g_acquire_ns.fetch_add(acq_t1 - acq_t0, std::memory_order_relaxed);
    stage0::note_pace(stage0::kPaceAcquire, acq_t0, acq_t1);
    if (!acquired && acq_res == VK_ERROR_OUT_OF_DATE_KHR && !g_surface_lost.load(std::memory_order_acquire)) {
        bool remade = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());
            // Not when the surface went away meanwhile: OUT_OF_DATE is then the released swapchain (surface_lost), and
            // a new one would be made on the dead window.
            if (!g_surface_lost.load(std::memory_order_acquire) && g_vk->swapchain() != VK_NULL_HANDLE) {
                vkDeviceWaitIdle(g_vk->device());
                purge_swapchain_fb_cache_locked();
                const bool ok = g_vk->recreate_swapchain();
                g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
                remade = true;
                MLR_LOGI(kTag, "Swapchain out of date: recreated %s (%ux%u)", ok ? "ok" : "FAILED",
                         g_vk->swapchain_extent().width, g_vk->swapchain_extent().height);
            }
        }
        if (remade) acquired = acquire_drawable_image(img_idx, acq_sem, acq_res, from);
    }
    if (!acquired) {
        static std::atomic<uint64_t> s_fail{0};
        const uint64_t n = s_fail.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 5 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "acquire_next_image failed in layer_next_drawable: VkResult %d%s (x%llu)", static_cast<int>(acq_res),
                     acq_res == VK_ERROR_SURFACE_LOST_KHR ? " SURFACE_LOST" : acq_res == VK_ERROR_DEVICE_LOST ? " DEVICE_LOST" : "",
                     static_cast<unsigned long long>(n));
        }
        vkDestroySemaphore(g_vk->device(), acq_sem, nullptr);
        g_stat_next_drawable_failed.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }
    static std::atomic<uint64_t> next_drw_id{1};
    auto* drw = static_cast<MlrCAMetalDrawable*>(objc::alloc_object(g_cls_drawable, sizeof(MlrCAMetalDrawable)));
    drw->layer = l;
    drw->image_index = img_idx;
    drw->swap_gen = from.gen;
    drw->drawable_id = next_drw_id.fetch_add(1, std::memory_order_relaxed);
    drw->acquire_sem = acq_sem;
    // +0 like -[CAMetalLayer nextDrawable]: the caller's pool owns it; presentDrawable: retains it until the
    // presenting command buffer completed.
    objc::set_object_dtor(drw, &drawable_dtor);
    objc::autorelease_object(drw);

    // Metal: the drawable texture is drawableSize and CoreAnimation fits it into the view. The game sizes its
    // output from NSScreen (1920x1080) while the Android surface is wider (2362x1080 on the target phone): the
    // game then renders into an offscreen drawableSize texture (shaders see exactly the coordinates they
    // expect, [[position]] included) and presenting composites it centered into the swapchain image.
    const VkExtent2D sc_ext = from.extent;
    const uint32_t lw = own ? static_cast<uint32_t>(own->width) : (l && l->width) ? l->width : sc_ext.width;
    const uint32_t lh = own ? static_cast<uint32_t>(own->height) : (l && l->height) ? l->height : sc_ext.height;
    g_drawable_size.store(uint64_t{lw} << 32 | lh, std::memory_order_relaxed);
    // Frame generation reads the game's frame as a texture and presents several swapchain images per frame: it
    // needs the offscreen drawable even when the sizes match (one copy into the swapchain per presented image). So
    // does a pre-rotated swapchain (portrait images holding the picture turned: the present pass turns it), and an
    // HDR10 swapchain (the game draws scRGB, the present pass PQ-encodes it), and a PQ frame on an SDR swapchain (the
    // present pass tone-maps it).
    if (own || lw != sc_ext.width || lh != sc_ext.height || framegen::wanted() || fsr_present_on() ||
        g_vk->swapchain_rotation() != 0 ||
        g_vk->hdr_output_active() || g_layer_pq.load(std::memory_order_acquire)) {
        if (MlrMTLTexture* backing = own ? own : composite_backing_texture(l, lw, lh, sc_ext, img_idx)) {
            backing->fg_drawable = true;
            backing->fg_empty_clear = false;
            __atomic_store_n(&backing->fg_base_seq, uint64_t{0}, __ATOMIC_RELAXED);
            __atomic_store_n(&backing->fg_hudless_seq, uint64_t{0}, __ATOMIC_RELAXED);
            fsr_note_drawable_backing(backing);
            // The drawable keeps its texture alive: composite_backing_texture drops its own reference when the size or
            // format changes, while drawables of the old size may still be in flight.
            objc::retain_object(backing);
            drw->texture_retained = true;
            drw->texture = backing;
            drw->composite = true;
            drw->swap_image = from.image;
            drw->swap_extent = sc_ext;
            return drw;
        }
    }

    auto* tex = swapchain_texture_wrapper(img_idx, drw->swap_gen);
    tex->is_swapchain_image = true;
    tex->swapchain_index = img_idx;
    // Consumed (waited on) by the first command buffer that writes or presents this image.
    tex->pending_acquire_sem = acq_sem;
    tex->mtl_pixel_format = l ? l->pixel_format : 80;
    tex->width = sc_ext.width;
    tex->height = sc_ext.height;
    tex->vk_img.image = from.image;
    tex->vk_img.view = from.view;
    tex->vk_img.width = sc_ext.width;
    tex->vk_img.height = sc_ext.height;
    tex->vk_img.format = from.format;
    drw->texture = tex;
    return drw;
}
void* layer_next_drawable(MlrCAMetalLayer* l, objc::SEL) { return next_drawable(l, nullptr, __builtin_return_address(0)); }
void* drawable_texture(MlrCAMetalDrawable* d, objc::SEL) { return d ? d->texture : nullptr; }
