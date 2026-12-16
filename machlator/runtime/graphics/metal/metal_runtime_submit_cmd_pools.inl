// metal_runtime.cpp, part: Command pools, the init batch and retired command buffers.
// Command buffer status / GPU times, owned handles, command pools of recording targets, the init batch
// (texture creation and uploads), staging buffers, reaping of completed and retired batches.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

uint64_t cb_status(MlrMTLCommandBuffer* cb, objc::SEL) { return cb ? cb->status.load(std::memory_order_acquire) : 0; }
double cb_kernel_start_time(MlrMTLCommandBuffer* cb, objc::SEL) {
    return (cb && cb->submit_ns) ? static_cast<double>(cb->submit_ns) * 1e-9 : 0.0;
}
// Metal: 0 until the GPU has finished. Not the commit time (up to 0.3.7): with a busy GPU that added the time spent in
// the queue, and a game measuring its GPU load (dynamic resolution) saw up to twice the real one.
double cb_gpu_start_time(MlrMTLCommandBuffer* cb, objc::SEL) {
    const int64_t t = cb ? cb->gpu_start_ns.load(std::memory_order_relaxed) : 0;
    return t ? static_cast<double>(t) * 1e-9 : 0.0;
}
double cb_gpu_end_time(MlrMTLCommandBuffer* cb, objc::SEL) {
    const int64_t t = cb ? cb->complete_ns.load(std::memory_order_acquire) : 0;
    return t ? static_cast<double>(t) * 1e-9 : 0.0;
}

// A parallel sub-encoder's secondary command buffer and the pool it was allocated from (its own).
struct SecondaryCmd {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
};
struct CmdOwnedHandles {
    std::vector<VkRenderPass> rps;
    std::vector<VkFramebuffer> fbs;
    VkCommandPool pool = VK_NULL_HANDLE;   // the primary's pool: cmd and prior_cmds
    std::vector<VkCommandBuffer> prior_cmds;
    std::vector<SecondaryCmd> secondaries;  // parallel sub-encoders, executed by cmd / prior_cmds
};
struct RetiredCmdBatch {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore acquire_sem = VK_NULL_HANDLE;
    VkSemaphore render_done_sem = VK_NULL_HANDLE;
    // R6: acquire_sem's wait (by submission `seq`) completes with `seq` (see g_free_sems): reused instead of destroyed.
    bool acquire_reusable = false;
    VkFence fence = VK_NULL_HANDLE;
    uint64_t seq = 0;  // submit sequence: the fence stays alive until the completion thread passed it
    std::vector<VkRenderPass> rps;
    std::vector<VkFramebuffer> fbs;
    VkCommandPool pool = VK_NULL_HANDLE;
    std::vector<VkCommandBuffer> prior_cmds;
    std::vector<SecondaryCmd> secondaries;
};
// Command-buffer bookkeeping, guarded by g_cmd_book_mtx in every lock mode since 2026-11-30 (until then
// g_retired_cmds and g_free_fences by g_vk_cmd_mtx held exclusively, g_cmd_handles by either). Entries are moved in and
// out under it; the Vulkan objects they name are created and destroyed outside it.
std::unordered_map<MlrMTLCommandBuffer*, CmdOwnedHandles> g_cmd_handles MLR_GUARDED_BY(g_cmd_book_mtx);
std::vector<RetiredCmdBatch> g_retired_cmds MLR_GUARDED_BY(g_cmd_book_mtx);

// Removes `cb`'s entry from g_cmd_handles and returns it (empty when there is none).
CmdOwnedHandles take_cmd_handles(MlrMTLCommandBuffer* cb) MLR_EXCLUDES(g_cmd_book_mtx) {
    std::lock_guard lock(g_cmd_book_mtx);
    auto it = g_cmd_handles.find(cb);
    if (it == g_cmd_handles.end()) return {};
    CmdOwnedHandles h = std::move(it->second);
    g_cmd_handles.erase(it);
    return h;
}

// --- Command pools of recording targets ------------------------------------------------------------
// Every primary command buffer and every parallel sub-encoder records from a pool of its own (RecordingLock).
// Retired pools are kept for reuse: their freed command buffers stay in the pool's recycle list, so a reused pool
// hands out already-grown command streams, as the single shared pool did. Guarded by g_cmd_pool_mtx so sub-encoder
// creation can run in shared recording mode (RecGuard) without stopping sibling recording threads.
// R6 (docs/runtime-audit.md, 2026-11-30): a retired pool keeps one of its command buffers (`spare`) and is reset with
// vkResetCommandPool (flags 0: the memory stays with the pool) instead of freeing all of them, so the next recording
// target begins that command buffer instead of allocating one (a vkAllocateCommandBuffers + vkFreeCommandBuffers pair
// per command buffer and per parallel sub-encoder). Pools are listed by the level of their spare. legacy_record_paths:
// everything freed, every command buffer allocated, as up to 0.1.224 (a spare met in that mode is freed).
std::mutex g_cmd_pool_mtx;  // a leaf (lock order: RecordingLock)
struct FreeCmdPool {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer spare = VK_NULL_HANDLE;  // reset by vkResetCommandPool, ready for vkBeginCommandBuffer; or none
};
std::vector<FreeCmdPool> g_free_cmd_pools[2] MLR_GUARDED_BY(g_cmd_pool_mtx);  // [0] primary spares, [1] secondary
std::atomic<uint64_t> g_stat_cmd_pools_created{0};
constexpr size_t kMaxFreeCmdPools = 96;  // both lists together

// A pool for a new recording target, and in *spare (when not null) a command buffer of `level` from it that is ready to
// begin (VK_NULL_HANDLE: allocate one).
VkCommandPool cmd_pool_acquire_locked(VkCommandBufferLevel level, VkCommandBuffer* spare) {
    if (spare) *spare = VK_NULL_HANDLE;
    const size_t want = level == VK_COMMAND_BUFFER_LEVEL_SECONDARY ? 1 : 0;
    FreeCmdPool fp;
    bool fits = false;
    {
        std::lock_guard lock(g_cmd_pool_mtx);
        for (size_t k : {want, 1 - want}) {
            if (!g_free_cmd_pools[k].empty()) {
                fp = g_free_cmd_pools[k].back();
                g_free_cmd_pools[k].pop_back();
                fits = k == want;
                break;
            }
        }
    }
    if (fp.pool != VK_NULL_HANDLE) {
        if (fp.spare != VK_NULL_HANDLE && (!fits || !spare || legacy_record_paths())) {
            vkFreeCommandBuffers(g_vk->device(), fp.pool, 1, &fp.spare);  // wrong level, or not wanted
            fp.spare = VK_NULL_HANDLE;
        }
        if (spare && fp.spare != VK_NULL_HANDLE) {
            *spare = fp.spare;
            hot_add(kHotCmdBufReused);
        }
        return fp.pool;
    }
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = g_vk->graphics_queue_family();
    cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    VkCommandPool p = VK_NULL_HANDLE;
    if (vkCreateCommandPool(g_vk->device(), &cpci, nullptr, &p) != VK_SUCCESS) return VK_NULL_HANDLE;
    g_stat_cmd_pools_created.fetch_add(1, std::memory_order_relaxed);
    return p;
}

// Takes `cmds` (all allocated from `p` at `level`, GPU work completed) back and keeps `p` for reuse: cmds[0] stays as
// the pool's spare after a vkResetCommandPool, the others are freed (legacy_record_paths: all freed).
void cmd_pool_release_locked(VkCommandPool p, const VkCommandBuffer* cmds, uint32_t n, VkCommandBufferLevel level) {
    if (p == VK_NULL_HANDLE) return;
    VkDevice dev = g_vk->device();
    FreeCmdPool fp{p, VK_NULL_HANDLE};
    if (n && cmds[0] != VK_NULL_HANDLE && g_pfn_reset_cmd_pool && !legacy_record_paths()) {
        if (n > 1) vkFreeCommandBuffers(dev, p, n - 1, cmds + 1);
        if (g_pfn_reset_cmd_pool(dev, p, 0) == VK_SUCCESS) {
            fp.spare = cmds[0];
            hot_add(kHotCmdPoolResets);
        } else {
            vkFreeCommandBuffers(dev, p, 1, cmds);
        }
    } else if (n) {
        vkFreeCommandBuffers(dev, p, n, cmds);
    }
    const size_t li = level == VK_COMMAND_BUFFER_LEVEL_SECONDARY ? 1 : 0;
    {
        std::lock_guard lock(g_cmd_pool_mtx);
        if (g_free_cmd_pools[0].size() + g_free_cmd_pools[1].size() < kMaxFreeCmdPools) {
            g_free_cmd_pools[li].push_back(fp);
            return;
        }
    }
    vkDestroyCommandPool(dev, p, nullptr);  // frees the spare with it
}

// Releases everything a retired / abandoned command buffer allocated from its pools. `primary` may be
// VK_NULL_HANDLE; `abandoned`: the primary was never submitted and its handle is unknown (the ObjC object was
// freed and its memory reused): the pool is destroyed, which frees whatever it still holds.
void cmd_pools_release_locked(VkCommandPool pool, VkCommandBuffer primary, std::vector<VkCommandBuffer>& prior,
                              std::vector<SecondaryCmd>& secondaries, bool abandoned) {
    VkDevice dev = g_vk->device();
    for (const SecondaryCmd& s : secondaries) {
        if (abandoned) {
            if (s.pool != VK_NULL_HANDLE) vkDestroyCommandPool(dev, s.pool, nullptr);
        } else {
            cmd_pool_release_locked(s.pool, &s.cmd, s.cmd != VK_NULL_HANDLE ? 1u : 0u, VK_COMMAND_BUFFER_LEVEL_SECONDARY);
        }
    }
    secondaries.clear();
    if (pool != VK_NULL_HANDLE) {
        if (abandoned) {
            vkDestroyCommandPool(dev, pool, nullptr);
        } else {
            if (primary != VK_NULL_HANDLE) prior.push_back(primary);
            cmd_pool_release_locked(pool, prior.data(), static_cast<uint32_t>(prior.size()), VK_COMMAND_BUFFER_LEVEL_PRIMARY);
        }
    }
    prior.clear();
}

// --- Init batch -----------------------------------------------------------------------------------
// Texture creation (UNDEFINED -> home layout) and replaceRegion uploads used to run as one-shot
// command buffers followed by vkQueueWaitIdle, under g_vk_cmd_mtx: the calling thread waited for ALL
// queued GPU work, every other encoding thread waited for the mutex, and nothing new reached the GPU
// meanwhile (CPU and GPU took turns idling). They are now recorded into one shared "init" command
// buffer that is submitted -- without waiting -- right before the next regular submission, so queue
// order still places them ahead of every command buffer that can use the texture. The init buffer
// starts with a full barrier, so an upload never races an earlier submission still reading the image.
// All of it is guarded by g_init_mtx (since 2026-11-30, docs/runtime-audit.md step 2.3; until then by g_vk_cmd_mtx
// held exclusively), and its command buffers come from a pool of its own (g_init_pool; until then VkContext's one-time
// pool). Queue order: the batch is flushed by every commit inside its submission-order section (g_submit_mtx), right
// before that commit's own vkQueueSubmit. Work queued here before a command buffer is committed is therefore submitted
// before it; work queued while another thread commits lands in that commit's flush or in the next one, both ahead of
// any command buffer of the queuing thread committed afterwards.
struct InflightInitBatch {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    std::vector<vk::VkAllocatedBuffer> staging;
    // R6: submission number of the commit that flushed the batch, submitted right after it on the same queue: until the
    // completion thread passed that number the batch is not polled (the fence of a later submission covers it).
    uint64_t seq = 0;
};
VkCommandPool g_init_pool MLR_GUARDED_BY(g_init_mtx) = VK_NULL_HANDLE;  // created on first use, never destroyed
VkCommandBuffer g_init_cmd MLR_GUARDED_BY(g_init_mtx) = VK_NULL_HANDLE;
std::vector<vk::VkAllocatedBuffer> g_init_staging MLR_GUARDED_BY(g_init_mtx);

// Image work of the init batch (new textures' initial layout, replaceRegion uploads) is queued and recorded when the
// batch is submitted: one barrier moves every queued image into its batch layout (TRANSFER_DST for uploads, the home
// layout for new textures), then all copies, then one barrier (folded into the batch's closing barrier) moves the
// uploaded images home. Recording them one by one cost one barrier per new texture and two per upload, 34-86 a frame
// while the game streams textures (log 180324); every barrier drains the GPU on Adreno.
struct InitImageOp {
    VkImage image = VK_NULL_HANDLE;
    VkImageAspectFlags aspect = 0;
    uint32_t mips = 1, layers = 1;
    VkImageLayout from = VK_IMAGE_LAYOUT_UNDEFINED;  // layout before the batch
    VkImageLayout home = VK_IMAGE_LAYOUT_UNDEFINED;  // layout after the batch
    bool upload = false;                             // has queued copies (passes through TRANSFER_DST)
    bool clear = false;                              // new texture cleared to zero first (machlator_clear_new_cubes)
    std::vector<uint32_t> copies;                    // indices into g_init_copies
};
struct InitCopy {
    VkBuffer src = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkBufferImageCopy region{};
};
std::vector<InitImageOp> g_init_images MLR_GUARDED_BY(g_init_mtx);
std::unordered_map<VkImage, size_t> g_init_image_index MLR_GUARDED_BY(g_init_mtx);  // image -> g_init_images index
std::vector<InitCopy> g_init_copies MLR_GUARDED_BY(g_init_mtx);

// Staging buffer pool for replaceRegion uploads (each upload used to vkAllocateMemory + map + free its
// own buffer). Sizes are rounded up to a power of two (>= 64 KiB) so buffers get reused; buffers come
// back when their init batch completed.
constexpr VkDeviceSize kStagingMinBytes = 64ULL * 1024;
constexpr VkDeviceSize kStagingMaxPooledBytes = 16ULL * 1024 * 1024;  // larger ones are freed after use
constexpr VkDeviceSize kStagingPoolBytes = 64ULL * 1024 * 1024;
std::mutex g_staging_mtx;
std::vector<vk::VkAllocatedBuffer> g_staging_free;  // guarded by g_staging_mtx
VkDeviceSize g_staging_free_bytes = 0;              // guarded by g_staging_mtx
std::atomic<uint64_t> g_stat_staging_new{0}, g_stat_staging_reuse{0};

bool staging_acquire(VkDeviceSize need, vk::VkAllocatedBuffer& out) {
    {
        std::lock_guard lock(g_staging_mtx);
        size_t best = SIZE_MAX;
        for (size_t i = 0; i < g_staging_free.size(); ++i) {
            if (g_staging_free[i].size >= need && (best == SIZE_MAX || g_staging_free[i].size < g_staging_free[best].size)) {
                best = i;
            }
        }
        if (best != SIZE_MAX && g_staging_free[best].size <= std::max<VkDeviceSize>(need * 4, kStagingMinBytes)) {
            out = g_staging_free[best];
            g_staging_free_bytes -= out.size;
            g_staging_free[best] = g_staging_free.back();
            g_staging_free.pop_back();
            g_stat_staging_reuse.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
    }
    VkDeviceSize sz = kStagingMinBytes;
    while (sz < need && sz < kStagingMaxPooledBytes) sz <<= 1;
    if (sz < need) sz = need;
    out = {};
    if (!g_vk->create_buffer(sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, out) ||
        !out.mapped) {
        g_vk->destroy_buffer(out);
        return false;
    }
    g_stat_staging_new.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void staging_recycle(vk::VkAllocatedBuffer& b) {
    if (b.buffer == VK_NULL_HANDLE) return;
    {
        std::lock_guard lock(g_staging_mtx);
        if (b.size <= kStagingMaxPooledBytes && g_staging_free_bytes + b.size <= kStagingPoolBytes) {
            g_staging_free.push_back(b);
            g_staging_free_bytes += b.size;
            b = {};
            return;
        }
    }
    g_vk->destroy_buffer(b);
}
std::vector<InflightInitBatch> g_init_inflight MLR_GUARDED_BY(g_init_mtx);
std::vector<VkFence> g_free_fences MLR_GUARDED_BY(g_cmd_book_mtx);  // init batches and command buffers
std::atomic<uint64_t> g_stat_init_batches{0};
std::atomic<uint64_t> g_stat_init_ops{0};

// An unsignalled fence: from the free list, or a new one (created outside g_cmd_book_mtx).
VkFence acquire_fence(VkDevice dev) MLR_EXCLUDES(g_cmd_book_mtx) {
    {
        std::lock_guard lock(g_cmd_book_mtx);
        if (!g_free_fences.empty()) {
            VkFence f = g_free_fences.back();
            g_free_fences.pop_back();
            return f;
        }
    }
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VkFence f = VK_NULL_HANDLE;
    vkCreateFence(dev, &fci, nullptr, &f);
    return f;
}

// Signalled fences nobody waits on any more (for a command buffer: the completion thread moved past it): reset outside
// g_cmd_book_mtx, then kept for reuse (up to 128) or destroyed.
void recycle_fences(VkDevice dev, std::vector<VkFence>& fences) MLR_EXCLUDES(g_cmd_book_mtx) {
    std::erase(fences, VK_NULL_HANDLE);
    if (fences.empty()) return;
    std::vector<VkFence> extra;
    if (vkResetFences(dev, static_cast<uint32_t>(fences.size()), fences.data()) != VK_SUCCESS) {
        extra.swap(fences);  // not reusable: destroyed below
    } else {
        std::lock_guard lock(g_cmd_book_mtx);
        for (VkFence f : fences) {
            if (g_free_fences.size() < 128) {
                g_free_fences.push_back(f);
            } else {
                extra.push_back(f);
            }
        }
    }
    fences.clear();
    for (VkFence f : extra) vkDestroyFence(dev, f, nullptr);
}

// What a command buffer that never reached vkQueueSubmit still holds: released by its dtor (the game dropped it
// without commit) and by a commit that has nothing to submit (cmd == VK_NULL_HANDLE). Nothing of it was ever
// submitted, so nothing waits on any of it: the pools go at once (abandoned: their buffers may still be recording), the
// fence (never submitted: unsignalled) back to the list, the acquire semaphore (signalled by its acquire, never waited
// on) is destroyed. Until 2026-12-09 an uncommitted command buffer left all of it behind (its g_cmd_handles entry only
// went when a later command buffer happened to reuse the address).
void cb_drop_unsubmitted(MlrMTLCommandBuffer* cb) MLR_EXCLUDES(g_cmd_book_mtx) {
    if (!cb || !g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    VkDevice dev = g_vk->device();
    CmdOwnedHandles h = take_cmd_handles(cb);
    for (VkFramebuffer fb : h.fbs) {
        if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, fb, nullptr);
    }
    for (VkRenderPass rp : h.rps) {
        if (rp != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp, nullptr);
    }
    // h.pool is cb->pool (queue_command_buffer); a pool that did not make it into the map is released here as well.
    VkCommandPool pool = h.pool != VK_NULL_HANDLE ? h.pool : cb->pool;
    cmd_pools_release_locked(pool, VK_NULL_HANDLE, h.prior_cmds, h.secondaries, /*abandoned=*/true);
    cb->cmd = VK_NULL_HANDLE;
    cb->pool = VK_NULL_HANDLE;
    if (cb->fence != VK_NULL_HANDLE) {
        std::vector<VkFence> f{cb->fence};
        cb->fence = VK_NULL_HANDLE;
        recycle_fences(dev, f);
    }
    if (cb->acquire_sem != VK_NULL_HANDLE) {
        vkDestroySemaphore(dev, cb->acquire_sem, nullptr);
        cb->acquire_sem = VK_NULL_HANDLE;
    }
    if (cb->render_done_sem != VK_NULL_HANDLE) {  // made at commit only: never signalled
        std::vector<VkSemaphore> s{cb->render_done_sem};
        cb->render_done_sem = VK_NULL_HANDLE;
        recycle_semaphores(dev, s);
    }
}

void reap_init_batches_locked(bool wait_all) MLR_REQUIRES(g_init_mtx) {
    VkDevice dev = g_vk->device();
    std::vector<VkFence> done_fences;
    // R6: a batch whose commit the completion thread has not passed yet is not done: no poll (it was polled at every
    // commit while in flight). Read in this order: see fence_polls_needed.
    const uint64_t completed = g_completed_seq.load(std::memory_order_acquire);
    const bool poll_all = fence_polls_needed();
    size_t write = 0;
    for (size_t i = 0; i < g_init_inflight.size(); ++i) {
        auto& b = g_init_inflight[i];
        if (wait_all && b.fence != VK_NULL_HANDLE) vkWaitForFences(dev, 1, &b.fence, VK_TRUE, 2000000000ULL);
        VkResult st = VK_SUCCESS;
        if (b.fence != VK_NULL_HANDLE) {
            if (!wait_all && !poll_all && b.seq != 0 && b.seq > completed) {
                st = VK_NOT_READY;
            } else {
                hot_add(kHotFencePolls);
                st = vkGetFenceStatus(dev, b.fence);
            }
        }
        if (st == VK_SUCCESS || st == VK_ERROR_DEVICE_LOST) {
            if (b.cmd != VK_NULL_HANDLE) vkFreeCommandBuffers(dev, g_init_pool, 1, &b.cmd);
            if (b.fence != VK_NULL_HANDLE) {
                if (st == VK_SUCCESS) done_fences.push_back(b.fence);
                else vkDestroyFence(dev, b.fence, nullptr);
            }
            for (auto& s : b.staging) staging_recycle(s);
        } else {
            if (write != i) g_init_inflight[write] = std::move(b);
            ++write;
        }
    }
    g_init_inflight.resize(write);
    recycle_fences(dev, done_fences);
}

// A new, begun command buffer of the init batch, from its own pool (created on first use). VK_NULL_HANDLE when Vulkan
// refused (logged; the batch's work is then lost, as with any failed allocation before).
VkCommandBuffer init_begin_locked() MLR_REQUIRES(g_init_mtx) {
    VkDevice dev = g_vk->device();
    if (g_init_pool == VK_NULL_HANDLE) {
        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.queueFamilyIndex = g_vk->graphics_queue_family();
        cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        if (vkCreateCommandPool(dev, &cpci, nullptr, &g_init_pool) != VK_SUCCESS) {
            g_init_pool = VK_NULL_HANDLE;
            MLR_LOGE(kTag, "Init batch: vkCreateCommandPool failed (thread %d); texture init / uploads are dropped",
                     static_cast<int>(gettid()));
            return VK_NULL_HANDLE;
        }
    }
    VkCommandBufferAllocateInfo cbai{};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = g_init_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(dev, &cbai, &cmd) != VK_SUCCESS) {
        MLR_LOGE(kTag, "Init batch: vkAllocateCommandBuffers failed (thread %d); texture init / uploads are dropped",
                 static_cast<int>(gettid()));
        return VK_NULL_HANDLE;
    }
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &bi);
    return cmd;
}

// Caller holds g_init_mtx. Returns the open init command buffer (created on first use; VK_NULL_HANDLE only when
// Vulkan refused one, logged by init_begin_locked: the caller then records nothing).
VkCommandBuffer init_cmd_locked() MLR_REQUIRES(g_init_mtx) {
    if (g_init_cmd == VK_NULL_HANDLE) {
        g_init_cmd = init_begin_locked();
        if (g_init_cmd == VK_NULL_HANDLE) return VK_NULL_HANDLE;
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(g_init_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb,
                             0, nullptr, 0, nullptr);
        count_barrier(kBarInitBatch);
    }
    g_stat_init_ops.fetch_add(1, std::memory_order_relaxed);
    return g_init_cmd;
}

// Caller holds g_init_mtx. Records the queued image work of the init batch (see InitImageOp). `closing`: also the
// batch's closing full barrier, which then carries the barrier back into the home layouts.
void record_init_images_locked(bool closing) MLR_REQUIRES(g_init_mtx) {
    if (g_init_images.empty()) return;
    if (g_init_cmd == VK_NULL_HANDLE) g_init_cmd = init_begin_locked();
    if (g_init_cmd == VK_NULL_HANDLE) {  // logged by init_begin_locked
        g_init_images.clear();
        g_init_image_index.clear();
        g_init_copies.clear();
        return;
    }
    std::vector<VkImageMemoryBarrier> pre, post;
    pre.reserve(g_init_images.size());
    bool clears = false;
    for (const InitImageOp& op : g_init_images) {
        const bool xfer = op.upload || op.clear;  // passes through TRANSFER_DST
        clears = clears || op.clear;
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = op.image;
        b.subresourceRange = {op.aspect, 0, std::max(1u, op.mips), 0, std::max(1u, op.layers)};
        b.oldLayout = op.from;
        b.newLayout = xfer ? VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL : op.home;
        b.srcAccessMask = op.from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : VK_ACCESS_MEMORY_WRITE_BIT;
        b.dstAccessMask = xfer ? VK_ACCESS_TRANSFER_WRITE_BIT
                               : (VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT);
        if (b.oldLayout != b.newLayout) pre.push_back(b);
        if (xfer && op.home != VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = op.home;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
            post.push_back(b);
        }
    }
    // Everything earlier (prior submissions, buffer zeroing of this batch) -> the transitions and copies. The memory
    // barrier also stands in for init_cmd_locked's opening barrier when the image work opened the batch.
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(g_init_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0,
                         nullptr, static_cast<uint32_t>(pre.size()), pre.data());
    count_barrier(kBarInitBatch);
    if (clears) {
        // Defined contents for new textures (machlator_clear_new_cubes): zero, as fresh textures are on the Mac. Zeroed
        // memory behind a compressed (UBWC) image transitioned out of UNDEFINED is not such an image.
        const VkClearColorValue zero{};
        for (const InitImageOp& op : g_init_images) {
            if (!op.clear) continue;
            const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, std::max(1u, op.mips), 0,
                                                std::max(1u, op.layers)};
            vkCmdClearColorImage(g_init_cmd, op.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &zero, 1, &range);
        }
        VkMemoryBarrier cb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        cb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        cb.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(g_init_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &cb, 0,
                             nullptr, 0, nullptr);
        count_barrier(kBarInitBatch);
    }
    for (const InitCopy& c : g_init_copies) {
        vkCmdCopyBufferToImage(g_init_cmd, c.src, c.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &c.region);
    }
    if (closing || !post.empty()) {
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(g_init_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                             closing ? 1u : 0u, &mb, 0, nullptr, static_cast<uint32_t>(post.size()), post.data());
        count_barrier(kBarInitBatch);
    }
    g_init_images.clear();
    g_init_image_index.clear();
    g_init_copies.clear();
}

// New texture: UNDEFINED -> `home` in the init batch (queued). Caller holds g_init_mtx.
void init_image_create_locked(VkImage img, VkImageAspectFlags aspect, uint32_t mips, uint32_t layers, VkImageLayout home,
                              bool clear, VkImageLayout from) MLR_REQUIRES(g_init_mtx) {
    if (img == VK_NULL_HANDLE) return;
    g_stat_init_ops.fetch_add(1, std::memory_order_relaxed);
    auto it = g_init_image_index.find(img);
    if (it != g_init_image_index.end() && !g_init_images[it->second].copies.empty()) {
        record_init_images_locked(false);  // a recycled handle with queued copies: keep the old image's work first
        it = g_init_image_index.end();
    }
    InitImageOp op;
    op.image = img;
    op.aspect = aspect;
    op.mips = mips;
    op.layers = layers;
    op.from = from;  // PREINITIALIZED for a linear image over a buffer's bytes (kept), else UNDEFINED
    op.home = home;
    op.clear = clear;
    if (it != g_init_image_index.end()) {
        g_init_images[it->second] = std::move(op);
    } else {
        g_init_image_index[img] = g_init_images.size();
        g_init_images.push_back(std::move(op));
    }
}

bool init_copy_overlaps(const VkBufferImageCopy& a, const VkBufferImageCopy& b) {
    if (a.imageSubresource.mipLevel != b.imageSubresource.mipLevel) return false;
    const uint32_t a0 = a.imageSubresource.baseArrayLayer, a1 = a0 + std::max(1u, a.imageSubresource.layerCount);
    const uint32_t b0 = b.imageSubresource.baseArrayLayer, b1 = b0 + std::max(1u, b.imageSubresource.layerCount);
    if (a1 <= b0 || b1 <= a0) return false;
    auto axis = [](int32_t ao, uint32_t ae, int32_t bo, uint32_t be) {
        return ao < bo + static_cast<int32_t>(be) && bo < ao + static_cast<int32_t>(ae);
    };
    return axis(a.imageOffset.x, a.imageExtent.width, b.imageOffset.x, b.imageExtent.width) &&
           axis(a.imageOffset.y, a.imageExtent.height, b.imageOffset.y, b.imageExtent.height) &&
           axis(a.imageOffset.z, a.imageExtent.depth, b.imageOffset.z, b.imageExtent.depth);
}

// replaceRegion upload into the init batch (queued): `cur` is the image's layout before it, `home` after it.
// Copies of one batch run without barriers between them, so a copy overlapping an already queued one of the same
// image first records the queue (Metal applies replaceRegion calls in order). Caller holds g_init_mtx.
void init_image_upload_locked(VkImage img, VkImageAspectFlags aspect, uint32_t mips, uint32_t layers, VkImageLayout cur,
                              VkImageLayout home, VkBuffer src, const VkBufferImageCopy& region)
    MLR_REQUIRES(g_init_mtx) {
    if (img == VK_NULL_HANDLE || src == VK_NULL_HANDLE) return;
    g_stat_init_ops.fetch_add(1, std::memory_order_relaxed);
    auto it = g_init_image_index.find(img);
    if (it != g_init_image_index.end()) {
        for (uint32_t ci : g_init_images[it->second].copies) {
            if (init_copy_overlaps(g_init_copies[ci].region, region)) {
                record_init_images_locked(false);
                it = g_init_image_index.end();
                break;
            }
        }
    }
    if (it == g_init_image_index.end()) {
        InitImageOp op;
        op.image = img;
        op.aspect = aspect;
        op.mips = mips;
        op.layers = layers;
        op.from = cur;
        it = g_init_image_index.emplace(img, g_init_images.size()).first;
        g_init_images.push_back(std::move(op));
    }
    InitImageOp& op = g_init_images[it->second];
    op.upload = true;
    op.home = home;
    op.copies.push_back(static_cast<uint32_t>(g_init_copies.size()));
    g_init_copies.push_back({src, img, region});
}

// Caller (a commit) holds g_submit_mtx and g_init_mtx. Submits pending init work ahead of the caller's next
// vkQueueSubmit: g_submit_mtx keeps any other commit from submitting in between.
void flush_init_locked(uint64_t seq) MLR_REQUIRES(g_submit_mtx, g_init_mtx) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    reap_init_batches_locked(false);
    if (g_init_cmd == VK_NULL_HANDLE && g_init_images.empty()) return;
    if (!g_init_images.empty()) {
        record_init_images_locked(true);
        if (g_init_cmd == VK_NULL_HANDLE) return;  // no command buffer (logged): nothing to submit
    } else {
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        vkCmdPipelineBarrier(g_init_cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb,
                             0, nullptr, 0, nullptr);
        count_barrier(kBarInitBatch);
    }
    vkEndCommandBuffer(g_init_cmd);
    InflightInitBatch b;
    b.cmd = g_init_cmd;
    b.seq = seq;
    b.staging = std::move(g_init_staging);
    g_init_staging.clear();
    g_init_cmd = VK_NULL_HANDLE;
    b.fence = acquire_fence(g_vk->device());
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &b.cmd;
    VkResult r;
    {
        std::lock_guard qlock(g_vk->queue_mutex());
        r = vkQueueSubmit(g_vk->graphics_queue(), 1, &si, b.fence);
    }
    if (r != VK_SUCCESS) {
        static std::atomic<uint32_t> s_fail{0};
        if (s_fail.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGW(kTag, "Init batch submit failed: VkResult %d (texture init/uploads dropped)", static_cast<int>(r));
        }
        if (b.fence != VK_NULL_HANDLE) vkDestroyFence(g_vk->device(), b.fence, nullptr);
        b.fence = VK_NULL_HANDLE;  // reaped (and its staging freed) on the next pass
    }
    g_init_inflight.push_back(std::move(b));
    g_stat_init_batches.fetch_add(1, std::memory_order_relaxed);
}

// Frees what retired command buffers held once the GPU is done with them. No recording lock since 2026-11-30 (until
// then g_vk_cmd_mtx exclusively): the batches whose submission the completion thread has passed are taken out under
// g_cmd_book_mtx, each by exactly one thread, and destroyed after dropping it (their pools go back under
// g_cmd_pool_mtx, their fences under g_cmd_book_mtx again). Called by queue_command_buffer and after a commit's locks
// (inside the exclusive section in legacy lock mode). Several threads may run it at once.
void reap_completed_cmds() MLR_EXCLUDES(g_cmd_book_mtx) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    VkDevice dev = g_vk->device();
    // The completion thread waits on b.fence: never destroy or reuse it before that thread moved past it (it stores
    // g_completed_seq only after its wait on that fence returned).
    const uint64_t completed = g_completed_seq.load(std::memory_order_acquire);
    std::vector<RetiredCmdBatch> passed;
    {
        std::lock_guard lock(g_cmd_book_mtx);
        size_t write = 0;
        for (size_t i = 0; i < g_retired_cmds.size(); ++i) {
            RetiredCmdBatch& b = g_retired_cmds[i];
            if (b.seq <= completed) {
                passed.push_back(std::move(b));
            } else {
                if (write != i) g_retired_cmds[write] = std::move(b);
                ++write;
            }
        }
        g_retired_cmds.resize(write);
    }
    if (passed.empty()) return;
    // R6: the completion thread moved past a batch only after its wait on that very fence returned VK_SUCCESS, so the
    // fence is signalled: no vkGetFenceStatus, unless a wait or a submission failed (then a passed fence may be
    // unsignalled) or legacy_record_paths. Read after `completed` (see fence_polls_needed).
    const bool poll = fence_polls_needed();
    std::vector<VkFence> fences;
    std::vector<VkSemaphore> sems;  // to reuse (R6)
    std::vector<RetiredCmdBatch> unsignalled;  // passed, yet the fence is not signalled (device lost): kept, as before
    for (RetiredCmdBatch& b : passed) {
        if (b.fence != VK_NULL_HANDLE && poll) {
            hot_add(kHotFencePolls);
            if (vkGetFenceStatus(dev, b.fence) != VK_SUCCESS) {
                unsignalled.push_back(std::move(b));
                continue;
            }
        }
        for (VkFramebuffer fb : b.fbs) {
            if (fb != VK_NULL_HANDLE) vkDestroyFramebuffer(dev, fb, nullptr);
        }
        for (VkRenderPass rp : b.rps) {
            if (rp != VK_NULL_HANDLE) vkDestroyRenderPass(dev, rp, nullptr);
        }
        cmd_pools_release_locked(b.pool, b.cmd, b.prior_cmds, b.secondaries, /*abandoned=*/false);
        // R6: an acquire semaphore whose wait is known complete is reused (never after a failure: then `poll`).
        if (b.acquire_sem != VK_NULL_HANDLE) {
            if (b.acquire_reusable && !poll) {
                sems.push_back(b.acquire_sem);
            } else {
                vkDestroySemaphore(dev, b.acquire_sem, nullptr);
            }
        }
        if (b.render_done_sem != VK_NULL_HANDLE) vkDestroySemaphore(dev, b.render_done_sem, nullptr);
        fences.push_back(b.fence);
    }
    if (!unsignalled.empty()) {
        std::lock_guard lock(g_cmd_book_mtx);
        for (RetiredCmdBatch& b : unsignalled) g_retired_cmds.push_back(std::move(b));
    }
    recycle_fences(dev, fences);
    recycle_semaphores(dev, sems);
}

// A retired batch for reap_completed_cmds.
void retire_cmd_batch(RetiredCmdBatch&& b) MLR_EXCLUDES(g_cmd_book_mtx) {
    std::lock_guard lock(g_cmd_book_mtx);
    g_retired_cmds.push_back(std::move(b));
}
