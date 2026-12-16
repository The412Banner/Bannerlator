#include "objc_runtime.hpp"

#include <dlfcn.h>
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <shared_mutex>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "../core/controller_use.hpp"
#include "../core/logger.hpp"

// Fallback IMP for unimplemented selectors (assembly below): logs, then returns nil / 0 in x0, x1 and d0-d3.
extern "C" void mlr_objc_unimplemented_sel();
extern "C" void* darwin_NSConcreteStackBlock[32];   // darwin_dispatch.cpp
extern "C" void* darwin_NSConcreteMallocBlock[32];
extern "C" void* darwin_NSConcreteGlobalBlock[32];
extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
// Host libc++abi (the game's C++ frames already use it as ___gxx_personality_v0).
extern "C" int __gxx_personality_v0(int, int, uint64_t, void*, void*);
extern "C" void* __cxa_begin_catch(void* exception_object);
extern "C" void __cxa_end_catch();

// --- objc_msgSend method cache ------------------------------------------------------------------------------------
// Until 0.1.78 every objc_msgSend (metal-cpp sends ~15-25k per frame from the game's render threads) took the global
// g_objc_mtx, did two hash lookups on the receiver and built a std::string from the selector for every class level it
// searched (a heap allocation for selectors longer than 22 characters). Now a global open-addressing cache maps
// (isa, SEL pointer) -> IMP. mlr_objc_msgSend probes it in assembly without locks or register spills; a miss takes the
// C++ slow path (mlr_objc_lookup_imp), which searches the class tables by selector NAME (so selectors that were not
// interned still resolve correctly) and inserts the result.
//
// Concurrency: entries are filled in place, only into empty slots, and never change afterwards: the writer stores
// sel and imp, then publishes isa with a release store; readers load isa with acquire. A grown table is a fresh copy
// published through mlr_objc_imp_cache. Method registration (startup, lazily registered classes) drops the whole
// table (pointer set to null, the next miss builds a new one). Old tables are never freed: a reader may still be
// probing one; they are small and only replaced when the cache grows or methods change.
namespace machlator::objc {
struct ImpCacheEntry {
    std::atomic<uintptr_t> isa;  // 0 = empty slot
    std::atomic<uintptr_t> sel;
    std::atomic<uintptr_t> imp;
    uintptr_t pad;
};
struct ImpCache {
    uint64_t mask;   // capacity - 1 (capacity is a power of two)
    uint64_t shift;  // 64 - log2(capacity): slot = ((isa ^ (sel << 7)) * kImpHashMul) >> shift
    uint64_t mul;    // kImpHashMul (read by the assembly probe)
    uint64_t count;  // filled slots (guarded by g_imp_cache_mtx)
    ImpCacheEntry entries[1];
};
static_assert(sizeof(ImpCacheEntry) == 32, "mlr_objc_msgSend indexes entries with lsl #5");
static_assert(offsetof(ImpCache, entries) == 32, "mlr_objc_msgSend expects the entries at +32");
}  // namespace machlator::objc

extern "C" __attribute__((visibility("hidden"))) std::atomic<machlator::objc::ImpCache*> mlr_objc_imp_cache{nullptr};

namespace machlator::objc {
namespace {

constexpr const char* kTag = "MLR_OBJC";
constexpr uint64_t kHostObjMagic = 0x4D32444F424A4331ULL;  // "MlrOBJC1"
constexpr uint64_t kImpHashMul = 0x9E3779B97F4A7C15ULL;
constexpr uint64_t kImpCacheMinCapacity = 1024;

// 32 bytes in front of every host object: with calloc's 16-byte alignment the object itself is 16-byte aligned, as
// on Darwin (the 24-byte header before 0.1.96 put objects at 8 mod 16).
struct HostObjHeader {
    uint64_t magic;
    std::atomic<int32_t> refcount;
    std::atomic<uint32_t> flags;  // kHdr* bits (zero from calloc)
    void (*dtor)(ObjcObject*);
    ObjcClass* cls;  // class at allocation time (object accounting, autorelease policy)
};
static_assert(sizeof(HostObjHeader) == 32, "host objects must stay 16-byte aligned");
constexpr uint32_t kHdrAssoc = 1;    // objc_setAssociatedObject was used on it
constexpr uint32_t kHdrOwed = 2;     // autorelease_owed: its creating pool holds an entry for it
constexpr uint32_t kHdrVouched = 4;  // vouch_unkept: that pool may release it
constexpr uint32_t kHdrFactory = 8;  // mark_factory_ref: one of its references belongs to nobody

std::mutex g_objc_mtx;  // classes, selectors, method tables, associated objects
std::unordered_map<std::string, ObjcClass*, SelNameHash, std::equal_to<>> g_classes;
std::unordered_map<std::string, SEL, SelNameHash, std::equal_to<>> g_selectors;
struct Association {
    void* value = nullptr;
    bool owned = false;  // retained or copied: released when replaced or when the object goes
};
std::unordered_map<void*, std::unordered_map<const void*, Association>> g_assoc_objects;
// Raw guest class / metaclass pointer -> host class. Written only while an image's ObjC metadata is registered.
std::shared_mutex g_raw_mtx;
std::unordered_map<const void*, ObjcClass*> g_raw_class_map;
void* g_empty_cache[2] = {nullptr, nullptr};

ObjcClass* g_ns_object_class = nullptr;
ObjcClass* g_ns_object_meta = nullptr;

std::mutex g_imp_cache_mtx;  // cache writers (insert, grow, invalidate)
std::vector<ImpCache*> g_imp_cache_retired;  // replaced tables (kept alive: readers may still probe them)
std::atomic<uint64_t> g_imp_slow_lookups{0};
std::atomic<uint64_t> g_imp_invalidations{0};
std::atomic<uint64_t> g_imp_epoch{0};  // bumped by every invalidation (under g_imp_cache_mtx)
// objc_msgSendSuper2 lookups (runtime audit O4): same table layout and rules as mlr_objc_imp_cache, keyed by
// (ObjcSuper::super_class as the game passes it, SEL). Dropped together with the objc_msgSend cache, and filled only
// on the new paths (see set_legacy_paths). Small first table: every invalidation retires the current one.
std::atomic<ImpCache*> g_super_cache{nullptr};
constexpr uint64_t kSuperCacheMinCapacity = 64;

// --- A/B switch (set_legacy_paths, runtime audit O4 / O10) ---
// Read on every hot path, so it sits alone on its cache line: the counters written next to it in .bss would
// otherwise keep invalidating the line that every thread reads.
struct alignas(64) LegacyPathsFlag {
    std::atomic<bool> on{false};
};
LegacyPathsFlag g_legacy_paths;
std::atomic<bool> g_legacy_paths_set{false};  // set_legacy_paths was called (register_objc_runtime stays quiet)
inline bool legacy() { return g_legacy_paths.on.load(std::memory_order_relaxed); }

// The main executable's mapping (register_macho_objc_metadata): host address - slide = game vm address.
std::atomic<uintptr_t> g_main_span_start{0}, g_main_span_end{0};
std::atomic<intptr_t> g_main_slide{0};

// Game vm address of a host address inside the main executable, 0 outside it.
uint64_t game_vm_of(const void* p) {
    const auto u = reinterpret_cast<uintptr_t>(p);
    const uintptr_t lo = g_main_span_start.load(std::memory_order_relaxed);
    const uintptr_t hi = g_main_span_end.load(std::memory_order_relaxed);
    if (!lo || u < lo || u >= hi) return 0;
    return static_cast<uint64_t>(static_cast<intptr_t>(u) - g_main_slide.load(std::memory_order_relaxed));
}

// "tid 'name'" of the calling thread, for log lines.
struct ThreadLabel {
    char text[48];
    ThreadLabel() {
        char name[32] = "?";
        pthread_getname_np(pthread_self(), name, sizeof(name));
        std::snprintf(text, sizeof(text), "%d '%s'", static_cast<int>(gettid()), name);
    }
};

// Autorelease checkpoint statistics (log_object_stats).
std::atomic<uint64_t> g_ckpt_hits{0}, g_ckpt_drained{0}, g_ckpt_with_pool{0};

// --- Raw guest class -> host class without a lock (runtime audit O4) ---
// normalize_class runs on every alloc, -class, isKindOfClass and slow lookup. Under g_raw_mtx each call did two atomic
// read-modify-writes on the shared_mutex's one cache line, which every game thread shares (about 6000
// NSAutoreleasePool alloc + release pairs per frame alone, each normalizing twice). The map only changes while an
// image's ObjC metadata is registered, so it is mirrored into an open-addressing table that readers probe without a
// lock, like the objc_msgSend cache: a slot is filled once (value first, then the key with a release store; a key that
// is set again only gets a new value), a grown table is a fresh copy published with a release store, and replaced
// tables are never freed (a reader may still be probing one; with doubling growth they add up to less than the live
// table). Writers hold g_raw_mtx exclusively and update g_raw_class_map in the same critical section, so the legacy
// path (which keeps reading the std::unordered_map) and this table always agree.
constexpr uint64_t kRawMapMinCapacity = 1024;
struct RawMapEntry {
    std::atomic<uintptr_t> key;  // raw class / metaclass pointer, 0 = empty slot
    std::atomic<ObjcClass*> value;
};
struct RawMap {
    uint64_t mask;   // capacity - 1 (a power of two)
    uint64_t shift;  // 64 - log2(capacity)
    uint64_t count;  // filled slots (written under g_raw_mtx only)
    RawMapEntry entries[1];
};
std::atomic<RawMap*> g_raw_map{nullptr};
std::vector<RawMap*> g_raw_map_retired;  // replaced tables, kept alive for readers (written under g_raw_mtx)

uint64_t raw_map_slot(const RawMap* m, uintptr_t key) { return ((key >> 3) * kImpHashMul) >> m->shift; }

void raw_map_put(RawMap* m, uintptr_t key, ObjcClass* value) {
    for (uint64_t i = raw_map_slot(m, key);; i = (i + 1) & m->mask) {
        RawMapEntry& e = m->entries[i];
        const uintptr_t k = e.key.load(std::memory_order_relaxed);
        if (k == key) {
            e.value.store(value, std::memory_order_release);
            return;
        }
        if (k == 0) {
            e.value.store(value, std::memory_order_relaxed);
            e.key.store(key, std::memory_order_release);
            ++m->count;
            return;
        }
    }
}

// Caller holds g_raw_mtx exclusively (and writes g_raw_class_map in the same critical section).
void raw_map_set_locked(const void* raw, ObjcClass* host) {
    const auto key = reinterpret_cast<uintptr_t>(raw);
    if (key == 0) return;
    RawMap* m = g_raw_map.load(std::memory_order_relaxed);
    if (!m || (m->count + 1) * 2 > m->mask + 1) {
        // Grow (or create) at load factor 1/2, so a probe always meets an empty slot quickly.
        const uint64_t cap = m ? (m->mask + 1) * 2 : kRawMapMinCapacity;
        uint32_t bits = 0;
        while ((1ULL << bits) < cap) ++bits;
        auto* n = static_cast<RawMap*>(
            std::calloc(1, offsetof(RawMap, entries) + sizeof(RawMapEntry) * (1ULL << bits)));
        if (!n) {
            // A missing entry would silently turn a guest class into a bogus host class: stop here, as alloc_object does.
            MLR_LOGE(kTag, "calloc failed for the raw class map (%llu slots)", static_cast<unsigned long long>(cap));
            std::abort();
        }
        n->mask = (1ULL << bits) - 1;
        n->shift = 64 - bits;
        if (m) {
            for (uint64_t i = 0; i <= m->mask; ++i) {
                const uintptr_t k = m->entries[i].key.load(std::memory_order_relaxed);
                if (k) raw_map_put(n, k, m->entries[i].value.load(std::memory_order_relaxed));
            }
            g_raw_map_retired.push_back(m);
        }
        g_raw_map.store(n, std::memory_order_release);
        m = n;
    }
    raw_map_put(m, key, host);
}

// Host class of a raw guest class / metaclass pointer; nullptr when `p` is none (a host class, an object, nil).
ObjcClass* raw_map_find(const void* p) {
    const RawMap* m = g_raw_map.load(std::memory_order_acquire);
    if (!m || !p) return nullptr;
    const auto key = reinterpret_cast<uintptr_t>(p);
    for (uint64_t i = raw_map_slot(m, key);; i = (i + 1) & m->mask) {
        const RawMapEntry& e = m->entries[i];
        const uintptr_t k = e.key.load(std::memory_order_acquire);
        if (k == key) return e.value.load(std::memory_order_acquire);
        if (k == 0) return nullptr;
    }
}

ObjcClass* normalize_class(void* ptr) {
    if (!ptr) return nullptr;
    if (!legacy()) {
        ObjcClass* host = raw_map_find(ptr);
        return host ? host : static_cast<ObjcClass*>(ptr);
    }
    std::shared_lock lock(g_raw_mtx);
    auto it = g_raw_class_map.find(ptr);
    if (it != g_raw_class_map.end()) return it->second;
    return static_cast<ObjcClass*>(ptr);
}

// Superclass link read without g_objc_mtx (isKindOfClass on the new paths). The links are written only while an
// image's metadata is registered (register_macho_objc_metadata stores them with release), never torn on AArch64.
ObjcClass* superclass_of(const ObjcClass* c) { return __atomic_load_n(&c->superclass, __ATOMIC_ACQUIRE); }

// --- Per-thread statistics (runtime audit O4) ---
// The object and autorelease counters were shared atomics: every alloc and release did two read-modify-writes on its
// class's cache line (ObjcClass::live / created: the same line for every NSAutoreleasePool of every thread), every
// pool push, autorelease and pool release one more on a g_ar_* counter. On the new paths each thread adds to its own
// block instead (still an atomic add, but on a line no other thread writes, so it costs a few cycles and no cache-line
// transfer) and log_object_stats sums the blocks. Blocks are never freed: they stay on g_stats_all, which the logger
// walks without a lock, and the block of an exited thread goes to the next new thread, which keeps adding to the same
// totals. An update that arrives after the owner gave its block back (a later thread-exit destructor releasing an
// object) is still an atomic add, so two writers on one block lose nothing.
enum StatId : unsigned {
    kStArAdded,       // autoreleases that went into a pool (g_ar_added on the legacy paths)
    kStArReleased,    // objects released by pool pops / checkpoint (g_ar_released)
    kStArNoPool,      // autoreleases on a thread with no pool open (g_ar_no_pool)
    kStArPushes,      // pools pushed (g_ar_pushes)
    kStArIgnored,     // autoreleases ignored, class not pool-managed (g_ar_ignored)
    kStPoolReused,    // NSAutoreleasePool objects taken from the thread's free list
    kStPoolFresh,     // NSAutoreleasePool objects calloc'ed (free list empty)
    kStSuperHits,     // objc_msgSendSuper2 lookups answered by g_super_cache
    kStSuperMisses,   // objc_msgSendSuper2 lookups under g_objc_mtx
    kStKindOf,        // -isKindOfClass: / objc_opt_isKindOfClass on the lock-free path
    kStRvElided,      // objc_retainAutoreleasedReturnValue / claim took the callee's reference: no pool, no retain
    kStRvNotManaged,  // objc_autoreleaseReturnValue of a class that is not pool-managed (no hand-off, see below)
    kStRvOutside,     // objc_autoreleaseReturnValue returning outside the game image (our C++ called the method)
    kStRvNoMarker,    // objc_autoreleaseReturnValue whose caller has no `mov x29, x29` after the call
    kStRvStale,       // a hand-off that the next call did not claim (given to the pool instead)
    kStOwedMade,      // autorelease_owed: objects handed out at +0 whose creating pool took an entry
    kStOwedNoPool,    // autorelease_owed on a thread with no pool open (the object stays, as before 0.3.65)
    kStOwedVouched,   // vouch_unkept: a use that keeps no pointer
    kStOwedReleased,  // released when the creating pool closed (vouched for)
    kStOwedLeft,      // the creating pool closed with nobody vouching: the object stays, as before 0.3.65
    kStOwedAutoreleased,  // of kStOwedMade: owed because the game autoreleased it (ObjcClass::owed_on_autorelease)
    kStOwedKept,      // keep_owed took an owed object out of its pool's reach: never released by it (issue 28)
    kStCount
};
struct ClassStats {
    std::atomic<int64_t> live{0};
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> ignored{0};
};
constexpr uint32_t kClassStatsChunk = 128;   // classes per chunk (3 KiB, allocated when the thread first counts one)
constexpr uint32_t kClassStatsChunks = 128;  // index limit 16384; a class past it keeps its shared atomics
// Cache-line aligned, like the blocks: two threads' allocations never share a line.
struct alignas(64) ClassStatsChunk {
    ClassStats c[kClassStatsChunk];
};
struct alignas(64) ThreadStats {
    std::atomic<uint64_t> n[kStCount]{};
    std::atomic<ClassStatsChunk*> chunks[kClassStatsChunks]{};
    ThreadStats* next_all = nullptr;   // registry link, set before the block is published on g_stats_all
    ThreadStats* next_free = nullptr;  // free-list link (g_stats_mtx)
};
std::atomic<ThreadStats*> g_stats_all{nullptr};
std::mutex g_stats_mtx;               // the free list below
ThreadStats* g_stats_free = nullptr;  // blocks of exited threads
std::atomic<uint32_t> g_next_stats_index{1};  // next ObjcClass::stats_index (0 = none)
thread_local ThreadStats* t_stats = nullptr;  // trivially destructible: still valid during thread-exit destructors

void note_thread_stats_attached();  // defined with PoolTls: its destructor gives the block back at thread exit

ThreadStats* attach_thread_stats() {
    ThreadStats* s = nullptr;
    {
        std::lock_guard lock(g_stats_mtx);
        s = g_stats_free;
        if (s) {
            g_stats_free = s->next_free;
            s->next_free = nullptr;
        }
    }
    if (!s) {
        s = new ThreadStats();
        ThreadStats* head = g_stats_all.load(std::memory_order_relaxed);
        do {
            s->next_all = head;
        } while (!g_stats_all.compare_exchange_weak(head, s, std::memory_order_release, std::memory_order_relaxed));
    }
    t_stats = s;
    note_thread_stats_attached();
    return s;
}

// Thread exit: the block goes to the free list. t_stats keeps pointing at it (see above: late adds stay exact).
void detach_thread_stats() {
    ThreadStats* s = t_stats;
    if (!s) return;
    std::lock_guard lock(g_stats_mtx);
    s->next_free = g_stats_free;
    g_stats_free = s;
}

inline ThreadStats* thread_stats() {
    ThreadStats* s = t_stats;
    return s ? s : attach_thread_stats();
}
inline void stat_add(StatId id, uint64_t v = 1) { thread_stats()->n[id].fetch_add(v, std::memory_order_relaxed); }
// The shared counter on the legacy paths, the thread's block otherwise.
inline void count_event(StatId id, std::atomic<uint64_t>& shared, uint64_t v = 1) {
    if (legacy()) {
        shared.fetch_add(v, std::memory_order_relaxed);
    } else {
        stat_add(id, v);
    }
}
uint64_t stat_total(StatId id) {
    uint64_t sum = 0;
    for (const ThreadStats* s = g_stats_all.load(std::memory_order_acquire); s; s = s->next_all) {
        sum += s->n[id].load(std::memory_order_relaxed);
    }
    return sum;
}

// The calling thread's counters of `cls`, nullptr when the class has no index (it then uses its shared atomics).
ClassStats* class_stats(const ObjcClass* cls) {
    const uint32_t idx = cls->stats_index;
    if (idx == 0 || idx >= kClassStatsChunk * kClassStatsChunks) return nullptr;
    std::atomic<ClassStatsChunk*>& slot = thread_stats()->chunks[idx / kClassStatsChunk];
    ClassStatsChunk* chunk = slot.load(std::memory_order_acquire);
    if (!chunk) {
        // Normally only the owner writes here; the CAS covers a late writer on a block handed to a new thread.
        auto* fresh = new ClassStatsChunk();
        if (slot.compare_exchange_strong(chunk, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
            chunk = fresh;
        } else {
            delete fresh;
        }
    }
    return &chunk->c[idx % kClassStatsChunk];
}

void count_object_created(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->live.fetch_add(1, std::memory_order_relaxed);
            cs->created.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->live.fetch_add(1, std::memory_order_relaxed);
    cls->created.fetch_add(1, std::memory_order_relaxed);
}
void count_object_freed(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->live.fetch_sub(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->live.fetch_sub(1, std::memory_order_relaxed);
}
void count_autorelease_ignored(ObjcClass* cls) {
    if (!legacy()) {
        if (ClassStats* cs = class_stats(cls)) {
            cs->ignored.fetch_add(1, std::memory_order_relaxed);
            return;
        }
    }
    cls->autorelease_ignored.fetch_add(1, std::memory_order_relaxed);
}

uint64_t imp_slot(const ImpCache* c, uintptr_t isa, uintptr_t sel) {
    return ((isa ^ (sel << 7)) * kImpHashMul) >> c->shift;
}

ImpCache* new_imp_cache(uint64_t capacity) {
    uint32_t bits = 0;
    while ((1ULL << bits) < capacity) ++bits;
    const size_t bytes = offsetof(ImpCache, entries) + sizeof(ImpCacheEntry) * (1ULL << bits);
    auto* c = static_cast<ImpCache*>(std::calloc(1, bytes));
    if (!c) return nullptr;
    c->mask = (1ULL << bits) - 1;
    c->shift = 64 - bits;
    c->mul = kImpHashMul;
    c->count = 0;
    return c;
}

// Caller holds g_imp_cache_mtx.
void imp_cache_put_locked(ImpCache* c, uintptr_t isa, uintptr_t sel, uintptr_t imp) {
    for (uint64_t i = imp_slot(c, isa, sel);; i = (i + 1) & c->mask) {
        ImpCacheEntry& e = c->entries[i];
        const uintptr_t k = e.isa.load(std::memory_order_relaxed);
        if (k == 0) {
            e.sel.store(sel, std::memory_order_relaxed);
            e.imp.store(imp, std::memory_order_relaxed);
            e.isa.store(isa, std::memory_order_release);
            ++c->count;
            return;
        }
        if (k == isa && e.sel.load(std::memory_order_relaxed) == sel) return;  // raced with another inserter
    }
}

// `epoch` is g_imp_epoch read before the lookup that produced `imp`: a method registered (or classes linked) while
// that lookup ran bumps the epoch, and the possibly stale result is then not cached. `table` is mlr_objc_imp_cache or
// g_super_cache.
void imp_cache_insert_into(std::atomic<ImpCache*>& table, uint64_t min_capacity, uintptr_t isa, uintptr_t sel,
                           uintptr_t imp, uint64_t epoch) {
    if (isa == 0 || sel == 0 || imp == 0) return;
    std::lock_guard lock(g_imp_cache_mtx);
    if (g_imp_epoch.load(std::memory_order_relaxed) != epoch) return;
    ImpCache* c = table.load(std::memory_order_relaxed);
    if (!c || (c->count + 1) * 2 > c->mask + 1) {
        // Grow (or create): keep the load factor <= 1/2, so a probe always meets an empty slot quickly.
        const uint64_t cap = c ? (c->mask + 1) * 2 : min_capacity;
        ImpCache* n = new_imp_cache(cap);
        if (!n) return;
        if (c) {
            for (uint64_t i = 0; i <= c->mask; ++i) {
                const uintptr_t k = c->entries[i].isa.load(std::memory_order_relaxed);
                if (k) {
                    imp_cache_put_locked(n, k, c->entries[i].sel.load(std::memory_order_relaxed),
                                         c->entries[i].imp.load(std::memory_order_relaxed));
                }
            }
            g_imp_cache_retired.push_back(c);
        }
        table.store(n, std::memory_order_release);
        c = n;
    }
    imp_cache_put_locked(c, isa, sel, imp);
}

void imp_cache_insert(uintptr_t isa, uintptr_t sel, uintptr_t imp, uint64_t epoch) {
    imp_cache_insert_into(mlr_objc_imp_cache, kImpCacheMinCapacity, isa, sel, imp, epoch);
}

// The C++ twin of the probe in mlr_objc_msgSend: the cached IMP of (key, sel), 0 on a miss. Lock-free; entries are
// published before their key (release), which is read with acquire.
uintptr_t imp_cache_probe(const ImpCache* c, uintptr_t key, uintptr_t sel) {
    for (uint64_t i = imp_slot(c, key, sel);; i = (i + 1) & c->mask) {
        const ImpCacheEntry& e = c->entries[i];
        const uintptr_t k = e.isa.load(std::memory_order_acquire);
        if (k == 0) return 0;
        if (k == key && e.sel.load(std::memory_order_relaxed) == sel) return e.imp.load(std::memory_order_relaxed);
    }
}

// Method tables or class links changed: every cached lookup may be stale (objc_msgSend and objc_msgSendSuper2 alike).
void imp_cache_invalidate() {
    std::lock_guard lock(g_imp_cache_mtx);
    g_imp_epoch.fetch_add(1, std::memory_order_relaxed);
    ImpCache* c = mlr_objc_imp_cache.exchange(nullptr, std::memory_order_acq_rel);
    if (c) {
        g_imp_cache_retired.push_back(c);
        g_imp_invalidations.fetch_add(1, std::memory_order_relaxed);
    }
    if (ImpCache* s = g_super_cache.exchange(nullptr, std::memory_order_acq_rel)) g_imp_cache_retired.push_back(s);
}

// The IMP that unimplemented selectors resolve to (mlr_objc_unimplemented_sel, cached like any IMP).
IMP unimplemented_imp() { return reinterpret_cast<IMP>(&mlr_objc_unimplemented_sel); }

}  // namespace

ImpCacheStats imp_cache_stats() {
    ImpCacheStats s;
    s.slow_lookups = g_imp_slow_lookups.load(std::memory_order_relaxed);
    s.invalidations = g_imp_invalidations.load(std::memory_order_relaxed);
    std::lock_guard lock(g_imp_cache_mtx);
    if (const ImpCache* c = mlr_objc_imp_cache.load(std::memory_order_relaxed)) {
        s.entries = c->count;
        s.capacity = c->mask + 1;
    }
    return s;
}

SEL register_selector(const char* name) {
    if (!name) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    auto it = g_selectors.find(std::string_view(name));
    if (it != g_selectors.end()) return it->second;
    char* interned = strdup(name);
    g_selectors.emplace(interned, interned);
    return interned;
}

ObjcClass* register_class(const char* name, ObjcClass* superclass, size_t instance_size) {
    std::lock_guard lock(g_objc_mtx);
    if (auto it = g_classes.find(std::string_view(name)); it != g_classes.end()) {
        return it->second;
    }
    auto* meta = new ObjcClass();
    meta->name = strdup(name);
    meta->is_metaclass = true;
    meta->superclass = superclass ? superclass->isa : g_ns_object_meta;
    meta->isa = g_ns_object_meta ? g_ns_object_meta : meta;
    meta->instance_size = sizeof(ObjcClass);
    meta->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);

    auto* cls = new ObjcClass();
    cls->name = meta->name;
    cls->isa = meta;
    cls->superclass = superclass;
    cls->instance_size = instance_size;
    cls->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);

    g_classes.emplace(cls->name, cls);
    return cls;
}

void register_method(ObjcClass* cls, const char* sel_name, IMP imp) {
    if (!cls || !sel_name || !imp) return;
    SEL s = register_selector(sel_name);
    {
        std::lock_guard lock(g_objc_mtx);
        cls->methods[s] = imp;
    }
    imp_cache_invalidate();
}

void register_class_method(ObjcClass* cls, const char* sel_name, IMP imp) {
    if (!cls || !cls->isa || !sel_name || !imp) return;
    SEL s = register_selector(sel_name);
    {
        std::lock_guard lock(g_objc_mtx);
        cls->isa->methods[s] = imp;
    }
    imp_cache_invalidate();
}

ObjcClass* lookup_class(const char* name) {
    if (!name) return nullptr;
    std::lock_guard lock(g_objc_mtx);
    auto it = g_classes.find(std::string_view(name));
    return (it != g_classes.end()) ? it->second : nullptr;
}

std::vector<ObjcClass*> game_classes_implementing(const char* sel) {
    std::vector<ObjcClass*> out;
    if (!sel) return out;
    {
        std::lock_guard lock(g_objc_mtx);
        for (const auto& [name, cls] : g_classes) {
            if (cls && cls->from_game && cls->methods.find(std::string_view(sel)) != cls->methods.end()) out.push_back(cls);
        }
    }
    std::sort(out.begin(), out.end(), [](const ObjcClass* a, const ObjcClass* b) {
        return std::strcmp(a->name ? a->name : "", b->name ? b->name : "") < 0;
    });
    return out;
}

// Game-facing objc_lookUpClass / objc_getClass / NSClassFromString: a nil class silently turns every message to
// it into a no-op (how MTLVertexDescriptor went missing until 0.1.15), so unknown names are logged once.
ObjcClass* rt_lookup_class_logged(const char* name) {
    if (name) note_controller_api(name);
    ObjcClass* c = lookup_class(name);
    if (!c && name) {
        static std::mutex s_mtx;
        static std::unordered_set<std::string> s_seen;
        bool first = false;
        {
            std::lock_guard lock(s_mtx);
            first = s_seen.size() < 512 && s_seen.insert(name).second;
        }
        if (first) {
            MLR_LOGW(kTag, "objc_lookUpClass(\"%s\") -> nil: class not implemented (caller LR=%p)", name,
                     __builtin_return_address(0));
        }
    }
    return c;
}

// --- Object life cycle of the game's classes (objc_runtime.hpp) ------------------------------------------------------
namespace {
// Off by default since 0.1.77: on in 0.1.74-0.1.76 it crashed Palworld (a guest -dealloc freed through the game's own
// allocator memory this runtime had allocated: "FMallocBinned2 Attempt to realloc an unrecognized block"). Launcher Debug
// "Object life cycle (test)" turns it on.
std::atomic<bool> g_lifecycle{false};
std::atomic<uint64_t> g_lc_constructed{0}, g_lc_deallocs{0}, g_lc_destructed{0};
// The count an object carries while its -dealloc runs: a retain / release pair inside it (objc4 allows them) must
// not reach zero again. The memory is freed after -dealloc and the destructors, whatever the count is then.
constexpr int32_t kDeallocatingCount = 1 << 29;

// Constructors of the class chain, root first (objc4 object_cxxConstructFromClass).
void run_cxx_constructors(ObjcObject* obj, ObjcClass* cls) {
    ObjcClass* chain[64];
    int n = 0;
    for (ObjcClass* c = cls; c && n < 64; c = c->superclass) chain[n++] = c;
    static const SEL s_ctor = register_selector(".cxx_construct");
    for (int i = n - 1; i >= 0; --i) {
        if (IMP f = chain[i]->own_cxx_construct) {
            reinterpret_cast<void* (*)(void*, SEL)>(f)(obj, s_ctor);
            g_lc_constructed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The destructors of the class chain, leaf first (objc4 object_cxxDestructFromClass).
void run_cxx_destructors(ObjcObject* obj, ObjcClass* cls) {
    static const SEL s_dtor = register_selector(".cxx_destruct");
    for (ObjcClass* c = cls; c; c = c->superclass) {
        if (IMP f = c->own_cxx_destruct) {
            reinterpret_cast<void (*)(void*, SEL)>(f)(obj, s_dtor);
            g_lc_destructed.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The object whose -dealloc chain runs on this thread, and whether it reached NSObject's -dealloc (objc4: that one
// destroys the instance and frees it; a class whose -dealloc does not call [super dealloc] keeps or frees the memory
// itself, as Unreal's FApplePlatformObject does through its own allocator).
thread_local ObjcObject* t_dealloc_obj = nullptr;
thread_local bool t_dealloc_reached_root = false;
std::atomic<uint64_t> g_lc_kept{0};  // -dealloc chains that did not end in NSObject's: memory not freed by us

// The last reference went: -dealloc (when a class of the chain has one), then the destructors. Returns whether the
// runtime frees the memory now (false: the class's own -dealloc took the object over without [super dealloc]).
bool run_dealloc(ObjcObject* obj, HostObjHeader* hdr) {
    ObjcClass* cls = hdr->cls;
    hdr->refcount.store(kDeallocatingCount, std::memory_order_relaxed);
    bool has_dealloc = false;
    for (ObjcClass* c = cls; c; c = c->superclass) {
        if (c->own_dealloc) { has_dealloc = true; break; }
    }
    if (!has_dealloc) {
        run_cxx_destructors(obj, cls);
        return true;
    }
    ObjcObject* const saved_obj = t_dealloc_obj;
    const bool saved_reached = t_dealloc_reached_root;
    t_dealloc_obj = obj;
    t_dealloc_reached_root = false;
    static const SEL s_dealloc = register_selector("dealloc");
    mlr_objc_msgSend(obj, s_dealloc);  // the most derived -dealloc; [super dealloc] ends in NSObject's (ns_dealloc)
    const bool reached = t_dealloc_reached_root;
    t_dealloc_obj = saved_obj;
    t_dealloc_reached_root = saved_reached;
    g_lc_deallocs.fetch_add(1, std::memory_order_relaxed);
    if (!reached) g_lc_kept.fetch_add(1, std::memory_order_relaxed);
    return reached;
}

// NSObject -dealloc: the end of a [super dealloc] chain. The destructors run here (objc4 objc_destructInstance); the
// memory is freed by release_object once -dealloc has returned. Sent outside release_object (a game calling -dealloc
// itself) it does nothing.
void ns_dealloc(ObjcObject* self, SEL) {
    if (!self || self != t_dealloc_obj || t_dealloc_reached_root) return;
    t_dealloc_reached_root = true;
    HostObjHeader* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(self) - sizeof(HostObjHeader));
    run_cxx_destructors(self, hdr->cls);
}
}  // namespace

void set_object_lifecycle(bool on) { g_lifecycle.store(on, std::memory_order_relaxed); }
bool object_lifecycle() { return g_lifecycle.load(std::memory_order_relaxed); }

ObjcObject* alloc_object(ObjcClass* cls, size_t size_bytes) {
    cls = normalize_class(cls);  // raw guest class -> host class (lock-free on the new paths)
    size_t cls_sz = cls ? cls->instance_size : sizeof(ObjcObject);
    if (cls_sz > 64ULL * 1024 * 1024) {
        MLR_LOGE(kTag, "Suspicious instance_size=%zu for class %p (%s), clamping",
                 cls_sz, static_cast<void*>(cls), (cls && cls->name) ? cls->name : "?");
        cls_sz = sizeof(ObjcObject);
    }
    size_t body_sz = std::max<size_t>(std::max<size_t>(size_bytes, cls_sz), sizeof(ObjcObject));
    auto* raw = static_cast<uint8_t*>(std::calloc(1, sizeof(HostObjHeader) + body_sz));
    if (!raw) {
        MLR_LOGE(kTag, "calloc failed in alloc_object(body_sz=%zu)", body_sz);
        std::abort();
    }
    auto* hdr = reinterpret_cast<HostObjHeader*>(raw);
    hdr->magic = kHostObjMagic;
    hdr->refcount.store(1, std::memory_order_relaxed);
    hdr->dtor = nullptr;
    hdr->cls = cls;
    if (cls) count_object_created(cls);
    auto* obj = reinterpret_cast<ObjcObject*>(raw + sizeof(HostObjHeader));
    obj->isa = cls;
    // objc4 runs the constructors at every allocation; only the destruction side follows the life cycle switch.
    if (cls && cls->cxx_construct_in_chain) run_cxx_constructors(obj, cls);
    return obj;
}

namespace {
bool is_valid_heap_objc_ptr(const void* p) {
    uintptr_t u = reinterpret_cast<uintptr_t>(p) & 0x00FFFFFFFFFFFFFFULL;
    return u >= 0x10000ULL && (u & 0x7ULL) == 0;
}
HostObjHeader* header_of(ObjcObject* obj) {
    return reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
}
}  // namespace

// Logging half of mlr_objc_unimplemented_sel: once per (class, selector), with the guest call site (objc_msgSend
// branches to the IMP, so the stub's LR is the instruction after the caller's bl) and the thread. Runs on every such
// message, so the "already logged" check stays cheap (pointer pair, no string building). The receiver is checked
// before its isa is read: the slow path also hands this IMP to receivers that are no heap object at all.
extern "C" void mlr_objc_log_unimplemented(void* self, SEL op, void* caller) {
    struct PairHash {
        size_t operator()(const std::pair<const void*, const void*>& p) const noexcept {
            return std::hash<const void*>{}(p.first) * 31 ^ std::hash<const void*>{}(p.second);
        }
    };
    static std::mutex s_warn_mtx;
    static std::unordered_set<std::pair<const void*, const void*>, PairHash> s_warned;
    const bool valid = is_valid_heap_objc_ptr(self);
    const ObjcObject* obj = static_cast<const ObjcObject*>(self);
    const ObjcClass* cls = (valid && obj->isa) ? normalize_class(obj->isa) : nullptr;
    // Invalid receivers share one key per selector (their "class" would be whatever the pointer points at).
    const void* key_cls = valid ? static_cast<const void*>(cls) : reinterpret_cast<const void*>(1);
    // The pairs this thread already took to the table below: a game may send an unimplemented selector on a hot path
    // from several threads, and until 2026-12-08 every such message took s_warn_mtx.
    struct SeenPair {
        const void* cls = nullptr;
        const void* sel = nullptr;
    };
    thread_local SeenPair t_seen[64];
    SeenPair& slot = t_seen[((reinterpret_cast<uintptr_t>(key_cls) >> 4) ^ (reinterpret_cast<uintptr_t>(op) >> 3)) & 63];
    if (slot.cls == key_cls && slot.sel == op && op != nullptr) return;
    bool first = false;
    {
        std::lock_guard lock(s_warn_mtx);
        first = s_warned.size() < 4096 && s_warned.insert({key_cls, op}).second;
    }
    slot.cls = key_cls;
    slot.sel = op;
    if (!first) return;
    const char* cls_name = !valid ? "<invalid receiver>" : (cls && cls->name) ? cls->name : "<no class>";
    const char kind = (cls && cls->is_metaclass) ? '+' : '-';
    const ThreadLabel thread;
    if (const uint64_t vm = game_vm_of(caller)) {
        MLR_LOGW(kTag, "Unimplemented ObjC selector: %c[%s %s] (receiver %p), called from game vm 0x%llx, thread %s",
                 kind, cls_name, op ? op : "<null>", self, static_cast<unsigned long long>(vm), thread.text);
    } else {
        MLR_LOGW(kTag, "Unimplemented ObjC selector: %c[%s %s] (receiver %p), called from %p (outside the game "
                 "image), thread %s", kind, cls_name, op ? op : "<null>", self, caller, thread.text);
    }
}

uint64_t game_vm_address(const void* host_addr) { return game_vm_of(host_addr); }

const ObjcClass* object_class(const void* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return nullptr;
    void* isa = static_cast<const ObjcObject*>(obj)->isa;
    return isa ? normalize_class(isa) : nullptr;
}

namespace {
// Blocks are not host objects (no header in front): a heap block keeps its count in its flags. Until 0.3.8 objc_retain and
// objc_release did nothing on one, so every block ARC code copied (objc_retainBlock ... objc_release) stayed for ever.
bool is_malloc_block(const ObjcObject* obj) {
    return static_cast<const void*>(obj->isa) == static_cast<const void*>(darwin_NSConcreteMallocBlock);
}
// The references objc_setAssociatedObject took for an object that is being freed.
void drop_associations(ObjcObject* obj) {
    std::unordered_map<const void*, Association> gone;
    {
        std::lock_guard lock(g_objc_mtx);
        auto it = g_assoc_objects.find(obj);
        if (it == g_assoc_objects.end()) return;
        gone.swap(it->second);
        g_assoc_objects.erase(it);
    }
    for (auto& [key, a] : gone) {
        if (a.owned) release_object(static_cast<ObjcObject*>(a.value));
    }
}
}  // namespace

void retain_object(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) {
        hdr->refcount.fetch_add(1, std::memory_order_relaxed);
    } else if (is_malloc_block(obj)) {
        darwin_Block_copy(obj);  // counts up, as on macOS: one count whichever API is used (objc_release, Block_release)
    }
}

bool try_retain_object(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return false;
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic != kHostObjMagic) return false;
    int32_t rc = hdr->refcount.load(std::memory_order_relaxed);
    while (rc > 0) {
        if (hdr->refcount.compare_exchange_weak(rc, rc + 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;  // the last reference is gone: its dtor runs or ran
}

int64_t retain_count(const ObjcObject* obj) {
    if (!obj) return 0;
    if (!is_valid_heap_objc_ptr(obj)) return 1;
    const auto* hdr = reinterpret_cast<const HostObjHeader*>(reinterpret_cast<const uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) {
        const int32_t rc = hdr->refcount.load(std::memory_order_relaxed);
        return rc > 0 ? rc : 1;
    }
    return 1;
}

// --- Weak references (objc_storeWeak / objc_loadWeakRetained / objc_destroyWeak / objc_initWeak ...) ------------------
// A table object -> the __weak variables that point at it. When the object's last reference goes, the variables are
// set to nil under the table's lock before the memory is freed; objc_loadWeakRetained takes a reference only from an
// object whose count is not already zero, under the same lock, so it never resurrects one being freed. Objects that
// are not ours (no host header) are stored as plain pointers and never cleared.
namespace {
std::mutex g_weak_mtx;
std::unordered_map<ObjcObject*, std::vector<void**>> g_weak_table;
std::atomic<uint32_t> g_weak_objects{0};  // fast path: no lock in release_object while no object has weak refs

bool host_object(ObjcObject* obj) {
    return is_valid_heap_objc_ptr(obj) && header_of(obj)->magic == kHostObjMagic;
}
void weak_unregister_locked(ObjcObject* obj, void** slot) {
    auto it = g_weak_table.find(obj);
    if (it == g_weak_table.end()) return;
    auto& v = it->second;
    v.erase(std::remove(v.begin(), v.end(), slot), v.end());
    if (v.empty()) {
        g_weak_table.erase(it);
        g_weak_objects.fetch_sub(1, std::memory_order_relaxed);
    }
}
void weak_register_locked(ObjcObject* obj, void** slot) {
    auto& v = g_weak_table[obj];
    if (v.empty()) g_weak_objects.fetch_add(1, std::memory_order_relaxed);
    v.push_back(slot);
}
// The object is being freed: its weak variables become nil.
void weak_clear_for(ObjcObject* obj) {
    if (g_weak_objects.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(g_weak_mtx);
    auto it = g_weak_table.find(obj);
    if (it == g_weak_table.end()) return;
    for (void** slot : it->second) {
        if (*slot == obj) *slot = nullptr;
    }
    g_weak_table.erase(it);
    g_weak_objects.fetch_sub(1, std::memory_order_relaxed);
}
}  // namespace

void* weak_store(void** slot, void* value) {
    if (!slot) return value;
    auto* nv = static_cast<ObjcObject*>(value);
    std::lock_guard lock(g_weak_mtx);
    auto* old = static_cast<ObjcObject*>(*slot);
    if (old && host_object(old)) weak_unregister_locked(old, slot);
    // An object already on its way out is stored as nil, as objc4 does for a deallocating object.
    if (nv && host_object(nv) && header_of(nv)->refcount.load(std::memory_order_acquire) <= 0) nv = nullptr;
    *slot = nv;
    if (nv && host_object(nv)) weak_register_locked(nv, slot);
    return nv;
}

void* weak_load_retained(void** slot) {
    if (!slot) return nullptr;
    std::lock_guard lock(g_weak_mtx);
    auto* obj = static_cast<ObjcObject*>(*slot);
    if (!obj) return nullptr;
    if (!host_object(obj)) return obj;
    auto& rc = header_of(obj)->refcount;
    int32_t n = rc.load(std::memory_order_acquire);
    while (n > 0 && !rc.compare_exchange_weak(n, n + 1, std::memory_order_acq_rel)) {}
    return n <= 0 ? nullptr : obj;
}

void weak_destroy(void** slot) { weak_store(slot, nullptr); }

void weak_move(void** dst, void** src) {  // objc_moveWeak: dst takes src's object, src becomes nil
    if (!dst || !src) return;
    void* obj = weak_load_retained(src);
    weak_store(dst, obj);
    weak_store(src, nullptr);
    if (obj) release_object(static_cast<ObjcObject*>(obj));
}

void release_object(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) {
        if (hdr->refcount.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            weak_clear_for(obj);
            if (hdr->cls && hdr->cls->lifecycle_in_chain && g_lifecycle.load(std::memory_order_relaxed)) {
                // The class's own -dealloc took the object over (no [super dealloc]): its memory is not ours to free.
                if (!run_dealloc(obj, hdr)) return;
            }
            if (hdr->flags.load(std::memory_order_acquire) & kHdrAssoc) drop_associations(obj);
            if (hdr->dtor) hdr->dtor(obj);
            if (hdr->cls) count_object_freed(hdr->cls);
            hdr->magic = 0;  // a stale extra release of freed memory must not run the dtor twice
            std::free(hdr);
        }
    } else if (is_malloc_block(obj)) {
        darwin_Block_release(obj);
    }
}

void set_object_dtor(ObjcObject* obj, void (*dtor)(ObjcObject*)) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic == kHostObjMagic) hdr->dtor = dtor;
}

// --- Autorelease pools --------------------------------------------------------------------------------------------
// Until 0.1.95 objc_autorelease was the identity, objc_autoreleasePoolPop did nothing and NSAutoreleasePool did not
// exist (objc_lookUpClass("NSAutoreleasePool") -> nil in every log since 0.1.15, from the game's Metal backend): no
// object returned at +0 was ever released. See docs/optimization-audit-3.md, A1.
namespace {
std::atomic<bool> g_autorelease_enabled{true};
std::atomic<uint64_t> g_ar_added{0}, g_ar_released{0}, g_ar_no_pool{0}, g_ar_pushes{0}, g_ar_ignored{0};

// --- Objects owed to a pool (0.3.65) ---
// Foundation's convenience constructors (+stringWithFormat:, +stringWithUTF8String: ...) return an object that the
// current pool releases. Ours returned it with one reference that nobody released, because host code keeps such
// objects by plain pointer in many places (containers that do not retain, see frameworks_core.cpp), so honouring
// autorelease for the whole class would free objects that are still pointed at. A Unity game's Metal code names every
// pass, buffer and texture with such a string: The Long Dark made 340-400 of them a frame and the count of live
// NSString objects reached a million in 80 s of play (log 0.3.60 153211).
// So the release is tied to a use that is known to keep nothing: the constructor puts a tagged entry for the object
// into the thread's innermost pool (autorelease_owed), a method that reads the object and keeps no pointer vouches for
// it (vouch_unkept: -setLabel:, -pushDebugGroup: ...), and when that pool closes the object is released if somebody
// vouched and left as it was otherwise. An object that was vouched for is therefore released exactly when Foundation
// would release it; everything else behaves as before.
constexpr uintptr_t kOwedEntry = 1;  // low bit of a PoolTls::objs entry (objects are 16-byte aligned)

// Who autoreleases objects of classes that are not pool-managed (a counted no-op that leaves the reference for good):
// the return addresses the calls came from, for the "ObjC objects" log line. The Long Dark showed 140-170 such calls a
// frame on NSString (log 0.3.60 153211) and nothing said from where. One slot per return address, found by a short
// probe; an address that finds no slot is not counted (the table holds the first 64 call sites seen).
struct IgnoredCaller {
    std::atomic<uintptr_t> ra{0};
    std::atomic<const ObjcClass*> cls{nullptr};  // of the latest call from there
    std::atomic<uint64_t> n{0};
};
constexpr unsigned kIgnoredCallers = 64;
IgnoredCaller g_ignored_callers[kIgnoredCallers];

void note_ignored_caller(const ObjcClass* cls, const void* ra) {
    const auto u = reinterpret_cast<uintptr_t>(ra);
    if (!u) return;
    auto i = static_cast<unsigned>((static_cast<uint64_t>(u >> 2) * kImpHashMul) >> 58);
    for (unsigned k = 0; k < 8; ++k, i = (i + 1) % kIgnoredCallers) {
        IgnoredCaller& c = g_ignored_callers[i];
        uintptr_t cur = c.ra.load(std::memory_order_relaxed);
        if (cur == 0 && c.ra.compare_exchange_strong(cur, u, std::memory_order_relaxed)) cur = u;
        if (cur != u) continue;
        c.cls.store(cls, std::memory_order_relaxed);
        c.n.fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

// For the log: "game vm 0x..." inside the main executable, "runtime+0x..." inside this library (tools resolve it with
// the build's symbols), the plain address in any other image of the game (the log's "Mapped ... at" lines place it).
std::string caller_place(uintptr_t ra) {
    char b[64];
    if (const uint64_t vm = game_vm_of(reinterpret_cast<const void*>(ra))) {
        std::snprintf(b, sizeof(b), "game vm 0x%llx", static_cast<unsigned long long>(vm));
        return b;
    }
    Dl_info own{}, at{};
    if (dladdr(reinterpret_cast<const void*>(&caller_place), &own) && dladdr(reinterpret_cast<const void*>(ra), &at) &&
        own.dli_fbase && at.dli_fbase == own.dli_fbase) {
        std::snprintf(b, sizeof(b), "runtime+0x%zx", static_cast<size_t>(ra - reinterpret_cast<uintptr_t>(own.dli_fbase)));
        return b;
    }
    std::snprintf(b, sizeof(b), "0x%zx", static_cast<size_t>(ra));
    return b;
}

void owed_pool_closed(ObjcObject* obj) {
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;  // freed by an unbalanced release of the game
    const uint32_t was = hdr->flags.fetch_and(~(kHdrOwed | kHdrVouched), std::memory_order_acq_rel);
    if ((was & (kHdrOwed | kHdrVouched)) == (kHdrOwed | kHdrVouched)) {
        stat_add(kStOwedReleased);
        release_object(obj);
    } else if (was & kHdrOwed) {
        stat_add(kStOwedLeft);
    }
}

struct PoolTls {
    static constexpr size_t kNoMark = ~size_t{0};
    static constexpr uint32_t kFreePoolObjs = 16;  // deeper than the game's pool nesting on any one thread
    std::vector<ObjcObject*> objs;  // autoreleased objects, oldest first
    uint32_t depth = 0;             // pools open on this thread
    bool warned = false;
    bool owns_stats = false;  // this thread attached a ThreadStats block: hand it back at thread exit
    size_t checkpoint_mark = kNoMark;  // objs.size() at the previous autorelease checkpoint hit (kNoMark = none yet)
    // The runtime's own frame pool on this thread (set_frame_pools): its mark (kNoMark = none open), the pool depth
    // with it innermost, and whether a frame was presented from this thread since it was last renewed.
    size_t frame_mark = kNoMark;
    uint32_t frame_depth = 0;
    bool frame_pending = false;
    // Runtime audit O10: the object objc_autoreleaseReturnValue handed to the caller at +1 instead of autoreleasing
    // it; the caller's objc_retainAutoreleasedReturnValue (right after the `mov x29, x29` marker) takes it.
    ObjcObject* rv_handoff = nullptr;
    // Runtime audit O4: NSAutoreleasePool objects of drained pools (header magic cleared), reused by the next +alloc
    // on this thread instead of a free() + calloc() pair per pool.
    uint32_t n_free_pool_objs = 0;
    ObjcObject* free_pool_objs[kFreePoolObjs] = {};

    void drain_to(size_t mark) {
        // Releasing may autorelease more objects or open and close pools: always take the newest entry.
        const bool shared_counter = legacy();
        uint64_t released = 0;
        while (objs.size() > mark) {
            ObjcObject* o = objs.back();
            objs.pop_back();
            if (reinterpret_cast<uintptr_t>(o) & kOwedEntry) {  // autorelease_owed: released only if vouched for
                owed_pool_closed(reinterpret_cast<ObjcObject*>(reinterpret_cast<uintptr_t>(o) & ~kOwedEntry));
                continue;
            }
            if (shared_counter) {
                g_ar_released.fetch_add(1, std::memory_order_relaxed);
            } else {
                ++released;
            }
            release_object(o);
        }
        if (released) stat_add(kStArReleased, released);
    }
    // A hand-off that the next runtime call did not claim (the protocol says it must): the object goes to the pool,
    // which is what objc_autoreleaseReturnValue would have done with it.
    void flush_handoff() {
        ObjcObject* h = rv_handoff;
        rv_handoff = nullptr;
        stat_add(kStRvStale);
        autorelease_object(h);
    }
    ~PoolTls() {  // thread exit: objc4 also releases what is left
        if (rv_handoff) flush_handoff();
        drain_to(0);
        for (uint32_t i = 0; i < n_free_pool_objs; ++i) std::free(header_of(free_pool_objs[i]));
        n_free_pool_objs = 0;
        if (owns_stats) detach_thread_stats();
    }
};
PoolTls& pool_tls() {
    thread_local PoolTls t;
    return t;
}

void note_thread_stats_attached() { pool_tls().owns_stats = true; }

ObjcClass* g_pool_class = nullptr;  // NSAutoreleasePool (register_objc_runtime)

// +alloc / objc_alloc of NSAutoreleasePool on the new paths: an object from the thread's free list, reset to what
// alloc_object returns (zeroed body, one reference, counted as created), or a fresh one when the list is empty.
ObjcObject* pool_object_alloc(ObjcClass* cls) {
    PoolTls& t = pool_tls();
    if (t.n_free_pool_objs == 0) {
        stat_add(kStPoolFresh);
        return alloc_object(cls, cls->instance_size);
    }
    ObjcObject* obj = t.free_pool_objs[--t.n_free_pool_objs];
    HostObjHeader* hdr = header_of(obj);
    std::memset(static_cast<void*>(obj), 0, cls->instance_size);  // the body alloc_object made for this class
    hdr->refcount.store(1, std::memory_order_relaxed);
    hdr->dtor = nullptr;
    hdr->flags.store(0, std::memory_order_relaxed);
    hdr->cls = cls;
    hdr->magic = kHostObjMagic;
    obj->isa = cls;
    count_object_created(cls);
    stat_add(kStPoolReused);
    return obj;
}

// -drain / -release of an NSAutoreleasePool on the new paths, after its pool was popped: keeps the object for the next
// +alloc when this is its last reference. false = not recyclable here (another reference, a dtor, a subclass, or the
// list is full): the caller releases it as before.
bool pool_object_recycle(ObjcObject* obj) {
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic || hdr->cls != g_pool_class || hdr->cls == nullptr || hdr->dtor) return false;
    PoolTls& t = pool_tls();
    if (t.n_free_pool_objs >= PoolTls::kFreePoolObjs) return false;
    int32_t expected = 1;
    if (!hdr->refcount.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) return false;
    hdr->magic = 0;  // as for freed memory: a stale retain / release of it is ignored, and no dtor runs
    count_object_freed(hdr->cls);
    t.free_pool_objs[t.n_free_pool_objs++] = obj;
    return true;
}
}  // namespace

void set_autorelease_enabled(bool enabled) { g_autorelease_enabled.store(enabled, std::memory_order_relaxed); }
bool autorelease_enabled() { return g_autorelease_enabled.load(std::memory_order_relaxed); }

void set_pool_managed(ObjcClass* cls, bool managed) {
    if (cls) cls->pool_managed.store(managed, std::memory_order_relaxed);
}
void set_owed_on_autorelease(ObjcClass* cls, bool on) {
    if (cls) cls->owed_on_autorelease.store(on, std::memory_order_relaxed);
}

size_t set_pool_managed_by_prefix(std::initializer_list<const char*> prefixes) {
    size_t n = 0;
    std::lock_guard lock(g_objc_mtx);
    for (auto& [name, cls] : g_classes) {
        for (const char* p : prefixes) {
            if (name.compare(0, std::strlen(p), p) == 0) {
                cls->pool_managed.store(true, std::memory_order_relaxed);
                ++n;
                break;
            }
        }
    }
    return n;
}

void* autorelease_pool_push() {
    PoolTls& t = pool_tls();
    ++t.depth;
    count_event(kStArPushes, g_ar_pushes);
    // Token = number of objects below this pool + 1 (never null). Popping an outer pool also pops the inner ones.
    return reinterpret_cast<void*>(static_cast<uintptr_t>(t.objs.size()) + 1);
}

namespace {
std::atomic<bool> g_frame_pools{false};
std::atomic<uint64_t> g_fp_renewed{0}, g_fp_released{0}, g_fp_waits{0}, g_fp_lost{0};

// A frame was presented from this thread and the game has just closed one of its pools: the runtime's frame pool is
// renewed when it is the innermost pool (no pool of the game open above it), so it only ever releases what was
// autoreleased in the game's outer scope since the previous renewal, a frame or more ago - what a pool around each
// frame would release. Opened the first time inside a pool of the game, never on a thread without one.
void frame_pool_renew(PoolTls& t) {
    if (t.frame_mark != PoolTls::kNoMark) {
        if (t.depth != t.frame_depth) {  // a pool of the game is open above the frame pool
            g_fp_waits.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        const size_t n = t.objs.size() > t.frame_mark ? t.objs.size() - t.frame_mark : 0;
        t.drain_to(t.frame_mark);
        if (t.depth) --t.depth;
        t.frame_mark = PoolTls::kNoMark;
        g_fp_released.fetch_add(n, std::memory_order_relaxed);
    }
    t.frame_pending = false;
    if (t.depth == 0) return;
    t.frame_mark = t.objs.size();
    ++t.depth;
    t.frame_depth = t.depth;
    if (g_fp_renewed.fetch_add(1, std::memory_order_relaxed) == 0) {
        const ThreadLabel thread;
        MLR_LOGI(kTag, "Frame autorelease pool: first opened on thread %s (inside %u pool(s) of the game); renewed after "
                 "each frame this thread presents", thread.text, t.depth - 1);
    }
}
}  // namespace

void set_frame_pools(bool on) { g_frame_pools.store(on, std::memory_order_relaxed); }

void autorelease_frame_presented() {
    if (!g_frame_pools.load(std::memory_order_relaxed)) return;
    pool_tls().frame_pending = true;
}

void autorelease_pool_pop(void* token) {
    if (!token) return;
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();  // never on a correct handshake; the pool then still releases the object
    const size_t mark = static_cast<size_t>(reinterpret_cast<uintptr_t>(token) - 1);
    if (t.depth) --t.depth;
    // A pool of the game below the frame pool was closed (pools close in order: with the frame pool innermost, the
    // depth falls under it): the frame pool's objects go with it.
    if (t.frame_mark != PoolTls::kNoMark && t.depth < t.frame_depth) {
        t.frame_mark = PoolTls::kNoMark;
        if (t.depth) --t.depth;
        g_fp_lost.fetch_add(1, std::memory_order_relaxed);
    }
    if (mark <= t.objs.size()) t.drain_to(mark);
    if (t.frame_pending) frame_pool_renew(t);
}

std::atomic<uintptr_t> g_autorelease_checkpoint_ra{0};

// One iteration of the checkpointed loop has ended (see objc_runtime.hpp). The first hit only records the mark:
// whatever the thread autoreleased before it (the loop's setup and its first iteration, a handful of objects) stays,
// as it would under objc4. Every later hit releases what was autoreleased since the previous one. A thread that does
// have a pool open is left alone: its pool pops will release the objects.
void autorelease_checkpoint_hit() {
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();
    g_ckpt_hits.fetch_add(1, std::memory_order_relaxed);
    if (t.depth != 0) {
        if (g_ckpt_with_pool.fetch_add(1, std::memory_order_relaxed) == 0) {
            const ThreadLabel thread;
            MLR_LOGW(kTag, "Autorelease checkpoint: hit on thread %s with %u pool(s) open; nothing released there",
                     thread.text, t.depth);
        }
        return;
    }
    if (t.checkpoint_mark == PoolTls::kNoMark || t.objs.size() < t.checkpoint_mark) {
        if (t.checkpoint_mark == PoolTls::kNoMark) {
            const ThreadLabel thread;
            MLR_LOGI(kTag, "Autorelease checkpoint: first hit on thread %s (no pool open, %zu objects autoreleased "
                     "before it stay); from now on each hit releases what the thread autoreleased since the last",
                     thread.text, t.objs.size());
        }
        t.checkpoint_mark = t.objs.size();
        return;
    }
    const size_t n = t.objs.size() - t.checkpoint_mark;
    if (n) {
        t.drain_to(t.checkpoint_mark);
        g_ckpt_drained.fetch_add(n, std::memory_order_relaxed);
    }
}

namespace {
ObjcObject* autorelease_from(ObjcObject* obj, const void* ra);
bool owe_to_pool(ObjcObject* obj, HostObjHeader* hdr);
}
ObjcObject* autorelease_object(ObjcObject* obj) { return autorelease_from(obj, __builtin_return_address(0)); }

namespace {
// `ra`: where the call came from (the game's code for objc_autorelease and -autorelease, ours otherwise).
ObjcObject* autorelease_from(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    auto* hdr = reinterpret_cast<HostObjHeader*>(reinterpret_cast<uint8_t*>(obj) - sizeof(HostObjHeader));
    if (hdr->magic != kHostObjMagic) {
        if (is_malloc_block(obj) && autorelease_enabled()) pool_tls().objs.push_back(obj);
        return obj;  // else a constant / static object: nothing to release
    }
    ObjcClass* cls = hdr->cls;
    if (!cls || !cls->pool_managed.load(std::memory_order_relaxed) || !autorelease_enabled()) {
        // A string the game autoreleases itself (one call site of Unity's player did so 50-90 times a frame in
        // Saleblazers, log 0.3.67 175705, and those strings stayed for good): owed to the pool like a string from a
        // convenience constructor, so released with it only after a use that keeps nothing.
        if (cls && cls->owed_on_autorelease.load(std::memory_order_relaxed) && owe_to_pool(obj, hdr)) {
            stat_add(kStOwedAutoreleased);
            return obj;
        }
        if (cls) {
            count_autorelease_ignored(cls);
            note_ignored_caller(cls, ra);
        }
        count_event(kStArIgnored, g_ar_ignored);
        return obj;
    }
    PoolTls& t = pool_tls();
    t.objs.push_back(obj);
    count_event(kStArAdded, g_ar_added);
    if (t.depth == 0) {
        // No pool on this thread: the object lives until the thread exits, as with objc4 (which logs "autoreleased
        // with no pool in place - just leaking"). Named once per thread so that a busy pool-less thread shows up.
        count_event(kStArNoPool, g_ar_no_pool);
        if (!t.warned && t.objs.size() >= 4096) {
            t.warned = true;
            MLR_LOGW(kTag, "Autorelease: this thread has released no pool for %zu autoreleased objects (latest "
                     "class %s): they stay alive until the thread exits", t.objs.size(), cls->name ? cls->name : "?");
        }
    }
    return obj;
}
}  // namespace

namespace {
// true: the thread's innermost pool took an entry for the (host) object. false: nothing changed (no pool open, the
// legacy paths, autorelease off, or the object has an entry already: one reference per object is owed at a time).
bool owe_to_pool(ObjcObject* obj, HostObjHeader* hdr) {
    if (legacy() || !autorelease_enabled()) return false;
    PoolTls& t = pool_tls();
    if (t.depth == 0) {  // nothing would release it on macOS either
        stat_add(kStOwedNoPool);
        return false;
    }
    if (hdr->flags.fetch_or(kHdrOwed, std::memory_order_acq_rel) & kHdrOwed) return false;
    t.objs.push_back(reinterpret_cast<ObjcObject*>(reinterpret_cast<uintptr_t>(obj) | kOwedEntry));
    stat_add(kStOwedMade);
    return true;
}
}  // namespace

ObjcObject* retain_autorelease(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    retain_object(obj);
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic && hdr->cls && hdr->cls->owed_on_autorelease.load(std::memory_order_relaxed) &&
        !legacy() && autorelease_enabled()) {
        PoolTls& t = pool_tls();
        if (t.depth != 0) {
            t.objs.push_back(obj);
            count_event(kStArAdded, g_ar_added);
            return obj;
        }
    }
    return autorelease_from(obj, ra);
}

ObjcObject* autorelease_owed(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic) owe_to_pool(obj, hdr);
    return obj;
}

void vouch_unkept(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;  // a constant of the game: nothing to release
    uint32_t f = hdr->flags.load(std::memory_order_relaxed);
    while ((f & (kHdrOwed | kHdrVouched)) == kHdrOwed) {
        if (hdr->flags.compare_exchange_weak(f, f | kHdrVouched, std::memory_order_acq_rel, std::memory_order_relaxed)) {
            stat_add(kStOwedVouched);
            return;
        }
    }
}

void keep_owed(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return;
    if (hdr->flags.load(std::memory_order_relaxed) & kHdrOwed) {
        if (hdr->flags.fetch_and(~(kHdrOwed | kHdrVouched), std::memory_order_acq_rel) & kHdrOwed) stat_add(kStOwedKept);
    }
}

void mark_factory_ref(ObjcObject* obj) {
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic == kHostObjMagic) hdr->flags.fetch_or(kHdrFactory, std::memory_order_acq_rel);
}

void drop_factory_ref(void* p) {
    auto* obj = static_cast<ObjcObject*>(p);
    if (!is_valid_heap_objc_ptr(obj)) return;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic || !(hdr->flags.load(std::memory_order_acquire) & kHdrFactory)) return;
    // The only reference: the caller took none of its own (code without ARC uses the object until its pool closes).
    if (hdr->refcount.load(std::memory_order_acquire) < 2) return;
    if (!(hdr->flags.fetch_and(~kHdrFactory, std::memory_order_acq_rel) & kHdrFactory)) return;
    release_object(obj);
}

void unkept_arg_method(void*, SEL, void* arg) { vouch_unkept(arg); }

// --- Return-value handshake (runtime audit O10) ---
// ARC code that keeps a returned object emits `bl <call>; mov x29, x29; bl objc_retainAutoreleasedReturnValue`, and a
// method returning an object at +0 ends with `b objc_autoreleaseReturnValue`. objc4 elides the pair: when the
// instruction at objc_autoreleaseReturnValue's return address (the caller's return point, since the callee
// tail-called it) is that marker, the object is not autoreleased but handed over in TLS at +1, and
// objc_retainAutoreleasedReturnValue takes it instead of retaining. The marker means the very next thing the caller
// does is that call with the same object in x0, so the hand-off cannot leak; still, it is claimed only for the same
// object, and an unclaimed one goes to the pool at the next claim, pool pop, checkpoint or thread exit.
// It is applied only where it is valid and changes nothing but the pool round trip:
//  - the return address must lie in the game image (and is read only then). A game method called from our C++
//    (mlr_objc_msgSend from a framework shim) returns into our code, which never claims.
//  - only for instances of pool-managed classes. For the others autorelease_object is a counted no-op, so the
//    retain in objc_retainAutoreleasedReturnValue left one reference for ever; a hand-off would let the game's
//    release free an object that host code may still hold without a retain (ObjcClass::pool_managed).
// Our own framework methods never call objc_autoreleaseReturnValue (they autorelease in C++), so this only touches
// methods implemented in the game binary.
// Measured in the 2.5 macOS binary (work/cp2077_bin, scan of __text): 66 `mov x29, x29` markers, every one followed by
// `bl objc_retainAutoreleasedReturnValue`; one `b objc_autoreleaseReturnValue` (vm 0x100499f34, a Wwise
// AVAudioEngine sink function returning an AVAudioFormat, 4 of the marker call sites call it). AVAudioFormat is not
// pool-managed, so in this build the hand-off is not expected to fire; the "ObjC paths" log line counts every case.
namespace {
constexpr uint32_t kArcReturnMarker = 0xAA1D03FD;  // mov x29, x29

ObjcObject* autorelease_return_value(ObjcObject* obj, const void* ra) {
    if (!is_valid_heap_objc_ptr(obj)) return obj;
    HostObjHeader* hdr = header_of(obj);
    if (hdr->magic != kHostObjMagic) return obj;  // constant / static object: autorelease_object ignores it too
    ObjcClass* cls = hdr->cls;
    if (!cls || !cls->pool_managed.load(std::memory_order_relaxed) || !autorelease_enabled()) {
        stat_add(kStRvNotManaged);
        return autorelease_object(obj);
    }
    const auto ra_u = reinterpret_cast<uintptr_t>(ra);
    if (game_vm_of(ra) == 0 || (ra_u & 3) != 0) {
        stat_add(kStRvOutside);
        return autorelease_object(obj);
    }
    uint32_t insn = 0;
    std::memcpy(&insn, ra, sizeof(insn));  // __TEXT of the game image is mapped r-x
    if (insn != kArcReturnMarker) {
        stat_add(kStRvNoMarker);
        return autorelease_object(obj);
    }
    PoolTls& t = pool_tls();
    if (t.rv_handoff) t.flush_handoff();
    t.rv_handoff = obj;
    return obj;
}

// objc_retainAutoreleasedReturnValue / objc_claimAutoreleasedReturnValue / objc_unsafeClaimAutoreleasedReturnValue:
// true when `obj` is the object handed over at +1 (that reference is now the caller's). A different pending object
// was not claimed by its caller: it goes to the pool as objc_autoreleaseReturnValue would have put it.
bool take_return_value(ObjcObject* obj) {
    PoolTls& t = pool_tls();
    ObjcObject* h = t.rv_handoff;
    if (!h) return false;
    if (h == obj) {
        t.rv_handoff = nullptr;
        stat_add(kStRvElided);
        return true;
    }
    t.flush_handoff();
    return false;
}
}  // namespace

void log_object_stats(double secs, uint64_t frames) {
    struct Row {
        const char* name;
        int64_t live;
        uint64_t created, ignored;
    };
    static std::unordered_map<const ObjcClass*, std::pair<uint64_t, uint64_t>> s_prev;  // created, ignored
    static uint64_t s_added = 0, s_released = 0, s_no_pool = 0, s_pushes = 0;
    // Per-thread class counters (new paths) summed by stats_index; the shared atomics of the class (legacy paths, or
    // a class without an index) are added below, so a switch of the paths at any time keeps the totals right.
    struct ClassSum {
        int64_t live = 0;
        uint64_t created = 0, ignored = 0;
    };
    const uint32_t n_indices = std::min(g_next_stats_index.load(std::memory_order_relaxed),
                                        kClassStatsChunk * kClassStatsChunks);
    std::vector<ClassSum> sums(n_indices);
    for (const ThreadStats* s = g_stats_all.load(std::memory_order_acquire); s; s = s->next_all) {
        for (uint32_t c = 0; c < kClassStatsChunks && c * kClassStatsChunk < n_indices; ++c) {
            const ClassStatsChunk* chunk = s->chunks[c].load(std::memory_order_acquire);
            if (!chunk) continue;
            for (uint32_t j = 0; j < kClassStatsChunk && c * kClassStatsChunk + j < n_indices; ++j) {
                ClassSum& sum = sums[c * kClassStatsChunk + j];
                sum.live += chunk->c[j].live.load(std::memory_order_relaxed);
                sum.created += chunk->c[j].created.load(std::memory_order_relaxed);
                sum.ignored += chunk->c[j].ignored.load(std::memory_order_relaxed);
            }
        }
    }
    std::vector<Row> rows;
    int64_t total_live = 0;
    {
        std::lock_guard lock(g_objc_mtx);
        for (const auto& [name, cls] : g_classes) {
            const ClassSum per_thread = cls->stats_index < n_indices ? sums[cls->stats_index] : ClassSum{};
            const int64_t live = cls->live.load(std::memory_order_relaxed) + per_thread.live;
            const uint64_t created = cls->created.load(std::memory_order_relaxed) + per_thread.created;
            const uint64_t ignored = cls->autorelease_ignored.load(std::memory_order_relaxed) + per_thread.ignored;
            auto& prev = s_prev[cls];
            Row r{cls->name, live, created - prev.first, ignored - prev.second};
            prev = {created, ignored};
            total_live += live;
            if (live > 0 || r.created || r.ignored) rows.push_back(r);
        }
    }
    const double f = static_cast<double>(frames ? frames : 1);
    std::string by_live, by_ignored;
    char buf[160];
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.live > b.live; });
    for (size_t i = 0; i < rows.size() && i < 10; ++i) {
        std::snprintf(buf, sizeof(buf), " %s=%lld(+%.1f/frame)", rows[i].name ? rows[i].name : "?",
                      static_cast<long long>(rows[i].live), static_cast<double>(rows[i].created) / f);
        by_live += buf;
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.ignored > b.ignored; });
    for (size_t i = 0; i < rows.size() && i < 6 && rows[i].ignored; ++i) {
        std::snprintf(buf, sizeof(buf), " %s=%.1f/frame", rows[i].name ? rows[i].name : "?",
                      static_cast<double>(rows[i].ignored) / f);
        by_ignored += buf;
    }
    // Where those ignored autoreleases came from: the busiest call sites of this window.
    {
        struct Site {
            uintptr_t ra;
            const ObjcClass* cls;
            uint64_t n;
        };
        static uint64_t s_seen[kIgnoredCallers] = {};
        std::vector<Site> sites;
        for (unsigned i = 0; i < kIgnoredCallers; ++i) {
            const uint64_t n = g_ignored_callers[i].n.load(std::memory_order_relaxed);
            if (n > s_seen[i]) {
                sites.push_back({g_ignored_callers[i].ra.load(std::memory_order_relaxed),
                                 g_ignored_callers[i].cls.load(std::memory_order_relaxed), n - s_seen[i]});
            }
            s_seen[i] = n;
        }
        std::sort(sites.begin(), sites.end(), [](const Site& a, const Site& b) { return a.n > b.n; });
        if (!sites.empty()) by_ignored += " | called from:";
        for (size_t i = 0; i < sites.size() && i < 5; ++i) {
            std::snprintf(buf, sizeof(buf), " %s at %s=%.1f/frame", sites[i].cls && sites[i].cls->name ? sites[i].cls->name : "?",
                          caller_place(sites[i].ra).c_str(), static_cast<double>(sites[i].n) / f);
            by_ignored += buf;
        }
    }
    const uint64_t added = g_ar_added.load(std::memory_order_relaxed) + stat_total(kStArAdded);
    const uint64_t released = g_ar_released.load(std::memory_order_relaxed) + stat_total(kStArReleased);
    const uint64_t no_pool = g_ar_no_pool.load(std::memory_order_relaxed) + stat_total(kStArNoPool);
    const uint64_t pushes = g_ar_pushes.load(std::memory_order_relaxed) + stat_total(kStArPushes);
    // Autorelease checkpoint of the frame-generation present thread: hits, objects it released (they are part of
    // "released by pools" too), hits on a thread that had a pool open.
    static uint64_t s_ckpt_hits = 0, s_ckpt_drained = 0;
    const uint64_t ckpt_hits = g_ckpt_hits.load(std::memory_order_relaxed);
    const uint64_t ckpt_drained = g_ckpt_drained.load(std::memory_order_relaxed);
    std::string ckpt;
    if (g_autorelease_checkpoint_ra.load(std::memory_order_relaxed) == 0) {
        ckpt = "not armed";
    } else {
        std::snprintf(buf, sizeof(buf), "%llu hits, %.1f/frame released, %llu hits with a pool open",
                      static_cast<unsigned long long>(ckpt_hits - s_ckpt_hits),
                      static_cast<double>(ckpt_drained - s_ckpt_drained) / f,
                      static_cast<unsigned long long>(g_ckpt_with_pool.load(std::memory_order_relaxed)));
        ckpt = buf;
    }
    MLR_LOGI(kTag, "ObjC objects %.1fs: %lld live | most live (created per frame):%s | autorelease%s: %.1f/frame "
             "added, %.1f/frame released by pools, %.1f pools/frame, %.1f/frame on threads without a pool, %llu "
             "waiting | frame-generation present checkpoint: %s | not pool-managed (autorelease ignored):%s",
             secs, static_cast<long long>(total_live), by_live.c_str(), autorelease_enabled() ? "" : " (OFF)",
             static_cast<double>(added - s_added) / f, static_cast<double>(released - s_released) / f,
             static_cast<double>(pushes - s_pushes) / f, static_cast<double>(no_pool - s_no_pool) / f,
             static_cast<unsigned long long>(added - released), ckpt.c_str(),
             by_ignored.empty() ? " none" : by_ignored.c_str());
    MLR_LOGI(kTag, "ObjC object life cycle (game classes, whole run): %s | .cxx_construct %llu, -dealloc %llu, "
             ".cxx_destruct %llu", object_lifecycle() ? "on" : "OFF (machlator_no_objc_lifecycle)",
             static_cast<unsigned long long>(g_lc_constructed.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_lc_deallocs.load(std::memory_order_relaxed)),
             static_cast<unsigned long long>(g_lc_destructed.load(std::memory_order_relaxed)));
    if (g_frame_pools.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Frame autorelease pools (whole run): renewed %llu, objects released %llu, renewals waiting for "
                 "a pool of the game %llu, closed with a pool of the game %llu",
                 static_cast<unsigned long long>(g_fp_renewed.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_released.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_waits.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_fp_lost.load(std::memory_order_relaxed)));
    }
    s_added = added;
    s_released = released;
    s_no_pool = no_pool;
    s_pushes = pushes;
    s_ckpt_hits = ckpt_hits;
    s_ckpt_drained = ckpt_drained;

    // Runtime audit O4 / O10 fast paths (counted on the new paths only; the legacy paths have no such counters).
    if (legacy()) {
        MLR_LOGI(kTag, "ObjC paths %.1fs: LEGACY (set_legacy_paths(true): shared_mutex normalize_class, shared "
                 "counters, calloc'ed NSAutoreleasePool objects, isKindOfClass and super sends under the runtime "
                 "mutex, no return-value handshake)", secs);
        return;
    }
    static uint64_t s_st[kStCount] = {};
    uint64_t d[kStCount];
    for (unsigned i = 0; i < kStCount; ++i) {
        const uint64_t now = stat_total(static_cast<StatId>(i));
        d[i] = now - s_st[i];
        s_st[i] = now;
    }
    auto pf = [&](StatId id) { return static_cast<double>(d[id]) / f; };
    MLR_LOGI(kTag, "ObjC paths %.1fs: new | NSAutoreleasePool objects %.1f/frame reused from the thread's free list, "
             "%.1f/frame allocated | super sends %.1f/frame from the cache, %.1f/frame looked up under the mutex | "
             "isKindOfClass %.1f/frame without the mutex | return-value handshake: %.1f/frame elided, pooled "
             "because: %.1f/frame class not pool-managed, %.1f/frame caller outside the game image, %.1f/frame no "
             "mov x29,x29 marker; %llu unclaimed hand-offs",
             secs, pf(kStPoolReused), pf(kStPoolFresh), pf(kStSuperHits), pf(kStSuperMisses), pf(kStKindOf),
             pf(kStRvElided), pf(kStRvNotManaged), pf(kStRvOutside), pf(kStRvNoMarker),
             static_cast<unsigned long long>(d[kStRvStale]));
    // Objects owed to a pool (autorelease_owed): how many the constructors handed out, how many a use that keeps no
    // pointer vouched for, how many the closing pool released, how many stayed because nobody vouched, and how many
    // were kept (keep_owed: put in a container that does not retain, or kept by the runtime) - those stay for good.
    MLR_LOGI(kTag, "Objects owed to a pool %.1fs (strings from +stringWith... and strings the game autoreleased): "
             "%.1f/frame made (%.1f of them autoreleased by the game), %.1f/frame used as a Metal label or debug group, "
             "%.1f/frame released when their pool closed, %.1f/frame left (no such use), %.1f/frame with no pool open "
             "(left), %.1f/frame kept by a container that does not retain or by the runtime (left)",
             secs, pf(kStOwedMade), pf(kStOwedAutoreleased), pf(kStOwedVouched), pf(kStOwedReleased), pf(kStOwedLeft),
             pf(kStOwedNoPool), pf(kStOwedKept));
}

// +initialize: before the first message to a class or to an instance of it, superclasses first, once. The first message
// always misses the method cache, so the slow path is the place. Never sent before 0.3.8.
namespace {
std::recursive_mutex g_initialize_mtx;  // another thread's first message waits for the method to return, as in objc4
void run_initialize(ObjcClass* cls) {
    ObjcClass* chain[64];
    int n = 0;
    for (ObjcClass* c = cls; c && n < 64; c = normalize_class(c->superclass)) {
        if (c->needs_initialize.load(std::memory_order_acquire)) chain[n++] = c;
    }
    if (n == 0) return;
    std::lock_guard lock(g_initialize_mtx);
    while (n-- > 0) {
        ObjcClass* c = chain[n];
        if (c->initializing || !c->needs_initialize.load(std::memory_order_acquire)) continue;
        c->initializing = true;  // messages +initialize itself sends to the class go through
        MLR_LOGI(kTag, "+[%s initialize]", c->name ? c->name : "?");
        {
            AutoreleasePoolScope pool;
            reinterpret_cast<void (*)(ObjcClass*, SEL)>(c->own_initialize)(c, register_selector("initialize"));
        }
        c->needs_initialize.store(false, std::memory_order_release);
    }
}
std::atomic<bool> g_any_initialize{false};
}  // namespace

// Slow path of mlr_objc_msgSend (cache miss, or a receiver the assembly probe does not handle).
extern "C" IMP mlr_objc_lookup_imp(ObjcObject* self, SEL op) {
    if (!is_valid_heap_objc_ptr(self) || !op) return unimplemented_imp();
    g_imp_slow_lookups.fetch_add(1, std::memory_order_relaxed);
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    ObjcClass* cls = nullptr;
    if (!legacy()) {
        // A raw guest class object as receiver: class method of its host class.
        if (ObjcClass* host = raw_map_find(self)) cls = host->isa;
    } else {
        std::shared_lock lock(g_raw_mtx);
        if (auto it = g_raw_class_map.find(self); it != g_raw_class_map.end()) {
            cls = it->second->isa;  // a raw guest class object as receiver: class method of its host class
        }
    }
    // The cache is keyed by the receiver's isa, so a result is cacheable only when it follows from the isa alone. A
    // raw guest class receiver qualifies when its raw metaclass maps to the same host metaclass.
    const ObjcClass* isa_cls = self->isa ? normalize_class(self->isa) : nullptr;
    const bool cacheable = self->isa != nullptr && (!cls || cls == isa_cls);
    if (!cls) cls = const_cast<ObjcClass*>(isa_cls);
    if (g_any_initialize.load(std::memory_order_acquire)) {
        if (cls && cls->is_metaclass) {  // a class method: the class is the receiver itself
            run_initialize(normalize_class(self));
        } else if (cls) {
            run_initialize(cls);
        }
    }
    IMP found = unimplemented_imp();
    {
        std::lock_guard lock(g_objc_mtx);
        int depth = 0;
        for (ObjcClass* cur = cls; cur != nullptr && depth < 64; cur = normalize_class(cur->superclass), ++depth) {
            if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) {
                found = it->second;
                break;
            }
        }
    }
    if (cacheable) {
        imp_cache_insert(reinterpret_cast<uintptr_t>(self->isa), reinterpret_cast<uintptr_t>(op),
                         reinterpret_cast<uintptr_t>(found), epoch);
    }
    return found;
}

namespace {
IMP super_lookup_locked(ObjcSuper* sup, SEL op) {
    ObjcClass* current = normalize_class(sup->super_class);
    // objc_msgSendSuper2 passes the CURRENT class (whose method invokes [super ...])
    // in sup->super_class, so lookup MUST start at current->superclass.
    ObjcClass* start = current ? normalize_class(current->superclass) : nullptr;
    std::lock_guard lock(g_objc_mtx);
    int depth = 0;
    for (ObjcClass* cur = start; cur != nullptr && depth < 64;
         cur = normalize_class(cur->superclass), ++depth) {
        if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) {
            return it->second;
        }
    }
    return unimplemented_imp();
}
}  // namespace

// Lookup half of mlr_objc_msgSendSuper2. On the new paths (runtime audit O4) answered from g_super_cache without a
// lock: the result depends only on (super_class as passed, SEL), i.e. on the raw-class map, the superclass links and
// the method tables, and every change to those runs imp_cache_invalidate (which drops this table too). A miss looks
// up under g_objc_mtx as before and caches the result, the unimplemented-selector IMP included (as objc_msgSend's
// cache does), unless an invalidation ran meanwhile (epoch check in imp_cache_insert_into).
extern "C" IMP mlr_objc_lookup_super_imp(ObjcSuper* sup, SEL op) {
    if (!sup || !sup->receiver || !sup->super_class || !op) {
        return unimplemented_imp();
    }
    if (legacy()) return super_lookup_locked(sup, op);
    const auto key = reinterpret_cast<uintptr_t>(sup->super_class);
    const auto sel = reinterpret_cast<uintptr_t>(op);
    if (const ImpCache* c = g_super_cache.load(std::memory_order_acquire)) {
        if (const uintptr_t imp = imp_cache_probe(c, key, sel)) {
            stat_add(kStSuperHits);
            return reinterpret_cast<IMP>(imp);
        }
    }
    stat_add(kStSuperMisses);
    const uint64_t epoch = g_imp_epoch.load(std::memory_order_acquire);
    const IMP found = super_lookup_locked(sup, op);
    imp_cache_insert_into(g_super_cache, kSuperCacheMinCapacity, key, sel, reinterpret_cast<uintptr_t>(found), epoch);
    return found;
}

// Lookup half of mlr_objc_msgSendSuper (the original objc_msgSendSuper): struct objc_super's class is where the search
// STARTS (the superclass itself), not the current class as in objc_msgSendSuper2.
extern "C" IMP mlr_objc_lookup_super1_imp(ObjcSuper* sup, SEL op) {
    if (!sup || !sup->receiver || !sup->super_class || !op) return unimplemented_imp();
    ObjcClass* start = normalize_class(sup->super_class);
    std::lock_guard lock(g_objc_mtx);
    int depth = 0;
    for (ObjcClass* cur = start; cur != nullptr && depth < 64; cur = normalize_class(cur->superclass), ++depth) {
        if (auto it = cur->methods.find(std::string_view(op)); it != cur->methods.end()) return it->second;
    }
    return unimplemented_imp();
}

#if defined(__aarch64__)
// mlr_objc_msgSend fast path: probe mlr_objc_imp_cache for (isa, SEL) and tail-jump to the IMP. Only x9-x17 are
// touched, so the argument registers (x0-x8, q0-q7) reach the IMP unchanged. A null table, an empty slot (miss) or
// a receiver that fails the heap-pointer check (misaligned / below 64 KiB, the C++ is_valid_heap_objc_ptr test)
// goes to the slow path, which saves the argument registers around mlr_objc_lookup_imp.
__asm__(
    ".text\n"
    ".align 4\n"
    ".global mlr_objc_msgSend\n"
    ".type mlr_objc_msgSend, %function\n"
    "mlr_objc_msgSend:\n"
    "  cbz x0, 1f\n"
    "  tst x0, #7\n"
    "  b.ne 3f\n"
    "  and x9, x0, #0x00ffffffffffffff\n"
    "  cmp x9, #16, lsl #12\n" /* 0x10000 */
    "  b.lo 3f\n"
    "  ldr x9, [x0]\n"                       /* isa */
    "  adrp x10, mlr_objc_imp_cache\n"
    "  ldr x10, [x10, :lo12:mlr_objc_imp_cache]\n"
    "  cbz x10, 3f\n"
    "  ldp x11, x12, [x10]\n"                /* mask, shift */
    "  ldr x14, [x10, #16]\n"                /* hash multiplier */
    "  eor x13, x9, x1, lsl #7\n"
    "  mul x13, x13, x14\n"
    "  lsr x13, x13, x12\n"
    "  add x15, x10, #32\n"                  /* entries */
    "4:\n"
    "  add x16, x15, x13, lsl #5\n"
    "  ldar x17, [x16]\n"                    /* entry isa (acquire: sel / imp are published before it) */
    "  cbz x17, 3f\n"
    "  cmp x17, x9\n"
    "  b.ne 5f\n"
    "  ldr x17, [x16, #8]\n"
    "  cmp x17, x1\n"
    "  b.ne 5f\n"
    "  ldr x16, [x16, #16]\n"
    "  br x16\n"
    "5:\n"
    "  add x13, x13, #1\n"
    "  and x13, x13, x11\n"
    "  b 4b\n"
    "3:\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  br  x16\n"
    /* nil receiver: objc4 returns 0 in x0 / x1 and d0-d3 (integer pairs, double and HFA struct returns such as an
       NSRect of four doubles). Memory behind x8 (larger struct returns) is left as it is, as in objc4. */
    "1:\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"

    ".align 4\n"
    ".global mlr_objc_msgSendSuper2\n"
    ".type mlr_objc_msgSendSuper2, %function\n"
    "mlr_objc_msgSendSuper2:\n"
    "  cbz x0, 2f\n"
    "  ldr x16, [x0]\n"
    "  cbz x16, 2f\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_super_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  ldr x0, [x0]\n" /* replace ObjcSuper* with receiver in x0 */
    "  br  x16\n"
    "2:\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"

    ".align 4\n"
    ".global mlr_objc_msgSendSuper\n"
    ".type mlr_objc_msgSendSuper, %function\n"
    "mlr_objc_msgSendSuper:\n"
    "  cbz x0, 2b\n"
    "  ldr x16, [x0]\n"
    "  cbz x16, 2b\n"
    "  stp x29, x30, [sp, #-224]!\n"
    "  mov x29, sp\n"
    "  stp x0, x1, [sp, #16]\n"
    "  stp x2, x3, [sp, #32]\n"
    "  stp x4, x5, [sp, #48]\n"
    "  stp x6, x7, [sp, #64]\n"
    "  str x8, [sp, #80]\n"
    "  stp q0, q1, [sp, #96]\n"
    "  stp q2, q3, [sp, #128]\n"
    "  stp q4, q5, [sp, #160]\n"
    "  stp q6, q7, [sp, #192]\n"
    "  bl  mlr_objc_lookup_super1_imp\n"
    "  mov x16, x0\n"
    "  ldp q6, q7, [sp, #192]\n"
    "  ldp q4, q5, [sp, #160]\n"
    "  ldp q2, q3, [sp, #128]\n"
    "  ldp q0, q1, [sp, #96]\n"
    "  ldr x8, [sp, #80]\n"
    "  ldp x6, x7, [sp, #64]\n"
    "  ldp x4, x5, [sp, #48]\n"
    "  ldp x2, x3, [sp, #32]\n"
    "  ldp x0, x1, [sp, #16]\n"
    "  ldp x29, x30, [sp], #224\n"
    "  ldr x0, [x0]\n" /* replace ObjcSuper* with receiver in x0 */
    "  br  x16\n"

    /* IMP of unimplemented selectors. Reached by br from objc_msgSend / objc_msgSendSuper2, so x30 is the guest call
       site. Logs (mlr_objc_log_unimplemented, once per class + selector), then returns like a message to nil: 0 in
       x0 / x1 and d0-d3 whatever the method's return type. */
    ".align 4\n"
    ".global mlr_objc_unimplemented_sel\n"
    ".type mlr_objc_unimplemented_sel, %function\n"
    "mlr_objc_unimplemented_sel:\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  mov x29, sp\n"
    "  mov x2, x30\n"
    "  bl  mlr_objc_log_unimplemented\n"
    "  ldp x29, x30, [sp], #16\n"
    "  mov x0, #0\n"
    "  mov x1, #0\n"
    "  fmov d0, xzr\n"
    "  fmov d1, xzr\n"
    "  fmov d2, xzr\n"
    "  fmov d3, xzr\n"
    "  ret\n"
);
#else
// No objc_msgSend outside AArch64; the symbol only keeps the lookup functions above linkable.
extern "C" void mlr_objc_unimplemented_sel() {}
#endif

namespace {

// Apple ARM64 Mach-O internal ObjC ABI structs
struct RawObjcMethod {
    uint64_t name;   // const char*
    uint64_t types;  // const char*
    uint64_t imp;    // IMP
};

struct RawObjcMethodList {
    uint32_t entsize_and_flags;
    uint32_t count;
};

struct RawObjcClassRo {
    uint32_t flags;
    uint32_t instance_start;
    uint32_t instance_size;
    uint32_t reserved;
    uint64_t ivar_layout;
    uint64_t name;
    uint64_t base_methods;
    uint64_t base_protocols;
    uint64_t ivars;
    uint64_t weak_ivar_layout;
    uint64_t base_properties;
};

struct RawObjcClass {
    uint64_t isa;
    uint64_t superclass;
    uint64_t cache;
    uint64_t vtable;
    uint64_t data;  // pointer to class_ro_t (low bits are flags)
};

// Base NSObject methods
// NSObject +allocWithZone: (the zone is ignored, as in objc4).
ObjcObject* ns_alloc_with_zone(ObjcClass* cls, SEL, void*) {
    ObjcClass* norm = normalize_class(cls);
    return alloc_object(norm, norm ? norm->instance_size : sizeof(ObjcObject));
}
// NSObject +alloc: with the object life cycle on, a game class that overrides +allocWithZone: gets it (objc4
// _objc_rootAlloc -> [cls allocWithZone:nil] for a class with custom AWZ).
ObjcObject* ns_alloc(ObjcClass* cls, SEL) {
    ObjcClass* norm = normalize_class(cls);
    if (norm && norm->custom_alloc_with_zone && g_lifecycle.load(std::memory_order_relaxed)) {
        static const SEL s_awz = register_selector("allocWithZone:");
        return static_cast<ObjcObject*>(mlr_objc_msgSend(cls, s_awz, nullptr));
    }
    return ns_alloc_with_zone(cls, nullptr, nullptr);
}
// objc_alloc / objc_opt_new: a game class with its own +alloc gets the message (objc4 callAlloc with custom AWZ).
bool sends_alloc(ObjcClass* norm) {
    return norm && (norm->custom_alloc || norm->custom_alloc_with_zone) && g_lifecycle.load(std::memory_order_relaxed);
}
ObjcObject* ns_init(ObjcObject* self, SEL) { return self; }
// +new is +alloc then -init sent to the instance: a class's own -init (MTLRenderPassDescriptor's makes its attachment
// objects) must run. Calling NSObject's -init directly left such instances half-built (Lies of P's render pass pool
// makes its descriptors with +new: -colorAttachments was nil and the first render pass crashed).
ObjcObject* ns_new(ObjcClass* cls, SEL s) {
    static const SEL s_init = register_selector("init");
    static const SEL s_alloc = register_selector("alloc");
    ObjcClass* norm = normalize_class(cls);
    void* obj = sends_alloc(norm) ? mlr_objc_msgSend(cls, s_alloc) : ns_alloc(cls, s);
    return static_cast<ObjcObject*>(mlr_objc_msgSend(obj, s_init));
}
ObjcObject* ns_retain(ObjcObject* self, SEL) { retain_object(self); return self; }
void ns_release(ObjcObject* self, SEL) { release_object(self); }
ObjcObject* ns_autorelease(ObjcObject* self, SEL) { return autorelease_from(self, __builtin_return_address(0)); }

// NSAutoreleasePool: -init opens a pool on the calling thread, -release / -drain pop it (and free the object).
// The game's Metal backend creates and drains thousands of them per frame (metal-cpp NS::AutoreleasePool: +alloc,
// -init, -release through objc_msgSend). On the new paths (runtime audit O4) +alloc takes a drained object from the
// thread's free list (pool_object_alloc / pool_object_recycle) instead of calloc + free.
struct NSAutoreleasePoolObj : ObjcObject {
    void* token;
};
ObjcObject* nspool_alloc(ObjcClass* cls, SEL s) {
    if (!legacy() && g_pool_class && normalize_class(cls) == g_pool_class) return pool_object_alloc(g_pool_class);
    return ns_alloc(cls, s);  // legacy paths, or a subclass (its instance size may differ)
}
ObjcObject* nspool_init(NSAutoreleasePoolObj* self, SEL) {
    if (self) self->token = autorelease_pool_push();
    return self;
}
ObjcObject* nspool_new(ObjcClass* cls, SEL s) {
    return nspool_init(static_cast<NSAutoreleasePoolObj*>(nspool_alloc(cls, s)), s);
}
void nspool_drain(NSAutoreleasePoolObj* self, SEL) {
    if (!self) return;
    void* token = self->token;
    self->token = nullptr;
    autorelease_pool_pop(token);
    if (!legacy() && is_valid_heap_objc_ptr(self) && pool_object_recycle(self)) return;
    release_object(self);
}
void nspool_add_object(NSAutoreleasePoolObj*, SEL, ObjcObject* obj) { autorelease_object(obj); }
// -class and objc_opt_class: a class (or metaclass) object answers itself, like +[NSObject class] and objc4's
// objc_opt_class ("cls->isMetaClass() ? obj : cls"); an instance answers its isa. Before the runtime audit of
// 2026-11-30 both returned the isa for class receivers too, so [SomeClass class] gave the metaclass. A raw guest class pointer answers the host
// class it was registered as, which is what the rewritten __objc_classrefs hold.
ObjcClass* class_of(ObjcObject* self) {
    if (!self || !is_valid_heap_objc_ptr(self) || !self->isa) return nullptr;
    const ObjcClass* isa = normalize_class(self->isa);
    if (isa && isa->is_metaclass) return normalize_class(self);
    return self->isa;
}
ObjcClass* ns_class(ObjcObject* self, SEL) { return class_of(self); }
// -isKindOfClass: / objc_opt_isKindOfClass. The walk reads only the raw-class map and the superclass links, never a
// method table, so on the new paths (runtime audit O4) it takes no lock: normalize_class is lock-free and the links
// are read atomically (superclass_of). The legacy path took the exclusive g_objc_mtx, which every thread doing a type
// check contended for (and which never guarded the links anyway: register_macho_objc_metadata writes them without
// it). The depth limit matches the method lookups; a receiver that cannot be an object answers NO, as a message to it
// through objc_msgSend would.
bool ns_is_kind_of(ObjcObject* self, SEL, ObjcClass* cls) {
    if (!legacy()) {
        stat_add(kStKindOf);
        if (!self || !is_valid_heap_objc_ptr(self)) return false;
        const ObjcClass* target = normalize_class(cls);
        int depth = 0;
        for (const ObjcClass* c = normalize_class(self->isa); c != nullptr && depth < 64;
             c = normalize_class(superclass_of(c)), ++depth) {
            if (c == target) return true;
        }
        return false;
    }
    std::lock_guard lock(g_objc_mtx);
    ObjcClass* target = normalize_class(cls);
    for (ObjcClass* c = self ? normalize_class(self->isa) : nullptr; c; c = normalize_class(c->superclass)) {
        if (c == target) return true;
    }
    return false;
}
bool ns_responds_to(ObjcObject* self, SEL, SEL target) {
    if (!self || !target) return false;
    std::lock_guard lock(g_objc_mtx);
    for (ObjcClass* c = normalize_class(self->isa); c; c = normalize_class(c->superclass)) {
        if (c->methods.count(target)) return true;
    }
    return false;
}
// -[NSObject methodSignatureForSelector:]: nil, which is Foundation's answer for a selector the receiver does not
// implement (callers probe optional API with it before building an NSInvocation). Host methods carry no type
// encodings, so an implemented selector has no NSMethodSignature either: that case is logged as a gap, once per
// class + selector, because the caller will then treat the method as missing.
void* ns_method_signature(ObjcObject* self, SEL, SEL target) {
    const bool responds = ns_responds_to(self, nullptr, target);
    const char* cls_name = (self && self->isa && self->isa->name) ? self->isa->name : "<nil>";
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_logged;
    const std::string key = std::string(cls_name) + "::" + (target ? target : "<null>");
    std::lock_guard lock(s_mtx);
    if (s_logged.insert(key).second) {
        if (responds) {
            MLR_LOGW(kTag, "[%s methodSignatureForSelector:%s] -> nil: implemented, but NSMethodSignature is not "
                     "supported (the caller sees the method as missing)", cls_name, target ? target : "<null>");
        } else {
            MLR_LOGI(kTag, "[%s methodSignatureForSelector:%s] -> nil (not implemented)", cls_name,
                     target ? target : "<null>");
        }
    }
    return nullptr;
}

// Runtime C API
void* rt_objc_alloc(ObjcClass* cls) {
    ObjcClass* norm = normalize_class(cls);
    // objc4's objc_alloc sends +alloc when the class overrides it, as NSAutoreleasePool does here (nspool_alloc).
    if (norm && norm == g_pool_class && !legacy()) return pool_object_alloc(norm);
    if (sends_alloc(norm)) {
        static const SEL s_alloc = register_selector("alloc");
        return mlr_objc_msgSend(cls, s_alloc);
    }
    return alloc_object(norm, norm ? norm->instance_size : sizeof(ObjcObject));
}
void* rt_objc_alloc_init(ObjcClass* cls) {
    static const SEL s_init = register_selector("init");
    void* obj = rt_objc_alloc(cls);
    return mlr_objc_msgSend(obj, s_init);
}
void* rt_objc_retain(void* obj) {
    retain_object(static_cast<ObjcObject*>(obj));
    return obj;
}
// objc4's objc_release sends -release to a class with its own retain/release, as NSAutoreleasePool has: clang turns
// `[pool release]` into an objc_release call (Palworld, UE 5). Freeing the pool object without popping its pool left
// every object autoreleased in it waiting for an outer pop that never came: 0.1.62 log 162337, "autorelease ... 79770
// waiting", MlrMTLRenderCommandEncoder +27 live per frame, "NSAutoreleasePool objects 0.0/frame reused".
void rt_objc_release(void* obj) {
    auto* o = static_cast<ObjcObject*>(obj);
    if (g_pool_class && is_valid_heap_objc_ptr(o)) {
        const HostObjHeader* hdr = header_of(o);
        if (hdr->magic == kHostObjMagic && hdr->cls == g_pool_class) {
            nspool_drain(static_cast<NSAutoreleasePoolObj*>(o), nullptr);
            return;
        }
    }
    release_object(o);
}
// The return-value pair: on the legacy paths it is not elided (the callee's reference goes to the pool, the caller
// takes its own; same net result, a pool pop later). On the new paths (runtime audit O10) objc4's handshake: when the
// caller carries the `mov x29, x29` marker, the callee's reference is handed over and both halves are skipped (see
// autorelease_return_value for where that applies). For classes that are not pool-managed autorelease_object does
// nothing and the pair leaves one reference for ever, as before 0.1.96, on both paths.
void* rt_objc_autorelease(void* obj) { return autorelease_from(static_cast<ObjcObject*>(obj), __builtin_return_address(0)); }
// The game reaches this through its __stubs (adrp / ldr / br x16), which keep x30: our return address is the one the
// game's method would have returned to, i.e. the caller's return point when the method tail-called us.
void* rt_objc_autoreleaseReturnValue(void* obj) {
    if (legacy()) return autorelease_object(static_cast<ObjcObject*>(obj));
    return autorelease_return_value(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
}
void* rt_objc_retainAutoreleasedReturnValue(void* obj) {
    if (!legacy() && take_return_value(static_cast<ObjcObject*>(obj))) return obj;
    return rt_objc_retain(obj);
}
// Not imported by the 2.5 game binary (only objc_retainAutoreleasedReturnValue is); provided with objc4's semantics so
// that the handshake is complete. claim = retain-or-take (no marker needed in objc4 since macOS 13); unsafeClaim =
// the caller keeps nothing: a handed-over reference is released at once, otherwise the object stays in its pool.
void* rt_objc_claimAutoreleasedReturnValue(void* obj) { return rt_objc_retainAutoreleasedReturnValue(obj); }
void* rt_objc_unsafeClaimAutoreleasedReturnValue(void* obj) {
    if (!legacy() && take_return_value(static_cast<ObjcObject*>(obj))) release_object(static_cast<ObjcObject*>(obj));
    return obj;
}
void* rt_objc_retainAutorelease(void* obj) {
    if (legacy()) {
        rt_objc_retain(obj);
        return autorelease_from(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
    }
    return retain_autorelease(static_cast<ObjcObject*>(obj), __builtin_return_address(0));
}
// objc4's objc_retainAutoreleaseReturnValue: retain, then the return-value half of the handshake.
void* rt_objc_retainAutoreleaseReturnValue(void* obj) {
    rt_objc_retain(obj);
    return rt_objc_autoreleaseReturnValue(obj);
}
// --- Introspection (first user: Unreal Engine 4.27, Lies of P; carried over from that game's port) -------------------
// ue4::imp_cache<id<MTL...>>::Register caches the IMP of every Metal method once per class through
// class_getMethodImplementation and calls it directly afterwards; an unimplemented selector gets the logging IMP that
// objc_msgSend would have used (objc4 returns _objc_msgForward there).
IMP rt_class_getMethodImplementation(ObjcClass* cls, SEL sel) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !sel) return unimplemented_imp();
    std::lock_guard lock(g_objc_mtx);
    for (int depth = 0; c != nullptr && depth < 64; c = normalize_class(c->superclass), ++depth) {
        if (auto it = c->methods.find(std::string_view(sel)); it != c->methods.end()) return it->second;
    }
    return unimplemented_imp();
}
// --- Classes made at run time (first user: Unity's Mono, Songs of Conquest 0.1.95: mono_threads_init_dead_letter
// makes "MonoDeadLetter", a subclass of NSObject with its own -dealloc that calls [super dealloc] through
// objc_msgSendSuper). The class is usable as soon as objc_allocateClassPair returns; objc_registerClassPair only
// confirms it. extraBytes widen the instances as in objc4.
ObjcClass* rt_objc_allocateClassPair(ObjcClass* superclass, const char* name, size_t extra_bytes) {
    if (!name) return nullptr;
    if (lookup_class(name)) {
        MLR_LOGW(kTag, "objc_allocateClassPair(\"%s\"): a class of that name exists -> nil (as objc4)", name);
        return nullptr;
    }
    ObjcClass* super = superclass ? normalize_class(superclass) : nullptr;
    const size_t size = (super ? super->instance_size : sizeof(ObjcObject)) + extra_bytes;
    ObjcClass* cls = register_class(name, super, size);
    MLR_LOGI(kTag, "objc_allocateClassPair(%s, \"%s\", extra %zu) -> %p (instance size %zu), caller=%p",
             super && super->name ? super->name : "nil", name, extra_bytes, static_cast<void*>(cls), size,
             __builtin_return_address(0));
    return cls;
}
void rt_objc_registerClassPair(ObjcClass* cls) {
    MLR_LOGI(kTag, "objc_registerClassPair(%s)", cls && cls->name ? cls->name : "nil");
}
// class_addMethod: NO when the class itself already implements the selector (a superclass's method is overridden).
bool rt_class_addMethod(ObjcClass* cls, SEL sel, IMP imp, const char* types) {
    ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    if (!c || !sel || !imp) return false;
    {
        std::lock_guard lock(g_objc_mtx);
        if (c->methods.find(std::string_view(sel)) != c->methods.end()) return false;
        c->methods.emplace(sel, imp);
    }
    imp_cache_invalidate();
    MLR_LOGI(kTag, "class_addMethod(%s%s, %s, %p, \"%s\")", c->is_metaclass ? "meta " : "", c->name ? c->name : "?", sel,
             imp, types ? types : "");
    return true;
}
size_t rt_class_getInstanceSize(ObjcClass* cls) {
    const ObjcClass* c = cls ? normalize_class(cls) : nullptr;
    return c ? c->instance_size : 0;
}
// objc_constructInstance / objc_destructInstance: the caller owns the memory (UE4 placement-constructs ObjC objects in
// its own allocations); the runtime only sets the isa. Associated objects of such an instance are not cleared.
void* rt_objc_constructInstance(ObjcClass* cls, void* bytes) {
    if (!cls || !bytes) return nullptr;
    static_cast<ObjcObject*>(bytes)->isa = cls;
    return bytes;
}
void* rt_objc_destructInstance(void* obj) { return obj; }
ObjcClass* rt_object_getClass(void* obj) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    return static_cast<ObjcObject*>(obj)->isa;
}
ObjcClass* rt_object_setClass(void* obj, ObjcClass* cls) {
    if (!obj || !is_valid_heap_objc_ptr(obj)) return nullptr;
    ObjcClass* old = static_cast<ObjcObject*>(obj)->isa;
    static_cast<ObjcObject*>(obj)->isa = cls;
    imp_cache_invalidate();  // the cache is keyed by isa: an isa swap to a class with other methods must not hit
    return old;
}
// Atomic copy of a C++ ivar (non-trivial property type): objc4 serialises on a striped spinlock keyed by address.
void rt_objc_copyCppObjectAtomic(void* dest, const void* src, void (*copy_helper)(void*, const void*)) {
    static std::mutex s_mtx;
    std::lock_guard lock(s_mtx);
    if (copy_helper) copy_helper(dest, src);
}
void* rt_objc_autoreleasePoolPush() { return autorelease_pool_push(); }
void rt_objc_autoreleasePoolPop(void* token) { autorelease_pool_pop(token); }
void rt_objc_storeStrong(void** location, void* obj) {
    void* prev = *location;
    if (obj != prev) {
        rt_objc_retain(obj);
        *location = obj;
        rt_objc_release(prev);
    }
}
ObjcClass* rt_objc_opt_class(void* obj) { return class_of(static_cast<ObjcObject*>(obj)); }
bool rt_objc_opt_isKindOfClass(void* obj, ObjcClass* cls) {
    return ns_is_kind_of(static_cast<ObjcObject*>(obj), nullptr, cls);
}
bool rt_objc_opt_respondsToSelector(void* obj, SEL sel) {
    return ns_responds_to(static_cast<ObjcObject*>(obj), nullptr, sel);
}
void* copy_for_property(void* value);  // below
void* rt_objc_getAssociatedObject(void* obj, const void* key) {
    std::lock_guard lock(g_objc_mtx);
    auto oit = g_assoc_objects.find(obj);
    if (oit == g_assoc_objects.end()) return nullptr;
    auto kit = oit->second.find(key);
    return (kit != oit->second.end()) ? kit->second.value : nullptr;
}
// policy: 0 assign, 1 / 01401 retain, 3 / 01403 copy (objc/runtime.h). The kept references go with the object
// (drop_associations, release_object). Until 0.3.8 nothing was kept or cleaned: the value could be freed while the object
// still pointed at it, and a new object at a freed one's address inherited its associations.
void rt_objc_setAssociatedObject(void* obj, const void* key, void* value, uintptr_t policy) {
    if (!obj) return;
    const bool owned = value && (policy & 1) != 0;
    if (owned) value = (policy & 2) ? copy_for_property(value) : rt_objc_retain(value);
    Association old{};
    {
        std::lock_guard lock(g_objc_mtx);
        if (value) {
            Association& slot = g_assoc_objects[obj][key];
            old = slot;
            slot = {value, owned};
            auto* o = static_cast<ObjcObject*>(obj);
            if (is_valid_heap_objc_ptr(o) && header_of(o)->magic == kHostObjMagic) {
                header_of(o)->flags.fetch_or(kHdrAssoc, std::memory_order_release);
            }
        } else if (auto it = g_assoc_objects.find(obj); it != g_assoc_objects.end()) {
            if (auto k = it->second.find(key); k != it->second.end()) {
                old = k->second;
                it->second.erase(k);
            }
            if (it->second.empty()) g_assoc_objects.erase(it);
        }
    }
    if (old.owned) rt_objc_release(old.value);
}
void rt_objc_copyStruct(void* dest, const void* src, ptrdiff_t size, bool /*atomic*/, bool /*hasStrong*/) {
    if (dest && src && size > 0) std::memcpy(dest, src, static_cast<size_t>(size));
}
// Compiler-synthesized accessors of `atomic` / non-trivial ObjC properties (objc4 objc-accessors.mm).
// Before 0.1.20 getProperty returned nil and the setters did nothing: every such property of the game's
// own classes read as nil (e.g. -[GameApplicationDelegate connectedControllers], so the controller was
// never assigned to a player). Atomic slots are guarded by address-striped locks like objc4's PropertyLocks.
std::mutex& property_lock(const void* slot) {
    static std::mutex s_locks[64];
    return s_locks[(reinterpret_cast<uintptr_t>(slot) >> 4) & 63];
}
void* rt_objc_getProperty(void* self, SEL /*cmd*/, ptrdiff_t offset, bool atomic) {
    if (!self) return nullptr;
    void** slot = reinterpret_cast<void**>(static_cast<uint8_t*>(self) + offset);
    if (!atomic) return *slot;
    std::lock_guard lock(property_lock(slot));
    return *slot;  // +0 (no autorelease pools here; objc4 returns retain+autorelease, net +0)
}
// new_value comes with the reference the slot keeps.
void set_property_owned(void* self, ptrdiff_t offset, void* new_value, bool atomic) {
    if (!self) {
        rt_objc_release(new_value);
        return;
    }
    void** slot = reinterpret_cast<void**>(static_cast<uint8_t*>(self) + offset);
    void* old = nullptr;
    if (atomic) {
        std::lock_guard lock(property_lock(slot));
        old = *slot;
        *slot = new_value;
    } else {
        old = *slot;
        *slot = new_value;
    }
    rt_objc_release(old);
}
void set_property_impl(void* self, ptrdiff_t offset, void* new_value, bool atomic) {
    set_property_owned(self, offset, rt_objc_retain(new_value), atomic);
}
void rt_objc_setProperty_atomic(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_impl(self, offset, new_value, true);
}
void rt_objc_setProperty_nonatomic(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_impl(self, offset, new_value, false);
}
// `copy` properties: the slot takes the result of -copyWithZone: (+1). Until 0.3.8 the object itself was kept: a block on
// the caller's stack was read after its function had returned, and a mutable string changed under the property.
void* copy_for_property(void* value) {
    auto* obj = static_cast<ObjcObject*>(value);
    if (!is_valid_heap_objc_ptr(obj)) return value;
    if (obj->isa == reinterpret_cast<void*>(darwin_NSConcreteStackBlock) ||
        obj->isa == reinterpret_cast<void*>(darwin_NSConcreteMallocBlock)) return darwin_Block_copy(obj);
    static const SEL s_copy = register_selector("copyWithZone:");
    if (!ns_responds_to(obj, nullptr, s_copy)) {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
            const ObjcClass* c = class_of(obj);
            MLR_LOGW(kTag, "A `copy` property is given a %s, which has no -copyWithZone:: the object itself is kept "
                     "(first 8 logged)", c && c->name ? c->name : "?");
        }
        return rt_objc_retain(obj);
    }
    return reinterpret_cast<void* (*)(void*, SEL, void*)>(&mlr_objc_msgSend)(obj, s_copy, nullptr);
}
void rt_objc_setProperty_atomic_copy(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_owned(self, offset, copy_for_property(new_value), true);
}
void rt_objc_setProperty_nonatomic_copy(void* self, SEL /*cmd*/, void* new_value, ptrdiff_t offset) {
    set_property_owned(self, offset, copy_for_property(new_value), false);
}
void* rt_objc_getProtocol(const char* /*name*/) { return nullptr; }
// Called by fast enumeration when the collection's mutation counter changed under it. Foundation raises
// NSGenericException ("Collection was mutated while being enumerated"); nothing here can catch that, so this logs the
// collection and the guest call site, then aborts.
void rt_objc_enumerationMutation(void* obj) {
    const bool valid = is_valid_heap_objc_ptr(obj) && static_cast<ObjcObject*>(obj)->isa;
    const ObjcClass* cls = valid ? normalize_class(static_cast<ObjcObject*>(obj)->isa) : nullptr;
    void* caller = __builtin_return_address(0);
    const ThreadLabel thread;
    MLR_LOGE(kTag, "objc_enumerationMutation: collection %p (%s) was mutated while being enumerated; called from %p "
             "(game vm 0x%llx), thread %s. Aborting (Foundation raises NSGenericException here).", obj,
             (cls && cls->name) ? cls->name : "?", caller, static_cast<unsigned long long>(game_vm_of(caller)),
             thread.text);
    std::abort();
}
// objc4 forwards both to libc++abi: with ___objc_personality_v0 = __gxx_personality_v0 (register_objc_runtime) the
// exception that reaches an @catch / @finally landing pad is a C++ exception and must be begun and ended as one.
void* rt_objc_begin_catch(void* exc) { return __cxa_begin_catch(exc); }
void rt_objc_end_catch() { __cxa_end_catch(); }

}  // namespace

void load_raw_method_list(ObjcClass* target, uint64_t base_methods_addr) {
    if (!target || !base_methods_addr) return;
    const auto* mlist = reinterpret_cast<const RawObjcMethodList*>(base_methods_addr);
    bool is_small = (mlist->entsize_and_flags & 0x80000000u) != 0;
    uint32_t entsize = mlist->entsize_and_flags & 0xFFFFu;
    const uint8_t* ptr = reinterpret_cast<const uint8_t*>(mlist) + sizeof(RawObjcMethodList);
    if (!is_small && entsize >= sizeof(RawObjcMethod)) {
        for (uint32_t m = 0; m < mlist->count; ++m) {
            const auto* meth = reinterpret_cast<const RawObjcMethod*>(ptr + m * entsize);
            if (meth->name && meth->imp) {
                register_method(target, reinterpret_cast<const char*>(meth->name),
                                reinterpret_cast<IMP>(meth->imp));
            }
        }
    } else if (is_small && entsize == 12) {
        for (uint32_t m = 0; m < mlist->count; ++m) {
            const int32_t* offs = reinterpret_cast<const int32_t*>(ptr + m * 12);
            const int8_t* base = reinterpret_cast<const int8_t*>(offs);
            const char* const* mname_ptr = reinterpret_cast<const char* const*>(base + offs[0]);
            const void* imp = reinterpret_cast<const void*>(base + 8 + offs[2]);
            if (mname_ptr && *mname_ptr && imp) {
                register_method(target, *mname_ptr, const_cast<void*>(imp));
            }
        }
    }
}

namespace {
struct PendingLoad {
    ObjcClass* cls;
    IMP imp;
    const char* category;  // nullptr: the class's own
};
std::vector<PendingLoad> g_pending_loads;  // the loading thread only
// The implementation `name` has in this very method list (nullptr: not there).
IMP find_raw_method(uint64_t list_addr, std::string_view name) {
    if (!list_addr) return nullptr;
    const auto* mlist = reinterpret_cast<const RawObjcMethodList*>(list_addr);
    const bool is_small = (mlist->entsize_and_flags & 0x80000000u) != 0;
    const uint32_t entsize = mlist->entsize_and_flags & 0xFFFFu;
    const auto* ptr = reinterpret_cast<const uint8_t*>(mlist) + sizeof(RawObjcMethodList);
    for (uint32_t m = 0; m < mlist->count; ++m) {
        if (!is_small && entsize >= sizeof(RawObjcMethod)) {
            const auto* meth = reinterpret_cast<const RawObjcMethod*>(ptr + m * entsize);
            if (meth->name && name == reinterpret_cast<const char*>(meth->name)) return reinterpret_cast<IMP>(meth->imp);
        } else if (is_small && entsize == 12) {
            const auto* offs = reinterpret_cast<const int32_t*>(ptr + m * 12);
            const auto* base = reinterpret_cast<const int8_t*>(offs);
            const char* const* sel = reinterpret_cast<const char* const*>(base + offs[0]);
            if (*sel && name == *sel) return reinterpret_cast<IMP>(const_cast<int8_t*>(base + 8 + offs[2]));
        }
    }
    return nullptr;
}

}  // namespace

void run_pending_loads() {
    std::vector<PendingLoad> loads;
    loads.swap(g_pending_loads);
    for (const PendingLoad& l : loads) {
        MLR_LOGI(kTag, "+[%s%s%s load]", l.cls->name ? l.cls->name : "?", l.category ? " / " : "",
                 l.category ? l.category : "");
        AutoreleasePoolScope pool;
        reinterpret_cast<void (*)(ObjcClass*, SEL)>(l.imp)(l.cls, register_selector("load"));
    }
}

namespace {
void (*g_constant_array_hook)(void*, size_t) = nullptr;
void (*g_constant_dictionary_hook)(void*, size_t) = nullptr;
}  // namespace
void set_constant_array_hook(void (*fn)(void* first, size_t count)) { g_constant_array_hook = fn; }
void set_constant_dictionary_hook(void (*fn)(void* first, size_t count)) { g_constant_dictionary_hook = fn; }

void register_macho_objc_metadata(const loader::LoadedImage& img) {
    if (img.parsed.header.filetype == macho::kMhExecute) {
        g_main_slide.store(img.slide, std::memory_order_relaxed);
        g_main_span_end.store(img.span_start + img.span_size, std::memory_order_relaxed);
        g_main_span_start.store(img.span_start, std::memory_order_relaxed);
    }

    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_arrayobj"); sec && g_constant_array_hook) {
            g_constant_array_hook(reinterpret_cast<void*>(img.vm_to_host(sec->addr)), sec->size / 24);
        }
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_dictobj"); sec && g_constant_dictionary_hook) {
            g_constant_dictionary_hook(reinterpret_cast<void*>(img.vm_to_host(sec->addr)), sec->size / 40);
        }
    }

    // Intern all __objc_selrefs pointers so selector comparisons work
    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_selrefs")) {
            auto** refs = reinterpret_cast<const char**>(img.vm_to_host(sec->addr));
            size_t cnt = sec->size / sizeof(char*);
            for (size_t i = 0; i < cnt; ++i) {
                if (refs[i]) refs[i] = register_selector(refs[i]);
            }
        }
    }

    // Pass 1: register all guest classes from __objc_classlist and record raw -> host ObjcClass* mapping
    struct PendingClass {
        RawObjcClass* raw;
        const RawObjcClassRo* ro;
        ObjcClass* host;
    };
    std::vector<PendingClass> pending;

    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_classlist")) {
            auto** raw_classes = reinterpret_cast<RawObjcClass**>(img.vm_to_host(sec->addr));
            size_t cnt = sec->size / sizeof(RawObjcClass*);
            for (size_t i = 0; i < cnt; ++i) {
                RawObjcClass* rc = raw_classes[i];
                if (!rc) continue;
                auto* ro = reinterpret_cast<const RawObjcClassRo*>(rc->data & ~0x7ULL);
                if (!ro || !ro->name) continue;
                const char* cname = reinterpret_cast<const char*>(ro->name);
                ObjcClass* registered = register_class(cname, g_ns_object_class,
                                                       std::max<size_t>(ro->instance_size, sizeof(ObjcObject)));
                {
                    // Both views of the map change together (normalize_class reads the lock-free one on the new
                    // paths, g_raw_class_map on the legacy paths).
                    std::unique_lock lock(g_raw_mtx);
                    g_raw_class_map[rc] = registered;
                    raw_map_set_locked(rc, registered);
                    if (rc->isa && registered->isa) {
                        g_raw_class_map[reinterpret_cast<const void*>(rc->isa)] = registered->isa;
                        raw_map_set_locked(reinterpret_cast<const void*>(rc->isa), registered->isa);
                    }
                }
                pending.push_back({rc, ro, registered});
            }
        }
    }

    // Pass 2: link superclasses (including guest-to-guest) & load instance + class methods
    for (const auto& pc : pending) {
        ObjcClass* super_cls = g_ns_object_class;
        if (pc.raw->superclass) {
            super_cls = normalize_class(reinterpret_cast<void*>(pc.raw->superclass));
        }
        // Atomic stores: isKindOfClass reads the links without a lock on the new paths (superclass_of).
        __atomic_store_n(&pc.host->superclass, super_cls, __ATOMIC_RELEASE);
        if (pc.host->isa && super_cls && super_cls->isa) {
            __atomic_store_n(&pc.host->isa->superclass, super_cls->isa, __ATOMIC_RELEASE);
        }
        load_raw_method_list(pc.host, pc.ro->base_methods);
        if (pc.raw->isa && pc.host->isa) {
            const auto* meta_rc = reinterpret_cast<const RawObjcClass*>(pc.raw->isa);
            const auto* meta_ro = reinterpret_cast<const RawObjcClassRo*>(meta_rc->data & ~0x7ULL);
            if (meta_ro) {
                load_raw_method_list(pc.host->isa, meta_ro->base_methods);
            }
        }
        {
            std::lock_guard lock(g_objc_mtx);
            auto own = [&](const char* sel) -> IMP {
                auto it = pc.host->methods.find(std::string_view(sel));
                return it != pc.host->methods.end() ? it->second : nullptr;
            };
            pc.host->own_cxx_construct = own(".cxx_construct");
            pc.host->own_cxx_destruct = own(".cxx_destruct");
            pc.host->own_dealloc = own("dealloc");
            pc.host->from_game = true;
            if (pc.host->isa) {
                pc.host->isa->from_game = true;
                if (auto it = pc.host->isa->methods.find(std::string_view("initialize"));
                    it != pc.host->isa->methods.end() && it->second) {
                    pc.host->own_initialize = it->second;
                    pc.host->needs_initialize.store(true, std::memory_order_release);
                    g_any_initialize.store(true, std::memory_order_release);
                }
            }
        }
        MLR_LOGI(kTag, "Registered guest ObjC class: %s (inst=%u)", pc.host->name, pc.ro->instance_size);
    }
    // Whether an instance needs the object life cycle (constructors at +alloc, -dealloc and destructors at the last
    // release): any class from it up to the root has one of them. Superclasses of other images are linked already.
    size_t with_lifecycle = 0, with_custom_alloc = 0, with_ctor = 0;
    for (const auto& pc : pending) {
        bool any = false, ctor = false;
        for (const ObjcClass* c = pc.host; c; c = c->superclass) {
            if (c->own_cxx_construct || c->own_cxx_destruct || c->own_dealloc) any = true;
            if (c->own_cxx_construct) ctor = true;
        }
        pc.host->lifecycle_in_chain = any;
        pc.host->cxx_construct_in_chain = ctor;
        with_lifecycle += any ? 1 : 0;
        with_ctor += ctor ? 1 : 0;
        // Class methods of the game's classes in the chain (host classes below never count: their +alloc is ours).
        bool alloc = false, awz = false;
        {
            std::lock_guard lock(g_objc_mtx);
            for (const ObjcClass* c = pc.host; c && c != g_ns_object_class; c = c->superclass) {
                if (!c->isa || !c->from_game) continue;
                alloc = alloc || c->isa->methods.count("alloc") != 0;
                awz = awz || c->isa->methods.count("allocWithZone:") != 0;
            }
        }
        pc.host->custom_alloc = alloc;
        pc.host->custom_alloc_with_zone = awz;
        with_custom_alloc += (alloc || awz) ? 1 : 0;
    }
    MLR_LOGI(kTag, "Guest classes with .cxx_construct / .cxx_destruct / -dealloc in their chain: %zu of %zu (constructors "
             "run at +alloc: %zu), with their own +alloc / +allocWithZone: %zu (object life cycle %s)", with_lifecycle,
             pending.size(), with_ctor, with_custom_alloc, object_lifecycle() ? "on" : "off");
    // Pass 2b: categories (__objc_catlist), after every class of the image is known. Lies of P (UE4) adds methods to
    // host classes this way (NSThread +gameThread / -isGameThread, NSWindow, NSApplication, NSString helpers), and to
    // its own classes. category_t: name, cls, instanceMethods, classMethods, protocols, instanceProperties. cls is a
    // bind to _OBJC_CLASS_$_X (a host class, or the placeholder made for a class nobody provides) or a rebase to a raw
    // guest class. Category methods replace methods of the same name, as objc4 attaches them in front.
    struct RawObjcCategory {
        uint64_t name;
        uint64_t cls;
        uint64_t instance_methods;
        uint64_t class_methods;
        uint64_t protocols;
        uint64_t instance_properties;
    };
    size_t categories = 0, categories_without_class = 0;
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_catlist")) {
            auto** cats = reinterpret_cast<RawObjcCategory**>(img.vm_to_host(sec->addr));
            const size_t cnt = sec->size / sizeof(RawObjcCategory*);
            for (size_t i = 0; i < cnt; ++i) {
                const RawObjcCategory* cat = cats[i];
                if (!cat) continue;
                const char* cat_name = cat->name ? reinterpret_cast<const char*>(cat->name) : "?";
                ObjcClass* target = cat->cls ? normalize_class(reinterpret_cast<void*>(cat->cls)) : nullptr;
                if (!target) {
                    ++categories_without_class;
                    MLR_LOGW(kTag, "ObjC category (%s) on a class that is not loaded (cls %p): its methods are not "
                             "attached", cat_name, reinterpret_cast<void*>(cat->cls));
                    continue;
                }
                load_raw_method_list(target, cat->instance_methods);
                if (target->isa) load_raw_method_list(target->isa, cat->class_methods);
                ++categories;
                MLR_LOGI(kTag, "ObjC category %s(%s) attached", target->name ? target->name : "?", cat_name);
            }
        }
    }
    if (categories || categories_without_class) {
        MLR_LOGI(kTag, "ObjC categories: %zu attached, %zu without a class", categories, categories_without_class);
    }

    // Superclass links changed outside the method tables: cached lookups through these classes may be stale.
    imp_cache_invalidate();

    // Pass 3: rewrite __objc_classrefs and __objc_superrefs from RawObjcClass* to host ObjcClass*
    for (const char* seg_name : {"__DATA", "__DATA_CONST"}) {
        for (const char* sec_name : {"__objc_classrefs", "__objc_superrefs"}) {
            if (const auto* sec = img.parsed.find_section(seg_name, sec_name)) {
                auto** refs = reinterpret_cast<void**>(img.vm_to_host(sec->addr));
                size_t cnt = sec->size / sizeof(void*);
                for (size_t i = 0; i < cnt; ++i) {
                    if (refs[i]) {
                        refs[i] = normalize_class(refs[i]);
                    }
                }
            }
        }
    }

    // Pass 4: queued for run_pending_loads (the image's import stubs are not executable yet): +load of the classes, then of the categories that have one (__objc_nlclslist / __objc_nlcatlist), before
    // the image's static initializers, as dyld does. Each is called directly: +load is not inherited or overridden.
    auto call_load = [](ObjcClass* cls, uint64_t class_methods, const char* category) {
        const IMP imp = find_raw_method(class_methods, "load");
        if (cls && imp) g_pending_loads.push_back({cls, imp, category});
    };
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_nlclslist")) {
            auto** raw = reinterpret_cast<RawObjcClass**>(img.vm_to_host(sec->addr));
            for (size_t i = 0; raw && i < sec->size / sizeof(void*); ++i) {
                if (!raw[i] || !raw[i]->isa) continue;
                const auto* meta = reinterpret_cast<const RawObjcClass*>(raw[i]->isa);
                const auto* ro = reinterpret_cast<const RawObjcClassRo*>(meta->data & ~0x7ULL);
                if (ro) call_load(normalize_class(raw[i]), ro->base_methods, nullptr);
            }
        }
    }
    for (const char* seg_name : {"__DATA_CONST", "__DATA"}) {
        if (const auto* sec = img.parsed.find_section(seg_name, "__objc_nlcatlist")) {
            auto** cats = reinterpret_cast<RawObjcCategory**>(img.vm_to_host(sec->addr));
            for (size_t i = 0; cats && i < sec->size / sizeof(void*); ++i) {
                if (!cats[i] || !cats[i]->cls) continue;
                call_load(normalize_class(reinterpret_cast<void*>(cats[i]->cls)), cats[i]->class_methods,
                          cats[i]->name ? reinterpret_cast<const char*>(cats[i]->name) : "?");
            }
        }
    }
}

namespace {
void log_paths_mode(const char* source) {
    if (legacy()) {
        MLR_LOGI(kTag, "ObjC runtime paths: LEGACY (%s): shared_mutex normalize_class, shared object / autorelease "
                 "counters, calloc'ed NSAutoreleasePool objects, isKindOfClass and objc_msgSendSuper2 under the runtime "
                 "mutex, no return-value handshake", source);
    } else {
        MLR_LOGI(kTag, "ObjC runtime paths: new (%s): lock-free normalize_class, per-thread object / autorelease "
                 "counters, NSAutoreleasePool free list, isKindOfClass without the mutex, objc_msgSendSuper2 cache, "
                 "return-value handshake (mov x29,x29)", source);
    }
}
}  // namespace

void set_legacy_paths(bool legacy_on) {
    g_legacy_paths.on.store(legacy_on, std::memory_order_relaxed);
    g_legacy_paths_set.store(true, std::memory_order_relaxed);
    log_paths_mode("set_legacy_paths");
}

bool legacy_paths() { return legacy(); }

void register_objc_runtime(loader::SymbolResolver& resolver) {
    if (!g_ns_object_class) {
        g_ns_object_meta = new ObjcClass();
        g_ns_object_meta->name = "NSObject";
        g_ns_object_meta->is_metaclass = true;
        g_ns_object_meta->isa = g_ns_object_meta;

        g_ns_object_class = new ObjcClass();
        g_ns_object_class->name = "NSObject";
        g_ns_object_class->isa = g_ns_object_meta;
        g_ns_object_meta->superclass = g_ns_object_class;
        g_ns_object_meta->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);
        g_ns_object_class->stats_index = g_next_stats_index.fetch_add(1, std::memory_order_relaxed);

        {
            std::lock_guard lock(g_objc_mtx);
            g_classes["NSObject"] = g_ns_object_class;
        }

        register_class_method(g_ns_object_class, "alloc", reinterpret_cast<IMP>(&ns_alloc));
        register_class_method(g_ns_object_class, "new", reinterpret_cast<IMP>(&ns_new));
        // +allocWithZone: of NSObject: frameworks_core_extra.inl replaces this one (it sends +alloc to the runtime's
        // own classes).
        register_class_method(g_ns_object_class, "allocWithZone:", reinterpret_cast<IMP>(&ns_alloc_with_zone));
        register_method(g_ns_object_class, "init", reinterpret_cast<IMP>(&ns_init));
        register_method(g_ns_object_class, "retain", reinterpret_cast<IMP>(&ns_retain));
        register_method(g_ns_object_class, "release", reinterpret_cast<IMP>(&ns_release));
        register_method(g_ns_object_class, "autorelease", reinterpret_cast<IMP>(&ns_autorelease));
        // The end of a game class's [super dealloc] chain: the destructors run there and the runtime frees the memory
        // after -dealloc returned (release_object, run_dealloc).
        register_method(g_ns_object_class, "dealloc", reinterpret_cast<IMP>(&ns_dealloc));
        register_method(g_ns_object_class, "class", reinterpret_cast<IMP>(&ns_class));
        register_method(g_ns_object_class, "isKindOfClass:", reinterpret_cast<IMP>(&ns_is_kind_of));
        register_method(g_ns_object_class, "respondsToSelector:", reinterpret_cast<IMP>(&ns_responds_to));
        register_method(g_ns_object_class, "methodSignatureForSelector:", reinterpret_cast<IMP>(&ns_method_signature));

        // The game's Metal backend brackets its work with NSAutoreleasePool objects (metal-cpp NS::AutoreleasePool).
        ObjcClass* pool_cls = register_class("NSAutoreleasePool", g_ns_object_class, sizeof(NSAutoreleasePoolObj));
        g_pool_class = pool_cls;
        // Own +alloc (it was NSObject's) for the per-thread free list of pool objects; on the legacy paths it
        // forwards to ns_alloc.
        register_class_method(pool_cls, "alloc", reinterpret_cast<IMP>(&nspool_alloc));
        register_class_method(pool_cls, "new", reinterpret_cast<IMP>(&nspool_new));
        register_method(pool_cls, "init", reinterpret_cast<IMP>(&nspool_init));
        register_method(pool_cls, "drain", reinterpret_cast<IMP>(&nspool_drain));
        register_method(pool_cls, "release", reinterpret_cast<IMP>(&nspool_drain));
        register_method(pool_cls, "addObject:", reinterpret_cast<IMP>(&nspool_add_object));
    }

    auto reg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("libobjc.A.dylib", name, reinterpret_cast<void*>(ptr));
    };

    reg("_OBJC_CLASS_$_NSObject", g_ns_object_class);
    reg("_OBJC_METACLASS_$_NSObject", g_ns_object_meta);
    // Foundation's class, implemented here: libRenoirCore (Control) makes its pools with [NSAutoreleasePool new] by
    // class reference, not by name (unresolved in 0.1.67 log 174258).
    if (g_pool_class) {
        resolver.register_host_symbol("_OBJC_CLASS_$_NSAutoreleasePool", g_pool_class);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSAutoreleasePool", g_pool_class->isa);
    }
    reg("__objc_empty_cache", g_empty_cache);
    reg("_objc_msgSend", &mlr_objc_msgSend);
    reg("_objc_msgSendSuper2", &mlr_objc_msgSendSuper2);
    reg("_objc_msgSendSuper", &mlr_objc_msgSendSuper);
    reg("_objc_allocateClassPair", &rt_objc_allocateClassPair);
    reg("_objc_registerClassPair", &rt_objc_registerClassPair);
    reg("_class_addMethod", &rt_class_addMethod);
    reg("_objc_alloc", &rt_objc_alloc);
    reg("_objc_alloc_init", &rt_objc_alloc_init);
    // objc4's objc_opt_new: [cls new] (first seen: Stray 1.5 makes its objects with it; unresolved, they were nil and
    // the application never got a delegate).
    reg("_objc_opt_new", +[](ObjcClass* cls) -> void* { return cls ? ns_new(cls, nullptr) : nullptr; });
    reg("_objc_retain", &rt_objc_retain);
    reg("_objc_release", &rt_objc_release);
    reg("_objc_autorelease", &rt_objc_autorelease);
    reg("_objc_autoreleaseReturnValue", &rt_objc_autoreleaseReturnValue);
    reg("_objc_retainAutoreleasedReturnValue", &rt_objc_retainAutoreleasedReturnValue);
    reg("_objc_claimAutoreleasedReturnValue", &rt_objc_claimAutoreleasedReturnValue);
    reg("_objc_unsafeClaimAutoreleasedReturnValue", &rt_objc_unsafeClaimAutoreleasedReturnValue);
    reg("_objc_retainAutorelease", &rt_objc_retainAutorelease);
    reg("_objc_retainAutoreleaseReturnValue", &rt_objc_retainAutoreleaseReturnValue);
    reg("_class_getMethodImplementation", &rt_class_getMethodImplementation);
    reg("_class_getInstanceSize", &rt_class_getInstanceSize);
    reg("_objc_constructInstance", &rt_objc_constructInstance);
    reg("_objc_destructInstance", &rt_objc_destructInstance);
    reg("_object_getClass", &rt_object_getClass);
    reg("_object_setClass", &rt_object_setClass);
    reg("_objc_copyCppObjectAtomic", &rt_objc_copyCppObjectAtomic);
    reg("_objc_autoreleasePoolPush", &rt_objc_autoreleasePoolPush);
    reg("_objc_autoreleasePoolPop", &rt_objc_autoreleasePoolPop);
    reg("_objc_storeStrong", &rt_objc_storeStrong);
    // __weak variables (Control's input.dylib imports them; until 0.1.69 they were unresolved).
    reg("_objc_storeWeak", +[](void** slot, void* obj) -> void* { return weak_store(slot, obj); });
    reg("_objc_storeWeakOrNil", +[](void** slot, void* obj) -> void* { return weak_store(slot, obj); });
    reg("_objc_initWeak", +[](void** slot, void* obj) -> void* {
        if (!slot) return nullptr;
        *slot = nullptr;  // the variable is not initialised yet: its old content is no object
        return weak_store(slot, obj);
    });
    reg("_objc_initWeakOrNil", +[](void** slot, void* obj) -> void* {
        if (!slot) return nullptr;
        *slot = nullptr;
        return weak_store(slot, obj);
    });
    reg("_objc_loadWeakRetained", +[](void** slot) -> void* { return weak_load_retained(slot); });
    reg("_objc_loadWeak", +[](void** slot) -> void* {
        void* o = weak_load_retained(slot);
        return o ? rt_objc_autorelease(static_cast<ObjcObject*>(o)) : nullptr;
    });
    reg("_objc_destroyWeak", +[](void** slot) { weak_destroy(slot); });
    reg("_objc_copyWeak", +[](void** dst, void** src) {
        if (!dst) return;
        *dst = nullptr;
        void* o = weak_load_retained(src);
        weak_store(dst, o);
        if (o) release_object(static_cast<ObjcObject*>(o));
    });
    reg("_objc_moveWeak", +[](void** dst, void** src) {
        if (!dst) return;
        *dst = nullptr;
        weak_move(dst, src);
    });
    // objc_retainBlock: a stack block is copied to the heap, a heap block gets a reference (Block_copy).
    reg("_objc_retainBlock", +[](void* blk) -> void* { return blk ? darwin_Block_copy(blk) : nullptr; });
    reg("_objc_opt_class", &rt_objc_opt_class);
    reg("_objc_opt_isKindOfClass", &rt_objc_opt_isKindOfClass);
    reg("_objc_opt_respondsToSelector", &rt_objc_opt_respondsToSelector);
    reg("_sel_registerName", &register_selector);
    reg("_objc_lookUpClass", &rt_lookup_class_logged);
    reg("_objc_getClass", &rt_lookup_class_logged);
    reg("_objc_getRequiredClass", &rt_lookup_class_logged);
    reg("_objc_getProtocol", &rt_objc_getProtocol);
    reg("_objc_getProperty", &rt_objc_getProperty);
    reg("_objc_setProperty_atomic", &rt_objc_setProperty_atomic);
    reg("_objc_setProperty_nonatomic", &rt_objc_setProperty_nonatomic);
    reg("_objc_setProperty_atomic_copy", &rt_objc_setProperty_atomic_copy);
    reg("_objc_setProperty_nonatomic_copy", &rt_objc_setProperty_nonatomic_copy);
    // @synchronized(obj): a recursive lock kept for the object's address (Palworld, UE 5, imports both). The locks
    // are never freed: a game synchronizes on a handful of long-lived objects.
    struct SyncLocks {
        std::mutex mtx;
        std::unordered_map<void*, std::unique_ptr<std::recursive_mutex>> table;
        std::recursive_mutex* get(void* obj, bool create) {
            std::lock_guard lock(mtx);
            auto it = table.find(obj);
            if (it != table.end()) return it->second.get();
            if (!create) return nullptr;
            return (table[obj] = std::make_unique<std::recursive_mutex>()).get();
        }
    };
    static SyncLocks sync_locks;
    reg("_objc_sync_enter", +[](void* obj) -> int {
        if (obj) sync_locks.get(obj, true)->lock();
        return 0;
    });
    reg("_objc_sync_exit", +[](void* obj) -> int {
        if (!obj) return 0;
        std::recursive_mutex* m = sync_locks.get(obj, false);
        if (!m) return -1;  // OBJC_SYNC_NOT_OWNING_THREAD_ERROR: never entered
        m->unlock();
        return 0;
    });
    reg("_objc_getAssociatedObject", &rt_objc_getAssociatedObject);
    reg("_objc_setAssociatedObject", &rt_objc_setAssociatedObject);
    reg("_objc_copyStruct", &rt_objc_copyStruct);
    reg("_objc_enumerationMutation", &rt_objc_enumerationMutation);
    reg("_objc_begin_catch", &rt_objc_begin_catch);
    reg("_objc_end_catch", &rt_objc_end_catch);
    // objc4's __objc_personality_v0 is a forwarder to __gxx_personality_v0 (ObjC exceptions are C++ exceptions whose
    // @catch type is an objc_ehtype_t). In this game only the Wwise AVAudioEngine sink (20 functions at vm
    // 0x100498240..0x10049adcc) uses it: ARC cleanups and four @catch sites. Before the runtime audit of
    // 2026-11-30 it returned 0 (_URC_NO_REASON), which libunwind's search phase turns into _URC_FATAL_PHASE1_ERROR:
    // any exception unwinding through one of those frames ended in std::terminate. OBJC_EHTYPE_$_NSException carries a
    // real host type_info vtable (frameworks_ext.cpp), so its can_catch() answers "no" to every C++ exception, as
    // objc4's does.
    reg("___objc_personality_v0", &__gxx_personality_v0);

    if (!g_legacy_paths_set.load(std::memory_order_relaxed)) log_paths_mode("default; set_legacy_paths not called");
}

// Blocks are Objective-C objects whose isa is one of the _NSConcrete*Block words (darwin_dispatch.cpp). UE4's mtlpp
// keeps completion handlers in ns::Object<block> and calls -retain / -release through a method table it builds with
// class_getMethodImplementation(object_getClass(block), ...): without classes behind those words the table held
// "unimplemented" stubs and the first command buffer commit crashed reading a class name out of block memory (Lies of
// P port). The classes follow libclosure: a stack block's -retain does nothing and its -copy makes the heap copy; a
// malloc block's -retain / -copy count up, -release down; global blocks are never freed.
void register_block_classes() {
    struct BlockClass {
        void* raw;
        const char* name;
        IMP retain;
        IMP release;
    };
    const IMP self_imp = reinterpret_cast<IMP>(+[](void* self, SEL) -> void* { return self; });
    const IMP noop_imp = reinterpret_cast<IMP>(+[](void*, SEL) {});
    const IMP copy_imp = reinterpret_cast<IMP>(+[](void* self, SEL) -> void* { return darwin_Block_copy(self); });
    const IMP release_imp = reinterpret_cast<IMP>(+[](void* self, SEL) { darwin_Block_release(self); });
    const IMP autorelease_imp = reinterpret_cast<IMP>(+[](void* self, SEL) -> void* {
        return autorelease_object(static_cast<ObjcObject*>(self));
    });
    const BlockClass block_classes[] = {
        {darwin_NSConcreteStackBlock, "__NSStackBlock__", self_imp, noop_imp},
        {darwin_NSConcreteMallocBlock, "__NSMallocBlock__", copy_imp, release_imp},
        {darwin_NSConcreteGlobalBlock, "__NSGlobalBlock__", self_imp, noop_imp},
    };
    for (const BlockClass& b : block_classes) {
        ObjcClass* c = register_class(b.name, g_ns_object_class, sizeof(ObjcObject));
        register_method(c, "retain", b.retain);
        register_method(c, "release", b.release);
        register_method(c, "copy", b.raw == darwin_NSConcreteGlobalBlock ? self_imp : copy_imp);
        register_method(c, "copyWithZone:", b.raw == darwin_NSConcreteGlobalBlock ? self_imp : copy_imp);
        register_method(c, "autorelease", b.raw == darwin_NSConcreteMallocBlock ? autorelease_imp : self_imp);
        register_method(c, "dealloc", noop_imp);
        std::unique_lock lock(g_raw_mtx);
        g_raw_class_map[b.raw] = c;
        raw_map_set_locked(b.raw, c);
    }
}

void set_associated_object(void* obj, const void* key, void* value, uintptr_t policy) {
    rt_objc_setAssociatedObject(obj, key, value, policy);
}

}  // namespace machlator::objc
