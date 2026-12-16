#include "darwin_crt.hpp"
#include "darwin_abi.hpp"
#include "darwin_libsystem_ext.hpp"
#include "darwin_tsd.hpp"
#include "guest_pthread.hpp"
#include "thread_policy.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <algorithm>
#include <atomic>
#include <string>
#include <string_view>
#include <mutex>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <cmath>
#include <csetjmp>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cinttypes>
#include <cstdlib>
#include <cwchar>
#include <cstring>
#include <ctime>
#include <dlfcn.h>
#include <fenv.h>
#include <fnmatch.h>
#include <iconv.h>
#include <ifaddrs.h>
#include <libgen.h>
#include <locale.h>
#include <net/if.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unwind.h>
#include <utime.h>
#include <wchar.h>

#include "../core/logger.hpp"
#include "../loader/tls_manager.hpp"
#include "../objc/objc_runtime.hpp"
#include "../vfs/net_vfs.hpp"

namespace machlator::darwin {

namespace {
struct ExitHandler {
    void (*func)(void*);
    void* arg;
};
// Never destroyed: a handler may register another one, and other threads may still call atexit while the process ends.
std::mutex& exit_handlers_mutex() {
    static auto* m = new std::mutex;
    return *m;
}
std::vector<ExitHandler>& exit_handlers() {
    static auto* v = new std::vector<ExitHandler>;
    return *v;
}
std::atomic<void (*)()> g_process_end_hook{nullptr};

// The words of a command line as sh splits them, for commands without expansions: blanks separate words, '...' keeps
// everything, "..." keeps everything but \" \\ \$ \`, a backslash outside quotes keeps the next character.
std::vector<std::string> shell_words(const char* cmd) {
    std::vector<std::string> out;
    std::string cur;
    bool in_word = false;
    for (const char* p = cmd; *p; ++p) {
        const char c = *p;
        if (c == ' ' || c == '\t' || c == '\n') {
            if (in_word) out.push_back(std::move(cur)), cur.clear(), in_word = false;
        } else if (c == '\'') {
            in_word = true;
            while (p[1] && p[1] != '\'') cur += *++p;
            if (p[1]) ++p;
        } else if (c == '"') {
            in_word = true;
            while (p[1] && p[1] != '"') {
                ++p;
                if (*p == '\\' && p[1] && std::strchr("\"\\$`", p[1])) ++p;
                cur += *p;
            }
            if (p[1]) ++p;
        } else if (c == '\\' && p[1]) {
            in_word = true;
            cur += *++p;
        } else {
            in_word = true;
            cur += c;
        }
    }
    if (in_word) out.push_back(std::move(cur));
    return out;
}
}  // namespace

int guest_cxa_atexit(void (*func)(void*), void* arg, void*) {
    if (!func) return -1;
    std::lock_guard lock(exit_handlers_mutex());
    exit_handlers().push_back({func, arg});
    return 0;
}

void forget_guest_exit_handlers() {
    std::lock_guard lock(exit_handlers_mutex());
    exit_handlers().clear();
}

void set_process_end_hook(void (*hook)()) { g_process_end_hook = hook; }

void run_process_end_hook() {
    static std::atomic<bool> ran{false};
    if (ran.exchange(true)) return;
    if (auto* hook = g_process_end_hook.load()) hook();
}

void guest_exit(int code) {
    // One handler at a time, without the lock: a handler may register another or call exit() itself (the rest then run).
    for (;;) {
        ExitHandler h{};
        {
            std::lock_guard lock(exit_handlers_mutex());
            if (exit_handlers().empty()) break;
            h = exit_handlers().back();
            exit_handlers().pop_back();
        }
        h.func(h.arg);
    }
    std::fflush(nullptr);
    run_process_end_hook();
    machlator::flush_log();
    ::_exit(code);
}

// Declarations of wrappers defined in other runtime/darwin/*.cpp translation units
void init_darwin_sys_context(loader::DyldRuntime* dyld, const std::string& exe_path);

extern "C" {
int* darwin___error();
FILE* darwin_fopen(const char*, const char*);
int darwin_open_mode(const char*, int, int);
int darwin_fcntl_arg(int, int, intptr_t);
int darwin_open(const char*, int, ...);
int darwin_close(int);
ssize_t darwin_read(int, void*, size_t);
ssize_t darwin_write(int, const void*, size_t);
ssize_t darwin_pread(int, void*, size_t, off_t);
ssize_t darwin_pwrite(int, const void*, size_t, off_t);
off_t darwin_lseek(int, off_t, int);
int darwin_stat(const char*, DarwinStat*);
int darwin_lstat(const char*, DarwinStat*);
int darwin_fstat(int, DarwinStat*);
int darwin_fstatat(int, const char*, DarwinStat*, int);
int darwin_access(const char*, int);
int darwin_mkdir(const char*, mode_t);
int darwin_unlink(const char*);
int darwin_rmdir(const char*);
int darwin_rename(const char*, const char*);
int darwin_chmod(const char*, mode_t);
int darwin_fchmodat(int, const char*, mode_t, int);
int darwin_fsync(int);
int darwin_ftruncate(int, off_t);
int darwin_truncate(const char*, off_t);
char* darwin_realpath(const char*, char*);
int darwin_fcntl(int, int, ...);
void* darwin_opendir(const char*);
DarwinDirent* darwin_readdir(void*);
int darwin_readdir_r(void*, DarwinDirent*, DarwinDirent**);
int darwin_closedir(void*);
int darwin_dirfd(void*);
int darwin_statvfs(const char*, DarwinStatvfs*);
const char* darwin_strerror(int);
int darwin_strerror_r(int, char*, size_t);

void* darwin_mmap(void*, size_t, int, int, int, off_t);
int darwin_munmap(void*, size_t);
int darwin_mprotect(void*, size_t, int);
int darwin_madvise(void*, size_t, int);
void darwin_memset_pattern16(void*, const void*, size_t);
void darwin_bzero(void*, size_t);

int darwin_pthread_mutexattr_init(DarwinPthreadMutexAttr*);
int darwin_pthread_mutexattr_destroy(DarwinPthreadMutexAttr*);
int darwin_pthread_mutexattr_settype(DarwinPthreadMutexAttr*, int);
int darwin_pthread_mutexattr_setprotocol(DarwinPthreadMutexAttr*, int);
int darwin_pthread_mutex_init(DarwinPthreadMutex*, const DarwinPthreadMutexAttr*);
int darwin_pthread_mutex_destroy(DarwinPthreadMutex*);
int darwin_pthread_mutex_lock(DarwinPthreadMutex*);
int darwin_pthread_mutex_trylock(DarwinPthreadMutex*);
int darwin_pthread_mutex_unlock(DarwinPthreadMutex*);
int darwin_pthread_condattr_init(DarwinPthreadCondAttr*);
int darwin_pthread_condattr_destroy(DarwinPthreadCondAttr*);
int darwin_pthread_cond_init(DarwinPthreadCond*, const DarwinPthreadCondAttr*);
int darwin_pthread_cond_destroy(DarwinPthreadCond*);
int darwin_pthread_cond_wait(DarwinPthreadCond*, DarwinPthreadMutex*);
int darwin_pthread_cond_timedwait(DarwinPthreadCond*, DarwinPthreadMutex*, const DarwinTimespec*);
int darwin_pthread_cond_timedwait_relative_np(DarwinPthreadCond*, DarwinPthreadMutex*, const DarwinTimespec*);
int darwin_pthread_cond_signal(DarwinPthreadCond*);
int darwin_pthread_cond_broadcast(DarwinPthreadCond*);
int darwin_pthread_rwlock_init(DarwinPthreadRwlock*, const void*);
int darwin_pthread_rwlock_destroy(DarwinPthreadRwlock*);
int darwin_pthread_rwlock_rdlock(DarwinPthreadRwlock*);
int darwin_pthread_rwlock_wrlock(DarwinPthreadRwlock*);
int darwin_pthread_rwlock_unlock(DarwinPthreadRwlock*);
int darwin_pthread_once(DarwinPthreadOnce*, void (*)());
int darwin_pthread_attr_init(DarwinPthreadAttr*);
int darwin_pthread_attr_destroy(DarwinPthreadAttr*);
int darwin_pthread_attr_setstacksize(DarwinPthreadAttr*, size_t);
int darwin_pthread_attr_setdetachstate(DarwinPthreadAttr*, int);
int darwin_pthread_attr_setinheritsched(DarwinPthreadAttr*, int);
int darwin_pthread_attr_getinheritsched(const DarwinPthreadAttr*, int*);
int darwin_pthread_attr_setscope(DarwinPthreadAttr*, int);
int darwin_pthread_attr_setschedpolicy(DarwinPthreadAttr*, int);
int darwin_pthread_attr_setschedparam(DarwinPthreadAttr*, const sched_param*);
int darwin_pthread_attr_getschedparam(const DarwinPthreadAttr*, sched_param*);
int darwin_pthread_create(pthread_t*, const DarwinPthreadAttr*, void* (*)(void*), void*);
int darwin_pthread_setname_np(const char*);
int darwin_pthread_set_qos_class_self_np(int, int);
uint32_t darwin_pthread_mach_thread_np(pthread_t);

void darwin_os_unfair_lock_lock_with_flags(uint32_t*, uint32_t);
bool darwin_os_unfair_lock_trylock(uint32_t*);
void darwin_os_unfair_lock_unlock(uint32_t*);
int darwin_os_sync_wait_on_address(void*, uint64_t, size_t, uint32_t);
int darwin_os_sync_wake_by_address_any(void*, size_t, uint32_t);
int darwin_os_sync_wake_by_address_all(void*, size_t, uint32_t);
uint64_t darwin_mach_absolute_time();
int darwin_mach_timebase_info(DarwinMachTimebaseInfo*);
int darwin_clock_gettime(int, DarwinTimespec*);
int darwin_clock_getres(int, DarwinTimespec*);
int darwin_mach_semaphore_create(uint32_t, uint32_t*, int, int);
int darwin_mach_semaphore_destroy(uint32_t, uint32_t);
int darwin_mach_semaphore_signal(uint32_t);
int darwin_mach_semaphore_wait(uint32_t);
int darwin_thread_policy_set(uint32_t, uint32_t, void*, uint32_t);
void darwin_chkstk_darwin();

extern void* darwin_NSConcreteGlobalBlock[32];
extern void* darwin_NSConcreteStackBlock[32];
extern void* darwin_NSConcreteMallocBlock[32];
extern uint8_t darwin_dispatch_main_q[256];
void darwin_Block_object_assign(void*, const void*, int);
void darwin_Block_object_dispose(const void*, int);
void darwin_dispatch_once(void*, void*);
void darwin_dispatch_once_f(void*, void*, void (*)(void*));
void* darwin_dispatch_get_global_queue(long, unsigned long);
void* darwin_dispatch_queue_create(const char*, void*);
void darwin_dispatch_set_target_queue(void*, void*);
void darwin_dispatch_async(void*, void*);
void darwin_dispatch_async_f(void*, void*, void (*)(void*));
void darwin_dispatch_after(uint64_t, void*, void*);
void darwin_dispatch_after_f(uint64_t, void*, void*, void (*)(void*));
void* darwin_dispatch_queue_create(const char*, void*);
extern uint64_t darwin_dispatch_source_type_timer[4];
void* darwin_dispatch_source_create(const void*, uintptr_t, unsigned long, void*);
void darwin_dispatch_source_set_timer(void*, uint64_t, uint64_t, uint64_t);
void darwin_dispatch_source_set_event_handler(void*, void*);
void darwin_dispatch_source_set_event_handler_f(void*, void (*)(void*));
void darwin_dispatch_source_set_cancel_handler(void*, void*);
void darwin_dispatch_source_cancel(void*);
long darwin_dispatch_source_testcancel(void*);
uintptr_t darwin_dispatch_source_get_data(void*);
void darwin_dispatch_resume(void*);
void darwin_dispatch_suspend(void*);
int darwin_mach_semaphore_timedwait(uint32_t, uint64_t);
int darwin_mach_semaphore_signal_all(uint32_t);
int darwin_pthread_rwlock_tryrdlock(void*);
int darwin_pthread_rwlock_trywrlock(void*);
void darwin_dispatch_release(void*);
void* darwin_dispatch_semaphore_create(long);
long darwin_dispatch_semaphore_signal(void*);
long darwin_dispatch_semaphore_wait(void*, uint64_t);
void* darwin_dispatch_data_create(const void*, size_t, void*, void*);
size_t darwin_dispatch_data_get_size(void*);
bool darwin_dispatch_data_apply(void*, void*);
void darwin_dispatch_sync(void*, void*);
void darwin_dispatch_sync_f(void*, void*, void (*)(void*));
void darwin_dispatch_barrier_sync(void*, void*);
void darwin_dispatch_barrier_sync_f(void*, void*, void (*)(void*));
void darwin_dispatch_barrier_async(void*, void*);
void darwin_dispatch_barrier_async_f(void*, void*, void (*)(void*));
void darwin_dispatch_activate(void*);
const char* darwin_dispatch_queue_get_label(void*);
void* darwin_dispatch_queue_attr_make_with_qos_class(void*, unsigned, int);
void* darwin_dispatch_queue_attr_make_with_autorelease_frequency(void*, unsigned long);
void* darwin_dispatch_queue_attr_make_initially_inactive(void*);
void* darwin_dispatch_group_create();
void darwin_dispatch_group_enter(void*);
void darwin_dispatch_group_leave(void*);
void darwin_dispatch_group_async(void*, void*, void*);
void darwin_dispatch_group_async_f(void*, void*, void*, void (*)(void*));
void darwin_dispatch_group_notify(void*, void*, void*);
void darwin_dispatch_group_notify_f(void*, void*, void*, void (*)(void*));
long darwin_dispatch_group_wait(void*, uint64_t);
void darwin_dispatch_apply(size_t, void*, void*);
void darwin_dispatch_apply_f(size_t, void*, void*, void (*)(void*, size_t));

int darwin_sysctlbyname(const char*, void*, size_t*, const void*, size_t);
int darwin_sysctl(const int*, unsigned int, void*, size_t*, const void*, size_t);
long darwin_sysconf(int);
int darwin_NSGetExecutablePath(char*, uint32_t*);
int* darwin_NSGetArgc();
char*** darwin_NSGetArgv();
char*** darwin_NSGetEnviron();
bool darwin_availability_version_check(uint32_t, const void*);
void* darwin_dlopen(const char*, int);
void* darwin_dlsym(void*, const char*);
int darwin_dlclose(void*);
const char* darwin_dlerror();
int darwin_dladdr(const void*, void*);
int darwin_kqueue();
int darwin_kevent(int, const void*, int, void*, int, const DarwinTimespec*);
int darwin_kevent64(int, const void*, int, void*, int, unsigned int, const DarwinTimespec*);
int darwin_getpwuid_r(uid_t, struct passwd*, char*, size_t, struct passwd**);
const char* darwin_getlogin();

int darwin_sigprocmask(int, const uint32_t*, uint32_t*);
int darwin_pthread_sigmask(int, const uint32_t*, uint32_t*);
int darwin_sigaction(int, const void*, void*);
void* darwin_signal(int, void*);
int darwin_setjmp(void*);
void darwin_longjmp(void*, int);
int darwin_sigsetjmp(void*, int);
void darwin_siglongjmp(void*, int);
}  // extern "C"

namespace {

constexpr const char* kTag = "MLR_CRT";

// macOS serves malloc() requests above its "large" threshold (127 KiB) from freshly mapped, zero-filled VM, and the
// game leans on that. Its error-info registry is one malloc(0x280008) block (65536 entries of 40 bytes plus a counter
// at +0x280000) that it never clears: the dump function reads the counter and the lookup at 0x1000034ac walks every
// committed slot, skipping blank ones. bionic hands such a block back from its cache with the previous owner's
// contents, so a slot the game left unwritten held text and the first lookup (end of the built-in benchmark, 0.1.106)
// called strcmp on it. calloc costs nothing for a fresh mapping and one memset for a recycled block.
constexpr size_t kDarwinLargeMallocBytes = 127u * 1024u;
std::atomic<uint64_t> g_large_malloc_count{0};
std::atomic<uint64_t> g_large_malloc_bytes{0};

void* darwin_malloc(size_t size) {
    if (size < kDarwinLargeMallocBytes) return std::malloc(size);
    g_large_malloc_count.fetch_add(1, std::memory_order_relaxed);
    g_large_malloc_bytes.fetch_add(size, std::memory_order_relaxed);
    return std::calloc(1, size);
}

// Darwin RuneLocale (__runetype[256] at offset 60 / 0x3c on LP64, no padding after invalid_rune)
struct DarwinRuneLocale {
    char magic[8];
    char encoding[32];
    void* sgetrune;
    void* sputrune;
    int32_t invalid_rune;
    uint32_t runetype[256];
    int32_t maplower[256];
    int32_t mapupper[256];
    uint8_t extra[2112];
};
static_assert(offsetof(DarwinRuneLocale, runetype) == 0x3c, "Darwin __DefaultRuneLocale.__runetype offset mismatch");

DarwinRuneLocale init_rune_locale() {
    DarwinRuneLocale r{};
    std::memcpy(r.magic, "RuneMagA", 8);
    std::memcpy(r.encoding, "UTF-8", 5);
    r.invalid_rune = 0xFFFD;
    for (int c = 0; c < 256; ++c) {
        r.maplower[c] = (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c;
        r.mapupper[c] = (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c;
        uint32_t f = 0x40000000u;  // _CTYPE_SW1 (matches Darwin UTF-8 default locale)
        if (c < 0x80) {
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) f |= 0x0100u;  // ALPHA
            if (c < 0x20 || c == 0x7F) f |= 0x0200u;                             // CNTRL
            if (c >= '0' && c <= '9') f |= 0x0400u;                              // DIGIT
            if (c >= 0x21 && c <= 0x7E) f |= 0x0800u;                            // GRAPH
            if (c >= 'a' && c <= 'z') f |= 0x1000u;                              // LOWER
            if ((c >= 0x21 && c <= 0x2F) || (c >= 0x3A && c <= 0x40) ||
                (c >= 0x5B && c <= 0x60) || (c >= 0x7B && c <= 0x7E)) f |= 0x2000u;  // PUNCT
            if (c == ' ' || (c >= 0x09 && c <= 0x0D)) f |= 0x4000u;              // SPACE
            if (c >= 'A' && c <= 'Z') f |= 0x8000u;                              // UPPER
            if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f')) f |= 0x10000u;  // XDIGIT
            if (c == ' ' || c == '\t') f |= 0x20000u;                            // BLANK
            if (c >= 0x20 && c <= 0x7E) f |= 0x40000u;                           // PRINT
        }
        r.runetype[c] = f;
    }
    return r;
}

DarwinRuneLocale g_default_rune_locale = init_rune_locale();

}  // namespace

const uint32_t* darwin_rune_types() { return g_default_rune_locale.runetype; }

namespace {

// The game's own log files (macOS keeps them in ~/Library/Logs; Unity's Player.log is one) live in the app's private
// data on the phone, where the user cannot read them. Lines written to a file opened for writing there are copied
// into this log (tag MLR_GLOG, the file's name first) - up to kGameLogMaxLines lines in a run. Disco Elysium's
// Player.log (0.1.92) held Unity's own account of the missing video material that the crash left unexplained.
constexpr const char* kGameLogTag = "MLR_GLOG";
constexpr uint32_t kGameLogMaxLines = 12000;
struct GameLogFile {
    std::string name;     // file name, for the line prefix
    std::string pending;  // the text after the last newline
    uint32_t lines = 0;   // copied from this file (each file at most kGameLogMaxLinesPerFile)
};
// Civilization VI writes a dozen logs at once (Database, Modding, Lua, Net, ...): a chatty one must not use up the
// whole budget before the one that explains a failure.
constexpr uint32_t kGameLogMaxLinesPerFile = 1500;
std::atomic<int> g_game_log_count{0};  // open mirrored files: writes to other FILEs skip the lock while 0
std::mutex g_game_log_mtx;
std::unordered_map<FILE*, GameLogFile> g_game_logs;
uint32_t g_game_log_lines = 0;  // under g_game_log_mtx

void game_log_emit_locked(GameLogFile& g, std::string_view line) {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    if (line.empty()) return;
    if (g.lines == kGameLogMaxLinesPerFile) {
        MLR_LOGI(kGameLogTag, "%s: %u lines copied; the rest of this file is not copied", g.name.c_str(),
                 kGameLogMaxLinesPerFile);
    }
    if (g.lines++ >= kGameLogMaxLinesPerFile) return;
    if (g_game_log_lines == kGameLogMaxLines) {
        MLR_LOGI(kGameLogTag, "%s: %u lines copied; the rest of the game's log is not copied", g.name.c_str(),
                 kGameLogMaxLines);
    }
    if (g_game_log_lines++ >= kGameLogMaxLines) return;
    MLR_LOGI(kGameLogTag, "%s: %.*s", g.name.c_str(), static_cast<int>(std::min<size_t>(line.size(), 1500)),
             line.data());
}

void game_log_mirror(FILE* f, const void* data, size_t n) {
    if (!f || !data || n == 0 || g_game_log_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(g_game_log_mtx);
    auto it = g_game_logs.find(f);
    if (it == g_game_logs.end()) return;
    GameLogFile& g = it->second;
    g.pending.append(static_cast<const char*>(data), n);
    size_t start = 0;
    for (size_t nl = g.pending.find('\n'); nl != std::string::npos; nl = g.pending.find('\n', start)) {
        game_log_emit_locked(g, std::string_view(g.pending).substr(start, nl - start));
        start = nl + 1;
    }
    g.pending.erase(0, start);
    if (g.pending.size() > 4096) {  // a very long line without a newline: emit what is there
        game_log_emit_locked(g, g.pending);
        g.pending.clear();
    }
}

void game_log_closed(FILE* f) {
    if (!f || g_game_log_count.load(std::memory_order_acquire) == 0) return;
    std::lock_guard lock(g_game_log_mtx);
    auto it = g_game_logs.find(f);
    if (it == g_game_logs.end()) return;
    game_log_emit_locked(it->second, it->second.pending);
    g_game_logs.erase(it);
    g_game_log_count.fetch_sub(1, std::memory_order_release);
}

#if defined(__aarch64__)
struct Aarch64VaList {
    void* stack;
    void* gr_top;
    void* vr_top;
    int gr_offs;
    int vr_offs;
};

static va_list make_stack_va(void* darwin_sp) {
    Aarch64VaList v{darwin_sp, nullptr, nullptr, 0, 0};
    va_list ap;
    std::memcpy(&ap, &v, sizeof(ap));
    return ap;
}

// `long double` is 8 bytes on macOS arm64 and 16 here: %Lf and its kin read (printf) or wrote (scanf) twice the argument
// and shifted every one after it. The format with L turned into l for those conversions (%lf: a double in both families);
// a format without them is used as it is.
// Whether a format pointer the game handed over is mapped memory. Hollow Knight: Silksong (log 2026-12-13 014530):
// UnityPlayer called sprintf with the format 0x7900000000 a moment after its own HID joystick code took the virtual pad,
// and the walk over the format faulted in here. The cause was found on 2026-12-13 and is removed at its source
// (iokit_hid.cpp, the virtual pad's properties): Unity's joystick poll keeps "joystick %d button %d" in x20, and its
// IOHIDDevice_GetUsage wrote 8 bytes into a 4-byte variable next to the saved x20. This check stays as a net for the
// next such pointer: the call is logged with its caller and treated as an empty format, so the game goes on and the log
// names the place. It does not help once the address is mapped (log 100510: a video frame buffer landed at
// 0x7900000000 and 3 MB of it were copied as the format). The pages seen last are remembered per thread, so a format
// literal costs no system call.
static bool format_readable(const void* p) {
    static const uintptr_t page_size = static_cast<uintptr_t>(::sysconf(_SC_PAGESIZE));
    static thread_local uintptr_t seen[4] = {};
    static thread_local unsigned next = 0;
    const uintptr_t page = reinterpret_cast<uintptr_t>(p) & ~(page_size - 1);
    if (page == 0) return false;
    for (const uintptr_t s : seen) {
        if (s == page) return true;
    }
    // Readable, not merely mapped: the second Silksong log (0.3.54, 2026-12-13 024714) had the same call with
    // 0x7b00000000, a page that is mapped with no access (SEGV_ACCERR), which mincore() takes for present. The kernel
    // itself is asked to read one byte from the address (a write into a pipe of our own): it answers EFAULT instead of
    // faulting. The byte is taken out again at once; a full pipe (EAGAIN) or no pipe at all counts as readable.
    static int probe[2] = {-1, -1};
    static std::once_flag probe_once;
    std::call_once(probe_once, [] {
        if (::pipe2(probe, O_NONBLOCK | O_CLOEXEC) != 0) probe[0] = probe[1] = -1;
    });
    if (probe[1] < 0) return true;
    const int saved = errno;
    const ssize_t wrote = ::write(probe[1], p, 1);
    const bool unreadable = wrote < 0 && errno == EFAULT;
    if (wrote == 1) {
        char byte = 0;
        (void)!::read(probe[0], &byte, 1);
    }
    errno = saved;
    if (unreadable) return false;
    seen[next++ & 3u] = page;
    return true;
}

template <class Char>
class DarwinFormat {
public:
    // [caller]: where the game called from (the default is taken in the function that makes this object, whose own
    // return address is the game's: the variadic entries jump into those functions).
    explicit DarwinFormat(const Char* fmt, void* caller = __builtin_return_address(0)) : fmt_(fmt) {
        if (!fmt) return;
        if (!format_readable(fmt)) {
            static std::atomic<int> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
                MLR_LOGW("MLR_STDIO", "printf / scanf family: the format pointer %p is not mapped memory (called from %p): "
                         "treated as an empty format (first 16 logged)", static_cast<const void*>(fmt), caller);
            }
            static const Char empty = Char(0);
            fmt_ = &empty;
            return;
        }
        for (const Char* p = fmt; *p; ++p) {
            if (*p != Char('%')) continue;
            ++p;
            const Char* at = nullptr;
            while (*p && !is_letter_conversion(*p) && *p != Char('%') && *p != Char('[')) {
                if (*p == Char('L')) at = p;
                ++p;
            }
            if (!*p) break;
            if (at && is_float(*p)) {
                if (copy_.empty()) copy_ = fmt;
                copy_[static_cast<size_t>(at - fmt)] = Char('l');
            }
        }
        if (!copy_.empty()) fmt_ = copy_.c_str();
    }
    operator const Char*() const { return fmt_; }

private:
    static bool is_float(Char c) {
        switch (static_cast<int>(c)) {
            case 'a': case 'A': case 'e': case 'E': case 'f': case 'F': case 'g': case 'G': return true;
            default: return false;
        }
    }
    static bool is_letter_conversion(Char c) {  // not the length modifiers h l L q j z t
        if (is_float(c)) return true;
        switch (static_cast<int>(c)) {
            case 'd': case 'i': case 'o': case 'u': case 'x': case 'X': case 'c': case 'C': case 's': case 'S':
            case 'p': case 'n': case 'D': case 'O': case 'U': case '@': return true;
            default: return false;
        }
    }
    const Char* fmt_;
    std::basic_string<Char> copy_;
};

extern "C" {
int mlr_vprintf_stk(const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    char buf[1024] = {};  // vsnprintf < 0 may leave it untouched: printed as "" then, not stack garbage
    int r = std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    MLR_LOGI("MLR_STDIO", "printf: %s", buf);
    std::fputs(buf, stdout);
    return r;
}
int mlr_vfprintf_stk(FILE* fp, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    if (fp == stdout || fp == stderr) {
        char buf[1024] = {};
        int r = std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
        MLR_LOGI("MLR_STDIO", "fprintf(%s): %s", fp == stderr ? "stderr" : "stdout", buf);
        std::fputs(buf, fp);
        return r;
    }
    if (g_game_log_count.load(std::memory_order_acquire) != 0) {
        char buf[2048];
        va_list ap2 = make_stack_va(stk);
        const int len = std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap2);
        if (len > 0) game_log_mirror(fp, buf, std::min<size_t>(static_cast<size_t>(len), sizeof(buf) - 1));
    }
    return std::vfprintf(fp, fmt, ap);
}
int mlr_vsprintf_stk(char* dst, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vsprintf(dst, fmt, ap);
}
int mlr_vsnprintf_stk(char* dst, size_t n, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vsnprintf(dst, n, fmt, ap);
}
int mlr_vfscanf_stk(FILE* fp, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vfscanf(fp, fmt, ap);
}
int mlr_vsscanf_stk(const char* s, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vsscanf(s, fmt, ap);
}
int mlr_vswprintf_stk(wchar_t* dst, size_t n, const wchar_t* raw_fmt, void* stk) {
    const DarwinFormat<wchar_t> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vswprintf(dst, n, fmt, ap);
}
int mlr_vwprintf_stk(const wchar_t* raw_fmt, void* stk) {
    const DarwinFormat<wchar_t> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    wchar_t buf[1024] = {};
    const int r = std::vswprintf(buf, sizeof(buf) / sizeof(buf[0]), fmt ? fmt : L"", ap);
    MLR_LOGI("MLR_STDIO", "wprintf: %ls", buf);
    return r;
}
int mlr_vsprintf_chk_stk(char* dst, int /*flag*/, size_t dstlen, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return (dstlen == static_cast<size_t>(-1)) ? std::vsprintf(dst, fmt, ap)
                                               : std::vsnprintf(dst, dstlen, fmt, ap);
}
int mlr_vsnprintf_chk_stk(char* dst, size_t n, int /*flag*/, size_t /*dstlen*/, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    return std::vsnprintf(dst, n, fmt, ap);
}
void mlr_vsyslog_stk(int /*pri*/, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    char buf[1024];
    va_list ap = make_stack_va(stk);
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", ap);
    MLR_LOGI("MLR_SYSLOG", "%s", buf);
}
// vasprintf(&out, fmt, va_list) / asprintf(&out, fmt, ...): the string is malloc'ed (the game frees it with free()).
// On failure *out is NULL and -1 is returned, as in Apple's libc. Songs of Conquest (Unity Mono, 0.1.95):
// libmonobdwgc-2.0.dylib resolves vasprintf flat (eglib g_strdup_vprintf); unresolved, the logging stub returned 0
// and left *out uninitialised, and the next strlen on it crashed the game at start.
int mlr_vasprintf_stk(char** out, const char* raw_fmt, void* stk) {
    const DarwinFormat<char> fmt(raw_fmt);
    va_list ap = make_stack_va(stk);
    char* p = nullptr;
    const int r = ::vasprintf(&p, fmt ? fmt : "", ap);
    if (r < 0) {
        if (out) *out = nullptr;
        sync_darwin_errno_from_host();
        return -1;
    }
    if (out) {
        *out = p;
    } else {
        std::free(p);
    }
    return r;
}

int mlr_darwin_printf(const char*, ...);
int mlr_darwin_fprintf(FILE*, const char*, ...);
int mlr_darwin_sprintf(char*, const char*, ...);
int mlr_darwin_snprintf(char*, size_t, const char*, ...);
int mlr_darwin_sscanf(const char*, const char*, ...);
int mlr_darwin_fscanf(FILE*, const char*, ...);
void mlr_darwin_syslog(int, const char*, ...);
int mlr_darwin_sprintf_chk(char*, int, size_t, const char*, ...);
int mlr_darwin_snprintf_chk(char*, size_t, int, size_t, const char*, ...);
int mlr_darwin_swprintf(wchar_t*, size_t, const wchar_t*, ...);
int mlr_darwin_wprintf(const wchar_t*, ...);
int mlr_darwin_asprintf(char**, const char*, ...);
int mlr_darwin_open(const char*, int, ...);
int mlr_darwin_fcntl(int, int, ...);
}

__asm__(
    ".text\n"
    ".align 2\n"
    ".global mlr_darwin_printf\n"
    "mlr_darwin_printf:\n"
    "  mov x1, sp\n"
    "  b mlr_vprintf_stk\n"
    ".global mlr_darwin_wprintf\n"
    "mlr_darwin_wprintf:\n"
    "  mov x1, sp\n"
    "  b mlr_vwprintf_stk\n"
    ".global mlr_darwin_fprintf\n"
    "mlr_darwin_fprintf:\n"
    "  mov x2, sp\n"
    "  b mlr_vfprintf_stk\n"
    ".global mlr_darwin_sprintf\n"
    "mlr_darwin_sprintf:\n"
    "  mov x2, sp\n"
    "  b mlr_vsprintf_stk\n"
    ".global mlr_darwin_snprintf\n"
    "mlr_darwin_snprintf:\n"
    "  mov x3, sp\n"
    "  b mlr_vsnprintf_stk\n"
    ".global mlr_darwin_sscanf\n"
    "mlr_darwin_sscanf:\n"
    "  mov x2, sp\n"
    "  b mlr_vsscanf_stk\n"
    ".global mlr_darwin_fscanf\n"
    "mlr_darwin_fscanf:\n"
    "  mov x2, sp\n"
    "  b mlr_vfscanf_stk\n"
    ".global mlr_darwin_syslog\n"
    "mlr_darwin_syslog:\n"
    "  mov x2, sp\n"
    "  b mlr_vsyslog_stk\n"
    ".global mlr_darwin_sprintf_chk\n"
    "mlr_darwin_sprintf_chk:\n"
    "  mov x4, sp\n"
    "  b mlr_vsprintf_chk_stk\n"
    ".global mlr_darwin_snprintf_chk\n"
    "mlr_darwin_snprintf_chk:\n"
    "  mov x5, sp\n"
    "  b mlr_vsnprintf_chk_stk\n"
    ".global mlr_darwin_swprintf\n"
    "mlr_darwin_swprintf:\n"
    "  mov x3, sp\n"
    "  b mlr_vswprintf_stk\n"
    ".global mlr_darwin_asprintf\n"
    "mlr_darwin_asprintf:\n"
    "  mov x2, sp\n"
    "  b mlr_vasprintf_stk\n"
    ".global mlr_darwin_open\n"
    "mlr_darwin_open:\n"
    "  ldr w2, [sp]\n"
    "  b darwin_open_mode\n"
    ".global mlr_darwin_fcntl\n"
    "mlr_darwin_fcntl:\n"
    "  ldr x2, [sp]\n"
    "  b darwin_fcntl_arg\n"
);
#endif

void darwin_openlog(const char* /*ident*/, int /*logopt*/, int /*facility*/) {}
void darwin_closelog() {}
void darwin_vsyslog(int pri, const char* fmt, void* stk) {
#if defined(__aarch64__)
    mlr_vsyslog_stk(pri, fmt, stk);
#else
    (void)pri; (void)fmt; (void)stk;
#endif
}

struct SincosDouble {
    double s;
    double c;
};
struct SincosFloat {
    float s;
    float c;
};

SincosDouble darwin_sincos_stret(double x) {
    return {std::sin(x), std::cos(x)};
}

SincosFloat darwin_sincosf_stret(float x) {
    return {std::sinf(x), std::cosf(x)};
}

double darwin_exp10(double x) { return std::pow(10.0, x); }
float darwin_exp10f(float x) { return std::powf(10.0f, x); }

int darwin_maskrune(int c, unsigned long f) {
    if (c < 0 || c >= 256) return 0;
    return (g_default_rune_locale.runetype[c] & f) != 0;
}

int darwin_tolower(int c) { return (c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c; }
int darwin_toupper(int c) { return (c >= 'a' && c <= 'z') ? (c - 'a' + 'A') : c; }

void* darwin_memcpy_chk(void* dst, const void* src, size_t n, size_t /*dstlen*/) {
    return std::memcpy(dst, src, n);
}
void* darwin_memmove_chk(void* dst, const void* src, size_t n, size_t /*dstlen*/) {
    return std::memmove(dst, src, n);
}
void* darwin_memset_chk(void* dst, int c, size_t n, size_t /*dstlen*/) {
    return std::memset(dst, c, n);
}
char* darwin_strcpy_chk(char* dst, const char* src, size_t /*dstlen*/) {
    return std::strcpy(dst, src);
}
char* darwin_strncpy_chk(char* dst, const char* src, size_t n, size_t /*dstlen*/) {
    return std::strncpy(dst, src, n);
}
char* darwin_strcat_chk(char* dst, const char* src, size_t /*dstlen*/) {
    return std::strcat(dst, src);
}
// Registered only in a build that is not for arm64 (the #else of the table below); arm64 takes the variadic shim.
[[maybe_unused]] int darwin_sprintf_chk(char* str, int /*flag*/, size_t /*strlen*/, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = std::vsprintf(str, fmt, ap);
    va_end(ap);
    return r;
}

void darwin_assert_rtn(const char* func, const char* file, int line, const char* msg) {
    MLR_LOGE(kTag, "Darwin assertion failed: %s (%s:%d in %s)",
             msg ? msg : "", file ? file : "?", line, func ? func : "?");
    std::abort();
}

// --- errno of the libc calls bound straight to bionic -------------------------------------------------------------
// Those calls set bionic's errno, but the game reads errno through ___error(), which is the separate Darwin errno
// (darwin_errno_fs.cpp). Until phase 1 a failing socket(), strtol(), fseek(), ... left the game reading a stale
// value. ErrnoSync<fn, mode>::call clears bionic's errno, calls fn and, when the call failed by `mode` and set
// errno, stores the translated value as the Darwin errno. Success leaves the Darwin errno alone, as Apple's libc does.
enum class Fails {
    kMinusOne,  // -1 / EOF (int, long, ssize_t, off_t, time_t)
    kNull,      // nullptr
    kNonZero,   // setvbuf
    kErrnoSet,  // errno is the only report (strto*: ERANGE / EINVAL)
};

template <Fails M, typename R>
bool call_failed(R r) {
    if constexpr (M == Fails::kMinusOne) {
        return r == static_cast<R>(-1);
    } else if constexpr (M == Fails::kNull) {
        return r == nullptr;
    } else if constexpr (M == Fails::kNonZero) {
        return r != 0;
    } else {
        (void)r;
        return true;
    }
}

template <auto Fn, Fails M>
struct ErrnoSync;

template <typename R, typename... A, bool NE, R (*Fn)(A...) noexcept(NE), Fails M>
struct ErrnoSync<Fn, M> {
    static R call(A... args) {
        errno = 0;
        R r = Fn(args...);
        if (errno != 0 && call_failed<M>(r)) sync_darwin_errno_from_host();
        return r;
    }
};

template <auto Fn, Fails M>
constexpr auto errno_synced = &ErrnoSync<Fn, M>::call;

// fread / fwrite report an error by a short count (errno set) and the end of file by a short count without errno.
size_t darwin_fread(void* ptr, size_t size, size_t n, FILE* f) {
    errno = 0;
    size_t r = std::fread(ptr, size, n, f);
    if (r < n && errno != 0) sync_darwin_errno_from_host();
    return r;
}

size_t darwin_fwrite(const void* ptr, size_t size, size_t n, FILE* f) {
    errno = 0;
    size_t r = std::fwrite(ptr, size, n, f);
    if (r < n && errno != 0) sync_darwin_errno_from_host();
    if (r > 0) game_log_mirror(f, ptr, r * size);
    return r;
}

int darwin_fputs(const char* s, FILE* f) {
    const int r = errno_synced<&std::fputs, Fails::kMinusOne>(s, f);
    if (r >= 0 && s) game_log_mirror(f, s, std::strlen(s));
    return r;
}

int darwin_fclose(FILE* f) {
    game_log_closed(f);
    return errno_synced<&std::fclose, Fails::kMinusOne>(f);
}

// dup2 / fdopen of a descriptor of a network game's file (runtime/vfs): the copy reads through the cache as well, and
// stdio reads past that layer, so a FILE* gets the whole file first.
// The target number is the game's afterwards (guest_fd_adopt); an open target the game does not hold is refused with
// EBADF (logged) rather than closed under Android.
int darwin_dup2(int from, int to) {
    if (from != to && !guest_fd_check_replace(to, __builtin_return_address(0))) return -1;
    errno = 0;
    const int r = ::dup2(from, to);
    if (r >= 0 && r != from) guest_fd_adopt(r);
    if (r < 0) {
        sync_darwin_errno_from_host();
        return r;
    }
    if (r != from) vfs::dup_fd(from, r);
    return r;
}

// In the child's part of a fork (fork_in_place.hpp) a close or dup2 is the child arranging its own descriptors before
// exec; here they are the game's, and stay as they are. The tail calls keep the caller's address for the functions
// that report it.
int close_unless_fork_child(int fd) {
    if (in_fork_child()) return 0;
    [[clang::musttail]] return darwin_close(fd);
}
int dup2_unless_fork_child(int from, int to) {
    if (in_fork_child()) return to;
    [[clang::musttail]] return darwin_dup2(from, to);
}
// A read the child's part would wait in: only the parent's part could write the bytes, and it runs after the child's.
// Mono's child waits this way for "the parent has noted my pid" and goes on to exec whatever the read returns.
bool fork_child_would_wait(int fd) {
    if (!in_fork_child()) return false;
    pollfd p{fd, POLLIN, 0};
    if (::poll(&p, 1, 0) != 0) return false;  // bytes, end of file, or not a descriptor: read() answers
    MLR_LOGI("MLR_CRT", "read(fd %d) in the child's part of fork would wait for the parent, which runs after it: end of "
             "file", fd);
    return true;
}
ssize_t read_unless_fork_child_waits(int fd, void* buf, size_t n) {
    if (fork_child_would_wait(fd)) return 0;
    [[clang::musttail]] return darwin_read(fd, buf, n);
}

FILE* darwin_fdopen(int fd, const char* mode) {
    if (!vfs::ensure_fd(fd)) {
        errno = EIO;
        sync_darwin_errno_from_host();
        return nullptr;
    }
    errno = 0;
    FILE* f = ::fdopen(fd, mode);
    if (!f && errno != 0) sync_darwin_errno_from_host();
    if (f) guest_fd_to_stdio(fd);  // fclose() closes it from now on
    // A log of the game's opened with open() and written through stdio from now on: its copy follows the FILE.
    if (f && g_game_log_count.load(std::memory_order_acquire) != 0) {
        std::lock_guard lock(g_game_log_mtx);
        auto it = g_game_logs.find(reinterpret_cast<FILE*>(~static_cast<uintptr_t>(static_cast<unsigned>(fd))));
        if (it != g_game_logs.end()) {
            GameLogFile g = std::move(it->second);
            g_game_logs.erase(it);
            g_game_logs[f] = std::move(g);
        }
    }
    return f;
}

// The descriptor of a FILE the game holds is the game's to read, whatever an earlier close() of the number left in
// the descriptor table (darwin_read refuses numbers the game closed).
int darwin_fileno(FILE* f) {
    const int r = errno_synced<&fileno, Fails::kMinusOne>(f);
    if (r >= 0) guest_fd_stdio_seen(r);
    return r;
}

// perror prints the errno the game sees (Darwin's), not bionic's.
void darwin_perror(const char* s) {
    const char* msg = darwin_strerror(*darwin_errno_ptr());
    if (s && *s) {
        std::fprintf(stderr, "%s: %s\n", s, msg);
    } else {
        std::fprintf(stderr, "%s\n", msg);
    }
}

// pthread calls that return an error number: the number is translated (Linux EAGAIN 11 is Darwin EDEADLK).
// The game's pthread_t is a handle of darwin_threads.cpp (guest_pthread.hpp).
int darwin_pthread_join(pthread_t th, void** ret) {
    MLR_LOGI("MLR_CRT", "pthread_join(th=%p)", reinterpret_cast<void*>(th));
    return darwin_pthread_join_handle(th, ret);
}

int darwin_pthread_detach(pthread_t th) {
    return darwin_pthread_detach_handle(th);
}

// The game's pthread keys are slots of macOS's per-thread table (darwin_tsd.cpp), not Bionic keys: code that reads
// the table through TPIDRRO_EL0 (Unity's player) and code that calls pthread_getspecific see the same values. Until
// 0.1.88 they were Bionic's (0x8000001d), and Unity's direct table write went to 0x4000000e8. Darwin's pthread_key_t
// is an unsigned long (8 bytes): all 8 bytes of the game's key are written.
int darwin_pthread_key_create(unsigned long* key, void (*destructor)(void*)) {
    return darwin::tsd_key_create(key, destructor);
}

int darwin_pthread_key_delete(unsigned long key) {
    return darwin::tsd_key_delete(key);
}

void* darwin_pthread_getspecific(unsigned long key) {
    return darwin::tsd_get(key);
}

int darwin_pthread_setspecific(unsigned long key, const void* value) {
    return darwin::tsd_set(key, value);
}

// --- thread scheduling requests (accepted, not applied yet; logged) ------------------------------------------------
constexpr uint32_t kSchedLogLimit = 16;
std::atomic<uint32_t> g_setschedparam_logs{0}, g_cancel_logs{0}, g_prio_range_logs{0};

// Name of `th` for the log. Only the calling thread is looked up: bionic aborts on a pthread_t of a thread that is
// gone, and a log line must not be able to kill the game.
void describe_thread(pthread_t th, char* buf, size_t n) {
    th = guest_to_host(th);
    if (th && pthread_equal(th, pthread_self())) {
        char name[32] = "?";
        pthread_getname_np(th, name, sizeof(name));
        std::snprintf(buf, n, "'%s' (self)", name);
    } else {
        std::snprintf(buf, n, "other thread %p", reinterpret_cast<void*>(th));
    }
}

const char* darwin_policy_name(int policy) {
    switch (policy) {  // Darwin: SCHED_OTHER 1, SCHED_RR 2, SCHED_FIFO 4
        case 1: return "SCHED_OTHER";
        case 2: return "SCHED_RR";
        case 4: return "SCHED_FIFO";
        default: return "unknown";
    }
}

int darwin_pthread_setschedparam(pthread_t th, int policy, const sched_param* param) {
    if (g_setschedparam_logs.fetch_add(1, std::memory_order_relaxed) < kSchedLogLimit) {
        char who[64];
        describe_thread(th, who, sizeof(who));
        MLR_LOGI(kTag, "pthread_setschedparam(%s, policy=%d %s, priority=%d) caller=%p: not applied (first %u logged)",
                 who, policy, darwin_policy_name(policy), param ? param->sched_priority : -1,
                 __builtin_return_address(0), kSchedLogLimit);
    }
    return 0;
}

// Deferred cancellation is not implemented: the request is logged and reported as accepted (behaviour so far).
int darwin_pthread_cancel(pthread_t th) {
    if (g_cancel_logs.fetch_add(1, std::memory_order_relaxed) < kSchedLogLimit) {
        char who[64];
        describe_thread(th, who, sizeof(who));
        MLR_LOGW(kTag, "pthread_cancel(%s) caller=%p: cancellation is not implemented, the thread runs on (first %u "
                 "logged)", who, __builtin_return_address(0), kSchedLogLimit);
    }
    return 0;
}

// Darwin's libpthread returns default_priority -16 / +16 (15 / 47) for every policy. The Darwin policy numbers
// (OTHER 1, RR 2, FIFO 4) mean other policies to bionic (1 = SCHED_FIFO -> 1..99), so they are not passed on.
int darwin_sched_get_priority_min(int policy) {
    if (g_prio_range_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "sched_get_priority_min(%d %s) -> 15 caller=%p", policy, darwin_policy_name(policy),
                 __builtin_return_address(0));
    }
    return 15;
}

int darwin_sched_get_priority_max(int policy) {
    if (g_prio_range_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "sched_get_priority_max(%d %s) -> 47 caller=%p", policy, darwin_policy_name(policy),
                 __builtin_return_address(0));
    }
    return 47;
}

// --- Calls a flat-namespace image resolves by name (Songs of Conquest, Unity Mono: libmonobdwgc-2.0.dylib is linked
// with -undefined dynamic_lookup; log 0.1.95 lists its 41 unresolved "<FLAT_LOOKUP>" names) -----------------------------

// DISPATCH_QUEUE_CONCURRENT is &_dispatch_queue_attr_concurrent: any non-null attribute makes darwin_dispatch_queue_create
// build a concurrent queue, so the object is only an address (UnityPlayer.dylib imports it).
uint64_t g_dispatch_queue_attr_concurrent[8] = {};

// sys_signame[NSIG]: Darwin's lower-case signal names by Darwin signal number.
const char* g_sys_signame[32] = {
    "Signal 0", "hup", "int", "quit", "ill", "trap", "abrt", "emt", "fpe", "kill", "bus", "segv", "sys", "pipe", "alrm",
    "term", "urg", "stop", "tstp", "cont", "chld", "ttin", "ttou", "io", "xcpu", "xfsz", "vtalrm", "prof", "winch", "info",
    "usr1", "usr2"};

// nl_langinfo(item): Darwin's nl_item numbers (langinfo.h) differ from Bionic's, so the answer is Darwin's C locale
// with a UTF-8 code set (what a Mac answers under LANG=*.UTF-8), item by item.
const char* darwin_nl_langinfo(int item) {
    static const char* const kDays[] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    static const char* const kAbDays[] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
    static const char* const kMonths[] = {"January", "February", "March",     "April",   "May",      "June",
                                          "July",    "August",   "September", "October", "November", "December"};
    static const char* const kAbMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                            "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    switch (item) {
        case 0: return "UTF-8";                 // CODESET
        case 1: return "%a %b %e %H:%M:%S %Y";  // D_T_FMT
        case 2: return "%m/%d/%y";              // D_FMT
        case 3: return "%H:%M:%S";              // T_FMT
        case 4: return "%I:%M:%S %p";           // T_FMT_AMPM
        case 5: return "AM";
        case 6: return "PM";
        case 50: return ".";      // RADIXCHAR
        case 51: return "";       // THOUSEP
        case 52: return "^[yY]";  // YESEXPR
        case 53: return "^[nN]";  // NOEXPR
        case 54: return "yes";    // YESSTR
        case 55: return "no";     // NOSTR
        case 56: return "";       // CRNCYSTR
        case 57: return "md";     // D_MD_ORDER
        default: break;
    }
    if (item >= 7 && item <= 13) return kDays[item - 7];
    if (item >= 14 && item <= 20) return kAbDays[item - 14];
    if (item >= 21 && item <= 32) return kMonths[item - 21];
    if (item >= 33 && item <= 44) return kAbMonths[item - 33];
    if (item >= 45 && item <= 49) return "";  // ERA, ERA_D_FMT, ERA_D_T_FMT, ERA_T_FMT, ALT_DIGITS
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 8) {
        MLR_LOGW(kTag, "nl_langinfo(%d): not a Darwin nl_item, \"\" returned", item);
    }
    return "";
}

// UTF-8-MAC: Apple libiconv's name for UTF-8 in the decomposed form HFS+ kept file names in (NFD, Apple's variant).
// Bionic does not know it. Civilization VI 1.4.6 converts every readdir name "UTF-8-MAC" -> "UTF-8"; up to 0.2.74
// iconv_open failed, each name came out empty, the folder's own path was scanned again for every entry, and the
// recursion ran the thread's stack out. Converting from it composes (NFC), converting to it decomposes (NFD), with
// Android's ICU (libicu.so, public since API 31), opened on first use. The other side goes through Bionic as "UTF-8".
struct Icu {
    using GetInstance = const void* (*)(int*);
    const void* nfc = nullptr;
    const void* nfd = nullptr;
    int32_t (*normalize)(const void*, const char16_t*, int32_t, char16_t*, int32_t, int*) = nullptr;
    int8_t (*has_boundary_before)(const void*, int32_t) = nullptr;
    char16_t* (*from_utf8)(char16_t*, int32_t, int32_t*, const char*, int32_t, int*) = nullptr;
    char* (*to_utf8)(char*, int32_t, int32_t*, const char16_t*, int32_t, int*) = nullptr;
    bool ok() const { return nfc && nfd && normalize && has_boundary_before && from_utf8 && to_utf8; }
};
const Icu& icu() {
    static const Icu s_icu = [] {
        Icu u;
        void* h = ::dlopen("libicu.so", RTLD_NOW | RTLD_LOCAL);
        if (!h) {
            MLR_LOGW(kTag, "UTF-8-MAC: libicu.so did not open (%s): names pass through unnormalized", ::dlerror());
            return u;
        }
        auto nfc = reinterpret_cast<Icu::GetInstance>(::dlsym(h, "unorm2_getNFCInstance"));
        auto nfd = reinterpret_cast<Icu::GetInstance>(::dlsym(h, "unorm2_getNFDInstance"));
        u.normalize = reinterpret_cast<decltype(u.normalize)>(::dlsym(h, "unorm2_normalize"));
        u.has_boundary_before = reinterpret_cast<decltype(u.has_boundary_before)>(::dlsym(h, "unorm2_hasBoundaryBefore"));
        u.from_utf8 = reinterpret_cast<decltype(u.from_utf8)>(::dlsym(h, "u_strFromUTF8"));
        u.to_utf8 = reinterpret_cast<decltype(u.to_utf8)>(::dlsym(h, "u_strToUTF8"));
        int e1 = 0, e2 = 0;
        if (nfc) u.nfc = nfc(&e1);
        if (nfd) u.nfd = nfd(&e2);
        if (e1 > 0 || e2 > 0) u.nfc = u.nfd = nullptr;
        if (!u.ok()) MLR_LOGW(kTag, "UTF-8-MAC: libicu.so lacks the normalizer: names pass through unnormalized");
        return u;
    }();
    return s_icu;
}

// Normalizes one UTF-8 piece with ICU; false when ICU is missing or refuses (the caller passes the bytes unchanged).
bool icu_normalize_utf8(const void* norm, std::string_view src, std::string& out) {
    const Icu& u = icu();
    if (!u.ok() || !norm || src.size() > 0x10000000) return false;
    int err = 0;
    int32_t n16 = 0;
    std::u16string a(src.size() + 1, u'\0');
    u.from_utf8(a.data(), static_cast<int32_t>(a.size()), &n16, src.data(), static_cast<int32_t>(src.size()), &err);
    if (err > 0) return false;
    std::u16string b(static_cast<size_t>(n16) * 4 + 8, u'\0');
    err = 0;
    const int32_t m = u.normalize(norm, a.data(), n16, b.data(), static_cast<int32_t>(b.size()), &err);
    if (err > 0) return false;
    out.assign(static_cast<size_t>(m) * 3 + 4, '\0');
    int32_t n8 = 0;
    err = 0;
    u.to_utf8(out.data(), static_cast<int32_t>(out.size()), &n8, b.data(), m, &err);
    if (err > 0) return false;
    out.resize(static_cast<size_t>(n8));
    return true;
}

bool is_utf8_mac(const char* name) {
    return name && (strcasecmp(name, "UTF-8-MAC") == 0 || strcasecmp(name, "UTF8-MAC") == 0);
}
bool is_plain_utf8(const char* name) { return name && (strcasecmp(name, "UTF-8") == 0 || strcasecmp(name, "UTF8") == 0); }

// A descriptor with UTF-8-MAC on one side. inner: Bionic's descriptor for the other side (null when that is UTF-8 too).
struct MacIconv {
    bool from_mac = false;     // true: UTF-8-MAC -> X (compose); false: X -> UTF-8-MAC (decompose)
    iconv_t inner = nullptr;   // from_mac: UTF-8 -> X; else X -> UTF-8
};
std::mutex g_mac_iconv_mtx;
std::unordered_set<void*> g_mac_iconv;
MacIconv* find_mac_iconv(void* cd) {
    std::lock_guard lock(g_mac_iconv_mtx);
    return g_mac_iconv.count(cd) ? static_cast<MacIconv*>(cd) : nullptr;
}

// Length of the complete UTF-8 character at s (n bytes left): 0 = cut short (EINVAL), -1 = invalid (EILSEQ).
int utf8_char_len(const unsigned char* s, size_t n, int32_t* cp) {
    const unsigned char c = s[0];
    int len;
    int32_t v;
    if (c < 0x80) { *cp = c; return 1; }
    if (c >= 0xC2 && c <= 0xDF) { len = 2; v = c & 0x1F; }
    else if (c >= 0xE0 && c <= 0xEF) { len = 3; v = c & 0x0F; }
    else if (c >= 0xF0 && c <= 0xF4) { len = 4; v = c & 0x07; }
    else return -1;
    for (int i = 1; i < len; ++i) {
        if (static_cast<size_t>(i) >= n) return 0;
        if ((s[i] & 0xC0) != 0x80) return -1;
        v = (v << 6) | (s[i] & 0x3F);
    }
    if ((len == 3 && (v < 0x800 || (v >= 0xD800 && v <= 0xDFFF))) || (len == 4 && (v < 0x10000 || v > 0x10FFFF))) return -1;
    *cp = v;
    return len;
}

// Writes bytes through Bionic's descriptor (or as they are) only if all of them fit: a piece is never half written.
bool emit_piece(iconv_t inner, std::string_view bytes, char** out, size_t* outleft) {
    std::string conv;
    if (inner) {
        conv.resize(bytes.size() * 4 + 16);
        char* ip = const_cast<char*>(bytes.data());
        size_t il = bytes.size();
        char* op = conv.data();
        size_t ol = conv.size();
        if (::iconv(inner, &ip, &il, &op, &ol) == static_cast<size_t>(-1)) return false;  // errno from Bionic
        conv.resize(conv.size() - ol);
        bytes = conv;
    }
    if (bytes.size() > *outleft) {
        errno = E2BIG;
        return false;
    }
    std::memcpy(*out, bytes.data(), bytes.size());
    *out += bytes.size();
    *outleft -= bytes.size();
    return true;
}

// UTF-8 in, normalized and written piece by piece: a piece runs up to the next character the normalizer starts afresh
// at, so the input pointer always stops where the output does (E2BIG, a cut-short character, an invalid byte).
size_t mac_convert_utf8(const MacIconv& m, char** in, size_t* inleft, char** out, size_t* outleft) {
    const Icu& u = icu();
    const void* norm = m.from_mac ? u.nfc : u.nfd;
    iconv_t sink = m.from_mac ? m.inner : nullptr;
    const auto* s = reinterpret_cast<const unsigned char*>(*in);
    const size_t n = *inleft;
    size_t pos = 0;
    while (pos < n) {
        size_t end = pos;
        int32_t cp = 0;
        int len = utf8_char_len(s + end, n - end, &cp);
        if (len <= 0) {
            errno = len == 0 ? EINVAL : EILSEQ;
            return static_cast<size_t>(-1);
        }
        end += static_cast<size_t>(len);
        while (end < n) {
            len = utf8_char_len(s + end, n - end, &cp);
            if (len <= 0) break;  // reported when the loop reaches it
            if (!u.ok() || u.has_boundary_before(norm, cp)) break;
            end += static_cast<size_t>(len);
        }
        const std::string_view piece(reinterpret_cast<const char*>(s + pos), end - pos);
        std::string normalized;
        const bool done = icu_normalize_utf8(norm, piece, normalized);
        if (!emit_piece(sink, done ? std::string_view(normalized) : piece, out, outleft)) return static_cast<size_t>(-1);
        pos = end;
        *in += piece.size();
        *inleft -= piece.size();
    }
    return 0;
}

size_t mac_iconv(MacIconv& m, char** in, size_t* inleft, char** out, size_t* outleft) {
    if (!in || !*in) {  // reset / flush: only Bionic's side has a state
        if (m.inner) return ::iconv(m.inner, in, inleft, out, outleft);
        return 0;
    }
    if (m.from_mac || !m.inner) return mac_convert_utf8(m, in, inleft, out, outleft);
    // X -> UTF-8-MAC: X to UTF-8 through Bionic as a whole, then decomposed; all of it or (E2BIG) none of it.
    std::string utf8(*inleft * 4 + 16, '\0');
    char* ip = *in;
    size_t il = *inleft;
    char* op = utf8.data();
    size_t ol = utf8.size();
    const size_t r = ::iconv(m.inner, &ip, &il, &op, &ol);
    if (r == static_cast<size_t>(-1) && errno != EINVAL) return r;  // EILSEQ: nothing written
    utf8.resize(utf8.size() - ol);
    std::string nfd;
    const std::string_view result = icu_normalize_utf8(icu().nfd, utf8, nfd) ? std::string_view(nfd) : std::string_view(utf8);
    if (result.size() > *outleft) {
        errno = E2BIG;
        return static_cast<size_t>(-1);
    }
    std::memcpy(*out, result.data(), result.size());
    *out += result.size();
    *outleft -= result.size();
    *in = ip;
    *inleft = il;
    if (r == static_cast<size_t>(-1)) errno = EINVAL;  // a cut-short character stays in the input
    return r;
}

// iconv: Bionic's (UTF-8 / 16 / 32, UCS-2 / 4, ASCII, Latin-1) plus UTF-8-MAC above; iconv_t is an opaque pointer in
// both. A code set Bionic does not know is logged with its pair; errno values (EILSEQ 84 -> 92) are translated.
void* darwin_iconv_open(const char* to, const char* from) {
    const bool to_mac = is_utf8_mac(to), from_mac = is_utf8_mac(from);
    if (to_mac || from_mac) {
        auto* m = new MacIconv();
        m->from_mac = from_mac;
        const char* other = from_mac ? to : from;
        if (!is_plain_utf8(other) && !is_utf8_mac(other)) {
            m->inner = from_mac ? ::iconv_open(other ? other : "", "UTF-8") : ::iconv_open("UTF-8", other ? other : "");
            if (m->inner == reinterpret_cast<iconv_t>(-1)) {
                const int err = errno;
                MLR_LOGW(kTag, "iconv_open(to '%s', from '%s') failed (errno %d): Bionic does not convert '%s'",
                         to ? to : "", from ? from : "", err, other ? other : "");
                delete m;
                errno = err;
                sync_darwin_errno_from_host();
                return reinterpret_cast<void*>(-1);
            }
        }
        if (to_mac && from_mac) m->from_mac = true;  // UTF-8-MAC -> UTF-8-MAC: composed, as Apple's libiconv does
        {
            std::lock_guard lock(g_mac_iconv_mtx);
            g_mac_iconv.insert(m);
        }
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "iconv_open(to '%s', from '%s'): %s with Android's ICU%s", to ? to : "", from ? from : "",
                     m->from_mac ? "composed (NFC)" : "decomposed (NFD)", icu().ok() ? "" : " (missing: unnormalized)");
        }
        return m;
    }
    iconv_t cd = ::iconv_open(to ? to : "", from ? from : "");
    if (cd == reinterpret_cast<iconv_t>(-1)) {
        const int err = errno;
        static std::atomic<uint32_t> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGW(kTag, "iconv_open(to '%s', from '%s') failed (errno %d): not a code set Bionic converts",
                     to ? to : "", from ? from : "", err);
        }
        errno = err;
        sync_darwin_errno_from_host();
    }
    return cd;
}
// Descriptors asked (iconvctl ICONV_SET_DISCARD_ILSEQ) to skip invalid input instead of stopping at it.
std::mutex g_iconv_discard_mtx;
std::unordered_set<void*> g_iconv_discard;
bool iconv_discards(void* cd) {
    std::lock_guard lock(g_iconv_discard_mtx);
    return g_iconv_discard.count(cd) != 0;
}

size_t darwin_iconv(void* cd, char** in, size_t* inleft, char** out, size_t* outleft) {
    MacIconv* m = find_mac_iconv(cd);
    auto once = [&] {
        return m ? mac_iconv(*m, in, inleft, out, outleft) : ::iconv(static_cast<iconv_t>(cd), in, inleft, out, outleft);
    };
    size_t r = once();
    // Discarding: an invalid byte is dropped and the conversion goes on, as Apple's libiconv does; the call then
    // succeeds unless something else stops it.
    if (r == static_cast<size_t>(-1) && errno == EILSEQ && in && *in && inleft && *inleft > 0 && iconv_discards(cd)) {
        size_t dropped = 0;
        while (r == static_cast<size_t>(-1) && errno == EILSEQ && *inleft > 0 && dropped < (1u << 20)) {
            ++*in;
            --*inleft;
            ++dropped;
            r = *inleft > 0 ? once() : 0;
        }
    }
    if (r == static_cast<size_t>(-1)) sync_darwin_errno_from_host();
    return r;
}

// iconvctl(cd, request, argument) of GNU / Apple libiconv, which Bionic does not have. Requests: 0 ICONV_TRIVIALP,
// 1/2 GET/SET_TRANSLITERATE, 3/4 GET/SET_DISCARD_ILSEQ. Transliteration is not available here: asking for it fails.
int darwin_iconvctl(void* cd, int request, int* arg) {
    if (!arg) { errno = EINVAL; sync_darwin_errno_from_host(); return -1; }
    switch (request) {
        case 0: *arg = 0; return 0;
        case 1: *arg = 0; return 0;
        case 2:
            if (*arg == 0) return 0;
            MLR_LOGW(kTag, "iconvctl(SET_TRANSLITERATE, 1): transliteration is not available here -> EINVAL");
            errno = EINVAL;
            sync_darwin_errno_from_host();
            return -1;
        case 3: *arg = iconv_discards(cd) ? 1 : 0; return 0;
        case 4: {
            std::lock_guard lock(g_iconv_discard_mtx);
            if (*arg) g_iconv_discard.insert(cd);
            else g_iconv_discard.erase(cd);
            return 0;
        }
        default:
            MLR_LOGW(kTag, "iconvctl request %d not known -> EINVAL", request);
            errno = EINVAL;
            sync_darwin_errno_from_host();
            return -1;
    }
}
int darwin_iconv_close(void* cd) {
    {
        std::lock_guard lock(g_iconv_discard_mtx);
        g_iconv_discard.erase(cd);
    }
    if (MacIconv* m = find_mac_iconv(cd)) {
        {
            std::lock_guard lock(g_mac_iconv_mtx);
            g_mac_iconv.erase(cd);
        }
        if (m->inner) ::iconv_close(m->inner);
        delete m;
        return 0;
    }
    const int r = ::iconv_close(static_cast<iconv_t>(cd));
    if (r != 0) sync_darwin_errno_from_host();
    return r;
}

// zlib: Android's libz.so (a public NDK library). z_stream, uLong and z_off_t are the same in both LP64 systems, and no
// function here takes a path, so a game's imports go straight to it; each init function checks the version and the
// stream size itself. The whole stream and buffer API at once: up to 0.2.98 only inflate was here, and Civilization VI
// 1.4.6, which writes its first save through deflate, spun in "deflate until avail_in is 0" with an unresolved deflate
// answering 0 - 128 KiB of growth a turn, some gigabytes in seconds, until the system killed the game.
// The gz* functions (files by path) are left out: they would need remap_darwin_path; a call to one is logged.
constexpr const char* kZlibFunctions[] = {
    "zlibVersion", "zlibCompileFlags", "zError", "get_crc_table",
    "deflateInit_", "deflateInit2_", "deflate", "deflateEnd", "deflateReset", "deflateBound", "deflateCopy",
    "deflateParams", "deflatePending", "deflatePrime", "deflateSetDictionary", "deflateGetDictionary",
    "deflateSetHeader", "deflateTune",
    "inflateInit_", "inflateInit2_", "inflate", "inflateEnd", "inflateReset", "inflateReset2", "inflateCopy",
    "inflateSync", "inflateMark", "inflatePrime", "inflateSetDictionary", "inflateGetDictionary", "inflateGetHeader",
    "inflateBackInit_", "inflateBack", "inflateBackEnd",
    "compress", "compress2", "compressBound", "uncompress", "uncompress2",
    "adler32", "adler32_z", "adler32_combine", "crc32", "crc32_z", "crc32_combine"};
uintptr_t g_stack_chk_guard = 0x595A4D3244323037ULL;
uint32_t g_mach_task_self = 0x103u;
FILE* g_stdinp = nullptr;
FILE* g_stdoutp = nullptr;
FILE* g_stderrp = nullptr;
fenv_t g_fe_dfl_env{};

// write_file_io_report's lines into the log (without their newline).
void log_io_report_line(const char* s) {
    const size_t n = std::strlen(s);
    MLR_LOGI("MLR_FS", "%.*s", static_cast<int>(n > 0 && s[n - 1] == '\n' ? n - 1 : n), s);
}

}  // namespace

// For the periodic "Process memory" log line: how many malloc() calls took the zero-filled path and their total size.
// darwin_fopen (darwin_errno_fs.cpp): a file opened for writing under a Library/Logs folder is the game's own log.
extern "C" void darwin_note_opened_file(FILE* f, const char* host_path, const char* mode) {
    if (!f || !host_path || !mode || (!std::strchr(mode, 'w') && !std::strchr(mode, 'a'))) return;
    const std::string p = host_path;
    // Also a Logs folder of the game's own under Application Support (Civilization VI 1.4.6:
    // ".../Firaxis Games/Sid Meier's Civilization VI/Logs/Net.log", Lua.log, ...), which is in the app's private
    // storage where the player cannot read it.
    if (p.find("/Library/Logs/") == std::string::npos &&
        (p.find("/Application Support/") == std::string::npos || p.find("/Logs/") == std::string::npos)) {
        return;
    }
    const size_t slash = p.rfind('/');
    std::lock_guard lock(g_game_log_mtx);
    auto [it, added] = g_game_logs.try_emplace(f);
    it->second.name = slash == std::string::npos ? p : p.substr(slash + 1);
    it->second.pending.clear();
    it->second.lines = 0;
    if (added) g_game_log_count.fetch_add(1, std::memory_order_release);
    MLR_LOGI(kGameLogTag, "%s: the game's own log; its lines follow with this tag (up to %u in a run)",
             it->second.name.c_str(), kGameLogMaxLines);
}

// The same for a log the game writes through a descriptor (open + write: Civilization VI's Logs/*.log). The map's key
// for a descriptor is a value no FILE* can have.
namespace {
FILE* fd_log_key(int fd) { return reinterpret_cast<FILE*>(~static_cast<uintptr_t>(static_cast<unsigned>(fd))); }
}  // namespace
extern "C" void darwin_note_opened_fd(int fd, const char* host_path, bool writing) {
    if (fd < 0 || !writing) return;
    darwin_note_opened_file(fd_log_key(fd), host_path, "w");
}
extern "C" void darwin_note_fd_written(int fd, const void* data, size_t n) {
    if (fd >= 0 && g_game_log_count.load(std::memory_order_acquire) != 0) game_log_mirror(fd_log_key(fd), data, n);
}
extern "C" void darwin_note_fd_closed(int fd) {
    if (fd >= 0) game_log_closed(fd_log_key(fd));
}

extern "C" void darwin_large_malloc_stats(uint64_t* count, uint64_t* bytes) {
    if (count) *count = g_large_malloc_count.load(std::memory_order_relaxed);
    if (bytes) *bytes = g_large_malloc_bytes.load(std::memory_order_relaxed);
}

extern "C" uint32_t darwin_mach_host_self();                                               // darwin_mach_host.cpp
extern "C" int darwin_host_statistics(uint32_t host, int flavor, uint32_t* info, uint32_t* count);
extern "C" int darwin_task_info(uint32_t task, int flavor, uint32_t* info, uint32_t* count);
struct DarwinMachTimespec {  // mach_timespec_t
    uint32_t tv_sec;
    int32_t tv_nsec;
};
extern "C" int darwin_host_statistics64(uint32_t host, int flavor, uint32_t* info, uint32_t* count);
extern "C" int darwin_host_get_clock_service(uint32_t host, int clock_id, uint32_t* clock_serv);
extern "C" int darwin_clock_get_time(uint32_t clock_serv, DarwinMachTimespec* out);
extern "C" int darwin_clock_sleep(uint32_t clock_serv, int sleep_type, DarwinMachTimespec sleep_time,
                                  DarwinMachTimespec* wakeup);
extern "C" int darwin_task_for_pid(uint32_t target, int pid, uint32_t* task, uint32_t self_task);
extern "C" void darwin_pthread_jit_write_protect_np(int enabled);                         // darwin_memory.cpp
extern "C" int darwin_pthread_jit_write_protect_supported_np();
extern "C" int darwin_pthread_attr_getstacksize(const DarwinPthreadAttr* attr, size_t* sz);  // darwin_threads.cpp
extern "C" int darwin_pthread_attr_getdetachstate(const DarwinPthreadAttr* attr, int* state);
extern "C" int darwin_pthread_getname_np(pthread_t thr, char* buf, size_t len);
extern "C" void darwin_rewinddir(void* dir);  // darwin_errno_fs.cpp
extern "C" char* darwin_mkdtemp(char* tmpl);
extern "C" char* darwin_mktemp(char* tmpl);
extern "C" char** darwin_backtrace_symbols(void* const* addrs, int n);  // darwin_sysctl_env.cpp

void register_darwin_symbols(
    loader::SymbolResolver& resolver,
    loader::DyldRuntime* dyld,
    const std::string& executable_path) {
    init_darwin_sys_context(dyld, executable_path);
    g_stdinp = stdin;
    g_stdoutp = stdout;
    g_stderrp = stderr;
    fegetenv(&g_fe_dfl_env);

    auto reg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("libSystem.B.dylib", name, reinterpret_cast<void*>(ptr));
    };

    // Runtime / TLS / ABI / Blocks
    reg("dyld_stub_binder", +[]() {
        MLR_LOGE(kTag, "Unexpected call to dyld_stub_binder (lazy bind should be eager)");
        std::abort();
    });
    reg("__tlv_bootstrap", &loader::machlator_tlv_bootstrap);
    reg("__tlv_atexit", &loader::machlator_tlv_atexit);
    reg("___chkstk_darwin", &darwin_chkstk_darwin);
    reg("___error", &darwin___error);
    reg("___stack_chk_guard", &g_stack_chk_guard);
    reg("___stack_chk_fail", +[]() { std::abort(); });
    reg("___assert_rtn", &darwin_assert_rtn);
    reg("__availability_version_check", &darwin_availability_version_check);
    reg("__NSGetExecutablePath", &darwin_NSGetExecutablePath);
    reg("__NSGetArgc", &darwin_NSGetArgc);
    reg("__NSGetArgv", &darwin_NSGetArgv);
    reg("__NSGetEnviron", &darwin_NSGetEnviron);
    reg("___stdinp", &g_stdinp);
    reg("___stdoutp", &g_stdoutp);
    reg("___stderrp", &g_stderrp);
    reg("__DefaultRuneLocale", &g_default_rune_locale);
    reg("__FE_DFL_ENV", &g_fe_dfl_env);
    reg("_mach_task_self_", &g_mach_task_self);
    // Host and task statistics (darwin_mach_host.cpp): Unreal Engine's memory figures.
    reg("_mach_host_self", &darwin_mach_host_self);
    reg("_host_statistics", &darwin_host_statistics);
    reg("_task_info", &darwin_task_info);
    reg("__NSConcreteGlobalBlock", darwin_NSConcreteGlobalBlock);
    reg("__NSConcreteStackBlock", darwin_NSConcreteStackBlock);
    reg("__NSConcreteMallocBlock", darwin_NSConcreteMallocBlock);
    reg("__Block_object_assign", &darwin_Block_object_assign);
    reg("__Block_object_dispose", &darwin_Block_object_dispose);
    reg("__dispatch_main_q", darwin_dispatch_main_q);

    // Memory
    reg("_mmap", &darwin_mmap);
    reg("_munmap", &darwin_munmap);
    reg("_mprotect", &darwin_mprotect);
    reg("_madvise", &darwin_madvise);
    reg("_malloc", &darwin_malloc);
    reg("_calloc", &std::calloc);
    reg("_realloc", &std::realloc);
    reg("_free", &std::free);
    reg("_posix_memalign", &posix_memalign);
    reg("_memset_pattern16", &darwin_memset_pattern16);
    reg("_bzero", &darwin_bzero);
    reg("_memchr", static_cast<void* (*)(void*, int, size_t)>(&std::memchr));
    reg("_memcmp", &std::memcmp);
    reg("_memcpy", &std::memcpy);
    reg("_memmove", &std::memmove);
    reg("_memset", &std::memset);
    reg("___memcpy_chk", &darwin_memcpy_chk);
    reg("___memmove_chk", &darwin_memmove_chk);
    reg("___memset_chk", &darwin_memset_chk);

    // Filesystem / POSIX IO
#if defined(__aarch64__)
    reg("_open", &mlr_darwin_open);
#else
    reg("_open", &darwin_open);
#endif
    // In the child's part of a fork (fork_in_place.hpp) a close or dup2 is the child arranging its own descriptors
    // before exec; here they are the game's, and stay. The tail calls keep the caller's address for darwin_close.
    reg("_close", &close_unless_fork_child);
    reg("_read", &read_unless_fork_child_waits);
    reg("_write", &darwin_write);
    reg("_pread", &darwin_pread);
    reg("_pwrite", &darwin_pwrite);
    reg("_lseek", &darwin_lseek);
    reg("_stat", &darwin_stat);
    reg("_lstat", &darwin_lstat);
    reg("_fstat", &darwin_fstat);
    reg("_fstatat", &darwin_fstatat);
    reg("_access", &darwin_access);
    reg("_mkdir", &darwin_mkdir);
    reg("_unlink", &darwin_unlink);
    reg("_rmdir", &darwin_rmdir);
    reg("_rename", &darwin_rename);
    reg("_chmod", &darwin_chmod);
    reg("_fchmodat", &darwin_fchmodat);
    reg("_fsync", &darwin_fsync);
    reg("_ftruncate", &darwin_ftruncate);
    reg("_truncate", &darwin_truncate);
    reg("_realpath$DARWIN_EXTSN", &darwin_realpath);
#if defined(__aarch64__)
    reg("_fcntl", &mlr_darwin_fcntl);
#else
    reg("_fcntl", &darwin_fcntl);
#endif
    reg("_opendir", &darwin_opendir);
    reg("_readdir", &darwin_readdir);
    reg("_readdir_r", &darwin_readdir_r);
    reg("_closedir", &darwin_closedir);
    reg("_dirfd", &darwin_dirfd);
    reg("_statvfs", &darwin_statvfs);
    reg("_strerror", &darwin_strerror);
    reg("_strerror_r", &darwin_strerror_r);
    reg("_getcwd", errno_synced<&getcwd, Fails::kNull>);
    // Logged: Unreal sets its working directory to its Binaries/Mac folder and then opens "../../../<Project>/..."
    // relative to it (Frostpunk 2 log 195939: the relative Paks folder was not found).
    reg("_chdir", +[](const char* path) -> int {
        if (in_fork_child()) {
            // The child of a fork choosing the folder of the program it is about to exec: the game stays where it is.
            MLR_LOGI("MLR_FS", "chdir('%s') in the child's part of fork: accepted, the game's own folder is not changed",
                     path ? path : "<null>");
            return 0;
        }
        const int rc = errno_synced<&chdir, Fails::kMinusOne>(path);
        const int e = errno;
        char cwd[512];
        // The caller as a game vm address (0 = outside the main executable): Frostpunk 2 changed to "/" (0.1.75).
        MLR_LOGI("MLR_FS", "chdir('%s') -> %d (errno=%d), cwd now '%s', called from game vm 0x%llx (%p)",
                 path ? path : "<null>", rc, rc ? e : 0, ::getcwd(cwd, sizeof(cwd)) ? cwd : "?",
                 static_cast<unsigned long long>(objc::game_vm_address(__builtin_return_address(0))),
                 __builtin_return_address(0));
        errno = e;
        return rc;
    });
    reg("_getenv", +[](const char* name) -> char* {
        char* v = std::getenv(name);
        if (name) {
            // Once per variable name (games ask for the same ones every frame); verbose logs keep every call.
            static std::mutex s_mtx;
            static std::unordered_set<std::string> s_seen;
            bool first = false;
            {
                std::lock_guard<std::mutex> lk(s_mtx);
                first = s_seen.size() < 256 && s_seen.insert(name).second;
            }
            if (first) {
                MLR_LOGI("MLR_CRT", "getenv('%s') -> '%s' (logged once per name)", name, v ? v : "<null>");
            } else {
                MLR_LOGD("MLR_CRT", "getenv('%s') -> '%s'", name, v ? v : "<null>");
            }
        }
        return v;
    });
    reg("_readlink", +[](const char* path, char* buf, size_t n) -> ssize_t {
        const ssize_t r = ::readlink(remap_darwin_path(path).c_str(), buf, n);
        if (r < 0) sync_darwin_errno_from_host();
        return r;
    });
    reg("_symlink", errno_synced<&symlink, Fails::kMinusOne>);
    reg("_link", errno_synced<&link, Fails::kMinusOne>);
    reg("_dirname", &dirname);
    reg("_basename", &basename);
    reg("_pathconf", errno_synced<&pathconf, Fails::kMinusOne>);
    reg("_pipe", +[](int* fds) -> int {
        const int r = errno_synced<&pipe, Fails::kMinusOne>(fds);
        if (r == 0 && fds) {
            guest_fd_adopt(fds[0]);
            guest_fd_adopt(fds[1]);
        }
        return r;
    });
    reg("_dup2", &dup2_unless_fork_child);

    // Stdio
    reg("_fopen", &darwin_fopen);
    reg("_freopen", errno_synced<&std::freopen, Fails::kNull>);
    reg("_fdopen", &darwin_fdopen);
    reg("_fclose", &darwin_fclose);
    reg("_fread", &darwin_fread);
    reg("_fwrite", &darwin_fwrite);
    reg("_fseek", errno_synced<&std::fseek, Fails::kMinusOne>);
    reg("_fseeko", errno_synced<&fseeko, Fails::kMinusOne>);
    reg("_ftell", errno_synced<&std::ftell, Fails::kMinusOne>);
    reg("_ftello", errno_synced<&ftello, Fails::kMinusOne>);
    reg("_fflush", errno_synced<&std::fflush, Fails::kMinusOne>);
    reg("_feof", &std::feof);
    reg("_ferror", &std::ferror);
    reg("_clearerr", &std::clearerr);
    reg("_rewind", &std::rewind);
    reg("_fgetc", errno_synced<&std::fgetc, Fails::kMinusOne>);
    reg("_getc", errno_synced<&std::getc, Fails::kMinusOne>);
    reg("_ungetc", errno_synced<&std::ungetc, Fails::kMinusOne>);
    reg("_fgets", errno_synced<&std::fgets, Fails::kNull>);
    reg("_fputc", errno_synced<&std::fputc, Fails::kMinusOne>);
    reg("_fputs", &darwin_fputs);
    reg("_fputws", errno_synced<&std::fputws, Fails::kMinusOne>);
    reg("_puts", errno_synced<&std::puts, Fails::kMinusOne>);
#if defined(__aarch64__)
    reg("_printf", &mlr_darwin_printf);
    reg("_vprintf", &mlr_vprintf_stk);
    reg("_wprintf", &mlr_darwin_wprintf);
    reg("_vwprintf", &mlr_vwprintf_stk);
    reg("_fprintf", &mlr_darwin_fprintf);
    reg("_vfprintf", &mlr_vfprintf_stk);
    reg("_sprintf", &mlr_darwin_sprintf);
    reg("_vsprintf", &mlr_vsprintf_stk);
    reg("_snprintf", &mlr_darwin_snprintf);
    reg("_vsnprintf", &mlr_vsnprintf_stk);
    reg("_sscanf", &mlr_darwin_sscanf);
    reg("_fscanf", &mlr_darwin_fscanf);
    reg("_vfscanf", &mlr_vfscanf_stk);
    reg("_vsscanf", &mlr_vsscanf_stk);
    reg("_vswprintf", &mlr_vswprintf_stk);
    reg("_swprintf", &mlr_darwin_swprintf);  // Civilization VI 1.4.6 (unresolved until 0.2.89)
    reg("_fileno", &darwin_fileno);
    reg("_perror", &darwin_perror);
    reg("_remove", errno_synced<static_cast<int (*)(const char*)>(&std::remove), Fails::kMinusOne>);
    reg("_setbuf", &std::setbuf);
    reg("_setvbuf", errno_synced<&std::setvbuf, Fails::kNonZero>);
    reg("___sprintf_chk", &mlr_darwin_sprintf_chk);
    reg("___vsprintf_chk", &mlr_vsprintf_chk_stk);
    reg("___snprintf_chk", &mlr_darwin_snprintf_chk);
    reg("___vsnprintf_chk", &mlr_vsnprintf_chk_stk);
    reg("_asprintf", &mlr_darwin_asprintf);
    reg("_vasprintf", &mlr_vasprintf_stk);
#else
    reg("_printf", &std::printf);
    reg("_fprintf", &std::fprintf);
    reg("_vfprintf", &std::vfprintf);
    reg("_sprintf", &std::sprintf);
    reg("_snprintf", &std::snprintf);
    reg("_vsnprintf", &std::vsnprintf);
    reg("_sscanf", &std::sscanf);
    reg("_vsscanf", &std::vsscanf);
    reg("_vswprintf", &std::vswprintf);
    reg("_fileno", &darwin_fileno);
    reg("_perror", &darwin_perror);
    reg("_remove", errno_synced<static_cast<int (*)(const char*)>(&std::remove), Fails::kMinusOne>);
    reg("_setbuf", &std::setbuf);
    reg("_setvbuf", errno_synced<&std::setvbuf, Fails::kNonZero>);
    reg("___sprintf_chk", &darwin_sprintf_chk);
#endif

    // Strings / Ctype / Locale / Process
    reg("___maskrune", &darwin_maskrune);
    reg("___tolower", &darwin_tolower);
    reg("___toupper", &darwin_toupper);
    reg("___strcpy_chk", &darwin_strcpy_chk);
    reg("___strncpy_chk", &darwin_strncpy_chk);
    reg("___strcat_chk", &darwin_strcat_chk);
    reg("_strcasecmp", &strcasecmp);
    reg("_strncasecmp", &strncasecmp);
    reg("_strcat", &std::strcat);
    reg("_strncat", &std::strncat);
    reg("_strchr", static_cast<char* (*)(char*, int)>(&std::strchr));
    reg("_strrchr", static_cast<char* (*)(char*, int)>(&std::strrchr));
    reg("_strcmp", &std::strcmp);
    reg("_strncmp", &std::strncmp);
    reg("_strcpy", &std::strcpy);
    reg("_strncpy", &std::strncpy);
    reg("_strdup", errno_synced<&strdup, Fails::kNull>);
    reg("_strlen", &std::strlen);
    reg("_strnlen", &strnlen);
    reg("_strcspn", &std::strcspn);
    reg("_strspn", &std::strspn);
    reg("_strpbrk", static_cast<char* (*)(char*, const char*)>(&std::strpbrk));
    reg("_strstr", static_cast<char* (*)(char*, const char*)>(&std::strstr));
    reg("_strtok", &std::strtok);
    reg("_strtok_r", &strtok_r);
    reg("_strtod", errno_synced<&std::strtod, Fails::kErrnoSet>);
    reg("_strtod_l", errno_synced<&strtod_l, Fails::kErrnoSet>);
    // macOS arm64: long double is double.
    reg("_strtold", errno_synced<&std::strtod, Fails::kErrnoSet>);
    reg("_strtold_l", errno_synced<&strtod_l, Fails::kErrnoSet>);
    reg("_wcstold", errno_synced<&std::wcstod, Fails::kErrnoSet>);
    reg("_wcstof", errno_synced<&std::wcstof, Fails::kErrnoSet>);
    reg("_wcstoul", errno_synced<&std::wcstoul, Fails::kErrnoSet>);
    reg("_wcstoll", errno_synced<&std::wcstoll, Fails::kErrnoSet>);
    reg("_wcstoull", errno_synced<&std::wcstoull, Fails::kErrnoSet>);
    reg("_strtof", errno_synced<&std::strtof, Fails::kErrnoSet>);
    reg("_strtol", errno_synced<&std::strtol, Fails::kErrnoSet>);
    reg("_strtoll", errno_synced<&std::strtoll, Fails::kErrnoSet>);
    reg("_strtoul", errno_synced<&std::strtoul, Fails::kErrnoSet>);
    reg("_strtoull", errno_synced<&std::strtoull, Fails::kErrnoSet>);
    reg("_atof", &std::atof);
    reg("_atoi", &std::atoi);
    reg("_atol", &std::atol);
    reg("_qsort", &std::qsort);
    reg("_rand", &std::rand);
    reg("_arc4random", &arc4random);
    // Plain C library functions a UE 5 game imports beside the ones here (Palworld, log 20261206_111717: each was an
    // "UNRESOLVED import"). None takes or returns a structure whose layout differs between macOS and Android.
    reg("_atoll", &std::atoll);
    reg("_arc4random_buf", &arc4random_buf);
    reg("_getentropy", +[](void* buf, size_t n) -> int {
        if (n > 256) return -1;  // macOS refuses more than 256 bytes a call
        arc4random_buf(buf, n);
        return 0;
    });
    reg("_wmemchr", +[](const wchar_t* s, wchar_t c, size_t n) -> const wchar_t* { return std::wmemchr(s, c, n); });
    reg("_getpagesize", +[]() -> int { return getpagesize(); });
    reg("_getdtablesize", +[]() -> int { return static_cast<int>(sysconf(_SC_OPEN_MAX)); });
    reg("_memset_s", +[](void* s, size_t smax, int c, size_t n) -> int {
        if (!s || n > smax) return 22;  // EINVAL (the same number on both systems)
        volatile unsigned char* p = static_cast<volatile unsigned char*>(s);
        for (size_t i = 0; i < n; ++i) p[i] = static_cast<unsigned char>(c);
        return 0;
    });
    reg("___strncat_chk", +[](char* dst, const char* src, size_t n, size_t) -> char* { return std::strncat(dst, src, n); });
    reg("___powisf2", +[](float a, int b) -> float { return __builtin_powif(a, b); });
    reg("_close$NOCANCEL", &darwin_close);
    reg("_setenv", +[](const char* name, const char* value, int overwrite) -> int { return ::setenv(name, value, overwrite) == 0 ? 0 : -1; });
    reg("_unsetenv", +[](const char* name) -> int { return ::unsetenv(name) == 0 ? 0 : -1; });
    reg("_putenv", +[](char* s) -> int { return ::putenv(s) == 0 ? 0 : -1; });
    reg("_wcslen", &std::wcslen);
    reg("_wcstombs", &std::wcstombs);
    // The locale argument is left out: multibyte text is UTF-8 in every locale here, as in a Mac's UTF-8 ones.
    reg("_wcstombs_l", +[](char* d, const wchar_t* s, size_t n, void*) -> size_t { return std::wcstombs(d, s, n); });
    reg("_mbstowcs_l", +[](wchar_t* d, const char* s, size_t n, void*) -> size_t { return std::mbstowcs(d, s, n); });
    reg("_wmemset", &std::wmemset);
    reg("_ldiv", +[](long a, long b) -> std::ldiv_t { return std::ldiv(a, b); });
    reg("_fnmatch", &fnmatch);
    reg("_setlocale", errno_synced<&setlocale, Fails::kNull>);
    reg("_newlocale", errno_synced<&newlocale, Fails::kNull>);
    reg("_freelocale", &freelocale);
    reg("_localeconv", &localeconv);
    reg("_abort", &std::abort);
    reg("_exit", +[](int code) {
        end_fork_child_on_exit("exit", code);  // the child's part of a fork ends here, the process does not
        MLR_LOGW("MLR_CRT", "Guest called exit(%d) from %p", code, __builtin_return_address(0));
        {
            // Who decided to quit: the frame-pointer chain above the call (return addresses as the game's own
            // addresses, like the line above). Civilization VI 1.4.6 left a game it had just loaded through exit(0).
            char chain[512];
            size_t at = 0;
            auto* fp = static_cast<uintptr_t*>(__builtin_frame_address(0));
            const uintptr_t lo = reinterpret_cast<uintptr_t>(fp);
            for (int k = 0; k < 16 && fp; ++k) {
                const uintptr_t f = reinterpret_cast<uintptr_t>(fp);
                if (f < lo || f >= lo + (1u << 20) || (f & 7) != 0) break;
                const uintptr_t ret = fp[1];
                if (!ret) break;
                const int w = std::snprintf(chain + at, sizeof(chain) - at, " < 0x%llx", static_cast<unsigned long long>(ret));
                if (w <= 0 || static_cast<size_t>(w) >= sizeof(chain) - at) break;
                at += static_cast<size_t>(w);
                if (fp[0] <= f) break;
                fp = reinterpret_cast<uintptr_t*>(fp[0]);
            }
            chain[at] = '\0';
            MLR_LOGW("MLR_CRT", "exit(%d) call chain:%s", code, chain);
        }
        if (code == 173) {
            // 173 is macOS's "this App Store app has no valid receipt" (on a Mac the system then fetches a new receipt
            // from the App Store and starts the app again). DRM-free: the receipt and the Mac's address cannot be
            // transferred when the game is run from a PC, so the check is bypassed — exit(173) returns and the game
            // goes on as though the receipt were valid.
            MLR_LOGI("MLR_CRT", "exit(173): Mac App Store receipt check bypassed (DRM-free). The game continues");
            return;
        }
        write_file_io_report(&log_io_report_line, false);  // one line: read errors of this run
        // The logger writes from its own thread; without this the line (and the ones before it) can be lost when the
        // process ends, and a run that the game ended itself looks like a silent kill.
        machlator::flush_log();
        guest_exit(code);
    });
    // _exit(code): ends the process at once, without atexit handlers or stdio flushing (Control imports it).
    reg("__exit", +[](int code) {
        end_fork_child_on_exit("_exit", code);
        MLR_LOGW("MLR_CRT", "Guest called _exit(%d) from %p", code, __builtin_return_address(0));
        if (code == 173) {
            MLR_LOGI("MLR_CRT", "_exit(173): Mac App Store receipt check bypassed (DRM-free). The game continues");
            return;
        }
        write_file_io_report(&log_io_report_line, false);
        machlator::flush_log();
        ::_exit(code);
    });
    reg("_atexit", +[](void (*func)()) -> int {
        return guest_cxa_atexit([](void* f) { reinterpret_cast<void (*)()>(f)(); }, reinterpret_cast<void*>(func), nullptr);
    });
    reg("_popen", +[](const char* cmd, const char*) -> FILE* {
        if (cmd && (std::strstr(cmd, "SPDisplaysDataType") || std::strstr(cmd, "system_profiler"))) {
            static const char kResp[] = "      Chipset Model: Apple M2 Max\n";
            return ::fmemopen(const_cast<char*>(kResp), sizeof(kResp) - 1, "r");
        }
        return ::fmemopen(const_cast<char*>(""), 0, "r");
    });
    reg("_pclose", +[](FILE* f) -> int { return f ? ::fclose(f) : -1; });
    reg("_utime", +[](const char*, const void*) -> int { return 0; });
    reg("_syscall", +[](long n) -> long {
        MLR_LOGW(kTag, "Unimplemented Darwin syscall(%ld)", n);
        return -1;
    });
    reg("_getpid", &getpid);
    reg("_getuid", &getuid);
    reg("_geteuid", &geteuid);
    reg("_getgid", &getgid);
    reg("_getegid", &getegid);
    reg("_getpwuid_r", &darwin_getpwuid_r);
    reg("_getlogin", &darwin_getlogin);
    reg("_sleep", &sleep);
    reg("_usleep", errno_synced<&usleep, Fails::kMinusOne>);
    reg("_nanosleep", errno_synced<&nanosleep, Fails::kMinusOne>);
    reg("_time", errno_synced<&std::time, Fails::kMinusOne>);
    reg("_gettimeofday", errno_synced<&gettimeofday, Fails::kMinusOne>);
    reg("_gmtime", errno_synced<&std::gmtime, Fails::kNull>);
    reg("_gmtime_r", errno_synced<&gmtime_r, Fails::kNull>);
    reg("_localtime", errno_synced<&std::localtime, Fails::kNull>);
    reg("_localtime_r", errno_synced<&localtime_r, Fails::kNull>);
    reg("_mktime", errno_synced<&std::mktime, Fails::kMinusOne>);
    reg("_timegm", errno_synced<&timegm, Fails::kMinusOne>);
    reg("_strftime", &std::strftime);
    reg("_wcsftime", &std::wcsftime);  // struct tm is the same on both systems
    reg("_tzset", &tzset);
    reg("_tzname", tzname);
    reg("_timezone", &timezone);

    // Math
    reg("___sincos_stret", &darwin_sincos_stret);
    reg("___sincosf_stret", &darwin_sincosf_stret);
    reg("___exp10", &darwin_exp10);
    reg("___exp10f", &darwin_exp10f);
    reg("_acos", static_cast<double (*)(double)>(&std::acos));
    reg("_acosf", &std::acosf);
    reg("_asin", static_cast<double (*)(double)>(&std::asin));
    reg("_asinf", &std::asinf);
    reg("_atan", static_cast<double (*)(double)>(&std::atan));
    reg("_atanf", &std::atanf);
    reg("_atan2", static_cast<double (*)(double, double)>(&std::atan2));
    reg("_atan2f", &std::atan2f);
    reg("_cos", static_cast<double (*)(double)>(&std::cos));
    reg("_cosf", &std::cosf);
    reg("_sin", static_cast<double (*)(double)>(&std::sin));
    reg("_sinf", &std::sinf);
    reg("_tan", static_cast<double (*)(double)>(&std::tan));
    reg("_tanf", &std::tanf);
    reg("_exp", static_cast<double (*)(double)>(&std::exp));
    reg("_expf", &std::expf);
    reg("_exp2", static_cast<double (*)(double)>(&std::exp2));
    reg("_exp2f", &std::exp2f);
    reg("_log", static_cast<double (*)(double)>(&std::log));
    reg("_logf", &std::logf);
    reg("_log2", static_cast<double (*)(double)>(&std::log2));
    reg("_log2f", &std::log2f);
    reg("_log10", static_cast<double (*)(double)>(&std::log10));
    reg("_log10f", &std::log10f);
    reg("_pow", static_cast<double (*)(double, double)>(&std::pow));
    reg("_powf", &std::powf);
    reg("_expm1", static_cast<double (*)(double)>(&std::expm1));
    reg("_expm1f", &::expm1f);
    reg("_log1pf", &::log1pf);
    reg("_erf", static_cast<double (*)(double)>(&::erf));
    reg("_erfc", static_cast<double (*)(double)>(&::erfc));
    reg("_erff", &::erff);
    reg("_erfcf", &::erfcf);
    reg("_hypotf", +[](float a, float b) -> float { return std::hypot(a, b); });
    reg("_tanhf", +[](float a) -> float { return std::tanh(a); });
    reg("_logbf", +[](float a) -> float { return std::logb(a); });
    reg("_nextafterf", +[](float a, float b) -> float { return std::nextafter(a, b); });
    reg("_nan", +[](const char* tag) -> double { return std::nan(tag ? tag : ""); });
    reg("_cbrtf", &std::cbrtf);
    reg("_fmod", static_cast<double (*)(double, double)>(&std::fmod));
    reg("_fmodf", &std::fmodf);
    reg("_modf", static_cast<double (*)(double, double*)>(&std::modf));
    reg("_modff", &std::modff);
    reg("_frexp", static_cast<double (*)(double, int*)>(&std::frexp));
    reg("_ldexp", static_cast<double (*)(double, int)>(&std::ldexp));
    reg("_ldexpf", &std::ldexpf);
    reg("_remainderf", &std::remainderf);
    reg("_nanf", &nanf);
    reg("_div", static_cast<div_t (*)(int, int)>(&std::div));
    reg("___powidf2", +[](double a, int b) -> double { return std::pow(a, static_cast<double>(b)); });
#if defined(__SIZEOF_INT128__)
    reg("___udivti3", +[](unsigned __int128 a, unsigned __int128 b) -> unsigned __int128 { return b ? (a / b) : 0; });
    reg("___floattidf", +[](__int128 a) -> double { return static_cast<double>(a); });
#endif
    reg("_fegetenv", &fegetenv);
    reg("_fesetenv", &fesetenv);
    // Control (Northlight, 0.1.58 log 150033): libm and libc functions the UE games never imported (their compilers
    // inline them). Same signatures and value layouts on both systems. The arm64 FPCR / FPSR bits behind FE_* rounding
    // modes and exception flags are the architecture's, so Darwin's constants equal Bionic's.
    reg("_ceil", static_cast<double (*)(double)>(&std::ceil));
    reg("_ceilf", &std::ceilf);
    reg("_floor", static_cast<double (*)(double)>(&std::floor));
    reg("_floorf", &std::floorf);
    reg("_sqrt", static_cast<double (*)(double)>(&std::sqrt));
    reg("_sqrtf", &std::sqrtf);
    reg("_fabs", static_cast<double (*)(double)>(&std::fabs));
    reg("_trunc", static_cast<double (*)(double)>(&std::trunc));
    reg("_round", static_cast<double (*)(double)>(&std::round));
    reg("_roundf", &std::roundf);
    reg("_nearbyint", static_cast<double (*)(double)>(&std::nearbyint));
    reg("_nearbyintf", &std::nearbyintf);
    reg("_remainder", static_cast<double (*)(double, double)>(&std::remainder));
    reg("_hypot", static_cast<double (*)(double, double)>(&std::hypot));
    reg("_cbrt", static_cast<double (*)(double)>(&std::cbrt));
    reg("_log1p", static_cast<double (*)(double)>(&std::log1p));
    reg("_acosh", static_cast<double (*)(double)>(&std::acosh));
    reg("_asinh", static_cast<double (*)(double)>(&std::asinh));
    reg("_atanh", static_cast<double (*)(double)>(&std::atanh));
    reg("_cosh", static_cast<double (*)(double)>(&std::cosh));
    reg("_coshf", &std::coshf);
    reg("_sinh", static_cast<double (*)(double)>(&std::sinh));
    reg("_sinhf", &std::sinhf);
    reg("_tanh", static_cast<double (*)(double)>(&std::tanh));
    reg("_nextafter", static_cast<double (*)(double, double)>(&std::nextafter));
    reg("_frexpf", &std::frexpf);
    reg("___isfinited", +[](double x) -> int { return std::isfinite(x) ? 1 : 0; });
    reg("_feclearexcept", &feclearexcept);
    reg("_fetestexcept", &fetestexcept);
    reg("_fegetround", &fegetround);
    reg("_fesetround", &fesetround);
#if defined(__SIZEOF_INT128__)
    reg("___divti3", +[](__int128 a, __int128 b) -> __int128 { return b ? (a / b) : 0; });
#endif
    reg("_bsearch", &std::bsearch);
    reg("_rand_r", &rand_r);
    reg("_random", &random);
    reg("_srand", &std::srand);
    reg("_srandomdev", +[]() { uint32_t s = arc4random(); srandom(s); });
    reg("_putchar", &std::putchar);
    // BSD index / rindex (strings.h) = strchr / strrchr. Bionic exports neither, and the name was found elsewhere:
    // Valve's libsteam_api.dylib finds the client's folder with rindex(path, '/'), got NULL and refused its own path
    // ("steam path (...) missing directory separator", Soulstone Survivors in Steam mode, 0.2.37 log 235452).
    reg("_index", +[](const char* s, int c) -> const char* { return std::strchr(s, c); });
    reg("_rindex", +[](const char* s, int c) -> const char* { return std::strrchr(s, c); });
    reg("_strnstr", +[](const char* s, const char* find, size_t n) -> const char* {
        const size_t fl = std::strlen(find);
        if (fl == 0) return s;
        for (size_t i = 0; i + fl <= n && s[i]; ++i) {
            if (std::strncmp(s + i, find, fl) == 0) return s + i;
        }
        return nullptr;
    });
    reg("___strlcpy_chk", +[](char* d, const char* s, size_t n, size_t) -> size_t { return strlcpy(d, s, n); });
    reg("___strlcat_chk", +[](char* d, const char* s, size_t n, size_t) -> size_t { return strlcat(d, s, n); });
    reg("_wcscmp", &std::wcscmp);
    reg("_wcsncmp", &std::wcsncmp);
    reg("_wcscpy", &std::wcscpy);
    reg("_wcsncpy", &std::wcsncpy);
    // Civilization VI 1.4.6 (Aspyr): unresolved up to 0.2.72. wchar_t is 32-bit on both sides, the structs and the
    // results are the same as Bionic's.
    reg("_wcscat", +[](wchar_t* d, const wchar_t* s) -> wchar_t* { return std::wcscat(d, s); });
    reg("_wcschr", +[](const wchar_t* s, wchar_t c) -> const wchar_t* { return std::wcschr(s, c); });
    reg("_wcsrchr", +[](const wchar_t* s, wchar_t c) -> const wchar_t* { return std::wcsrchr(s, c); });
    reg("_wcsstr", +[](const wchar_t* s, const wchar_t* f) -> const wchar_t* { return std::wcsstr(s, f); });
    reg("_wcspbrk", +[](const wchar_t* s, const wchar_t* a) -> const wchar_t* { return std::wcspbrk(s, a); });
    reg("_wcslcpy", +[](wchar_t* d, const wchar_t* s, size_t n) -> size_t { return wcslcpy(d, s, n); });
    reg("_strlcat", +[](char* d, const char* s, size_t n) -> size_t { return strlcat(d, s, n); });
    reg("_strcoll", +[](const char* a, const char* b) -> int { return std::strcoll(a, b); });
    reg("_strtoumax", errno_synced<&std::strtoumax, Fails::kErrnoSet>);
    reg("_lldiv", +[](long long a, long long b) -> std::lldiv_t { return std::lldiv(a, b); });
    // memset_pattern4: fills len bytes with the 4-byte pattern, the last copy cut short.
    reg("_memset_pattern4", +[](void* dst, const void* pattern, size_t len) {
        auto* d = static_cast<uint8_t*>(dst);
        const auto* p = static_cast<const uint8_t*>(pattern);
        for (size_t i = 0; i < len; ++i) d[i] = p[i & 3];
    });
    reg("_wmemcmp", &std::wmemcmp);
    reg("_wcstod", +[](const wchar_t* s, wchar_t** e) -> double { return std::wcstod(s, e); });
    reg("_wcstol", +[](const wchar_t* s, wchar_t** e, int b) -> long { return std::wcstol(s, e, b); });
    reg("_wctob", &std::wctob);
    // mbstate_t is 128 bytes on Darwin and 8 on Bionic: the guest's larger object holds Bionic's at its start.
    reg("_wctomb", &std::wctomb);
    reg("_mbtowc", &std::mbtowc);
    reg("_mbstowcs", &std::mbstowcs);
    reg("_wcrtomb", errno_synced<&std::wcrtomb, Fails::kMinusOne>);
    reg("_mbrtowc", errno_synced<&std::mbrtowc, Fails::kErrnoSet>);
    reg("_mbsrtowcs", +[](wchar_t* d, const char** s, size_t n, mbstate_t* ps) -> size_t { return std::mbsrtowcs(d, s, n, ps); });
    reg("_wcsrtombs", +[](char* d, const wchar_t** s, size_t n, mbstate_t* ps) -> size_t { return std::wcsrtombs(d, s, n, ps); });
    // Control (0.1.60 log 155322): called at start, each was a logging stub answering 0 without writing its result.
    // The game's pthread_t is the host's (darwin_threads), so a thread's id is its kernel tid.
    reg("_pthread_threadid_np", +[](pthread_t t, uint64_t* id) -> int {
        if (!id) return 22;  // EINVAL
        const pthread_t h = guest_to_host(t);
        if (t != 0 && h == 0) return 3;  // ESRCH: the thread is gone
        *id = static_cast<uint64_t>(h == 0 || pthread_equal(h, pthread_self()) ? gettid() : pthread_gettid_np(h));
        return 0;
    });
    // Darwin clock ids, as darwin_clock_gettime; the value in nanoseconds, 0 on an unknown clock.
    reg("_clock_gettime_nsec_np", +[](int clk) -> uint64_t {
        DarwinTimespec ts{};
        if (darwin_clock_gettime(clk, &ts) != 0) return 0;
        return static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL + static_cast<uint64_t>(ts.tv_nsec);
    });
    // mkpath_np: mkdir -p; returns 0 or the error number (not -1 + errno), EEXIST when the whole path already existed.
    reg("_mkpath_np", +[](const char* path, mode_t mode) -> int {
        if (!path || !*path) return 2;  // ENOENT
        std::string p(path);
        bool made = false;
        for (size_t i = 1; i <= p.size(); ++i) {
            if (i != p.size() && p[i] != '/') continue;
            const std::string part = p.substr(0, i);
            if (darwin_mkdir(part.c_str(), mode) == 0) {
                made = true;
            } else if (*darwin_errno_ptr() != 17 /*EEXIST*/) {
                return *darwin_errno_ptr();
            }
        }
        return made ? 0 : 17;
    });
    reg("_realpath", &darwin_realpath);
    reg("_umask", &umask);
    reg("_getpwnam", +[](const char*) -> void* { return nullptr; });  // no user database
    reg("_wait", +[](int*) -> int { *darwin_errno_ptr() = 10; return -1; });  // ECHILD: no child processes
    reg("_wait4", +[](int, int*, int, void*) -> int { *darwin_errno_ptr() = 10; return -1; });
    reg("_proc_pid_rusage", +[](int, int, void*) -> int { *darwin_errno_ptr() = 45; return -1; });  // ENOTSUP
    // msync: MS_ASYNC 1 and MS_INVALIDATE 2 are the same; Darwin MS_SYNC is 0x10, Linux 4.
    reg("_msync", +[](void* addr, size_t len, int flags) -> int {
        int lf = flags & 3;
        if (flags & 0x10) lf |= MS_SYNC;
        if (::msync(addr, len, lf) == 0) return 0;
        sync_darwin_errno_from_host();
        return -1;
    });
    // posix_madvise: the five POSIX advice values are the same numbers; DONTNEED keeps the contents on Darwin.
    reg("_posix_madvise", +[](void* addr, size_t len, int advice) -> int {
        if (advice == 4) return 0;
        return ::posix_madvise(addr, len, advice);
    });
    // The _l forms: locale_t differs between the systems; numbers are read in the C locale, as games ask for.
    reg("_strtof_l", +[](const char* s, char** e, void*) -> float { return std::strtof(s, e); });
    reg("_strtoll_l", +[](const char* s, char** e, int b, void*) -> long long { return std::strtoll(s, e, b); });
    reg("_strtoull_l", +[](const char* s, char** e, int b, void*) -> unsigned long long { return std::strtoull(s, e, b); });
    // strsignal: Darwin's signal numbers differ above 15; the text only names the number.
    reg("_strsignal", +[](int sig) -> const char* {
        static thread_local char buf[32];
        std::snprintf(buf, sizeof(buf), "Signal %d", sig);
        return buf;
    });

    // Threads, Sync, Mach Time, Dispatch
    reg("_pthread_mutexattr_init", &darwin_pthread_mutexattr_init);
    reg("_pthread_mutexattr_destroy", &darwin_pthread_mutexattr_destroy);
    reg("_pthread_mutexattr_settype", &darwin_pthread_mutexattr_settype);
    reg("_pthread_mutexattr_setprotocol", &darwin_pthread_mutexattr_setprotocol);
    reg("_pthread_mutex_init", &darwin_pthread_mutex_init);
    reg("_pthread_mutex_destroy", &darwin_pthread_mutex_destroy);
    reg("_pthread_mutex_lock", &darwin_pthread_mutex_lock);
    reg("_pthread_mutex_trylock", &darwin_pthread_mutex_trylock);
    reg("_pthread_mutex_unlock", &darwin_pthread_mutex_unlock);
    reg("_pthread_condattr_init", &darwin_pthread_condattr_init);
    reg("_pthread_condattr_destroy", &darwin_pthread_condattr_destroy);
    reg("_pthread_cond_init", &darwin_pthread_cond_init);
    reg("_pthread_cond_destroy", &darwin_pthread_cond_destroy);
    reg("_pthread_cond_wait", &darwin_pthread_cond_wait);
    reg("_pthread_cond_timedwait", &darwin_pthread_cond_timedwait);
    reg("_pthread_cond_timedwait_relative_np", &darwin_pthread_cond_timedwait_relative_np);
    reg("_pthread_cond_signal", &darwin_pthread_cond_signal);
    reg("_pthread_cond_broadcast", &darwin_pthread_cond_broadcast);
    reg("_pthread_rwlock_init", &darwin_pthread_rwlock_init);
    reg("_pthread_rwlock_destroy", &darwin_pthread_rwlock_destroy);
    reg("_pthread_rwlock_rdlock", &darwin_pthread_rwlock_rdlock);
    reg("_pthread_rwlock_wrlock", &darwin_pthread_rwlock_wrlock);
    reg("_pthread_rwlock_unlock", &darwin_pthread_rwlock_unlock);
    reg("_pthread_once", &darwin_pthread_once);
    reg("_pthread_attr_init", &darwin_pthread_attr_init);
    reg("_pthread_attr_destroy", &darwin_pthread_attr_destroy);
    reg("_pthread_attr_setstacksize", &darwin_pthread_attr_setstacksize);
    reg("_pthread_attr_setdetachstate", &darwin_pthread_attr_setdetachstate);
    reg("_pthread_attr_setinheritsched", &darwin_pthread_attr_setinheritsched);
    reg("_pthread_attr_getinheritsched", &darwin_pthread_attr_getinheritsched);
    reg("_pthread_attr_setscope", &darwin_pthread_attr_setscope);
    reg("_pthread_attr_setschedpolicy", &darwin_pthread_attr_setschedpolicy);
    reg("_pthread_attr_setschedparam", &darwin_pthread_attr_setschedparam);
    reg("_pthread_attr_getschedparam", &darwin_pthread_attr_getschedparam);
    reg("_pthread_setschedparam", &darwin_pthread_setschedparam);
    reg("_pthread_create", &darwin_pthread_create);
    reg("_pthread_join", &darwin_pthread_join);
    reg("_pthread_cancel", &darwin_pthread_cancel);
    reg("_pthread_detach", &darwin_pthread_detach);
    reg("_pthread_exit", &darwin_pthread_exit);
    reg("_pthread_self", &darwin_pthread_self);
    reg("_pthread_equal", &darwin_pthread_equal);
    reg("_pthread_key_create", &darwin_pthread_key_create);
    reg("_pthread_key_delete", &darwin_pthread_key_delete);
    reg("_pthread_getspecific", &darwin_pthread_getspecific);
    reg("_pthread_setspecific", &darwin_pthread_setspecific);
    reg("_pthread_setname_np", &darwin_pthread_setname_np);
    reg("_pthread_set_qos_class_self_np", &darwin_pthread_set_qos_class_self_np);
    reg("_pthread_mach_thread_np", &darwin_pthread_mach_thread_np);
    // Counted, and staged under the D2 experiment (darwin_threads.cpp, thread_policy.hpp); plain sched_yield otherwise.
    reg("_sched_yield", &darwin_sched_yield);
    reg("_sched_get_priority_max", &darwin_sched_get_priority_max);
    reg("_sched_get_priority_min", &darwin_sched_get_priority_min);

    reg("_os_unfair_lock_lock_with_flags", &darwin_os_unfair_lock_lock_with_flags);
    // The public name of the same call (os/lock.h, macOS 15): the options are the same bits as the private "flags".
    reg("_os_unfair_lock_lock_with_options", &darwin_os_unfair_lock_lock_with_flags);
    reg("_os_unfair_lock_trylock", &darwin_os_unfair_lock_trylock);
    reg("_os_unfair_lock_unlock", &darwin_os_unfair_lock_unlock);
    reg("_os_sync_wait_on_address", &darwin_os_sync_wait_on_address);
    reg("_os_sync_wake_by_address_any", &darwin_os_sync_wake_by_address_any);
    reg("_os_sync_wake_by_address_all", &darwin_os_sync_wake_by_address_all);
    reg("_mach_absolute_time", &darwin_mach_absolute_time);
    // Palworld (0.1.60): looked up weakly, null. The same clock in this runtime (it also runs during sleep is the only
    // difference on Darwin; the game is not running then).
    reg("_mach_continuous_time", &darwin_mach_absolute_time);
    reg("_mach_timebase_info", &darwin_mach_timebase_info);
    reg("_clock_gettime", &darwin_clock_gettime);
    reg("_clock_getres", &darwin_clock_getres);
    reg("_semaphore_create", &darwin_mach_semaphore_create);
    reg("_semaphore_destroy", &darwin_mach_semaphore_destroy);
    reg("_semaphore_signal", &darwin_mach_semaphore_signal);
    reg("_semaphore_signal_all", &darwin_mach_semaphore_signal_all);
    reg("_semaphore_timedwait", &darwin_mach_semaphore_timedwait);
    reg("_pthread_rwlock_tryrdlock", &darwin_pthread_rwlock_tryrdlock);
    reg("_pthread_rwlock_trywrlock", &darwin_pthread_rwlock_trywrlock);
    reg("_semaphore_wait", &darwin_mach_semaphore_wait);
    reg("_thread_policy_set", &darwin_thread_policy_set);

    reg("_dispatch_once", &darwin_dispatch_once);
    reg("_dispatch_once_f", &darwin_dispatch_once_f);
    reg("_dispatch_get_global_queue", &darwin_dispatch_get_global_queue);
    reg("_dispatch_queue_create", &darwin_dispatch_queue_create);
    reg("_dispatch_set_target_queue", &darwin_dispatch_set_target_queue);
    reg("_dispatch_async", &darwin_dispatch_async);
    reg("_dispatch_async_f", &darwin_dispatch_async_f);
    // A dispatch object's context pointer: kept beside the object, by its address. The finalizer is the function
    // libdispatch calls with that pointer when the object dies; queues never die here (darwin_dispatch.cpp), so it is
    // taken and never called.
    {
        struct Contexts {
            std::mutex mtx;
            std::unordered_map<void*, void*> map;
        };
        static Contexts contexts;
        reg("_dispatch_set_context", +[](void* obj, void* context) {
            std::lock_guard lock(contexts.mtx);
            contexts.map[obj] = context;
        });
        reg("_dispatch_get_context", +[](void* obj) -> void* {
            std::lock_guard lock(contexts.mtx);
            auto it = contexts.map.find(obj);
            return it == contexts.map.end() ? nullptr : it->second;
        });
        reg("_dispatch_set_finalizer_f", +[](void*, void (*)(void*)) {});
    }
    reg("_dispatch_after", &darwin_dispatch_after);
    reg("_dispatch_after_f", &darwin_dispatch_after_f);
    // Timer sources (darwin_dispatch.cpp; Unity's player makes a 1 s timer). Other source types answer NULL.
    reg("__dispatch_source_type_timer", darwin_dispatch_source_type_timer);
    reg("_dispatch_source_create", &darwin_dispatch_source_create);
    reg("_dispatch_source_set_timer", &darwin_dispatch_source_set_timer);
    reg("_dispatch_source_set_event_handler", &darwin_dispatch_source_set_event_handler);
    reg("_dispatch_source_set_event_handler_f", &darwin_dispatch_source_set_event_handler_f);
    reg("_dispatch_source_set_cancel_handler", &darwin_dispatch_source_set_cancel_handler);
    reg("_dispatch_source_cancel", &darwin_dispatch_source_cancel);
    reg("_dispatch_source_testcancel", &darwin_dispatch_source_testcancel);
    reg("_dispatch_source_get_data", &darwin_dispatch_source_get_data);
    reg("_dispatch_resume", &darwin_dispatch_resume);
    reg("_dispatch_suspend", &darwin_dispatch_suspend);
    // dispatch_sync_f: on the calling thread, in the queue's order and excluded from its other work (darwin_dispatch.cpp).
    reg("_dispatch_sync_f", &darwin_dispatch_sync_f);
    // The target queue is not followed (as dispatch_set_target_queue): the queue runs on workers of its own.
    reg("_dispatch_queue_create_with_target$V2", +[](const char* label, void* attr, void* /*target*/) -> void* {
        return darwin_dispatch_queue_create(label, attr);
    });
    reg("_dispatch_release", &darwin_dispatch_release);
    reg("_dispatch_activate", &darwin_dispatch_activate);
    reg("_dispatch_barrier_async", &darwin_dispatch_barrier_async);
    reg("_dispatch_barrier_async_f", &darwin_dispatch_barrier_async_f);
    reg("_dispatch_barrier_sync", &darwin_dispatch_barrier_sync);
    reg("_dispatch_barrier_sync_f", &darwin_dispatch_barrier_sync_f);
    reg("_dispatch_queue_get_label", &darwin_dispatch_queue_get_label);
    reg("_dispatch_queue_attr_make_with_qos_class", &darwin_dispatch_queue_attr_make_with_qos_class);
    reg("_dispatch_queue_attr_make_with_autorelease_frequency",
        &darwin_dispatch_queue_attr_make_with_autorelease_frequency);
    reg("_dispatch_queue_attr_make_initially_inactive", &darwin_dispatch_queue_attr_make_initially_inactive);
    reg("_dispatch_group_create", &darwin_dispatch_group_create);
    reg("_dispatch_group_enter", &darwin_dispatch_group_enter);
    reg("_dispatch_group_leave", &darwin_dispatch_group_leave);
    reg("_dispatch_group_async", &darwin_dispatch_group_async);
    reg("_dispatch_group_async_f", &darwin_dispatch_group_async_f);
    reg("_dispatch_group_notify", &darwin_dispatch_group_notify);
    reg("_dispatch_group_notify_f", &darwin_dispatch_group_notify_f);
    reg("_dispatch_group_wait", &darwin_dispatch_group_wait);
    reg("_dispatch_semaphore_create", &darwin_dispatch_semaphore_create);
    reg("_dispatch_semaphore_signal", &darwin_dispatch_semaphore_signal);
    reg("_dispatch_semaphore_wait", &darwin_dispatch_semaphore_wait);
    reg("_dispatch_data_create", &darwin_dispatch_data_create);
    reg("_dispatch_data_get_size", &darwin_dispatch_data_get_size);
    reg("_dispatch_data_apply", &darwin_dispatch_data_apply);
    reg("_dispatch_sync", &darwin_dispatch_sync);
    reg("_dispatch_apply", &darwin_dispatch_apply);
    reg("_dispatch_apply_f", &darwin_dispatch_apply_f);

    // Sysctl / Dyld / Kqueue / Network
    reg("_sysctlbyname", &darwin_sysctlbyname);
    reg("_openlog", &darwin_openlog);
    reg("_vsyslog", &darwin_vsyslog);
#if defined(__aarch64__)
    reg("_syslog", &mlr_darwin_syslog);
    // The UNIX2003 / extended name of the same function (Unity's UnityPlayer.dylib imports this one).
    reg("_syslog$DARWIN_EXTSN", &mlr_darwin_syslog);
#endif
    // What Unity's player (UnityPlayer.dylib 2020.3) imports from libSystem beyond the above. clock / difftime have the
    // same ABI as Bionic (clock_t and time_t are 64-bit, CLOCKS_PER_SEC 1000000 on both).
    reg("_clock", &clock);
    reg("_difftime", &difftime);
    // asl_log(client, msg, level, format, ...): the Apple System Log is gone; the format string goes to our log (the
    // arguments are not formatted: Apple's variadic arguments are on the stack). First 32 calls.
    reg("_asl_log", +[](void*, void*, int level, const char* fmt) -> int {
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 32) {
            MLR_LOGI("MLR_SYS", "asl_log(level %d): %s", level, fmt ? fmt : "(null)");
        }
        return 0;
    });
    // chflags: BSD file flags (UF_HIDDEN, ...) have no equivalent on Android storage: accepted, nothing changes.
    reg("_chflags", +[](const char* path, uint32_t flags) -> int {
        MLR_LOGI("MLR_SYS", "chflags('%s', 0x%x): file flags are not kept on this file system (accepted)",
                 path ? path : "(null)", flags);
        return 0;
    });
    // system(): no shell is run for the game. 127 = "the shell could not be executed", as system(3) answers then. The one
    // command taken is `open ...` (Launch Services' tool), the way a game starts another app: its words go to the
    // spawn path (darwin::spawn_program), split as sh splits plain words and quotes.
    reg("_system", +[](const char* cmd) -> int {
        if (cmd) {
            std::vector<std::string> words = shell_words(cmd);
            if (!words.empty() && (words[0] == "open" || words[0] == "/usr/bin/open")) {
                std::vector<char*> argv;
                for (std::string& w : words) argv.push_back(w.data());
                argv.push_back(nullptr);
                const int err = darwin::spawn_program(nullptr, "/usr/bin/open", argv.data(), false, __builtin_return_address(0));
                return err == 0 ? 0 : 1 << 8;  // the exit status open(1) gives for an app it cannot open: 1
            }
        }
        MLR_LOGW("MLR_SYS", "system('%s') from %p: no shell here, answered 127", cmd ? cmd : "(null)",
                 __builtin_return_address(0));
        return cmd ? 127 : 0;  // system(NULL) asks whether a shell exists: no
    });
    // wait3: this process never has children of its own (fork / posix_spawn are refused): ECHILD.
    reg("_wait3", +[](int*, int, void*) -> int {
        *darwin_errno_ptr() = 10;  // Darwin ECHILD
        return -1;
    });
    reg("_herror", +[](const char* s) { MLR_LOGW("MLR_SYS", "herror: %s: host lookup failed", s ? s : ""); });
    reg("_closelog", &darwin_closelog);
    reg("_sysctl", &darwin_sysctl);
    reg("_sysconf", &darwin_sysconf);
    reg("_dlopen", &darwin_dlopen);
    reg("_dlsym", &darwin_dlsym);
    reg("_dlclose", &darwin_dlclose);
    reg("_dlerror", &darwin_dlerror);
    reg("_dladdr", &darwin_dladdr);
    reg("_kqueue", &darwin_kqueue);
    reg("_kevent", &darwin_kevent);
    reg("_kevent64", &darwin_kevent64);
    // Descriptors handed to the game are marked as its own (guest_fd_adopt): its close() closes only those.
    reg("_socket", +[](int domain, int type, int protocol) -> int {
        return guest_fd_adopt(errno_synced<&socket, Fails::kMinusOne>(domain, type, protocol));
    });
    reg("_socketpair", +[](int domain, int type, int protocol, int* sv) -> int {
        const int r = errno_synced<&socketpair, Fails::kMinusOne>(domain, type, protocol, sv);
        if (r == 0 && sv) {
            guest_fd_adopt(sv[0]);
            guest_fd_adopt(sv[1]);
        }
        return r;
    });
    // struct timeval has a 32-bit tv_usec on macOS (the four bytes after it are padding, anything may be there), and
    // select leaves it as it was; fd_set is laid out the same.
    static const auto darwin_select = +[](int n, fd_set* r, fd_set* w, fd_set* e, const void* darwin_tv) -> int {
        struct DarwinTimeval {
            int64_t sec;
            int32_t usec;
        };
        timeval tv{};
        if (darwin_tv) {
            const auto* d = static_cast<const DarwinTimeval*>(darwin_tv);
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(d->sec);
            tv.tv_usec = d->usec;
        }
        const int rc = ::select(n, r, w, e, darwin_tv ? &tv : nullptr);
        if (rc < 0) sync_darwin_errno_from_host();
        return rc;
    };
    reg("_select", darwin_select);
    reg("_select$DARWIN_EXTSN", darwin_select);
    reg("_select$1050", darwin_select);
    reg("_connect", errno_synced<&connect, Fails::kMinusOne>);
    reg("_bind", errno_synced<&bind, Fails::kMinusOne>);
    reg("_listen", errno_synced<&listen, Fails::kMinusOne>);
    reg("_accept", +[](int fd, sockaddr* addr, socklen_t* len) -> int {
        return guest_fd_adopt(errno_synced<&accept, Fails::kMinusOne>(fd, addr, len));
    });
    reg("_send", errno_synced<&send, Fails::kMinusOne>);
    reg("_sendto", errno_synced<&sendto, Fails::kMinusOne>);
    reg("_recv", errno_synced<&recv, Fails::kMinusOne>);
    reg("_recvfrom", errno_synced<&recvfrom, Fails::kMinusOne>);
    reg("_shutdown", errno_synced<&shutdown, Fails::kMinusOne>);
    reg("_poll", errno_synced<&poll, Fails::kMinusOne>);
    reg("_getaddrinfo", &getaddrinfo);  // EAI_* codes are returned (bionic uses the BSD numbers Darwin has)
    reg("_freeaddrinfo", &freeaddrinfo);
    reg("_gethostname", errno_synced<&gethostname, Fails::kMinusOne>);
    reg("_inet_pton", errno_synced<&inet_pton, Fails::kMinusOne>);
    reg("_inet_ntop", errno_synced<&inet_ntop, Fails::kNull>);
    // Imports left unresolved in the Hollow Knight: Silksong log of 2026-12-13 (GOG Galaxy's libGalaxy.dylib, Mono's
    // libmono-native.dylib, UnityPlayer) that bionic has with the same arguments and meaning: an in_addr is four bytes
    // in a register on both sides, an interface index and a name buffer of IF_NAMESIZE (16) are the same, sync takes
    // nothing. getline's buffer is malloc's, which the game frees with the same free.
    reg("_inet_ntoa", &inet_ntoa);
    reg("_if_indextoname", errno_synced<&if_indextoname, Fails::kNull>);
    reg("_getdomainname", errno_synced<&getdomainname, Fails::kMinusOne>);
    reg("_getline", errno_synced<&getline, Fails::kMinusOne>);
    reg("_sync", &sync);
    // nexttowardf's second argument is a long double: 64 bits on arm64 macOS (passed as a double), 128 on Android.
    reg("_nexttowardf", +[](float x, double toward) -> float { return std::nexttoward(x, static_cast<long double>(toward)); });
    reg("_in6addr_any", const_cast<in6_addr*>(&in6addr_any));

    // Signals & setjmp/longjmp
    reg("_sigprocmask", &darwin_sigprocmask);
    reg("_pthread_sigmask", &darwin_pthread_sigmask);
    reg("_sigaction", &darwin_sigaction);
    reg("_signal", &darwin_signal);
    reg("_setjmp", &darwin_setjmp);
    reg("__setjmp", &darwin_setjmp);
    reg("_longjmp", &darwin_longjmp);
    reg("__longjmp", &darwin_longjmp);
    reg("_sigsetjmp", &darwin_sigsetjmp);
    reg("_siglongjmp", &darwin_siglongjmp);

    // --- What Unity's Mono (libmonobdwgc-2.0.dylib, resolved flat) calls beyond the above: Songs of Conquest, 0.1.95 ---
    // JIT memory (darwin_memory.cpp): MAP_JIT is RWX as on a Mac, the per-thread write switch is recorded.
    reg("_pthread_jit_write_protect_np", &darwin_pthread_jit_write_protect_np);
    reg("_pthread_jit_write_protect_supported_np", &darwin_pthread_jit_write_protect_supported_np);
    // Mach clocks, statistics, task port (darwin_mach_host.cpp).
    reg("_host_get_clock_service", &darwin_host_get_clock_service);
    reg("_clock_get_time", &darwin_clock_get_time);
    reg("_clock_sleep", &darwin_clock_sleep);
    reg("_host_statistics64", &darwin_host_statistics64);
    reg("_task_for_pid", +[](uint32_t target, int pid, uint32_t* task) -> int {
        return darwin_task_for_pid(target, pid, task, g_mach_task_self);
    });
    // Threads (darwin_threads.cpp): Darwin pthread_attr_t / detach-state numbers converted.
    reg("_pthread_attr_getstacksize", &darwin_pthread_attr_getstacksize);
    reg("_pthread_attr_getdetachstate", &darwin_pthread_attr_getdetachstate);
    reg("_pthread_getname_np", &darwin_pthread_getname_np);
    // Files (darwin_errno_fs.cpp): game paths remapped.
    reg("_rewinddir", &darwin_rewinddir);
    reg("_mkdtemp", &darwin_mkdtemp);
    reg("_mktemp", &darwin_mktemp);
    // Locale, strings, conversion.
    reg("_nl_langinfo", &darwin_nl_langinfo);
    reg("_sys_signame", &g_sys_signame);  // data: the array itself
    reg("__dispatch_queue_attr_concurrent", &g_dispatch_queue_attr_concurrent);  // data
    reg("_stpcpy", static_cast<char* (*)(char*, const char*)>(&::stpcpy));
    reg("_iconv_open", &darwin_iconv_open);
    reg("_iconv", &darwin_iconv);
    reg("_iconv_close", &darwin_iconv_close);
    reg("_iconvctl", &darwin_iconvctl);  // Civilization VI 1.4.6 (unresolved until 0.2.89)
#ifdef __ANDROID__
    constexpr const char* kZlib = "libz.so";
#else
    constexpr const char* kZlib = "libz.so.1";  // Linux systems ship the bare libz.so only with zlib's -dev package
#endif
    if (void* z = ::dlopen(kZlib, RTLD_NOW | RTLD_LOCAL)) {
        for (const char* name : kZlibFunctions) {
            if (void* fn = ::dlsym(z, name)) reg((std::string("_") + name).c_str(), fn);
            else MLR_LOGW(kTag, "zlib: %s has no %s", kZlib, name);
        }
    } else {
        MLR_LOGE(kTag, "zlib: %s is not loadable (%s): the game's compression calls stay unresolved", kZlib, ::dlerror());
    }
    // Math: the same IEEE functions and ABI.
    reg("_acoshf", static_cast<float (*)(float)>(&::acoshf));
    reg("_asinhf", static_cast<float (*)(float)>(&::asinhf));
    reg("_atanhf", static_cast<float (*)(float)>(&::atanhf));
    reg("_ilogb", static_cast<int (*)(double)>(&::ilogb));
    reg("_ilogbf", static_cast<int (*)(float)>(&::ilogbf));
    reg("_scalbnf", static_cast<float (*)(float, int)>(&::scalbnf));
    // Processes.
    reg("_setpgid", errno_synced<&::setpgid, Fails::kMinusOne>);
    reg("_getloadavg", +[](double* loads, int n) -> int { return ::getloadavg(loads, n); });
    // Unwinding (a guest frame is described by the frame descriptions the loader registered for its image):
    // _Unwind_Context is only passed back to _Unwind_GetIP, both the host's.
    reg("__Unwind_Backtrace", &_Unwind_Backtrace);
    reg("__Unwind_GetIP", &_Unwind_GetIP);
    reg("_backtrace_symbols", &darwin_backtrace_symbols);
}

}  // namespace machlator::darwin
