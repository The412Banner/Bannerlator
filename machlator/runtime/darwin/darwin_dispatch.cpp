#include "darwin_abi.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <pthread.h>
#include <semaphore.h>
#include <thread>
#include <time.h>
#include <vector>

#include <algorithm>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "darwin_sync.hpp"
#include "thread_policy.hpp"

namespace machlator::darwin {

extern "C" void* darwin_NSConcreteMallocBlock[32];
extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" uint64_t darwin_mach_absolute_time();

namespace {

// Apple Block ABI layout
struct BlockDescriptor {
    unsigned long reserved;
    unsigned long size;
    void (*copy_helper)(void* dst, void* src);
    void (*dispose_helper)(void* src);
};

struct BlockLiteral {
    void* isa;
    int flags;
    int reserved;
    void (*invoke)(void*, ...);
    BlockDescriptor* descriptor;
};

// Block flags (Apple Block ABI / libclosure runtime.cpp).
constexpr int kBlockDeallocating = 0x0001;
constexpr int kBlockRefcountMask = 0xfffe;
constexpr int kBlockNeedsFree = 1 << 24;
constexpr int kBlockHasCopyDispose = 1 << 25;
constexpr int kBlockIsGlobal = 1 << 28;

// __block variable storage. The compiler emits these on the stack; the first Block_copy of a block
// capturing one moves it to the heap (_Block_object_assign BLOCK_FIELD_IS_BYREF) and points both copies'
// `forwarding` at the heap one, which every access goes through. Without that move a copied block keeps
// pointing into a dead stack frame (crash seen in a MTLCommandBuffer completion handler).
struct Byref {
    void* isa;
    Byref* forwarding;
    int32_t flags;  // BLOCK_BYREF_* | refcount (same bit layout as block flags)
    uint32_t size;
};
struct ByrefCopyDispose {
    void (*keep)(Byref* dst, Byref* src);
    void (*destroy)(Byref*);
};
constexpr int kByrefLayoutExtended = 1 << 28;
constexpr int kByrefHasCopyDispose = 1 << 25;
constexpr int kByrefNeedsFree = 1 << 24;

// _Block_object_assign / _dispose field kinds.
constexpr int kFieldIsObject = 3;
constexpr int kFieldIsBlock = 7;
constexpr int kFieldIsByref = 8;
constexpr int kFieldIsWeak = 16;
constexpr int kByrefCaller = 128;

void* block_copy_impl(void* blk_raw);
void block_release_impl(void* blk_raw);

// Adds 2 to the refcount bits unless saturated; returns the new flags.
int32_t latching_incr(int32_t* where) {
    int32_t old = __atomic_load_n(where, __ATOMIC_RELAXED);
    for (;;) {
        if ((old & kBlockRefcountMask) == kBlockRefcountMask) return old;
        if (__atomic_compare_exchange_n(where, &old, old + 2, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return old + 2;
    }
}
// Subtracts 2; returns true when the count dropped to zero (caller frees).
bool latching_decr_is_zero(int32_t* where) {
    int32_t old = __atomic_load_n(where, __ATOMIC_RELAXED);
    for (;;) {
        if ((old & kBlockRefcountMask) == kBlockRefcountMask) return false;  // saturated: immortal
        if ((old & kBlockRefcountMask) == 0) return false;                  // underflow: ignore
        int32_t nv = old - 2;
        bool zero = false;
        if ((old & kBlockRefcountMask) == 2) {
            nv = old - 1;  // keep the count bits at 0..1: mark deallocating
            zero = true;
        }
        if (__atomic_compare_exchange_n(where, &old, nv, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) return zero;
    }
}

void* byref_copy(void* arg) {
    auto* src = static_cast<Byref*>(arg);
    if (!src) return nullptr;
    Byref* fwd = src->forwarding ? src->forwarding : src;
    if ((__atomic_load_n(&fwd->flags, __ATOMIC_ACQUIRE) & kBlockRefcountMask) == 0) {
        // Stack byref: move it to the heap. Refcount 2 = one for the caller, one for the stack copy.
        auto* copy = static_cast<Byref*>(std::malloc(src->size));
        copy->isa = nullptr;
        copy->flags = src->flags | kByrefNeedsFree | 4;
        copy->forwarding = copy;
        src->forwarding = copy;
        copy->size = src->size;
        if (src->flags & kByrefHasCopyDispose) {
            auto* s2 = reinterpret_cast<ByrefCopyDispose*>(src + 1);
            auto* c2 = reinterpret_cast<ByrefCopyDispose*>(copy + 1);
            c2->keep = s2->keep;
            c2->destroy = s2->destroy;
            if (src->flags & kByrefLayoutExtended) {
                *reinterpret_cast<const char**>(c2 + 1) = *reinterpret_cast<const char* const*>(s2 + 1);
            }
            s2->keep(copy, src);
        } else {
            std::memmove(copy + 1, src + 1, src->size - sizeof(Byref));
        }
        return copy;
    }
    if (fwd->flags & kByrefNeedsFree) latching_incr(&fwd->flags);
    return fwd;
}

void byref_release(void* arg) {
    auto* b = static_cast<Byref*>(arg);
    if (!b) return;
    b = b->forwarding ? b->forwarding : b;
    if (!(b->flags & kByrefNeedsFree)) return;  // still on the stack
    if (latching_decr_is_zero(&b->flags)) {
        if (b->flags & kByrefHasCopyDispose) {
            reinterpret_cast<ByrefCopyDispose*>(b + 1)->destroy(b);
        }
        std::free(b);
    }
}

void* block_copy_impl(void* blk_raw) {
    auto* blk = static_cast<BlockLiteral*>(blk_raw);
    if (!blk) return nullptr;
    if (blk->flags & kBlockNeedsFree) {  // already on the heap: share it
        latching_incr(&blk->flags);
        return blk;
    }
    if (blk->flags & kBlockIsGlobal) return blk;
    const size_t sz = blk->descriptor ? blk->descriptor->size : sizeof(BlockLiteral);
    auto* copy = static_cast<BlockLiteral*>(std::malloc(std::max(sz, sizeof(BlockLiteral))));
    std::memmove(copy, blk, sz);
    copy->isa = darwin_NSConcreteMallocBlock;  // libclosure _Block_copy: the heap copy is a malloc block
    copy->flags &= ~(kBlockRefcountMask | kBlockDeallocating);
    copy->flags |= kBlockNeedsFree | 2;  // refcount 1
    if ((blk->flags & kBlockHasCopyDispose) && blk->descriptor && blk->descriptor->copy_helper) {
        blk->descriptor->copy_helper(copy, blk);
    }
    return copy;
}

void block_release_impl(void* blk_raw) {
    auto* blk = static_cast<BlockLiteral*>(blk_raw);
    if (!blk || (blk->flags & kBlockIsGlobal) || !(blk->flags & kBlockNeedsFree)) return;
    if (latching_decr_is_zero(&blk->flags)) {
        if ((blk->flags & kBlockHasCopyDispose) && blk->descriptor && blk->descriptor->dispose_helper) {
            blk->descriptor->dispose_helper(blk);
        }
        std::free(blk);
    }
}

// libdispatch drains an autorelease pool around the blocks it runs; objects the block autoreleases die here.
void invoke_and_release_block(void* blk_raw) {
    objc::AutoreleasePoolScope pool;
    auto* blk = static_cast<BlockLiteral*>(blk_raw);
    if (blk && blk->invoke) {
        blk->invoke(blk);
    }
    block_release_impl(blk);
}

// Dispatch objects are host ObjC objects (as on macOS, where dispatch_retain / dispatch_release are objc_retain /
// objc_release for OS objects): one reference count whichever API the game uses. Until 0.1.95 they were plain
// `new` allocations and dispatch_release did nothing, so every semaphore and every dispatch_data (one copy of each
// shader library the game loads) stayed for ever.
objc::ObjcClass* dispatch_class(const char* name, size_t size) {
    return objc::register_class(name, objc::lookup_class("NSObject"), size);
}

void* clone_block_for_async(void* blk_raw) { return block_copy_impl(blk_raw); }

// Concurrent queues grow like GCD's overcommitting root queues: when every worker is busy (e.g. a block
// that sleeps in a loop, like CP2077's controller-assignment waiter at 0x100030aa0) a new worker is
// started, up to kMaxConcurrentWorkers. A fixed pool of 4 let long-running blocks starve the rest.
constexpr size_t kMaxConcurrentWorkers = 64;

struct DispatchQueue;
// The queue whose worker this thread is (nullptr on any other thread), and the serial queue this thread holds through
// dispatch_sync while it runs the block (run_sync): a dispatch_sync onto either from here runs inline.
thread_local DispatchQueue* t_worker_of_queue = nullptr;
// Innermost first: dispatch_sync on A, inside it on B, inside it on A again must also run inline.
struct SyncHold {
    DispatchQueue* q;
    const SyncHold* outer;
};
thread_local const SyncHold* t_sync_holding = nullptr;
bool sync_holds(const DispatchQueue* q) {
    for (const SyncHold* h = t_sync_holding; h; h = h->outer) {
        if (h->q == q) return true;
    }
    return false;
}

struct QueueTask {
    void* block = nullptr;  // heap copy
    bool barrier = false;   // runs alone on its concurrent queue, after everything queued before it
};

struct DispatchQueue : objc::ObjcObject {
    std::string label;
    bool serial = true;
    std::mutex mtx;
    std::condition_variable cv;       // workers
    std::condition_variable sync_cv;  // dispatch_sync callers on a concurrent queue, waiting for a barrier to pass
    std::deque<QueueTask> tasks;
    bool stop = false;
    // All guarded by mtx.
    size_t running = 0;          // blocks being run now, dispatch_sync work of a concurrent queue included
    size_t barriers_queued = 0;  // barriers waiting in `tasks`
    bool barrier_running = false;
    int suspend_count = 0;  // dispatch_suspend, or created inactive
    bool inactive = false;  // created with dispatch_queue_attr_make_initially_inactive, not activated yet
    size_t idle = 0;  // workers waiting for a task (guarded by mtx)
    std::vector<std::thread> workers;
    // A dispatch_sync gave up waiting for its turn (run_sync): until the worker finishes the block it is in, further
    // dispatch_sync calls run inline at once instead of waiting out the same block again.
    std::atomic<bool> sync_stuck{false};

    DispatchQueue(std::string lbl, bool is_serial, size_t num_workers)
        : label(std::move(lbl)), serial(is_serial) {
        std::lock_guard lock(mtx);
        for (size_t i = 0; i < num_workers; ++i) {
            workers.emplace_back([this]() { worker_loop(); });
        }
    }

    ~DispatchQueue() {
        {
            std::lock_guard lock(mtx);
            stop = true;
        }
        cv.notify_all();
        for (auto& w : workers) {
            if (w.joinable()) w.join();
        }
    }

    bool can_take() const {  // under mtx
        if (tasks.empty() || suspend_count > 0 || barrier_running) return false;
        return !tasks.front().barrier || running == 0;
    }

    void wake_all() {
        cv.notify_all();
        sync_cv.notify_all();
    }

    void enqueue(void* copied_block, bool barrier = false) {
        {
            std::lock_guard lock(mtx);
            barrier = barrier && !serial;  // a serial queue runs every block alone already
            tasks.push_back({copied_block, barrier});
            if (barrier) ++barriers_queued;
            // Blocks held back by a barrier or a suspended queue need no more workers.
            if (!serial && barriers_queued == 0 && !barrier_running && suspend_count == 0 && idle < tasks.size() &&
                workers.size() < kMaxConcurrentWorkers) {
                workers.emplace_back([this]() { worker_loop(); });
                MLR_LOGI("MLR_GCD", "Queue '%s': all %zu workers busy, started worker #%zu (pending=%zu)",
                         label.c_str(), workers.size() - 1, workers.size(), tasks.size());
            }
        }
        cv.notify_one();
    }

    void worker_loop() {
        // A worker is started by whichever thread enqueues; a frame thread is bound to the fastest cores
        // (thread_placement.hpp), and the worker would inherit the binding without being one.
        reset_inherited_affinity();
        // A name of its own: a thread inherits its creator's ("GameThread", "RenderThread" ...), and the ADPF thread
        // scan (perf_hint.cpp) picks the game's frame threads by name. The game may rename it from a block.
        pthread_setname_np(pthread_self(), "mlr-gcd");
        t_worker_of_queue = this;
        bool ran = false;
        QueueTask task;
        while (true) {
            {
                std::unique_lock lock(mtx);
                if (ran) finish_locked(task.barrier);
                ++idle;
                cv.wait(lock, [this]() { return stop || can_take(); });
                --idle;
                if (!can_take()) return;  // stop, and nothing left to run
                task = tasks.front();
                tasks.pop_front();
                ++running;
                if (task.barrier) {
                    --barriers_queued;
                    barrier_running = true;
                }
            }
            ran = true;
            invoke_and_release_block(task.block);
            if (sync_stuck.load(std::memory_order_relaxed)) sync_stuck.store(false, std::memory_order_relaxed);
        }
    }

    // A block ended (under mtx): whoever a barrier held back may go on.
    void finish_locked(bool barrier) {
        --running;
        if (barrier) barrier_running = false;
        if (barrier || (running == 0 && barriers_queued > 0)) wake_all();
    }
};

// Stage 2 (audit D1): a FutexSemaphore (darwin_sync.hpp): signal with nobody waiting is one atomic operation, a wait
// with a free count one CAS, a signal hands its count to ONE waiter. `legacy` keeps the pre-stage-2 mutex + condition
// variable (Runtime A/B "old", or an initial value outside 0..INT32_MAX, which the futex word cannot hold).
struct DispatchSemaphore : objc::ObjcObject {
    DispatchSemaphore(long value, bool legacy_path)
        : count(value),
          fsem(*FutexSemaphore::take(legacy_path ? 0 : static_cast<int32_t>(value), SemKind::Dispatch)),
          legacy(legacy_path) {}
    ~DispatchSemaphore() { FutexSemaphore::give_back(&fsem); }
    // Legacy path.
    std::mutex mtx;
    std::condition_variable cv;
    long count = 0;
    // Futex path. Not part of the object: a program may release the semaphore as soon as its wait returns, while the
    // thread that signalled it is still inside signal().
    FutexSemaphore& fsem;
    const bool legacy;
};

struct DispatchData : objc::ObjcObject {
    std::vector<uint8_t> bytes;
    void* destructor = nullptr;  // copied block the creator passed: runs once, when the data object is destroyed
    ~DispatchData() {
        if (auto* blk = static_cast<BlockLiteral*>(destructor)) {
            if (blk->invoke) blk->invoke(blk);
            block_release_impl(blk);
        }
    }
};

objc::ObjcClass* queue_class() {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_queue", sizeof(DispatchQueue));
    return cls;
}

// Queues live for the whole run: their worker threads use the object, and libdispatch itself keeps a released queue
// alive until its blocks finished. The extra reference keeps release from ever destroying one.
DispatchQueue* make_queue(const char* label, bool is_serial, size_t num_workers) {
    auto* q = objc::make_object<DispatchQueue>(queue_class(), std::string(label ? label : "anon"), is_serial,
                                               num_workers);
    objc::retain_object(q);
    return q;
}

// Label of a dispatch object for the log: queues have one, anything else (semaphore, source, ...) is named by kind.
const char* dispatch_object_label(void* obj) {
    if (!obj) return "NULL";
    if (obj == darwin_dispatch_main_q) return "main queue";
    auto* o = static_cast<objc::ObjcObject*>(obj);
    if (o->isa == queue_class()) return static_cast<DispatchQueue*>(obj)->label.c_str();
    return "(not a queue)";
}

DispatchQueue& get_global_queue_singleton() {
    static DispatchQueue* q = make_queue("com.machlator.global", false, 4);
    return *q;
}

}  // namespace

// Global ABI symbols for Blocks and GCD main queue
extern "C" void* darwin_NSConcreteGlobalBlock[32] = {};
extern "C" void* darwin_NSConcreteStackBlock[32] = {};
extern "C" void* darwin_NSConcreteMallocBlock[32] = {};
extern "C" uint8_t darwin_dispatch_main_q[256] = {};

extern "C" void* darwin_Block_copy(void* blk) {
    return block_copy_impl(blk);
}

extern "C" void darwin_Block_release(void* blk) {
    block_release_impl(blk);
}

// Called by compiler-generated block / byref copy helpers.
extern "C" void darwin_Block_object_assign(void* dst, const void* src, int flags) {
    if (!dst) return;
    auto* out = static_cast<void**>(dst);
    void* obj = const_cast<void*>(src);
    switch (flags & (kFieldIsObject | kFieldIsBlock | kFieldIsByref | kFieldIsWeak | kByrefCaller)) {
        case kFieldIsObject:
            objc::retain_object(static_cast<objc::ObjcObject*>(obj));
            *out = obj;
            break;
        case kFieldIsBlock:
            *out = block_copy_impl(obj);
            break;
        case kFieldIsByref:
        case kFieldIsByref | kFieldIsWeak:
            *out = byref_copy(obj);
            break;
        default:  // kByrefCaller variants (inside byref keep helpers) and weak objects: plain store
            *out = obj;
            break;
    }
}

extern "C" void darwin_Block_object_dispose(const void* object, int flags) {
    void* obj = const_cast<void*>(object);
    switch (flags & (kFieldIsObject | kFieldIsBlock | kFieldIsByref | kFieldIsWeak | kByrefCaller)) {
        case kFieldIsByref:
        case kFieldIsByref | kFieldIsWeak:
            byref_release(obj);
            break;
        case kFieldIsBlock:
            block_release_impl(obj);
            break;
        case kFieldIsObject:
            objc::release_object(static_cast<objc::ObjcObject*>(obj));
            break;
        default:
            break;
    }
}

extern "C" void darwin_dispatch_once_f(std::atomic<intptr_t>* predicate, void* context, void (*fn)(void*)) {
    constexpr intptr_t kPending = 1;
    constexpr intptr_t kDone = -1;
    if (predicate->load(std::memory_order_acquire) == kDone) {
        return;
    }
    static std::mutex s_once_mtx;
    static std::condition_variable s_once_cv;
    std::unique_lock lock(s_once_mtx);
    while (predicate->load(std::memory_order_acquire) == kPending) {
        s_once_cv.wait(lock);
    }
    if (predicate->load(std::memory_order_relaxed) == kDone) {
        return;
    }
    predicate->store(kPending, std::memory_order_relaxed);
    lock.unlock();
    try {
        if (fn) fn(context);
    } catch (...) {
        lock.lock();
        predicate->store(0, std::memory_order_release);
        s_once_cv.notify_all();
        throw;
    }
    lock.lock();
    predicate->store(kDone, std::memory_order_release);
    s_once_cv.notify_all();
}

extern "C" void darwin_dispatch_once(std::atomic<intptr_t>* predicate, void* block) {
    auto* blk = static_cast<BlockLiteral*>(block);
    darwin_dispatch_once_f(predicate, blk, [](void* ctx) {
        auto* b = static_cast<BlockLiteral*>(ctx);
        if (b && b->invoke) b->invoke(b);
    });
}

namespace {

// Global queue identifiers: QoS classes (USER_INTERACTIVE 0x21, USER_INITIATED 0x19, DEFAULT 0x15, UTILITY 0x11,
// BACKGROUND 0x09, UNSPECIFIED 0) and the legacy priorities (HIGH 2, DEFAULT 0, LOW -2, BACKGROUND INT16_MIN).
const char* global_queue_identifier_name(long identifier, unsigned* slot) {
    switch (identifier) {
        case 0x21: *slot = 0; return "QOS_CLASS_USER_INTERACTIVE";
        case 0x19: *slot = 1; return "QOS_CLASS_USER_INITIATED";
        case 0x15: *slot = 2; return "QOS_CLASS_DEFAULT";
        case 0x11: *slot = 3; return "QOS_CLASS_UTILITY";
        case 0x09: *slot = 4; return "QOS_CLASS_BACKGROUND";
        case 0: *slot = 5; return "DEFAULT (QOS_CLASS_UNSPECIFIED / PRIORITY_DEFAULT)";
        case 2: *slot = 6; return "DISPATCH_QUEUE_PRIORITY_HIGH";
        case -2: *slot = 7; return "DISPATCH_QUEUE_PRIORITY_LOW";
        case -32768: *slot = 8; return "DISPATCH_QUEUE_PRIORITY_BACKGROUND";
        default: *slot = 9; return "unknown";
    }
}

std::atomic<uint32_t> g_global_queue_ids_logged{0};
std::atomic<uint32_t> g_global_queue_unknown_logs{0};
std::atomic<uint32_t> g_set_target_logs{0};

}  // namespace

// Every identifier maps to the one shared concurrent pool (no per-QoS pools or thread priorities yet); each distinct
// identifier is logged once with its call site so the game's use of priorities is known.
extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags) {
    unsigned slot = 0;
    const char* name = global_queue_identifier_name(identifier, &slot);
    const uint32_t bit = 1u << slot;
    const bool first = (g_global_queue_ids_logged.load(std::memory_order_relaxed) & bit) == 0 &&
                       (g_global_queue_ids_logged.fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
    if (first || (slot == 9 && g_global_queue_unknown_logs.fetch_add(1, std::memory_order_relaxed) < 8)) {
        MLR_LOGI("MLR_GCD", "dispatch_get_global_queue(identifier=%ld %s, flags=0x%lx) caller=%p -> shared pool "
                 "(first use of this identifier)", identifier, name, flags, __builtin_return_address(0));
    }
    return &get_global_queue_singleton();
}

// Queue attributes: NULL (serial), &_dispatch_queue_attr_concurrent, or one of these, which the attr_make functions
// return. The QoS class and the autorelease frequency they carry change nothing here (one pool of threads, a pool around
// every block); whether the queue is serial and whether it starts inactive do. Before 0.3.8 the attr_make functions did
// not exist, and any attribute at all made a concurrent queue.
namespace {
struct QueueAttr {
    bool serial, inactive;
};
QueueAttr g_queue_attrs[4] = {{false, false}, {true, false}, {false, true}, {true, true}};
QueueAttr queue_attr_of(const void* attr) {
    if (!attr) return {true, false};
    for (const QueueAttr& a : g_queue_attrs) {
        if (attr == &a) return a;
    }
    return {false, false};  // _dispatch_queue_attr_concurrent
}
void* queue_attr_ptr(QueueAttr a) { return &g_queue_attrs[(a.serial ? 1 : 0) + (a.inactive ? 2 : 0)]; }
bool is_queue(void* obj) {
    return obj && obj != darwin_dispatch_main_q && static_cast<objc::ObjcObject*>(obj)->isa == queue_class();
}
}  // namespace

extern "C" void* darwin_dispatch_queue_attr_make_with_qos_class(void* attr, unsigned /*qos*/, int /*priority*/) {
    return queue_attr_ptr(queue_attr_of(attr));
}
extern "C" void* darwin_dispatch_queue_attr_make_with_autorelease_frequency(void* attr, unsigned long /*frequency*/) {
    return queue_attr_ptr(queue_attr_of(attr));
}
extern "C" void* darwin_dispatch_queue_attr_make_initially_inactive(void* attr) {
    return queue_attr_ptr({queue_attr_of(attr).serial, true});
}

extern "C" void* darwin_dispatch_queue_create(const char* label, void* attr) {
    const QueueAttr a = queue_attr_of(attr);
    DispatchQueue* q = make_queue(label, a.serial, a.serial ? 1 : 2);
    if (a.inactive) {
        std::lock_guard lock(q->mtx);
        q->inactive = true;
        q->suspend_count = 1;
    }
    return q;
}

extern "C" const char* darwin_dispatch_queue_get_label(void* queue) {
    if (!queue) {  // DISPATCH_CURRENT_QUEUE_LABEL
        if (t_sync_holding) return t_sync_holding->q->label.c_str();
        return t_worker_of_queue ? t_worker_of_queue->label.c_str() : "com.apple.main-thread";
    }
    if (queue == darwin_dispatch_main_q) return "com.apple.main-thread";
    return is_queue(queue) ? static_cast<DispatchQueue*>(queue)->label.c_str() : "";
}

// Not implemented: a queue keeps running on its own workers whatever its target. Logged (first 16) so it is known
// what the game re-targets and to which queue.
extern "C" void darwin_dispatch_set_target_queue(void* obj, void* target) {
    if (g_set_target_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW("MLR_GCD", "dispatch_set_target_queue(%p '%s' -> %p '%s') caller=%p: ignored (first 16 logged)", obj,
                 dispatch_object_label(obj), target,
                 target == &get_global_queue_singleton() ? "global pool" : dispatch_object_label(target),
                 __builtin_return_address(0));
    }
}

// The main queue is serial and runs on the main thread: blocks wait here until the main run loop pumps
// (frameworks tick_run_loop_timers: -nextEventMatchingMask:…, -runMode:beforeDate:, NSApp run). Before 0.1.18
// they ran concurrently on the global pool, off the main thread (CP2077's -assignControllerToPlayers among them).
namespace {
std::mutex g_main_q_mtx;
std::deque<void*> g_main_q_tasks;
// Set by frameworks (NSApp run waits on a wake-up instead of polling every 4 ms, audit 5 Ch6 in 0.1.192).
std::atomic<void (*)()> g_main_q_waker{nullptr};
std::atomic<uint64_t> g_main_q_blocks_run{0};
}  // namespace

// How many main-queue blocks have run so far. -[NSRunLoop runMode:beforeDate:] returns once one ran, as CoreFoundation
// counts the main queue's port as a source it handled.
extern "C" uint64_t darwin_dispatch_main_queue_blocks_run() { return g_main_q_blocks_run.load(std::memory_order_acquire); }

extern "C" void darwin_dispatch_set_main_queue_waker(void (*waker)()) {
    g_main_q_waker.store(waker, std::memory_order_release);
}

extern "C" void darwin_dispatch_drain_main_queue() {
    std::deque<void*> batch;
    {
        std::lock_guard lock(g_main_q_mtx);
        if (g_main_q_tasks.empty()) return;
        batch.swap(g_main_q_tasks);
    }
    static std::atomic<uint32_t> s_logs{0};
    for (void* blk : batch) {
        const bool log = s_logs.fetch_add(1, std::memory_order_relaxed) < 32;
        void* inv = reinterpret_cast<void*>(static_cast<BlockLiteral*>(blk)->invoke);
        if (log) MLR_LOGI("MLR_GCD", "main queue: run block invoke=%p", inv);
        invoke_and_release_block(blk);
        g_main_q_blocks_run.fetch_add(1, std::memory_order_acq_rel);
        if (log) MLR_LOGI("MLR_GCD", "main queue: block invoke=%p done", inv);
    }
}

// dispatch_barrier_async: on a queue made with dispatch_queue_create(CONCURRENT) the block runs alone, after everything
// queued before it and before everything queued after. Elsewhere it is dispatch_async (libdispatch: the global queues
// ignore the barrier, a serial queue needs none).
extern "C" void darwin_dispatch_async(void* queue_raw, void* block);
extern "C" void darwin_dispatch_barrier_async(void* queue_raw, void* block) {
    if (!is_queue(queue_raw) || queue_raw == &get_global_queue_singleton()) {
        darwin_dispatch_async(queue_raw, block);
        return;
    }
    static_cast<DispatchQueue*>(queue_raw)->enqueue(clone_block_for_async(block), true);
}

extern "C" void darwin_dispatch_async(void* queue_raw, void* block) {
    if (queue_raw == darwin_dispatch_main_q) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 32 && block) {
            MLR_LOGI("MLR_GCD", "dispatch_async(main queue): block invoke=%p",
                     reinterpret_cast<void*>(static_cast<BlockLiteral*>(block)->invoke));
        }
        void* copy = clone_block_for_async(block);
        {
            std::lock_guard lock(g_main_q_mtx);
            g_main_q_tasks.push_back(copy);
        }
        if (auto wake = g_main_q_waker.load(std::memory_order_acquire)) wake();
        return;
    }
    DispatchQueue* q = queue_raw ? static_cast<DispatchQueue*>(queue_raw) : &get_global_queue_singleton();
    q->enqueue(clone_block_for_async(block));
}

// The function forms (dispatch_async_f and friends): the same as the block forms, with a block made here that calls
// fn(context). It is handed over as a stack block, so the queue takes a heap copy of its own and frees it after the call.
namespace {
int64_t dispatch_timeout_remaining_ns(uint64_t timeout, const void* caller);  // below
struct FnBlock {
    BlockLiteral lit;
    void* context;
    void (*fn)(void*);
};
BlockDescriptor g_fn_block_descriptor{0, sizeof(FnBlock), nullptr, nullptr};
void fn_block_invoke(void* raw, ...) {
    auto* b = static_cast<FnBlock*>(raw);
    if (b->fn) b->fn(b->context);
}
FnBlock make_fn_block(void* context, void (*fn)(void*)) {
    return FnBlock{{darwin_NSConcreteStackBlock, 0, 0, &fn_block_invoke, &g_fn_block_descriptor}, context, fn};
}
}  // namespace

extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*)) {
    FnBlock b = make_fn_block(context, fn);
    darwin_dispatch_async(queue, &b);
}
extern "C" void darwin_dispatch_barrier_async_f(void* queue, void* context, void (*fn)(void*)) {
    FnBlock b = make_fn_block(context, fn);
    darwin_dispatch_barrier_async(queue, &b);
}

// --- Dispatch groups --------------------------------------------------------------------------------------------------
// A count of unfinished work: dispatch_group_wait blocks until it is zero, dispatch_group_notify queues a block when it
// becomes zero (at once if it is). As in libdispatch the group stays alive while its count is not zero.
namespace {
struct DispatchGroup : objc::ObjcObject {
    std::mutex mtx;
    std::condition_variable cv;
    int64_t count = 0;
    uint64_t generation = 0;                        // + 1 each time the count comes back to zero
    std::vector<std::pair<void*, void*>> notifies;  // queue, heap block
};
objc::ObjcClass* group_class() {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_group", sizeof(DispatchGroup));
    return cls;
}
struct GroupWork {
    DispatchGroup* group;
    void* block;
};
}  // namespace

extern "C" void* darwin_dispatch_group_create() { return objc::make_object<DispatchGroup>(group_class()); }

extern "C" void darwin_dispatch_group_enter(void* group) {
    auto* g = static_cast<DispatchGroup*>(group);
    if (!g) return;
    std::lock_guard lock(g->mtx);
    if (g->count++ == 0) objc::retain_object(g);
}

extern "C" void darwin_dispatch_group_leave(void* group) {
    auto* g = static_cast<DispatchGroup*>(group);
    if (!g) return;
    std::vector<std::pair<void*, void*>> due;
    {
        std::lock_guard lock(g->mtx);
        if (g->count <= 0) {
            MLR_LOGE("MLR_GCD", "dispatch_group_leave(%p) without a matching enter, caller=%p (libdispatch stops the "
                     "program here): ignored", group, __builtin_return_address(0));
            return;
        }
        if (--g->count > 0) return;
        ++g->generation;
        due.swap(g->notifies);
        g->cv.notify_all();
    }
    for (auto& [queue, block] : due) {
        darwin_dispatch_async(queue, block);
        block_release_impl(block);
    }
    objc::release_object(g);  // taken by the enter that made the count non-zero
}

extern "C" void darwin_dispatch_group_notify(void* group, void* queue, void* block) {
    auto* g = static_cast<DispatchGroup*>(group);
    if (!g || !block) return;
    {
        std::lock_guard lock(g->mtx);
        if (g->count > 0) {
            g->notifies.emplace_back(queue, block_copy_impl(block));
            return;
        }
    }
    darwin_dispatch_async(queue, block);
}
extern "C" void darwin_dispatch_group_notify_f(void* group, void* queue, void* context, void (*fn)(void*)) {
    FnBlock b = make_fn_block(context, fn);
    darwin_dispatch_group_notify(group, queue, &b);
}

extern "C" long darwin_dispatch_group_wait(void* group, uint64_t timeout) {
    auto* g = static_cast<DispatchGroup*>(group);
    if (!g) return 0;
    const int64_t left = timeout == 0 || timeout == ~0ULL
                             ? 0 : dispatch_timeout_remaining_ns(timeout, __builtin_return_address(0));
    std::unique_lock lock(g->mtx);
    const uint64_t generation = g->generation;
    auto done = [&] { return g->count == 0 || g->generation != generation; };
    if (done()) return 0;
    if (timeout == ~0ULL) {  // DISPATCH_TIME_FOREVER
        g->cv.wait(lock, done);
        return 0;
    }
    constexpr int64_t kYearNs = 365LL * 24 * 3600 * 1000000000LL;
    if (left > 0 && g->cv.wait_for(lock, std::chrono::nanoseconds(std::min(left, kYearNs)), done)) return 0;
    return 49;  // KERN_OPERATION_TIMED_OUT
}

extern "C" void darwin_dispatch_group_async(void* group, void* queue, void* block) {
    auto* g = static_cast<DispatchGroup*>(group);
    if (!g || !block) return;
    darwin_dispatch_group_enter(g);
    darwin_dispatch_async_f(queue, new GroupWork{g, block_copy_impl(block)}, +[](void* p) {
        const GroupWork w = *static_cast<GroupWork*>(p);
        delete static_cast<GroupWork*>(p);
        invoke_and_release_block(w.block);
        darwin_dispatch_group_leave(w.group);
    });
}
extern "C" void darwin_dispatch_group_async_f(void* group, void* queue, void* context, void (*fn)(void*)) {
    FnBlock b = make_fn_block(context, fn);
    darwin_dispatch_group_async(group, queue, &b);
}

// dispatch_after / dispatch_after_f: the work goes to the queue when the time has come. One short-lived thread waits
// for each (a game uses this for a handful of delayed calls, not as a timer wheel).
extern "C" void darwin_dispatch_after(uint64_t when, void* queue, void* block) {
    // DISPATCH_TIME_FOREVER: libdispatch never runs the work (and returns). Until 2026-12-09 ~0 went to the
    // wall-clock branch of dispatch_timeout_remaining_ns, a deadline long past, and the block ran at once.
    if (when == ~0ULL) return;
    void* copy = clone_block_for_async(block);
    const int64_t ns = dispatch_timeout_remaining_ns(when, __builtin_return_address(0));
    std::thread([queue, copy, ns]() {
        pthread_setname_np(pthread_self(), "mlr-gcd-after");
        if (ns > 0) {
            timespec ts{static_cast<time_t>(ns / 1000000000LL), static_cast<long>(ns % 1000000000LL)};
            while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {}
        }
        darwin_dispatch_async(queue, copy);  // takes its own reference
        block_release_impl(copy);
    }).detach();
}

extern "C" void darwin_dispatch_after_f(uint64_t when, void* queue, void* context, void (*fn)(void*)) {
    FnBlock b = make_fn_block(context, fn);
    darwin_dispatch_after(when, queue, &b);
}

// --- Dispatch sources: timers only ----------------------------------------------------------------------------------
// Unity's UnityPlayer.dylib (Disco Elysium, 2020.3.12f1) makes one: dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,
// 0, 0, global queue LOW), dispatch_source_set_timer(src, DISPATCH_TIME_NOW, 1 s, leeway 1 s), set_event_handler (a
// block), dispatch_resume; later dispatch_source_cancel + objc_release. Each timer source has a thread of its own that
// sleeps to the next deadline and hands the handler to the target queue; like libdispatch it does not queue the handler
// again while the previous run has not finished (the firings coalesce). Other source types (read, write, signal,
// proc, data_add ...) are not implemented: dispatch_source_create logs them and returns NULL, as libdispatch does for
// a type it does not know.
// What the game passes is &_dispatch_source_type_timer: only the address matters (32 bytes, like a small struct).
extern "C" uint64_t darwin_dispatch_source_type_timer[4] = {1, 0, 0, 0};

namespace {

struct DispatchSource : objc::ObjcObject {
    void* queue = nullptr;
    std::mutex mtx;
    std::condition_variable cv;
    void* handler = nullptr;         // copied block, or nullptr
    void* cancel_handler = nullptr;  // copied block, or nullptr
    void* context = nullptr;         // for the _f handlers (dispatch_set_context is kept elsewhere: see darwin_crt)
    void (*handler_f)(void*) = nullptr;
    int64_t next_ns = -1;            // CLOCK_MONOTONIC deadline; -1 = none (DISPATCH_TIME_FOREVER or not set)
    uint64_t interval_ns = 0;        // 0 or DISPATCH_TIME_FOREVER: one firing
    int suspend_count = 1;           // created suspended, as in libdispatch
    bool cancelled = false;
    bool thread_started = false;
    std::atomic<bool> handler_running{false};
    uint64_t fired = 0;
    ~DispatchSource() {
        block_release_impl(handler);
        block_release_impl(cancel_handler);
    }
};

objc::ObjcClass* source_class() {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_source", sizeof(DispatchSource));
    return cls;
}

bool is_source(void* obj) {
    return obj && static_cast<objc::ObjcObject*>(obj)->isa == source_class();
}

int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// One firing: the handler goes to the source's queue unless the previous one is still running.
struct SourceFireBlock {
    BlockLiteral lit;
    DispatchSource* src;
};
void source_fire_invoke(void* raw, ...) {
    auto* src = static_cast<SourceFireBlock*>(raw)->src;
    void* handler = nullptr;
    void (*handler_f)(void*) = nullptr;
    void* context = nullptr;
    {
        std::lock_guard lock(src->mtx);
        if (!src->cancelled) {
            handler = src->handler ? block_copy_impl(src->handler) : nullptr;
            handler_f = src->handler_f;
            context = src->context;
        }
    }
    if (handler) {
        auto* blk = static_cast<BlockLiteral*>(handler);
        if (blk->invoke) blk->invoke(blk);
        block_release_impl(handler);
    } else if (handler_f) {
        handler_f(context);
    }
    void* cancel = nullptr;
    {
        std::lock_guard lock(src->mtx);
        src->handler_running.store(false, std::memory_order_release);
        if (src->cancelled) std::swap(cancel, src->cancel_handler);
    }
    if (cancel) {  // cancelled during or just before this firing: its handler comes after the event handler, never beside
        auto* blk = static_cast<BlockLiteral*>(cancel);
        if (blk->invoke) blk->invoke(blk);
        block_release_impl(cancel);
    }
    objc::release_object(src);  // the reference the firing took
}
BlockDescriptor g_source_fire_descriptor{0, sizeof(SourceFireBlock), nullptr, nullptr};

void source_thread(DispatchSource* src) {
    pthread_setname_np(pthread_self(), "mlr-gcd-timer");
    std::unique_lock lock(src->mtx);
    while (!src->cancelled) {
        if (src->suspend_count > 0 || src->next_ns < 0) {
            src->cv.wait(lock);
            continue;
        }
        const int64_t now = monotonic_ns();
        if (now < src->next_ns) {
            src->cv.wait_for(lock, std::chrono::nanoseconds(src->next_ns - now));
            continue;
        }
        // Due.
        ++src->fired;
        // An interval past INT64_MAX (DISPATCH_TIME_FOREVER and other huge values) does not repeat: added to next_ns
        // it went negative, and the timer fired in a tight loop (until 2026-12-09 only ~0 was caught).
        if (src->interval_ns == 0 || src->interval_ns > static_cast<uint64_t>(INT64_MAX)) {
            src->next_ns = -1;
        } else {
            src->next_ns += static_cast<int64_t>(src->interval_ns);
            if (src->next_ns < now) src->next_ns = now + static_cast<int64_t>(src->interval_ns);  // missed: no burst
        }
        if (src->handler_running.exchange(true, std::memory_order_acq_rel)) continue;  // coalesced with the running one
        objc::retain_object(src);
        SourceFireBlock fire{{darwin_NSConcreteStackBlock, 0, 0, &source_fire_invoke, &g_source_fire_descriptor}, src};
        void* queue = src->queue;
        lock.unlock();
        darwin_dispatch_async(queue, &fire);  // copies the block
        lock.lock();
    }
    // While an event handler runs (on a concurrent queue, or on this queue's worker) or is queued, the cancel handler is
    // left to it (source_fire_invoke). The game frees what both use in the cancel handler.
    void* cancel = nullptr;
    if (!src->handler_running.load(std::memory_order_acquire)) std::swap(cancel, src->cancel_handler);
    void* queue = src->queue;
    lock.unlock();
    if (cancel) {
        darwin_dispatch_async(queue, cancel);
        block_release_impl(cancel);
    }
    MLR_LOGI("MLR_GCD", "dispatch source %p (timer) cancelled after %llu firings", static_cast<void*>(src),
             static_cast<unsigned long long>(src->fired));
    objc::release_object(src);  // the thread's reference
}

// After a change: start the thread on the first resume, wake it otherwise.
void source_kick(DispatchSource* src) {
    bool start = false;
    {
        std::lock_guard lock(src->mtx);
        if (!src->thread_started && src->suspend_count == 0 && !src->cancelled) {
            src->thread_started = true;
            start = true;
        }
    }
    if (start) {
        objc::retain_object(src);
        std::thread(source_thread, src).detach();
    }
    src->cv.notify_all();
}

std::atomic<uint32_t> g_source_logs{0};

}  // namespace

extern "C" void* darwin_dispatch_source_create(const void* type, uintptr_t handle, unsigned long mask, void* queue) {
    if (type != static_cast<const void*>(darwin_dispatch_source_type_timer)) {
        MLR_LOGW("MLR_GCD", "dispatch_source_create(type=%p, handle=0x%llx, mask=0x%lx) caller=%p: only timer sources "
                 "are implemented -> NULL", type, static_cast<unsigned long long>(handle), mask,
                 __builtin_return_address(0));
        return nullptr;
    }
    auto* src = objc::make_object<DispatchSource>(source_class());
    src->queue = queue ? queue : &get_global_queue_singleton();
    if (g_source_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI("MLR_GCD", "dispatch_source_create(timer, queue '%s') = %p caller=%p (first 16 logged)",
                 dispatch_object_label(src->queue), static_cast<void*>(src), __builtin_return_address(0));
    }
    return src;
}

extern "C" void darwin_dispatch_source_set_timer(void* obj, uint64_t start, uint64_t interval, uint64_t leeway) {
    if (!is_source(obj)) return;
    auto* src = static_cast<DispatchSource*>(obj);
    {
        std::lock_guard lock(src->mtx);
        if (start == ~0ULL) {
            src->next_ns = -1;  // DISPATCH_TIME_FOREVER: never
        } else {
            const int64_t left = start == 0 ? 0 : dispatch_timeout_remaining_ns(start, __builtin_return_address(0));
            src->next_ns = monotonic_ns() + std::max<int64_t>(left, 0);
        }
        src->interval_ns = interval;
    }
    if (g_source_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGI("MLR_GCD", "dispatch_source_set_timer(%p, start=0x%llx, interval=%llu ns, leeway=%llu ns)", obj,
                 static_cast<unsigned long long>(start), static_cast<unsigned long long>(interval),
                 static_cast<unsigned long long>(leeway));
    }
    source_kick(src);
}

extern "C" void darwin_dispatch_source_set_event_handler(void* obj, void* block) {
    if (!is_source(obj)) return;
    auto* src = static_cast<DispatchSource*>(obj);
    void* copy = block ? block_copy_impl(block) : nullptr;
    void* old = nullptr;
    {
        std::lock_guard lock(src->mtx);
        old = src->handler;
        src->handler = copy;
        src->handler_f = nullptr;
    }
    block_release_impl(old);
}

extern "C" void darwin_dispatch_source_set_event_handler_f(void* obj, void (*fn)(void*)) {
    if (!is_source(obj)) return;
    auto* src = static_cast<DispatchSource*>(obj);
    void* old = nullptr;
    {
        std::lock_guard lock(src->mtx);
        old = src->handler;
        src->handler = nullptr;
        src->handler_f = fn;
    }
    block_release_impl(old);
}

extern "C" void darwin_dispatch_source_set_cancel_handler(void* obj, void* block) {
    if (!is_source(obj)) return;
    auto* src = static_cast<DispatchSource*>(obj);
    void* copy = block ? block_copy_impl(block) : nullptr;
    void* old = nullptr;
    {
        std::lock_guard lock(src->mtx);
        old = src->cancel_handler;
        src->cancel_handler = copy;
    }
    block_release_impl(old);
}

extern "C" void darwin_dispatch_source_cancel(void* obj) {
    if (!is_source(obj)) return;
    auto* src = static_cast<DispatchSource*>(obj);
    void* cancel = nullptr;
    void* queue = nullptr;
    {
        std::lock_guard lock(src->mtx);
        if (src->cancelled) return;
        src->cancelled = true;
        if (!src->thread_started) {  // never resumed: the cancel handler runs from here
            cancel = src->cancel_handler;
            src->cancel_handler = nullptr;
            queue = src->queue;
        }
    }
    src->cv.notify_all();
    if (cancel) {
        darwin_dispatch_async(queue, cancel);
        block_release_impl(cancel);
    }
}

extern "C" long darwin_dispatch_source_testcancel(void* obj) {
    if (!is_source(obj)) return 0;
    auto* src = static_cast<DispatchSource*>(obj);
    std::lock_guard lock(src->mtx);
    return src->cancelled ? 1 : 0;
}

extern "C" uintptr_t darwin_dispatch_source_get_data(void* obj) {
    if (!is_source(obj)) return 0;
    auto* src = static_cast<DispatchSource*>(obj);
    std::lock_guard lock(src->mtx);
    return static_cast<uintptr_t>(src->fired);
}

// dispatch_suspend / dispatch_resume: counted, for sources and for queues made by dispatch_queue_create.
extern "C" void darwin_dispatch_resume(void* obj) {
    if (is_source(obj)) {
        auto* src = static_cast<DispatchSource*>(obj);
        {
            std::lock_guard lock(src->mtx);
            if (src->suspend_count > 0) --src->suspend_count;
        }
        source_kick(src);
        return;
    }
    if (is_queue(obj) && obj != &get_global_queue_singleton()) {
        auto* q = static_cast<DispatchQueue*>(obj);
        std::lock_guard lock(q->mtx);
        if (q->suspend_count > 0 && --q->suspend_count == 0) {
            q->inactive = false;
            q->wake_all();
        }
        return;
    }
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGW("MLR_GCD", "dispatch_resume(%p '%s') caller=%p: not a source or a queue of its own, ignored (first 8 logged)", obj,
                 dispatch_object_label(obj), __builtin_return_address(0));
    }
}

extern "C" void darwin_dispatch_suspend(void* obj) {
    if (is_source(obj)) {
        auto* src = static_cast<DispatchSource*>(obj);
        std::lock_guard lock(src->mtx);
        ++src->suspend_count;
        return;
    }
    if (is_queue(obj) && obj != &get_global_queue_singleton()) {
        auto* q = static_cast<DispatchQueue*>(obj);  // the block that runs now ends; the next one waits for the resume
        std::lock_guard lock(q->mtx);
        ++q->suspend_count;
        return;
    }
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGW("MLR_GCD", "dispatch_suspend(%p '%s') caller=%p: not a source or a queue of its own, ignored ("
                 "first 8 logged)", obj, dispatch_object_label(obj), __builtin_return_address(0));
    }
}

// dispatch_activate: the first start of an inactive queue or a new source; nothing for one that runs already.
extern "C" void darwin_dispatch_activate(void* obj) {
    if (is_source(obj)) {
        auto* src = static_cast<DispatchSource*>(obj);
        {
            std::lock_guard lock(src->mtx);
            if (src->thread_started) return;
        }
        darwin_dispatch_resume(obj);
    } else if (is_queue(obj)) {
        {
            auto* q = static_cast<DispatchQueue*>(obj);
            std::lock_guard lock(q->mtx);
            if (!q->inactive) return;
        }
        darwin_dispatch_resume(obj);
    }
}

extern "C" void darwin_dispatch_release(void* obj) {
    // Global queues ignore retain / release in libdispatch.
    if (!obj || obj == darwin_dispatch_main_q || obj == &get_global_queue_singleton()) return;
    // Host object header: semaphores and data objects are destroyed with their last reference, queues never are
    // (make_queue). Anything that is not a host object is ignored by release_object.
    objc::release_object(static_cast<objc::ObjcObject*>(obj));
}

extern "C" void* darwin_dispatch_semaphore_create(long value) {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_semaphore", sizeof(DispatchSemaphore));
    log_sync_mode_once();
    bool legacy = legacy_sync();
    if (!legacy && (value < 0 || value > INT32_MAX)) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW("MLR_GCD", "dispatch_semaphore_create(%ld) caller=%p: value outside 0..INT32_MAX (libdispatch "
                     "returns NULL for a negative one); this semaphore keeps the pre-stage-2 mutex path (first 8 "
                     "logged)", value, __builtin_return_address(0));
        }
        legacy = true;
    }
    return objc::make_object<DispatchSemaphore>(cls, value, legacy);
}

// libdispatch: non-zero when a thread was woken. The legacy path always answered 1.
extern "C" long darwin_dispatch_semaphore_signal(void* sem_raw) {
    auto* s = static_cast<DispatchSemaphore*>(sem_raw);
    if (!s) return 0;
    if (!s->legacy) return s->fsem.signal() ? 1 : 0;
    {
        std::lock_guard lock(s->mtx);
        ++s->count;
    }
    s->cv.notify_one();
    return 1;
}

// Blocking dispatch_semaphore_wait calls (count was 0 on entry) and the time spent blocked: the Metal
// frames-in-flight pattern waits here for a completion handler, so this shows CPU time lost waiting on the GPU.
static std::atomic<uint64_t> g_sem_blocked_waits{0}, g_sem_blocked_ns{0};
extern "C" void darwin_dispatch_semaphore_stats(uint64_t* blocked_waits, uint64_t* blocked_ns) {
    if (blocked_waits) *blocked_waits = g_sem_blocked_waits.load(std::memory_order_relaxed);
    if (blocked_ns) *blocked_ns = g_sem_blocked_ns.load(std::memory_order_relaxed);
}

namespace {

constexpr long kKernOperationTimedOut = 49;  // what libdispatch's dispatch_semaphore_wait returns on a timeout

// A dispatch_time_t is an absolute deadline (libdispatch _dispatch_time_to_clock_and_value): bit 63 clear = uptime
// clock in mach_absolute_time units (ns here, timebase 1/1); bits 63..62 = 11 = wall clock, -value ns since the
// epoch (DISPATCH_WALLTIME_NOW = ~1 is "now"); bits 63..62 = 10 = continuous clock (counts sleep), low 62 bits.
// Until phase 1 the value was taken as a relative timeout, so dispatch_time(NOW, 5 ms) waited ~days.
// Returns the time left until the deadline (<= 0: passed). Not for DISPATCH_TIME_NOW / FOREVER.
int64_t dispatch_timeout_remaining_ns(uint64_t timeout, const void* caller) {
    int64_t remaining_ns = 0;
    const char* clock_name = "uptime";
    if (static_cast<int64_t>(timeout) >= 0) {
        remaining_ns = static_cast<int64_t>(timeout - darwin_mach_absolute_time());
    } else if (timeout & (1ULL << 62)) {
        clock_name = "wall";
        timespec now{};
        clock_gettime(CLOCK_REALTIME, &now);
        const int64_t now_ns = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
        const int64_t deadline_ns = timeout == ~1ULL ? now_ns : -static_cast<int64_t>(timeout);
        remaining_ns = deadline_ns - now_ns;
    } else {
        clock_name = "continuous";
        timespec now{};
        clock_gettime(CLOCK_BOOTTIME, &now);
        const uint64_t now_ns = static_cast<uint64_t>(now.tv_sec) * 1000000000ULL + static_cast<uint64_t>(now.tv_nsec);
        remaining_ns = static_cast<int64_t>((timeout & ~(1ULL << 63)) - now_ns);
    }
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGI("MLR_GCD", "dispatch_semaphore_wait(timeout=0x%llx: %s clock, %.3f ms from now) caller=%p (first 8 "
                 "timed waits logged)", static_cast<unsigned long long>(timeout), clock_name,
                 static_cast<double>(remaining_ns) / 1e6, caller);
    }
    return remaining_ns;
}

// The pre-stage-2 wait (Runtime A/B "old"), unchanged: one mutex per semaphore, a condition variable, and a free
// count that any thread may take (no handoff). Answers 1 on a timeout.
long legacy_dispatch_semaphore_wait(DispatchSemaphore* s, uint64_t timeout, const void* caller) {
    std::unique_lock lock(s->mtx);
    if (timeout == ~0ULL /* DISPATCH_TIME_FOREVER */) {
        if (s->count <= 0) {
            const auto t0 = std::chrono::steady_clock::now();
            s->cv.wait(lock, [s]() { return s->count > 0; });
            g_sem_blocked_waits.fetch_add(1, std::memory_order_relaxed);
            g_sem_blocked_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - t0).count()),
                                       std::memory_order_relaxed);
        }
        --s->count;
        return 0;
    }
    if (timeout == 0 /* DISPATCH_TIME_NOW */) {
        if (s->count > 0) {
            --s->count;
            return 0;
        }
        return 1;
    }
    const int64_t remaining_ns = dispatch_timeout_remaining_ns(timeout, caller);
    if (remaining_ns <= 0) {  // deadline already passed: take a free count or time out at once
        if (s->count > 0) {
            --s->count;
            return 0;
        }
        return 1;
    }
    constexpr int64_t kMaxWaitNs = 365LL * 24 * 3600 * 1000000000LL;  // keeps now() + remaining from overflowing
    auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(std::min(remaining_ns, kMaxWaitNs));
    if (s->cv.wait_until(lock, deadline, [s]() { return s->count > 0; })) {
        --s->count;
        return 0;
    }
    return 1;
}

}  // namespace

extern "C" long darwin_dispatch_semaphore_wait(void* sem_raw, uint64_t timeout) {
    auto* s = static_cast<DispatchSemaphore*>(sem_raw);
    if (!s) return 0;
    if (s->legacy) return legacy_dispatch_semaphore_wait(s, timeout, __builtin_return_address(0));
    if (timeout == ~0ULL /* DISPATCH_TIME_FOREVER */) {
        if (!s->fsem.try_wait()) {
            const auto t0 = std::chrono::steady_clock::now();
            s->fsem.wait();
            g_sem_blocked_waits.fetch_add(1, std::memory_order_relaxed);
            g_sem_blocked_ns.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                           std::chrono::steady_clock::now() - t0).count()),
                                       std::memory_order_relaxed);
        }
        return 0;
    }
    if (timeout == 0 /* DISPATCH_TIME_NOW */) return s->fsem.try_wait() ? 0 : kKernOperationTimedOut;
    const int64_t remaining_ns = dispatch_timeout_remaining_ns(timeout, __builtin_return_address(0));
    // remaining_ns <= 0: a try_wait. The deadline becomes a CLOCK_MONOTONIC one, as the legacy path's steady_clock.
    return s->fsem.wait_for_ns(remaining_ns) ? 0 : kKernOperationTimedOut;
}

extern "C" void* darwin_dispatch_data_create(
    const void* buffer,
    size_t size,
    void* /*queue*/,
    void* destructor) {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_data", sizeof(DispatchData));
    auto* d = objc::make_object<DispatchData>(cls);
    if (buffer && size > 0) {
        const auto* p = static_cast<const uint8_t*>(buffer);
        d->bytes.assign(p, p + size);
    }
    // DISPATCH_DATA_DESTRUCTOR_DEFAULT is NULL (libdispatch copies the buffer, as done above). Any other value is a
    // block that frees the creator's buffer when the data object dies; it was never called before 0.1.96, which
    // leaked that buffer as well.
    if (destructor) {
        d->destructor = block_copy_impl(destructor);
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI("MLR_GCD", "dispatch_data_create(%zu bytes) with a destructor block %p: it runs when the data "
                     "object is released", size, destructor);
        }
    }
    return d;
}

// dispatch_data_get_size / dispatch_data_apply (Control, 0.1.67 log 174258). Our data objects are one contiguous
// region, so apply calls the block once: (region, offset 0, bytes, size), as libdispatch does for a flat object.
namespace {
DispatchData* as_dispatch_data(void* data) {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_data", sizeof(DispatchData));
    return (data && objc::object_class(data) == cls) ? static_cast<DispatchData*>(data) : nullptr;
}
}  // namespace

extern "C" size_t darwin_dispatch_data_get_size(void* data) {
    DispatchData* d = as_dispatch_data(data);
    return d ? d->bytes.size() : 0;  // dispatch_data_empty (and anything else) is empty
}

extern "C" bool darwin_dispatch_data_apply(void* data, void* applier) {
    DispatchData* d = as_dispatch_data(data);
    if (!d || d->bytes.empty() || !applier) return true;  // nothing to visit: "not stopped"
    using Fn = bool (*)(void*, void*, size_t, const void*, size_t);
    return reinterpret_cast<Fn>(static_cast<BlockLiteral*>(applier)->invoke)(applier, d, 0, d->bytes.data(),
                                                                               d->bytes.size());
}

// --- dispatch_sync / dispatch_sync_f ----------------------------------------------------------------------------------
// The work runs on the calling thread before the call returns. On a serial queue made with dispatch_queue_create it
// also runs in the queue's order and excluded from the queue's other blocks, as in libdispatch: games use a serial
// queue as a lock (dispatch_sync(q, ^{ touch shared state })) around state its dispatch_async blocks touch too. Until
// 2026-12-08 the block simply ran inline, at the same time as whatever the queue's worker was running.
// How: a token block is queued; when the queue's worker reaches it, the worker parks and the caller runs its work on
// its own thread, then lets the worker go on. Lenient where libdispatch would deadlock or crash: a dispatch_sync onto
// the queue the thread is already in (its worker, or inside another dispatch_sync on it) runs inline; a caller that
// has waited kSyncTurnTimeout for its turn (the queue's worker sits in a block that does not return) runs inline
// without the exclusion, logs it, and marks the queue so that later calls do not wait out the same block again.
// The main queue keeps the inline call: it is drained only where the main thread's run loop pumps it (a wait could never
// end). On a concurrent queue the work runs at once unless a barrier is queued or running (then it waits for it), and a
// dispatch_barrier_sync takes its turn with a token, as on a serial queue.
namespace {

constexpr auto kSyncTurnTimeout = std::chrono::seconds(3);

struct SyncToken {
    std::mutex m;
    std::condition_variable cv;
    int state = 0;  // 0 queued, 1 the worker is parked (the caller's turn), 2 the caller is done, 3 the caller gave up
};

// The token's block, on the queue's worker.
void sync_token_turn(void* ctx) {
    auto* held = static_cast<std::shared_ptr<SyncToken>*>(ctx);
    const std::shared_ptr<SyncToken> t = *held;
    delete held;
    std::unique_lock lock(t->m);
    if (t->state == 3) return;
    t->state = 1;
    t->cv.notify_all();
    t->cv.wait(lock, [&t] { return t->state == 2; });
}

// dispatch_sync on a concurrent queue. False: gave up waiting for the barrier (logged), the work ran without it.
template <class Work>
bool run_concurrent_sync(DispatchQueue* q, Work&& work) {
    bool counted = true;
    {
        std::unique_lock lock(q->mtx);
        if (!q->sync_cv.wait_for(lock, kSyncTurnTimeout, [q] { return !q->barrier_running && q->barriers_queued == 0; })) {
            counted = false;
        } else {
            ++q->running;
        }
    }
    struct Done {
        DispatchQueue* q;
        bool counted;
        SyncHold hold;
        ~Done() {
            t_sync_holding = hold.outer;
            if (!counted) return;
            std::lock_guard lock(q->mtx);
            q->finish_locked(false);
        }
    } done{q, counted, {q, t_sync_holding}};
    t_sync_holding = &done.hold;
    work();
    return counted;
}

std::atomic<uint32_t> g_sync_logs{0}, g_sync_timeout_logs{0};

template <class Work>
void run_sync(void* queue_raw, const void* caller, bool barrier, Work&& work) {
    DispatchQueue* q = is_queue(queue_raw) && queue_raw != &get_global_queue_singleton()
                           ? static_cast<DispatchQueue*>(queue_raw) : nullptr;
    if (!q || t_worker_of_queue == q || sync_holds(q) || q->sync_stuck.load(std::memory_order_relaxed)) {
        work();
        return;
    }
    if (!q->serial && !barrier) {
        if (!run_concurrent_sync(q, work) && g_sync_timeout_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            MLR_LOGW("MLR_GCD", "dispatch_sync on concurrent queue '%s' (caller=%p): a barrier did not end in %lld s: "
                     "the work ran beside it (first 8 logged)", q->label.c_str(), caller,
                     static_cast<long long>(std::chrono::seconds(kSyncTurnTimeout).count()));
        }
        return;
    }
    if (g_sync_logs.fetch_add(1, std::memory_order_relaxed) == 0) {
        MLR_LOGI("MLR_GCD", "dispatch_sync on serial queue '%s' (caller=%p): the work runs on the calling thread, in "
                 "the queue's order and excluded from its other blocks (first use logged)", q->label.c_str(), caller);
    }
    auto token = std::make_shared<SyncToken>();
    FnBlock turn = make_fn_block(new std::shared_ptr<SyncToken>(token), &sync_token_turn);
    q->enqueue(clone_block_for_async(&turn), barrier);
    {
        std::unique_lock lock(token->m);
        if (!token->cv.wait_for(lock, kSyncTurnTimeout, [&token] { return token->state == 1; })) {
            token->state = 3;
            lock.unlock();
            q->sync_stuck.store(true, std::memory_order_relaxed);
            if (g_sync_timeout_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGW("MLR_GCD", "dispatch_sync on serial queue '%s' (caller=%p): the queue's worker did not get to "
                         "it in %lld s (a block that does not return?): the work runs WITHOUT the queue's exclusion, "
                         "and so do further dispatch_sync calls until that block ends (first 8 logged)",
                         q->label.c_str(), caller,
                         static_cast<long long>(std::chrono::seconds(kSyncTurnTimeout).count()));
            }
            work();
            return;
        }
    }
    struct Turn {  // the worker goes on also when the work leaves by an exception
        SyncToken& t;
        SyncHold hold;
        ~Turn() {
            t_sync_holding = hold.outer;
            {
                std::lock_guard lock(t.m);
                t.state = 2;
            }
            t.cv.notify_all();
        }
    } turn_guard{*token, {q, t_sync_holding}};
    t_sync_holding = &turn_guard.hold;
    work();
}

}  // namespace

extern "C" void darwin_dispatch_sync(void* queue, void* block) {
    if (!block) return;
    run_sync(queue, __builtin_return_address(0), false, [block] {
        using Fn = void (*)(void*);
        reinterpret_cast<Fn>(static_cast<BlockLiteral*>(block)->invoke)(block);
    });
}

extern "C" void darwin_dispatch_barrier_sync(void* queue, void* block) {
    if (!block) return;
    run_sync(queue, __builtin_return_address(0), true, [block] {
        using Fn = void (*)(void*);
        reinterpret_cast<Fn>(static_cast<BlockLiteral*>(block)->invoke)(block);
    });
}
extern "C" void darwin_dispatch_barrier_sync_f(void* queue, void* context, void (*fn)(void*)) {
    if (!fn) return;
    run_sync(queue, __builtin_return_address(0), true, [context, fn] { fn(context); });
}

extern "C" void darwin_dispatch_sync_f(void* queue, void* context, void (*fn)(void*)) {
    if (!fn) return;
    run_sync(queue, __builtin_return_address(0), false, [context, fn] { fn(context); });
}

// dispatch_apply / dispatch_apply_f: `iterations` calls of fn(context, index), spread over the CPUs and finished
// before the call returns, as libdispatch does for a concurrent queue (the queue argument only picks the priority).
extern "C" void darwin_dispatch_apply_f(size_t iterations, void* /*queue*/, void* context, void (*fn)(void*, size_t)) {
    if (!fn || iterations == 0) return;
    const size_t cpus = std::max<size_t>(1, std::thread::hardware_concurrency());
    const size_t workers = std::min(iterations, cpus);
    if (workers <= 1) {
        for (size_t i = 0; i < iterations; ++i) fn(context, i);
        return;
    }
    std::atomic<size_t> next{0};
    auto run = [&] {
        for (size_t i; (i = next.fetch_add(1, std::memory_order_relaxed)) < iterations;) fn(context, i);
    };
    std::vector<std::thread> pool;
    pool.reserve(workers - 1);
    for (size_t w = 1; w < workers; ++w) pool.emplace_back(run);
    run();  // the caller works too, as in libdispatch
    for (auto& t : pool) t.join();
}

extern "C" void darwin_dispatch_apply(size_t iterations, void* queue, void* block) {
    if (!block) return;
    darwin_dispatch_apply_f(iterations, queue, block, +[](void* b, size_t i) {
        using Fn = void (*)(void*, size_t);
        reinterpret_cast<Fn>(static_cast<BlockLiteral*>(b)->invoke)(b, i);
    });
}

// Contents of a dispatch_data object (Metal newLibraryWithData:). False when `data` is not one of ours.
extern "C" bool darwin_dispatch_data_get(void* data, const uint8_t** out_bytes, size_t* out_size) {
    static objc::ObjcClass* cls = dispatch_class("OS_dispatch_data", sizeof(DispatchData));
    auto* d = static_cast<DispatchData*>(data);
    if (!d || d->isa != cls) return false;
    if (out_bytes) *out_bytes = d->bytes.data();
    if (out_size) *out_size = d->bytes.size();
    return true;
}

}  // namespace machlator::darwin
