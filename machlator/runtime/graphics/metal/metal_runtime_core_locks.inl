// metal_runtime.cpp, part: Per-thread statistics and the recording / submit locks.
// ThreadStatSlot and HotStat counters, RecordingLock (g_vk_cmd_mtx) with its lock order, ExclusiveRec,
// LegacyExclusive, SharedOrExclusive, SubmitLock.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// Thread-safety annotation thread_annotations.hpp does not define (clang's try_acquire attribute).
#ifndef MLR_TRY_ACQUIRE
#define MLR_TRY_ACQUIRE(...) MLR_TSA(try_acquire_capability(__VA_ARGS__))
#endif

// Statistics written by the recording threads, one slot per thread (R2, docs/runtime-audit.md). The game's 7 render
// threads record thousands of draws and dispatches a frame: a counter all of them increment (fetch_add on one atomic)
// moves its cache line between cores on every call, and the recording lock's own counters did that on every
// acquisition (~2500 a frame). Each thread now writes only its own 64-byte-aligned slot, with a relaxed load + store
// (one writer per slot, so no increment is lost and no locked instruction is needed); the log lines sum the slots.
// Threads beyond kThreadStatSlots share one overflow slot, which uses fetch_add.
//
// What a slot holds:
//   * the recording lock (g_vk_cmd_mtx) per mode: acquisitions, contended acquisitions with their wait time, and
//     (performance diagnostics only) the time it was held; exclusive acquisitions also by site (ExSite);
//   * HotStat counters: statistics counted per draw, dispatch, StageArgs upload or barrier.
enum LockMode : uint32_t { kModeExclusive = 0, kModeShared = 1, kLockModes = 2 };

// Sites that take g_vk_cmd_mtx exclusively ("Recording lock" line: the busiest sites per frame). Every exclusive
// acquisition stops all recording threads, so this says which of them are left to move to recording (shared) mode.
enum ExSite : uint32_t {
    kExOther = 0,        // not tagged (std::lock_guard)
    kExCmdBufCreate,     // new command buffer (legacy lock mode only)
    kExCommit,           // cb_commit: presenting / swapchain / frame probe commits, every commit in legacy lock mode
    kExPresentDrawable,  // presentDrawable: (the drawable's acquire semaphore)
    kExPresentRetire,    // present_image_now: retire the present's semaphore (legacy lock mode only)
    kExSwapchain,        // swapchain create / recreate / release
    kExRpSwapchain,      // render pass into a swapchain image
    kExRpProbe,          // render pass begin / end with the frame probe
    kExProbeCompute,     // compute encoder end with the frame probe
    kExTexCreate,        // new texture: UNDEFINED -> home in the init batch (legacy lock mode only)
    kExBufferZero,       // new buffer zeroed on the GPU in the init batch (legacy lock mode only)
    kExFallbackImage,    // fallback images (start-up; legacy lock mode only)
    kExReplaceRegion,    // replaceRegion: upload through the init batch (legacy lock mode only)
    kExBlitUpload,       // blit buffer -> texture (legacy lock mode, or into a swapchain image)
    kExBlitReadback,     // blit texture -> buffer (legacy lock mode, or from a swapchain image)
    kExBlitTexCopy,      // blit texture -> texture (legacy lock mode, or a swapchain image involved)
    kExBlitTexBuf,       // blit to / from a texture buffer (legacy lock mode)
    kExMipmap,           // generateMipmaps (legacy lock mode, or a swapchain image)
    kExSiteCount
};
constexpr const char* kExSiteNames[kExSiteCount] = {
    "other",          "cmdbuf create", "commit",       "presentDrawable", "present retire", "swapchain",
    "rp swapchain",   "frame probe",   "probe compute", "texture create", "buffer zero",    "fallback image",
    "replaceRegion",  "blit upload",   "blit readback", "blit tex copy",  "blit texbuf",    "mipmaps"};

// Counters of the hot recording paths. The barrier and threadgroup ranges are indexed by BarrierSite and
// cs_tg_stats::Bucket (static_asserts there).
constexpr uint32_t kHotBarrierSites = 8;
constexpr uint32_t kHotTgBuckets = 9;
enum HotStat : uint32_t {
    kHotStageArgsUploads = 0,  // StageArgs tables copied to the args ring ("StageArgs tables")
    kHotVbCalls,               // vertex buffer bind calls ("Vertex buffers")
    kHotVbBindings,            // bindings they carried
    kHotDispatches,            // compute dispatches recorded ("StageArgs tables", flash probe)
    kHotDepthClampStates,      // raster states asking for depth clamp ("Depth clamp")
    kHotXferBarriersSkipped,   // blit copies that needed no barrier ("Barriers")
    kHotCommitShared,          // commits in recording mode of g_vk_cmd_mtx ("Recording lock")
    kHotCommitExclusive,       // commits with g_vk_cmd_mtx held exclusively ("Recording lock")
    kHotSubmitWaits,           // commits that found g_submit_mtx taken ("Recording lock")
    kHotSubmitWaitNs,          // their wait for it, ns
    kHotDynCalls,              // vkCmdSet* dynamic state calls of render encoders: raster state, viewport, scissor ("Record paths")
    kHotPipeBinds,             // vkCmdBindPipeline of render encoders ("Record paths")
    kHotArgsLocks,             // g_bindless_mtx acquisitions of the args ring ("Record paths")
    kHotArgsBlocks,            // args ring blocks handed to command buffers ("Record paths")
    kHotCmdPoolResets,         // vkResetCommandPool of retired recording targets ("Record paths")
    kHotCmdBufAllocs,          // vkAllocateCommandBuffers of recording targets ("Record paths")
    kHotCmdBufReused,          // command buffers taken from a reset pool instead ("Record paths")
    kHotSemCreated,            // vkCreateSemaphore for presents / acquires ("Record paths")
    kHotSemReused,             // semaphores taken from the recycled list instead ("Record paths")
    kHotFencePolls,            // vkGetFenceStatus of retired command buffers / init batches ("Record paths")
    kHotUboPushes,             // vkCmdPushDescriptorSetKHR of constant buffers as UBOs ("UBO push descriptors")
    kHotUboBindings,           // bindings they carried
    kHotUboSkipped,            // draws whose UBO bindings equal the encoder's last push: nothing pushed
    kHotPcSent,                // draw / dispatch push constants sent (push_shared_constants_locked)
    kHotPcSkipped,             // ... left out: the command buffer holds the same bytes already
    kHotRbufBinds,             // render-stage buffer binds with a read-only view word ("Read-only buffer views")
    kHotRbufFar,               // ... of a buffer with a view at an offset the word cannot carry (device address)
    kHotSplitDraws,            // indexed draws cut into chunks ("Indexed draw split", Mesa issue 17166)
    kHotSplitChunks,           // vkCmdDrawIndexed calls they became
    kHotSplitBarriers,         // barriers recorded between chunks
    kHotSplitKept,             // draws above the threshold left whole (primitive restart / patch list)
    kHotSplitInstanced,        // split draws with more than one instance (chunk-major order, see the draw)
    kHotBarrier0,             // + BarrierSite ("Barriers")
    kHotTgDirect0 = kHotBarrier0 + kHotBarrierSites,  // + bucket: direct dispatches ("Compute threadgroups")
    kHotTgIndirect0 = kHotTgDirect0 + kHotTgBuckets,  // + bucket: indirect dispatches
    kHotTgGroups0 = kHotTgIndirect0 + kHotTgBuckets,  // + bucket: groups of direct dispatches
    kHotTgThreads0 = kHotTgGroups0 + kHotTgBuckets,   // + bucket: threads of direct dispatches
    kHotTgWaves0 = kHotTgThreads0 + kHotTgBuckets,    // + bucket: 64-lane waves of direct dispatches
    kHotCount = kHotTgWaves0 + kHotTgBuckets
};

struct alignas(64) ThreadStatSlot {
    explicit ThreadStatSlot(bool shared_slot = false) : overflow(shared_slot) {}
    ThreadStatSlot(const ThreadStatSlot&) = delete;
    ThreadStatSlot& operator=(const ThreadStatSlot&) = delete;

    // One writer (the owning thread): load + store. The overflow slot has several: fetch_add.
    void add(std::atomic<uint64_t>& c, uint64_t d) {
        if (overflow) {
            c.fetch_add(d, std::memory_order_relaxed);
        } else {
            c.store(c.load(std::memory_order_relaxed) + d, std::memory_order_relaxed);
        }
    }

    std::atomic<int> tid{0};
    const bool overflow;
    std::atomic<uint64_t> acq[kLockModes]{}, contended[kLockModes]{}, wait_ns[kLockModes]{}, hold_ns[kLockModes]{};
    std::atomic<uint64_t> ex_site[kExSiteCount]{};
    std::atomic<uint64_t> hot[kHotCount]{};
    // Recording-mode holds of g_vk_cmd_mtx by the owning thread (RecordingLock, per-thread reader mode; several
    // threads in the overflow slot). A cache line of its own: the owner writes it on every recording lock, an
    // exclusive locker reads it twice a frame.
    alignas(64) std::atomic<uint32_t> readers{0};
};
constexpr int kThreadStatSlots = 48;
std::array<ThreadStatSlot, kThreadStatSlots> g_thread_stats;
ThreadStatSlot g_thread_stat_overflow{true};
std::atomic<int> g_thread_stat_next{0};

// The calling thread's slot (never null).
ThreadStatSlot* thread_stat() {
    thread_local ThreadStatSlot* t_slot = nullptr;
    if (__builtin_expect(t_slot != nullptr, 1)) return t_slot;
    const int i = g_thread_stat_next.fetch_add(1, std::memory_order_relaxed);
    if (i < kThreadStatSlots) {
        t_slot = &g_thread_stats[static_cast<size_t>(i)];
        t_slot->tid.store(static_cast<int>(gettid()), std::memory_order_relaxed);
    } else {
        t_slot = &g_thread_stat_overflow;
    }
    return t_slot;
}
int thread_stat_slots_used() { return std::min(g_thread_stat_next.load(std::memory_order_relaxed), kThreadStatSlots); }

// Sum of one counter over every slot; `pick` returns the counter of a slot.
template <class Pick>
uint64_t thread_stat_sum(Pick pick) {
    uint64_t v = pick(g_thread_stat_overflow).load(std::memory_order_relaxed);
    const int n = thread_stat_slots_used();
    for (int i = 0; i < n; ++i) v += pick(g_thread_stats[static_cast<size_t>(i)]).load(std::memory_order_relaxed);
    return v;
}

inline void hot_add(uint32_t h, uint64_t d = 1) {
    ThreadStatSlot* s = thread_stat();
    s->add(s->hot[h], d);
}
uint64_t hot_sum(uint32_t h) {
    return thread_stat_sum([h](ThreadStatSlot& s) -> std::atomic<uint64_t>& { return s.hot[h]; });
}

// R1 A/B switch (MetalDebugOptions::legacy_recording_lock, set_debug_options): true = every site below takes
// g_vk_cmd_mtx exclusively as in 0.1.222 (blits, texture uploads, mipmaps, command buffer creation, texture creation,
// GPU buffer zeroing, replaceRegion, every commit with the reaping of finished work inside it, the present's semaphore
// retire); false = they run in recording (shared) mode or under the smaller locks below. The smaller locks are taken
// in both modes, so the switch may change while threads are inside these sites.
std::atomic<bool> g_legacy_recording_lock{false};
inline bool legacy_recording_lock() { return g_legacy_recording_lock.load(std::memory_order_relaxed); }
// The recording lock is a reader-writer lock (0.1.83; it was one mutex for everything, and the game's 7 render
// threads waited ~88 ms per frame on it in 0.1.78):
//   * shared ("recording") mode: a thread records into ONE recording target -- a primary command buffer or a
//     parallel sub-encoder's secondary -- under that target's rec_mtx (RecGuard). Every recording target owns its
//     VkCommandPool, so targets of different threads record at the same time (Vulkan only requires the pool to be
//     externally synchronised). Shared holders may only touch their own target and encoder, read global state, and
//     use global state that has a lock of its own (g_cmd_book_mtx, g_trace_mtx, the bindless and args-ring locks,
//     g_rp_fb_mtx) or atomic access (tracked image layouts: layout_now / set_layout). Render pass begin is one of
//     them since 2026-11-28 (except with the frame probe or into a swapchain image), blit copies, buffer -> texture
//     uploads and mipmaps since 2026-11-30 (blit_needs_exclusive), and commits without a present (cb_commit:
//     recording mode on the committed buffer, then g_submit_mtx for the submission) since 2026-11-30 as well;
//   * exclusive mode (ExclusiveRec / RecOrExclusive with an ExSite, every other site): no recording and no commit
//     runs. Presenting commits, presentDrawable:, the swapchain, the frame probe and render passes into a swapchain
//     image keep the old "one thread at a time" guarantee and need no further locking against recording threads.
//   * no recording lock at all (since 2026-11-30): command buffer creation, texture creation, GPU zeroing of new
//     buffers (g_init_mtx), the reaping of finished command buffers and released resources (g_cmd_book_mtx and the
//     locks of the pools they return things to), the retire of a present's semaphore (g_cmd_book_mtx). replaceRegion
//     takes the shared mode without a recording target (SharedOrExclusive), then g_init_mtx: it reads the tracked
//     layout, which only exclusive sections set to anything but the home layout.
// MetalDebugOptions::legacy_recording_lock turns every one of these back into an exclusive section (as in 0.1.222).
// Writer-preferring: a waiting exclusive locker (a presenting commit, presentDrawable:) holds back new shared lockers,
// so a stream of draws on 7 threads cannot starve it. Never take it exclusively while holding it shared (deadlock;
// checked and logged in per-thread reader mode).
// Implementation (docs/runtime-audit.md R1 step 5, 2026-12-01): after steps 2.1-2.4 only ~2 exclusive acquisitions
// per frame are left against ~4500 shared ones, and every shared one was an atomic read-modify-write on the one
// cache line of a pthread rwlock that 7+ recording threads share. So the shared mode is now a per-thread reader count
// (ThreadStatSlot::readers, a cache line of its own): a reader increments its own count and then checks the writer
// word, which only changes twice a frame and stays cached on every core. An exclusive locker serialises with other
// exclusive lockers on writer_mtx_, raises the writer word and waits (spin, then futex) until every reader count is 0.
// Readers that find the writer word raised take their count back and sleep on it (futex) until it drops. Same
// semantics as the rwlock, which MetalDebugOptions::legacy_rwlock brings back (decided before the first use).
// Counts acquisitions, contended acquisitions with their wait time, and (perf diagnostics) the time it is held, per
// mode and per thread ("Recording lock" line next to "Frame pacing").
//
// LOCK ORDER (a thread may take a lock only while it holds none that comes later in this list):
//   sync_test::g_serial_mtx, mtlfx::fg_snap::g_mtx -> g_vk_cmd_mtx (either mode) -> the recording target's rec_mtx
//   -> g_submit_mtx -> texmem::g_mtx -> g_init_mtx -> g_ctx_pool_mtx -> g_swapchain_op_mtx -> the queue mutex
//   (VkContext::queue_mutex) -> leaf locks, which take no other lock of this list: g_cmd_book_mtx, g_cmd_pool_mtx,
//   g_staging_mtx, g_cbsync_mtx, g_cq_mtx, g_trace_mtx, g_ts_mtx, g_release_mtx, g_rt_view_mtx, g_rp_fb_mtx,
//   g_bindless_mtx, frame_probe::g_mtx, tex_dump::g_mtx.
// So g_vk_cmd_mtx is never requested while a lock after it is held: present_image_now, the completion thread, the
// reaping after a commit, frame generation's pacer and LSFG take no recording lock at all; the swapchain sites,
// MetalFX, ray tracing and the texture pool take the recording lock (if any) before their own.
//
// Thread-safety analysis (R9): g_vk_cmd_mtx is a capability. Functions that record into one target under RecGuard
// are MLR_REQUIRES_SHARED(g_vk_cmd_mtx); functions that touch global recording state without a lock of its own
// (the present's swapchain work, the frame probe, the swapchain) are MLR_REQUIRES(g_vk_cmd_mtx). The submission order
// is MLR_REQUIRES(g_submit_mtx), the init batch MLR_REQUIRES(g_init_mtx), the command-buffer bookkeeping
// MLR_GUARDED_BY(g_cmd_book_mtx) (std::mutex, annotated by libc++).
// The per-target rec_mtx is not modelled (RecGuard takes it next to the shared mode): which target a helper records
// into is a runtime value the analysis cannot follow.
class MLR_CAPABILITY("recording lock") RecordingLock {
public:
    RecordingLock() {
        pthread_rwlockattr_t a;
        pthread_rwlockattr_init(&a);
        pthread_rwlockattr_setkind_np(&a, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
        pthread_rwlock_init(&rw_, &a);
        pthread_rwlockattr_destroy(&a);
    }
    RecordingLock(const RecordingLock&) = delete;
    RecordingLock& operator=(const RecordingLock&) = delete;

    // MetalDebugOptions::legacy_rwlock. Only before the first acquisition: a holder of one implementation would not
    // exclude a holder of the other. Later calls are logged and ignored.
    void set_legacy_rwlock(bool on) {
        if (on == legacy_rw_) return;
        if (used_.load(std::memory_order_acquire)) {
            MLR_LOGW(kTag, "Recording lock: legacy_rwlock=%d requested after the lock was first used; keeping "
                     "the %s implementation for this run", on ? 1 : 0, legacy_rw_ ? "pthread rwlock" : "per-thread reader");
            return;
        }
        legacy_rw_ = on;
    }
    bool legacy_rwlock() const { return legacy_rw_; }

    void lock() MLR_ACQUIRE() { lock(kExOther); }
    void lock(ExSite site) MLR_ACQUIRE() {
        ThreadStatSlot* ts = thread_stat();
        mark_used();
        if (legacy_rw_) {
            if (pthread_rwlock_trywrlock(&rw_) != 0) {
                const int64_t t0 = mono_now_ns();
                pthread_rwlock_wrlock(&rw_);
                note_wait(ts, kModeExclusive, static_cast<uint64_t>(mono_now_ns() - t0));
            }
        } else {
            if (t_depth_ != 0) self_deadlock();
            int64_t t0 = 0;
            if (!writer_mtx_.try_lock()) {
                t0 = mono_now_ns();
                writer_mtx_.lock();
            }
            writer_.store(1, std::memory_order_seq_cst);  // new shared lockers back off from here on
            drain_readers(t0);
            if (t0 != 0) note_wait(ts, kModeExclusive, static_cast<uint64_t>(mono_now_ns() - t0));
            t_exclusive_ = true;
        }
        ts->add(ts->acq[kModeExclusive], 1);
        ts->add(ts->ex_site[site < kExSiteCount ? site : kExOther], 1);
        // Hold time (two clock reads per acquisition) only with performance diagnostics; the "Recording lock" line
        // then reports no hold share. Acquisitions and waits (contended path only) are always counted.
        locked_ns_ = g_perf_diag ? mono_now_ns() : 0;
    }
    bool try_lock() MLR_TRY_ACQUIRE(true) {
        mark_used();
        if (legacy_rw_) {
            if (pthread_rwlock_trywrlock(&rw_) != 0) return false;
        } else {
            if (t_depth_ != 0) self_deadlock();
            if (!writer_mtx_.try_lock()) return false;
            writer_.store(1, std::memory_order_seq_cst);
            if (!no_readers()) {
                release_writer();
                return false;
            }
            t_exclusive_ = true;
        }
        ThreadStatSlot* ts = thread_stat();
        ts->add(ts->acq[kModeExclusive], 1);
        ts->add(ts->ex_site[kExOther], 1);
        locked_ns_ = g_perf_diag ? mono_now_ns() : 0;
        return true;
    }
    void unlock() MLR_RELEASE() {
        if (locked_ns_ != 0) {
            ThreadStatSlot* ts = thread_stat();  // the locking thread (both implementations unlock on the owner)
            ts->add(ts->hold_ns[kModeExclusive], static_cast<uint64_t>(mono_now_ns() - locked_ns_));
        }
        if (legacy_rw_) {
            pthread_rwlock_unlock(&rw_);
        } else {
            t_exclusive_ = false;
            release_writer();
        }
    }
    void lock_shared() MLR_ACQUIRE_SHARED() {
        ThreadStatSlot* ts = thread_stat();
        if (legacy_rw_) {
            mark_used();
            if (pthread_rwlock_tryrdlock(&rw_) != 0) {
                const int64_t t0 = mono_now_ns();
                pthread_rwlock_rdlock(&rw_);
                note_wait(ts, kModeShared, static_cast<uint64_t>(mono_now_ns() - t0));
            }
        } else if (t_depth_ != 0 || t_exclusive_) {
            // Nested on this thread: no exclusive holder can exist while our outer hold counts, and a pending one is
            // waiting for that very count, so backing off here would deadlock it. Inside this thread's own exclusive
            // section the shared mode is implied. Just count. (bionic's rwlock answered the second case with EDEADLK,
            // which the legacy path ignores and then unlocks the writer early: logged once to learn if it happens.)
            if (t_exclusive_ && t_depth_ == 0 && !s_shared_in_exclusive_logged_.exchange(true, std::memory_order_relaxed)) {
                MLR_LOGW(kTag, "Recording lock: thread %d takes the shared mode inside its own exclusive section "
                         "(counted as nested; logged once)", static_cast<int>(gettid()));
            }
            ts->readers.fetch_add(1, std::memory_order_relaxed);
        } else {
            mark_used();
            int64_t t0 = 0;
            for (;;) {
                // seq_cst pair with the writer's store of writer_ and its reads of the counts (Dekker): either the
                // writer sees this count or this thread sees the writer.
                ts->readers.fetch_add(1, std::memory_order_seq_cst);
                if (writer_.load(std::memory_order_seq_cst) == 0) break;
                put_back_reader(ts);
                if (t0 == 0) t0 = mono_now_ns();
                wait_writer_gone();
            }
            if (t0 != 0) note_wait(ts, kModeShared, static_cast<uint64_t>(mono_now_ns() - t0));
        }
        ++t_depth_;
        ts->add(ts->acq[kModeShared], 1);
        if (t_depth_ == 1) t_shared_since_ = g_perf_diag ? mono_now_ns() : 0;
    }
    void unlock_shared() MLR_RELEASE_SHARED() {
        ThreadStatSlot* ts = thread_stat();
        if (t_depth_ == 1 && t_shared_since_ != 0) {
            ts->add(ts->hold_ns[kModeShared], static_cast<uint64_t>(mono_now_ns() - t_shared_since_));
        }
        --t_depth_;
        if (legacy_rw_) {
            pthread_rwlock_unlock(&rw_);
        } else {
            put_back_reader(ts);
        }
    }

private:
    static void note_wait(ThreadStatSlot* ts, LockMode m, uint64_t w) {
        ts->add(ts->contended[m], 1);
        ts->add(ts->wait_ns[m], w);
    }
    static long futex(std::atomic<uint32_t>& w, int op, uint32_t val, const timespec* ts = nullptr) {
        return syscall(SYS_futex, reinterpret_cast<uint32_t*>(&w), op, val, ts, nullptr, 0);
    }
    static void cpu_relax() { asm volatile("yield" ::: "memory"); }
    void mark_used() {
        if (!used_.load(std::memory_order_relaxed)) used_.store(true, std::memory_order_release);
    }
    [[noreturn]] static void self_deadlock() {
        MLR_LOGE(kTag, "Recording lock: thread %d asks for the exclusive mode while it holds the shared mode "
                 "(it would wait for itself forever): lock misuse", static_cast<int>(gettid()));
        std::abort();
    }

    // Takes back one shared hold of `ts`. The last holder of a slot that sees a writer waiting wakes it (only if it
    // sleeps: writer_sleeps_), see drain_readers.
    void put_back_reader(ThreadStatSlot* ts) {
        if (ts->readers.fetch_sub(1, std::memory_order_seq_cst) != 1) return;
        if (writer_.load(std::memory_order_seq_cst) == 0) return;
        wake_seq_.fetch_add(1, std::memory_order_seq_cst);
        if (writer_sleeps_.load(std::memory_order_seq_cst) != 0) futex(wake_seq_, FUTEX_WAKE_PRIVATE, INT_MAX);
    }
    // A reader that backed off: until writer_ drops to 0. Spins briefly (an exclusive section is short), then sleeps
    // on writer_ after marking it 2 ("readers sleep"), which tells release_writer to wake them.
    void wait_writer_gone() {
        for (int spin = 0;; ++spin) {
            uint32_t w = writer_.load(std::memory_order_acquire);
            if (w == 0) return;
            if (spin < 128) {
                cpu_relax();
                continue;
            }
            if (w == 1 && !writer_.compare_exchange_strong(w, 2, std::memory_order_acq_rel)) continue;
            futex(writer_, FUTEX_WAIT_PRIVATE, 2);
        }
    }
    // writer_mtx_ was taken by lock() / try_lock() of the same thread; the analysis cannot follow it across calls.
    void release_writer() MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (writer_.exchange(0, std::memory_order_seq_cst) == 2) futex(writer_, FUTEX_WAKE_PRIVATE, INT_MAX);
        writer_mtx_.unlock();
    }
    static std::atomic<uint32_t>& slot_readers(int i) {
        return i < kThreadStatSlots ? g_thread_stats[static_cast<size_t>(i)].readers : g_thread_stat_overflow.readers;
    }
    // Every slot, used or not (an unused one stays 0), so a thread that registers its slot meanwhile is covered.
    bool no_readers() const {
        for (int i = 0; i <= kThreadStatSlots; ++i) {
            if (slot_readers(i).load(std::memory_order_seq_cst) != 0) return false;
        }
        return true;
    }
    // Exclusive locker, writer_ raised: waits until every reader count is 0. Readers already inside finish their
    // section; new ones back off. `t0` (0 = not waited yet) is set to the start of the wait.
    void drain_readers(int64_t& t0) {
        for (int i = 0; i <= kThreadStatSlots; ++i) {
            std::atomic<uint32_t>& r = slot_readers(i);
            for (int spin = 0; r.load(std::memory_order_seq_cst) != 0; ++spin) {
                if (t0 == 0) t0 = mono_now_ns();
                if (spin < 256) {
                    cpu_relax();
                    continue;
                }
                // Sleep until a reader gives its count back (put_back_reader bumps wake_seq_). The re-check after
                // reading wake_seq_ closes the race with a reader that left in between; 1 ms is a safety net.
                writer_sleeps_.store(1, std::memory_order_seq_cst);
                const uint32_t seq = wake_seq_.load(std::memory_order_seq_cst);
                if (r.load(std::memory_order_seq_cst) != 0) {
                    const timespec ts{0, 1'000'000};
                    futex(wake_seq_, FUTEX_WAIT_PRIVATE, seq, &ts);
                }
                writer_sleeps_.store(0, std::memory_order_relaxed);
            }
        }
    }

    pthread_rwlock_t rw_;
    bool legacy_rw_ = false;  // MetalDebugOptions::legacy_rwlock; fixed before the first acquisition
    std::atomic<bool> used_{false};
    std::mutex writer_mtx_;   // serialises exclusive lockers (per-thread reader mode)
    // 0 = no exclusive locker, 1 = one holds or waits for the lock, 2 = the same and readers sleep on this word.
    // A cache line of its own: every shared acquisition reads it.
    alignas(64) std::atomic<uint32_t> writer_{0};
    alignas(64) std::atomic<uint32_t> wake_seq_{0};  // bumped when a reader leaves while a writer waits
    std::atomic<uint32_t> writer_sleeps_{0};
    int64_t locked_ns_ = 0;  // exclusive holder only; 0 = hold time not measured for this acquisition
    static inline thread_local int64_t t_shared_since_ = 0;
    static inline thread_local int t_depth_ = 0;  // shared holds of this thread (nested RecGuard-free paths)
    static inline thread_local bool t_exclusive_ = false;  // this thread holds the exclusive mode (reader mode)
    static inline std::atomic<bool> s_shared_in_exclusive_logged_{false};
};
RecordingLock g_vk_cmd_mtx;

// Exclusive mode of g_vk_cmd_mtx with the site counted ("Recording lock" line, ExSite).
class MLR_SCOPED_CAPABILITY ExclusiveRec {
public:
    ExclusiveRec(RecordingLock& m, ExSite site) MLR_ACQUIRE(m) : m_(m) { m_.lock(site); }
    ~ExclusiveRec() MLR_RELEASE() { m_.unlock(); }
    ExclusiveRec(const ExclusiveRec&) = delete;
    ExclusiveRec& operator=(const ExclusiveRec&) = delete;

private:
    RecordingLock& m_;
};

// MetalDebugOptions::legacy_recording_lock at a site that needs no recording lock since 2026-11-30: g_vk_cmd_mtx
// exclusively (site counted) in legacy lock mode, nothing otherwise. Invisible to the thread-safety analysis on
// purpose: code under it must be correct without the recording lock (it takes the locks it needs itself).
class LegacyExclusive {
public:
    explicit LegacyExclusive(ExSite site) MLR_NO_THREAD_SAFETY_ANALYSIS : on_(legacy_recording_lock()) {
        if (on_) g_vk_cmd_mtx.lock(site);
    }
    ~LegacyExclusive() MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (on_) g_vk_cmd_mtx.unlock();
    }
    LegacyExclusive(const LegacyExclusive&) = delete;
    LegacyExclusive& operator=(const LegacyExclusive&) = delete;

private:
    const bool on_;
};

// Shared mode of g_vk_cmd_mtx without a recording target (no rec_mtx, no sync-test lock), or exclusive mode with the
// site counted when `exclusive`. Analysed as shared, the weaker mode. For a site that only has to keep the exclusive
// sections out (replaceRegion reads a tracked layout that only they move away from the home layout).
class MLR_SCOPED_CAPABILITY SharedOrExclusive {
public:
    SharedOrExclusive(bool exclusive, ExSite site) MLR_ACQUIRE_SHARED(g_vk_cmd_mtx) MLR_NO_THREAD_SAFETY_ANALYSIS
        : exclusive_(exclusive) {
        if (exclusive_) {
            g_vk_cmd_mtx.lock(site);
        } else {
            g_vk_cmd_mtx.lock_shared();
        }
    }
    ~SharedOrExclusive() MLR_RELEASE() MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (exclusive_) {
            g_vk_cmd_mtx.unlock();
        } else {
            g_vk_cmd_mtx.unlock_shared();
        }
    }
    SharedOrExclusive(const SharedOrExclusive&) = delete;
    SharedOrExclusive& operator=(const SharedOrExclusive&) = delete;

private:
    const bool exclusive_;
};

// Locks that replaced the exclusive mode of g_vk_cmd_mtx at command buffer creation, the init batch, commits without a
// present and the reaping of finished work (2026-11-30, docs/runtime-audit.md R1 steps 2.2-2.4 and M4). Taken in both
// lock modes (legacy mode adds the exclusive recording lock around them). Order: see RecordingLock.
//   * g_submit_mtx: the submission order. Every commit holds it from taking its submission number (g_next_submit_seq)
//     to handing the command buffer to the completion thread: the init batch flush, the vkQueueSubmit calls, the event
//     order check, the low-latency and GPU-timing bookkeeping. So submission number order == queue order ==
//     completion-queue order, which the completion thread (FIFO), retire tickets and reap_completed_cmds rely on.
//   * g_init_mtx: the init batch (texture creation, GPU zeroing of new buffers and texture-pool ranges, replaceRegion
//     uploads; its lists, its staging buffers in flight and its own command pool).
//   * g_cmd_book_mtx: command-buffer bookkeeping (g_cmd_handles, g_retired_cmds, g_free_fences, g_free_sems). A leaf:
//     critical sections only move entries in or out; Vulkan objects are created and destroyed after it is dropped.
//   * g_ctx_pool_mtx: VkContext's one-time command pool (start-up only since the init batch has a pool of its own).
std::mutex g_submit_mtx;
std::mutex g_init_mtx;
std::mutex g_cmd_book_mtx;
std::mutex g_ctx_pool_mtx;

// R6 (docs/runtime-audit.md, 2026-11-30): binary semaphores for swapchain acquires are reused instead of created and
// destroyed per present. A semaphore enters g_free_sems only when it is unsignalled with no operation pending: an
// acquire semaphore after the submission that waited on it completed (and that submission succeeded), or one taken
// from the list and never signalled (a failed chunk submission). Render-done semaphores come from the list too but are
// always destroyed after use: the common present waits on none (gpu_done), so they stay signalled, and without
// VK_EXT_swapchain_maintenance1 no fence tells when a present's semaphore wait finished. Everything is destroyed once any
// GPU wait or submission failed (fence_polls_needed), and with legacy_record_paths.
std::vector<VkSemaphore> g_free_sems MLR_GUARDED_BY(g_cmd_book_mtx);
constexpr size_t kMaxFreeSems = 32;

VkSemaphore acquire_semaphore(VkDevice dev) MLR_EXCLUDES(g_cmd_book_mtx) {
    if (!legacy_record_paths()) {
        std::lock_guard lock(g_cmd_book_mtx);
        if (!g_free_sems.empty()) {
            const VkSemaphore s = g_free_sems.back();
            g_free_sems.pop_back();
            hot_add(kHotSemReused);
            return s;
        }
    }
    VkSemaphoreCreateInfo smci{};
    smci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkSemaphore s = VK_NULL_HANDLE;
    if (vkCreateSemaphore(dev, &smci, nullptr, &s) != VK_SUCCESS) return VK_NULL_HANDLE;
    hot_add(kHotSemCreated);
    return s;
}

// Semaphores that are unsignalled with nothing pending (see g_free_sems): kept for reuse, or destroyed (list full,
// legacy_record_paths).
void recycle_semaphores(VkDevice dev, std::vector<VkSemaphore>& sems) MLR_EXCLUDES(g_cmd_book_mtx) {
    std::erase(sems, VK_NULL_HANDLE);
    if (sems.empty()) return;
    if (!legacy_record_paths()) {
        std::lock_guard lock(g_cmd_book_mtx);
        while (!sems.empty() && g_free_sems.size() < kMaxFreeSems) {
            g_free_sems.push_back(sems.back());
            sems.pop_back();
        }
    }
    for (VkSemaphore s : sems) vkDestroySemaphore(dev, s, nullptr);
    sems.clear();
}

// g_submit_mtx with its contention counted per thread (kHotSubmitWaits / kHotSubmitWaitNs: contended path only).
class MLR_SCOPED_CAPABILITY SubmitLock {
public:
    SubmitLock() MLR_ACQUIRE(g_submit_mtx) MLR_NO_THREAD_SAFETY_ANALYSIS {
        if (g_submit_mtx.try_lock()) return;
        const int64_t t0 = mono_now_ns();
        g_submit_mtx.lock();
        hot_add(kHotSubmitWaits);
        hot_add(kHotSubmitWaitNs, static_cast<uint64_t>(mono_now_ns() - t0));
    }
    ~SubmitLock() MLR_RELEASE() MLR_NO_THREAD_SAFETY_ANALYSIS { g_submit_mtx.unlock(); }
    SubmitLock(const SubmitLock&) = delete;
    SubmitLock& operator=(const SubmitLock&) = delete;
};
