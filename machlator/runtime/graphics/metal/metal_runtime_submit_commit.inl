// metal_runtime.cpp, part: presentDrawable:, commit and present pacing.
// presentDrawable:, low_latency, commit (R1 step 2.4), game_fg_pacing, fg_pacer, in_flight,
// present_after_commit and the per-present log.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

void cb_present_drawable(MlrMTLCommandBuffer* cb, objc::SEL, MlrCAMetalDrawable* drw) {
    if (static std::atomic<int> s_n{0}; s_n.fetch_add(1, std::memory_order_relaxed) < 6) {
        MLR_LOGI(kTag, "presentDrawable: #%d cb %p drawable %p thread %d", s_n.load(std::memory_order_relaxed),
                 static_cast<void*>(cb), static_cast<void*>(drw), static_cast<int>(gettid()));
    }
    if (!cb || !drw) return;
    objc::autorelease_frame_presented();  // this thread's frame pool (if an engine module switched them on) is renewed
    ExclusiveRec lock(g_vk_cmd_mtx, kExPresentDrawable);  // the drawable's acquire semaphore and swapchain image state
    if (MlrCAMetalDrawable* old = cb->pending_present; old && old != drw) {
        // One present per command buffer: the earlier drawable is not shown, its image returns when it is released. The
        // semaphore this command buffer took for it is not waited on either (its copy is never recorded).
        g_stat_present_replaced.fetch_add(1, std::memory_order_relaxed);
        if (old->composite && old->acquire_taken && cb->acquire_sem == old->acquire_sem) {
            cb->acquire_sem = VK_NULL_HANDLE;
            old->acquire_taken = false;
        }
    }
    cb->pending_present = drw;
    cb_queue_present(cb, drw);
    MlrMTLTexture* tex = drw->texture;
    if (drw->composite) {
        // The composite copy (recorded at commit) is this drawable's only swapchain write.
        if (!drw->acquire_taken && drw->acquire_sem != VK_NULL_HANDLE) {
            if (cb->acquire_sem == VK_NULL_HANDLE) {
                cb->acquire_sem = drw->acquire_sem;
                drw->acquire_taken = true;
            } else {
                MLR_LOGW(kTag, "presentDrawable: cmdbuf %p already waits on another acquire semaphore (image %u)",
                         static_cast<void*>(cb), drw->image_index);
            }
        }
        return;
    }
    // Only take the acquire semaphore if no earlier command buffer already waited on it.
    if (tex && tex->pending_acquire_sem != VK_NULL_HANDLE) {
        if (cb->acquire_sem == VK_NULL_HANDLE) {
            cb->acquire_sem = tex->pending_acquire_sem;
            tex->pending_acquire_sem = VK_NULL_HANDLE;
        } else if (cb->acquire_sem != tex->pending_acquire_sem) {
            MLR_LOGW(kTag, "presentDrawable: cmdbuf %p already waits on another acquire semaphore (image %u)",
                     static_cast<void*>(cb), drw->image_index);
        }
    }
}
// Present of a committed command buffer, run after g_vk_cmd_mtx is released (vkQueuePresentKHR can block in the
// Android BufferQueue, and the frame pacing / statistics logging that follows reads /proc).
// The drawable's fields are copied under the lock: the completion thread may release the drawable meanwhile.
struct PendingPresent {
    bool active = false;
    uint32_t image_index = 0;
    uint64_t swap_gen = 0;
    VkSemaphore wait_sem = VK_NULL_HANDLE;  // render_done_sem: destroyed only after the present call (see below)
    uint64_t submit_seq = 0;
    // Frame generation: swapchain images with the generated frames, presented before the frame itself.
    uint32_t gen_count = 0;
    uint32_t gen_image[fg_present::kMaxGen]{};
    VkSemaphore gen_sem[fg_present::kMaxGen]{};
    // Event values the present must wait for (present gate, 0.1.242); its events are retained here and released by
    // present_after_commit or by the present thread after the hold.
    PresentGate gate;
};
void present_after_commit(const PendingPresent& pp);

// Low latency without frame generation (0.1.169; since 0.1.198 a launcher / in-game setting, set_low_latency, off by
// default - up to 0.1.197 on unless the marker file machlator_no_low_latency existed). in_flight keeps the game at most one frame ahead of the GPU, yet log 125839
// (no frame generation, GPU-bound, 45 ms per frame) had every frame committed 50 ms before it was on screen while the
// committing thread waited only 7-10 ms for the frame before: the work of frame N queued behind frame N-1 while N was
// still being recorded, so each frame started - and read its input - about a GPU frame before the GPU could begin it.
// Now the committing thread, after that wait, sleeps so that the first command buffer of the next frame reaches the
// GPU about kMarginNs before the GPU runs out of work. The delay is learned frame by frame:
// queue = (GPU finished frame N-1) - (first command buffer of frame N submitted); positive: that work waited, the next
// frame may start later; negative: the GPU sat idle, start sooner.
// 0.1.173: the queue of the FIRST command buffer is not enough. Log 154338 (0.1.172, no frame generation, CPU-bound
// under the perf trace): GPU busy 57 %, yet the delay grew to 21 ms on average (max 38) and fps fell from ~20 to
// 15-17: the game committed a small command buffer at the start of each frame, which did wait behind the frame
// before, but the bulk of the frame came much later and the GPU then idled. Now the GPU idle time between the ends
// of two frames (wall time minus GPU busy time, smoothed) is measured as well; once it exceeds kStarveNs per frame
// the delay is cut by that much instead of being raised: the delay can only stay where the GPU never runs dry.
namespace low_latency {
constexpr int64_t kStarveNs = 2'000'000;
constexpr int64_t kMarginNs = 3'000'000;
constexpr int64_t kMaxDelayNs = 50'000'000;
constexpr int64_t kGapNs = 250'000'000;
std::atomic<bool> g_on{false};

// The first command buffer committed after a present, keyed by that present's submission (written under g_submit_mtx
// in submission order -- under the exclusive recording lock until 2026-11-30 --, read by the committing thread of the
// next present).
std::atomic<uint64_t> g_await_after{0};
struct FirstSubmit {
    std::atomic<uint64_t> after{0};
    std::atomic<int64_t> ns{0};
};
FirstSubmit g_first[4];

// Called by every commit with its submission number (cb_number_locked), in submission order.
void note_commit(uint64_t seq, int64_t submit_ns, bool presents) MLR_REQUIRES(g_submit_mtx) {
    if (presents) {
        g_await_after.store(seq, std::memory_order_relaxed);
        return;
    }
    uint64_t after = g_await_after.load(std::memory_order_relaxed);
    if (after == 0 || !g_await_after.compare_exchange_strong(after, 0, std::memory_order_relaxed)) return;
    FirstSubmit& f = g_first[after % 4];
    f.ns.store(submit_ns, std::memory_order_relaxed);
    f.after.store(after, std::memory_order_release);
}

std::mutex g_mtx;
int64_t g_delay_ns MLR_GUARDED_BY(g_mtx) = 0;
int64_t g_last_ns MLR_GUARDED_BY(g_mtx) = 0;
// GPU idle per frame: the previous frame's GPU end and the busy counter at that call, and the smoothed idle time.
int64_t g_done_last MLR_GUARDED_BY(g_mtx) = 0, g_busy_last MLR_GUARDED_BY(g_mtx) = 0;
int64_t g_starve_ema MLR_GUARDED_BY(g_mtx) = 0;
// Statistics for the "Present" log line.
uint64_t g_frames MLR_GUARDED_BY(g_mtx) = 0, g_measured MLR_GUARDED_BY(g_mtx) = 0, g_idle MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_starved MLR_GUARDED_BY(g_mtx) = 0;
double g_sleep_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_sleep_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_queue_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_idle_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_starve_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0;

// How long the committing thread of an ordinary present should sleep before the game starts its next frame.
// `prev_present_seq`: the submission of the frame before (already finished on the GPU when this is called).
int64_t frame_start_delay(uint64_t prev_present_seq) {
    if (!g_on.load(std::memory_order_relaxed)) return 0;
    const int64_t now = mono_now_ns();
    int64_t first = 0;
    if (prev_present_seq != 0) {
        const FirstSubmit& f = g_first[prev_present_seq % 4];
        if (f.after.load(std::memory_order_acquire) == prev_present_seq) first = f.ns.load(std::memory_order_relaxed);
    }
    const int64_t done_prev = prev_present_seq ? gpu_done_ns(prev_present_seq) : 0;
    const int64_t busy = static_cast<int64_t>(g_stat_gpu_busy_ns.load(std::memory_order_relaxed));
    std::lock_guard lk(g_mtx);
    if (g_last_ns == 0 || now - g_last_ns > kGapNs) {  // first frame, loading, background: start from no delay
        g_last_ns = now;
        g_delay_ns = 0;
        g_done_last = done_prev;
        g_busy_last = busy;
        g_starve_ema = 0;
        return 0;
    }
    g_last_ns = now;
    ++g_frames;
    if (done_prev != 0 && g_done_last != 0 && done_prev > g_done_last) {
        // Between the GPU ends of two frames: whatever of that span the GPU was not busy, it waited for us.
        const int64_t idle = std::max<int64_t>(0, (done_prev - g_done_last) - (busy - g_busy_last));
        g_starve_ema = (3 * g_starve_ema + idle) / 4;
        g_starve_sum_ms += static_cast<double>(idle) / 1e6;
    }
    if (done_prev != 0) {
        g_done_last = done_prev;
        g_busy_last = busy;
    }
    if (g_starve_ema > kStarveNs) {
        // The GPU runs dry: the frame is limited by the CPU (or by this delay). Start sooner.
        g_delay_ns = std::max<int64_t>(0, g_delay_ns - g_starve_ema);
        ++g_starved;
    } else if (first != 0 && done_prev != 0) {
        const int64_t queue = done_prev - first;
        g_delay_ns = std::clamp<int64_t>(g_delay_ns + (queue - kMarginNs) / 2, 0, kMaxDelayNs);
        ++g_measured;
        g_queue_sum_ms += static_cast<double>(std::max<int64_t>(queue, 0)) / 1e6;
        if (queue < 0) {
            ++g_idle;
            g_idle_sum_ms += static_cast<double>(-queue) / 1e6;
        }
    }
    const double ms = static_cast<double>(g_delay_ns) / 1e6;
    g_sleep_sum_ms += ms;
    g_sleep_max_ms = std::max(g_sleep_max_ms, ms);
    return g_delay_ns;
}

// Appends this window's numbers to the "Present" log line and starts a new window.
std::string take_stats() {
    std::lock_guard lk(g_mtx);
    char buf[448];
    if (!g_on.load(std::memory_order_relaxed)) {
        std::snprintf(buf, sizeof(buf), " | low latency off");
    } else {
        const double n = g_frames ? static_cast<double>(g_frames) : 1.0;
        const double m = g_measured ? static_cast<double>(g_measured) : 1.0;
        std::snprintf(buf, sizeof(buf),
                      " | low latency: next frame started later by avg %.1f max %.1f ms, its first GPU work queued "
                      "behind the frame before avg %.1f ms, GPU idle waiting for it in %llu of %llu frames (avg %.1f ms); "
                      "GPU idle between frame ends avg %.1f ms, %llu of %llu frames with the GPU running dry (delay cut)",
                      g_sleep_sum_ms / n, g_sleep_max_ms, g_queue_sum_ms / m, static_cast<unsigned long long>(g_idle),
                      static_cast<unsigned long long>(g_measured), g_idle ? g_idle_sum_ms / static_cast<double>(g_idle) : 0.0,
                      g_starve_sum_ms / n, static_cast<unsigned long long>(g_starved),
                      static_cast<unsigned long long>(g_frames));
    }
    g_frames = g_measured = g_idle = g_starved = 0;
    g_sleep_sum_ms = g_sleep_max_ms = g_queue_sum_ms = g_idle_sum_ms = g_starve_sum_ms = 0.0;
    return buf;
}
}  // namespace low_latency

// --- Commit (R1 step 2.4, 2026-11-30; docs/runtime-audit.md) ----------------------------------------------------
// Until then every commit held g_vk_cmd_mtx exclusively (47.6 of the 58-132 exclusive acquisitions per frame in
// 0.1.223). Now:
//   * a commit that presents, touched the swapchain (a render pass into a swapchain image, an acquire semaphore to
//     wait on), carries generated frames, runs while the frame probe records its frame, or runs in legacy lock mode
//     still holds g_vk_cmd_mtx exclusively: it records the present's swapchain work (composite, frame generation,
//     layout barrier, flash probe), which reads and sets state that only exclusive sections touch;
//   * every other commit holds only its own command buffer in recording mode (RecGuard: g_vk_cmd_mtx shared + the
//     buffer's rec_mtx) and ends its recording there, in parallel with other threads' recording and commits.
// Both then take g_submit_mtx (SubmitLock) for everything whose order matters: the submission number, the event-order
// check, the low-latency and frame-probe bookkeeping, the init batch flush, trace / GPU timing, the vkQueueSubmit calls
// (prior chunks, then the buffer) and the hand-over to the completion thread, so submission number order == queue
// order == completion order. The exclusive path takes g_submit_mtx right away (as before, the number is assigned
// first); the recording-mode path ends its recording before it, so other commits wait only for submissions.
// The reaping of finished command buffers and released resources runs after every lock is dropped (M4; inside the
// exclusive section in legacy lock mode, as up to then).
bool commit_needs_exclusive(const MlrMTLCommandBuffer* cb, const fg_present::Frame& fg_frame) {
    return legacy_recording_lock() || cb->pending_present != nullptr || cb->swap_passes > 0 ||
           cb->swapchain_transitioned || cb->acquire_sem != VK_NULL_HANDLE || fg_frame.count > 0 ||
           frame_probe::active();
}
void cb_commit_locked(MlrMTLCommandBuffer* cb, PendingPresent& pp, fg_present::Frame& fg_frame,
                      const RecOrExclusive& lock) MLR_REQUIRES_SHARED(g_vk_cmd_mtx);

void cb_commit(MlrMTLCommandBuffer* cb, objc::SEL) {
    if (!cb || !g_vk || cb->committed.exchange(true, std::memory_order_acq_rel)) return;
    cb->commit_call_ns = mono_now_ns();
    cb->status.store(2, std::memory_order_release);  // MTLCommandBufferStatusCommitted, also while it is held below
    // Behind a buffer the game enqueued earlier and has not committed yet: submitted when that one is (enqueue_order).
    if (!enqueue_order::hold(cb)) cb_commit_now(cb);
    enqueue_order::release_ready();
}

// The commit itself, for a buffer whose turn it is. Runs on the thread that called -commit, or, for a buffer that
// was held, on the thread that committed the buffer it waited for.
void cb_commit_now(MlrMTLCommandBuffer* cb) {
    cb->commit_tid = static_cast<int32_t>(gettid());
    machlator::darwin::placement::note_commit();
    cb->lock_wait_at_commit_ns = stage0::rec_lock_wait_ns();
    cb->presents = cb->pending_present != nullptr;
    PendingPresent pp;
    // Frame generation: what the engine plans for this frame and a swapchain image per generated frame. Before the
    // recording lock, because the wait for an image can take a display refresh.
    fg_present::Frame fg_frame;
    fg_present::plan(cb, fg_frame);
    cb->commit_unlocked_ns = mono_now_ns();
    const bool legacy = legacy_recording_lock();
    const bool exclusive = legacy || commit_needs_exclusive(cb, fg_frame);
    hot_add(exclusive ? kHotCommitExclusive : kHotCommitShared);
    {
        RecOrExclusive lock(cb, exclusive, kExCommit);
        cb_commit_locked(cb, pp, fg_frame, lock);
        if (legacy) {  // MetalDebugOptions::legacy_recording_lock: inside the exclusive section, as up to 2026-11-30
            reap_completed_cmds();
            reap_released_resources();
        }
    }
    // The command buffer has its submission number (g_last_submitted_seq >= it): its args ring chunks may now get
    // their retire tickets fixed (R3).
    args_release_refs(cb);
    if (!legacy) {
        reap_completed_cmds();
        reap_released_resources();
    }
    if (pp.active) present_after_commit(pp);
}

// Submission number and the bookkeeping that must follow submission order (first part of the g_submit_mtx section).
void cb_number_locked(MlrMTLCommandBuffer* cb) MLR_REQUIRES(g_submit_mtx) {
    cb->submit_seq = ++g_next_submit_seq;
    g_last_submitted_seq.store(cb->submit_seq, std::memory_order_release);
    g_open_cbs.close(cb->open);  // g_last_submitted_seq covers it now
    enqueue_order::on_commit(cb);
    ev_order::on_commit(cb, cb->submit_seq);
    cb->submit_ns = mono_now_ns();
    host_read_on_commit(cb);  // its copies for the CPU now carry this number (getBytes: waits for it)
    low_latency::note_commit(cb->submit_seq, cb->submit_ns, cb->pending_present != nullptr);
    frame_probe::on_commit(cb);
    tex_dump::on_commit(cb);
    diag_watch::on_commit(cb);
    if (cb->cube_traced.exchange(false, std::memory_order_relaxed) && cube_trace::take_line()) {
        MLR_LOGI(kTag, "CubeTrace commit cb=%p as #%llu (frame %llu)", static_cast<void*>(cb),
                 static_cast<unsigned long long>(cb->submit_seq),
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)));
    }
    staging_check::on_commit(cb);
    cb->status.store(2, std::memory_order_release);  // MTLCommandBufferStatusCommitted
}

void cb_submit_locked(MlrMTLCommandBuffer* cb, PendingPresent& pp, fg_present::Frame& fg_frame)
    MLR_REQUIRES(g_submit_mtx);
void cb_record_present_locked(MlrMTLCommandBuffer* cb, fg_present::Frame& fg_frame) MLR_REQUIRES(g_vk_cmd_mtx);

void cb_commit_locked(MlrMTLCommandBuffer* cb, PendingPresent& pp, fg_present::Frame& fg_frame,
                      const RecOrExclusive& lock) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    if (!lock.exclusive()) {
        // Recording mode: only this command buffer (commit_needs_exclusive said it has no swapchain work).
        if (cb->cmd != VK_NULL_HANDLE) {
            flush_compute_writes_locked(cb);  // later command buffers see the last dispatches
            cb_host_barrier_locked(cb);       // and the host everything this command buffer wrote
            vkEndCommandBuffer(cb->cmd);
        }
        SubmitLock order;
        cb_number_locked(cb);
        if (cb->cmd == VK_NULL_HANDLE) {
            cb_drop_unsubmitted(cb);  // a pool whose command buffer could not be allocated, its fence
            enqueue_completion(cb, VK_NULL_HANDLE, /*failed=*/true);
            return;
        }
        cb_submit_locked(cb, pp, fg_frame);
        return;
    }
    HeldExclusively ex(lock);
    SubmitLock order;
    cb_number_locked(cb);
    if (cb->cmd == VK_NULL_HANDLE) {
        // plan() acquired nothing for a command buffer without cmd; its own acquire semaphore, pool and fence go here.
        cb_drop_unsubmitted(cb);
        enqueue_completion(cb, VK_NULL_HANDLE, /*failed=*/true);
        return;
    }
    flush_compute_writes_locked(cb);  // later command buffers see the last dispatches
    cb_record_present_locked(cb, fg_frame);
    cb_host_barrier_locked(cb);  // the host sees everything this command buffer wrote
    vkEndCommandBuffer(cb->cmd);
    cb_submit_locked(cb, pp, fg_frame);
}

// The present's swapchain work at the end of a presenting command buffer (exclusive commits only).
void cb_record_present_locked(MlrMTLCommandBuffer* cb, fg_present::Frame& fg_frame) MLR_REQUIRES(g_vk_cmd_mtx) {
    const char* present_sync = "none";
    if (cb->pending_present && cb->pending_present->composite) {
        // Generated frames first (they lie before this frame in time), then the frame itself.
        fg_present::record(cb, cb->pending_present, fg_frame);
        record_drawable_composite(cb, cb->pending_present);
        cb->swapchain_transitioned = true;
        present_sync = fg_frame.count ? "composite copy + generated frames" : "composite copy";
    } else if (cb->pending_present && cb->pending_present->texture &&
        !cb->swapchain_transitioned &&
        cb->pending_present->texture->vk_img.image != VK_NULL_HANDLE) {
        MlrMTLTexture* ptex = cb->pending_present->texture;
        VkImageMemoryBarrier bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        bar.image = ptex->vk_img.image;
        bar.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        bar.dstAccessMask = 0;
        VkPipelineStageFlags src_stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        if (ptex->vk_img.current_layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
            // Rendered by an earlier command buffer: keep the contents (no UNDEFINED transition) and
            // make this submission's semaphore signal wait for those color writes.
            bar.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            bar.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            src_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            present_sync = "cross-cmdbuf";
        } else {
            // Nothing ever rendered into this drawable: only a layout transition is needed.
            bar.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            bar.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
            bar.srcAccessMask = 0;
            present_sync = "undefined->present (drawable never rendered)";
            ptex->vk_img.current_layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        }
        vkCmdPipelineBarrier(cb->cmd, src_stage, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0, 0, nullptr, 0, nullptr, 1, &bar);
        cb->swapchain_transitioned = true;
    } else if (cb->pending_present) {
        present_sync = "same-cmdbuf render pass";
    }
    if (cb->pending_present || cb->swap_passes > 0) {
        static std::atomic<uint32_t> s_commit_logs{0};
        if (s_commit_logs.fetch_add(1, std::memory_order_relaxed) < 12) {
            MLR_LOGI(kTag, "Commit cmdbuf=%p swap_passes=%u present=%d image=%d acquire_wait=%d sync=%s",
                     static_cast<void*>(cb), cb->swap_passes, cb->pending_present ? 1 : 0,
                     cb->pending_present ? static_cast<int>(cb->pending_present->image_index) : -1,
                     cb->acquire_sem != VK_NULL_HANDLE ? 1 : 0, present_sync);
        }
    }
    if (cb->pending_present) flash_probe::record_locked(cb, present_sync);
}

// The rest of the g_submit_mtx section of a commit whose recording has ended (vkEndCommandBuffer done).
void cb_submit_locked(MlrMTLCommandBuffer* cb, PendingPresent& pp, fg_present::Frame& fg_frame)
    MLR_REQUIRES(g_submit_mtx) {
    {
        std::lock_guard init_lock(g_init_mtx);
        flush_init_locked(cb->submit_seq);  // texture init/uploads recorded since the last commit go first in queue order
    }
    // The buffer's earlier chunks, pool and parallel sub-encoders (recording of `cb` has ended: nothing adds to them).
    CmdOwnedHandles owned = take_cmd_handles(cb);
    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    bool acquire_pending = (cb->acquire_sem != VK_NULL_HANDLE);
    trace_submit(cb, g_present_count.load(std::memory_order_relaxed));
    gpu_timing_note_submit(cb->submit_seq);
    // The semaphores the main submission signals, taken before the queue lock (R6: from the free list when it has one).
    // Those a failed chunk submission leaves unused were never signalled and go back to the list below.
    VkSemaphore new_done = VK_NULL_HANDLE;
    VkSemaphore new_gen[fg_present::kMaxGen]{};
    if (cb->pending_present && cb->render_done_sem == VK_NULL_HANDLE) new_done = acquire_semaphore(g_vk->device());
    for (uint32_t g = 0; g < fg_frame.count; ++g) new_gen[g] = acquire_semaphore(g_vk->device());
    VkResult sub_res = VK_SUCCESS;
    const int64_t qlock_t0 = mono_now_ns();
    std::unique_lock qlock(g_vk->queue_mutex());  // the submits below; released before the failure handling
    if (const uint64_t qw = static_cast<uint64_t>(mono_now_ns() - qlock_t0); qw > 50'000) {
        g_stat_qlock_waits.fetch_add(1, std::memory_order_relaxed);
        g_stat_qlock_wait_ns.fetch_add(qw, std::memory_order_relaxed);
        uint64_t mx = g_stat_qlock_wait_max_ns.load(std::memory_order_relaxed);
        while (qw > mx && !g_stat_qlock_wait_max_ns.compare_exchange_weak(mx, qw, std::memory_order_relaxed)) {
        }
    }
    if (!owned.prior_cmds.empty()) {
        for (VkCommandBuffer pcmd : owned.prior_cmds) {
            VkSubmitInfo psi{VK_STRUCTURE_TYPE_SUBMIT_INFO};
            if (acquire_pending) {
                psi.waitSemaphoreCount = 1;
                psi.pWaitSemaphores = &cb->acquire_sem;
                psi.pWaitDstStageMask = &wait_stage;
                acquire_pending = false;
            }
            psi.commandBufferCount = 1;
            psi.pCommandBuffers = &pcmd;
            sub_res = vkQueueSubmit(g_vk->graphics_queue(), 1, &psi, VK_NULL_HANDLE);
            if (sub_res != VK_SUCCESS) break;
        }
    }
    if (sub_res == VK_SUCCESS) {
        // Waits: this frame's swapchain image (unless an earlier chunk already waited) and the images of the
        // generated frames; signals: one semaphore per present (a present consumes the one it waits on).
        VkSemaphore wait_sems[1 + fg_present::kMaxGen];
        VkPipelineStageFlags wait_stages[1 + fg_present::kMaxGen];
        uint32_t n_wait = 0;
        if (acquire_pending) {
            wait_sems[n_wait] = cb->acquire_sem;
            wait_stages[n_wait++] = wait_stage;
        }
        VkSemaphore signal_sems[1 + fg_present::kMaxGen];
        uint32_t n_signal = 0;
        VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cb->cmd;
        if (cb->pending_present) {
            if (cb->render_done_sem == VK_NULL_HANDLE) {
                cb->render_done_sem = new_done;
                new_done = VK_NULL_HANDLE;
            }
            signal_sems[n_signal++] = cb->render_done_sem;
        }
        for (uint32_t g = 0; g < fg_frame.count; ++g) {
            wait_sems[n_wait] = fg_frame.acquire_sem[g];
            wait_stages[n_wait++] = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            fg_frame.done_sem[g] = new_gen[g];
            new_gen[g] = VK_NULL_HANDLE;
            signal_sems[n_signal++] = fg_frame.done_sem[g];
        }
        si.waitSemaphoreCount = n_wait;
        si.pWaitSemaphores = n_wait ? wait_sems : nullptr;
        si.pWaitDstStageMask = n_wait ? wait_stages : nullptr;
        si.signalSemaphoreCount = n_signal;
        si.pSignalSemaphores = n_signal ? signal_sems : nullptr;
        sub_res = vkQueueSubmit(g_vk->graphics_queue(), 1, &si, cb->fence);
    }
    qlock.unlock();
    cb->queued_ns = mono_now_ns();
    {
        std::vector<VkSemaphore> unused;  // never signalled: reusable
        if (new_done != VK_NULL_HANDLE) unused.push_back(new_done);
        for (uint32_t g = 0; g < fg_frame.count; ++g) {
            if (new_gen[g] != VK_NULL_HANDLE) unused.push_back(new_gen[g]);
        }
        if (!unused.empty()) recycle_semaphores(g_vk->device(), unused);
    }
    if (sub_res != VK_SUCCESS) {
        g_submit_failed.store(true, std::memory_order_release);  // before enqueue_completion below (R6)
        static std::atomic<uint64_t> s_submit_fail{0};
        uint64_t nfail = s_submit_fail.fetch_add(1, std::memory_order_relaxed) + 1;
        if (nfail == 1) {
            MLR_LOGE(kTag, "vkQueueSubmit failed: %d%s at frame %llu (pipelines created=%llu). A GPU fault in an "
                     "EARLIER submission is the usual cause; nothing will render from here on.",
                     static_cast<int>(sub_res), sub_res == VK_ERROR_DEVICE_LOST ? " (DEVICE_LOST)" : "",
                     static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_pipelines_created.load(std::memory_order_relaxed)));
            dump_recent_submits();
            dump_breadcrumbs();
            if (sub_res == VK_ERROR_DEVICE_LOST && g_vk) {
                g_gpu_device_lost.store(true, std::memory_order_relaxed);
                const std::vector<uint64_t> fault_addrs = g_vk->log_device_fault();
                std::vector<uint64_t> wild;
                for (uint64_t a : fault_addrs) {
                    if (!describe_fault_address(a) && a >= 0x100000) wild.push_back(a);
                }
                scan_buffers_for_fault_pointers(std::move(wild));
                // A lost device never recovers here, and the Adreno driver crashes (SIGSEGV inside
                // vulkan.adreno.so) a few seconds later when the game keeps using it. End the run cleanly
                // instead: the log is complete. What the next launch changes depends on the dump above
                // (g_fault_blame_strikes): a shader blamed often enough runs as a stub, otherwise nothing changes.
                if (g_fault_blame_strikes >= kGpuFaultStrikes) {
                    MLR_LOGE(kTag, "GPU device lost: ending the run now (exit code 75). Start the game again; the "
                             "shader blamed above runs as a stub from the next launch.");
                } else if (g_fault_blame_strikes != 0) {
                    MLR_LOGE(kTag, "GPU device lost: ending the run now (exit code 75). The shader blamed above still "
                             "runs for real on the next launch (strike %u of %u); the same crash may come again.",
                             g_fault_blame_strikes, kGpuFaultStrikes);
                } else {
                    MLR_LOGE(kTag, "GPU device lost: ending the run now (exit code 75). No shader was blamed, so the "
                             "next launch runs the same way and the same crash may come again.");
                }
                // Without breadcrumbs nothing above names the faulting unit. Up to 0.2.22 the runtime left a marker
                // file that made the next run forensic; since the 2026-12-08 clean-up that is the Debug switch only.
                if (!g_bc_forensic) {
                    MLR_LOGW(kTag, "To find the faulting pass or dispatch: launcher Debug -> \"GPU breadcrumbs\", then "
                             "repeat the same steps");
                }
                flush_log();
                const int log_fd = get_log_file_fd();
                if (log_fd >= 0) ::fsync(log_fd);
                // Keep the pipelines compiled in this run (vkGetPipelineCacheData is host-side and still valid on
                // a lost device). Done after the log fsync: a driver crash here must not cost the log.
                bool idle = false;
                if (!g_debug_opts.pipeline_cache_path.empty() && g_cache_save_busy.compare_exchange_strong(idle, true)) {
                    save_pipeline_cache_and_list(g_debug_opts.pipeline_cache_path);
                    flush_log();
                    if (log_fd >= 0) ::fsync(log_fd);
                }
                // _exit skips the atexit handlers: KEEP AWAKE (KGSL_PROP_PWRCTRL = 0) outlives the process otherwise.
                vk::restore_gpu_power_signal_safe();
                _exit(75);
            }
        } else if ((nfail & (nfail - 1)) == 0) {
            MLR_LOGW(kTag, "vkQueueSubmit failed: %d (x%llu)", static_cast<int>(sub_res),
                     static_cast<unsigned long long>(nfail));
        }
    }
    if (cb->pending_present) {
        pp.active = true;
        cb->pending_present->shown = true;
        pp.image_index = cb->pending_present->image_index;
        pp.swap_gen = cb->pending_present->swap_gen;
        pp.wait_sem = cb->render_done_sem;
        pp.submit_seq = cb->submit_seq;
        {
            // The command buffer still keeps its events alive here (CbSyncInfo::keep, until it completed); the gate
            // takes its own references, because the values may come after the completion.
            std::lock_guard lock(g_cbsync_mtx);
            auto it = g_cbsync.find(cb);
            if (it != g_cbsync.end()) pp.gate = it->second.gate;
        }
        present_gate::retain(pp.gate);
        // A failed submit signals nothing: its generated frames are not presented (the device is lost anyway).
        if (sub_res == VK_SUCCESS) {
            pp.gen_count = fg_frame.count;
            for (uint32_t g = 0; g < fg_frame.count; ++g) {
                pp.gen_image[g] = fg_frame.image_index[g];
                pp.gen_sem[g] = fg_frame.done_sem[g];
            }
        }
    }
    for (uint32_t g = 0; g < fg_frame.count; ++g) {
        // The acquire semaphores of the generated frames go with this submission; their render-done semaphores
        // are retired after their presents (present_after_commit), or here when nothing will present them.
        RetiredCmdBatch sems;
        sems.acquire_sem = fg_frame.acquire_sem[g];
        sems.acquire_reusable = sub_res == VK_SUCCESS;  // waited on by this submission (R6)
        if (pp.gen_count == 0) sems.render_done_sem = fg_frame.done_sem[g];
        sems.seq = cb->submit_seq;
        retire_cmd_batch(std::move(sems));
    }
    // A failed submit never signals the fence: complete the command buffer without waiting on it.
    enqueue_completion(cb, sub_res == VK_SUCCESS ? cb->fence : VK_NULL_HANDLE, sub_res != VK_SUCCESS);
    RetiredCmdBatch retired;
    retired.cmd = cb->cmd;
    retired.acquire_sem = cb->acquire_sem;
    retired.acquire_reusable = sub_res == VK_SUCCESS;  // waited on by this submission or its first chunk (R6)
    // The present's wait semaphore is retired by present_after_commit once vkQueuePresentKHR was called: the fence
    // can signal (and reap_completed_cmds run on another thread) before that.
    retired.render_done_sem = pp.active ? VK_NULL_HANDLE : cb->render_done_sem;
    retired.fence = cb->fence;
    retired.seq = cb->submit_seq;
    retired.rps = std::move(owned.rps);
    retired.fbs = std::move(owned.fbs);
    retired.pool = owned.pool;
    retired.prior_cmds = std::move(owned.prior_cmds);
    retired.secondaries = std::move(owned.secondaries);
    cb->cmd = VK_NULL_HANDLE;
    cb->pool = VK_NULL_HANDLE;  // owned by the retired batch now
    cb->acquire_sem = VK_NULL_HANDLE;
    cb->render_done_sem = VK_NULL_HANDLE;
    cb->fence = VK_NULL_HANDLE;
    retire_cmd_batch(std::move(retired));
}

// One vkQueuePresentKHR: swapchain image `image_index` (acquired from swapchain generation `swap_gen`) after
// `wait_sem`, which is then retired with submission `submit_seq`. No lock held by the caller.
//
// `gpu_done`: submission `submit_seq` is known to have completed, so the present waits on no semaphore. On Turnip a
// present with wait semaphores makes the driver submit once more and export a sync fd for the compositor
// (vk_common_QueueSignalReleaseImageANDROID in Mesa's vk_android.c); without any it returns at once with fence -1.
// The pacer of the game's frame generation measured 8-11 ms on average inside that call (0.1.155, log 005644) with
// the GPU work of the frame already finished, all of it holding the queue lock. The semaphore, signalled and never
// waited, is still retired: it is destroyed (never reused) once the submission completed.
bool present_image_now(uint32_t image_index, uint64_t swap_gen, VkSemaphore wait_sem, uint64_t submit_seq,
                       bool gpu_done = false) {
    bool ok = false;
    bool waited = false;  // the present itself waits on wait_sem
    {
        std::lock_guard slock(g_swapchain_op_mtx);  // against an acquire on another thread (frame generation)
        std::lock_guard qlock(g_vk->queue_mutex());
        if (swap_gen == g_swapchain_gen.load(std::memory_order_relaxed)) {
            waited = !gpu_done && wait_sem != VK_NULL_HANDLE;
            ok = g_vk->present(image_index, gpu_done ? VK_NULL_HANDLE : wait_sem);
        } else {
            static std::atomic<uint32_t> s_stale{0};
            if (s_stale.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW(kTag, "Present skipped: drawable image %u was acquired from a swapchain replaced since",
                         image_index);
            }
        }
    }
    if (wait_sem != VK_NULL_HANDLE) {
        RetiredCmdBatch sem_only;
        sem_only.render_done_sem = wait_sem;
        sem_only.seq = submit_seq;
        if (waited) {
            // The present waits on it (no gpu_done: LSFG, or the GPU wait timed out). Its own submission's fence can
            // signal before that wait has run (VUID-vkDestroySemaphore-semaphore-01137; on Turnip the present is a queue
            // submission of its own, vk_common_QueueSignalReleaseImageANDROID), so the semaphore lives until the first
            // submission numbered after this present - one taken after the call returned, so it is queued behind it.
            // g_last_submitted_seq is read without g_submit_mtx (lock order); one number of margin covers a commit that
            // took its number just before this read. With no later submission it is destroyed at exit only.
            const uint64_t next = g_last_submitted_seq.load(std::memory_order_acquire) + 2;
            sem_only.seq = std::max(submit_seq, next);
        }
        // Destroyed, never reused (R6 recycles acquire semaphores only): without VK_EXT_swapchain_maintenance1 nothing
        // in the API says when a present's wait on it has finished (a later submission's fence does not cover a
        // present), and the common present waits on none (gpu_done), so it stays signalled.
        LegacyExclusive legacy(kExPresentRetire);  // g_cmd_book_mtx is enough since 2026-11-30
        retire_cmd_batch(std::move(sem_only));
    }
    return ok;
}

// Pacing of the game's own frame generation (game_fg above). Every present goes through the pacer thread, which
// first waits (no lock held) until the GPU finished the presenting command buffer, then until half a game frame period
// has passed since the previous present went out, and only then calls vkQueuePresentKHR. The slot counts from the
// previous present's real time rather than from the commit: Turnip's vkQueuePresentKHR waits for the GPU (holding
// the queue lock meanwhile), so a frame the GPU finished late used to leave late and its pair partner on time, and
// the two then reached the display close together (0.1.154: pacer up to 33 ms behind, 3-6% of the intervals under a
// quarter of the frame period). A present does not wait when two more queued frames are finished on the GPU too:
// then the pacer is behind (the measured period is too long), and waiting would only add latency. Since the frame is finished by then, the present
// waits on no semaphore (present_image_now, gpu_done): with one, Turnip's present itself took 8-11 ms (0.1.155).
// The runtime's own frame generation at present (FSR 3.1 / LSFG) is paced the same way since 2026-12-10 (own_step_ns):
// until then its generated frame went out at the commit and the real one half a period after the commit, whenever the
// GPU finished them. With the GPU as the bottleneck both were ready late and reached the display together (Palworld
// 0.2.69, log 235401, game frame 47 ms at 120 Hz: of 162 intervals 56 were one refresh, 67 four or more, 13 three).
namespace game_fg_pacing {

constexpr int64_t kGpuWaitMaxNs = 100'000'000;  // a GPU that takes longer (device lost, loading) is not waited for

std::mutex g_mtx;
int64_t g_last_present_ns MLR_GUARDED_BY(g_mtx) = 0;  // when the previous game-fg present went out
// Statistics for the "Game frame generation pacing" line, filled by the pacer thread.
int64_t g_win_start_ns MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_presents MLR_GUARDED_BY(g_mtx) = 0, g_intervals MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_bunched MLR_GUARDED_BY(g_mtx) = 0, g_backlog MLR_GUARDED_BY(g_mtx) = 0, g_slot_waits MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_gpu_timeouts MLR_GUARDED_BY(g_mtx) = 0;
double g_interval_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_interval_min_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_interval_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_gpu_wait_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_gpu_wait_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_slot_wait_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_slot_wait_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_call_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_call_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_latency_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_latency_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
int64_t g_step_ns MLR_GUARDED_BY(g_mtx) = 0;
std::atomic<int64_t> g_own_period_ns{0};  // the game frame period of the last frame with our own generated frames

// The time between the presents of a game frame of `period_ns` shown as `parts` frames: whole display refreshes, the
// game frame counted in refreshes first, with hysteresis (why: game_fg::present_step_ns). The rest of the period falls
// before the next game frame's first present, which goes out when it is ready. Presenting thread only.
int64_t own_step_ns(double period_ns, uint32_t parts) {
    static int s_refreshes = 0;
    static int64_t s_vsync = 0;
    if (period_ns <= 0.0) {
        s_refreshes = 0;
        return 0;  // not measured yet: the frames go out as they are ready
    }
    const int64_t vsync = framegen::display_period_ns();
    if (vsync < 2'000'000 || vsync > 42'000'000) return static_cast<int64_t>(period_ns / static_cast<double>(parts));
    const double x = period_ns / static_cast<double>(vsync);
    if (s_refreshes <= 0 || s_vsync != vsync || std::fabs(x - static_cast<double>(s_refreshes)) > 0.75) {
        s_refreshes = std::max(1, static_cast<int>(std::lround(x)));
        s_vsync = vsync;
    }
    return static_cast<int64_t>(std::max(1, s_refreshes / static_cast<int>(parts))) * vsync;
}

// Blocks until submission `seq` completed on the GPU or `max_ns` passed. Returns false on the timeout.
bool wait_gpu(uint64_t seq, int64_t max_ns) {
    if (g_completed_seq.load(std::memory_order_acquire) >= seq) return true;
    std::unique_lock lock(g_cq_mtx);
    return g_done_cv.wait_for(lock, std::chrono::nanoseconds(max_ns),
                              [seq] { return g_completed_seq.load(std::memory_order_acquire) >= seq; });
}

uint64_t g_shortened MLR_GUARDED_BY(g_mtx) = 0;
// Intervals split by the present that ends them (generated / real frame of the pair), and how many of all intervals
// lie outside 0.6-1.4 steps: the evenness the eye sees while the camera turns.
double g_iv_sum_ms[2] MLR_GUARDED_BY(g_mtx) = {0.0, 0.0}, g_iv_min_ms[2] MLR_GUARDED_BY(g_mtx) = {0.0, 0.0};
double g_iv_max_ms[2] MLR_GUARDED_BY(g_mtx) = {0.0, 0.0};
uint64_t g_iv_n[2] MLR_GUARDED_BY(g_mtx) = {0, 0};
uint64_t g_uneven MLR_GUARDED_BY(g_mtx) = 0;

// When a present whose frame was ready at `ready` may go out: `step` after the previous one, or at once.
// `shortened`: the step was cut to catch up (counted for the log).
int64_t slot(int64_t ready, int64_t step, bool backlog, bool shortened, int64_t nominal) {
    std::lock_guard lk(g_mtx);
    g_step_ns = nominal;  // the frame's step (not the shortened or 3/4 hold): what the interval statistics compare with
    if (backlog) ++g_backlog;
    if (shortened) ++g_shortened;
    if (backlog || step <= 0 || g_last_present_ns == 0 || ready - g_last_present_ns > game_fg::kActiveWindowNs) {
        return ready;
    }
    return std::max(ready, g_last_present_ns + step);
}

// One paced present: committed at `commit`, GPU done after `gpu_ns` of waiting, slot waited `slot_ns`, the present
// call made at `at` took `call_ns`. own: of the runtime's own frame generation, not the game's.
void note_present(int64_t commit, int64_t gpu_ns, bool gpu_timeout, int64_t slot_ns, int64_t at, int64_t call_ns,
                  bool gen, bool own) {
    std::lock_guard lk(g_mtx);
    if (g_win_start_ns == 0) g_win_start_ns = at;
    ++g_presents;
    if (gpu_timeout) ++g_gpu_timeouts;
    if (slot_ns > 0) ++g_slot_waits;
    auto acc = [](double& sum, double& mx, int64_t ns) {
        const double ms = static_cast<double>(ns) / 1e6;
        sum += ms;
        mx = std::max(mx, ms);
    };
    acc(g_gpu_wait_sum_ms, g_gpu_wait_max_ms, gpu_ns);
    acc(g_slot_wait_sum_ms, g_slot_wait_max_ms, slot_ns);
    acc(g_call_sum_ms, g_call_max_ms, call_ns);
    acc(g_latency_sum_ms, g_latency_max_ms, at + call_ns - commit);
    if (g_last_present_ns != 0 && at - g_last_present_ns < game_fg::kActiveWindowNs) {
        const double ms = static_cast<double>(at - g_last_present_ns) / 1e6;
        g_interval_sum_ms += ms;
        g_interval_min_ms = g_intervals ? std::min(g_interval_min_ms, ms) : ms;
        g_interval_max_ms = std::max(g_interval_max_ms, ms);
        ++g_intervals;
        // Two presents closer than half a step reach the display on consecutive refreshes: what pacing is against.
        if (g_step_ns > 0 && at - g_last_present_ns < g_step_ns / 2) ++g_bunched;
        const int k = gen ? 0 : 1;
        g_iv_sum_ms[k] += ms;
        g_iv_min_ms[k] = g_iv_n[k] ? std::min(g_iv_min_ms[k], ms) : ms;
        g_iv_max_ms[k] = std::max(g_iv_max_ms[k], ms);
        ++g_iv_n[k];
        const double step_ms = static_cast<double>(g_step_ns) / 1e6;
        if (step_ms > 0.0 && (ms < 0.6 * step_ms || ms > 1.4 * step_ms)) ++g_uneven;
    }
    g_last_present_ns = at;
    if (at - g_win_start_ns < 10'000'000'000LL) return;
    const double win_s = static_cast<double>(at - g_win_start_ns) / 1e9;
    const double n = static_cast<double>(std::max<uint64_t>(1, g_presents));
    const int64_t dt_n = game_fg::g_dt_count.exchange(0, std::memory_order_relaxed);
    const int64_t dt_sum = game_fg::g_dt_sum_ns.exchange(0, std::memory_order_relaxed);
    const double dt_avg_ms = dt_n > 0 ? static_cast<double>(dt_sum) / static_cast<double>(dt_n) / 1e6 : 0.0;
    const int64_t period = own ? g_own_period_ns.load(std::memory_order_relaxed) : game_fg::period_ns();
    MLR_LOGI(kTag, "%s pacing %.1fs: %llu presents (%.1f per s), game frame %.1f ms, step %.1f ms | "
             "interval avg %.1f min %.1f max %.1f ms, closer than half a step %llu | wait for the GPU avg %.1f max %.1f "
             "ms (%llu over %.0f ms), for the slot avg %.1f max %.1f ms (%llu waited) | present call avg %.2f max %.1f ms "
             "| commit to present avg %.1f max %.1f ms | step shortened to catch up %llu, sent at once (two game frames "
             "behind) %llu | before the generated frame avg %.1f min %.1f max %.1f ms, before the real one avg %.1f min "
             "%.1f max %.1f ms, outside 0.6-1.4 steps %llu of %llu | game time step avg %.1f ms | presents beyond the pair %llu, "
             "encodes without a present %llu",
             own ? "Frame generation (at present)" : "Game frame generation", win_s,
             static_cast<unsigned long long>(g_presents), static_cast<double>(g_presents) / win_s,
             static_cast<double>(period) / 1e6, static_cast<double>(g_step_ns) / 1e6,
             g_intervals ? g_interval_sum_ms / static_cast<double>(g_intervals) : 0.0, g_interval_min_ms,
             g_interval_max_ms, static_cast<unsigned long long>(g_bunched), g_gpu_wait_sum_ms / n, g_gpu_wait_max_ms,
             static_cast<unsigned long long>(g_gpu_timeouts), static_cast<double>(kGpuWaitMaxNs) / 1e6,
             g_slot_wait_sum_ms / n, g_slot_wait_max_ms, static_cast<unsigned long long>(g_slot_waits),
             g_call_sum_ms / n, g_call_max_ms, g_latency_sum_ms / n, g_latency_max_ms,
             static_cast<unsigned long long>(g_shortened), static_cast<unsigned long long>(g_backlog),
             g_iv_n[0] ? g_iv_sum_ms[0] / static_cast<double>(g_iv_n[0]) : 0.0, g_iv_min_ms[0], g_iv_max_ms[0],
             g_iv_n[1] ? g_iv_sum_ms[1] / static_cast<double>(g_iv_n[1]) : 0.0, g_iv_min_ms[1], g_iv_max_ms[1],
             static_cast<unsigned long long>(g_uneven), static_cast<unsigned long long>(g_intervals), dt_avg_ms,
             static_cast<unsigned long long>(game_fg::g_extra_presents.exchange(0, std::memory_order_relaxed)),
             static_cast<unsigned long long>(game_fg::g_unpresented.exchange(0, std::memory_order_relaxed)));
    g_win_start_ns = at;
    for (int k = 0; k < 2; ++k) {
        g_iv_sum_ms[k] = g_iv_min_ms[k] = g_iv_max_ms[k] = 0.0;
        g_iv_n[k] = 0;
    }
    g_uneven = 0;
    g_presents = g_intervals = g_bunched = g_backlog = g_slot_waits = g_gpu_timeouts = g_shortened = 0;
    g_interval_sum_ms = g_interval_min_ms = g_interval_max_ms = 0.0;
    g_gpu_wait_sum_ms = g_gpu_wait_max_ms = g_slot_wait_sum_ms = g_slot_wait_max_ms = 0.0;
    g_call_sum_ms = g_call_max_ms = g_latency_sum_ms = g_latency_max_ms = 0.0;
}

}  // namespace game_fg_pacing

// Every ordinary present (no frame generation) since 0.1.161: the pacer thread waits, holding no lock, until the GPU
// finished the frame, then presents it without a semaphore; the committing thread meanwhile waits only until the GPU
// finished the frame before (in_flight), so the game records frame N+1 while the GPU renders frame N.
// History: until 0.1.156 the commit called vkQueuePresentKHR right away with the render-done semaphore, and Turnip's
// present then submitted once more behind all the queued GPU work while holding the queue lock that every commit needs
// (audit 3, B1: commits waited 2-5 ms a frame for it, up to 50 ms at once). 0.1.158 handed the present to the pacer
// with no wait at all: the game ran 3-4 frames ahead (input lag). 0.1.159-0.1.160 waited for the frame's own GPU
// work: CPU and GPU took turns, the GPU was busy 56-86% instead of 97-100% and the world ran at 9-11 fps instead of
// 15-20 (log 012555). "Present 10s" log line.
namespace plain_present_stats {

std::mutex g_mtx;
int64_t g_win_start_ns MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_presents MLR_GUARDED_BY(g_mtx) = 0, g_gpu_timeouts MLR_GUARDED_BY(g_mtx) = 0;
double g_gpu_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_gpu_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_call_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_call_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
double g_lat_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_lat_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
uint64_t g_waits MLR_GUARDED_BY(g_mtx) = 0;
double g_wait_sum_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_wait_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;
// Intervals between presents (0.1.242): two presents closer than kCloseNs reach the display on consecutive refreshes,
// which is what the game's frame generation pacing (present gate) is against.
constexpr int64_t kCloseNs = 6'000'000;
int64_t g_last_at MLR_GUARDED_BY(g_mtx) = 0;
uint64_t g_intervals MLR_GUARDED_BY(g_mtx) = 0, g_close MLR_GUARDED_BY(g_mtx) = 0;
double g_iv_min_ms MLR_GUARDED_BY(g_mtx) = 0.0, g_iv_max_ms MLR_GUARDED_BY(g_mtx) = 0.0;

// The committing thread waited `ns` for the previous frame's GPU work.
void note_wait(int64_t ns) {
    std::lock_guard lk(g_mtx);
    const double ms = static_cast<double>(ns) / 1e6;
    ++g_waits;
    g_wait_sum_ms += ms;
    g_wait_max_ms = std::max(g_wait_max_ms, ms);
}

void note(int64_t commit, int64_t gpu_ns, bool gpu_timeout, int64_t at, int64_t call_ns) {
    std::lock_guard lk(g_mtx);
    if (g_win_start_ns == 0) g_win_start_ns = at;
    ++g_presents;
    if (gpu_timeout) ++g_gpu_timeouts;
    auto acc = [](double& sum, double& mx, int64_t ns) {
        const double ms = static_cast<double>(ns) / 1e6;
        sum += ms;
        mx = std::max(mx, ms);
    };
    acc(g_gpu_sum_ms, g_gpu_max_ms, gpu_ns);
    acc(g_call_sum_ms, g_call_max_ms, call_ns);
    acc(g_lat_sum_ms, g_lat_max_ms, at + call_ns - commit);
    if (g_last_at != 0 && at - g_last_at < game_fg::kActiveWindowNs) {
        const double ms = static_cast<double>(at - g_last_at) / 1e6;
        g_iv_min_ms = g_intervals ? std::min(g_iv_min_ms, ms) : ms;
        g_iv_max_ms = std::max(g_iv_max_ms, ms);
        ++g_intervals;
        if (at - g_last_at < kCloseNs) ++g_close;
    }
    g_last_at = at;
    if (at - g_win_start_ns < 10'000'000'000LL) return;
    const double n = static_cast<double>(g_presents);
    MLR_LOGI(kTag, "Present %.1fs: %llu presents after the GPU finished, without a semaphore | wait for the GPU (from commit) avg %.1f "
             "max %.1f ms (%llu over %.0f ms, presented with the semaphore) | present call avg %.2f max %.1f ms | "
             "commit to present avg %.1f max %.1f ms | the game waited for the frame before avg %.1f max %.1f ms | "
             "interval min %.1f max %.1f ms, under %.0f ms %llu of %llu%s%s",
             static_cast<double>(at - g_win_start_ns) / 1e9, static_cast<unsigned long long>(g_presents),
             g_gpu_sum_ms / n, g_gpu_max_ms, static_cast<unsigned long long>(g_gpu_timeouts),
             static_cast<double>(game_fg_pacing::kGpuWaitMaxNs) / 1e6, g_call_sum_ms / n, g_call_max_ms,
             g_lat_sum_ms / n, g_lat_max_ms, g_waits ? g_wait_sum_ms / static_cast<double>(g_waits) : 0.0,
             g_wait_max_ms, g_iv_min_ms, g_iv_max_ms, static_cast<double>(kCloseNs) / 1e6,
             static_cast<unsigned long long>(g_close), static_cast<unsigned long long>(g_intervals),
             present_gate::take_stats().c_str(), low_latency::take_stats().c_str());
    g_win_start_ns = at;
    g_intervals = g_close = 0;
    g_iv_min_ms = g_iv_max_ms = 0.0;
    g_presents = g_gpu_timeouts = g_waits = 0;
    g_gpu_sum_ms = g_gpu_max_ms = g_call_sum_ms = g_call_max_ms = g_lat_sum_ms = g_lat_max_ms = 0.0;
    g_wait_sum_ms = g_wait_max_ms = 0.0;
}

}  // namespace plain_present_stats

// The present thread. Frame generation pacing: the generated frame lies between the previous game frame and this
// one, so it is shown first and the real frame a fraction of the frame period later; presenting both at once would put
// them on consecutive refreshes (8 ms apart on a 120 Hz panel) followed by a long hold, which looks worse than no
// generation. The swapchain is FIFO and the committing thread must not sleep, so every present is handed to one thread,
// in order: it waits for the frame's GPU work and, with frame generation (the game's or ours), for the present's slot
// (game_fg_pacing).
namespace fg_pacer {

struct Item {
    uint32_t image_index = 0;
    uint64_t swap_gen = 0;
    VkSemaphore wait_sem = VK_NULL_HANDLE;
    uint64_t submit_seq = 0;
    int64_t commit_ns = 0;  // mono_now_ns() at the commit
    bool plain = false;     // an ordinary present: as soon as the GPU finished it; else paced (game_fg_pacing)
    bool own = false;       // paced: the runtime's own frame generation (FSR 3.1 / LSFG at present), not the game's
    bool fg_gen = false;    // paced: a generated frame (it goes out before the real one)
    uint32_t parts = 2;     // paced: presents per game frame
    int64_t step_ns = 0;    // paced: the time between the presents of the game frame
    uint64_t frame = 0;     // the game's frame generation: the game frame (game_fg::current_frame) of the pair
    PresentGate gate;       // plain: event values to wait for after the GPU (present_gate::hold releases the events)
};
// Checked by -Wthread-safety (core/thread_annotations.hpp): every access below must hold g_mtx. The predicates of
// the condition-variable waits run with it held, which a lambda cannot declare.
std::mutex g_mtx;
std::condition_variable g_cv;
std::deque<Item> g_items MLR_GUARDED_BY(g_mtx);
bool g_started MLR_GUARDED_BY(g_mtx) = false;

void present_paced(const Item& it);

void thread_main() {
    pthread_setname_np(pthread_self(), "mlr-fg-pacer");
    machlator::darwin::apply_runtime_thread_policy("present");  // docs/runtime-audit.md D4
    UniqueLock lk(g_mtx);
    for (;;) {
        g_cv.wait(lk.std_lock(), []() MLR_NO_THREAD_SAFETY_ANALYSIS { return !g_items.empty(); });
        const Item it = g_items.front();
        g_items.pop_front();
        lk.unlock();
        if (it.plain) {
            const bool gpu_ok = game_fg_pacing::wait_gpu(it.submit_seq, game_fg_pacing::kGpuWaitMaxNs);
            const int64_t gpu_done = mono_now_ns();
            present_gate::hold(it.gate);  // the game's own pacing (FSR 3 frame generation): see PresentGate
            const int64_t at = mono_now_ns();
            present_image_now(it.image_index, it.swap_gen, it.wait_sem, it.submit_seq, /*gpu_done=*/gpu_ok);
            plain_present_stats::note(it.commit_ns, gpu_done - it.commit_ns, !gpu_ok, at, mono_now_ns() - at);
        } else {
            // The generated frame (between the previous and the current real frame) comes first and the real one after
            // it; both go out in that order. (0.1.162-0.1.234 the extrapolation mode reordered the pair here and showed
            // the real frame at the game's clock; removed in 0.1.235.)
            present_paced(it);
        }
        lk.lock();
    }
}

// One present of frame generation (no lock held): the frame must be finished on the GPU first (then vkQueuePresentKHR
// does not wait for it with the queue lock held), and then go out no sooner than its step after the previous present.
void present_paced(const Item& it) {
    const int64_t t0 = mono_now_ns();
    const bool gpu_ok = game_fg_pacing::wait_gpu(it.submit_seq, game_fg_pacing::kGpuWaitMaxNs);
    const int64_t ready = mono_now_ns();
    // Behind = more presents queued and already finished on the GPU. A queued frame still being rendered is the normal
    // state when the GPU is the bottleneck (the CPU commits a frame ahead), and the pair partner of this present
    // finishes right after it (its command buffer only composites): neither is a backlog. 0.1.156 counted any two
    // queued presents as one and sent 80% of them at once. A game frame behind (the next pair finished too) shortens
    // the step, so the pacer catches up over a few presents; until 0.1.160 that sent the present at once, and two
    // frames reached the display together (37 of 298 in log 012555, seen as the picture "tearing" while the camera
    // turned). Two game frames behind still sends at once.
    const uint64_t done_seq = g_completed_seq.load(std::memory_order_acquire);
    const size_t parts = it.parts;
    bool backlog = false, behind = false;
    {
        std::lock_guard lk(g_mtx);
        backlog = g_items.size() >= 2 * parts && done_seq >= g_items[2 * parts - 1].submit_seq;
        behind = !backlog && g_items.size() >= parts && done_seq >= g_items[parts - 1].submit_seq;
    }
    const int64_t step = behind ? it.step_ns * 3 / 5 : it.step_ns;
    const int64_t target = game_fg_pacing::slot(ready, step, backlog, behind, it.step_ns);
    if (target > ready) std::this_thread::sleep_for(std::chrono::nanoseconds(target - ready));
    const int64_t at = mono_now_ns();
    present_image_now(it.image_index, it.swap_gen, it.wait_sem, it.submit_seq, /*gpu_done=*/gpu_ok);
    const int64_t done = mono_now_ns();
    game_fg_pacing::note_present(it.commit_ns, ready - t0, !gpu_ok, at - ready, at, done - at, it.fg_gen, it.own);
    if (it.frame) game_fg::note_shown(it.frame, it.fg_gen, at);
}

void enqueue(const Item& it) {
    std::lock_guard lk(g_mtx);
    if (!g_started) {
        g_started = true;
        std::thread(thread_main).detach();
    }
    g_items.push_back(it);
    g_cv.notify_all();
}

}  // namespace fg_pacer

// How far the game may run ahead of the GPU: the committing thread of a present waits until the GPU finished the
// present `back` presents before it (one frame: the CPU records frame N+1 while the GPU renders frame N). Without a
// limit the game ran 3-4 frames ahead (0.1.158, input lag); waiting for the frame's own work made CPU and GPU take
// turns (0.1.159-0.1.160, 9-11 fps where 15-20 were usual).
namespace in_flight {

std::mutex g_mtx;
uint64_t g_recent[2] MLR_GUARDED_BY(g_mtx) = {0, 0};  // submissions of the last two presents, newest first

// Records the submission of this present; returns the one to wait for (0 = none yet).
uint64_t push(uint64_t seq, int back) {
    std::lock_guard lk(g_mtx);
    const uint64_t r = back <= 1 ? g_recent[0] : g_recent[1];
    g_recent[1] = g_recent[0];
    g_recent[0] = seq;
    return r;
}

// Blocks (no lock held) until submission `seq` completed; returns how long it waited.
int64_t wait(uint64_t seq) {
    if (seq == 0) return 0;
    const int64_t t0 = mono_now_ns();
    game_fg_pacing::wait_gpu(seq, game_fg_pacing::kGpuWaitMaxNs);
    const int64_t t1 = mono_now_ns();
    stage0::note_pace(stage0::kPaceInFlight, t0, t1);
    return t1 - t0;
}

}  // namespace in_flight

void present_after_commit(const PendingPresent& pp) {
    bool ok = false;
    const int64_t commit_ns = mono_now_ns();
    if (pp.gen_count == 0 && game_fg::active(commit_ns)) {
        // The game's own frame generation: in order through the pacer, which shows it once the GPU finished it and
        // half the game's time step after the previous present (game_fg_pacing).
        fg_pacer::Item it{pp.image_index, pp.swap_gen, pp.wait_sem, pp.submit_seq, commit_ns};
        // The game's MetalFX frame interpolation goes through the same present loop and event waits; game_fg_pacing
        // already spaces these presents (verified 0.1.168), so the gate is not held on top of it.
        if (pp.gate.n) {
            present_gate::g_not_held.fetch_add(1, std::memory_order_relaxed);
            present_gate::release(pp.gate);
        }
        game_fg::g_gen_pending.store(false, std::memory_order_relaxed);
        const int pair_pos = game_fg::g_pair_pos.fetch_add(1, std::memory_order_relaxed);
        it.fg_gen = pair_pos == 0;
        it.step_ns = game_fg::present_step_ns();
        it.frame = pair_pos <= 1 ? game_fg::current_frame() : 0;  // an extra present is shown on its own
        if (pair_pos > 1) game_fg::g_extra_presents.fetch_add(1, std::memory_order_relaxed);
        fg_pacer::enqueue(it);
        ok = true;  // the result comes later, on the pacer thread
        // One game frame in flight: two presents per game frame, so the one two presents back (in_flight).
        in_flight::wait(in_flight::push(pp.submit_seq, 2));
        static std::atomic<uint64_t> s_paced{0};
        const uint64_t n = s_paced.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1) {
            MLR_LOGI(kTag, "Game frame generation: presents are paced from now on, half a game frame apart (game frame "
                     "%.1f ms so far)", static_cast<double>(game_fg::period_ns()) / 1e6);
        }
    } else if (pp.gen_count == 0) {
        // Ordinary present (plain_present_stats): the pacer thread presents it, in order after anything still queued
        // there, as soon as the GPU finished it, without a semaphore; this thread waits for the frame before
        // (in_flight), so the game stays at most one frame ahead of the GPU.
        fg_pacer::Item it{pp.image_index, pp.swap_gen, pp.wait_sem, pp.submit_seq, commit_ns};
        it.plain = true;
        it.gate = pp.gate;  // the pacer thread holds the present for it and releases the events
        fg_pacer::enqueue(it);
        ok = true;  // the result comes later, on the pacer thread
        const uint64_t prev = in_flight::push(pp.submit_seq, 1);
        plain_present_stats::note_wait(in_flight::wait(prev));
        // ... and starts its next frame no earlier than the GPU can begin it (low_latency).
        const int64_t delay = low_latency::frame_start_delay(prev);
        if (delay > 0) {
            const int64_t t0 = mono_now_ns();
            std::this_thread::sleep_for(std::chrono::nanoseconds(delay));
            stage0::note_pace(stage0::kPaceLowLatency, t0, mono_now_ns());
        }
    } else {
        present_gate::release(pp.gate);  // our own frame generation (FSR 3.1 / LSFG) presents on its own schedule
        // The game's frame period as measured (smoothed; a gap over 250 ms starts it again): the generated frames
        // and the real one are spread evenly over it, from the moment the GPU finished them (game_fg_pacing).
        static std::mutex s_period_mtx;
        static int64_t s_last_ns = 0;
        static double s_period_ns = 0.0;
        int64_t step_ns = 0;
        double period_ns = 0.0;
        const int64_t now = mono_now_ns();
        {
            std::lock_guard plock(s_period_mtx);
            if (s_last_ns != 0) {
                const double dt = static_cast<double>(now - s_last_ns);
                if (dt > 250e6) {
                    s_period_ns = 0.0;
                } else if (dt > 2e6) {
                    s_period_ns = s_period_ns > 0.0 ? s_period_ns + (dt - s_period_ns) * 0.1 : dt;
                }
            }
            s_last_ns = now;
            period_ns = s_period_ns;
            step_ns = game_fg_pacing::own_step_ns(period_ns, pp.gen_count + 1);
        }
        game_fg_pacing::g_own_period_ns.store(static_cast<int64_t>(period_ns), std::memory_order_relaxed);
        for (uint32_t g = 0; g <= pp.gen_count; ++g) {  // the generated frames in order, then the frame itself
            const bool gen = g < pp.gen_count;
            fg_pacer::Item it{gen ? pp.gen_image[g] : pp.image_index, pp.swap_gen, gen ? pp.gen_sem[g] : pp.wait_sem,
                              pp.submit_seq, commit_ns};
            it.own = true;
            it.fg_gen = gen;
            it.parts = pp.gen_count + 1;
            it.step_ns = step_ns;
            fg_pacer::enqueue(it);
        }
        ok = true;  // the result comes later, on the pacer thread
        // One game frame in flight, as for ordinary presents: this thread waits until the GPU finished the game frame
        // before (one submission per game frame carries all its presents). Until 2026-12-10 nothing held the game back
        // here and it ran ahead of the GPU (log 235401: present call to screen 33 ms with FSR, 15 ms without).
        in_flight::wait(in_flight::push(pp.submit_seq, 1));
        static std::atomic<uint64_t> s_fg_frames{0};
        const uint64_t n = s_fg_frames.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n == 1 || n % 600 == 0) {
            const framegen::Stats fs = framegen::stats();
            MLR_LOGI(kTag, "Frame generation: %u generated frame(s) per game frame, game frame %.1f ms, presents %.1f ms "
                     "apart; totals: %llu generated on %llu game frames, %llu left out (no swapchain image in time)",
                     pp.gen_count, period_ns / 1e6, static_cast<double>(step_ns) / 1e6,
                     static_cast<unsigned long long>(fs.generated), static_cast<unsigned long long>(fs.game_frames),
                     static_cast<unsigned long long>(fs.left_out));
        }
    }
    for (const std::atomic<void (*)(uint64_t)>& slot : g_present_observers) {
        void (*fn)(uint64_t) = slot.load(std::memory_order_acquire);
        if (!fn) break;
        fn(g_present_count.load(std::memory_order_relaxed) + 1);
    }
    {
        // The statistics below keep function statics (fps window, log_frame_pacing's snapshot) that g_vk_cmd_mtx used
        // to serialise; presents from two threads at once are rare, but must not tear them.
        static std::mutex s_present_stats_mtx;
        std::lock_guard slock(s_present_stats_mtx);
        uint64_t fnum = g_present_count.fetch_add(1, std::memory_order_relaxed) + 1;
        frame_probe::on_present(fnum, g_total_draw_count.load(std::memory_order_relaxed));
        ui_audit::on_present(fnum);  // after the probe: sees the frame it armed
        flash_probe::process();
        static std::atomic<int64_t> last_fps_ns{0};
        static uint64_t last_frames = 0;
        static uint64_t last_draws = 0;
        int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now().time_since_epoch())
                             .count();
        int64_t prev_ns = last_fps_ns.load(std::memory_order_relaxed);
        if (prev_ns == 0) {
            last_fps_ns.store(now_ns, std::memory_order_relaxed);
        } else if (now_ns - prev_ns >= 500000000LL) {
            double dt = static_cast<double>(now_ns - prev_ns) * 1e-9;
            uint64_t cur_d = g_total_draw_count.load(std::memory_order_relaxed);
            uint32_t fps10 = static_cast<uint32_t>(std::round(((fnum - last_frames) / dt) * 10.0));
            uint32_t dps = static_cast<uint32_t>(std::round((cur_d - last_draws) / dt));
            g_fps_x10.store(fps10, std::memory_order_relaxed);
            g_draws_per_sec.store(dps, std::memory_order_relaxed);
            last_frames = fnum;
            last_draws = cur_d;
            last_fps_ns.store(now_ns, std::memory_order_relaxed);
        }
        note_frame_gap(now_ns, g_last_present_ns.load(std::memory_order_relaxed), fnum);  // pso_compile_pool.inl
        g_last_present_ns.store(now_ns, std::memory_order_relaxed);
        alloc_log::on_present(fnum, vk::VkContext::now_ns());
        machlator::darwin::placement::note_present(now_ns, g_stat_gpu_busy_ns.load(std::memory_order_relaxed),
                                                   g_paced_period_ns.load(std::memory_order_relaxed));
        vk::perf_hint::on_present(now_ns, g_stat_gpu_busy_ns.load(std::memory_order_relaxed),
                                  g_paced_period_ns.load(std::memory_order_relaxed));
        maybe_save_pipeline_cache();
        log_frame_pacing(fnum, g_total_draw_count.load(std::memory_order_relaxed));
        skin_stats::maybe_log(now_ns, fnum);
        geo_stats::maybe_log(now_ns, fnum);
        lrz_stats::maybe_log(now_ns, fnum);
        cs_tg_stats::maybe_log(now_ns, fnum);
        if (!ok || fnum <= 5 || (fnum % 120) == 0) {
            MLR_LOGI(kTag, "Present frame #%llu (idx=%u, ok=%d, fps=%.1f, total_draws=%llu, swap_draws=%llu)",
                     static_cast<unsigned long long>(fnum),
                     pp.image_index, ok ? 1 : 0,
                     static_cast<double>(g_fps_x10.load(std::memory_order_relaxed)) / 10.0,
                     static_cast<unsigned long long>(g_total_draw_count.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(g_swap_draw_count.load(std::memory_order_relaxed)));
            // Shader translation summary, only when new functions were translated since the last one.
            uint64_t shader_total = shader_translation_total();
            if (g_last_logged_shader_total.exchange(shader_total, std::memory_order_relaxed) != shader_total) {
                log_shader_translation_stats();
            }
        }
    }
}
