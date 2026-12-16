#include "compile_governor.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>

#include "../../core/logger.hpp"
#include "../../darwin/thread_policy.hpp"
#include "../vulkan/perf_hint.hpp"

namespace machlator::gfx::metal::compile_gov {
namespace {

constexpr const char* kTag = "MLR_COMPILE";
constexpr int kLevels = 5;                       // 0 cool .. 4 hot
constexpr int64_t kEvalNs = 250'000'000;         // temperature / headroom looked at again after this
constexpr int64_t kTempStaleNs = 10'000'000'000; // a launcher reading older than this is not used
constexpr float kTempHysteresis = 3.0f;          // a level is left downwards only this far below its threshold
constexpr float kHeadroomHysteresis = 0.05f;

// Per mode: the CPU temperatures (C) and thermal headroom forecasts at which levels 1..4 begin, a cap on the
// threads (0 = every bulk compile core), and the rest after each job at levels 0..4. Level -> slots: 0 every thread,
// 1 half of them, 2 two, 3 and 4 one (4 with a long rest, so the work trickles on and never stops).
struct Table {
    const char* name;
    float temp[4];
    float headroom[4];
    uint32_t cap;
    int rest_ms[kLevels];
};
constexpr Table kTables[3] = {
    {"fast", {85.f, 90.f, 95.f, 100.f}, {0.80f, 0.90f, 0.95f, 1.00f}, 0, {0, 0, 10, 100, 1000}},
    {"balanced", {70.f, 78.f, 86.f, 93.f}, {0.60f, 0.75f, 0.85f, 0.95f}, 0, {0, 5, 30, 250, 2000}},
    {"quiet", {60.f, 68.f, 76.f, 84.f}, {0.50f, 0.60f, 0.75f, 0.85f}, 2, {10, 30, 100, 500, 2000}},
};

std::atomic<int> g_mode{kBalanced};
std::atomic<float> g_temp{NAN};
std::atomic<int64_t> g_temp_ns{0};

std::mutex g_mtx;
std::condition_variable g_cv;
uint32_t g_active = 0;        // g_mtx
int g_level = 0;              // g_mtx
int64_t g_eval_ns = 0;        // g_mtx
float g_seen_temp = NAN;      // g_mtx: what the last evaluation used
float g_seen_headroom = NAN;  // g_mtx
int g_max_level = 0;          // g_mtx
uint32_t g_changes = 0;       // g_mtx
std::atomic<int> g_level_pub{0};
// Work done since the last rest. A job the caches answer takes well under a millisecond and heats nothing: up to 0.3.80
// each of them was followed by the full rest, and 90 of them before a start of Saleblazers took 45 s on a warm phone.
constexpr int64_t kRestAfterNs = 10'000'000;
int64_t g_unrested_ns = 0;  // g_mtx
std::atomic<uint64_t> g_jobs{0}, g_wait_ns{0}, g_rest_ns{0};

int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

const Table& table() { return kTables[std::clamp(g_mode.load(std::memory_order_relaxed), 0, 2)]; }

uint32_t cap_threads() {
    const Table& t = table();
    uint32_t c = static_cast<uint32_t>(std::max(1, ::machlator::darwin::bulk_compile_core_count()));
    if (t.cap) c = std::min(c, t.cap);
    return std::max(1u, c);
}

uint32_t slots_for(int level, uint32_t cap) {
    switch (level) {
        case 0: return cap;
        case 1: return std::max(std::min(cap, 2u), (cap + 1) / 2);
        case 2: return std::min(cap, 2u);
        default: return 1;
    }
}

// The level a value reaches against four thresholds; a level below `current` only counts once the value is `hyst`
// below the threshold that would let it go there.
int level_of(float v, const float (&thr)[4], float hyst, int current) {
    if (std::isnan(v)) return 0;
    int up = 0;
    while (up < 4 && v >= thr[up]) ++up;
    if (up >= current) return up;
    int down = 0;
    while (down < 4 && v >= thr[down] - hyst) ++down;
    return std::max(up, std::min(down, current));
}

void evaluate_locked(int64_t now) {
    if (g_eval_ns != 0 && now - g_eval_ns < kEvalNs) return;
    g_eval_ns = now;
    const Table& t = table();
    float temp = g_temp.load(std::memory_order_relaxed);
    if (now - g_temp_ns.load(std::memory_order_relaxed) > kTempStaleNs) temp = NAN;
    const float head = ::machlator::gfx::vk::perf_hint::thermal_headroom();
    const int lt = level_of(temp, t.temp, kTempHysteresis, g_level);
    const int lh = level_of(head, t.headroom, kHeadroomHysteresis, g_level);
    const int level = std::max(lt, lh);
    g_seen_temp = temp;
    g_seen_headroom = head;
    if (level == g_level) return;
    const int prev = g_level;
    g_level = level;
    g_level_pub.store(level, std::memory_order_relaxed);
    g_max_level = std::max(g_max_level, level);
    const uint32_t cap = cap_threads();
    if (++g_changes <= 200) {
        char tb[16] = "?", hb[16] = "?";
        if (!std::isnan(temp)) std::snprintf(tb, sizeof(tb), "%.0f C", static_cast<double>(temp));
        if (!std::isnan(head)) std::snprintf(hb, sizeof(hb), "%.2f", static_cast<double>(head));
        MLR_LOGI(kTag, "Compile governor (%s): level %d -> %d (CPU %s, headroom %s; decided by %s): %u of %u compile "
                 "slots, rest %d ms after each job", t.name, prev, level, tb, hb, lt >= lh ? "temperature" : "headroom",
                 slots_for(level, cap), cap, t.rest_ms[level]);
    }
    g_cv.notify_all();
}

}  // namespace

void set_mode(int m) {
    m = std::clamp(m, 0, 2);
    const int prev = g_mode.exchange(m, std::memory_order_relaxed);
    {
        std::lock_guard lk(g_mtx);
        g_eval_ns = 0;  // thresholds changed: look again at the next slot
    }
    g_cv.notify_all();
    if (prev != m) MLR_LOGI(kTag, "Compile governor: mode %s", kTables[m].name);
}

int mode() { return g_mode.load(std::memory_order_relaxed); }

void set_cpu_temp(float c) {
    if (!(c > 0.f && c < 150.f)) return;
    g_temp.store(c, std::memory_order_relaxed);
    g_temp_ns.store(now_ns(), std::memory_order_relaxed);
}

int level() { return g_level_pub.load(std::memory_order_relaxed); }
int look() {
    std::lock_guard lk(g_mtx);
    evaluate_locked(now_ns());
    return g_level;
}

uint32_t pool_threads() { return cap_threads(); }

Slot::Slot() {
    const int64_t t = now_ns();
    std::unique_lock lk(g_mtx);
    for (;;) {
        evaluate_locked(now_ns());
        if (g_active < slots_for(g_level, cap_threads())) break;
        g_cv.wait_for(lk, std::chrono::nanoseconds(kEvalNs));
    }
    ++g_active;
    lk.unlock();
    t0_ = now_ns();
    g_wait_ns.fetch_add(static_cast<uint64_t>(t0_ - t), std::memory_order_relaxed);
}

Slot::~Slot() {
    int rest = 0;
    {
        std::lock_guard lk(g_mtx);
        const int64_t now = now_ns();
        evaluate_locked(now);
        g_unrested_ns += now - t0_;
        if (g_unrested_ns >= kRestAfterNs) {
            g_unrested_ns = 0;
            rest = table().rest_ms[g_level];
        }
    }
    if (rest > 0) {
        // The slot is held while resting: that is the pause between batches.
        std::this_thread::sleep_for(std::chrono::milliseconds(rest));
        g_rest_ns.fetch_add(static_cast<uint64_t>(rest) * 1'000'000ull, std::memory_order_relaxed);
    }
    {
        std::lock_guard lk(g_mtx);
        --g_active;
    }
    g_jobs.fetch_add(1, std::memory_order_relaxed);
    g_cv.notify_one();
}

void log_summary(const char* what) {
    std::lock_guard lk(g_mtx);
    const uint32_t cap = cap_threads();
    char tb[16] = "?", hb[16] = "?";
    if (!std::isnan(g_seen_temp)) std::snprintf(tb, sizeof(tb), "%.0f C", static_cast<double>(g_seen_temp));
    if (!std::isnan(g_seen_headroom)) std::snprintf(hb, sizeof(hb), "%.2f", static_cast<double>(g_seen_headroom));
    MLR_LOGI(kTag, "Compile governor after %s (%s): %llu jobs, %u compile threads at most; now level %d (CPU %s, "
             "headroom %s), hottest level %d; threads waited %.1f s for a slot, rested %.1f s in all", what,
             table().name, static_cast<unsigned long long>(g_jobs.load()), cap, g_level, tb, hb, g_max_level,
             static_cast<double>(g_wait_ns.load()) * 1e-9, static_cast<double>(g_rest_ns.load()) * 1e-9);
}

}  // namespace machlator::gfx::metal::compile_gov
