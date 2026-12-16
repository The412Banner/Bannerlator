#include "cpu_profiler.hpp"

#include <cxxabi.h>
#include <dirent.h>
#include <dlfcn.h>
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "../core/logger.hpp"

namespace machlator::game::cpu_profiler {

namespace {

constexpr const char* kTag = "MLR_PROF";

constexpr int64_t kSampleNs = 4'000'000;  // of a thread's CPU time; the kernel looks at its tick, 4 ms on Android
constexpr int kMaxFrames = 32;
constexpr uint32_t kRing = 1u << 13;      // samples; emptied every kDrainMs
constexpr int kDrainMs = 200;
constexpr int kThreadsShown = 6;
constexpr int kFunctionsShown = 14;
constexpr size_t kLineChars = 1600;       // the logger cuts a line at 2047

struct Sample {
    std::atomic<uint64_t> seq{0};  // index + 1 once written
    int32_t tid = 0;
    uint32_t weight = 0;  // timer periods it stands for (the kernel merges expirations it could not deliver)
    int32_t n = 0;
    uintptr_t frame[kMaxFrames];
};

Sample* g_ring = nullptr;
std::atomic<uint64_t> g_head{0};
std::atomic<uint64_t> g_lost{0};
uintptr_t g_mask = ~uintptr_t{0};
std::atomic<bool> g_manual{false};

// Reads this process's memory at `at` without a crash when it is not mapped. Safe in a signal handler.
bool read_two(uintptr_t at, uintptr_t out[2]) {
    iovec to{out, 2 * sizeof(uintptr_t)};
    iovec from{reinterpret_cast<void*>(at), 2 * sizeof(uintptr_t)};
    return syscall(SYS_process_vm_readv, getpid(), &to, 1, &from, 1, 0) == static_cast<long>(2 * sizeof(uintptr_t));
}

void on_sample(int, siginfo_t* info, void* context) {
    const int saved = errno;
    const uint64_t i = g_head.fetch_add(1, std::memory_order_relaxed);
    Sample& s = g_ring[i % kRing];
    s.seq.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    s.tid = static_cast<int32_t>(syscall(SYS_gettid));
    s.weight = 1u + static_cast<uint32_t>(std::max(0, info ? info->si_overrun : 0));
    const auto* uc = static_cast<const ucontext_t*>(context);
    int n = 0;
#if defined(__aarch64__)
    s.frame[n++] = static_cast<uintptr_t>(uc->uc_mcontext.pc) & g_mask;
    s.frame[n++] = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]) & g_mask;
    uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
    const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
#else  // x86-64, PC tests only
    s.frame[n++] = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RIP]);
    s.frame[n++] = 0;
    uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RBP]);
    const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext.gregs[REG_RSP]);
#endif
    while (n < kMaxFrames && fp >= sp && fp < sp + 16ULL * 1024 * 1024 && (fp & 7) == 0) {
        uintptr_t rec[2];
        if (!read_two(fp, rec)) break;
        const uintptr_t ret = rec[1] & g_mask;
        if (ret == 0) break;
        s.frame[n++] = ret;
        if (rec[0] <= fp) break;
        fp = rec[0];
    }
    s.n = n;
    s.seq.store(i + 1, std::memory_order_release);
    errno = saved;
}

// --- Addresses -> functions (the profiler's thread only, but for add_image) --------------------------------------------

struct HostModule {
    std::string name;
    uintptr_t base = 0;
    struct Range {
        uintptr_t from, to;
    };
    std::vector<Range> code;
    const uint8_t* table = nullptr;  // .eh_frame_hdr's search table: (function, FDE), both int32 from `hdr`
    const uint8_t* hdr = nullptr;
    uint32_t entries = 0;
};

std::mutex g_mtx;  // images, the tables below and the accounts
std::vector<std::unique_ptr<Image>> g_images;
std::vector<HostModule> g_modules;

int add_module(dl_phdr_info* info, size_t, void*) {
    HostModule m;
    const char* path = info->dlpi_name ? info->dlpi_name : "";
    const char* slash = std::strrchr(path, '/');
    m.name = slash ? slash + 1 : path;
    if (m.name.empty()) m.name = "main";
    m.base = info->dlpi_addr;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        const uintptr_t at = info->dlpi_addr + ph.p_vaddr;
        if (ph.p_type == PT_LOAD && (ph.p_flags & PF_X)) m.code.push_back({at, at + ph.p_memsz});
        if (ph.p_type == PT_GNU_EH_FRAME && ph.p_memsz >= 12) {
            const auto* h = reinterpret_cast<const uint8_t*>(at);
            // version 1, count udata4 (0x03), table of sdata4 relative to the header (0x3b): what every linker writes.
            if (h[0] != 1 || h[2] != 0x03 || h[3] != 0x3b) continue;
            const size_t ptr_size = (h[1] & 0x0f) == 0x0c || (h[1] & 0x0f) == 0x04 ? 8 : 4;
            uint32_t count;
            std::memcpy(&count, h + 4 + ptr_size, 4);
            if (8 + ptr_size + uint64_t{count} * 8 > ph.p_memsz) continue;
            m.hdr = h;
            m.table = h + 8 + ptr_size;
            m.entries = count;
        }
    }
    if (!m.code.empty()) g_modules.push_back(std::move(m));
    return 0;
}

// What a sampled address belongs to: the start of its function, or of its module when the function is not known.
struct Place {
    uintptr_t start = 0;  // 0: code made at run time
    const Image* image = nullptr;
    int module = -1;
};

bool find_place(uintptr_t a, Place& out) {
    for (const auto& img : g_images) {
        if (a < img->base || a - img->base >= img->span) continue;
        const auto off = static_cast<uint32_t>(a - img->base);
        auto it = std::upper_bound(img->starts.begin(), img->starts.end(), off);
        out = {it == img->starts.begin() ? img->base : img->base + *std::prev(it), img.get(), -1};
        return true;
    }
    for (size_t k = 0; k < g_modules.size(); ++k) {
        const HostModule& m = g_modules[k];
        for (const HostModule::Range& r : m.code) {
            if (a < r.from || a >= r.to) continue;
            uintptr_t start = r.from;
            uint32_t lo = 0, hi = m.entries;
            while (lo < hi) {  // the last entry that begins at or before a
                const uint32_t mid = (lo + hi) / 2;
                int32_t rel;
                std::memcpy(&rel, m.table + 8ull * mid, 4);
                const uintptr_t at = reinterpret_cast<uintptr_t>(m.hdr) + static_cast<intptr_t>(rel);
                if (at <= a) {
                    start = at;
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            out = {start, nullptr, static_cast<int>(k)};
            return true;
        }
    }
    return false;
}

std::unordered_map<uintptr_t, Place> g_places;  // sampled address -> function

const Place& place_of(uintptr_t a) {
    auto it = g_places.find(a);
    if (it != g_places.end()) return it->second;
    Place p;
    if (!find_place(a, p)) {
        // A library loaded since the last look? Looked up at most once a second: run-time code ends here every time.
        static int64_t s_next = 0;
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        if (ts.tv_sec >= s_next) {
            s_next = ts.tv_sec + 1;
            g_modules.clear();
            dl_iterate_phdr(&add_module, nullptr);
            std::erase_if(g_places, [](const auto& e) { return e.second.module >= 0 || e.second.start == 0; });
            find_place(a, p);
        }
    }
    if (g_places.size() > 200'000) g_places.clear();
    return g_places.emplace(a, p).first->second;
}

std::string pretty(const char* symbol, bool macho) {
    if (macho && symbol[0] == '_') ++symbol;
    int status = -1;
    char* d = abi::__cxa_demangle(symbol, nullptr, nullptr, &status);
    std::string s = status == 0 && d ? d : symbol;
    std::free(d);
    if (const size_t args = s.find('('); args != std::string::npos && args > 0 && s[0] != '-' && s[0] != '+') s.resize(args);
    if (s.size() > 90) s = s.substr(0, 87) + "...";
    return s;
}

std::string name_of(uintptr_t start) {
    if (start == 0) return "code made at run time";
    char off[32];
    const Place p = place_of(start);
    if (p.image) {
        const auto o = static_cast<uint32_t>(start - p.image->base);
        std::snprintf(off, sizeof(off), "+0x%x", o);
        auto it = std::lower_bound(p.image->names.begin(), p.image->names.end(), o,
                                   [](const auto& e, uint32_t v) { return e.first < v; });
        std::string s = p.image->name + off;
        if (it != p.image->names.end() && it->first == o) s += " " + pretty(it->second.c_str(), true);
        return s;
    }
    if (p.module < 0) return "code made at run time";
    const HostModule& m = g_modules[static_cast<size_t>(p.module)];
    std::snprintf(off, sizeof(off), "+0x%zx", static_cast<size_t>(start - m.base));
    Dl_info di{};
    if (dladdr(reinterpret_cast<const void*>(start), &di) && di.dli_sname &&
        reinterpret_cast<uintptr_t>(di.dli_saddr) == start) {
        return m.name + " " + pretty(di.dli_sname, false);
    }
    return m.name + off;
}

// --- Accounts ----------------------------------------------------------------------------------------------------------

struct Account {
    uint64_t own = 0, with_callees = 0;
    std::unordered_map<uintptr_t, uint32_t> callers;  // of the samples with time of its own
};
struct ThreadAccount {
    uint64_t total = 0;
    std::unordered_map<uintptr_t, Account> fn;
};
std::map<int32_t, ThreadAccount> g_threads;
uint64_t g_tail = 0;

void account(const Sample& s) {
    ThreadAccount& t = g_threads[s.tid];
    t.total += s.weight;
    uintptr_t fns[kMaxFrames];
    int n = 0;
    for (int i = 0; i < s.n; ++i) {
        uintptr_t a = s.frame[i];
        if (a == 0) continue;
        // A return address may be the first one of the next function (a call that never returns): look at the call.
        const uintptr_t f = place_of(i == 0 ? a : a - 4).start;
        if (i == 1 && s.n > 2) {
            // The link register: the caller of a function that has not saved it. In any other it is the address after
            // that function's last call (its own function), or the same as the first saved one.
            if (f == fns[0] || place_of(s.frame[2] - 4).start == f) continue;
        }
        fns[n++] = f;
    }
    if (n == 0) return;
    Account& leaf = t.fn[fns[0]];
    leaf.own += s.weight;
    if (n > 1) leaf.callers[fns[1]] += s.weight;
    for (int i = 0; i < n; ++i) {
        if (std::find(fns, fns + i, fns[i]) != fns + i) continue;  // recursion counts once
        t.fn[fns[i]].with_callees += s.weight;
    }
}

void drain() {
    std::lock_guard lk(g_mtx);
    const uint64_t head = g_head.load(std::memory_order_acquire);
    if (head - g_tail > kRing) {
        g_lost.fetch_add(head - g_tail - kRing, std::memory_order_relaxed);
        g_tail = head - kRing;
    }
    for (; g_tail < head; ++g_tail) {
        Sample& src = g_ring[g_tail % kRing];
        Sample s;
        if (src.seq.load(std::memory_order_acquire) != g_tail + 1) {
            // Still being written (its thread was preempted in the handler): the newest few are left for the next time.
            if (head - g_tail < 64) break;
            g_lost.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        s.tid = src.tid;
        s.weight = src.weight;
        s.n = std::clamp(src.n, 0, kMaxFrames);
        std::memcpy(s.frame, src.frame, sizeof(uintptr_t) * static_cast<size_t>(s.n));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (src.seq.load(std::memory_order_relaxed) != g_tail + 1) {  // overwritten meanwhile
            g_lost.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        account(s);
    }
}

// --- Threads and their timers -------------------------------------------------------------------------------------------

std::string comm_of(int32_t tid) {
    char path[48], name[32] = {};
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", tid);
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    const ssize_t n = ::read(fd, name, sizeof(name) - 1);
    ::close(fd);
    if (n > 0 && name[n - 1] == '\n') name[n - 1] = 0;
    return name;
}

// ART's own threads run no code of the game, and its collector is best left alone (see dump_all_thread_stacks).
bool is_art_thread(const std::string& n) {
    for (const char* p : {"HeapTaskDaemon", "Finalizer", "ReferenceQueueD", "Jit thread pool", "Signal Catcher",
                          "Profile Saver", "Runtime worker", "ADB-JDWP", "perfetto"}) {
        if (n.rfind(p, 0) == 0) return true;
    }
    return false;
}

struct ThreadTimer {
    int kernel_id = -1;
    std::string name;
};
std::unordered_map<int32_t, ThreadTimer> g_timers;  // the profiler's thread; names also under g_mtx
int g_signal = 0;
uint32_t g_refused = 0;

void watch_threads() {
    const auto self = static_cast<int32_t>(syscall(SYS_gettid));
    std::vector<int32_t> now;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] >= '0' && e->d_name[0] <= '9') now.push_back(std::atoi(e->d_name));
        }
        closedir(d);
    }
    std::sort(now.begin(), now.end());
    for (auto it = g_timers.begin(); it != g_timers.end();) {
        if (std::binary_search(now.begin(), now.end(), it->first)) {
            ++it;
            continue;
        }
        if (it->second.kernel_id >= 0) syscall(SYS_timer_delete, it->second.kernel_id);
        it = g_timers.erase(it);
    }
    for (const int32_t tid : now) {
        auto found = g_timers.find(tid);
        const std::string name = comm_of(tid);
        if (found != g_timers.end()) {
            if (!name.empty()) found->second.name = name;  // games name their threads after making them
            continue;
        }
        ThreadTimer t;
        t.name = name;
        if (tid != self && !name.empty() && !is_art_thread(name)) {
            sigevent ev{};
            ev.sigev_notify = SIGEV_THREAD_ID;
            ev.sigev_signo = g_signal;
#if defined(__BIONIC__)
            ev.sigev_notify_thread_id = tid;
#else
            ev._sigev_un._tid = tid;
#endif
            // The CPU clock of a thread (kernel: MAKE_THREAD_CPUCLOCK(tid, CPUCLOCK_SCHED)).
            const auto clock = static_cast<clockid_t>((~static_cast<uint32_t>(tid) << 3) | 6u);
            int id = -1;
            if (syscall(SYS_timer_create, clock, &ev, &id) == 0) {
                itimerspec every{};
                every.it_interval.tv_nsec = kSampleNs;
                every.it_value.tv_nsec = kSampleNs;
                if (syscall(SYS_timer_settime, id, 0, &every, nullptr) == 0) {
                    t.kernel_id = id;
                } else {
                    syscall(SYS_timer_delete, id);
                }
            }
            if (t.kernel_id < 0 && g_refused++ == 0) {
                MLR_LOGW(kTag, "CPU profiler: no timer for thread %d '%s' (errno %d)", tid, name.c_str(), errno);
            }
        }
        g_timers.emplace(tid, std::move(t));
    }
}

void profiler_main() {
    pthread_setname_np(pthread_self(), "mlr-cpu-profile");
    auto now = [] { return std::chrono::steady_clock::now(); };
    auto window = now(), look = now() - std::chrono::seconds(1);
    for (;;) {
        if (now() - look >= std::chrono::seconds(1)) {
            look = now();
            std::lock_guard lk(g_mtx);
            watch_threads();
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(kDrainMs));
        drain();
        if (g_manual.load(std::memory_order_relaxed)) continue;
        const double s = std::chrono::duration<double>(now() - window).count();
        if (s < 10.0) continue;
        window = now();
        for (const std::string& line : report(s)) MLR_LOGI(kTag, "%s", line.c_str());
    }
}

}  // namespace

void add_image(Image img) {
    std::lock_guard lk(g_mtx);
    std::erase_if(g_images, [&](const auto& i) { return i->base == img.base; });
    g_images.push_back(std::make_unique<Image>(std::move(img)));
    g_places.clear();
}

void set_manual_reports(bool on) { g_manual.store(on, std::memory_order_relaxed); }

std::vector<std::string> report(double seconds) {
    std::vector<std::string> out;
    drain();
    std::lock_guard lk(g_mtx);
    std::vector<std::pair<uint64_t, int32_t>> busiest;
    uint64_t all = 0;
    for (const auto& [tid, t] : g_threads) {
        busiest.emplace_back(t.total, tid);
        all += t.total;
    }
    std::sort(busiest.rbegin(), busiest.rend());
    const uint64_t lost = g_lost.exchange(0, std::memory_order_relaxed);
    char b[256];
    auto seconds_of = [](uint64_t samples) { return static_cast<double>(samples) * kSampleNs * 1e-9; };
    std::snprintf(b, sizeof(b), "CPU profile %.1fs: %.1f s of CPU time sampled over %zu threads%s", seconds, seconds_of(all),
                  g_threads.size(), lost ? (", " + std::to_string(lost) + " samples lost").c_str() : "");
    out.emplace_back(b);
    for (size_t k = 0; k < busiest.size() && k < kThreadsShown; ++k) {
        const auto [total, tid] = busiest[k];
        if (k > 0 && total * 50 < all) break;  // under 2 % of everything
        const ThreadAccount& t = g_threads[tid];
        auto it = g_timers.find(tid);
        std::string name = it != g_timers.end() ? it->second.name : std::string("ended");
        std::snprintf(b, sizeof(b), "CPU profile %.1fs, %s (tid %d), %.0f%% of a core", seconds, name.c_str(), tid,
                      100.0 * seconds_of(total) / std::max(0.1, seconds));
        const std::string head = b;
        using Entry = std::pair<uint64_t, uintptr_t>;
        std::vector<Entry> own, inclusive;
        for (const auto& [start, a] : t.fn) {
            if (a.own) own.emplace_back(a.own, start);
            // The functions everything runs under (the thread's start, the main loop) say nothing.
            if (a.with_callees * 100 < total * 93) inclusive.emplace_back(a.with_callees, start);
        }
        std::sort(own.rbegin(), own.rend());
        std::sort(inclusive.rbegin(), inclusive.rend());
        auto list = [&](const std::vector<Entry>& v, bool with_caller) {
            std::string s;
            for (size_t i = 0; i < v.size() && i < kFunctionsShown; ++i) {
                const double pct = 100.0 * static_cast<double>(v[i].first) / static_cast<double>(total);
                if (pct < 0.5 || s.size() > kLineChars) break;
                std::snprintf(b, sizeof(b), "%s%.1f%% ", i ? "; " : "", pct);
                s += b + name_of(v[i].second);
                if (!with_caller) continue;
                const auto& callers = t.fn.at(v[i].second).callers;
                uint32_t best = 0;
                uintptr_t who = 0;
                for (const auto& [c, n] : callers) {
                    if (n > best) best = n, who = c;
                }
                if (best * 2 > v[i].first) s += " (from " + name_of(who) + ")";
            }
            return s;
        };
        out.push_back(head + " | time of its own: " + list(own, true));
        out.push_back(head + " | with what it calls: " + list(inclusive, false));
    }
    g_threads.clear();
    return out;
}

bool start(int signal, uintptr_t va_mask) {
    if (g_ring) return true;
    g_ring = new Sample[kRing];
    g_mask = va_mask;
    g_signal = signal;
    {
        std::lock_guard lk(g_mtx);
        dl_iterate_phdr(&add_module, nullptr);
    }
    struct sigaction sa{};
    sa.sa_sigaction = &on_sample;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&sa.sa_mask);
    if (sigaction(signal, &sa, nullptr) != 0) {
        MLR_LOGW(kTag, "CPU profiler off: sigaction(%d) failed (errno %d)", signal, errno);
        return false;
    }
    std::thread(profiler_main).detach();
    MLR_LOGW(kTag, "CPU profiler on (launcher Debug): every thread is sampled once per %.0f ms of its own CPU time, \"CPU "
             "profile\" lines every 10 s; it costs a few percent of the CPU", static_cast<double>(kSampleNs) * 1e-6);
    return true;
}

}  // namespace machlator::game::cpu_profiler
