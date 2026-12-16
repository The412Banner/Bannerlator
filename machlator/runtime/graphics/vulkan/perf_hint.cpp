#include "perf_hint.hpp"

#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../core/logger.hpp"
#include "../../darwin/thread_placement.hpp"
#include "../../darwin/thread_policy.hpp"

namespace machlator::gfx::vk::perf_hint {
namespace {

constexpr const char* kTag = "MLR_ADPF";
constexpr int64_t kGapNs = 250'000'000;          // longer between presents: loading / background, start again
constexpr int64_t kRescanNs = 10'000'000'000;    // the game starts and ends threads: look at the thread list again
constexpr int64_t kLogNs = 10'000'000'000;
constexpr double kTargetScale = 0.9;             // legacy measure: the CPU part should end a little before the GPU's
constexpr int64_t kMinTargetNs = 4'000'000, kMaxTargetNs = 200'000'000;
constexpr int64_t kMinActualNs = 100'000;

// The measure (runtime audit V2). Until 0.1.224 the reported actual time was the frame period minus the runtime's
// pacing waits and the target 0.9 x the GPU time of a frame. GPU-bound (the open world), the period IS the GPU time,
// so actual > target on every frame: an eternal "late", and the system boosted the CPU clocks for nothing, spending
// thermal headroom the GPU needs. Now: actual = the CPU time the busiest hinted thread really used since the previous
// present (its thread CPU clock), target = the pacing period. The busiest thread, not the sum: the workers run in
// parallel, so the sum is several times the wall time a frame's CPU work takes, while the busiest thread's own run
// time is a lower bound of the frame's critical path that still grows when the clocks are lowered - it reaches the
// target only when a frame thread is busy for the whole frame period, which is when the CPU starts to limit the frame
// rate. Spin-waiting counts as CPU time (sched_yield loops), so a spinning thread can look busy; the log names the
// thread that was the busiest most often.
constexpr const char* kMeasureText = "busiest hinted thread's CPU time per frame vs the pacing period (V2)";
constexpr const char* kLegacyMeasureText = "LEGACY frame period minus pacing waits vs 0.9 x GPU time per frame";
std::atomic<bool> g_legacy_measure{false};
// A failed createSession is tried again (0.1.224): in 0.1.223 the first try came during start-up, when the game starts
// and ends threads all the time, failed once and switched ADPF off for the whole run, although the same device had
// given a session in 0.1.222. Attempt n waits n x kRetryNs after the one before.
constexpr int kMaxCreateAttempts = 6;
constexpr int64_t kRetryNs = 2'000'000'000;

// android/performance_hint.h (libandroid): API 33 unless noted.
using GetManagerFn = void* (*)();
using CreateSessionFn = void* (*)(void*, const int32_t*, size_t, int64_t);
using UpdateTargetFn = int (*)(void*, int64_t);
using ReportFn = int (*)(void*, int64_t);
using CloseFn = void (*)(void*);
using RateFn = int64_t (*)(void*);
using SetThreadsFn = int (*)(void*, const int32_t*, size_t);  // API 34
using PreferEfficiencyFn = int (*)(void*, bool);              // API 35

struct Api {
    GetManagerFn get_manager = nullptr;
    CreateSessionFn create = nullptr;
    UpdateTargetFn update_target = nullptr;
    ReportFn report = nullptr;
    CloseFn close = nullptr;
    RateFn rate = nullptr;
    SetThreadsFn set_threads = nullptr;
    PreferEfficiencyFn prefer_efficiency = nullptr;
};

std::atomic<bool> g_on{false};
std::atomic<bool> g_efficient{false};
std::atomic<int64_t> g_wait_ns{0};

// on_present state: one caller at a time (the present statistics lock).
Api g_api;
bool g_failed = false;
int g_create_attempts = 0;  // failed createSession calls in a row
int64_t g_retry_ns = 0;     // no new createSession before this time
void* g_mgr = nullptr;
void* g_session = nullptr;
std::vector<int32_t> g_tids;
int64_t g_last_ns = 0, g_log_ns = 0;
uint64_t g_busy_last = 0;
double g_gpu_ema = 0.0;
double g_period_ema = 0.0;  // present-to-present period, 1/8 per frame
int64_t g_target_ns = 0;
struct Window {
    uint64_t frames = 0, report_errors = 0, target_updates = 0, paced_frames = 0, cpu_frames = 0, lost_threads = 0;
    uint64_t boosted = 0;
    int last_error = 0;
    double actual_sum = 0, actual_max = 0, gpu_sum = 0, wait_sum = 0, target_sum = 0, period_sum = 0;
    double cpu_max_sum = 0, cpu_max_max = 0, cpu_all_sum = 0;
    std::vector<std::pair<int32_t, uint32_t>> busiest;  // tid -> frames in which it was the busiest hinted thread
} g_win;

// CPU clocks of the hinted threads (on_present only). One clock_gettime per thread and frame (~12 system calls, a few
// us): /proc/self/task/<tid>/schedstat shows the same run time but costs an open, a read and a close each.
struct CpuProbe {
    int32_t tid = 0;
    clockid_t clock = 0;
    int64_t last_ns = 0;
    bool alive = false;
};
std::vector<CpuProbe> g_probes;

// The thread list is walked on a thread of its own (mlr-adpf-scan): /proc/self/task plus one comm file per thread
// (~75 threads, ~225 system calls) used to run on the present thread every 10 s. on_present only takes the result.
std::mutex g_scan_mtx;
std::condition_variable g_scan_cv;
std::vector<int32_t> g_scan_tids;              // g_scan_mtx
uint32_t g_scan_workers = 0, g_scan_game = 0;  // g_scan_mtx
uint32_t g_scan_busy = 0;                      // g_scan_mtx: busy threads found by CPU time (scan_threads)
bool g_scan_now = false;                       // g_scan_mtx: scan without waiting for the next 10 s
std::atomic<bool> g_scan_ready{false};         // a result is waiting for on_present
std::atomic<bool> g_scan_live{false};          // a session exists: the scanner scans
std::atomic<int32_t> g_commit_tid{0};          // the committing thread (on_present's caller), part of every list
bool g_scanner_started = false;                // on_present only

std::string thread_comm(int tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    std::string name;
    if (FILE* f = std::fopen(path, "re")) {
        char b[64] = {};
        if (std::fgets(b, sizeof(b), f)) name = b;
        std::fclose(f);
    }
    while (!name.empty() && (name.back() == '\n' || name.back() == ' ')) name.pop_back();
    return name;
}

bool tid_alive(int32_t tid) {
    char path[48];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d", static_cast<int>(tid));
    return access(path, F_OK) == 0;
}

// Name prefixes an engine module added (add_frame_thread_prefix): written at start, before the scanner runs; a slot
// is published by g_extra_prefix_n only after its text is complete.
constexpr uint32_t kMaxExtraPrefixes = 8;
char g_extra_prefix[kMaxExtraPrefixes][16] = {};
std::atomic<uint32_t> g_extra_prefix_n{0};

// REDengine's job workers (redDispatcher1-7): an engine's name, not one game's, so every REDengine game gets it.
constexpr const char* kRedEngineWorker = "redDispatcher";

bool has_extra_prefix(const std::string& name) {
    const uint32_t n = std::min(g_extra_prefix_n.load(std::memory_order_acquire), kMaxExtraPrefixes);
    for (uint32_t i = 0; i < n; ++i) {
        if (name.rfind(g_extra_prefix[i], 0) == 0) return true;
    }
    return false;
}

// The CPU clock of one thread of this process: MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED) of the kernel's
// include/linux/posix-timers.h - ~tid in the upper bits, 4 = per thread, 2 = CPUCLOCK_SCHED (run time in ns, the first
// field of /proc/<tid>/schedstat). The kernel lets a process read the clocks of its own threads (posix-cpu-timers.c,
// lookup_task: same thread group); a thread that has ended answers EINVAL.
clockid_t thread_cpu_clock(int32_t tid) {
    return static_cast<clockid_t>((~static_cast<uint32_t>(tid) << 3) | 6u);
}

bool read_cpu_ns(clockid_t clock, int64_t* out) {
    timespec ts{};
    if (clock_gettime(clock, &ts) != 0) return false;
    *out = static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
    return true;
}

int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

// Busy threads the names do not cover (0.2.60). The names are those of the engines met so far; a game of another
// engine was hinted on its committing thread alone: Resident Evil Village, log machlator_20261209_161635, "300 frames on
// 1 threads" (Renderer::Delay, 3 ms a frame) while its JobThread(High) workers, ResourceManager and GameThread did the
// frame's CPU work and the cores stayed at their lowest clocks. Every rescan the scanner also reads the CPU clock of
// each other thread and adds the busiest ones: those that used at least kAutoShare of a core since the previous scan
// (half of it to stay in, so a thread near the line does not come and go every scan), kAutoMax at most. Left out:
// the runtime's own threads (mlr-*: compilers, audio, the allocator, logging are not frame work, and the committing
// thread is in the list anyway), ART's housekeeping threads, and threads of the game that only compile pipelines (Path
// of Exile's two were the "busiest" of every frame: 32.5 ms of a 33.3 ms target, and the clocks stayed high at 30 fps).
constexpr double kAutoShare = 0.10;
constexpr size_t kAutoMax = 8;
constexpr const char* kAutoSkip[] = {"mlr-", "binder:", "HwBinder", "Jit thread", "HeapTaskDaemon", "Signal Catcher",
                                     "FinalizerDaemon", "FinalizerWatchd", "ReferenceQueueD", "Profile Saver",
                                     "perfetto", "ADB-JDWP", "Thread-"};

struct AutoState {  // the scanner thread's only
    struct Seen {
        int32_t tid;
        int64_t cpu_ns;
    };
    std::vector<Seen> seen;          // CPU clock of every unnamed thread at the previous scan
    std::vector<int32_t> picked;     // the busy threads added at the previous scan
    int64_t at_ns = 0;
};

bool auto_skipped(const std::string& name) {
    for (const char* p : kAutoSkip) {
        if (name.rfind(p, 0) == 0) return true;
    }
    return false;
}

// The game's frame threads: redDispatcher* (REDengine) and those an engine module or profile named (counted in `workers`), its
// GameThread*s, the committing thread and, when `auto_state` is given (the scanner), the busiest of
// the other threads (counted in `busy`).
std::vector<int32_t> scan_threads(int32_t self, uint32_t* workers, uint32_t* game_threads, AutoState* auto_state = nullptr,
                                  uint32_t* busy = nullptr) {
    std::vector<int32_t> out;
    *workers = *game_threads = 0;
    if (busy) *busy = 0;
    const int64_t now = mono_ns();
    std::vector<AutoState::Seen> seen;
    struct Cand {
        int32_t tid;
        double share;
    };
    std::vector<Cand> cand;
    const double span = auto_state && auto_state->at_ns ? static_cast<double>(now - auto_state->at_ns) : 0.0;
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(d)) {
            if (e->d_name[0] < '0' || e->d_name[0] > '9') continue;
            const int tid = std::atoi(e->d_name);
            // Android's and the launcher's own threads: the overlay's HWUI thread is called "RenderThread" as
            // Unreal's is, and was hinted as frame work whenever the touch controls were drawn.
            if (machlator::darwin::placement::is_app_thread(tid)) continue;
            const std::string n = thread_comm(tid);
            if (n.rfind(kRedEngineWorker, 0) == 0 || has_extra_prefix(n)) {
                ++*workers;
                out.push_back(tid);
            } else if (n.rfind("GameThread", 0) == 0) {
                ++*game_threads;
                out.push_back(tid);
            } else if (auto_state && tid != self && tid != getpid() && !n.empty() && !auto_skipped(n) &&
                       !machlator::darwin::placement::is_compile_thread(tid)) {
                // (getpid(): the app's main thread, Android's UI looper, not the game's.)
                int64_t cpu = 0;
                if (!read_cpu_ns(thread_cpu_clock(tid), &cpu)) continue;
                seen.push_back({tid, cpu});
                if (span <= 0.0) continue;
                for (const auto& s : auto_state->seen) {
                    if (s.tid != tid) continue;
                    const double share = static_cast<double>(cpu - s.cpu_ns) / span;
                    const bool was = std::find(auto_state->picked.begin(), auto_state->picked.end(), tid) !=
                                     auto_state->picked.end();
                    if (share >= (was ? kAutoShare / 2 : kAutoShare)) cand.push_back({tid, share});
                    break;
                }
            }
        }
        closedir(d);
    }
    if (auto_state) {
        std::sort(cand.begin(), cand.end(), [](const Cand& a, const Cand& b) { return a.share > b.share; });
        if (cand.size() > kAutoMax) cand.resize(kAutoMax);
        auto_state->picked.clear();
        for (const Cand& c : cand) {
            out.push_back(c.tid);
            auto_state->picked.push_back(c.tid);
        }
        if (busy) *busy = static_cast<uint32_t>(cand.size());
        auto_state->seen.swap(seen);
        auto_state->at_ns = now;
    }
    if (self > 0 && std::find(out.begin(), out.end(), self) == out.end()) out.push_back(self);
    std::sort(out.begin(), out.end());
    return out;
}

// One line naming the busy threads the scanner added, when that set changes.
void log_busy_threads(const std::vector<int32_t>& picked) {
    static std::vector<int32_t> s_last;
    std::vector<int32_t> sorted = picked;
    std::sort(sorted.begin(), sorted.end());
    if (sorted == s_last) return;
    s_last = sorted;
    std::string txt;
    for (int32_t t : picked) {
        if (!txt.empty()) txt += ", ";
        txt += thread_comm(t) + "(" + std::to_string(t) + ")";
    }
    MLR_LOGI(kTag, "ADPF: busy threads outside the named ones (>= %.0f%% of a core since the last scan, %zu at most): %s",
             kAutoShare * 100.0, kAutoMax, txt.empty() ? "none" : txt.c_str());
}

// Probes for g_tids, each starting from its clock's value now.
void rebuild_probes() {
    g_probes.clear();
    g_probes.reserve(g_tids.size());
    for (int32_t tid : g_tids) {
        CpuProbe p;
        p.tid = tid;
        p.clock = thread_cpu_clock(tid);
        p.alive = read_cpu_ns(p.clock, &p.last_ns);
        g_probes.push_back(p);
    }
}

// After a gap (loading, background): the next frame counts from now.
void rebase_probes() {
    for (CpuProbe& p : g_probes) {
        if (p.alive) p.alive = read_cpu_ns(p.clock, &p.last_ns);
    }
}

struct CpuSample {
    int64_t max_ns = 0, sum_ns = 0;
    int32_t max_tid = 0;
    bool valid = false;  // at least one hinted thread was read
    bool lost = false;   // a hinted thread has ended
};

// The CPU time each hinted thread used since the previous call.
CpuSample sample_probes() {
    CpuSample s;
    for (CpuProbe& p : g_probes) {
        if (!p.alive) continue;
        int64_t v = 0;
        if (!read_cpu_ns(p.clock, &v)) {
            p.alive = false;
            s.lost = true;
            continue;
        }
        const int64_t d = std::max<int64_t>(0, v - p.last_ns);
        p.last_ns = v;
        s.sum_ns += d;
        if (!s.valid || d > s.max_ns) {
            s.max_ns = d;
            s.max_tid = p.tid;
        }
        s.valid = true;
    }
    return s;
}

void request_scan() {
    {
        std::lock_guard lk(g_scan_mtx);
        g_scan_now = true;
    }
    g_scan_cv.notify_one();
}

void scanner_main() {
    pthread_setname_np(pthread_self(), "mlr-adpf-scan");
    // Background work, not frame work: the thread is started from the committing thread and inherits its nice (-4 or
    // -2 for a game thread) and, under the big-core affinity experiment, its binding; both are dropped here. Raising
    // one's own nice is always allowed.
    if (setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 0) != 0) {
        MLR_LOGW(kTag, "ADPF: thread list scanner keeps its inherited priority (setpriority: errno %d %s)", errno,
                 std::strerror(errno));
    }
    machlator::darwin::reset_inherited_affinity();
    AutoState busy_state;
    std::unique_lock lk(g_scan_mtx);
    // A first pass at once only reads the clocks (busy threads need two readings), the second comes kFirstRescanNs
    // later, then every kRescanNs.
    constexpr int64_t kFirstRescanNs = 2'000'000'000;
    int scans = 0;
    for (;;) {
        if (scans > 0) {
            g_scan_cv.wait_for(lk, std::chrono::nanoseconds(scans == 1 ? kFirstRescanNs : kRescanNs),
                               [] { return g_scan_now; });
        }
        g_scan_now = false;
        if (!g_scan_live.load(std::memory_order_relaxed)) {
            if (scans == 0) g_scan_cv.wait_for(lk, std::chrono::nanoseconds(kRescanNs), [] { return g_scan_now; });
            continue;
        }
        ++scans;
        const int32_t self = g_commit_tid.load(std::memory_order_relaxed);
        lk.unlock();
        uint32_t workers = 0, game_threads = 0, busy = 0;
        std::vector<int32_t> tids = scan_threads(self, &workers, &game_threads, &busy_state, &busy);
        if (scans > 1) log_busy_threads(busy_state.picked);
        lk.lock();
        g_scan_tids.swap(tids);
        g_scan_workers = workers;
        g_scan_game = game_threads;
        g_scan_busy = busy;
        g_scan_ready.store(true, std::memory_order_release);
    }
}

void start_scanner() {
    if (g_scanner_started) return;
    g_scanner_started = true;
    std::thread(scanner_main).detach();
    MLR_LOGI(kTag, "ADPF: the hinted thread list is rescanned every %.0f s on thread mlr-adpf-scan (not on the present "
             "thread)", static_cast<double>(kRescanNs) / 1e9);
}

bool load_api() {
    void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        MLR_LOGW(kTag, "ADPF (P1): dlopen(libandroid.so) failed: %s; no performance hint session", dlerror());
        return false;
    }
    auto sym = [lib](const char* n) { return dlsym(lib, n); };
    g_api.get_manager = reinterpret_cast<GetManagerFn>(sym("APerformanceHint_getManager"));
    g_api.create = reinterpret_cast<CreateSessionFn>(sym("APerformanceHint_createSession"));
    g_api.update_target = reinterpret_cast<UpdateTargetFn>(sym("APerformanceHint_updateTargetWorkDuration"));
    g_api.report = reinterpret_cast<ReportFn>(sym("APerformanceHint_reportActualWorkDuration"));
    g_api.close = reinterpret_cast<CloseFn>(sym("APerformanceHint_closeSession"));
    g_api.rate = reinterpret_cast<RateFn>(sym("APerformanceHint_getPreferredUpdateRateNanos"));
    g_api.set_threads = reinterpret_cast<SetThreadsFn>(sym("APerformanceHint_setThreads"));
    g_api.prefer_efficiency = reinterpret_cast<PreferEfficiencyFn>(sym("APerformanceHint_setPreferPowerEfficiency"));
    if (!g_api.get_manager || !g_api.create || !g_api.update_target || !g_api.report || !g_api.close) {
        MLR_LOGW(kTag, "ADPF (P1): libandroid has no APerformanceHint API (getManager %p createSession %p); no session",
                 reinterpret_cast<void*>(g_api.get_manager), reinterpret_cast<void*>(g_api.create));
        return false;
    }
    return true;
}

bool create_session(int64_t now, int64_t target) {
    if (!g_mgr) {
        if (!load_api()) {
            g_failed = true;  // no API on this system: trying again cannot help
            return false;
        }
        g_mgr = g_api.get_manager();
        if (!g_mgr) {
            MLR_LOGW(kTag, "ADPF (P1): APerformanceHint_getManager returned null; no session");
            g_failed = true;
            return false;
        }
    }
    uint32_t workers = 0, game_threads = 0;
    g_tids = scan_threads(static_cast<int32_t>(gettid()), &workers, &game_threads);
    errno = 0;  // the API does not promise to set errno: do not report an older call's value as its cause
    g_session = g_api.create(g_mgr, g_tids.data(), g_tids.size(), target);
    if (!g_session) {
        const int err = errno;
        // The service refuses the whole list when one thread is not the app's: a thread that ended between the scan
        // and the call counts as one. Find out which case this is before trying again.
        const size_t listed = g_tids.size();
        std::vector<int32_t> alive;
        for (int32_t t : g_tids) {
            if (tid_alive(t)) alive.push_back(t);
        }
        const size_t ended = listed - alive.size();
        std::vector<int32_t> refused;
        if (!alive.empty()) {
            if (ended > 0) g_session = g_api.create(g_mgr, alive.data(), alive.size(), target);
            if (!g_session) {
                // Each thread on its own (a failure path only, ~25 binder calls): which ones does the service refuse?
                std::vector<int32_t> accepted;
                for (int32_t t : alive) {
                    if (void* one = g_api.create(g_mgr, &t, 1, target)) {
                        g_api.close(one);
                        accepted.push_back(t);
                    } else {
                        refused.push_back(t);
                    }
                }
                if (!accepted.empty() && !refused.empty()) {
                    g_session = g_api.create(g_mgr, accepted.data(), accepted.size(), target);
                }
                alive.swap(accepted);
            }
        }
        std::string refused_txt;
        for (size_t i = 0; i < refused.size() && i < 8; ++i) {
            refused_txt += (i ? ", " : "") + std::to_string(refused[i]) + " '" + thread_comm(refused[i]) + "'";
        }
        if (g_session) {
            MLR_LOGW(kTag, "ADPF (P1): createSession refused the list of %zu threads (errno %d, may be stale); %zu had "
                     "ended, %zu refused on their own%s%s%s; the session runs on the other %zu", listed, err, ended,
                     refused.size(), refused.empty() ? "" : " (", refused_txt.c_str(), refused.empty() ? "" : ")",
                     alive.size());
            g_tids.swap(alive);
        } else {
            ++g_create_attempts;
            const bool last = g_create_attempts >= kMaxCreateAttempts;
            MLR_LOGW(kTag, "ADPF (P1): APerformanceHint_createSession(%zu threads, target %.1f ms) failed, attempt %d of "
                     "%d (errno %d %s, may be stale: the API does not promise errno) | %zu of the threads had ended, "
                     "%zu refused on their own%s%s%s | %s", listed, static_cast<double>(target) / 1e6,
                     g_create_attempts, kMaxCreateAttempts, err, err ? std::strerror(err) : "-", ended, refused.size(),
                     refused.empty() ? "" : " (", refused_txt.c_str(), refused.empty() ? "" : ")",
                     last ? "ADPF off for this run (switch it off and on again to retry)" : "trying again later");
            g_retry_ns = now + kRetryNs * g_create_attempts;
            if (last) g_failed = true;
            return false;
        }
    }
    g_create_attempts = 0;
    int eff = -1;
    const bool efficient = g_efficient.load(std::memory_order_relaxed);
    if (g_api.prefer_efficiency) eff = g_api.prefer_efficiency(g_session, efficient);
    const int64_t rate = g_api.rate ? g_api.rate(g_mgr) : -1;
    MLR_LOGI(kTag, "ADPF (P1): hint session on %zu threads (%u engine workers, %u GameThread, committing thread %d), "
             "target %.1f ms, preferred update rate %.1f ms, prefer power efficiency %s (%s)", g_tids.size(), workers,
             game_threads, static_cast<int>(gettid()), static_cast<double>(target) / 1e6,
             static_cast<double>(rate) / 1e6, efficient ? "on" : "off",
             !g_api.prefer_efficiency ? "API 35 call missing" : eff == 0 ? "ok" : "failed");
    g_target_ns = target;
    return true;
}

// The scanner's newest thread list (taken on the present thread, which owns the session): the session follows it.
void apply_scan(int64_t now) {
    std::vector<int32_t> tids;
    uint32_t workers = 0, game_threads = 0, busy = 0;
    {
        std::lock_guard lk(g_scan_mtx);
        tids.swap(g_scan_tids);
        workers = g_scan_workers;
        game_threads = g_scan_game;
        busy = g_scan_busy;
        g_scan_ready.store(false, std::memory_order_relaxed);
    }
    if (tids.empty() || tids == g_tids) return;
    if (g_api.set_threads) {
        const int r = g_api.set_threads(g_session, tids.data(), tids.size());
        if (r != 0) {
            MLR_LOGW(kTag, "ADPF (P1): APerformanceHint_setThreads(%zu threads) failed: %d; keeping %zu threads",
                     tids.size(), r, g_tids.size());
            return;
        }
    } else {
        g_api.close(g_session);
        g_session = g_api.create(g_mgr, tids.data(), tids.size(), g_target_ns);
        if (!g_session) {
            // on_present creates it again through create_session (with its retries and thread checks).
            MLR_LOGW(kTag, "ADPF (P1): re-creating the hint session for %zu threads failed; trying again later",
                     tids.size());
            g_retry_ns = now + kRetryNs;
            return;
        }
    }
    MLR_LOGI(kTag, "ADPF (P1): session threads %zu -> %zu (%u engine workers, %u GameThread, %u busy by "
             "CPU time)", g_tids.size(), tids.size(), workers, game_threads, busy);
    g_tids.swap(tids);
    rebuild_probes();
}

void note_busiest(int32_t tid) {
    for (auto& e : g_win.busiest) {
        if (e.first == tid) {
            ++e.second;
            return;
        }
    }
    g_win.busiest.emplace_back(tid, 1u);
}

void log_window(int64_t now) {
    const double secs = static_cast<double>(now - g_log_ns) / 1e9;
    g_log_ns = now;
    if (g_win.frames == 0) return;
    const double n = static_cast<double>(g_win.frames);
    const float headroom = thermal_headroom();
    char hb[24] = "n/a";
    if (!std::isnan(headroom)) std::snprintf(hb, sizeof(hb), "%.2f", headroom);
    // The hinted threads' CPU time (both measures sample it, so an A/B pair of logs can be compared on it).
    char cpu[256] = "no thread CPU clock read";
    if (g_win.cpu_frames > 0) {
        const double cn = static_cast<double>(g_win.cpu_frames);
        const auto top = std::max_element(g_win.busiest.begin(), g_win.busiest.end(),
                                          [](const auto& a, const auto& b) { return a.second < b.second; });
        std::string top_name = top != g_win.busiest.end() ? thread_comm(top->first) : std::string();
        std::snprintf(cpu, sizeof(cpu), "busiest hinted thread's CPU time per frame avg %.1f max %.1f ms, all %zu "
                      "together avg %.1f ms; busiest most often '%s'(%d) in %.0f%% of frames%s",
                      g_win.cpu_max_sum / cn, g_win.cpu_max_max, g_probes.size(), g_win.cpu_all_sum / cn,
                      top_name.empty() ? "?" : top_name.c_str(), top != g_win.busiest.end() ? top->first : 0,
                      top != g_win.busiest.end() ? 100.0 * top->second / cn : 0.0,
                      g_win.lost_threads ? " (a hinted thread ended: list rescanned)" : "");
    }
    if (g_legacy_measure.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "ADPF %.1fs (P1, LEGACY measure): %llu frames on %zu threads | GPU per frame avg %.1f ms, target "
                 "avg %.1f ms (%llu updates) | reported CPU part avg %.1f max %.1f ms (frame period minus pacing waits "
                 "avg %.1f ms) | %s | report errors %llu (last %d) | thermal headroom %s", secs,
                 static_cast<unsigned long long>(g_win.frames), g_tids.size(), g_win.gpu_sum / n, g_win.target_sum / n,
                 static_cast<unsigned long long>(g_win.target_updates), g_win.actual_sum / n, g_win.actual_max,
                 g_win.wait_sum / n, cpu, static_cast<unsigned long long>(g_win.report_errors), g_win.last_error, hb);
    } else {
        MLR_LOGI(kTag, "ADPF %.1fs (V2): %llu frames on %zu threads | target = pacing period avg %.1f ms (%s; %llu "
                 "updates), frame period avg %.1f ms | reported = %s; reported avg %.1f max %.1f ms, %llu frames as late "
                 "(frame clock raised) | GPU per frame avg %.1f ms, pacing waits avg %.1f ms | report errors %llu (last "
                 "%d) | thermal headroom %s", secs,
                 static_cast<unsigned long long>(g_win.frames), g_tids.size(), g_win.target_sum / n,
                 g_win.paced_frames * 2 > g_win.frames ? "the runtime's frame rate limit" : "measured present period",
                 static_cast<unsigned long long>(g_win.target_updates), g_win.period_sum / n, cpu,
                 g_win.actual_sum / n, g_win.actual_max, static_cast<unsigned long long>(g_win.boosted), g_win.gpu_sum / n,
                 g_win.wait_sum / n, static_cast<unsigned long long>(g_win.report_errors), g_win.last_error, hb);
    }
    g_win = Window{};
}

}  // namespace

void configure(bool on, bool power_efficient) {
    const bool prev_on = g_on.load(std::memory_order_relaxed);
    const bool prev_eff = g_efficient.exchange(power_efficient, std::memory_order_relaxed);
    g_on.store(on, std::memory_order_relaxed);
    static std::atomic<bool> s_first{true};
    const bool first = s_first.exchange(false, std::memory_order_relaxed);
    if (!first && prev_on == on && (!on || prev_eff == power_efficient)) return;
    MLR_LOGI(kTag, "ADPF (P1): %s%s", on ? "on" : "off", on && power_efficient ? ", prefer power efficiency" : "");
}

void note_wait(int64_t ns) {
    if (ns > 0 && g_on.load(std::memory_order_relaxed)) g_wait_ns.fetch_add(ns, std::memory_order_relaxed);
}

void add_frame_thread_prefix(const char* prefix) {
    if (!prefix || !*prefix) return;
    static std::mutex s_mtx;
    std::lock_guard lk(s_mtx);
    const uint32_t n = g_extra_prefix_n.load(std::memory_order_relaxed);
    for (uint32_t i = 0; i < n; ++i) {
        if (std::strncmp(g_extra_prefix[i], prefix, sizeof(g_extra_prefix[i]) - 1) == 0) return;
    }
    if (n >= kMaxExtraPrefixes) {
        MLR_LOGW(kTag, "ADPF: frame thread prefix '%s' ignored (%u prefixes already)", prefix, kMaxExtraPrefixes);
        return;
    }
    std::snprintf(g_extra_prefix[n], sizeof(g_extra_prefix[n]), "%s", prefix);  // comm holds 15 characters
    g_extra_prefix_n.store(n + 1, std::memory_order_release);
    machlator::darwin::placement::add_frame_prefix(g_extra_prefix[n]);
    MLR_LOGI(kTag, "ADPF: threads named '%s*' count as frame threads of the hint session", g_extra_prefix[n]);
}

void set_legacy_measure(bool legacy) {
    g_legacy_measure.store(legacy, std::memory_order_relaxed);
    MLR_LOGI(kTag, "ADPF: measure %s", legacy ? kLegacyMeasureText : kMeasureText);
}

void on_present(int64_t now_ns, uint64_t gpu_busy_total_ns, int64_t paced_period_ns) {
    // The setting changes while the game runs (configure from the UI thread); the session is only touched here.
    static bool s_applied_efficient = false;
    static bool s_state_logged = false;
    const bool legacy = g_legacy_measure.load(std::memory_order_relaxed);
    if (!s_state_logged) {
        // The launcher hands the setting over before the log file is open, so configure()'s own line is lost.
        s_state_logged = true;
        const bool on = g_on.load(std::memory_order_relaxed);
        MLR_LOGI(kTag, "ADPF (P1): %s at the first present (launcher / in-game setting); measure: %s",
                 !on ? "off" : g_efficient.load(std::memory_order_relaxed) ? "on, prefer power efficiency" : "on",
                 legacy ? kLegacyMeasureText : kMeasureText);
    }
    if (!g_on.load(std::memory_order_relaxed)) {
        if (g_session) {
            if (now_ns - g_log_ns >= 1'000'000'000) log_window(now_ns);
            g_api.close(g_session);
            g_session = nullptr;
            MLR_LOGI(kTag, "ADPF (P1): hint session closed (switched off)");
        }
        g_scan_live.store(false, std::memory_order_relaxed);
        g_probes.clear();
        g_last_ns = 0;
        g_log_ns = 0;
        g_failed = false;  // switching it on again tries again
        g_create_attempts = 0;
        g_retry_ns = 0;
        g_win = Window{};
        return;
    }
    if (g_failed) return;
    const bool efficient = g_efficient.load(std::memory_order_relaxed);
    if (g_session && efficient != s_applied_efficient) {
        const int eff = g_api.prefer_efficiency ? g_api.prefer_efficiency(g_session, efficient) : -1;
        MLR_LOGI(kTag, "ADPF (P1): prefer power efficiency %s (%s)", efficient ? "on" : "off",
                 !g_api.prefer_efficiency ? "API 35 call missing" : eff == 0 ? "ok" : "failed");
    }
    s_applied_efficient = efficient;
    g_commit_tid.store(static_cast<int32_t>(gettid()), std::memory_order_relaxed);
    const int64_t wait = g_wait_ns.exchange(0, std::memory_order_relaxed);
    if (g_last_ns == 0 || now_ns - g_last_ns > kGapNs) {
        g_last_ns = now_ns;
        g_busy_last = gpu_busy_total_ns;
        if (g_log_ns == 0) g_log_ns = now_ns;
        rebase_probes();
        return;
    }
    const int64_t period = now_ns - g_last_ns;
    g_last_ns = now_ns;
    const int64_t gpu = static_cast<int64_t>(gpu_busy_total_ns - g_busy_last);
    g_busy_last = gpu_busy_total_ns;
    g_gpu_ema = g_gpu_ema > 0.0 ? g_gpu_ema + (static_cast<double>(gpu) - g_gpu_ema) / 8.0 : static_cast<double>(gpu);
    g_period_ema = g_period_ema > 0.0 ? g_period_ema + (static_cast<double>(period) - g_period_ema) / 8.0
                                      : static_cast<double>(period);
    // Since the previous present, per hinted thread (both measures sample it; only the new one reports it).
    const CpuSample cpu = sample_probes();
    if (cpu.lost) request_scan();
    int64_t actual = 0, target = 0;
    if (legacy) {
        actual = std::max<int64_t>(period - wait, kMinActualNs);
        target = std::clamp<int64_t>(static_cast<int64_t>(g_gpu_ema * kTargetScale), kMinTargetNs, kMaxTargetNs);
    } else {
        // The pacing period: the runtime's frame rate limit when one paces the frames (the caller passes it), else
        // the measured present period. GPU-bound, the latter is the GPU's frame time, and the CPU threads only have
        // to finish within it; CPU-bound, the busiest thread runs for about the whole period and the report sits at
        // the target, so ADPF adds no boost beyond what the governor's own load tracking gives.
        actual = std::max<int64_t>(cpu.max_ns, kMinActualNs);
        target = std::clamp<int64_t>(paced_period_ns > 0 ? paced_period_ns : std::llround(g_period_ema), kMinTargetNs,
                                     kMaxTargetNs);
        // Frames that miss the screen's tick although no thread is busy for a whole frame (0.3.72): the main thread,
        // its workers, the render thread and the GPU wait for one another in turn. With the measured period as the
        // target the report said "in time" and the clocks stayed low (Death Must Die: target 25-29 ms, reported
        // 11.6 ms, main thread at 1.9 GHz). While the thread placement raises the clock, the target is the tick and
        // the report is the time the frame took; the placement ends this again when it does not shorten the frames.
        // Under a frame limit a frame in time counts without the runtime's waits: with them a game that has its frames
        // ready after half the time was reported as just in time, and the system kept the clock where it was. Each step
        // the placement goes down takes the report nearer to the CPU time alone.
        if (machlator::darwin::placement::boosting() && machlator::darwin::placement::target_ns() > 0) {
            target = std::clamp<int64_t>(machlator::darwin::placement::target_ns(), kMinTargetNs, kMaxTargetNs);
            const bool held = paced_period_ns > 0 && period <= target + target / 32;
            const int64_t own = std::min(held ? period - std::min(wait, period) : period, 3 * target);  // one hitch is no slow game
            const int64_t level = machlator::darwin::placement::boost_level();
            if (own > actual) actual += (own - actual) * level / machlator::darwin::placement::BoostController::kFull;
            ++g_win.boosted;
        }
    }
    if (!g_session) {
        if (now_ns < g_retry_ns) return;
        if (!create_session(now_ns, target)) return;  // g_failed once there is no point in trying again
        rebuild_probes();
        g_scan_live.store(true, std::memory_order_relaxed);
        start_scanner();
        if (!legacy) return;  // the new probes have no CPU time of this frame yet
    } else if (g_scan_ready.load(std::memory_order_acquire)) {
        apply_scan(now_ns);
        if (!g_session) {
            g_scan_live.store(false, std::memory_order_relaxed);
            return;
        }
    }
    if (!legacy && !cpu.valid) return;  // no hinted thread could be read (all ended): nothing true to report
    // A measured period moves by itself: only a change of more than 10 % is a new target. A frame rate limit is exact,
    // and a step of its slider may be smaller than that (55 to 60 fps left the target at 18.2 ms up to 0.3.73).
    const int64_t steady = paced_period_ns > 0 ? 50 : 10;
    if (std::llabs(target - g_target_ns) * steady > g_target_ns) {
        if (g_api.update_target(g_session, target) == 0) {
            g_target_ns = target;
            ++g_win.target_updates;
        }
    }
    const int r = g_api.report(g_session, actual);
    if (r != 0) {
        ++g_win.report_errors;
        g_win.last_error = r;
    }
    ++g_win.frames;
    const double ams = static_cast<double>(actual) / 1e6;
    g_win.actual_sum += ams;
    g_win.actual_max = std::max(g_win.actual_max, ams);
    g_win.gpu_sum += static_cast<double>(gpu) / 1e6;
    g_win.wait_sum += static_cast<double>(wait) / 1e6;
    g_win.target_sum += static_cast<double>(g_target_ns) / 1e6;
    g_win.period_sum += static_cast<double>(period) / 1e6;
    if (paced_period_ns > 0) ++g_win.paced_frames;
    if (cpu.lost) ++g_win.lost_threads;
    if (cpu.valid) {
        ++g_win.cpu_frames;
        const double mx = static_cast<double>(cpu.max_ns) / 1e6;
        g_win.cpu_max_sum += mx;
        g_win.cpu_max_max = std::max(g_win.cpu_max_max, mx);
        g_win.cpu_all_sum += static_cast<double>(cpu.sum_ns) / 1e6;
        note_busiest(cpu.max_tid);
    }
    if (now_ns - g_log_ns >= kLogNs) log_window(now_ns);
}

float thermal_headroom() {
    using AcquireFn = void* (*)();
    using HeadroomFn = float (*)(void*, int);
    static std::mutex s_mtx;
    static bool s_init = false;
    static void* s_mgr = nullptr;
    static HeadroomFn s_fn = nullptr;
    static int64_t s_last_ns = 0;
    static float s_last = NAN;
    std::lock_guard lk(s_mtx);
    if (!s_init) {
        s_init = true;
        if (void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL)) {
            auto acq = reinterpret_cast<AcquireFn>(dlsym(lib, "AThermal_acquireManager"));
            s_fn = reinterpret_cast<HeadroomFn>(dlsym(lib, "AThermal_getThermalHeadroom"));
            if (acq && s_fn) s_mgr = acq();
        }
    }
    if (!s_mgr || !s_fn) return NAN;
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch()).count();
    if (s_last_ns != 0 && now - s_last_ns < 1'000'000'000) return s_last;
    s_last_ns = now;
    s_last = s_fn(s_mgr, 10);
    return s_last;
}

}  // namespace machlator::gfx::vk::perf_hint
