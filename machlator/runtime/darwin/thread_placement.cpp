#include "thread_placement.hpp"

#include "thread_policy.hpp"
#include "../core/device_info.hpp"
#include "../core/logger.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace machlator::darwin::placement {
namespace {

constexpr const char* kTag = "MLR_THR";
constexpr int kScanEveryTicks = 5;       // the thread list: the game starts and ends threads, and names them late
constexpr uint64_t kPlayingFrames = 5;   // frames in a second that mean "the game is running", not loading
constexpr float kHotHeadroom = 0.95f;    // 1.0 = the phone throttles
constexpr float kHotLimited = 0.90f;     // under a frame limit: from where the thermal guard sets one

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_running{false};  // mlr-place runs
std::atomic<int> g_main_tid{0};
std::atomic<float (*)()> g_headroom{nullptr};
std::atomic<int64_t> g_tick_ns{16'666'667};

// Written by the frame path, read once a second.
std::atomic<uint64_t> g_frames{0}, g_gpu_total_ns{0};
std::atomic<int64_t> g_last_present_ns{0}, g_paced_ns{0};
std::atomic<int> g_present_tid{0};
constexpr int kCommitSlots = 16;
std::atomic<int> g_commit_tids[kCommitSlots];
thread_local bool t_commit_noted = false;
struct CompileSlot {
    std::atomic<int> tid{0};
    std::atomic<int64_t> ns{0};          // in the driver's compiler, in all
    std::atomic<bool> compiler{false};   // written by mlr-place
};
constexpr int kCompileSlots = 16;
CompileSlot g_compilers[kCompileSlots];
thread_local CompileSlot* t_compiler = nullptr;
std::atomic<bool> g_compile_rest{false};  // written by mlr-place: the phone is hot

// Written by mlr-place, read by everyone.
std::atomic<int> g_frame_tids[kMaxFrameThreads];
std::atomic<bool> g_boosting{false};
std::atomic<int> g_boost_level{0};
std::atomic<bool> g_clamp_ok{false};  // sched_setattr may be called in this process (probe_clock_floor)
std::atomic<int64_t> g_target_ns{0};
std::vector<int> g_app_tids;  // sorted; written once in start()
std::atomic<bool> g_app_tids_ready{false};

std::mutex g_mtx;
std::condition_variable g_cv;
bool g_poked = false;                  // g_mtx
std::vector<std::string> g_prefixes;   // g_mtx

// ---- Kernel ----------------------------------------------------------------------------------------------------------
CoreMask get_cores(int tid) {
    cpu_set_t s;
    CPU_ZERO(&s);
    if (sched_getaffinity(tid, sizeof(s), &s) != 0) return 0;
    CoreMask m = 0;
    for (int c = 0; c < 64; ++c) {
        if (CPU_ISSET(c, &s)) m |= CoreMask{1} << c;
    }
    return m;
}

bool set_cores(int tid, CoreMask m) {
    cpu_set_t s;
    CPU_ZERO(&s);
    for (int c = 0; c < 64; ++c) {
        if ((m >> c) & 1) CPU_SET(c, &s);
    }
    return sched_setaffinity(tid, sizeof(s), &s) == 0;
}

// sched_setattr (include/uapi/linux/sched/types.h): utilisation clamping. A minimum of 1024 makes the governor run the
// thread's core as if the thread kept it fully busy. No privilege is needed for the app's own threads.
struct SchedAttr {
    uint32_t size, policy;
    uint64_t flags;
    int32_t nice;
    uint32_t priority;
    uint64_t runtime, deadline, period;
    uint32_t util_min, util_max;
};
static_assert(sizeof(SchedAttr) == 56);
constexpr uint64_t kKeepPolicy = 0x08, kKeepParams = 0x10, kClampMin = 0x20;
#ifndef SYS_sched_setattr
#define SYS_sched_setattr 274  // arm64
#endif

int set_clock_floor(int tid, int level) {  // 0 or an errno
    SchedAttr a{};
    a.size = sizeof(a);
    a.flags = kKeepPolicy | kKeepParams | kClampMin;
    a.util_min = static_cast<uint32_t>(level);
    return syscall(SYS_sched_setattr, tid, &a, 0) == 0 ? 0 : errno;
}

// An Android version whose seccomp list for apps lacks the call kills the caller with SIGSYS instead of answering, so
// the first call is made by a child process that does nothing else. 0 = allowed, an errno, or -1 = the filter.
int probe_clock_floor() {
    sigset_t block, old;
    sigemptyset(&block);
    sigaddset(&block, SIGSYS);  // blocked: the kernel ends the child without running the crash handler in it
    pthread_sigmask(SIG_BLOCK, &block, &old);
    const pid_t pid = fork();
    if (pid == 0) _exit(set_clock_floor(0, 0));
    const int fork_err = errno;
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    if (pid < 0) return fork_err;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR) return errno;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int64_t thread_cpu_ns(int tid) {
    // MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED), as in perf_hint.cpp.
    timespec ts{};
    if (clock_gettime(static_cast<clockid_t>((~static_cast<uint32_t>(tid) << 3) | 6u), &ts) != 0) return -1;
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

int64_t mono_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

std::vector<int> list_threads() {
    std::vector<int> out;
    if (DIR* d = opendir("/proc/self/task")) {
        while (const dirent* e = readdir(d)) {
            if (e->d_name[0] >= '0' && e->d_name[0] <= '9') out.push_back(std::atoi(e->d_name));
        }
        closedir(d);
    }
    return out;
}

std::string thread_name(int tid) {
    char path[48], b[32] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    const ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    std::string s(b, n > 0 ? static_cast<size_t>(n) : 0);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) s.pop_back();
    return s;
}

std::string cores_text(CoreMask m) {
    std::string s;
    for (int c = 0; c < 64; ++c) {
        if (!((m >> c) & 1)) continue;
        int e = c;
        while (e + 1 < 64 && ((m >> (e + 1)) & 1)) ++e;
        if (!s.empty()) s += ",";
        s += std::to_string(c);
        if (e > c) s += "-" + std::to_string(e);
        c = e;
    }
    return s.empty() ? "none" : s;
}

// ---- mlr-place -------------------------------------------------------------------------------------------------------
class Placer {
public:
    explicit Placer(int clamp) : clamp_(clamp) {}

    void run() {
        pthread_setname_np(pthread_self(), "mlr-place");
        const int self = gettid();
        device::set_cpu_mask_reference(self);  // this thread is never bound: its cores are the process's cores
        g_running.store(true, std::memory_order_release);
        g_clamp_ok.store(clamp_ == 0, std::memory_order_release);
        MLR_LOGI(kTag, "Thread placement: on | cores %s of classes %s | clock floor for frame threads (uclamp): %s",
                 cores_text(get_cores(0)).c_str(), cpu_classes_text(),
                 clamp_ == 0 ? "available" : clamp_ < 0 ? "not allowed for apps on this Android" : std::strerror(clamp_));
        last_ns_ = mono_ns();
        for (;;) {
            bool poked = false;
            {
                std::unique_lock lk(g_mtx);
                g_cv.wait_for(lk, std::chrono::seconds(1), [] { return g_poked; });
                poked = std::exchange(g_poked, false);
            }
            step(poked);
        }
    }

private:
    struct Seen {
        std::string name;
        int64_t cpu_ns = 0;
        Role role = Role::kFree;
        int floor = 0;      // the clock floor we gave it
        CoreMask compile = 0;  // the cores we gave it as a thread that compiles
        uint32_t pass = 0;  // the last scan that saw it
    };

    void step(bool poked) {
        const int64_t now = mono_ns();
        if (poked) {  // the player changed the cores: every thread carries the new mask now
            if (playing_) scan(now);
            return;
        }
        const uint64_t frames = g_frames.load(std::memory_order_relaxed);
        const uint64_t drawn = frames - last_frames_;
        last_frames_ = frames;
        const bool was = playing_;
        // Two seconds of frames before anything is bound: a logo between two loads is no reason.
        steady_ = drawn >= kPlayingFrames ? steady_ + 1 : 0;
        playing_ = steady_ >= 2 || (was && steady_ >= 1);
        if (!playing_) {
            if (was) {
                // Loading: background work is what the player waits for, so it gets every core back.
                boost_.pause();
                apply_floor();
                g_compile_rest.store(false, std::memory_order_relaxed);
                scan(now);
            }
            last_ns_ = now;
            rebase_frame_clocks();
            return;
        }
        if (judge_compilers(now, was) || !was || ++since_scan_ >= kScanEveryTicks) {
            since_scan_ = 0;
            scan(now);
        }
        judge(drawn, now);
        last_ns_ = now;
    }

    // Which threads of the game do nothing but compile, and whether that has to spare the phone. True = it changed.
    bool judge_compilers(int64_t now, bool was_playing) {
        const double span = static_cast<double>(now - last_ns_);
        bool changed = false;
        for (int i = 0; i < kCompileSlots; ++i) {
            CompileSlot& s = g_compilers[i];
            if (!s.tid.load(std::memory_order_acquire)) continue;
            const int64_t ns = s.ns.load(std::memory_order_relaxed);
            const double share = was_playing && span > 0.0 ? static_cast<double>(ns - compile_ns_[i]) / span : 0.0;
            compile_ns_[i] = ns;
            const bool before = compile_judge_[i].compiler;
            if (compile_judge_[i].tick(share) == before) continue;
            s.compiler.store(!before, std::memory_order_release);
            changed = true;
        }
        const bool sparing = heat_.sparing;
        const bool limited = g_paced_ns.load(std::memory_order_relaxed) > 0;
        const auto headroom = g_headroom.load(std::memory_order_relaxed);
        heat_.tick(limited, headroom ? headroom() : NAN);
        g_compile_rest.store(heat_.resting, std::memory_order_relaxed);
        return changed || (sparing != heat_.sparing && compilers() > 0);
    }
    static int compilers() {
        int n = 0;
        for (const CompileSlot& s : g_compilers) n += s.compiler.load(std::memory_order_relaxed);
        return n;
    }

    // Which threads are which, and their cores.
    void scan(int64_t now) {
        std::vector<std::string> prefixes;
        {
            std::lock_guard lk(g_mtx);
            prefixes = g_prefixes;
        }
        const int self = gettid();
        const int main_tid = g_main_tid.load(std::memory_order_relaxed);
        const int present_tid = g_present_tid.load(std::memory_order_relaxed);
        const double span = scanned_ns_ ? static_cast<double>(now - scanned_ns_) : 0.0;
        scanned_ns_ = now;
        ++pass_;
        std::vector<ThreadInfo> threads;
        for (int tid : list_threads()) {
            if (tid == self) continue;
            const int64_t cpu = thread_cpu_ns(tid);
            if (cpu < 0) continue;
            auto [it, fresh] = seen_.try_emplace(tid);
            Seen& s = it->second;
            if (cpu < s.cpu_ns) s = Seen{}, fresh = true;  // the number belongs to a new thread now
            s.name = thread_name(tid);  // again each time: threads are named after they start
            ThreadInfo t;
            t.tid = tid;
            t.name = s.name;
            t.share = !fresh && span > 0.0 ? static_cast<double>(cpu - s.cpu_ns) / span : 0.0;
            t.main = tid == main_tid;
            t.presents = tid == present_tid;
            t.app = is_app_thread(tid);
            t.before = s.role;
            t.compiles = is_compile_thread(tid);
            t.frame_name = s.name.rfind("GameThread", 0) == 0;
            for (const std::string& p : prefixes) t.frame_name |= s.name.rfind(p, 0) == 0;
            for (const auto& c : g_commit_tids) t.commits |= c.load(std::memory_order_relaxed) == tid;
            errno = 0;
            const int nice = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
            t.low_class = errno == 0 && nice >= 4 && s.name.rfind("mlr-", 0) != 0;  // QoS utility / background
            s.cpu_ns = cpu;
            s.pass = pass_;
            threads.push_back(std::move(t));
        }
        for (auto it = seen_.begin(); it != seen_.end();) it = it->second.pass == pass_ ? std::next(it) : seen_.erase(it);
        for (auto& c : g_commit_tids) {  // a slot of an ended thread is free again
            int tid = c.load(std::memory_order_relaxed);
            if (tid && !seen_.count(tid)) c.compare_exchange_strong(tid, 0, std::memory_order_relaxed);
        }
        for (int i = 0; i < kCompileSlots; ++i) {
            CompileSlot& c = g_compilers[i];
            int tid = c.tid.load(std::memory_order_relaxed);
            if (!tid || seen_.count(tid) || thread_cpu_ns(tid) >= 0) continue;  // one that just started lives
            c.compiler.store(false, std::memory_order_relaxed);
            c.ns.store(0, std::memory_order_relaxed);
            compile_judge_[i] = {};
            compile_ns_[i] = 0;
            c.tid.compare_exchange_strong(tid, 0, std::memory_order_release);
        }

        std::vector<Role> roles = assign_roles(threads);
        int busy_frame = 0;
        for (size_t i = 0; i < threads.size(); ++i) {
            const double least = threads[i].before == Role::kFrame ? kFrameStayShare : kFrameShare;
            if (roles[i] == Role::kFrame && threads[i].share >= least) ++busy_frame;
        }
        const CoreMask allowed = get_cores(0);
        const Masks masks = playing_ ? pick_masks(core_classes(), allowed, busy_frame) : Masks{masks_.frame & allowed};
        remember(masks);
        const CoreMask compile = playing_ ? game_compile_cores(core_classes(), allowed, masks.frame, heat_.sparing) : 0;
        // New frame threads are named to the others before they are bound: what they create from now on resets itself.
        int n = 0;
        for (size_t i = 0; i < threads.size(); ++i) {
            if (roles[i] == Role::kFrame) g_frame_tids[n++].store(threads[i].tid, std::memory_order_release);
        }
        while (n < static_cast<int>(kMaxFrameThreads)) g_frame_tids[n++].store(0, std::memory_order_release);

        int moved = 0, refused = 0, err = 0;
        std::string text[4];
        std::map<std::string, int> groups[4];
        for (size_t i = 0; i < threads.size(); ++i) {
            const ThreadInfo& t = threads[i];
            Seen& s = seen_[t.tid];
            const Role role = roles[i];
            CoreMask want = role == Role::kFrame        ? masks.frame
                            : role == Role::kHelper     ? masks.helper
                            : role == Role::kBackground ? (t.compiles ? compile : masks.background)
                                                        : 0;
            if (want == 0) want = allowed;
            const CoreMask cur = get_cores(t.tid);
            // A mask that is neither the process's nor one of ours is a choice of someone else (the shader compile
            // threads): left alone. A free thread with one of ours inherited it.
            if (cur != 0 && cur != want && (cur == allowed || ours(cur) || cur == s.compile)) {
                if (set_cores(t.tid, want)) {
                    ++moved;
                } else if (errno != ESRCH) {
                    ++refused;
                    err = errno;
                }
            }
            s.compile = role == Role::kBackground && t.compiles ? want : 0;
            if (role != Role::kFrame && (s.floor != 0 || (s.role == Role::kFree && cur != allowed && ours(cur)))) {
                if (clamp_ == 0) set_clock_floor(t.tid, 0);
                s.floor = 0;
            }
            s.role = role;
            if (role == Role::kFrame) {
                char b[64];
                std::snprintf(b, sizeof(b), "%s%s(%d) %.0f%%%s", text[1].empty() ? "" : ", ", t.name.c_str(), t.tid,
                              t.share * 100.0, t.main ? " main" : t.presents ? " presents" : "");
                text[1] += b;
            } else if (role != Role::kFree) {
                ++groups[static_cast<int>(role)][std::string(name_stem(t.name))];
            }
        }
        apply_floor();
        log_scan(threads, roles, masks, allowed, text[1], groups, moved, refused, err);
        log_compilers(threads, compile ? compile : allowed);
    }

    void log_compilers(const std::vector<ThreadInfo>& threads, CoreMask on) {
        std::string names;
        for (const ThreadInfo& t : threads) {
            if (t.compiles) names += (names.empty() ? "" : ", ") + t.name + "(" + std::to_string(t.tid) + ")";
        }
        const std::string key = names.empty() ? names : names + cores_text(on) + (heat_.sparing ? "s" : "");
        if (key == compilers_logged_) return;
        compilers_logged_ = key;
        if (++compiler_logs_ > 40) return;
        if (names.empty()) {
            MLR_LOGI(kTag, "The game's own threads that compile pipelines all the time: none any more");
            return;
        }
        MLR_LOGI(kTag, "The game's own threads that compile pipelines all the time: %s | on cores %s, %s; no frame waits for "
                 "them, so ADPF is not told of them", names.c_str(), cores_text(on).c_str(),
                 !playing_        ? "no frames (loading)"
                 : heat_.sparing  ? "where they need the least energy (a frame limit holds)"
                                  : "beside the frame threads");
    }

    void log_scan(const std::vector<ThreadInfo>& threads, const std::vector<Role>& roles, const Masks& masks,
                  CoreMask allowed, const std::string& frame, std::map<std::string, int>* groups, int moved, int refused,
                  int err) {
        // Once when the frame threads, the cores or the state change; the counts alone are no news.
        std::string key = std::to_string(playing_) + cores_text(masks.frame) + cores_text(masks.background) +
                          cores_text(masks.helper) + cores_text(allowed);
        for (size_t i = 0; i < threads.size(); ++i) {
            if (roles[i] == Role::kFrame) key += "," + std::to_string(threads[i].tid);
        }
        if (key == logged_ && refused == 0) return;
        logged_ = key;
        if (++logs_ > 40 && logs_ % 32 != 0) return;
        auto names = [](const std::map<std::string, int>& g) {
            std::string s;
            int shown = 0;
            for (const auto& [name, count] : g) {
                if (++shown > 10) {
                    s += ", ...";
                    break;
                }
                s += (s.empty() ? "" : ", ") + (name.empty() ? std::string("?") : name);
                if (count > 1) s += " x" + std::to_string(count);
            }
            return s.empty() ? std::string("none") : s;
        };
        if (!playing_) {
            MLR_LOGI(kTag, "Thread placement: no frames (loading): background work on cores %s again, %d threads moved",
                     cores_text(allowed).c_str(), moved);
            return;
        }
        MLR_LOGI(kTag, "Thread placement: frame threads on cores %s: %s | app threads on %s: %s | background work on %s: "
                 "%s | everything else (job workers) on %s | %d of %zu threads moved%s%s (line #%u)",
                 masks.frame ? cores_text(masks.frame).c_str() : "any", frame.empty() ? "none found" : frame.c_str(),
                 masks.helper ? cores_text(masks.helper).c_str() : "any", names(groups[2]).c_str(),
                 masks.background ? cores_text(masks.background).c_str() : "any", names(groups[3]).c_str(),
                 cores_text(allowed).c_str(), moved, threads.size(), refused ? ", REFUSED for some: " : "",
                 refused ? std::strerror(err) : "", logs_);
    }

    bool ours(CoreMask m) const { return std::find(masks_seen_.begin(), masks_seen_.end(), m) != masks_seen_.end(); }
    void remember(const Masks& m) {
        for (CoreMask c : {m.frame, m.helper, m.background}) {
            if (c != 0 && !ours(c)) masks_seen_.push_back(c);
        }
        masks_ = m;
    }

    // One second of frames: does a higher clock help?
    void judge(uint64_t drawn, int64_t now) {
        const int64_t last_present = g_last_present_ns.load(std::memory_order_relaxed);
        const uint64_t gpu_total = g_gpu_total_ns.load(std::memory_order_relaxed);
        const int64_t span = last_present - judged_present_ns_;
        const uint64_t gpu = gpu_total - judged_gpu_ns_;
        const bool first = judged_present_ns_ == 0;
        judged_present_ns_ = last_present;
        judged_gpu_ns_ = gpu_total;
        double cpu = 0.0;
        std::string busiest;
        for (auto& slot : g_frame_tids) {
            const int tid = slot.load(std::memory_order_relaxed);
            if (!tid) continue;
            const int64_t v = thread_cpu_ns(tid);
            auto& last = frame_cpu_[tid];
            if (v >= 0 && last > 0 && v >= last) cpu = std::max(cpu, static_cast<double>(v - last));
            last = std::max<int64_t>(v, 0);
        }
        if (first || drawn == 0 || span <= 0) return;
        const int64_t paced = g_paced_ns.load(std::memory_order_relaxed);
        const int64_t target = std::max(paced, g_tick_ns.load(std::memory_order_relaxed));
        const double n = static_cast<double>(drawn) * 1e6;
        BoostInput in;
        in.period_ms = static_cast<double>(span) / n;
        in.target_ms = static_cast<double>(target) / 1e6;
        in.gpu_ms = static_cast<double>(gpu) / n;
        in.cpu_ms = cpu / n;
        const auto headroom = g_headroom.load(std::memory_order_relaxed);
        const float heat = headroom ? headroom() : NAN;
        in.hot = !std::isnan(heat) && heat >= (paced > 0 ? kHotLimited : kHotHeadroom);
        const BoostController::Event e = boost_.tick(in);
        g_target_ns.store(target, std::memory_order_relaxed);
        apply_floor();
        log_boost(e, in, heat);
        (void)now;
    }

    void log_boost(BoostController::Event e, const BoostInput& in, float heat) {
        using Event = BoostController::Event;
        if (e == Event::kNone) return;
        if (++boost_logs_ > 80 && boost_logs_ % 32 != 0) return;
        const char* what = e == Event::kTrial     ? "trying full clock for the frame threads"
                           : e == Event::kKept    ? "KEPT, the frames got shorter"
                           : e == Event::kNoGain  ? "no gain, given up for now"
                           : e == Event::kLowered ? "the game keeps its rate, one step down"
                           : e == Event::kRaised  ? "missed frames again, full clock"
                           : e == Event::kHot     ? "off, the phone is hot"
                           : e == Event::kNewTarget ? "off, the frame limit changed"
                                                  : "off, not needed";
        char more[96] = "";
        if (e == Event::kKept || e == Event::kNoGain) {
            std::snprintf(more, sizeof(more), " (a frame took %.1f ms before, %.1f ms with it)", boost_.before_ms(),
                          boost_.after_ms());
        }
        MLR_LOGI(kTag, "Frame clock: %s%s | level %d of %d%s | this second: a frame every %.1f ms, target %.1f ms, GPU "
                 "%.1f ms, busiest frame thread %.1f ms of CPU, thermal headroom %.2f (line #%u)", what, more,
                 boost_.level(), BoostController::kFull, clamp_ == 0 ? "" : ", through ADPF only", in.period_ms,
                 in.target_ms, in.gpu_ms, in.cpu_ms, static_cast<double>(heat), boost_logs_);
    }

    // The controller's level on the frame threads that do not have it yet.
    void apply_floor() {
        g_boosting.store(boost_.active(), std::memory_order_relaxed);
        g_boost_level.store(boost_.level(), std::memory_order_relaxed);
        if (clamp_ != 0) return;
        const int level = boost_.level();
        for (auto& slot : g_frame_tids) {
            const int tid = slot.load(std::memory_order_relaxed);
            auto it = tid ? seen_.find(tid) : seen_.end();
            if (it == seen_.end() || it->second.floor == level) continue;
            const int err = set_clock_floor(tid, level);
            if (err == 0) {
                it->second.floor = level;
            } else if (err != ESRCH) {
                MLR_LOGW(kTag, "Frame clock: sched_setattr('%s' %d, level %d) failed: %s; ADPF only from now on",
                         it->second.name.c_str(), tid, level, std::strerror(err));
                clamp_ = err;
                return;
            }
        }
    }

    void rebase_frame_clocks() {
        frame_cpu_.clear();
        judged_present_ns_ = 0;
    }

    int clamp_;  // probe_clock_floor: 0 = the clock floor works
    bool playing_ = false;
    int steady_ = 0, since_scan_ = 0;
    uint64_t last_frames_ = 0;
    int64_t last_ns_ = 0, scanned_ns_ = 0;
    uint32_t pass_ = 0, logs_ = 0, boost_logs_ = 0;
    std::string logged_;
    std::unordered_map<int, Seen> seen_;
    std::unordered_map<int, int64_t> frame_cpu_;
    Masks masks_;
    std::vector<CoreMask> masks_seen_;
    BoostController boost_;
    HeatJudge heat_;
    CompileJudge compile_judge_[kCompileSlots];
    int64_t compile_ns_[kCompileSlots] = {};
    std::string compilers_logged_;
    uint32_t compiler_logs_ = 0;
    int64_t judged_present_ns_ = 0;
    uint64_t judged_gpu_ns_ = 0;
};

}  // namespace

void set_enabled(bool on) { g_enabled.store(on, std::memory_order_relaxed); }

void start() {
    static std::atomic<bool> s_started{false};
    if (s_started.exchange(true)) return;
    if (!g_enabled.load(std::memory_order_relaxed)) {
        MLR_LOGI(kTag, "Thread placement: OFF (launcher Debug switch): the system places the game's threads, as before "
                 "0.3.72");
        return;
    }
    const int self = gettid();
    g_main_tid.store(self, std::memory_order_relaxed);
    for (int tid : list_threads()) {
        if (tid != self && thread_name(tid).rfind("mlr-", 0) != 0) g_app_tids.push_back(tid);
    }
    std::sort(g_app_tids.begin(), g_app_tids.end());
    g_app_tids_ready.store(true, std::memory_order_release);
    const int clamp = probe_clock_floor();  // here: nothing of the game's or the GPU driver's runs yet
    std::thread([clamp] {
        static Placer placer(clamp);
        placer.run();
    }).detach();
}

void set_thermal_source(float (*headroom)()) { g_headroom.store(headroom, std::memory_order_relaxed); }

void add_frame_prefix(const char* prefix) {
    if (!prefix || !*prefix) return;
    std::lock_guard lk(g_mtx);
    const std::string p = std::string(prefix).substr(0, 15);  // what the kernel keeps of a name
    if (std::find(g_prefixes.begin(), g_prefixes.end(), p) == g_prefixes.end()) g_prefixes.push_back(p);
}

void set_frame_tick_ns(int64_t ns) {
    if (ns < 2'000'000 || ns > 200'000'000) return;
    constexpr int64_t k60 = 17'000'000;  // a 60 Hz tick and a little
    g_tick_ns.store(ns * std::max<int64_t>(1, k60 / ns), std::memory_order_relaxed);
}

void note_commit() noexcept {
    if (t_commit_noted) return;
    t_commit_noted = true;
    const int tid = gettid();
    for (auto& slot : g_commit_tids) {
        int cur = slot.load(std::memory_order_relaxed);
        if (cur == tid) return;
        if (cur == 0 && slot.compare_exchange_strong(cur, tid, std::memory_order_relaxed)) return;
    }
}

void compiled(int64_t ns) noexcept {
    if (ns <= 0) return;
    if (!t_compiler) {
        const int tid = gettid();
        for (CompileSlot& s : g_compilers) {
            int cur = 0;
            if (!s.tid.compare_exchange_strong(cur, tid, std::memory_order_acq_rel)) continue;
            t_compiler = &s;
            break;
        }
        if (!t_compiler) return;
    }
    t_compiler->ns.fetch_add(ns, std::memory_order_relaxed);
    if (!g_compile_rest.load(std::memory_order_relaxed) || !t_compiler->compiler.load(std::memory_order_relaxed)) return;
    if (ns < 2'000'000) return;  // the cache had it: no heat
    std::this_thread::sleep_for(std::chrono::nanoseconds(std::min<int64_t>(ns / 2, 400'000'000)));
}

bool is_compile_thread(int tid) noexcept {
    for (const CompileSlot& s : g_compilers) {
        if (s.tid.load(std::memory_order_acquire) == tid) return s.compiler.load(std::memory_order_acquire);
    }
    return false;
}

void note_present(int64_t now_ns, uint64_t gpu_busy_total_ns, int64_t paced_period_ns) noexcept {
    g_present_tid.store(gettid(), std::memory_order_relaxed);
    g_gpu_total_ns.store(gpu_busy_total_ns, std::memory_order_relaxed);
    g_paced_ns.store(paced_period_ns, std::memory_order_relaxed);
    g_last_present_ns.store(now_ns, std::memory_order_relaxed);
    g_frames.fetch_add(1, std::memory_order_relaxed);
}

void cores_changed() noexcept {
    if (!g_running.load(std::memory_order_acquire)) return;
    {
        std::lock_guard lk(g_mtx);
        g_poked = true;
    }
    g_cv.notify_one();
}

bool boosting() noexcept { return g_boosting.load(std::memory_order_relaxed); }
int boost_level() noexcept { return g_boost_level.load(std::memory_order_relaxed); }
int64_t target_ns() noexcept { return g_target_ns.load(std::memory_order_relaxed); }

bool is_app_thread(int tid) noexcept {
    return g_app_tids_ready.load(std::memory_order_acquire) &&
           std::binary_search(g_app_tids.begin(), g_app_tids.end(), tid);
}

bool is_frame_thread(int tid) noexcept {
    for (const auto& slot : g_frame_tids) {
        if (slot.load(std::memory_order_acquire) == tid) return true;
    }
    return false;
}

void reset_new_thread() noexcept {
    if (!g_running.load(std::memory_order_acquire)) return;
    const CoreMask allowed = get_cores(device::cpu_mask_reference());
    if (allowed != 0 && get_cores(0) != allowed) set_cores(0, allowed);
    if (g_clamp_ok.load(std::memory_order_acquire) && g_boosting.load(std::memory_order_relaxed)) set_clock_floor(0, 0);
}

}  // namespace machlator::darwin::placement
