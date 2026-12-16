// metal_runtime.cpp, part: CAMetalLayer, the Android surface and the game's frame generation state.
// Layer properties, the surface lifecycle (surface_lost / apply_surface_changes / wait_for_surface), the
// composite backing texture, game_fg (the game's MetalFX frame interpolation: timing and pairing).
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// --- HDR output (set_hdr_output) ---
// macOS EDR as the game asks for it (Control's d3d.dylib configureLayerForHDR 0x2f448): wantsExtendedDynamicRange-
// Content YES, pixelFormat RGBA16Float (115), colorspace kCGColorSpaceExtendedLinearSRGB - linear scRGB values where
// 1.0 is SDR white and the headroom the screen reported (NSScreen EDR) the brightest. Such a layer gets an HDR10
// swapchain (VkContext::set_hdr_output) and its frame is PQ-encoded by the present pass (present_copy.frag, srgb = 2).
// Any other layer, or HDR not allowed (no HDR10 panel / surface, marker machlator_no_hdr), stays SDR as before.
std::atomic<bool> g_hdr_allowed{false};
std::atomic<float> g_hdr_sdr_white_nits{203.0f};
std::atomic<float> g_hdr_max_nits{1000.0f};
std::atomic<bool> g_hdr_dirty{false};  // the wanted swapchain kind changed: apply_surface_changes rebuilds it
// set_hdr_output changed g_hdr_allowed while the game runs (overlay "HDR output"): the next nextDrawable runs
// update_layer_hdr on its layer, so the swapchain follows without waiting for the game to touch the layer.
std::atomic<bool> g_hdr_reeval{false};
constexpr uint64_t kMtlPixelFormatRGBA16Float = 115;
// The layer's frame is already PQ-encoded (colorspace kCGColorSpaceITUR_2100_PQ: Cyberpunk 2077's HDR10). The present
// pass then copies it as it is into an HDR10 swapchain, or decodes and tone-maps it to SDR (present_copy.frag srgb = 3)
// on an SDR one: before 0.1.110 it was PQ-encoded twice or shown raw, a pale, washed-out picture with the HUD.
std::atomic<bool> g_layer_pq{false};

void update_layer_hdr(MlrCAMetalLayer* l) {
    if (!l || !g_vk) return;
    // Not allowed at start (panel, surface, marker), or refused later (the window got no PQ dataspace).
    const bool allowed = g_hdr_allowed.load(std::memory_order_acquire) && !g_vk->hdr_refused();
    const bool pq = l->transfer == frameworks::CgTransfer::Pq;
    if (g_layer_pq.exchange(pq, std::memory_order_acq_rel) != pq) {
        MLR_LOGI(kTag, "Layer colour space: %s (MTLPixelFormat %llu, wantsEDR %d): %s",
                 frameworks::cg_transfer_name(l->transfer), static_cast<unsigned long long>(l->pixel_format),
                 l->wants_edr ? 1 : 0,
                 !pq ? "frame presented as linear / sRGB values"
                     : (allowed && l->wants_edr) ? "PQ frame copied as it is into the HDR10 swapchain"
                                                 : "PQ frame decoded and tone-mapped to SDR (HDR output not allowed here)");
    }
    // scRGB (Control: RGBA16Float, extended linear sRGB) is PQ-encoded by the present pass; a PQ frame of any pixel
    // format is copied as it is. HLG is not output as HDR.
    const bool scrgb = l->pixel_format == kMtlPixelFormatRGBA16Float && !pq &&
                       l->transfer != frameworks::CgTransfer::Hlg;
    const bool want = allowed && l->wants_edr && (pq || scrgb);
    if (l->wants_edr && allowed && !want) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "HDR output: the layer wants EDR content with MTLPixelFormat %llu, colour space %s (HDR is "
                     "output for RGBA16Float scRGB or a PQ colour space): stays SDR",
                     static_cast<unsigned long long>(l->pixel_format), frameworks::cg_transfer_name(l->transfer));
        }
    }
    if (want == g_vk->hdr_output_wanted()) return;
    g_vk->set_hdr_output(want);
    g_hdr_dirty.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "HDR output %s by the game (layer wantsExtendedDynamicRangeContent %d, MTLPixelFormat %llu, colour "
             "space %s): the swapchain is rebuilt %s", want ? "turned ON" : "turned off", l->wants_edr ? 1 : 0,
             static_cast<unsigned long long>(l->pixel_format), frameworks::cg_transfer_name(l->transfer),
             want ? "as HDR10 (A2B10G10R10, PQ, BT.2020)" : "as SDR");
}

// --- CAMetalLayer & Drawable ---
void layer_set_device(MlrCAMetalLayer* l, objc::SEL, MlrMTLDevice* d) { if (l) l->device = d; }
void layer_set_fmt(MlrCAMetalLayer* l, objc::SEL, uint64_t fmt) {
    if (!l) return;
    l->pixel_format = fmt;
    update_layer_hdr(l);
}
void layer_set_wants_edr(MlrCAMetalLayer* l, objc::SEL, bool v) {
    if (!l) return;
    l->wants_edr = v;
    update_layer_hdr(l);
}
void layer_set_size(MlrCAMetalLayer* l, objc::SEL, double w, double h) {
    // What size the game thinks its view has (Palworld rendered 8x8 into a 960x540 drawable, 0.1.62): first 8 calls.
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI(kTag, "CAMetalLayer setDrawableSize: %.0fx%.0f (was %ux%u)", w, h, l ? l->width : 0u, l ? l->height : 0u);
    }
    if (l) {
        l->width = static_cast<uint32_t>(w);
        l->height = static_cast<uint32_t>(h);
    }
}
// Android surface lifecycle (docs/runtime-audit.md V1). surface_lost() runs on the activity's thread and releases the
// swapchain itself before surfaceDestroyed returns (Android lets no thread touch the surface after that); a new
// surface is handed over by surface_available() and swapped in on the thread asking for drawables.
std::atomic<bool> g_surface_lost{false};
// Bumped (under g_vk_cmd_mtx + the queue mutex) whenever the swapchain is recreated, replaced or released. Presents
// run outside g_vk_cmd_mtx, so cb_commit compares the drawable's generation under the queue mutex: an image index
// acquired from an earlier swapchain is not presented.
std::atomic<uint64_t> g_swapchain_gen{0};
// vkAcquireNextImageKHR and vkQueuePresentKHR must not run at once on one swapchain, and neither may run while the
// swapchain is replaced or destroyed. Presents come from the presenting thread and, with frame generation (LSFG or the
// game's own), from the pacer thread on its own schedule; frame generation acquires its images before the recording
// lock (fg_present::plan), and surface_lost() destroys the swapchain from the activity's thread. So every acquire,
// present and swapchain change holds this lock; the drawable's acquire polls with a short timeout instead of blocking
// inside it, so that a present waiting for the lock (which is what frees an image) runs between the attempts.
std::mutex g_swapchain_op_mtx;
std::mutex g_surface_mtx;
std::condition_variable g_surface_cv;       // layer_next_drawable waiting for a surface (wait_for_surface)
ANativeWindow* g_pending_window = nullptr;  // acquired reference, waiting to be swapped in
ANativeWindow* g_current_window = nullptr;  // reference owned by the Metal layer (replacement windows only)
// Bumped by every surface_lost() (under g_surface_mtx): a window taken from g_pending_window before a later
// surfaceDestroyed is dead by the time the swapchain lock is held, and is not swapped in.
std::atomic<uint64_t> g_surface_epoch{0};
// The runner is past the game's main(): the Vulkan context is about to go away, surface_lost() leaves it alone.
// Set and read under g_surface_release_mtx, which surface_lost() holds while it releases the swapchain.
std::mutex g_surface_release_mtx;
bool g_surface_closing = false;
// Time away (surface lost to surface restored): drawable requests and how long they waited (wait_for_surface).
std::atomic<int64_t> g_away_since_ns{0};
std::atomic<uint64_t> g_away_requests{0}, g_away_wait_ns{0};
// The frame generation histories are from before the time away: reset by the presenting thread on its next frame
// (fg_present::plan for LSFG on presents, the game's MetalFX frame interpolation encode).
std::atomic<bool> g_fg_stale_present{false}, g_fg_stale_game{false};

// Releases the swapchain of a surface Android destroyed, with every lock a swapchain change takes. Returns false
// when there was none (already released, or never made). Sets g_surface_lost again under the locks: a restore that
// ran between the caller's first store and these locks (apply_surface_changes) cannot leave it cleared.
bool release_lost_swapchain() {
    ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
    std::lock_guard slock(g_swapchain_op_mtx);
    std::lock_guard qlock(g_vk->queue_mutex());
    g_surface_lost.store(true, std::memory_order_release);
    if (g_vk->swapchain() == VK_NULL_HANDLE) return false;
    vkDeviceWaitIdle(g_vk->device());
    purge_swapchain_fb_cache_locked();
    g_vk->release_swapchain();
    g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
    return true;
}
// The Android surface kept its window but changed its buffer size (surface_resized: the in-game panel switched the
// upscaler on or off). Android reports that as VK_SUBOPTIMAL_KHR at most, and the old swapchain keeps working at the
// old size with the compositor scaling it, so the rebuild has to be asked for.
std::atomic<uint64_t> g_surface_resized{0};  // (width << 32) | height of the pending resize, 0 = none
// set_present_unlocked: the wanted state (seeded into VkContext at its creation) and a pending swapchain rebuild.
std::atomic<bool> g_present_unlocked{false};
std::atomic<bool> g_present_mode_dirty{false};

void apply_surface_changes() {
    ANativeWindow* nw = nullptr;
    uint64_t epoch = 0;
    {
        std::lock_guard lock(g_surface_mtx);
        nw = g_pending_window;
        g_pending_window = nullptr;
        epoch = g_surface_epoch.load(std::memory_order_relaxed);
    }
    if (nw) {
        bool ok = false, dead = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());  // vkDeviceWaitIdle; no present while the swapchain changes
            if (g_surface_epoch.load(std::memory_order_acquire) != epoch) {
                dead = true;  // surfaceDestroyed came for this window after it was taken: it is gone already
            } else {
                vkDeviceWaitIdle(g_vk->device());
                purge_swapchain_fb_cache_locked();
                ok = g_vk->replace_surface(nw);
                g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
                g_surface_lost.store(false, std::memory_order_release);
            }
        }
        if (dead) {
#ifdef __ANDROID__
            ANativeWindow_release(nw);
#endif
            MLR_LOGI(kTag, "Surface restore skipped: the new surface was destroyed before its swapchain was made");
            return;
        }
#ifdef __ANDROID__
        if (g_current_window) ANativeWindow_release(g_current_window);
#endif
        g_current_window = nw;
        // The frame generators' histories end before the time away.
        g_fg_stale_present.store(true, std::memory_order_relaxed);
        g_fg_stale_game.store(true, std::memory_order_relaxed);
        const int64_t since = g_away_since_ns.exchange(0, std::memory_order_relaxed);
        const uint64_t reqs = g_away_requests.exchange(0, std::memory_order_relaxed);
        const uint64_t wait_ns = g_away_wait_ns.exchange(0, std::memory_order_relaxed);
        MLR_LOGI(kTag, "Surface restored: new swapchain %s (%ux%u) | away %.1f s: %llu drawable requests, each answered "
                 "nil after waiting for the surface up to 1 s (%.1f s in all)", ok ? "created" : "FAILED",
                 g_vk->swapchain_extent().width, g_vk->swapchain_extent().height,
                 since ? static_cast<double>(mono_now_ns() - since) / 1e9 : 0.0, static_cast<unsigned long long>(reqs),
                 static_cast<double>(wait_ns) / 1e9);
        return;
    }
    if (g_vk->take_rotation_stale() && !g_surface_lost.load(std::memory_order_acquire) &&
        g_vk->swapchain() != VK_NULL_HANDLE) {
        // The phone was turned over: a swapchain pre-rotated for the new orientation (VkContext::acquire_next_image).
        bool ok = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());
            if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) return;
            vkDeviceWaitIdle(g_vk->device());
            purge_swapchain_fb_cache_locked();
            ok = g_vk->recreate_swapchain(g_vk->swapchain_extent().width, g_vk->swapchain_extent().height);
            g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
        }
        MLR_LOGI(kTag, "Display orientation changed: swapchain %s, pre-rotation %u deg", ok ? "recreated" : "FAILED",
                 g_vk->swapchain_rotation() * 90);
        return;
    }
    if (g_hdr_dirty.exchange(false, std::memory_order_acq_rel) && !g_surface_lost.load(std::memory_order_acquire) &&
        g_vk->swapchain() != VK_NULL_HANDLE && g_vk->hdr_output_wanted() != g_vk->hdr_output_active()) {
        // The game turned HDR on or off (update_layer_hdr): same size, another format and color space.
        bool ok = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());
            if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) return;
            vkDeviceWaitIdle(g_vk->device());
            purge_swapchain_fb_cache_locked();
            ok = g_vk->recreate_swapchain(g_vk->swapchain_extent().width, g_vk->swapchain_extent().height);
            g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
        }
        MLR_LOGI(kTag, "HDR output: swapchain %s, VkFormat %d, HDR10 %s", ok ? "recreated" : "FAILED",
                 static_cast<int>(g_vk->swapchain_format()), g_vk->hdr_output_active() ? "ON" : "off");
        return;
    }
    if (g_present_mode_dirty.exchange(false, std::memory_order_acq_rel) && !g_surface_lost.load(std::memory_order_acquire) &&
        g_vk->swapchain() != VK_NULL_HANDLE) {
        // The in-game "unlock the refresh-rate cap" switch: same swapchain size, another present mode.
        const bool unlocked = g_present_unlocked.load(std::memory_order_relaxed);
        if (unlocked != g_vk->present_unlocked()) {
            bool ok = false;
            {
                ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
                std::lock_guard slock(g_swapchain_op_mtx);
                std::lock_guard qlock(g_vk->queue_mutex());
                if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) return;
                vkDeviceWaitIdle(g_vk->device());
                purge_swapchain_fb_cache_locked();
                g_vk->set_present_unlocked(unlocked);
                ok = g_vk->recreate_swapchain(g_vk->swapchain_extent().width, g_vk->swapchain_extent().height);
                g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
            }
            MLR_LOGI(kTag, "Refresh-rate cap %s: swapchain %s with present mode %d", unlocked ? "unlocked" : "back on",
                     ok ? "recreated" : "FAILED", static_cast<int>(g_vk->present_mode()));
            return;
        }
    }
    if (const uint64_t resized = g_surface_resized.exchange(0, std::memory_order_acq_rel);
        resized != 0 && !g_surface_lost.load(std::memory_order_acquire) && g_vk->swapchain() != VK_NULL_HANDLE) {
        const VkExtent2D old_ext = g_vk->swapchain_extent();
        bool ok = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());
            if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() == VK_NULL_HANDLE) return;
            vkDeviceWaitIdle(g_vk->device());
            purge_swapchain_fb_cache_locked();
            // The size the surface was told to take: its own report still names the old one for a few frames.
            ok = g_vk->recreate_swapchain(static_cast<uint32_t>(resized >> 32), static_cast<uint32_t>(resized));
            g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
        }
        MLR_LOGI(kTag, "Surface resized: swapchain %ux%u -> %ux%u %s", old_ext.width, old_ext.height,
                 g_vk->swapchain_extent().width, g_vk->swapchain_extent().height, ok ? "recreated" : "FAILED");
        return;
    }
    if (!g_surface_lost.load(std::memory_order_acquire) && g_vk->swapchain() == VK_NULL_HANDLE) {
        // A rebuild failed (the window was busy, memory was short): tried again twice a second, or the screen would
        // stay frozen until the next surface.
        static std::atomic<int64_t> s_next_ns{0};
        static std::atomic<uint32_t> s_tries{0};
        const int64_t now = mono_now_ns();
        int64_t next = s_next_ns.load(std::memory_order_relaxed);
        if (now < next || !s_next_ns.compare_exchange_strong(next, now + 500'000'000LL)) return;
        bool ok = false;
        {
            ExclusiveRec lock(g_vk_cmd_mtx, kExSwapchain);
            std::lock_guard slock(g_swapchain_op_mtx);
            std::lock_guard qlock(g_vk->queue_mutex());
            if (g_surface_lost.load(std::memory_order_acquire) || g_vk->swapchain() != VK_NULL_HANDLE) return;
            vkDeviceWaitIdle(g_vk->device());
            purge_swapchain_fb_cache_locked();
            ok = g_vk->recreate_swapchain(0, 0);
            if (ok) g_swapchain_gen.fetch_add(1, std::memory_order_relaxed);
        }
        const uint32_t n = s_tries.fetch_add(1, std::memory_order_relaxed) + 1;
        if (ok || n <= 5 || n % 100 == 0) {
            MLR_LOGW(kTag, "No swapchain on a living surface: rebuild attempt %u %s", n, ok ? "succeeded" : "failed");
        }
        if (ok) s_tries.store(0, std::memory_order_relaxed);
        return;
    }
    if (g_surface_lost.load(std::memory_order_acquire) && g_vk->swapchain() != VK_NULL_HANDLE) {
        // surface_lost() releases it on the activity's thread; this is only reached when it could not (the runner was
        // closing, see g_surface_closing).
        if (release_lost_swapchain()) {
            MLR_LOGI(kTag, "Surface lost (app in background): swapchain released on the drawable's thread, rendering "
                     "continues without presenting");
        }
    }
}

// -[CAMetalLayer nextDrawable] waits up to one second for a drawable, then returns nil (allowsNextDrawableTimeout,
// YES by default). With no surface (the app in the background) it returned nil at once until 0.1.229, and the game's
// loop ran unpaced with nothing to draw: 0.1.228 used 2.6 cores for the 79 s it was in the background (log 072111),
// its eight redDispatcher workers woken 2634 times a second each. Waits until a new surface arrives, up to 1 s;
// returns true if one did.
bool wait_for_surface() {
    const int64_t t0 = mono_now_ns();
    bool got = false;
    {
        std::unique_lock lk(g_surface_mtx);
        got = g_surface_cv.wait_for(lk, std::chrono::seconds(1), [] { return g_pending_window != nullptr; });
    }
    g_away_requests.fetch_add(1, std::memory_order_relaxed);
    g_away_wait_ns.fetch_add(static_cast<uint64_t>(mono_now_ns() - t0), std::memory_order_relaxed);
    return got;
}

// Offscreen texture behind composited drawables (see MlrCAMetalDrawable::composite). One per layer size and
// format: frames are ordered on the single queue and every composite ends with a barrier against all later
// work, so the next frame's writes never overtake the previous frame's copy out of it.
// One offscreen texture per swapchain image, as every Metal drawable has a texture of its own. Up to 0.1.71 all
// drawables shared one: UE4 (FMetalViewport::Present) blits its back buffer into the drawable and calls [drawable
// present] from the completed handler, so the composite copy of drawable N is committed by the present worker later,
// while the game may already have taken drawable N+1 - the same texture - and written its next frame into it (Stray,
// logs 192844 and earlier: frames shown out of turn). A swapchain image is acquired again only after its present was
// queued, which is after the composite copy that reads its texture, so keying by image index keeps a texture from
// being written again before its copy.
void fsr_forget_drawable_backing(MlrMTLTexture* tex);  // metal_runtime_mtlfx.inl
MlrMTLTexture* composite_backing_texture(MlrCAMetalLayer* l, uint32_t w, uint32_t h, VkExtent2D sc_ext,
                                         uint32_t image_index) {
    constexpr uint32_t kSlots = 8;
    // A replaced texture's reference is dropped this many presents later: every drawable holds a reference of its own
    // (layer_next_drawable), so this delay only covers raw pointers outside drawables (the FSR drawable table, cleared
    // at once, may still be read by a thread that loaded it just before).
    constexpr uint64_t kRetireFrames = 8;
    struct Retired {
        MlrMTLTexture* tex;
        uint64_t frame;
    };
    static std::mutex s_mtx;
    static MlrMTLTexture* s_tex[kSlots] = {};
    static std::vector<Retired> s_retired;
    const uint64_t fmt = l ? l->pixel_format : 80;
    std::vector<MlrMTLTexture*> drop;
    std::unique_lock lock(s_mtx);
    const uint64_t frame = g_present_count.load(std::memory_order_relaxed);
    std::erase_if(s_retired, [&](const Retired& r) {
        if (frame < r.frame + kRetireFrames) return false;
        drop.push_back(r.tex);
        return true;
    });
    if (!drop.empty()) {
        lock.unlock();  // a texture dtor takes resource locks of its own
        for (MlrMTLTexture* t : drop) objc::release_object(t);
        lock.lock();
    }
    MlrMTLTexture*& slot = s_tex[image_index % kSlots];
    if (slot && slot->width == w && slot->height == h && slot->mtl_pixel_format == fmt) return slot;
    const bool first_of_size = std::none_of(std::begin(s_tex), std::end(s_tex), [&](const MlrMTLTexture* t) {
        return t && t->width == w && t->height == h && t->mtl_pixel_format == fmt;
    });
    auto* d = alloc_with_defaults<MlrMTLTextureDescriptor>(g_cls_tex_desc);
    d->texture_type = 2;
    d->pixel_format = fmt;
    d->width = w;
    d->height = h;
    d->resource_options = 2ULL << 4;  // MTLStorageModePrivate
    // ShaderRead | RenderTarget, plus ShaderWrite when the layer is not framebufferOnly.
    d->usage = 0x1 | 0x4 | ((l && !l->framebuffer_only) ? 0x2 : 0);
    auto* t = static_cast<MlrMTLTexture*>(dev_new_texture(l ? l->device : nullptr, nullptr, d));
    objc::release_object(d);
    if (!t || t->vk_img.image == VK_NULL_HANDLE) {
        MLR_LOGW(kTag, "Drawable %ux%u (MTLPixelFormat %llu): offscreen texture creation failed; drawing straight "
                 "into the %ux%u swapchain image (not centered)", w, h, static_cast<unsigned long long>(fmt),
                 sc_ext.width, sc_ext.height);
        return nullptr;
    }
    // The previous texture (drawableSize changed): drawables still in flight hold references of their own; ours goes
    // kRetireFrames presents later. Up to 2026-12-09 it was never released (a full-size image per resolution change).
    if (slot) {
        fsr_forget_drawable_backing(slot);
        s_retired.push_back({slot, frame});
    }
    slot = t;
    if (!first_of_size) return t;
    const VkFormat sc_fmt = g_vk->swapchain_format();
    MLR_LOGI(kTag, "Drawable %ux%u (MTLPixelFormat %llu, VkFormat %d) is composited into the %ux%u swapchain "
             "(VkFormat %d): scaled to fit, centered, black bars%s", w, h, static_cast<unsigned long long>(fmt),
             static_cast<int>(t->vk_img.format), sc_ext.width, sc_ext.height, static_cast<int>(sc_fmt),
             srgb_to_unorm(t->vk_img.format) != t->vk_img.format && srgb_to_unorm(sc_fmt) == sc_fmt
                 ? " (sRGB drawable into a UNORM swapchain: through the copy shader, which encodes it)"
                 : "");
    return t;
}

// The game's own frame generation (MetalFX Frame Interpolation, docs/metalfx_frame_interpolation.md). Its present
// thread shows two drawables per rendered frame, the generated one first, with plain presentDrawable: and no minimum
// duration: on its own both reach the display back to back and then nothing for a whole game frame. While it runs the
// runtime spaces every present half a game frame period from the previous one (present_after_commit + fg_pacer).
// "Running" = an interpolator encode within the last 250 ms; the game frame period is the smoothed interval between
// encodes (one per rendered frame, on the game's present thread).
namespace game_fg {

constexpr int64_t kActiveWindowNs = 250'000'000;
std::atomic<int64_t> g_last_encode_ns{0};
std::atomic<int64_t> g_period_ns{0};
// The game's own time step of the frame last interpolated (setDeltaTime:), 0 = none. Only a fallback for the step
// between presents since 0.1.163 (present_step_ns), and averaged for the pacing log line.
std::atomic<int64_t> g_dt_ns{0};
std::atomic<int64_t> g_dt_sum_ns{0}, g_dt_count{0};
// 0.1.201: the generator the player chose (set_game_fg: launcher / in-game panel). Every generator interpolates: the
// generated frame lies between the previous and the current real frame and is presented before the current one, as
// MetalFX Frame Interpolation does (Apple, WWDC25 session 211; the game's present thread takes the generated drawable
// first). The runtime's own extrapolation mode (0.1.162-0.1.234: the real frame warped ahead and shown after it, with
// look_follow and the next frame's camera through fg_late) was removed in 0.1.235 (docs/runtime-audit.md, V6).
// kEngineFsr (2026-12-08): AMD FSR 3.1 frame generation (metal_runtime_mtlfx_fsrfg.inl) - the game's vectors and depth
// plus optical flow; frames it cannot make go to the motion-vector / camera generators.
enum Engine : uint32_t {
    kEngineAuto = 0, kEngineCamera = 1, kEngineVectors = 2, kEngineLsfg = 3, kEngineFsr = 4, kEngines = 5
};
std::atomic<uint32_t> g_engine{kEngineAuto};
// Generated frames by what made them: 0 a copy of the real frame, 1 camera, 2 motion vectors, 3 LSFG, 4 FSR 3.1; the
// last one's.
std::atomic<uint64_t> g_made[kEngines]{};
std::atomic<uint32_t> g_last_made{0};
// Depth / motion copies taken when the game writes its HUD-free colour (metal_runtime_mtlfx.inl, fg_snap): taken (with
// motion vectors), found by the interpolator, not found (the live textures were read), failed (no images / pipeline).
std::atomic<uint64_t> g_snap_taken{0}, g_snap_taken_mv{0}, g_snap_hit{0}, g_snap_miss{0}, g_snap_failed{0};
// LSFG frames that fell back to another generator.
std::atomic<uint64_t> g_lsfg_fallbacks{0};
// 0.1.205: which depth / motion snapshot belongs to an interpolator encode. The game creates its upscaler and its
// interpolator together and calls each once per frame (every start in log 213434: scaler encodes #0 and #1, then
// interpolator #0, scaler #2, interpolator #1 ...), so interpolator encode n goes with its scaler's encode
// n + g_pair_offset (fg_snap::lookup). Until 0.1.235 the scatter also checked the pairing on sampled pixels of the
// extrapolation mode's late parameters.
std::atomic<int> g_pair_offset{0};
// The previous frame's colour of interpolation: our copy of the last encode's colour (0.1.205), or the game's texture
// (which the next frame may already have overwritten: the runtime does not hold command buffers back for the game's
// event waits).
std::atomic<uint64_t> g_prev_own{0}, g_prev_game{0};
// Set by every interpolator encode: the next game-fg present is the generated frame (the game presents it first),
// the one after it the real frame.
std::atomic<bool> g_gen_pending{false};
// Presents since the last encode (0 = the next is the generated frame, 1 = the real one, more = presents of a game
// frame without an encode: log 084144 had game frames with three presents and frames with none in the trace).
std::atomic<int> g_pair_pos{2};
std::atomic<uint64_t> g_extra_presents{0}, g_unpresented{0};
// Time the game spent in nextDrawable acquiring swapchain images since the last encode (the trace).
std::atomic<int64_t> g_acquire_ns{0};

// The timeline of the last game frames (0.1.165): one row per interpolator encode, filled on by the pacer thread, for
// the FG trace lines. (0.1.165-0.1.234 it also kept the game's clock - its time steps summed - and a latency window, by
// which the extrapolation mode showed the real frame; removed with that mode in 0.1.235.)
struct FrameRow {
    uint64_t id = 0;
    int64_t encode_ns = 0, dt_ns = 0, interval_ns = 0, acquire_ns = 0;
    float move_m = 0.0f, turn_deg = 0.0f, back = 0.0f;
    int64_t real_at_ns = 0, gen_at_ns = 0;
    bool real_shown = false, gen_shown = false;
};
constexpr uint64_t kRows = 64;
constexpr uint64_t kTraceEvery = 600, kTraceRows = 40;  // trace rows: 40 frames out of every 600
std::mutex g_row_mtx;
FrameRow g_rows[kRows] MLR_GUARDED_BY(g_row_mtx);
uint64_t g_frame_id MLR_GUARDED_BY(g_row_mtx) = 0;

void record_frame(int64_t now, int64_t gdt, int64_t interval, bool gap) {
    std::lock_guard lk(g_row_mtx);
    const uint64_t id = ++g_frame_id;
    FrameRow& r = g_rows[id % kRows];
    r = FrameRow{};
    r.id = id;
    r.encode_ns = now;
    r.dt_ns = gdt;
    r.interval_ns = gap ? 0 : interval;
    r.acquire_ns = g_acquire_ns.exchange(0, std::memory_order_relaxed);
}

uint64_t current_frame() {
    std::lock_guard lk(g_row_mtx);
    return g_frame_id;
}

void trace_camera(uint64_t id, double move_m, double turn_deg, double back) {
    std::lock_guard lk(g_row_mtx);
    FrameRow& r = g_rows[id % kRows];
    if (r.id != id) return;
    r.move_m = static_cast<float>(move_m);
    r.turn_deg = static_cast<float>(turn_deg);
    r.back = static_cast<float>(back);
}

void note_encode(int64_t now, float game_dt_s) {
    const int64_t gdt = game_dt_s > 0.0f && game_dt_s < 1.0f ? static_cast<int64_t>(static_cast<double>(game_dt_s) * 1e9) : 0;
    {
        const int64_t last = g_last_encode_ns.load(std::memory_order_relaxed);
        const int64_t iv = last ? now - last : 0;
        record_frame(now, gdt, iv, iv <= 0 || iv > kActiveWindowNs);
    }
    g_dt_ns.store(gdt, std::memory_order_relaxed);
    if (gdt > 0) {
        g_dt_sum_ns.fetch_add(gdt, std::memory_order_relaxed);
        g_dt_count.fetch_add(1, std::memory_order_relaxed);
    }
    g_gen_pending.store(true, std::memory_order_relaxed);
    if (g_pair_pos.exchange(0, std::memory_order_relaxed) == 0) g_unpresented.fetch_add(1, std::memory_order_relaxed);
    const int64_t last = g_last_encode_ns.exchange(now, std::memory_order_relaxed);
    const int64_t dt = last ? now - last : 0;
    if (dt <= 0 || dt > kActiveWindowNs) {
        g_period_ns.store(0, std::memory_order_relaxed);  // first frame or a gap (loading, menu): measure again
        return;
    }
    if (dt < 2'000'000) return;  // two encodes in one frame: not a frame interval
    const int64_t p = g_period_ns.load(std::memory_order_relaxed);
    g_period_ns.store(p > 0 ? p + (dt - p) / 10 : dt, std::memory_order_relaxed);
}

bool active(int64_t now) {
    const int64_t last = g_last_encode_ns.load(std::memory_order_relaxed);
    return last != 0 && now - last < kActiveWindowNs;
}

int64_t period_ns() { return g_period_ns.load(std::memory_order_relaxed); }

// Time between the presents of the current game frame: half the measured (smoothed) game frame period, else half the
// game's time step. 0.1.161-0.1.162 used the game's time step first; it is not the period at which frames reach the
// display (log 074741: steps of 12.5 ms in a 33.2 ms game frame, 18.7 in 55.8), and it changes from one frame to the
// next, so the generated frame went out at a different point of every frame period: uneven intervals, seen as jerks
// while the camera turned. The picture of the generated frame is about half a frame back, so half the period is also
// where it belongs in time.
// 0.1.164: rounded to whole display refreshes. The panel shows a frame at a refresh, so a step of 22 ms on a 120 Hz
// panel (2.64 refreshes) put the generated frame 2 or 3 refreshes after the real one depending on where the real one
// fell (log 080219: still jerks after 0.1.163 evened the presents); a whole number of refreshes keeps the same distance
// every frame (interpolation_back places the picture at that time).
// 0.1.182: the game frame is counted in whole refreshes first (N, with hysteresis), and the generated frame gets the
// smaller half, floor(N / 2) refreshes. Rounding half the period on its own flipped between two values while the
// period wandered around an odd number of refreshes (log 194215: game frame 36.3 -> 42.1 -> 34.4 ms at 120 Hz, step
// 16.7 -> 25.0 -> 16.7), and the larger value left the real frame only one refresh after the generated one (the
// real frame's hold is at least one refresh: "before the real one min 8.4 ms"). N changes only when the measured
// period is 0.75 refreshes away from it, and the display's rate is read live (framegen::set_display_hz).
std::atomic<int> g_step_refreshes{0};      // N of the last step, 0 = none yet
std::atomic<int64_t> g_step_vsync_ns{0};   // the refresh interval N counts in
int64_t present_step_ns() {
    int64_t full = period_ns();
    if (full <= 0) full = g_dt_ns.load(std::memory_order_relaxed);
    const int64_t half = std::clamp<int64_t>(full / 2, 4'000'000, 125'000'000);
    const int64_t vsync = framegen::display_period_ns();
    if (vsync < 2'000'000 || vsync > 42'000'000) return half;
    const double x = 2.0 * static_cast<double>(half) / static_cast<double>(vsync);
    int n = g_step_refreshes.load(std::memory_order_relaxed);
    if (n <= 0 || g_step_vsync_ns.load(std::memory_order_relaxed) != vsync ||
        std::fabs(x - static_cast<double>(n)) > 0.75) {
        n = std::max(1, static_cast<int>(std::lround(x)));
        g_step_refreshes.store(n, std::memory_order_relaxed);
        g_step_vsync_ns.store(vsync, std::memory_order_relaxed);
    }
    return static_cast<int64_t>(std::max(1, n / 2)) * vsync;
}

// Interpolation (0.1.202): how far back from the current frame towards the previous one the generated picture lies.
// MetalFX makes the frame "with a timestamp in between" the two; which timestamp is the one it is shown at. The pacer
// shows the generated frame as soon as it is ready - about a game frame period after the previous real frame, since
// both finish with the frame's GPU work - and the real frame `present_step_ns()` after it (fg_pacer: the step after
// the last present). So the generated frame is on screen `step` before the current frame and `period - step` after the
// previous one, and its picture belongs at step / period back from the current frame. That is a half only when the
// game frame is an even number of refreshes: at 50 ms on a 60 Hz panel (3 refreshes) the step is one refresh, and a
// halfway picture moves twice as fast into the real frame as out of the previous one; 1/3 back keeps the speed even.
// 0.5 when nothing is measured yet. Bounded to 0.25-0.5: the step is the smaller half of the game frame.
double interpolation_back() {
    const int64_t step = present_step_ns();
    const int64_t period = period_ns();
    if (step <= 0 || period <= 0) return 0.5;
    return std::clamp(static_cast<double>(step) / static_cast<double>(period), 0.25, 0.5);
}

// A present of game frame `id` went out at `at`; once both of the pair did, frames in the trace window get a log row.
void note_shown(uint64_t id, bool gen, int64_t at) {
    FrameRow row;
    {
        std::lock_guard lk(g_row_mtx);
        FrameRow& r = g_rows[id % kRows];
        if (r.id != id) return;
        (gen ? r.gen_at_ns : r.real_at_ns) = at;
        (gen ? r.gen_shown : r.real_shown) = true;
        if (!r.real_shown || !r.gen_shown || id % kTraceEvery >= kTraceRows) return;
        row = r;
    }
    auto rel = [&](int64_t t) { return t ? static_cast<double>(t - row.encode_ns) / 1e6 : -1.0; };
    MLR_LOGI(kTag, "FG trace #%llu: game step %.1f ms, encode +%.1f ms, acquire %.1f ms | camera move %.3f m turn %.2f "
             "deg, picture %.2f of the step back | from the encode: real shown %.1f, generated shown %.1f ms",
             static_cast<unsigned long long>(row.id), static_cast<double>(row.dt_ns) / 1e6,
             static_cast<double>(row.interval_ns) / 1e6, static_cast<double>(row.acquire_ns) / 1e6,
             static_cast<double>(row.move_m), static_cast<double>(row.turn_deg), static_cast<double>(row.back),
             rel(row.real_at_ns), rel(row.gen_at_ns));
}

}  // namespace game_fg
