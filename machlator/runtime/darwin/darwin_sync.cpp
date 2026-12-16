#include "darwin_sync.hpp"

#include "../core/logger.hpp"
#include "../core/thread_annotations.hpp"

#include <linux/futex.h>
#include <sys/auxv.h>
#include <pthread.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace machlator::darwin {

namespace detail {
std::atomic<bool> g_legacy_sync{false};
std::atomic<bool> g_wake_chain{true};
}  // namespace detail

namespace {

static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the futex word is the low half of the 64-bit state");
static_assert(std::atomic<uint64_t>::is_always_lock_free && std::atomic<uint32_t>::is_always_lock_free);

constexpr const char* kTag = "MLR_THR";

// --- Spin tuning (first estimates; the "Darwin sync" log line shows how often a spin pays off) -----------------------
// A futex sleep + wake costs the waker a system call (~1-3 us) and the sleeper a scheduler round trip (tens of us
// when its core went idle). A waiter that spins a little catches counts and unlocks that come right after.
constexpr uint64_t kSemSpinNs = 2000;                // semaphore waiter, before it sleeps
constexpr uint64_t kSemShortWaitNs = 60'000;         // ... where waits last less than this on average: it stays awake
constexpr uint64_t kSemSpinCapNs = 60'000;           //     for twice the average, at most this long
constexpr uint64_t kSemWaitClipNs = 400'000;         // a wait counts as this long at most in the average (weight 1/8)
constexpr uint64_t kSemInPlaceNs = 100'000;          // waiting in place (wait_for_write) where enough waits end within it:
constexpr int64_t kSleepCostNs = 55'000;             //     CPU time of one sleep + wake on both threads (0.3.73: 30-44 us
                                                     //     of the sleeper's and 8-15 us of the waker's kernel time)
constexpr int64_t kInPlacePercent = 30;              //     what a nanosecond in place counts against one of those
constexpr uint64_t kLockSpinFloorNs = 200;           // os_unfair_lock: adaptive budget = min(cap, 2 * average + floor)
constexpr uint64_t kLockSpinCapPlainNs = 1000;       // ... without OS_UNFAIR_LOCK_ADAPTIVE_SPIN
constexpr uint64_t kLockSpinCapAdaptiveNs = 5000;    // ... with it

// Waking a sleeper (FutexSemaphore::signal): how many threads may be on the way at once before a signal leaves the rest
// to them, how many each of them wakes, and after how long one that has not arrived is not waited for.
constexpr uint32_t kOnTheWaySignal = 2;
constexpr uint32_t kOnTheWayChain = 4;
constexpr int kChainWakes = 2;
constexpr uint64_t kWakeOverdueNs = 200'000;

constexpr uint32_t kUnfairDataSync = 0x00010000;     // OS_UNFAIR_LOCK_DATA_SYNCHRONIZATION
constexpr uint32_t kUnfairAdaptiveSpin = 0x00040000; // OS_UNFAIR_LOCK_ADAPTIVE_SPIN

inline void cpu_relax() {
#if defined(__aarch64__)
    asm volatile("isb sy" ::: "memory");  // a short pause that, unlike `yield`, really delays the next load
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

// Waiting in place (0.3.75): the thread keeps its core, but the core stands still until somebody writes the word it
// watches. No system call on either side, next to no power, and the waiter goes on well under a microsecond after the
// write. LDAXR arms the monitor of the word's cache line and WFE stops the core until the monitor is lost, an interrupt
// comes or the deadline passes: WFET's own, or the kernel's event stream, which ends every WFE after 100 us at most.
enum class InPlace : uint8_t { No, EventStream, Deadline };

InPlace find_in_place() {
#if defined(__aarch64__)
    constexpr unsigned long kHwcapEvtstrm = 1ul << 2, kHwcap2Wfxt = 1ul << 31;
    if (getauxval(AT_HWCAP2) & kHwcap2Wfxt) return InPlace::Deadline;
    if (getauxval(AT_HWCAP) & kHwcapEvtstrm) return InPlace::EventStream;
    return InPlace::No;  // nothing would end a WFE whose write never comes
#else
    return InPlace::Deadline;  // PC tests: a pause of the spin loop
#endif
}

InPlace in_place() {
    static const InPlace how = find_in_place();
    return how;
}

// Returns when `word` is no longer `seen`, at `deadline` (spin clock, see InPlace) or for no reason at all.
inline void wait_for_write(const std::atomic<uint64_t>& word, uint64_t seen, uint64_t deadline) {
#if defined(__aarch64__)
    uint64_t v;
    // SEVL + WFE first use up an event left from before, or the second WFE would not wait.
    if (in_place() == InPlace::Deadline) {
        asm volatile("sevl\n\twfe\n\tldaxr %0, %1\n\teor %0, %0, %2\n\tcbnz %0, 1f\n\t"
                     "msr s0_3_c1_c0_0, %3\n1:"  // wfet %3
                     : "=&r"(v) : "Q"(word), "r"(seen), "r"(deadline) : "memory");
    } else {
        asm volatile("sevl\n\twfe\n\tldaxr %0, %1\n\teor %0, %0, %2\n\tcbnz %0, 1f\n\twfe\n1:"
                     : "=&r"(v) : "Q"(word), "r"(seen) : "memory");
    }
#else
    (void)word, (void)seen, (void)deadline;
    cpu_relax();
#endif
}

// Spin clock: on arm64 the virtual counter the vDSO's clock_gettime reads (19.2 MHz on Snapdragon), so a spin budget
// is a time, the same on a big and on a little core, and costs no system call. (Where the kernel traps EL0 counter
// reads for an erratum it emulates them, which is slow but correct.)
inline uint64_t spin_clock() {
#if defined(__aarch64__)
    uint64_t v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#else
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#endif
}

std::atomic<uint64_t> g_spin_hz{0};  // lazily read: semaphores may be used before this file's static initialisers

uint64_t spin_hz() {
    uint64_t hz = g_spin_hz.load(std::memory_order_relaxed);
    if (hz != 0) return hz;
#if defined(__aarch64__)
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    if (hz < 1000000ULL || hz > 10000000000ULL) hz = 19200000ULL;  // nonsense from firmware: assume Qualcomm's
#else
    hz = 1000000000ULL;
#endif
    g_spin_hz.store(hz, std::memory_order_relaxed);
    return hz;
}

uint64_t ns_to_ticks(uint64_t ns) { return std::max<uint64_t>(1, ns * spin_hz() / 1000000000ULL); }
uint64_t ticks_to_ns(uint64_t ticks) { return ticks * 1000000000ULL / spin_hz(); }

// Private futexes: the game shares no memory with another process. errno is the runtime's (bionic) errno, which the
// game never reads (it has its own ___error()), but runtime code around these calls may, so it is preserved.
long futex_wait(uint32_t* word, uint32_t expected, const timespec* abs_monotonic_deadline) {
    if (abs_monotonic_deadline) {
        // FUTEX_WAIT_BITSET takes an absolute CLOCK_MONOTONIC deadline: retries after EINTR do not stretch the wait.
        return syscall(SYS_futex, word, FUTEX_WAIT_BITSET_PRIVATE, expected, abs_monotonic_deadline, nullptr,
                       FUTEX_BITSET_MATCH_ANY);
    }
    return syscall(SYS_futex, word, FUTEX_WAIT_PRIVATE, expected, nullptr, nullptr, 0);
}

// Returns how many threads were woken.
long futex_wake(uint32_t* word, int count) {
    return syscall(SYS_futex, word, FUTEX_WAKE_PRIVATE, count, nullptr, nullptr, 0);
}

// --- Statistics (slow paths only) ------------------------------------------------------------------------------------
struct alignas(64) SemCounters {
    std::atomic<uint64_t> slow_waits{0}, spin_hits{0}, sleeps{0}, timeouts{0}, late_handoffs{0}, handoffs{0},
        wake_calls{0}, chain_wakes{0}, wakes_left{0}, long_spins{0}, long_spin_ns{0}, long_spin_hits{0};
    std::atomic<uint64_t> length[SemStats::kLengths] = {};
};
SemCounters g_sem_counters[3];

struct alignas(64) LockCounters {
    std::atomic<uint64_t> contended{0}, spin_hits{0}, sleeps{0};
};
LockCounters g_lock_counters;

inline void bump(std::atomic<uint64_t>& c, uint64_t n = 1) { c.fetch_add(n, std::memory_order_relaxed); }

// --- State word helpers ----------------------------------------------------------------------------------------------
constexpr uint64_t kCountOne = 1ULL << 32;

inline int32_t count_of(uint64_t s) { return static_cast<int32_t>(static_cast<uint32_t>(s >> 32)); }
inline uint32_t handoffs_of(uint64_t s) { return static_cast<uint32_t>(s); }
inline uint64_t make_state(int32_t count, uint32_t handoffs) {
    return (static_cast<uint64_t>(static_cast<uint32_t>(count)) << 32) | handoffs;
}

std::atomic<uint32_t> g_sem_anomaly_logs{0};

std::atomic<bool> g_mode_logged{false};

void log_mode(bool legacy) {
    if (legacy) {
        MLR_LOGI(kTag, "Darwin sync: LEGACY mode (Runtime A/B): dispatch_semaphore = std::mutex + condition_variable, "
                 "Mach semaphores = bionic sem_t, os_unfair_lock without spin");
    } else {
        MLR_LOGI(kTag, "Darwin sync: futex mode: dispatch_semaphore and Mach semaphores on one futex word (wake-one "
                 "handoff, %llu ns spin before sleeping, up to %llu ns where waits are short%s, sleepers woken %s), "
                 "os_unfair_lock adaptive spin up to %llu ns "
                 "(no flag) / %llu ns (OS_UNFAIR_LOCK_ADAPTIVE_SPIN); spin clock %llu Hz",
                 static_cast<unsigned long long>(kSemSpinNs),
                 static_cast<unsigned long long>(!detail::g_wake_chain.load(std::memory_order_relaxed) ? kSemSpinNs
                                                 : in_place() == InPlace::No                          ? kSemSpinCapNs
                                                                                                      : kSemInPlaceNs),
                 !detail::g_wake_chain.load(std::memory_order_relaxed) || in_place() == InPlace::No ? ""
                 : in_place() == InPlace::Deadline ? " with the core standing still (WFET)"
                                                   : " with the core standing still (WFE, kernel event stream)",
                 detail::g_wake_chain.load(std::memory_order_relaxed) ? "by one another after the first two"
                                                                      : "by each signal (launcher Debug switch)",
                 static_cast<unsigned long long>(kLockSpinCapPlainNs),
                 static_cast<unsigned long long>(kLockSpinCapAdaptiveNs),
                 static_cast<unsigned long long>(spin_hz()));
    }
}

}  // namespace

void set_legacy_sync(bool legacy) {
    detail::g_legacy_sync.store(legacy, std::memory_order_relaxed);
    g_mode_logged.store(true, std::memory_order_relaxed);
    log_mode(legacy);
}

void set_wake_chain(bool on) { detail::g_wake_chain.store(on, std::memory_order_relaxed); }

void log_sync_mode_once() {
    if (g_mode_logged.load(std::memory_order_relaxed) || g_mode_logged.exchange(true, std::memory_order_relaxed)) {
        return;
    }
    log_mode(legacy_sync());
}

// ---------------------------------------------------------------------------------------------------------------------
// FutexSemaphore
//
// state_ = count (high 32 bits, signed) | handoffs (low 32 bits, the futex word).
//   wait:   count > 0 -> CAS count-1, done. Otherwise fetch_sub registers the thread as a waiter (count goes negative),
//           and it then waits for a handoff: spins, then sleeps on the low half while handoffs == 0.
//   signal: one CAS: count+1, and when the old count was negative (a registered waiter) also handoffs+1. Only then,
//           and only when a waiter may be asleep (sleepers_ != 0), FUTEX_WAKE(1).
//   Invariant: registered-and-unserved waiters R satisfy R - handoffs == max(0, -count). So a registered waiter that
//   sees handoffs == 0 knows count < 0, and a timed-out waiter resolves itself with ONE CAS on the whole state: it
//   takes a pending handoff if there is one (the signal won the race: success, the count is consumed by it), or else
//   adds 1 back to the negative count (the timeout won: the next signal finds one waiter fewer). No count is lost and
//   none is taken twice, whatever the interleaving.
// Memory order: a count is published by the signal's seq_cst CAS (release) and taken by an acquire CAS / fetch_sub.
// The sleeper's sleepers_ increment and state load and the signaller's state CAS and sleepers_ load are all seq_cst
// (Dekker): either the signaller sees the sleeper and wakes it, or the sleeper sees the handoff and does not sleep;
// FUTEX_WAIT re-checks the word in the kernel for the window between the load and the sleep.
//
// Who wakes the sleepers (0.3.72). Unity wakes its whole pool for every batch of jobs: seven signals in a row, each with
// its own FUTEX_WAKE of an idle core, made by the main thread. In Death Must Die that was 90-235 system calls a frame at
// 15.5 us each, 2-5 ms of the main thread's frame (log 20261213_190353, 11 windows: kernel time = 1.0 ms + 15.5 us per
// wake, r = 0.97). The counts must be handed over, but the signaller need not make every call: it wakes a sleeper only
// while fewer than kOnTheWaySignal woken threads are still on the way; each of those, once it runs and has taken its
// count, wakes the next ones while counts are left. A worker that finds its job done and waits again takes a left count
// in its spin, so a small batch no longer wakes the whole pool at all.
//   waking_ = threads woken and not running yet. A signal that makes no call relies on one of them: that thread first
//   takes itself off waking_, then looks at the state; the signal first changes the state, then reads waking_. Both
//   seq_cst: the thread sees the handed count, or the signal sees one thread fewer and wakes one itself.
//   FUTEX_WAKE that finds nobody (the sleeper had not entered the kernel yet) is taken back, and the state is looked at
//   again for a signal that counted on it meanwhile. A thread woken by signal_all was never counted: waking_ stops at 0,
//   and too low a value only costs a call. One that is overdue (preempted on a busy core) is not waited for.
//
// How long a waiter stays awake (0.3.73). Unity's newer job system has a semaphore per worker, so there is nobody to pass
// a wake-up on to: 320 waits a frame in Valheim (log 202103), each a sleep and a system call of the thread that signals,
// for jobs of some 20 us. A wait that is over before a sleeping thread would even run again is cheaper awake. So every
// semaphore keeps an average of how long its waits last; while that is short (kSemShortWaitNs) a waiter spins for up to
// twice the average before it sleeps, and the signal that comes meanwhile is one atomic operation. Where waits are long
// the average says so after a few of them, and the waiter sleeps after kSemSpinNs as before.
//
// Waiting in place (0.3.75). The average misses the common case: a worker's waits are 20-100 us between the jobs of a
// frame and milliseconds between frames, and the few long ones decide it. 12 000-14 000 sleeps a second were left in
// Silksong and Valheim (0.3.73), each 30-44 us of the worker's own kernel time for some 13 us of work. So every semaphore
// also keeps account of what staying would have gained: a wait that ends within kSemInPlaceNs saves a sleep and a wake
// (kSleepCostNs) less its length, a longer one has cost kSemInPlaceNs, a nanosecond in place counted as kInPlacePercent
// of one at work. While the account (weight 1/16) is in the black, waiters stay for kSemInPlaceNs.
// ---------------------------------------------------------------------------------------------------------------------

FutexSemaphore::FutexSemaphore(int32_t initial, SemKind kind) noexcept
    : state_(make_state(std::max<int32_t>(initial, 0), 0)), kind_(kind) {}

void FutexSemaphore::reset(int32_t initial) noexcept {
    state_.store(make_state(std::max<int32_t>(initial, 0), 0), std::memory_order_relaxed);
    sleepers_.store(0, std::memory_order_relaxed);
    avg_wait_ns_.store(kAvgWaitStart, std::memory_order_relaxed);
    in_place_gain_ns_.store(kInPlaceGainStart, std::memory_order_relaxed);
}

uint32_t* FutexSemaphore::futex_word() noexcept {
    // Low half of the little-endian 64-bit state. The kernel reads it as a 32-bit value; changes of the count half
    // (registrations, signals with no waiter) do not disturb a sleeper.
    return reinterpret_cast<uint32_t*>(&state_);
}

bool FutexSemaphore::signal() noexcept {
    uint64_t s = state_.load(std::memory_order_relaxed);
    for (;;) {
        const int32_t c = count_of(s);
        if (c == INT32_MAX) {
            if (g_sem_anomaly_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
                MLR_LOGE(kTag, "semaphore signal: count overflow (INT32_MAX) on %p, signal dropped (first 4 logged)",
                         static_cast<void*>(this));
            }
            return false;
        }
        const uint64_t next = s + kCountOne + (c < 0 ? 1u : 0u);  // count wraps from -1 to 0 inside the high half
        if (state_.compare_exchange_weak(s, next, std::memory_order_seq_cst, std::memory_order_relaxed)) {
            if (c >= 0) return false;
            SemCounters& st = g_sem_counters[kind()];
            bump(st.handoffs);
            if (sleepers_.load(std::memory_order_seq_cst) != 0) {
                const int saved = errno;
                if (detail::g_wake_chain.load(std::memory_order_relaxed)) {
                    wake_sleepers(kOnTheWaySignal, 1, false);
                } else {
                    bump(st.wake_calls);
                    futex_wake(futex_word(), 1);
                }
                errno = saved;
            }
            return true;
        }
    }
}

// Wakes up to `count` sleepers while counts are handed over and not taken, and fewer than `on_the_way` woken threads
// have not arrived yet.
void FutexSemaphore::wake_sleepers(uint32_t on_the_way, int count, bool by_woken) noexcept {
    SemCounters& st = g_sem_counters[kind()];
    std::atomic<uint64_t>& calls = by_woken ? st.chain_wakes : st.wake_calls;
    auto needed = [this] {
        return handoffs_of(state_.load(std::memory_order_seq_cst)) != 0 && sleepers_.load(std::memory_order_seq_cst) != 0;
    };
    for (; count > 0 && needed(); --count) {
        const uint64_t now = spin_clock();
        if (waking_.load(std::memory_order_seq_cst) >= on_the_way &&
            now - wake_clock_.load(std::memory_order_relaxed) < ns_to_ticks(kWakeOverdueNs)) {
            if (!by_woken) bump(st.wakes_left);
            return;
        }
        waking_.fetch_add(1, std::memory_order_seq_cst);
        wake_clock_.store(now, std::memory_order_relaxed);
        bump(calls);
        if (futex_wake(futex_word(), 1) > 0) continue;
        // Nobody was asleep: every sleeper counted is on its way into or out of the kernel and will see the counts. But
        // a signal may have relied on the thread announced above, after which the counts ran out and somebody did fall
        // asleep. This call is not announced, so nobody relies on it.
        woken_arrived();
        if (needed()) {
            bump(calls);
            futex_wake(futex_word(), 1);
        }
        return;
    }
}

void FutexSemaphore::woken_arrived() noexcept {
    uint32_t n = waking_.load(std::memory_order_seq_cst);
    while (n != 0 && !waking_.compare_exchange_weak(n, n - 1, std::memory_order_seq_cst, std::memory_order_seq_cst)) {
    }
}

uint32_t FutexSemaphore::signal_all() noexcept {
    uint64_t s = state_.load(std::memory_order_relaxed);
    for (;;) {
        const int32_t c = count_of(s);
        if (c >= 0) return 0;
        const uint32_t n = static_cast<uint32_t>(-static_cast<int64_t>(c));
        if (state_.compare_exchange_weak(s, make_state(0, handoffs_of(s) + n), std::memory_order_seq_cst,
                                         std::memory_order_relaxed)) {
            SemCounters& st = g_sem_counters[kind()];
            bump(st.handoffs, n);
            if (sleepers_.load(std::memory_order_seq_cst) != 0) {
                bump(st.wake_calls);
                const int saved = errno;
                futex_wake(futex_word(), INT_MAX);
                errno = saved;
            }
            return n;
        }
    }
}

bool FutexSemaphore::try_wait() noexcept {
    uint64_t s = state_.load(std::memory_order_relaxed);
    while (count_of(s) > 0) {
        if (state_.compare_exchange_weak(s, s - kCountOne, std::memory_order_acquire, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

bool FutexSemaphore::take_handoff() noexcept {
    uint64_t s = state_.load(std::memory_order_relaxed);
    while (handoffs_of(s) != 0) {
        if (state_.compare_exchange_weak(s, s - 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            return true;
        }
    }
    return false;
}

void FutexSemaphore::wait() noexcept {
    if (try_wait()) return;
    // Register: count - 1. A positive old count means a count arrived after try_wait: it is ours.
    if (count_of(state_.fetch_sub(kCountOne, std::memory_order_acquire)) > 0) return;
    wait_registered(nullptr);
}

bool FutexSemaphore::wait_until(const timespec& deadline) noexcept {
    if (try_wait()) return true;
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > deadline.tv_sec || (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
        return false;  // already expired: a try_wait, as Darwin's DISPATCH_TIME_NOW
    }
    if (count_of(state_.fetch_sub(kCountOne, std::memory_order_acquire)) > 0) return true;
    return wait_registered(&deadline);
}

bool FutexSemaphore::wait_for_ns(int64_t ns) noexcept {
    if (ns <= 0) return try_wait();
    constexpr int64_t kMaxNs = 365LL * 24 * 3600 * 1000000000LL;  // keeps the deadline from overflowing
    ns = std::min(ns, kMaxNs);
    timespec d{};
    clock_gettime(CLOCK_MONOTONIC, &d);
    d.tv_sec += static_cast<time_t>(ns / 1000000000LL);
    d.tv_nsec += static_cast<long>(ns % 1000000000LL);
    if (d.tv_nsec >= 1000000000L) {
        d.tv_sec += 1;
        d.tv_nsec -= 1000000000L;
    }
    return wait_until(d);
}

uint64_t FutexSemaphore::spin_budget_ns() const noexcept {
    const uint64_t avg = avg_wait_ns_.load(std::memory_order_relaxed);
    if (!detail::g_wake_chain.load(std::memory_order_relaxed)) return kSemSpinNs;
    if (in_place() != InPlace::No && in_place_gain_ns_.load(std::memory_order_relaxed) > 0) return kSemInPlaceNs;
    if (avg >= kSemShortWaitNs) return kSemSpinNs;
    return std::clamp(2 * avg, kSemSpinNs, kSemSpinCapNs);
}

// A wait of `ns` is over. Waiters may race here: the average is a guess, a lost update does not matter.
void FutexSemaphore::note_wait(uint64_t ns) noexcept {
    const int64_t avg = avg_wait_ns_.load(std::memory_order_relaxed);
    const int64_t clipped = static_cast<int64_t>(std::min(ns, kSemWaitClipNs));
    avg_wait_ns_.store(static_cast<uint32_t>(avg + (clipped - avg) / 8), std::memory_order_relaxed);
    const int64_t stay = static_cast<int64_t>(std::min(ns, kSemInPlaceNs)) * kInPlacePercent / 100;
    const int64_t won = (ns < kSemInPlaceNs ? kSleepCostNs : 0) - stay;
    const int64_t gain = in_place_gain_ns_.load(std::memory_order_relaxed);
    in_place_gain_ns_.store(static_cast<int32_t>(gain + (won - gain) / 16), std::memory_order_relaxed);
    static constexpr uint64_t kEdges[SemStats::kLengths - 1] = {5'000, 15'000, 40'000, 100'000, 300'000, 1'000'000};
    int k = 0;
    while (k < SemStats::kLengths - 1 && ns >= kEdges[k]) ++k;
    bump(g_sem_counters[kind()].length[k]);
}

bool FutexSemaphore::wait_registered(const timespec* deadline) noexcept {
    SemCounters& st = g_sem_counters[kind()];
    bump(st.slow_waits);

    // 1. Spin: a handoff that comes within the budget is taken without sleeping, and its signal makes no system call
    //    (sleepers_ is still 0).
    const uint64_t t0 = spin_clock();
    const uint64_t budget_ns = spin_budget_ns();
    const uint64_t budget = ns_to_ticks(budget_ns);
    const bool stand_still = budget_ns > kSemSpinNs && in_place() != InPlace::No;
    bool caught = false;
    uint64_t spent = 0;
    while (!(caught = take_handoff())) {
        spent = spin_clock() - t0;
        if (spent >= budget) break;
        const uint64_t seen = stand_still ? state_.load(std::memory_order_relaxed) : 0;
        if (!stand_still) {
            cpu_relax();
        } else if (handoffs_of(seen) == 0) {
            wait_for_write(state_, seen, t0 + budget);
        }
    }
    if (budget_ns > kSemSpinNs) {
        bump(st.long_spins);
        bump(st.long_spin_ns, ticks_to_ns(spent));
        if (caught) bump(st.long_spin_hits);
    }
    if (caught) {
        bump(st.spin_hits);
        note_wait(ticks_to_ns(spent));
        return true;
    }

    // 2. Sleep on the handoff half while it is 0.
    const int saved_errno = errno;
    sleepers_.fetch_add(1, std::memory_order_seq_cst);
    bool got = false;
    bool expired = false;
    bool woken = false;  // by a FUTEX_WAKE: signals may rely on this thread to wake the next ones
    for (;;) {
        uint64_t s = state_.load(std::memory_order_seq_cst);
        if (handoffs_of(s) != 0) {
            if (state_.compare_exchange_strong(s, s - 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
                got = true;
                break;
            }
            continue;
        }
        if (expired) break;
        bump(st.sleeps);
        // Returns 0 when woken, -1 with EAGAIN when the word changed, EINTR on a signal, ETIMEDOUT at the deadline.
        if (futex_wait(futex_word(), 0, deadline) == 0) {
            woken = true;
            woken_arrived();
        } else if (errno == ETIMEDOUT) {
            expired = true;
        }
    }
    sleepers_.fetch_sub(1, std::memory_order_seq_cst);
    if (woken && detail::g_wake_chain.load(std::memory_order_relaxed)) wake_sleepers(kOnTheWayChain, kChainWakes, true);
    errno = saved_errno;
    note_wait(ticks_to_ns(spin_clock() - t0));
    if (got) {
        if (expired) bump(st.late_handoffs);  // the kernel timed out, but a handoff was there when it looked again
        return true;
    }

    // 3. Timed out with no handoff seen: take one that arrives right now, or withdraw (count < 0 here, see above).
    uint64_t s = state_.load(std::memory_order_relaxed);
    for (;;) {
        if (handoffs_of(s) != 0) {
            if (state_.compare_exchange_weak(s, s - 1, std::memory_order_acquire, std::memory_order_relaxed)) {
                bump(st.late_handoffs);
                return true;
            }
            continue;
        }
        if (count_of(s) >= 0 && g_sem_anomaly_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
            // Impossible by the invariant unless the semaphore was reset or destroyed under a waiter.
            MLR_LOGE(kTag, "semaphore %p: timed-out waiter finds count %d and no handoff (reset under a waiter?); "
                     "withdrawing anyway (first 4 logged)", static_cast<void*>(this), count_of(s));
        }
        if (state_.compare_exchange_weak(s, s + kCountOne, std::memory_order_relaxed, std::memory_order_relaxed)) {
            bump(st.timeouts);
            return false;
        }
    }
}

namespace {
std::mutex g_sem_pool_mtx;
std::vector<FutexSemaphore*>& sem_pool() {
    static auto* pool = new std::vector<FutexSemaphore*>();  // never destroyed: threads outlive the exit handlers
    return *pool;
}
}  // namespace

FutexSemaphore* FutexSemaphore::take(int32_t initial, SemKind kind) {
    {
        std::lock_guard lock(g_sem_pool_mtx);
        std::vector<FutexSemaphore*>& pool = sem_pool();
        for (size_t i = pool.size(); i-- > 0;) {
            FutexSemaphore* s = pool[i];
            if (!s->idle()) continue;  // a waiter of its last use has not left yet
            pool.erase(pool.begin() + static_cast<std::ptrdiff_t>(i));
            s->kind_.store(kind, std::memory_order_relaxed);
            s->reset(initial);
            return s;
        }
    }
    return new FutexSemaphore(initial, kind);
}

void FutexSemaphore::give_back(FutexSemaphore* sem) {
    if (!sem) return;
    std::lock_guard lock(g_sem_pool_mtx);
    sem_pool().push_back(sem);
}

int32_t FutexSemaphore::count() const noexcept { return count_of(state_.load(std::memory_order_relaxed)); }

bool FutexSemaphore::idle() const noexcept {
    const uint64_t s = state_.load(std::memory_order_acquire);
    return count_of(s) >= 0 && handoffs_of(s) == 0 && sleepers_.load(std::memory_order_acquire) == 0;
}

// ---------------------------------------------------------------------------------------------------------------------
// os_unfair_lock: 0 free, 1 held, 2 held and a thread may sleep on it (Drepper's mutex; the layout of every runtime
// build so far). New: the first contended attempt spins on the word (taking it with CAS 0 -> 1 when it reads 0)
// for an adaptive budget before falling back to the sleeping loop. Taking it as 1 while sleepers exist is safe: a
// woken sleeper always re-marks the word 2 when it retries, so the next unlock wakes the next sleeper.
// The budget per lock (hashed address) follows glibc's adaptive mutex: budget = min(cap, 2 * average + floor), and
// the average moves 1/8 towards the time the spin took (the whole budget when it failed).
// ---------------------------------------------------------------------------------------------------------------------
namespace {

constexpr size_t kLockSlots = 256;
std::atomic<uint32_t> g_lock_avg_ns[kLockSlots];

size_t lock_slot(const void* p) {
    return static_cast<size_t>(((reinterpret_cast<uintptr_t>(p) >> 2) * 0x9E3779B97F4A7C15ULL) >> 56);
}

std::atomic<uint32_t> g_flag_combos_logged{0};
constexpr size_t kUnknownFlagSlots = 8;
std::atomic<uint32_t> g_unknown_flags_seen[kUnknownFlagSlots];

void log_flags(uint32_t flags, const void* caller) {
    log_sync_mode_once();
    char name[32] = "?";
    pthread_getname_np(pthread_self(), name, sizeof(name));
    const bool legacy = legacy_sync();
    const uint32_t unknown = flags & ~(kUnfairDataSync | kUnfairAdaptiveSpin);
    char what[160];
    std::snprintf(what, sizeof(what), "%s%s%s%s", (flags & kUnfairAdaptiveSpin) ? " ADAPTIVE_SPIN" : "",
                  (flags & kUnfairDataSync) ? " DATA_SYNCHRONIZATION (kernel hint, no Linux equivalent)" : "",
                  unknown ? " +unknown bits (ignored)" : "", flags == 0 ? " none" : "");
    MLR_LOGI(kTag, "os_unfair_lock_lock_with_flags first use with flags=0x%x (%s) on '%s' caller=%p -> %s", flags,
             what + 1, name, caller,
             legacy ? "legacy path: no spin, flags not used"
             : (flags & kUnfairAdaptiveSpin) ? "adaptive spin (long cap), then futex"
                                             : "adaptive spin (short cap), then futex");
}

}  // namespace

void unfair_lock_note_flags(uint32_t flags, const void* caller) noexcept {
    const uint32_t unknown = flags & ~(kUnfairDataSync | kUnfairAdaptiveSpin);
    if (!unknown) {
        const uint32_t bit = 1u << (((flags & kUnfairDataSync) ? 1u : 0u) | ((flags & kUnfairAdaptiveSpin) ? 2u : 0u));
        if (g_flag_combos_logged.load(std::memory_order_relaxed) & bit) return;
        if (g_flag_combos_logged.fetch_or(bit, std::memory_order_relaxed) & bit) return;
        log_flags(flags, caller);
        return;
    }
    // Values with unknown bits: each distinct value once, the first kUnknownFlagSlots of them.
    for (auto& slot : g_unknown_flags_seen) {
        uint32_t seen = slot.load(std::memory_order_relaxed);
        if (seen == flags) return;
        if (seen == 0) {
            if (slot.compare_exchange_strong(seen, flags, std::memory_order_relaxed)) {
                log_flags(flags, caller);
                return;
            }
            if (seen == flags) return;
        }
    }
}

void unfair_lock_lock(uint32_t* word, uint32_t flags, const void* caller) noexcept {
    unfair_lock_note_flags(flags, caller);
    auto* a = reinterpret_cast<std::atomic<uint32_t>*>(word);
    uint32_t expected = 0;
    if (a->compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed)) return;

    bump(g_lock_counters.contended);
    std::atomic<uint32_t>& avg_slot = g_lock_avg_ns[lock_slot(word)];
    const uint64_t avg = avg_slot.load(std::memory_order_relaxed);
    const uint64_t cap = (flags & kUnfairAdaptiveSpin) ? kLockSpinCapAdaptiveNs : kLockSpinCapPlainNs;
    const uint64_t budget_ns = std::min(cap, 2 * avg + kLockSpinFloorNs);
    const uint64_t budget = ns_to_ticks(budget_ns);
    const uint64_t t0 = spin_clock();
    uint64_t spent_ns = budget_ns;
    bool acquired = false;
    for (;;) {
        uint32_t v = a->load(std::memory_order_relaxed);
        if (v == 0 && a->compare_exchange_weak(v, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
            spent_ns = std::min(budget_ns, ticks_to_ns(spin_clock() - t0));
            acquired = true;
            break;
        }
        if (spin_clock() - t0 >= budget) break;
        cpu_relax();
    }
    const int64_t next = static_cast<int64_t>(avg) + (static_cast<int64_t>(spent_ns) - static_cast<int64_t>(avg)) / 8;
    avg_slot.store(static_cast<uint32_t>(std::clamp<int64_t>(next, 0, static_cast<int64_t>(kLockSpinCapAdaptiveNs))),
                   std::memory_order_relaxed);
    if (acquired) {
        bump(g_lock_counters.spin_hits);
        return;
    }
    // Sleep (the pre-stage-2 loop): mark contended and sleep while the word stays 2.
    const int saved = errno;
    while (a->exchange(2, std::memory_order_acquire) != 0) {
        bump(g_lock_counters.sleeps);
        futex_wait(word, 2, nullptr);
    }
    errno = saved;
}

bool unfair_lock_trylock(uint32_t* word) noexcept {
    auto* a = reinterpret_cast<std::atomic<uint32_t>*>(word);
    uint32_t expected = 0;
    return a->compare_exchange_strong(expected, 1, std::memory_order_acquire, std::memory_order_relaxed);
}

void unfair_lock_unlock(uint32_t* word) noexcept {
    auto* a = reinterpret_cast<std::atomic<uint32_t>*>(word);
    if (a->exchange(0, std::memory_order_release) == 2) {
        const int saved = errno;
        futex_wake(word, 1);
        errno = saved;
    }
}

// --- Statistics ------------------------------------------------------------------------------------------------------
SyncStats sync_stats() noexcept {
    SyncStats out;
    for (unsigned k = 0; k < 3; ++k) {
        const SemCounters& c = g_sem_counters[k];
        out.sem[k].slow_waits = c.slow_waits.load(std::memory_order_relaxed);
        out.sem[k].spin_hits = c.spin_hits.load(std::memory_order_relaxed);
        out.sem[k].sleeps = c.sleeps.load(std::memory_order_relaxed);
        out.sem[k].timeouts = c.timeouts.load(std::memory_order_relaxed);
        out.sem[k].late_handoffs = c.late_handoffs.load(std::memory_order_relaxed);
        out.sem[k].handoffs = c.handoffs.load(std::memory_order_relaxed);
        out.sem[k].wake_calls = c.wake_calls.load(std::memory_order_relaxed);
        out.sem[k].chain_wakes = c.chain_wakes.load(std::memory_order_relaxed);
        out.sem[k].wakes_left = c.wakes_left.load(std::memory_order_relaxed);
        out.sem[k].long_spins = c.long_spins.load(std::memory_order_relaxed);
        out.sem[k].long_spin_ns = c.long_spin_ns.load(std::memory_order_relaxed);
        out.sem[k].long_spin_hits = c.long_spin_hits.load(std::memory_order_relaxed);
        for (int i = 0; i < SemStats::kLengths; ++i) out.sem[k].length[i] = c.length[i].load(std::memory_order_relaxed);
    }
    out.lock_contended = g_lock_counters.contended.load(std::memory_order_relaxed);
    out.lock_spin_hits = g_lock_counters.spin_hits.load(std::memory_order_relaxed);
    out.lock_sleeps = g_lock_counters.sleeps.load(std::memory_order_relaxed);
    return out;
}

namespace {
std::mutex g_stats_log_mtx;
SyncStats g_stats_prev MLR_GUARDED_BY(g_stats_log_mtx);
uint64_t g_stats_prev_ns MLR_GUARDED_BY(g_stats_log_mtx) = 0;

unsigned long long d(uint64_t now, uint64_t prev) { return static_cast<unsigned long long>(now - prev); }
}  // namespace

void log_sync_stats() {
    std::lock_guard lock(g_stats_log_mtx);
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t now_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
    const double secs = g_stats_prev_ns ? static_cast<double>(now_ns - g_stats_prev_ns) * 1e-9 : 0.0;
    const SyncStats n = sync_stats();
    const SyncStats& p = g_stats_prev;
    if (legacy_sync()) {
        MLR_LOGI(kTag, "Darwin sync %.1fs: LEGACY mode (Runtime A/B), no futex counters", secs);
    } else {
        const SemStats& dn = n.sem[0];
        const SemStats& dp = p.sem[0];
        const SemStats& mn = n.sem[1];
        const SemStats& mp = p.sem[1];
        MLR_LOGI(kTag, "Darwin sync %.1fs: dispatch_semaphore %llu blocked waits (%llu caught by the spin, %llu futex "
                 "sleeps, %llu timed out, %llu got a count at the timeout), %llu handoffs, %llu wake syscalls (+ %llu by "
                 "woken threads; %llu signals left it to them) | Mach "
                 "semaphore %llu blocked waits (%llu spin, %llu sleeps, %llu timed out), %llu handoffs, %llu wakes (+ "
                 "%llu by woken threads) | os_unfair_lock %llu contended (%llu taken in the spin, %llu futex sleeps)",
                 secs, d(dn.slow_waits, dp.slow_waits), d(dn.spin_hits, dp.spin_hits), d(dn.sleeps, dp.sleeps),
                 d(dn.timeouts, dp.timeouts), d(dn.late_handoffs, dp.late_handoffs), d(dn.handoffs, dp.handoffs),
                 d(dn.wake_calls, dp.wake_calls), d(dn.chain_wakes, dp.chain_wakes), d(dn.wakes_left, dp.wakes_left),
                 d(mn.slow_waits, mp.slow_waits), d(mn.spin_hits, mp.spin_hits), d(mn.sleeps, mp.sleeps),
                 d(mn.timeouts, mp.timeouts), d(mn.handoffs, mp.handoffs), d(mn.wake_calls, mp.wake_calls),
                 d(mn.chain_wakes, mp.chain_wakes),
                 d(n.lock_contended, p.lock_contended), d(n.lock_spin_hits, p.lock_spin_hits),
                 d(n.lock_sleeps, p.lock_sleeps));
        MLR_LOGI(kTag, "Semaphore waits %.1fs by length: < 5 us %llu, < 15 us %llu, < 40 us %llu, < 100 us %llu, < 300 us "
                 "%llu, < 1 ms %llu, longer %llu | did not sleep for a short wait: %llu x, in time %llu x, %.1f ms in all%s",
                 secs,
                 d(dn.length[0], dp.length[0]), d(dn.length[1], dp.length[1]), d(dn.length[2], dp.length[2]),
                 d(dn.length[3], dp.length[3]), d(dn.length[4], dp.length[4]), d(dn.length[5], dp.length[5]),
                 d(dn.length[6], dp.length[6]), d(dn.long_spins, dp.long_spins), d(dn.long_spin_hits, dp.long_spin_hits),
                 static_cast<double>(dn.long_spin_ns - dp.long_spin_ns) * 1e-6,
                 in_place() == InPlace::No ? "" : " (the core stood still)");
    }
    g_stats_prev = n;
    g_stats_prev_ns = now_ns;
}

}  // namespace machlator::darwin
