#include "gpu_allocator.hpp"

#include <pthread.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>

#include "../../core/logger.hpp"
#include "../../core/thread_annotations.hpp"

namespace machlator::gfx::vk {
namespace {
constexpr const char* kTag = "MLR_VK";

// Per kind: block size, the largest range handed out (larger: dedicated) and the free space a pool in use keeps
// ready (the reserve thread makes the next block below it). Buffers are small (Private ones avg ~120 KiB in log
// 065256) and many; images are fewer and larger. Device memory on KGSL is real RAM from the allocation on, so free
// space inside blocks costs as much as used space: 0.1.227 (blocks 32 / 64 MiB, up to 8 / 32 MiB, reserve 8 / 32 MiB)
// held 200-660 MiB free in its blocks (log 065256). Larger resources keep a dedicated allocation; the per-call cost
// that pooling saves matters little next to their size.
struct KindLimits {
    VkDeviceSize block, max_alloc, low_water;
};
constexpr KindLimits kLimits[2] = {
    {16ULL << 20, 2ULL << 20, 4ULL << 20},  // kLinear
    {32ULL << 20, 8ULL << 20, 8ULL << 20},  // kOptimal
};
constexpr int64_t kActiveNs = 10'000'000'000LL;    // a pool allocated from this recently is "in use"
constexpr int64_t kIdleBlockNs = 4'000'000'000LL;  // an empty block older than this is freed (unless needed)
constexpr int64_t kTickNs = 500'000'000LL;          // the reserve thread looks at the pools at least this often
// Released buffers' own memory kept for the next ones (kept_memory.hpp): a frame of Unity's tessellation buffers is about
// 50-60 MiB, and a busy GPU gives two or three frames back at once: with a fixed 96 MiB every sixth buffer still went to
// the kernel (0.3.73, Valheim: 1.5 ms a frame to allocate, 0.6 ms to free). Everything kept goes back once nothing has
// asked for it this long, or at once when the phone runs low on memory (trim).
constexpr VkDeviceSize kKeptCap = 96ULL << 20;
constexpr VkDeviceSize kKeptMost = 256ULL << 20;  // the cap grows up to here for a game that needs it
constexpr int64_t kKeptNs = 1'500'000'000LL;

// TLSF classes: below 4 KiB one class per 256 B granule (first level 0), above that 16 classes per power of two.
constexpr unsigned kSlLog = 4;
constexpr unsigned kSl = 1u << kSlLog;
constexpr unsigned kMinLog = 8;  // log2(kGranule)
constexpr unsigned kSmallLog = kMinLog + kSlLog;
constexpr unsigned kFl = 24;  // sizes up to 2^(kSmallLog + kFl - 1): far beyond any block
static_assert((1u << kMinLog) == GpuAllocator::kGranule, "granule and class mapping disagree");

inline unsigned fls64(uint64_t v) { return 63u - static_cast<unsigned>(__builtin_clzll(v)); }
inline VkDeviceSize round_up(VkDeviceSize v, VkDeviceSize a) { return (v + a - 1) & ~(a - 1); }

void mapping(VkDeviceSize size, unsigned& fl, unsigned& sl) {
    if (size < (VkDeviceSize{1} << kSmallLog)) {
        fl = 0;
        sl = static_cast<unsigned>(size >> kMinLog);
        return;
    }
    const unsigned f = fls64(size);
    fl = f - kSmallLog + 1;
    sl = static_cast<unsigned>(size >> (f - kSlLog)) & (kSl - 1);
}
}  // namespace

struct GpuAllocator::Node {
    Block* block = nullptr;
    VkDeviceSize off = 0, size = 0;
    Node* prev_phys = nullptr;
    Node* next_phys = nullptr;
    Node* prev_free = nullptr;
    Node* next_free = nullptr;
    bool free = false;
    bool fence = false;  // the range below a 4 GiB boundary of the GPU address space: never handed out
};

struct GpuAllocator::Block {
    Pool* pool = nullptr;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    VkBuffer whole = VK_NULL_HANDLE;
    void* map = nullptr;
    bool mapped_on_demand = false;
    VkDeviceSize size = 0;
    VkDeviceSize fence_bytes = 0;
    VkDeviceAddress gpu = 0;
    uint32_t live = 0;
    int64_t empty_since_ns = 0;
    Node* first = nullptr;
    // Everything below is guarded by the pool's mtx.
    size_t idx = 0;               // position in Pool::blocks
    VkDeviceSize free_bytes = 0;  // free ranges of this block (the fence excluded)
    // TLSF free lists of this block. Each block has its own so that a pool can choose WHICH block serves a request:
    // with one set of lists for the whole pool (0.1.227-0.1.228) ranges came from whichever block freed one last, a
    // few long-lived resources ended up in every block and no block ever emptied: 26 blocks of 16 MiB held 52 MiB of
    // Private buffers and 364 MiB free (log 072111, 07:24:26).
    uint32_t fl_bitmap = 0;
    uint32_t sl_bitmap[kFl] = {};
    Node* heads[kFl][kSl] = {};
};

struct GpuAllocator::Pool {
    std::mutex mtx;
    // Held while a block is made for this pool (a game thread that found it dry, or the reserve thread): a thread
    // that finds the pool dry waits for the block being made and takes from it instead of making one of its own.
    // In 0.1.227 every thread of a loading burst made its own block: 16 blocks in one window, most of them left
    // nearly empty (log 065256). Lock order: grow_mtx, then mtx.
    std::mutex grow_mtx;
    Kind kind = kLinear;
    uint32_t type = 0;
    bool mapped = false;
    bool host_visible = false;  // the memory type can be mapped (map() of an unmapped pool)
    KindLimits lim{};
    // Ordered by free space, fullest first: a request takes the fullest block it fits in (as VMA does), so blocks
    // that hold little drain and get freed. Kept ordered by reorder() after every change of a block's free space.
    std::vector<std::unique_ptr<Block>> blocks MLR_GUARDED_BY(mtx);
    std::vector<Node*> spare_nodes MLR_GUARDED_BY(mtx);
    VkDeviceSize block_bytes MLR_GUARDED_BY(mtx) = 0;
    VkDeviceSize free_bytes MLR_GUARDED_BY(mtx) = 0;
    VkDeviceSize used_bytes MLR_GUARDED_BY(mtx) = 0;
    uint64_t live MLR_GUARDED_BY(mtx) = 0;
    int64_t last_alloc_ns MLR_GUARDED_BY(mtx) = 0;
    bool disabled MLR_GUARDED_BY(mtx) = false;  // no whole-block buffer on this memory type
    // Window counters.
    uint64_t w_allocs MLR_GUARDED_BY(mtx) = 0, w_frees MLR_GUARDED_BY(mtx) = 0;
    uint64_t w_reserve_blocks MLR_GUARDED_BY(mtx) = 0, w_game_blocks MLR_GUARDED_BY(mtx) = 0;
    uint64_t w_game_block_ns MLR_GUARDED_BY(mtx) = 0, w_freed_blocks MLR_GUARDED_BY(mtx) = 0;
    uint64_t w_no_fit MLR_GUARDED_BY(mtx) = 0;
    uint64_t w_waited_grow MLR_GUARDED_BY(mtx) = 0;  // found it dry, then took from a block another thread made

    Node* new_node() MLR_REQUIRES(mtx) {
        if (spare_nodes.empty()) return new Node{};
        Node* n = spare_nodes.back();
        spare_nodes.pop_back();
        *n = Node{};
        return n;
    }
    void drop_node(Node* n) MLR_REQUIRES(mtx) { spare_nodes.push_back(n); }

    // Free lists: those of the node's block.
    void insert_free(Node* n) MLR_REQUIRES(mtx) {
        Block& b = *n->block;
        unsigned fl = 0, sl = 0;
        mapping(n->size, fl, sl);
        n->free = true;
        n->prev_free = nullptr;
        n->next_free = b.heads[fl][sl];
        if (n->next_free) n->next_free->prev_free = n;
        b.heads[fl][sl] = n;
        b.fl_bitmap |= 1u << fl;
        b.sl_bitmap[fl] |= 1u << sl;
    }
    void remove_free(Node* n) MLR_REQUIRES(mtx) {
        Block& b = *n->block;
        unsigned fl = 0, sl = 0;
        mapping(n->size, fl, sl);
        if (n->prev_free) {
            n->prev_free->next_free = n->next_free;
        } else {
            b.heads[fl][sl] = n->next_free;
        }
        if (n->next_free) n->next_free->prev_free = n->prev_free;
        n->prev_free = n->next_free = nullptr;
        n->free = false;
        if (!b.heads[fl][sl]) {
            b.sl_bitmap[fl] &= ~(1u << sl);
            if (!b.sl_bitmap[fl]) b.fl_bitmap &= ~(1u << fl);
        }
    }
    // A free range of block `b` of at least `need` bytes (good fit: the first non-empty class whose every range is
    // large enough).
    static Node* find_free(const Block& b, VkDeviceSize need) {
        if (need >= (VkDeviceSize{1} << kSmallLog)) need += (VkDeviceSize{1} << (fls64(need) - kSlLog)) - 1;
        unsigned fl = 0, sl = 0;
        mapping(need, fl, sl);
        if (fl >= kFl) return nullptr;
        uint32_t slm = b.sl_bitmap[fl] & (~0u << sl);
        if (!slm) {
            const uint32_t flm = fl + 1 < kFl ? b.fl_bitmap & (~0u << (fl + 1)) : 0;
            if (!flm) return nullptr;
            fl = static_cast<unsigned>(__builtin_ctz(flm));
            slm = b.sl_bitmap[fl];
        }
        return b.heads[fl][static_cast<unsigned>(__builtin_ctz(slm))];
    }
    // Moves block `b` to its place after its free space changed (one element out of order: an insertion step).
    void reorder(Block* b) MLR_REQUIRES(mtx) {
        size_t i = b->idx;
        while (i > 0 && blocks[i - 1]->free_bytes > blocks[i]->free_bytes) {
            std::swap(blocks[i - 1], blocks[i]);
            blocks[i]->idx = i;
            --i;
        }
        while (i + 1 < blocks.size() && blocks[i + 1]->free_bytes < blocks[i]->free_bytes) {
            std::swap(blocks[i + 1], blocks[i]);
            blocks[i]->idx = i;
            ++i;
        }
        blocks[i]->idx = i;
    }
    void reindex() MLR_REQUIRES(mtx) {
        for (size_t i = 0; i < blocks.size(); ++i) blocks[i]->idx = i;
    }
    // Splits `n` (not in a free list) at `at` bytes; returns the upper part (not in a free list either).
    Node* split(Node* n, VkDeviceSize at) MLR_REQUIRES(mtx) {
        Node* m = new_node();
        m->block = n->block;
        m->off = n->off + at;
        m->size = n->size - at;
        n->size = at;
        m->prev_phys = n;
        m->next_phys = n->next_phys;
        if (m->next_phys) m->next_phys->prev_phys = m;
        n->next_phys = m;
        return m;
    }
    // A range of `size` bytes at `align` from the fullest block that has one; the block's free space and place are
    // updated.
    Node* take(VkDeviceSize size, VkDeviceSize align) MLR_REQUIRES(mtx) {
        const VkDeviceSize need = size + (align > kGranule ? align - kGranule : 0);
        Node* n = nullptr;
        for (const auto& b : blocks) {
            if (b->free_bytes < size) continue;
            if ((n = find_free(*b, need)) != nullptr) break;
        }
        if (!n) return nullptr;
        Block* blk = n->block;
        remove_free(n);
        const VkDeviceSize pad = round_up(n->off, align) - n->off;
        if (pad) {
            Node* rest = split(n, pad);
            insert_free(n);
            n = rest;
        }
        if (n->size > size) insert_free(split(n, size));
        blk->free_bytes -= n->size;
        reorder(blk);
        return n;
    }
    // Gives a range back to its block (coalesced with free neighbours); the block's free space and place are updated.
    void give(Node* n) MLR_REQUIRES(mtx) {
        Block* blk = n->block;
        blk->free_bytes += n->size;
        if (n->prev_phys && n->prev_phys->free) {
            Node* a = n->prev_phys;
            remove_free(a);
            a->size += n->size;
            a->next_phys = n->next_phys;
            if (a->next_phys) a->next_phys->prev_phys = a;
            drop_node(n);
            n = a;
        }
        if (n->next_phys && n->next_phys->free) {
            Node* b = n->next_phys;
            remove_free(b);
            n->size += b->size;
            n->next_phys = b->next_phys;
            if (n->next_phys) n->next_phys->prev_phys = n;
            drop_node(b);
        }
        insert_free(n);
        reorder(blk);
    }
    VkDeviceSize largest_free() MLR_REQUIRES(mtx) {
        VkDeviceSize best = 0;
        for (const auto& b : blocks) {
            if (!b->fl_bitmap || b->free_bytes <= best) continue;
            const unsigned fl = fls64(b->fl_bitmap);
            for (unsigned sl = 0; sl < kSl; ++sl) {
                for (Node* n = b->heads[fl][sl]; n; n = n->next_free) best = std::max(best, n->size);
            }
        }
        return best;
    }
};

int64_t GpuAllocator::now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

GpuAllocator::GpuAllocator(VkContext& ctx) : ctx_(ctx) {}

GpuAllocator::~GpuAllocator() { shutdown(); }

void GpuAllocator::start() {
    if (running_.exchange(true)) return;
    {
        std::lock_guard lk(thread_mtx_);
        stop_ = false;
    }
    {
        std::lock_guard lk(kept_mtx_);
        kept_.set_cap(kKeptCap, kKeptMost);
    }
    thread_ = std::thread([this] { reserve_main(); });
    MLR_LOGI(kTag, "GPU allocator (M1): on | buffers in %llu MiB blocks (up to %llu MiB each, %llu MiB kept free in a "
             "pool in use), images in %llu MiB blocks (up to %llu MiB, %llu MiB kept free) | blocks made and freed on "
             "thread mlr-gpu-reserve",
             static_cast<unsigned long long>(kLimits[kLinear].block >> 20),
             static_cast<unsigned long long>(kLimits[kLinear].max_alloc >> 20),
             static_cast<unsigned long long>(kLimits[kLinear].low_water >> 20),
             static_cast<unsigned long long>(kLimits[kOptimal].block >> 20),
             static_cast<unsigned long long>(kLimits[kOptimal].max_alloc >> 20),
             static_cast<unsigned long long>(kLimits[kOptimal].low_water >> 20));
}

void GpuAllocator::shutdown() {
    if (!running_.exchange(false)) return;
    {
        std::lock_guard lk(thread_mtx_);
        stop_ = true;
    }
    thread_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    std::vector<KeptMemory::Piece> gone;
    {
        std::lock_guard lk(kept_mtx_);
        kept_.clear(gone);
    }
    for (const KeptMemory::Piece& p : gone) {
        ctx_.free_device_memory(reinterpret_cast<VkDeviceMemory>(p.mem), p.bytes, VkContext::kAllocBuffer);
    }
    run_queued_frees();
    for (auto& by_kind : pools_) {
        for (auto& by_map : by_kind) {
            for (auto& slot : by_map) {
                Pool* p = slot.exchange(nullptr);
                if (!p) continue;
                std::vector<std::unique_ptr<Block>> blocks;
                {
                    std::lock_guard lk(p->mtx);
                    blocks.swap(p->blocks);
                    for (auto& b : blocks) {
                        for (Node* n = b->first; n;) {
                            Node* next = n->next_phys;
                            delete n;
                            n = next;
                        }
                        b->first = nullptr;
                    }
                    for (Node* n : p->spare_nodes) delete n;
                    p->spare_nodes.clear();
                }
                for (auto& b : blocks) destroy_block(std::move(b));
                delete p;
            }
        }
    }
}

GpuAllocator::Pool* GpuAllocator::pool(Kind kind, uint32_t type, bool mapped) {
    std::atomic<Pool*>& slot = pools_[kind][mapped ? 1 : 0][type];
    Pool* p = slot.load(std::memory_order_acquire);
    if (p) return p;
    std::lock_guard lk(pools_mtx_);
    p = slot.load(std::memory_order_acquire);
    if (p) return p;
    p = new Pool();
    p->kind = kind;
    p->type = type;
    p->mapped = mapped;
    p->host_visible = (ctx_.memory_type_flags(type) & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;
    p->lim = kLimits[kind];
    slot.store(p, std::memory_order_release);
    return p;
}

std::unique_ptr<GpuAllocator::Block> GpuAllocator::make_block(Pool& p) {
    VkDevice dev = ctx_.device();
    auto b = std::make_unique<Block>();
    b->pool = &p;
    b->size = p.lim.block;
    if (!ctx_.allocate_pool_block(b->size, p.type, b->mem)) return nullptr;
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = b->size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                (ctx_.supports_bda() ? VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT : 0);
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkMemoryRequirements req{};
    bool ok = vkCreateBuffer(dev, &bci, nullptr, &b->whole) == VK_SUCCESS;
    if (ok) {
        vkGetBufferMemoryRequirements(dev, b->whole, &req);
        ok = (req.memoryTypeBits & (1u << p.type)) && req.size <= b->size &&
             vkBindBufferMemory(dev, b->whole, b->mem, 0) == VK_SUCCESS;
    }
    if (ok && p.mapped) {
        ok = vkMapMemory(dev, b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) == VK_SUCCESS && b->map;
        if (!ok) {
            MLR_LOGE(kTag, "GPU allocator: vkMapMemory of a %llu MiB block of memory type %u failed",
                     static_cast<unsigned long long>(b->size >> 20), p.type);
        }
    }
    if (!ok) {
        if (b->whole == VK_NULL_HANDLE || !(req.memoryTypeBits & (1u << p.type)) || req.size > b->size) {
            std::lock_guard lk(p.mtx);
            if (!p.disabled) {
                p.disabled = true;
                MLR_LOGW(kTag, "GPU allocator: no whole-block buffer on memory type %u (bits 0x%x, size %llu): %s of "
                         "that type keep their own allocation", p.type, req.memoryTypeBits,
                         static_cast<unsigned long long>(req.size), p.kind == kLinear ? "buffers" : "images");
            }
        }
        if (b->whole != VK_NULL_HANDLE) vkDestroyBuffer(dev, b->whole, nullptr);
        ctx_.free_pool_block(b->mem, b->size, false);
        return nullptr;
    }
    if (ctx_.supports_bda()) {
        VkBufferDeviceAddressInfo ai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        ai.buffer = b->whole;
        b->gpu = vkGetBufferDeviceAddress(dev, &ai);
    }
    return b;
}

void GpuAllocator::add_block_locked(Pool& p, std::unique_ptr<Block> b) MLR_NO_THREAD_SAFETY_ANALYSIS {
    // Caller holds p.mtx.
    Block* blk = b.get();
    Node* n = p.new_node();
    n->block = blk;
    n->off = 0;
    n->size = blk->size;
    blk->first = n;
    // A 4 GiB boundary of the GPU address space inside the block: the granule below it is a fence, so no range
    // spans it (the shaders' pointer guard works on the two 32-bit halves of an address).
    if (blk->gpu != 0) {
        constexpr VkDeviceAddress k4G = VkDeviceAddress{1} << 32;
        const VkDeviceAddress hi = blk->gpu + blk->size;
        const VkDeviceAddress boundary = (hi - 1) & ~(k4G - 1);
        if (boundary > blk->gpu) {
            const VkDeviceSize at = boundary - blk->gpu;  // block memory is page-aligned: a multiple of kGranule
            Node* fence = n;
            if (at > kGranule) {
                fence = p.split(n, at - kGranule);
                p.insert_free(n);
            }
            if (fence->size > kGranule) p.insert_free(p.split(fence, kGranule));
            fence->fence = true;
            blk->fence_bytes = kGranule;
            MLR_LOGI(kTag, "GPU allocator: block of memory type %u at GPU 0x%llx crosses the 4 GiB boundary 0x%llx: "
                     "fenced", p.type, static_cast<unsigned long long>(blk->gpu),
                     static_cast<unsigned long long>(boundary));
        } else {
            p.insert_free(n);
        }
    } else {
        p.insert_free(n);
    }
    blk->empty_since_ns = now_ns();
    blk->free_bytes = blk->size - blk->fence_bytes;
    p.block_bytes += blk->size;
    p.free_bytes += blk->free_bytes;
    blk->idx = p.blocks.size();
    p.blocks.push_back(std::move(b));
    p.reorder(blk);
}

void GpuAllocator::destroy_block(std::unique_ptr<Block> b) {
    if (!b) return;
    VkDevice dev = ctx_.device();
    if (b->whole != VK_NULL_HANDLE) vkDestroyBuffer(dev, b->whole, nullptr);
    if (b->map) vkUnmapMemory(dev, b->mem);
    ctx_.free_pool_block(b->mem, b->size, b->map != nullptr);
}

bool GpuAllocator::allocate(Kind kind, uint32_t mem_type, bool mapped, const VkMemoryRequirements& req,
                            Allocation& out) {
    out = {};
    if (!running_.load(std::memory_order_relaxed) || mem_type >= kMaxTypes) return false;
    const KindLimits& lim = kLimits[kind];
    const VkDeviceSize size = round_up(std::max<VkDeviceSize>(1, req.size), kGranule);
    const VkDeviceSize align = std::max<VkDeviceSize>(kGranule, req.alignment);
    if (size > lim.max_alloc || (align & (align - 1)) != 0 || align > lim.block / 4) {
        w_oversize_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    Pool& p = *pool(kind, mem_type, mapped);
    const int64_t t0 = now_ns();
    bool wake = false;
    auto commit = [&](Node* n) MLR_NO_THREAD_SAFETY_ANALYSIS {  // caller holds p.mtx
        Block* b = n->block;
        ++b->live;
        ++p.live;
        p.used_bytes += n->size;
        p.free_bytes -= n->size;
        ++p.w_allocs;
        out.handle = reinterpret_cast<uint64_t>(n);
        out.memory = b->mem;
        out.offset = n->off;
        out.size = n->size;
        out.mapped = b->map ? static_cast<uint8_t*>(b->map) + n->off : nullptr;
        wake = p.free_bytes < p.lim.low_water;
    };
    {
        std::lock_guard lk(p.mtx);
        if (p.disabled) {
            w_unpooled_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        p.last_alloc_ns = t0;
        if (Node* n = p.take(size, align)) commit(n);
    }
    if (!out.handle) {
        // The pool ran dry before the reserve thread could refill it. One thread at a time makes a block; the others
        // wait here and first try the block the previous one made.
        std::lock_guard grow(p.grow_mtx);
        {
            std::lock_guard lk(p.mtx);
            if (Node* n = p.take(size, align)) {
                ++p.w_waited_grow;
                commit(n);
            }
        }
        if (!out.handle) {
            std::unique_ptr<Block> b = make_block(p);
            const int64_t t1 = now_ns();
            std::lock_guard lk(p.mtx);
            if (!b) {
                if (p.disabled) w_unpooled_.fetch_add(1, std::memory_order_relaxed);
                ++p.w_no_fit;
                return false;
            }
            ++p.w_game_blocks;
            p.w_game_block_ns += static_cast<uint64_t>(t1 - t0);
            add_block_locked(p, std::move(b));
            Node* n = p.take(size, align);
            if (!n) {
                ++p.w_no_fit;  // a fence or the alignment left no room even in a fresh block
                return false;
            }
            commit(n);
        }
    }
    if (wake) {
        {
            std::lock_guard lk(thread_mtx_);
            wake_ = true;
        }
        thread_cv_.notify_one();
    }
    return true;
}

void GpuAllocator::release(uint64_t handle) {
    if (!handle) return;
    Node* n = reinterpret_cast<Node*>(handle);
    Block* b = n->block;
    Pool& p = *b->pool;
    std::lock_guard lk(p.mtx);
    if (n->free || n->fence) {
        MLR_LOGE(kTag, "GPU allocator: release of a range that is %s (memory type %u, +0x%llx, %llu B): ignored",
                 n->free ? "already free" : "a fence", p.type, static_cast<unsigned long long>(n->off),
                 static_cast<unsigned long long>(n->size));
        return;
    }
    p.used_bytes -= n->size;
    p.free_bytes += n->size;
    --p.live;
    ++p.w_frees;
    if (--b->live == 0) b->empty_since_ns = now_ns();
    p.give(n);
}

bool GpuAllocator::range(uint64_t handle, VkBuffer& whole, VkDeviceSize& offset, VkDeviceSize& size) const {
    if (!handle) return false;
    const Node* n = reinterpret_cast<const Node*>(handle);
    // The range of a live allocation does not change; the block outlives it.
    whole = n->block->whole;
    offset = n->off;
    size = n->size;
    return whole != VK_NULL_HANDLE;
}

void* GpuAllocator::map(uint64_t handle) {
    if (!handle) return nullptr;
    Node* n = reinterpret_cast<Node*>(handle);
    Block* b = n->block;
    Pool& p = *b->pool;
    std::lock_guard lk(p.mtx);
    if (!b->map) {
        if (!p.host_visible) return nullptr;
        if (vkMapMemory(ctx_.device(), b->mem, 0, VK_WHOLE_SIZE, 0, &b->map) != VK_SUCCESS || !b->map) {
            b->map = nullptr;
            MLR_LOGW(kTag, "GPU allocator: mapping a %llu MiB block of memory type %u on demand failed",
                     static_cast<unsigned long long>(b->size >> 20), p.type);
            return nullptr;
        }
        b->mapped_on_demand = true;
        MLR_LOGI(kTag, "GPU allocator: a %llu MiB block of memory type %u mapped on demand (the CPU reads a Private "
                 "buffer in it)", static_cast<unsigned long long>(b->size >> 20), p.type);
    }
    return static_cast<uint8_t*>(b->map) + n->off;
}

void GpuAllocator::queue_free(VkDeviceMemory mem, VkDeviceSize bytes, uint8_t kind) {
    if (mem == VK_NULL_HANDLE) return;
    if (!running_.load(std::memory_order_relaxed)) {
        ctx_.free_device_memory(mem, bytes, kind);
        return;
    }
    {
        std::lock_guard lk(free_mtx_);
        queued_.push_back({mem, bytes, kind});
    }
    {
        std::lock_guard lk(thread_mtx_);
        wake_ = true;
    }
    thread_cv_.notify_one();
}

void GpuAllocator::release_buffer_memory(VkDeviceMemory mem, VkDeviceSize bytes, uint32_t mem_type, uint8_t kind) {
    if (mem == VK_NULL_HANDLE) return;
    if (!running_.load(std::memory_order_relaxed) || mem_type >= kMaxTypes) {
        queue_free(mem, bytes, kind);
        return;
    }
    std::vector<KeptMemory::Piece> gone;
    {
        std::lock_guard lk(kept_mtx_);
        kept_.keep({reinterpret_cast<uint64_t>(mem), bytes, mem_type, now_ns()}, gone);
    }
    free_kept(gone);
}

bool GpuAllocator::reuse_buffer_memory(uint32_t mem_type, VkDeviceSize need, VkDeviceSize most, VkDeviceMemory& mem,
                                       VkDeviceSize& bytes) {
    std::lock_guard lk(kept_mtx_);
    KeptMemory::Piece p;
    if (!kept_.take(mem_type, need, most, p)) return false;
    mem = reinterpret_cast<VkDeviceMemory>(p.mem);
    bytes = p.bytes;
    ++w_reused_;
    w_reused_bytes_ += p.bytes;
    return true;
}

void GpuAllocator::free_kept(const std::vector<KeptMemory::Piece>& gone) {
    for (const KeptMemory::Piece& p : gone) {
        queue_free(reinterpret_cast<VkDeviceMemory>(p.mem), p.bytes, VkContext::kAllocBuffer);
    }
}

void GpuAllocator::trim() {
    {
        std::lock_guard lk(thread_mtx_);
        trim_requested_ = true;
        wake_ = true;
    }
    thread_cv_.notify_one();
}

void GpuAllocator::run_queued_frees() {
    std::vector<QueuedFree> q;
    {
        std::lock_guard lk(free_mtx_);
        q.swap(queued_);
    }
    if (q.empty()) return;
    const int64_t t0 = now_ns();
    uint64_t bytes = 0;
    for (const QueuedFree& f : q) {
        ctx_.free_device_memory(f.mem, f.bytes, f.kind);
        bytes += f.bytes;
    }
    w_queued_frees_.fetch_add(q.size(), std::memory_order_relaxed);
    w_queued_free_bytes_.fetch_add(bytes, std::memory_order_relaxed);
    w_queued_free_ns_.fetch_add(static_cast<uint64_t>(now_ns() - t0), std::memory_order_relaxed);
}

void GpuAllocator::reserve_main() {
    pthread_setname_np(pthread_self(), "mlr-gpu-reserve");
    VkContext::mark_background_alloc_thread();
    for (;;) {
        bool trim_all = false;
        {
            UniqueLock lk(thread_mtx_);
            if (!stop_ && !wake_) {
                thread_cv_.wait_for(lk.std_lock(), std::chrono::nanoseconds(kTickNs));
            }
            if (stop_) break;
            wake_ = false;
            trim_all = trim_requested_;
            trim_requested_ = false;
        }
        {
            std::vector<KeptMemory::Piece> gone;
            {
                std::lock_guard lk(kept_mtx_);
                if (trim_all) {
                    kept_.clear(gone);
                } else {
                    kept_.expire(now_ns() - kKeptNs, gone);
                }
            }
            if (!gone.empty()) {
                std::lock_guard lk(free_mtx_);  // this thread frees them right below: no wake-up
                for (const KeptMemory::Piece& p : gone) {
                    queued_.push_back({reinterpret_cast<VkDeviceMemory>(p.mem), p.bytes, VkContext::kAllocBuffer});
                }
            }
        }
        run_queued_frees();
        tick(trim_all);
    }
}

// Grows pools in use that fell below their low-water mark and frees blocks that stayed empty (all of them on trim).
void GpuAllocator::tick(bool trim_all) {
    const int64_t now = now_ns();
    for (auto& by_kind : pools_) {
        for (auto& by_map : by_kind) {
            for (auto& slot : by_map) {
                Pool* pp = slot.load(std::memory_order_acquire);
                if (!pp) continue;
                Pool& p = *pp;
                bool grow = false;
                {
                    std::lock_guard lk(p.mtx);
                    const bool active = p.last_alloc_ns != 0 && now - p.last_alloc_ns < kActiveNs;
                    grow = !trim_all && active && !p.disabled && p.free_bytes < p.lim.low_water;
                }
                if (grow) {
                    std::lock_guard g(p.grow_mtx);
                    {
                        std::lock_guard lk(p.mtx);  // a game thread may have grown it meanwhile
                        grow = !p.disabled && p.free_bytes < p.lim.low_water;
                    }
                    std::unique_ptr<Block> b = grow ? make_block(p) : nullptr;
                    std::lock_guard lk(p.mtx);
                    if (b) {
                        ++p.w_reserve_blocks;
                        add_block_locked(p, std::move(b));
                    }
                }
                std::vector<std::unique_ptr<Block>> gone;
                {
                    std::lock_guard lk(p.mtx);
                    const bool active = p.last_alloc_ns != 0 && now - p.last_alloc_ns < kActiveNs;
                    for (auto& b : p.blocks) {
                        if (b->live != 0) continue;
                        if (!trim_all) {
                            if (now - b->empty_since_ns < kIdleBlockNs) continue;
                            // A pool in use keeps its low-water mark of free space.
                            if (active && p.free_bytes - (b->size - b->fence_bytes) < p.lim.low_water) continue;
                        }
                        for (Node* n = b->first; n;) {
                            Node* next = n->next_phys;
                            if (n->free) p.remove_free(n);
                            p.drop_node(n);
                            n = next;
                        }
                        b->first = nullptr;
                        p.block_bytes -= b->size;
                        p.free_bytes -= b->size - b->fence_bytes;
                        ++p.w_freed_blocks;
                        gone.push_back(std::move(b));
                    }
                    if (!gone.empty()) {
                        std::erase(p.blocks, nullptr);  // keeps the order of the others
                        p.reindex();
                    }
                }
                for (auto& b : gone) destroy_block(std::move(b));
            }
        }
    }
}

GpuAllocator::Stats GpuAllocator::take_window() {
    Stats s;
    for (auto& by_kind : pools_) {
        for (auto& by_map : by_kind) {
            for (auto& slot : by_map) {
                Pool* p = slot.load(std::memory_order_acquire);
                if (!p) continue;
                std::lock_guard lk(p->mtx);
                ++s.pools;
                s.blocks += p->blocks.size();
                s.block_bytes += p->block_bytes;
                s.used_bytes += p->used_bytes;
                s.free_bytes += p->free_bytes;
                s.live += p->live;
                s.largest_free = std::max<uint64_t>(s.largest_free, p->largest_free());
                for (const auto& b : p->blocks) {
                    if (b->map) s.mapped_block_bytes += b->size;
                }
                s.allocs += p->w_allocs;
                s.frees += p->w_frees;
                s.reserve_blocks += p->w_reserve_blocks;
                s.game_blocks += p->w_game_blocks;
                s.game_block_ns += p->w_game_block_ns;
                s.freed_blocks += p->w_freed_blocks;
                s.no_fit += p->w_no_fit;
                s.waited_grow += p->w_waited_grow;
                {
                    // Sparse: blocks holding live ranges but less than a quarter used (what fullest-first placement
                    // is meant to drain); empty: blocks with nothing live (freed after kIdleBlockNs).
                    unsigned sparse = 0, empty = 0;
                    for (const auto& b : p->blocks) {
                        if (b->live == 0) {
                            ++empty;
                        } else if (b->size - b->fence_bytes - b->free_bytes < b->size / 4) {
                            ++sparse;
                        }
                    }
                    char t[200];
                    std::snprintf(t, sizeof(t),
                                  "%s%s t%u%s: %zu x %llu MiB (%u sparse, %u empty), used %.1f, free %.1f "
                                  "(largest %.1f)",
                                  s.per_pool.empty() ? "" : "; ", p->kind == kLinear ? "buf" : "img", p->type,
                                  p->mapped ? " map" : "", p->blocks.size(),
                                  static_cast<unsigned long long>(p->lim.block >> 20), sparse, empty,
                                  static_cast<double>(p->used_bytes) / (1024.0 * 1024.0),
                                  static_cast<double>(p->free_bytes) / (1024.0 * 1024.0),
                                  static_cast<double>(p->largest_free()) / (1024.0 * 1024.0));
                    s.per_pool += t;
                }
                p->w_allocs = p->w_frees = p->w_reserve_blocks = p->w_game_blocks = p->w_game_block_ns = 0;
                p->w_freed_blocks = p->w_no_fit = p->w_waited_grow = 0;
            }
        }
    }
    s.oversize = w_oversize_.exchange(0, std::memory_order_relaxed);
    s.unpooled = w_unpooled_.exchange(0, std::memory_order_relaxed);
    s.queued_frees = w_queued_frees_.exchange(0, std::memory_order_relaxed);
    s.queued_free_bytes = w_queued_free_bytes_.exchange(0, std::memory_order_relaxed);
    s.queued_free_ns = w_queued_free_ns_.exchange(0, std::memory_order_relaxed);
    {
        std::lock_guard lk(kept_mtx_);
        s.kept = kept_.count();
        s.kept_bytes = kept_.bytes();
        s.reused = w_reused_;
        s.reused_bytes = w_reused_bytes_;
        w_reused_ = w_reused_bytes_ = 0;
    }
    return s;
}

}  // namespace machlator::gfx::vk
