#pragma once

// Device memory sub-allocator (docs/runtime-audit.md, phase 3: M1 + M3).
//
// Until 0.1.226 every MTLBuffer and every MTLTexture outside the small texture pool (P10) had a vkAllocateMemory of
// its own, on the game thread that created it: 784 buffers + 447 images per 10 s in the open world (log 010740),
// 2-6 ms each for 2-16 MiB images while the world streams in, and resources of the game's MTLHeaps (1404 of them)
// went past every pool (M3). Now:
// - resources are placed in blocks of device memory, one set of blocks ("pool") per memory type, per kind (buffers
//   and images never share a block, so bufferImageGranularity does not apply) and, for buffers, per mapping (blocks
//   of CPU-visible buffers are mapped once, when the block is made; blocks of Private buffers and of images are not);
// - free ranges are found by TLSF (two-level segregated fit), one set of free lists per block: a request goes to the
//   fullest block that has room (blocks are kept ordered by free space, as VMA does), so blocks holding little drain
//   and are freed; ranges are coalesced at once. With pool-wide lists (0.1.227-0.1.228) a few long-lived resources
//   sat in every block and none ever emptied (log 072111: 26 x 16 MiB buffer blocks, 52 MiB used, 364 MiB free);
// - a thread of its own ("mlr-gpu-reserve") keeps a pool that is in use above a low-water mark of free space by making
//   the next block before it is needed, frees blocks that stayed empty, and frees the memory of large (dedicated)
//   resources the runtime releases: vkAllocateMemory / vkFreeMemory leave the game's threads. A pool that runs dry
//   anyway gets a block on the asking thread (counted in the log line);
// - a block never lets a resource cross a 4 GiB boundary of the GPU address space (a fence range sits below it):
//   buffer addresses are split into two 32-bit words by the shaders' pointer guard (docs/optimization-audit-2.md, C1);
// - nothing here zeroes memory: the Metal runtime zeroes a new MTLBuffer (memset or a GPU fill) and a pooled texture
//   (GPU fill of range() in the init batch) itself.
// Larger resources, images the driver wants alone (prefers/requiresDedicatedAllocation) and lazily allocated memory
// keep a dedicated allocation (VkContext). What a released large buffer leaves is kept for a moment and given to the next
// buffer of about its size (kept_memory.hpp), so a game that makes such buffers every frame does not go to the kernel for
// each.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "kept_memory.hpp"
#include "vk_context.hpp"

namespace machlator::gfx::vk {

class GpuAllocator {
public:
    enum Kind : uint8_t { kLinear = 0, kOptimal = 1 };  // buffers / optimal-tiling images
    static constexpr VkDeviceSize kGranule = 256;      // every range is a multiple of it

    struct Allocation {
        uint64_t handle = 0;  // release() / range() / map(); 0 = nothing allocated
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkDeviceSize offset = 0;
        VkDeviceSize size = 0;   // the range held (the request rounded up to kGranule)
        void* mapped = nullptr;  // host address of `offset` in a mapped pool
    };

    // Totals now plus the counts since the previous take_window() (the "GPU allocator" log line).
    struct Stats {
        uint32_t pools = 0;
        uint64_t blocks = 0, block_bytes = 0, used_bytes = 0, free_bytes = 0, live = 0, largest_free = 0;
        uint64_t mapped_block_bytes = 0;  // blocks with a host mapping (mapped pools and blocks mapped on demand)
        uint64_t allocs = 0, frees = 0;
        uint64_t reserve_blocks = 0;                // made ahead by the reserve thread
        uint64_t game_blocks = 0, game_block_ns = 0;  // made on the asking thread because the pool ran dry
        uint64_t freed_blocks = 0;
        uint64_t no_fit = 0;     // even a new block could not hold it (fence, alignment): dedicated instead
        uint64_t oversize = 0;   // larger than the kind's limit: dedicated
        uint64_t unpooled = 0;   // a memory type without a whole-block buffer: dedicated
        uint64_t queued_frees = 0, queued_free_bytes = 0, queued_free_ns = 0;  // dedicated memory freed by the thread
        uint64_t waited_grow = 0;  // found a pool dry, then took from the block another thread was making
        uint64_t kept = 0, kept_bytes = 0;      // released buffers' memory held for the next ones now
        uint64_t reused = 0, reused_bytes = 0;  // large buffers that took such memory (window)
        // Per pool: "buf t1 map: 3 x 16 MiB, used 40.1, free 7.9 (largest 4.0)" joined by "; ".
        std::string per_pool;
    };

    explicit GpuAllocator(VkContext& ctx);
    ~GpuAllocator();
    GpuAllocator(const GpuAllocator&) = delete;
    GpuAllocator& operator=(const GpuAllocator&) = delete;

    void start();     // the reserve thread
    void shutdown();  // stops it, frees queued memory and every block (caller: device idle)

    // A range for a resource with requirements `req` in memory type `mem_type`; `mapped`: a host-visible buffer the
    // CPU writes (the block is mapped). False: the caller allocates the resource on its own (dedicated).
    bool allocate(Kind kind, uint32_t mem_type, bool mapped, const VkMemoryRequirements& req, Allocation& out);
    // Gives a range back (its resource is destroyed and the GPU is done with it).
    void release(uint64_t handle);
    // The block's buffer over the whole range (TRANSFER_DST): GPU fills of a new resource's memory.
    bool range(uint64_t handle, VkBuffer& whole, VkDeviceSize& offset, VkDeviceSize& size) const;
    // Host address of a range of an unmapped pool (Private buffers read by the CPU after all: ray tracing instance
    // descriptors, diagnostics). Maps the whole block once; nullptr when its memory type is not host-visible.
    void* map(uint64_t handle);
    // Dedicated memory the runtime released: freed on the reserve thread (kind: VkContext::AllocKind for the log).
    void queue_free(VkDeviceMemory mem, VkDeviceSize bytes, uint8_t kind);
    // The same for a buffer's memory (allocated with the device-address flag): kept for the next large buffer of memory
    // type `mem_type` for a second or so, then freed.
    void release_buffer_memory(VkDeviceMemory mem, VkDeviceSize bytes, uint32_t mem_type, uint8_t kind);
    // Such memory of `need` to `most` bytes for a new buffer. Its contents are what the last buffer left.
    bool reuse_buffer_memory(uint32_t mem_type, VkDeviceSize need, VkDeviceSize most, VkDeviceMemory& mem,
                             VkDeviceSize& bytes);
    // Frees every empty block now and wakes the reserve thread for queued frees (onTrimMemory).
    void trim();

    Stats take_window();

private:
    struct Node;
    struct Block;
    struct Pool;
    Pool* pool(Kind kind, uint32_t type, bool mapped);
    std::unique_ptr<Block> make_block(Pool& p);
    void add_block_locked(Pool& p, std::unique_ptr<Block> b);
    void destroy_block(std::unique_ptr<Block> b);
    void reserve_main();
    void tick(bool trim_all);
    void run_queued_frees();
    static int64_t now_ns();

    VkContext& ctx_;
    static constexpr uint32_t kMaxTypes = 32;
    std::atomic<Pool*> pools_[2][2][kMaxTypes] = {};  // [kind][mapped][type], made on first use
    std::mutex pools_mtx_;                           // making a pool
    std::atomic<bool> running_{false};

    std::mutex thread_mtx_;
    std::condition_variable thread_cv_;
    bool stop_ = false;
    bool wake_ = false;
    bool trim_requested_ = false;
    std::thread thread_;

    struct QueuedFree {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize bytes = 0;
        uint8_t kind = 0;
    };
    std::mutex free_mtx_;
    std::vector<QueuedFree> queued_;
    void free_kept(const std::vector<KeptMemory::Piece>& gone);  // onto the queue of the reserve thread
    std::mutex kept_mtx_;
    KeptMemory kept_;
    uint64_t w_reused_ = 0, w_reused_bytes_ = 0;

    // Window counters that are not per pool.
    std::atomic<uint64_t> w_oversize_{0}, w_unpooled_{0}, w_queued_frees_{0}, w_queued_free_bytes_{0},
        w_queued_free_ns_{0};
};

}  // namespace machlator::gfx::vk
