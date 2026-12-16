#include "darwin_tsd.hpp"

#include <pthread.h>

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <mutex>
#include <unordered_set>

#include "../core/logger.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_TSD";
constexpr int kDarwinEINVAL = 22;
constexpr int kDarwinEAGAIN = 35;
// macOS hands out keys from _INTERNAL_POSIX_THREAD_KEYS_MAX (256) up to 256 + _EXTERNAL_POSIX_THREAD_KEYS_MAX (512);
// below 256 are the slots of libSystem itself (slot 0 the thread).
constexpr unsigned kFirstKey = 256;
constexpr unsigned kEndKey = 768;
static_assert(kEndKey <= kTsdSlots);
constexpr int kDestructorPasses = 4;  // PTHREAD_DESTRUCTOR_ITERATIONS

std::mutex g_keys_mtx;
auto& g_tables = *new std::unordered_set<void**>;  // every living thread's table (g_keys_mtx); never destroyed
std::atomic<bool> g_in_use[kTsdSlots];
std::atomic<void (*)(void*)> g_destructor[kTsdSlots];
std::atomic<unsigned> g_key_end{kFirstKey};  // one past the highest key handed out so far

pthread_key_t g_exit_key;
pthread_once_t g_exit_once = PTHREAD_ONCE_INIT;

#if defined(__aarch64__)
void** slot_value() { return static_cast<void**>(static_cast<void**>(__builtin_thread_pointer())[2]); }  // TLS_SLOT_APP
void set_slot_value(void** t) { static_cast<void**>(__builtin_thread_pointer())[2] = t; }
#else
thread_local void** t_table = nullptr;
void** slot_value() { return t_table; }
void set_slot_value(void** t) { t_table = t; }
#endif

// Thread exit (Bionic runs it for the key armed in tsd_table): the destructors of the keys whose value is not NULL,
// as macOS runs them (value cleared first, up to four passes while destructors set values again), then the table is
// freed. A read after that (another key's destructor) makes a new table, freed the same way.
void thread_exit(void* p) {
    auto** t = static_cast<void**>(p);
    if (!t) return;
    for (int pass = 0; pass < kDestructorPasses; ++pass) {
        bool ran = false;
        const unsigned end = g_key_end.load(std::memory_order_acquire);
        for (unsigned k = kFirstKey; k < end; ++k) {
            void* v = t[k];
            if (!v) continue;
            void (*d)(void*) = g_destructor[k].load(std::memory_order_acquire);
            t[k] = nullptr;
            if (d && g_in_use[k].load(std::memory_order_acquire)) {
                d(v);
                ran = true;
            }
        }
        if (!ran) break;
    }
    if (slot_value() == t) set_slot_value(nullptr);
    {
        std::lock_guard lock(g_keys_mtx);
        g_tables.erase(t);
    }
    std::free(t);
}

void make_exit_key() {
    if (pthread_key_create(&g_exit_key, &thread_exit) != 0) {
        MLR_LOGE(kTag, "pthread_key_create for the thread-exit hook failed: the game's TSD destructors will not run");
    }
}

}  // namespace

void** tsd_table() {
    void** t = slot_value();
    if (t) return t;
    t = static_cast<void**>(std::calloc(kTsdSlots, sizeof(void*)));
    if (!t) {
        MLR_LOGE(kTag, "out of memory for a thread's TSD table");
        std::abort();
    }
    t[0] = t;
    {
        std::lock_guard lock(g_keys_mtx);
        g_tables.insert(t);
    }
    set_slot_value(t);
    pthread_once(&g_exit_once, &make_exit_key);
    pthread_setspecific(g_exit_key, t);
    return t;
}

bool tsd_slot_usable() {
    void** t = slot_value();
    return t == nullptr || t[0] == t;
}

int tsd_key_create(unsigned long* key, void (*destructor)(void*)) {
    if (!key) return kDarwinEINVAL;
    std::lock_guard lock(g_keys_mtx);
    for (unsigned k = kFirstKey; k < kEndKey; ++k) {
        if (g_in_use[k].load(std::memory_order_relaxed)) continue;
        g_destructor[k].store(destructor, std::memory_order_release);
        g_in_use[k].store(true, std::memory_order_release);
        if (k + 1 > g_key_end.load(std::memory_order_relaxed)) g_key_end.store(k + 1, std::memory_order_release);
        *key = k;
        return 0;
    }
    MLR_LOGE(kTag, "pthread_key_create: all %u keys of macOS's range are in use (EAGAIN)", kEndKey - kFirstKey);
    return kDarwinEAGAIN;
}

// As in macOS's libpthread, no destructor runs, and the key's value is cleared in every thread: the next
// pthread_key_create may hand out the same number, and its new owner must read NULL (until 0.3.8 it read what the old
// owner had left there).
int tsd_key_delete(unsigned long key) {
    if (key < kFirstKey || key >= kEndKey) return kDarwinEINVAL;
    std::lock_guard lock(g_keys_mtx);
    if (!g_in_use[key].load(std::memory_order_relaxed)) return kDarwinEINVAL;
    g_in_use[key].store(false, std::memory_order_release);
    g_destructor[key].store(nullptr, std::memory_order_release);
    for (void** t : g_tables) __atomic_store_n(&t[key], nullptr, __ATOMIC_RELEASE);
    return 0;
}

void* tsd_get(unsigned long key) {
    if (key >= kTsdSlots) return nullptr;
    void** t = slot_value();
    return t ? t[key] : nullptr;
}

int tsd_set(unsigned long key, const void* value) {
    if (key >= kTsdSlots) return kDarwinEINVAL;
    tsd_table()[key] = const_cast<void*>(value);
    return 0;
}

}  // namespace machlator::darwin
