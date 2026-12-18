#include "darwin_compat_shims.hpp"

#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <strings.h>
#include <signal.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <android/choreographer.h>
#include <android/looper.h>
#endif

#include <algorithm>
#include <set>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <regex>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/controller_use.hpp"
#include "../core/logger.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../darwin/guest_pthread.hpp"
#include "../darwin/darwin_commoncrypto.hpp"
#include "../darwin/darwin_crt.hpp"
#include "../darwin/darwin_libsystem_ext.hpp"
#include "carbon_keylayout.hpp"
#include "code_signature.hpp"
#include "curl_shims.hpp"
#include "../objc/objc_runtime.hpp"
#include "frameworks_core.hpp"
#include "steam_bridge.hpp"
#include "vsync_pacer.hpp"
#include "../darwin/thread_placement.hpp"
#include "av_media.hpp"
#include "av_objects.hpp"
#include "../vfs/net_vfs.hpp"

extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void darwin_os_unfair_lock_lock_with_flags(uint32_t* lock, uint32_t options);
extern "C" uint64_t darwin_mach_absolute_time();
extern "C" uint64_t darwin_dispatch_main_queue_blocks_run();
extern "C" void* darwin_dlopen(const char* path, int mode);
extern "C" void* darwin_dlsym(void* handle, const char* symbol);

// ioctl is variadic: Darwin arm64 passes the third argument on the stack, not in x2.
extern "C" int ue4_ioctl_impl(int fd, unsigned long request, void* arg);
extern "C" int ue4_darwin_ioctl(int fd, unsigned long request, ...);
__asm__(
    ".text\n"
    ".globl ue4_darwin_ioctl\n"
    ".type ue4_darwin_ioctl, %function\n"
    ".p2align 2\n"
    "ue4_darwin_ioctl:\n"
    "    ldr x2, [sp]\n"
    "    b ue4_ioctl_impl\n"
    ".size ue4_darwin_ioctl, .-ue4_darwin_ioctl\n");

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_UE4";

loader::DyldRuntime* g_dyld = nullptr;
// The resolver of the run, for the few shims that pass a call on to another host function by its Mac name.
loader::SymbolResolver* g_resolver = nullptr;
pthread_t g_main_pthread{};

bool on_main_thread() { return pthread_equal(pthread_self(), g_main_pthread) != 0; }

// "game vm 0x..." or the host address, for log lines.
std::string caller_text(const void* caller) {
    char text[48];
    if (const uint64_t vm = objc::game_vm_address(caller)) {
        std::snprintf(text, sizeof(text), "game vm 0x%llx", static_cast<unsigned long long>(vm));
    } else {
        std::snprintf(text, sizeof(text), "%p", caller);
    }
    return text;
}

// One log line per (name) for a shim that answers with a fallback (not implemented / not supported here).
void log_once(const char* name, const void* caller, const char* what) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() > 4096 || !s_seen.insert(name).second) return;
    }
    MLR_LOGW(kTag, "%s: %s (called from %s; logged once)", name, what, caller_text(caller).c_str());
}
#define UE4_ONCE(name, what) log_once(name, __builtin_return_address(0), what)

void set_errno_darwin(int darwin_err) { *darwin::darwin_errno_ptr() = darwin_err; }
int fail_with_host_errno() {
    darwin::sync_darwin_errno_from_host();
    return -1;
}

// --- objc_msgSend from host code ------------------------------------------------------------------------------------
template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    using Fn = R (*)(const void*, objc::SEL, A...);
    return reinterpret_cast<Fn>(&objc::mlr_objc_msgSend)(obj, objc::register_selector(sel), args...);
}

// CoreFoundation functions of the shared runtime, taken from the resolver once at registration.
void* (*g_cf_array_create)(void*, const void**, long, const void*) = nullptr;
void* (*g_cf_dict_create)(void*, const void**, const void**, long, const void*, const void*) = nullptr;
const int g_retain_callbacks_tag = 1;  // any non-NULL callbacks pointer: the array retains its values

void* make_array(const std::vector<void*>& items) {
    if (!g_cf_array_create) return nullptr;
    return g_cf_array_create(nullptr, const_cast<const void**>(items.data()), static_cast<long>(items.size()),
                             &g_retain_callbacks_tag);
}
void* make_empty_dict() {
    return g_cf_dict_create ? g_cf_dict_create(nullptr, nullptr, nullptr, 0, nullptr, nullptr) : nullptr;
}

// A plain host object for opaque CF / IOKit / CoreGraphics handles (CFRelease frees it).
objc::ObjcClass* g_cls_opaque = nullptr;
void* make_opaque() { return objc::alloc_object(g_cls_opaque, sizeof(objc::ObjcObject)); }

// =====================================================================================================================
// libSystem
// =====================================================================================================================

// Darwin -> Linux signal numbers (1..6, 8, 9, 11, 13..15, 21, 22, 24..28 are the same).
int darwin_sig_to_host(int sig) {
    switch (sig) {
        case 7: return -1;   // SIGEMT
        case 10: return SIGBUS;
        case 12: return SIGSYS;
        case 16: return SIGURG;
        case 17: return SIGSTOP;
        case 18: return SIGTSTP;
        case 19: return SIGCONT;
        case 20: return SIGCHLD;
        case 23: return SIGIO;
        case 29: return -1;  // SIGINFO
        case 30: return SIGUSR1;
        case 31: return SIGUSR2;
        default: return (sig >= 0 && sig < 32) ? sig : -1;
    }
}

// The game ends its own process with the one signal that leaves no way to act on it (Unity's Mac player sends itself
// SIGKILL on quit): what runs at its exit() runs now - the end of the player's log, the GPU's power settings, the app it
// asked to start next.
void before_own_sigkill(int host_signal) {
    if (host_signal != SIGKILL) return;
    darwin::run_process_end_hook();
    machlator::flush_log();
}

int ue4_kill(pid_t pid, int sig) {
    const int hs = darwin_sig_to_host(sig);
    if (hs < 0) {
        set_errno_darwin(darwin::kDarwinEINVAL);
        return -1;
    }
    if (sig != 0) {
        MLR_LOGW(kTag, "kill(pid %d, Darwin signal %d -> %d) from %s", pid, sig, hs,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    if (pid == ::getpid() || pid == 0) before_own_sigkill(hs);
    return ::kill(pid, hs) == 0 ? 0 : fail_with_host_errno();
}
int ue4_raise(int sig) {
    const int hs = darwin_sig_to_host(sig);
    MLR_LOGW(kTag, "raise(Darwin signal %d -> %d) from %s", sig, hs, caller_text(__builtin_return_address(0)).c_str());
    if (hs < 0) {
        set_errno_darwin(darwin::kDarwinEINVAL);
        return -1;
    }
    before_own_sigkill(hs);
    return ::raise(hs) == 0 ? 0 : fail_with_host_errno();
}
int ue4_pthread_kill(pthread_t t, int sig) {
    const int hs = darwin_sig_to_host(sig);
    if (hs < 0) return darwin::kDarwinEINVAL;
    t = darwin::guest_to_host(t);
    if (!t) return darwin::kDarwinESRCH;
    if (sig != 0) {
        MLR_LOGW(kTag, "pthread_kill(Darwin signal %d -> %d) from %s", sig, hs,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    return darwin::linux_errno_to_darwin(::pthread_kill(t, hs));
}

// RLIMIT: Darwin AS/RSS 5, MEMLOCK 6, NPROC 7, NOFILE 8; Linux RSS 5, NPROC 6, NOFILE 7, MEMLOCK 8, AS 9.
int darwin_rlimit_to_host(int res) {
    res &= ~0x1000;  // _RLIMIT_POSIX_FLAG
    switch (res) {
        case 5: return RLIMIT_AS;
        case 6: return RLIMIT_MEMLOCK;
        case 7: return RLIMIT_NPROC;
        case 8: return RLIMIT_NOFILE;
        default: return (res >= 0 && res <= 4) ? res : -1;
    }
}
constexpr uint64_t kDarwinRlimInfinity = 0x7fffffffffffffffULL;
int ue4_getrlimit(int res, uint64_t* out) {
    const int hr = darwin_rlimit_to_host(res);
    if (hr < 0 || !out) {
        set_errno_darwin(darwin::kDarwinEINVAL);
        return -1;
    }
    rlimit rl{};
    if (::getrlimit(hr, &rl) != 0) return fail_with_host_errno();
    out[0] = rl.rlim_cur == RLIM_INFINITY ? kDarwinRlimInfinity : rl.rlim_cur;
    out[1] = rl.rlim_max == RLIM_INFINITY ? kDarwinRlimInfinity : rl.rlim_max;
    return 0;
}
int ue4_setrlimit(int res, const uint64_t* in) {
    const int hr = darwin_rlimit_to_host(res);
    if (hr < 0 || !in) {
        set_errno_darwin(darwin::kDarwinEINVAL);
        return -1;
    }
    rlimit cur{};
    ::getrlimit(hr, &cur);
    rlimit rl{};
    rl.rlim_cur = in[0] >= kDarwinRlimInfinity ? RLIM_INFINITY : in[0];
    rl.rlim_max = in[1] >= kDarwinRlimInfinity ? RLIM_INFINITY : in[1];
    // Darwin lets a process ask for more than the hard limit and clamps (OPEN_MAX); Linux refuses.
    if (rl.rlim_max != RLIM_INFINITY && cur.rlim_max != RLIM_INFINITY && rl.rlim_max > cur.rlim_max) rl.rlim_max = cur.rlim_max;
    if (rl.rlim_cur > rl.rlim_max) rl.rlim_cur = rl.rlim_max;
    if (::setrlimit(hr, &rl) != 0) {
        MLR_LOGW(kTag, "setrlimit(Darwin %d -> %d, %llu / %llu) failed: errno %d", res, hr,
                 static_cast<unsigned long long>(in[0]), static_cast<unsigned long long>(in[1]), errno);
        return fail_with_host_errno();
    }
    return 0;
}

int ue4_getrusage(int who, rusage* ru) {  // Darwin struct rusage has the Linux layout on arm64 (timeval usec is int)
    return ::getrusage(who, ru) == 0 ? 0 : fail_with_host_errno();
}
int ue4_setpriority(int which, int who, int prio) {
    return ::setpriority(which, static_cast<id_t>(who), prio) == 0 ? 0 : fail_with_host_errno();
}
int ue4_flock(int fd, int op) { return ::flock(fd, op) == 0 ? 0 : fail_with_host_errno(); }
pid_t ue4_getppid() { return ::getppid(); }
int ue4_pause() { return ::pause(); }
void ue4_exit_now(int code) {
    // UE4 ends a run this way (FMacPlatformMisc::RequestExit(true) and fatal-error paths): name the call chain, and
    // write the log before the process is gone (the logger writes from its own thread).
    std::string chain;
    auto* fp = static_cast<void**>(__builtin_frame_address(0));
    for (int i = 0; i < 16 && fp; ++i) {
        void* ret = fp[1];
        if (!ret) break;
        chain += (i ? " <- " : "") + caller_text(ret);
        auto* next = static_cast<void**>(fp[0]);
        if (next <= fp) break;
        fp = next;
    }
    MLR_LOGW(kTag, "Guest called _Exit(%d); call chain: %s", code, chain.c_str());
    machlator::flush_log();
    ::_exit(code);
}
const char* ue4_getprogname() { return app_executable_name().c_str(); }

int ue4_mkstemp(char* tmpl) {
    if (!tmpl) {
        set_errno_darwin(darwin::kDarwinEINVAL);
        return -1;
    }
    std::string host = darwin::remap_darwin_path(tmpl);
    vfs::prepare_create(host);  // a network game's folder: the file lands in the overlay (runtime/vfs)
    std::vector<char> buf(host.begin(), host.end());
    buf.push_back('\0');
    const int fd = darwin::guest_fd_adopt(::mkstemp(buf.data()));  // the game's: its close() may close it
    if (fd < 0) return fail_with_host_errno();
    // Write the generated suffix (the X's) back into the caller's template.
    const size_t n = std::strlen(tmpl), m = buf.size() - 1;
    for (size_t i = 0; i < 6 && i < n && i < m; ++i) tmpl[n - 1 - i] = buf[m - 1 - i];
    return fd;
}

// Darwin struct statfs (arm64, 64-bit inodes): 2168 bytes.
struct DarwinStatfs {
    uint32_t f_bsize;
    int32_t f_iosize;
    uint64_t f_blocks;
    uint64_t f_bfree;
    uint64_t f_bavail;
    uint64_t f_files;
    uint64_t f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner;
    uint32_t f_type;
    uint32_t f_flags;
    uint32_t f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    uint32_t f_flags_ext;
    uint32_t f_reserved[7];
};
static_assert(sizeof(DarwinStatfs) == 2168, "Darwin struct statfs is 2168 bytes");
int ue4_statfs(const char* path, DarwinStatfs* out) {
    if (!path || !out) {
        set_errno_darwin(darwin::kDarwinEFAULT);
        return -1;
    }
    const std::string host = darwin::remap_darwin_path(path);
    struct statvfs sv {};
    if (::statvfs(host.c_str(), &sv) != 0) return fail_with_host_errno();
    std::memset(out, 0, sizeof(*out));
    out->f_bsize = static_cast<uint32_t>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
    out->f_iosize = static_cast<int32_t>(sv.f_bsize);
    out->f_blocks = sv.f_blocks;
    out->f_bfree = sv.f_bfree;
    out->f_bavail = sv.f_bavail;
    out->f_files = sv.f_files;
    out->f_ffree = sv.f_ffree;
    out->f_type = 0x1a;  // apfs
    std::strncpy(out->f_fstypename, "apfs", sizeof(out->f_fstypename) - 1);
    std::strncpy(out->f_mntonname, "/", sizeof(out->f_mntonname) - 1);
    std::strncpy(out->f_mntfromname, "/dev/disk1s1", sizeof(out->f_mntfromname) - 1);
    return 0;
}

int ue4_tc_enotty(int, void*) {
    set_errno_darwin(darwin::kDarwinENOTTY);
    return -1;
}
int ue4_waitid(int, int, void*, int) {
    set_errno_darwin(darwin::kDarwinECHILD);
    return -1;
}

// posix_spawn: the one path of libSystem's (darwin::spawn_program): another Mac program is started after this one ends,
// anything else (crash reporter, shell helpers) gets macOS's error for a program that cannot run, not a hang.
int ue4_posix_spawn(pid_t* pid, const char* path, const void*, const void*, char* const argv[], char* const[]) {
    return darwin::spawn_program(pid, path, argv, false, __builtin_return_address(0));
}
int ue4_spawn_obj_init(void** obj) {
    if (obj) *obj = nullptr;
    return 0;
}
int ue4_spawn_ok() { return 0; }

// --- ioctl ------------------------------------------------------------------------------------------------------------
}  // namespace
}  // namespace machlator::frameworks

extern "C" int ue4_ioctl_impl(int fd, unsigned long request, void* arg) {
    using namespace machlator;
    unsigned long host = 0;
    switch (static_cast<uint32_t>(request)) {
        case 0x8004667e: host = FIONBIO; break;
        case 0x4004667f: host = FIONREAD; break;
        case 0x40087468: host = TIOCGWINSZ; break;
        case 0x20006601: host = FIOCLEX; break;
        case 0x20006602: host = FIONCLEX; break;
        default: {
            static std::atomic<int> s_logs{0};
            if (s_logs.fetch_add(1) < 16) {
                MLR_LOGW("MLR_UE4", "ioctl(fd %d, request 0x%lx): Darwin request not mapped, returns ENOTTY", fd,
                         request);
            }
            *darwin::darwin_errno_ptr() = darwin::kDarwinENOTTY;
            return -1;
        }
    }
    const int rc = ::ioctl(fd, host, arg);
    if (rc < 0) darwin::sync_darwin_errno_from_host();
    return rc;
}

namespace machlator::frameworks {
namespace {

// --- Sockets: option names and sockaddr layout (sa_len byte, AF_INET6 30) -------------------------------------------
constexpr int kDarwinSolSocket = 0xffff;
bool darwin_sockopt_to_host(int level, int name, int& hlevel, int& hname) {
    hlevel = level;
    hname = name;
    if (level == kDarwinSolSocket) {
        hlevel = SOL_SOCKET;
        switch (name) {
            case 0x0001: hname = SO_DEBUG; return true;
            case 0x0004: hname = SO_REUSEADDR; return true;
            case 0x0008: hname = SO_KEEPALIVE; return true;
            case 0x0010: hname = SO_DONTROUTE; return true;
            case 0x0020: hname = SO_BROADCAST; return true;
            case 0x0080: hname = SO_LINGER; return true;
            case 0x0100: hname = SO_OOBINLINE; return true;
            case 0x0200: hname = SO_REUSEPORT; return true;
            case 0x1001: hname = SO_SNDBUF; return true;
            case 0x1002: hname = SO_RCVBUF; return true;
            case 0x1003: hname = SO_SNDLOWAT; return true;
            case 0x1004: hname = SO_RCVLOWAT; return true;
            case 0x1005: hname = SO_SNDTIMEO; return true;
            case 0x1006: hname = SO_RCVTIMEO; return true;
            case 0x1007: hname = SO_ERROR; return true;
            case 0x1008: hname = SO_TYPE; return true;
            default: return false;  // SO_NOSIGPIPE 0x1022, SO_NREAD 0x1020, ...
        }
    }
    if (level == IPPROTO_TCP) {
        switch (name) {
            case 0x01: hname = TCP_NODELAY; return true;
            case 0x02: hname = TCP_MAXSEG; return true;
            case 0x10: hname = TCP_KEEPIDLE; return true;   // TCP_KEEPALIVE
            case 0x101: hname = TCP_KEEPINTVL; return true;
            case 0x102: hname = TCP_KEEPCNT; return true;
            case 0x201: hname = TCP_NOTSENT_LOWAT; return true;
            default: return false;  // TCP_NOOPT 0x04, TCP_NOPUSH 0x08, TCP_CONNECTIONTIMEOUT 0x20, ...: Darwin only
        }
    }
    if (level == IPPROTO_IP) {
        switch (name) {
            case 3: hname = 1; return true;    // IP_TOS
            case 4: hname = 2; return true;    // IP_TTL
            case 9: hname = 32; return true;   // IP_MULTICAST_IF
            case 10: hname = 33; return true;  // IP_MULTICAST_TTL
            case 11: hname = 34; return true;  // IP_MULTICAST_LOOP
            case 12: hname = 35; return true;  // IP_ADD_MEMBERSHIP
            case 13: hname = 36; return true;  // IP_DROP_MEMBERSHIP
            default: return false;
        }
    }
    if (level == IPPROTO_IPV6) {
        switch (name) {
            case 4: hname = 16; return true;   // IPV6_UNICAST_HOPS
            case 9: hname = 17; return true;   // IPV6_MULTICAST_IF
            case 10: hname = 18; return true;  // IPV6_MULTICAST_HOPS
            case 11: hname = 19; return true;  // IPV6_MULTICAST_LOOP
            case 12: hname = 20; return true;  // IPV6_JOIN_GROUP
            case 13: hname = 21; return true;  // IPV6_LEAVE_GROUP
            case 27: hname = 26; return true;  // IPV6_V6ONLY
            default: return false;
        }
    }
    return true;
}
int ue4_setsockopt(int fd, int level, int name, const void* val, socklen_t len) {
    // SO_NOSIGPIPE (0x1022): a write to a socket the peer closed must not kill the process. Linux has no such socket
    // option (send / sendto / sendmsg here pass MSG_NOSIGNAL), so for write() and SSL libraries that write() the
    // signal is ignored for the whole process, once a socket asks for it (0.2.20: the EOS SDK's web socket).
    if (level == kDarwinSolSocket && name == 0x1022 && val && len >= 4 && *static_cast<const int*>(val) != 0) {
        static std::once_flag s_once;
        std::call_once(s_once, [] {
            struct sigaction cur{};
            if (::sigaction(SIGPIPE, nullptr, &cur) == 0 && cur.sa_handler == SIG_DFL) {
                ::signal(SIGPIPE, SIG_IGN);
                MLR_LOGI(kTag, "SO_NOSIGPIPE asked for: SIGPIPE is ignored for the process (Linux has no such option)");
            }
        });
        return 0;
    }
    int hl = 0, hn = 0;
    const bool known = darwin_sockopt_to_host(level, name, hl, hn);
    // SO_SNDTIMEO / SO_RCVTIMEO: Darwin's struct timeval is {long tv_sec; int tv_usec} plus 4 bytes of padding, Linux
    // reads a long tv_usec, so the padding (whatever the game's stack held) became its high half and the call failed
    // with EDOM or set a wrong timeout. Converted here (until 2026-12-09 passed through).
    if (known && hl == SOL_SOCKET && (hn == SO_SNDTIMEO || hn == SO_RCVTIMEO) && val && len >= 12) {
        struct timeval tv{};
        std::memcpy(&tv.tv_sec, val, sizeof(int64_t));
        int32_t usec = 0;
        std::memcpy(&usec, static_cast<const uint8_t*>(val) + 8, sizeof(usec));
        tv.tv_usec = usec;
        if (::setsockopt(fd, hl, hn, &tv, sizeof(tv)) == 0) return 0;
        return fail_with_host_errno();
    }
    const int r = known ? ::setsockopt(fd, hl, hn, val, len) : 0;
    const int e = errno;
    {
        // Socket journal (MLR_NET): each Darwin option once, with what it became here.
        static std::mutex s_mtx;
        static std::unordered_set<uint64_t> s_seen;
        std::lock_guard lock(s_mtx);
        if (s_seen.size() < 64 && s_seen.insert((static_cast<uint64_t>(level) << 32) | static_cast<uint32_t>(name)).second) {
            const int v = (val && len >= 4) ? *static_cast<const int*>(val) : 0;
            if (!known) {
                MLR_LOGI("MLR_NET", "setsockopt(fd %d, level 0x%x, option 0x%x, value %d): Darwin-only option, ignored "
                         "(returns 0)", fd, level, name, v);
            } else {
                MLR_LOGI("MLR_NET", "setsockopt(fd %d, level 0x%x, option 0x%x -> Linux %d/%d, value %d) -> %s", fd, level,
                         name, hl, hn, v, r == 0 ? "0" : std::strerror(e));
            }
        }
    }
    errno = e;
    return r == 0 ? 0 : fail_with_host_errno();
}
int ue4_getsockopt(int fd, int level, int name, void* val, socklen_t* len) {
    int hl = 0, hn = 0;
    if (!darwin_sockopt_to_host(level, name, hl, hn)) {
        if (level == kDarwinSolSocket && name == 0x1020 && val && len && *len >= 4) {  // SO_NREAD
            int n = 0;
            if (::ioctl(fd, FIONREAD, &n) != 0) return fail_with_host_errno();
            *static_cast<int*>(val) = n;
            *len = 4;
            return 0;
        }
        UE4_ONCE("getsockopt", "Darwin-only socket option (returns ENOPROTOOPT)");
        set_errno_darwin(darwin::kDarwinENOPROTOOPT);
        return -1;
    }
    return ::getsockopt(fd, hl, hn, val, len) == 0 ? 0 : fail_with_host_errno();
}

// Darwin struct protoent (same field order as Bionic's, spelled out because it is handed to the game).
struct DarwinProtoent {
    const char* p_name;
    const char* const* p_aliases;
    int p_proto;
};
void* darwin_protoent(const char* name, int number) {
    static const char* const kIp[] = {"IP", nullptr};
    static const char* const kIcmp[] = {"ICMP", nullptr};
    static const char* const kTcp[] = {"TCP", nullptr};
    static const char* const kUdp[] = {"UDP", nullptr};
    static const char* const kIpv6[] = {"IPV6", nullptr};
    static const char* const kIcmpv6[] = {"IPV6-ICMP", "ICMPV6", nullptr};
    static const DarwinProtoent kTable[] = {
        {"ip", kIp, 0}, {"icmp", kIcmp, 1}, {"tcp", kTcp, 6}, {"udp", kUdp, 17}, {"ipv6", kIpv6, 41},
        {"ipv6-icmp", kIcmpv6, 58},
    };
    for (const DarwinProtoent& p : kTable) {
        bool hit = name == nullptr ? p.p_proto == number : strcasecmp(name, p.p_name) == 0;
        for (const char* const* a = p.p_aliases; !hit && name && *a; ++a) hit = strcasecmp(name, *a) == 0;
        if (hit) return const_cast<DarwinProtoent*>(&p);
    }
    MLR_LOGW(kTag, "getprotobyname/number: unknown protocol '%s' / %d -> NULL", name ? name : "", number);
    return nullptr;
}

int darwin_af_to_host(int af) { return af == 30 ? AF_INET6 : af; }
int host_af_to_darwin(int af) { return af == AF_INET6 ? 30 : af; }
// host sockaddr -> Darwin sockaddr in the caller's buffer (cap bytes); returns the full Darwin length.
socklen_t host_sockaddr_to_darwin(const sockaddr_storage& h, socklen_t hlen, void* out, socklen_t cap) {
    uint8_t tmp[sizeof(sockaddr_storage)] = {};
    std::memcpy(tmp, &h, std::min<size_t>(hlen, sizeof(tmp)));
    tmp[0] = static_cast<uint8_t>(hlen);
    tmp[1] = static_cast<uint8_t>(host_af_to_darwin(h.ss_family));
    if (out && cap > 0) std::memcpy(out, tmp, std::min<socklen_t>(cap, hlen));
    return hlen;
}
socklen_t darwin_sockaddr_to_host(const void* in, socklen_t len, sockaddr_storage& h) {
    std::memset(&h, 0, sizeof(h));
    if (!in || len < 2) return 0;
    const auto* b = static_cast<const uint8_t*>(in);
    const socklen_t n = std::min<socklen_t>(len, sizeof(h));
    std::memcpy(&h, b, n);
    h.ss_family = static_cast<sa_family_t>(darwin_af_to_host(b[1]));
    return n;
}
int ue4_getsockname(int fd, void* addr, socklen_t* len) {
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&h), &hl) != 0) return fail_with_host_errno();
    if (len) *len = host_sockaddr_to_darwin(h, hl, addr, *len);
    return 0;
}
int ue4_getpeername(int fd, void* addr, socklen_t* len) {
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    if (::getpeername(fd, reinterpret_cast<sockaddr*>(&h), &hl) != 0) return fail_with_host_errno();
    if (len) *len = host_sockaddr_to_darwin(h, hl, addr, *len);
    return 0;
}
int ue4_getnameinfo(const void* sa, socklen_t salen, char* host, socklen_t hostlen, char* serv, socklen_t servlen,
                    int flags) {
    sockaddr_storage h{};
    const socklen_t hl = darwin_sockaddr_to_host(sa, salen, h);
    int hf = 0;
    if (flags & 0x01) hf |= NI_NOFQDN;
    if (flags & 0x02) hf |= NI_NUMERICHOST;
    if (flags & 0x04) hf |= NI_NAMEREQD;
    if (flags & 0x08) hf |= NI_NUMERICSERV;
    if (flags & 0x10) hf |= NI_DGRAM;
    return ::getnameinfo(reinterpret_cast<const sockaddr*>(&h), hl, host, hostlen, serv, servlen, hf);
}
// Darwin struct msghdr: iovlen and controllen are 32-bit. Control messages are not converted (their header differs).
struct DarwinMsghdr {
    void* msg_name;
    socklen_t msg_namelen;
    iovec* msg_iov;
    int msg_iovlen;
    void* msg_control;
    socklen_t msg_controllen;
    int msg_flags;
};
int darwin_msg_flags_to_host(int f) {
    int h = f & (MSG_OOB | MSG_PEEK);
    if (f & 0x40) h |= MSG_WAITALL;
    if (f & 0x80) h |= MSG_DONTWAIT;
    if (f & 0x80000) h |= MSG_NOSIGNAL;
    return h;
}
int host_msg_flags_to_darwin(int h) {
    int f = h & (MSG_OOB | MSG_PEEK);
    if (h & MSG_TRUNC) f |= 0x10;
    if (h & MSG_CTRUNC) f |= 0x20;
    return f;
}
ssize_t ue4_recvmsg(int fd, DarwinMsghdr* m, int flags) {
    if (!m) {
        set_errno_darwin(darwin::kDarwinEFAULT);
        return -1;
    }
    sockaddr_storage name{};
    msghdr hm{};
    hm.msg_name = m->msg_name ? &name : nullptr;
    hm.msg_namelen = m->msg_name ? sizeof(name) : 0;
    hm.msg_iov = m->msg_iov;
    hm.msg_iovlen = static_cast<size_t>(std::max(m->msg_iovlen, 0));
    if (m->msg_control && m->msg_controllen) UE4_ONCE("recvmsg", "control messages are not passed (controllen 0)");
    const ssize_t n = ::recvmsg(fd, &hm, darwin_msg_flags_to_host(flags));
    if (n < 0) return fail_with_host_errno();
    if (m->msg_name) m->msg_namelen = host_sockaddr_to_darwin(name, hm.msg_namelen, m->msg_name, m->msg_namelen);
    m->msg_controllen = 0;
    m->msg_flags = host_msg_flags_to_darwin(hm.msg_flags) | ((m->msg_control) ? 0x20 : 0);
    return n;
}

// --- sigaltstack: Darwin stack_t {sp, size, flags}, SS_ONSTACK 1, SS_DISABLE 4 ----------------------------------------
struct DarwinStackT {
    void* ss_sp;
    size_t ss_size;
    int ss_flags;
};
int ue4_sigaltstack(const DarwinStackT* ss, DarwinStackT* old) {
    stack_t hn{}, ho{};
    if (ss) {
        hn.ss_sp = ss->ss_sp;
        hn.ss_size = ss->ss_size;
        hn.ss_flags = (ss->ss_flags & 4) ? SS_DISABLE : 0;
    }
    if (::sigaltstack(ss ? &hn : nullptr, old ? &ho : nullptr) != 0) return fail_with_host_errno();
    if (old) {
        old->ss_sp = ho.ss_sp;
        old->ss_size = ho.ss_size;
        old->ss_flags = ((ho.ss_flags & SS_ONSTACK) ? 1 : 0) | ((ho.ss_flags & SS_DISABLE) ? 4 : 0);
    }
    return 0;
}

int ue4_pthread_atfork(void*, void*, void*) { return 0; }
void* ue4_pthread_from_mach_thread_np(uint32_t) { return nullptr; }
int ue4_pthread_getschedparam(pthread_t, int* policy, int* param) {
    if (policy) *policy = 1;  // SCHED_OTHER
    if (param) *param = 31;   // default priority
    return 0;
}

// --- backtrace: frame-pointer walk (every Darwin arm64 frame keeps x29) ------------------------------------------------
int ue4_backtrace(void** buf, int size) {
    if (!buf || size <= 0) return 0;
    int n = 0;
    auto* fp = static_cast<uintptr_t*>(__builtin_frame_address(0));
    buf[n++] = __builtin_return_address(0);
    for (int guard = 0; n < size && fp && guard < 256; ++guard) {
        const uintptr_t* next = reinterpret_cast<uintptr_t*>(fp[0]);
        const uintptr_t lr = fp[1];
        if (!next || next <= fp || (reinterpret_cast<uintptr_t>(next) & 0xf) != 0 ||
            reinterpret_cast<uintptr_t>(next) - reinterpret_cast<uintptr_t>(fp) > (64u << 20)) {
            break;
        }
        fp = const_cast<uintptr_t*>(next);
        if (fp[1] == 0) break;
        buf[n++] = reinterpret_cast<void*>(fp[1]);
        (void)lr;
    }
    return n;
}

void ue4_uuid_generate(uint8_t* out) {
    if (!out) return;
    static std::mutex s_mtx;
    static std::mt19937_64 s_rng{std::random_device{}()};
    std::lock_guard lock(s_mtx);
    for (int i = 0; i < 16; i += 8) {
        const uint64_t r = s_rng();
        std::memcpy(out + i, &r, 8);
    }
    out[6] = static_cast<uint8_t>((out[6] & 0x0f) | 0x40);
    out[8] = static_cast<uint8_t>((out[8] & 0x3f) | 0x80);
}

// --- CC_SHA256 (CommonCrypto) -------------------------------------------------------------------------------------------
struct Sha256 {
    uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint8_t block[64] = {};
    size_t used = 0;
    uint64_t total = 0;
    static uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
    void compress(const uint8_t* p) {
        static constexpr uint32_t k[64] = {
            0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
            0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
            0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
            0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
            0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
            0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
            0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
            0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (uint32_t(p[i * 4]) << 24) | (uint32_t(p[i * 4 + 1]) << 16) | (uint32_t(p[i * 4 + 2]) << 8) | p[i * 4 + 3];
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
            const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
            hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
        }
        h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
    }
    void update(const uint8_t* p, size_t n) {
        total += n;
        while (n > 0) {
            const size_t take = std::min(n, 64 - used);
            std::memcpy(block + used, p, take);
            used += take;
            p += take;
            n -= take;
            if (used == 64) {
                compress(block);
                used = 0;
            }
        }
    }
    void finish(uint8_t* out) {
        const uint64_t bits = total * 8;
        const uint8_t one = 0x80, zero = 0;
        update(&one, 1);
        while (used != 56) update(&zero, 1);
        uint8_t len[8];
        for (int i = 0; i < 8; ++i) len[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
        update(len, 8);
        for (int i = 0; i < 8; ++i) {
            out[i * 4] = static_cast<uint8_t>(h[i] >> 24);
            out[i * 4 + 1] = static_cast<uint8_t>(h[i] >> 16);
            out[i * 4 + 2] = static_cast<uint8_t>(h[i] >> 8);
            out[i * 4 + 3] = static_cast<uint8_t>(h[i]);
        }
    }
};
uint8_t* ue4_cc_sha256(const void* data, uint32_t len, uint8_t* md) {
    if (!md) return nullptr;
    Sha256 s;
    if (data && len) s.update(static_cast<const uint8_t*>(data), len);
    s.finish(md);
    return md;
}

// --- OSAtomic queues and spin locks -------------------------------------------------------------------------------------
std::mutex g_osqueue_mtx;
void ue4_osatomic_enqueue(void** head, void* item, size_t offset) {
    std::lock_guard lock(g_osqueue_mtx);
    *reinterpret_cast<void**>(static_cast<char*>(item) + offset) = head[0];
    head[0] = item;
}
void* ue4_osatomic_dequeue(void** head, size_t offset) {
    std::lock_guard lock(g_osqueue_mtx);
    void* item = head[0];
    if (item) head[0] = *reinterpret_cast<void**>(static_cast<char*>(item) + offset);
    return item;
}
void ue4_osspinlock_lock(int32_t* lock) {
    auto* a = reinterpret_cast<std::atomic<int32_t>*>(lock);
    for (int spins = 0;; ++spins) {
        int32_t expected = 0;
        if (a->compare_exchange_weak(expected, 1, std::memory_order_acquire)) return;
        if (spins > 64) sched_yield();
    }
}
void ue4_osspinlock_unlock(int32_t* lock) {
    reinterpret_cast<std::atomic<int32_t>*>(lock)->store(0, std::memory_order_release);
}

// --- OSAtomic arithmetic and compare-and-swap (libkern/OSAtomic.h) -----------------------------------------------------
// Palworld (UE 5) calls OSMemoryBarrier and OSAtomicCompareAndSwap32Barrier from its static initializers (log
// 20261206_111717: both unresolved, the unresolved stub's return value kept a retry loop spinning until the player
// closed the game). The whole family is given here, each as the atomic operation it names; the "Barrier" variants are
// the same operation (every one of these is sequentially consistent). The value is the last argument, as on macOS.
void ue4_os_memory_barrier() { std::atomic_thread_fence(std::memory_order_seq_cst); }
bool ue4_osatomic_cas32(int32_t old_value, int32_t new_value, int32_t* value) {
    return reinterpret_cast<std::atomic<int32_t>*>(value)->compare_exchange_strong(old_value, new_value);
}
bool ue4_osatomic_cas64(int64_t old_value, int64_t new_value, int64_t* value) {
    return reinterpret_cast<std::atomic<int64_t>*>(value)->compare_exchange_strong(old_value, new_value);
}
// The results are the NEW values (OSAtomicAdd32 and friends), except the "Orig" bit operations.
int32_t ue4_osatomic_add32(int32_t amount, int32_t* value) {
    return reinterpret_cast<std::atomic<int32_t>*>(value)->fetch_add(amount) + amount;
}
int64_t ue4_osatomic_add64(int64_t amount, int64_t* value) {
    return reinterpret_cast<std::atomic<int64_t>*>(value)->fetch_add(amount) + amount;
}
int32_t ue4_osatomic_inc32(int32_t* value) { return ue4_osatomic_add32(1, value); }
int32_t ue4_osatomic_dec32(int32_t* value) { return ue4_osatomic_add32(-1, value); }
int64_t ue4_osatomic_inc64(int64_t* value) { return ue4_osatomic_add64(1, value); }
int64_t ue4_osatomic_dec64(int64_t* value) { return ue4_osatomic_add64(-1, value); }
int32_t ue4_osatomic_or32(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_or(mask) | mask);
}
int32_t ue4_osatomic_and32(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_and(mask) & mask);
}
int32_t ue4_osatomic_xor32(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_xor(mask) ^ mask);
}
int32_t ue4_osatomic_or32_orig(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_or(mask));
}
int32_t ue4_osatomic_and32_orig(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_and(mask));
}
int32_t ue4_osatomic_xor32_orig(uint32_t mask, uint32_t* value) {
    return static_cast<int32_t>(reinterpret_cast<std::atomic<uint32_t>*>(value)->fetch_xor(mask));
}

// --- dispatch -----------------------------------------------------------------------------------------------------------
void ue4_dispatch_retain(void* obj) { objc::retain_object(static_cast<objc::ObjcObject*>(obj)); }
// dispatch_time_t: bit 63 clear = uptime ns (mach_absolute_time, timebase 1/1 here); bits 63..62 = 11 = wall clock as
// -ns (DISPATCH_WALLTIME_NOW = ~1). See darwin_dispatch.cpp (dispatch_timeout_remaining_ns).
uint64_t ue4_dispatch_time(uint64_t when, int64_t delta) {
    constexpr uint64_t kForever = ~0ULL;
    if (when == kForever) return kForever;
    if (static_cast<int64_t>(when) < 0) {  // wall clock
        if (when & (1ULL << 62)) {
            int64_t ns;
            if (when == ~1ULL) {
                timespec now{};
                clock_gettime(CLOCK_REALTIME, &now);
                ns = static_cast<int64_t>(now.tv_sec) * 1000000000LL + now.tv_nsec;
            } else {
                ns = -static_cast<int64_t>(when);
            }
            ns += delta;
            return ns <= 1 ? ~1ULL : static_cast<uint64_t>(-ns);
        }
        return when + static_cast<uint64_t>(delta);  // continuous clock
    }
    const uint64_t base = when == 0 ? darwin_mach_absolute_time() : when;
    if (delta < 0) return base > static_cast<uint64_t>(-delta) ? base + delta : 1;
    const uint64_t r = base + static_cast<uint64_t>(delta);
    return (r < base || static_cast<int64_t>(r) < 0) ? kForever : r;
}
void ue4_os_unfair_lock_lock(uint32_t* lock) { darwin_os_unfair_lock_lock_with_flags(lock, 0); }

// --- dyld image API: index 0 is the main executable, as on macOS --------------------------------------------------------
uint32_t dyld_main_index() {
    const uint32_t n = g_dyld->image_count();
    for (uint32_t i = 0; i < n; ++i) {
        const auto* h = static_cast<const uint32_t*>(g_dyld->image_header(i));
        if (h && h[3] == 2 /* MH_EXECUTE */) return i;
    }
    return 0;
}
uint32_t dyld_public_to_internal(uint32_t idx) {
    const uint32_t main = dyld_main_index();
    if (idx == 0) return main;
    return idx <= main ? idx - 1 : idx;
}
uint32_t ue4_dyld_image_count() { return g_dyld ? g_dyld->image_count() : 0; }
const void* ue4_dyld_get_image_header(uint32_t idx) {
    if (!g_dyld || idx >= g_dyld->image_count()) return nullptr;
    return g_dyld->image_header(dyld_public_to_internal(idx));
}
const char* ue4_dyld_get_image_name(uint32_t idx) {
    if (!g_dyld || idx >= g_dyld->image_count()) return nullptr;
    return g_dyld->image_name(dyld_public_to_internal(idx));
}
void ue4_dyld_register_add_image(void (*cb)(const void*, intptr_t)) {
    if (!g_dyld || !cb) return;
    const uint32_t n = g_dyld->image_count();
    MLR_LOGI(kTag, "_dyld_register_func_for_add_image(%p) from %s: called for the %u loaded images (images loaded later "
             "are not reported)", reinterpret_cast<void*>(cb), caller_text(__builtin_return_address(0)).c_str(), n);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t k = dyld_public_to_internal(i);
        cb(g_dyld->image_header(k), g_dyld->image_vmaddr_slide(k));
    }
}
void ue4_dyld_register_remove_image(void (*)(const void*, intptr_t)) {}

int ue4_proc_pidpath(int pid, char* buf, uint32_t size) {
    if (!buf || size == 0 || !g_dyld) return 0;
    if (pid != getpid()) {
        set_errno_darwin(darwin::kDarwinESRCH);
        return 0;
    }
    const char* path = ue4_dyld_get_image_name(0);
    if (!path) return 0;
    const size_t n = std::min<size_t>(std::strlen(path), size - 1);
    std::memcpy(buf, path, n);
    buf[n] = '\0';
    return static_cast<int>(n);
}

// --- Mach: ports, exception ports, task / host info, VM -------------------------------------------------------------------
// PLCrashReporter (the game's crash reporter) sets up a Mach exception server: ports and exception port swaps answer
// success with names nobody can send to; its server thread then waits in mach_msg for a message that never comes.
constexpr int kKernSuccess = 0, kKernInvalidAddress = 1, kKernNoSpace = 3, kKernInvalidArgument = 4,
              kKernFailure = 5;
std::atomic<uint32_t> g_next_port{0x1103};
uint32_t new_port_name() { return g_next_port.fetch_add(4, std::memory_order_relaxed); }

uint32_t ue4_mach_host_self() { return 0x0b03; }
uint32_t ue4_mach_thread_self() { return static_cast<uint32_t>(gettid()); }
int ue4_mach_port_allocate(uint32_t, uint32_t right, uint32_t* name) {
    if (!name) return kKernInvalidArgument;
    *name = new_port_name();
    MLR_LOGI(kTag, "mach_port_allocate(right %u) -> 0x%x (no Mach IPC here) from %s", right, *name,
             caller_text(__builtin_return_address(0)).c_str());
    return kKernSuccess;
}
int ue4_mach_port_ok2(uint32_t, uint32_t) { return kKernSuccess; }
int ue4_mach_port_ok3(uint32_t, uint32_t, uint32_t) { return kKernSuccess; }
int ue4_mach_port_ok4(uint32_t, uint32_t, uint32_t, uint32_t) { return kKernSuccess; }
int ue4_mach_port_request_notification(uint32_t, uint32_t, int, uint32_t, uint32_t, uint32_t, uint32_t* previous) {
    if (previous) *previous = 0;
    return kKernSuccess;
}
uint32_t ue4_mig_get_reply_port() {
    thread_local uint32_t t_port = new_port_name();
    return t_port;
}
void ue4_mig_port_noop(uint32_t) {}

// mach_msg(msg, option, send_size, rcv_size, rcv_name, timeout, notify)
constexpr int kMachSendMsg = 0x1, kMachRcvMsg = 0x2, kMachRcvTimeout = 0x100;
constexpr int kMachRcvTimedOut = 0x10004003, kMachSendInvalidDest = 0x10000003;
int ue4_mach_msg(void* msg, int option, uint32_t send_size, uint32_t rcv_size, uint32_t rcv_name, uint32_t timeout,
                 uint32_t) {
    // Steam mode: libsteam_api.dylib's questions to the Steam client (steam_bridge.cpp).
    int steam_rc = 0;
    if (steam_bridge_mach_msg(msg, option, send_size, rcv_size, rcv_name, &steam_rc)) return steam_rc;
    if (option & kMachRcvMsg) {
        if (option & kMachSendMsg) {
            UE4_ONCE("mach_msg (send + receive)", "no Mach IPC here: MACH_SEND_INVALID_DEST");
            return kMachSendInvalidDest;
        }
        if (option & kMachRcvTimeout) {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::min<uint32_t>(timeout, 60000)));
            return kMachRcvTimedOut;
        }
        MLR_LOGI(kTag, "mach_msg: receive on port 0x%x without a timeout from %s: no Mach message ever arrives here, "
                 "this thread waits for good", rcv_name, caller_text(__builtin_return_address(0)).c_str());
        for (;;) std::this_thread::sleep_for(std::chrono::hours(24));
    }
    return kKernSuccess;  // a send: nobody listens, the message is dropped
}
void ue4_mach_msg_destroy(void*) {}
int ue4_voucher_mach_msg_set(void*) { return 0; }

// task_get_exception_ports(task, mask, masks, *count, ports, behaviors, flavors)
int ue4_get_exception_ports(uint32_t, uint32_t, uint32_t*, uint32_t* count, uint32_t*, int*, int*) {
    if (count) *count = 0;
    return kKernSuccess;
}
// task_swap_exception_ports(task, mask, new_port, behavior, flavor, masks, *count, ports, behaviors, flavors)
int ue4_swap_exception_ports(uint32_t, uint32_t, uint32_t, int, int, uint32_t*, uint32_t* count, uint32_t*, int*,
                             int*) {
    if (count) *count = 0;
    UE4_ONCE("task/thread_swap_exception_ports", "accepted; no Mach exception is ever delivered here");
    return kKernSuccess;
}
int ue4_kern_failure() { return kKernFailure; }

// /proc/meminfo in KiB.
bool read_meminfo(uint64_t& total_kib, uint64_t& avail_kib) {
    total_kib = avail_kib = 0;
    FILE* f = std::fopen("/proc/meminfo", "re");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long v = 0;
        if (std::sscanf(line, "MemTotal: %llu", &v) == 1) total_kib = v;
        else if (std::sscanf(line, "MemAvailable: %llu", &v) == 1) avail_kib = v;
    }
    std::fclose(f);
    return total_kib != 0;
}
bool read_self_rss(uint64_t& rss_bytes, uint64_t& peak_bytes, uint64_t& vsize_bytes) {
    rss_bytes = peak_bytes = vsize_bytes = 0;
    FILE* f = std::fopen("/proc/self/status", "re");
    if (!f) return false;
    char line[128];
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long long v = 0;
        if (std::sscanf(line, "VmRSS: %llu", &v) == 1) rss_bytes = v * 1024;
        else if (std::sscanf(line, "VmHWM: %llu", &v) == 1) peak_bytes = v * 1024;
        else if (std::sscanf(line, "VmSize: %llu", &v) == 1) vsize_bytes = v * 1024;
    }
    std::fclose(f);
    return rss_bytes != 0;
}

// host_statistics(host, flavor, info, *count): HOST_VM_INFO (2) = vm_statistics (15 natural_t), HOST_CPU_LOAD_INFO (3).
int ue4_host_statistics(uint32_t, int flavor, uint32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    if (flavor == 2) {
        uint32_t st[15] = {};
        uint64_t total = 0, avail = 0;
        read_meminfo(total, avail);
        const uint64_t page_kib = static_cast<uint64_t>(getpagesize()) / 1024;
        st[0] = static_cast<uint32_t>(avail / page_kib);            // free_count
        st[1] = static_cast<uint32_t>((total - avail) / page_kib);  // active_count
        const uint32_t n = std::min<uint32_t>(*count, 15);
        std::memcpy(info, st, n * 4);
        *count = n;
        return kKernSuccess;
    }
    if (flavor == 3) {
        const uint32_t n = std::min<uint32_t>(*count, 4);
        std::memset(info, 0, n * 4);
        *count = n;
        return kKernSuccess;
    }
    UE4_ONCE("host_statistics", "flavor not supported (KERN_INVALID_ARGUMENT)");
    return kKernInvalidArgument;
}

// task_info(task, flavor, info, *count)
int ue4_task_info(uint32_t, int flavor, uint32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    uint64_t rss = 0, peak = 0, vsize = 0;
    read_self_rss(rss, peak, vsize);
    rusage ru{};
    ::getrusage(RUSAGE_SELF, &ru);
    auto put = [&](const void* src, size_t bytes, uint32_t natural_count) {
        const uint32_t n = std::min<uint32_t>(*count, natural_count);
        std::memset(info, 0, n * 4);
        std::memcpy(info, src, std::min<size_t>(bytes, n * 4));
        *count = n;
    };
    if (flavor == 20) {  // MACH_TASK_BASIC_INFO
        struct {
            uint64_t virtual_size, resident_size, resident_size_max;
            int32_t user_sec, user_usec, sys_sec, sys_usec;
            int32_t policy, suspend_count;
        } bi{vsize, rss, peak, static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
             static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec), 1, 0};
        static_assert(sizeof(bi) == 48);
        put(&bi, sizeof(bi), 12);
        return kKernSuccess;
    }
    if (flavor == 5 || flavor == 18) {  // TASK_BASIC_INFO_64, TASK_BASIC_INFO_64_2 (what arm64 code asks for); packed 4
#pragma pack(push, 4)
        struct {
            int32_t suspend_count;
            uint64_t virtual_size, resident_size;
            int32_t user_sec, user_usec, sys_sec, sys_usec;
            int32_t policy;
        } bi{0, vsize, rss, static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
             static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec), 1};
#pragma pack(pop)
        static_assert(sizeof(bi) == 40);
        put(&bi, sizeof(bi), 10);
        return kKernSuccess;
    }
    if (flavor == 22) {  // TASK_VM_INFO: virtual_size @0, page_size @12, resident @16, peak @24, phys_footprint @144
        uint8_t vi[93 * 4] = {};
        const uint32_t page = static_cast<uint32_t>(getpagesize());
        std::memcpy(vi + 0, &vsize, 8);
        std::memcpy(vi + 12, &page, 4);
        std::memcpy(vi + 16, &rss, 8);
        std::memcpy(vi + 24, &peak, 8);
        std::memcpy(vi + 48, &rss, 8);   // internal
        std::memcpy(vi + 56, &peak, 8);  // internal_peak
        std::memcpy(vi + 144, &rss, 8);  // phys_footprint
        put(vi, sizeof(vi), 93);
        return kKernSuccess;
    }
    if (flavor == 3) {  // TASK_THREAD_TIMES_INFO: user_time, system_time of live threads
        int32_t tt[4] = {static_cast<int32_t>(ru.ru_utime.tv_sec), static_cast<int32_t>(ru.ru_utime.tv_usec),
                         static_cast<int32_t>(ru.ru_stime.tv_sec), static_cast<int32_t>(ru.ru_stime.tv_usec)};
        put(tt, sizeof(tt), 4);
        return kKernSuccess;
    }
    MLR_LOGW(kTag, "task_info(flavor %d) from %s: not supported (KERN_INVALID_ARGUMENT)", flavor,
             caller_text(__builtin_return_address(0)).c_str());
    return kKernInvalidArgument;
}
int ue4_task_threads(uint32_t, void** list, uint32_t* count) {
    if (list) *list = nullptr;
    if (count) *count = 0;
    UE4_ONCE("task_threads", "not supported (KERN_FAILURE)");
    return kKernFailure;
}

// VM: VM_FLAGS_ANYWHERE 0x1 (else fixed), VM_FLAGS_OVERWRITE 0x4000; the upper byte is a tag.
constexpr int kVmFlagsAnywhere = 0x1, kVmFlagsOverwrite = 0x4000;
size_t round_page(uint64_t size) {
    const uint64_t pg = static_cast<uint64_t>(getpagesize());
    return static_cast<size_t>((size + pg - 1) & ~(pg - 1));
}
int vm_alloc(uint64_t* addr, uint64_t size, int flags, uint64_t mask) {
    if (!addr || size == 0) return kKernInvalidArgument;
    const size_t len = round_page(size);
    if (!(flags & kVmFlagsAnywhere)) {
        // Below 4 GiB is __PAGEZERO on macOS and ART's Java heap here: never mapped over (see darwin_mmap).
        if (*addr < (uint64_t{1} << 32)) {
            UE4_ONCE("mach_vm_allocate fixed below 4 GiB", "refused (KERN_NO_SPACE): ART's heap lives there");
            return kKernNoSpace;
        }
        int mf = MAP_PRIVATE | MAP_ANONYMOUS | ((flags & kVmFlagsOverwrite) ? MAP_FIXED : 0x100000 /* NOREPLACE */);
        void* want = reinterpret_cast<void*>(*addr);
        void* p = ::mmap(want, len, PROT_READ | PROT_WRITE, mf, -1, 0);
        if (p == MAP_FAILED) return kKernNoSpace;
        if (p != want) {
            ::munmap(p, len);
            return kKernNoSpace;
        }
        return kKernSuccess;
    }
    const uint64_t pg = static_cast<uint64_t>(getpagesize());
    const uint64_t align = std::max<uint64_t>(mask + 1, pg);
    const size_t span = len + (align > pg ? align : 0);
    void* p = ::mmap(nullptr, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return kKernNoSpace;
    uintptr_t start = reinterpret_cast<uintptr_t>(p);
    if (align > pg) {
        const uintptr_t aligned = (start + align - 1) & ~(align - 1);
        if (aligned > start) ::munmap(p, aligned - start);
        const uintptr_t end = start + span, aend = aligned + len;
        if (end > aend) ::munmap(reinterpret_cast<void*>(aend), end - aend);
        start = aligned;
    }
    *addr = start;
    return kKernSuccess;
}
int ue4_mach_vm_allocate(uint32_t, uint64_t* addr, uint64_t size, int flags) { return vm_alloc(addr, size, flags, 0); }
int ue4_mach_vm_deallocate(uint32_t, uint64_t addr, uint64_t size) {
    if (size == 0) return kKernSuccess;
    if (addr < (uint64_t{1} << 32)) {
        UE4_ONCE("mach_vm_deallocate below 4 GiB", "refused (KERN_INVALID_ADDRESS): ART's heap lives there");
        return kKernInvalidArgument;
    }
    return ::munmap(reinterpret_cast<void*>(addr), round_page(size)) == 0 ? kKernSuccess : kKernInvalidArgument;
}
// mach_vm_map(task, *addr, size, mask, flags, object, offset, copy, cur_prot, max_prot, inheritance)
int ue4_mach_vm_map(uint32_t, uint64_t* addr, uint64_t size, uint64_t mask, int flags, uint32_t object, uint64_t,
                    int, int cur_prot, int, int) {
    if (object != 0) {
        MLR_LOGW(kTag, "mach_vm_map of memory object 0x%x (size %llu) from %s: not supported (KERN_FAILURE)", object,
                 static_cast<unsigned long long>(size), caller_text(__builtin_return_address(0)).c_str());
        return kKernFailure;
    }
    const int rc = vm_alloc(addr, size, flags, mask);
    if (rc == kKernSuccess && (cur_prot & 7) != 3) {
        ::mprotect(reinterpret_cast<void*>(*addr), round_page(size), cur_prot & 7);
    }
    return rc;
}
int ue4_mach_make_memory_entry_64(uint32_t, uint64_t* size, uint64_t, int, uint32_t* handle, uint32_t) {
    if (handle) *handle = 0;
    (void)size;
    UE4_ONCE("mach_make_memory_entry_64", "no Mach memory objects here (KERN_FAILURE)");
    return kKernFailure;
}
// mach_vm_read_overwrite(task, addr, size, data, *outsize): PLCrashReporter's fault-safe memory read.
int ue4_mach_vm_read_overwrite(uint32_t, uint64_t addr, uint64_t size, uint64_t data, uint64_t* outsize) {
    iovec local{reinterpret_cast<void*>(data), static_cast<size_t>(size)};
    iovec remote{reinterpret_cast<void*>(addr), static_cast<size_t>(size)};
    const ssize_t n = ::process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    if (n < 0 || static_cast<uint64_t>(n) != size) {
        if (outsize) *outsize = n > 0 ? static_cast<uint64_t>(n) : 0;
        return kKernInvalidAddress;
    }
    if (outsize) *outsize = size;
    return kKernSuccess;
}
int ue4_vm_allocate(uint32_t t, uint64_t* addr, uint64_t size, int flags) { return ue4_mach_vm_allocate(t, addr, size, flags); }

// --- malloc zones: one zone record whose functions are the process heap ---------------------------------------------------
struct DarwinMallocZone {
    void* reserved1;
    void* reserved2;
    size_t (*size)(DarwinMallocZone*, const void*);
    void* (*malloc)(DarwinMallocZone*, size_t);
    void* (*calloc)(DarwinMallocZone*, size_t, size_t);
    void* (*valloc)(DarwinMallocZone*, size_t);
    void (*free)(DarwinMallocZone*, void*);
    void* (*realloc)(DarwinMallocZone*, void*, size_t);
    void (*destroy)(DarwinMallocZone*);
    const char* zone_name;
    unsigned (*batch_malloc)(DarwinMallocZone*, size_t, void**, unsigned);
    void (*batch_free)(DarwinMallocZone*, void**, unsigned);
    void* introspect;
    unsigned version;
    void* (*memalign)(DarwinMallocZone*, size_t, size_t);
    void (*free_definite_size)(DarwinMallocZone*, void*, size_t);
    size_t (*pressure_relief)(DarwinMallocZone*, size_t);
};
size_t zone_size(DarwinMallocZone*, const void* p) { return p ? malloc_usable_size(const_cast<void*>(p)) : 0; }
void* zone_malloc(DarwinMallocZone*, size_t n) { return std::malloc(n); }
void* zone_calloc(DarwinMallocZone*, size_t a, size_t b) { return std::calloc(a, b); }
void* zone_valloc(DarwinMallocZone*, size_t n) {
    void* p = nullptr;
    return posix_memalign(&p, static_cast<size_t>(getpagesize()), n) == 0 ? p : nullptr;
}
void zone_free(DarwinMallocZone*, void* p) { std::free(p); }
void* zone_realloc(DarwinMallocZone*, void* p, size_t n) { return std::realloc(p, n); }
void zone_destroy(DarwinMallocZone*) {}
void* zone_memalign(DarwinMallocZone*, size_t align, size_t n) {
    void* p = nullptr;
    return posix_memalign(&p, std::max<size_t>(align, sizeof(void*)), n) == 0 ? p : nullptr;
}
void zone_free_definite(DarwinMallocZone*, void* p, size_t) { std::free(p); }
size_t zone_pressure_relief(DarwinMallocZone*, size_t) { return 0; }
DarwinMallocZone* new_zone(const char* name) {
    auto* z = new DarwinMallocZone{};
    z->size = &zone_size;
    z->malloc = &zone_malloc;
    z->calloc = &zone_calloc;
    z->valloc = &zone_valloc;
    z->free = &zone_free;
    z->realloc = &zone_realloc;
    z->destroy = &zone_destroy;
    z->zone_name = name;
    z->version = 8;
    z->memalign = &zone_memalign;
    z->free_definite_size = &zone_free_definite;
    z->pressure_relief = &zone_pressure_relief;
    return z;
}
DarwinMallocZone* ue4_malloc_create_zone(size_t, unsigned) { return new_zone("MachlatorZone"); }
// malloc_default_zone(): one record for the process heap, as on macOS (zone name "DefaultMallocZone"). Control
// imports it (0.1.73: unresolved).
DarwinMallocZone* ue4_malloc_default_zone() {
    static DarwinMallocZone* const zone = new_zone("DefaultMallocZone");
    return zone;
}
void ue4_malloc_destroy_zone(DarwinMallocZone*) {}  // the record stays: memory from it may still be freed
size_t ue4_malloc_size(const void* p) { return p ? malloc_usable_size(const_cast<void*>(p)) : 0; }
int ue4_malloc_zone_check(DarwinMallocZone*) { return 1; }

int ue4_notify_register_dispatch(const char* name, int* token, void*, void*) {
    static std::atomic<int> s_next{1};
    if (token) *token = s_next.fetch_add(1);
    MLR_LOGI(kTag, "notify_register_dispatch('%s'): registered, never posted here", name ? name : "(null)");
    return 0;
}
int ue4_notify_cancel(int) { return 0; }
void ue4_os_log_internal(void*, void*, uint8_t, const char*, ...) {}

// --- os_log ----------------------------------------------------------------------------------------------------------
// _os_log_impl(dso, log, type, format, buf, size): the compiler packs the arguments into `buf` (libtrace layout:
// summary byte, argument count, then per argument a descriptor byte -- type in the high nibble: 0 scalar, 1 count,
// 2 string, 3 pointer, 4 object; privacy flags in the low one -- a size byte and the bytes). The message is formatted
// here from the format string and those arguments and written to the run's log under MLR_OSLOG. os_log objects are
// a subsystem and a category kept for the line's prefix.
struct OsLogObj {
    std::string subsystem;
    std::string category;
};
OsLogObj g_os_log_default{"", ""};

std::string os_log_format(const char* fmt, const uint8_t* buf, uint32_t size) {
    struct Arg {
        uint8_t type = 0;
        uint8_t size = 0;
        const uint8_t* data = nullptr;
    };
    std::vector<Arg> args;
    if (buf && size >= 2) {
        const uint32_t count = buf[1];
        uint32_t p = 2;
        for (uint32_t i = 0; i < count && p + 2 <= size; ++i) {
            Arg a;
            a.type = buf[p] >> 4;
            a.size = buf[p + 1];
            p += 2;
            if (p + a.size > size) break;
            a.data = buf + p;
            p += a.size;
            args.push_back(a);
        }
    }
    size_t next = 0;
    auto take = [&]() -> const Arg* { return next < args.size() ? &args[next++] : nullptr; };
    auto as_u64 = [](const Arg* a) -> uint64_t {
        uint64_t v = 0;
        if (a && a->data) std::memcpy(&v, a->data, std::min<size_t>(a->size, sizeof(v)));
        return v;
    };
    std::string out;
    if (!fmt) return out;
    for (const char* c = fmt; *c; ++c) {
        if (*c != '%') { out += *c; continue; }
        if (c[1] == '%') { out += '%'; ++c; continue; }
        ++c;
        if (*c == '{') {  // %{public}s, %{private}@, %{time_t}d ...: the annotation is dropped
            while (*c && *c != '}') ++c;
            if (*c) ++c;
        }
        std::string spec = "%";
        int precision = -1;
        while (*c && std::strchr("-+ #0", *c)) spec += *c++;
        if (*c == '*') { take(); ++c; }  // width from an argument: not applied
        while (*c && std::isdigit(static_cast<unsigned char>(*c))) spec += *c++;
        if (*c == '.') {
            ++c;
            if (*c == '*') { precision = static_cast<int>(as_u64(take())); ++c; }  // %.*s / %.*P: a count argument
            else {
                std::string digits;
                while (*c && std::isdigit(static_cast<unsigned char>(*c))) digits += *c++;
                precision = digits.empty() ? 0 : std::atoi(digits.c_str());
            }
        }
        bool wide = false;
        while (*c && std::strchr("hlLqjzt", *c)) { if (*c == 'l' || *c == 'q' || *c == 'j' || *c == 'z' || *c == 't') wide = true; ++c; }
        if (!*c) break;
        const char conv = *c;
        const Arg* a = take();
        char tmp[128];
        switch (conv) {
            case 'd': case 'i': {
                const uint64_t raw = as_u64(a);
                const int64_t v = (a && a->size == 4) || !wide ? static_cast<int64_t>(static_cast<int32_t>(raw)) : static_cast<int64_t>(raw);
                std::snprintf(tmp, sizeof(tmp), (spec + "lld").c_str(), static_cast<long long>(v));
                out += tmp;
                break;
            }
            case 'u': case 'x': case 'X': case 'o': {
                uint64_t v = as_u64(a);
                if (a && a->size == 4) v = static_cast<uint32_t>(v);
                std::snprintf(tmp, sizeof(tmp), (spec + "ll" + conv).c_str(), static_cast<unsigned long long>(v));
                out += tmp;
                break;
            }
            case 'c': out += static_cast<char>(as_u64(a)); break;
            case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
                double v = 0;
                if (a && a->data && a->size == 8) std::memcpy(&v, a->data, 8);
                else if (a && a->data && a->size == 4) { float f; std::memcpy(&f, a->data, 4); v = f; }
                if (precision >= 0) spec += "." + std::to_string(precision);
                std::snprintf(tmp, sizeof(tmp), (spec + conv).c_str(), v);
                out += tmp;
                break;
            }
            case 'p': std::snprintf(tmp, sizeof(tmp), "0x%llx", static_cast<unsigned long long>(as_u64(a))); out += tmp; break;
            case 's': {
                const char* s = reinterpret_cast<const char*>(as_u64(a));
                if (!a || a->type != 2) out += "<?>";
                else if (!s) out += "(null)";
                else out += precision >= 0 ? std::string(s, strnlen(s, precision)) : std::string(s);
                break;
            }
            case '@': {
                void* o = reinterpret_cast<void*>(as_u64(a));
                if (!o) { out += "(null)"; break; }
                void* d = objc::mlr_objc_msgSend(o, objc::register_selector("description"));
                const char* s = d ? static_cast<const char*>(objc::mlr_objc_msgSend(d, objc::register_selector("UTF8String"))) : nullptr;
                out += s ? s : "<object>";
                break;
            }
            case 'P': out += "<data " + std::to_string(precision < 0 ? 0 : precision) + " bytes>"; break;
            default: out += spec + conv; break;
        }
    }
    return out;
}

void os_log_emit(void* log, uint8_t type, const char* fmt, const uint8_t* buf, uint32_t size) {
    // A debug message the game sent without asking os_log_type_enabled: dropped before it is formatted, as on a Mac.
    if (type == 0x02 && ::machlator::min_log_level() != ::machlator::LogLevel::Debug) return;
    const auto* l = static_cast<const OsLogObj*>(log);
    const std::string msg = os_log_format(fmt, buf, size);
    const char* kind = type == 0x10 ? "error" : type == 0x11 ? "fault" : type == 0x01 ? "info" : type == 0x02 ? "debug" : "default";
    const std::string prefix = (l && !l->subsystem.empty()) ? "[" + l->subsystem + (l->category.empty() ? "" : ":" + l->category) + "] " : "";
    if (type >= 0x10) MLR_LOGW("MLR_OSLOG", "%s(%s) %s", prefix.c_str(), kind, msg.c_str());
    else MLR_LOGI("MLR_OSLOG", "%s(%s) %s", prefix.c_str(), kind, msg.c_str());
}
int ue4_check_fd_set_overflow(int, const void*, int) { return 1; }

// =====================================================================================================================
// CFRunLoop / NSRunLoop / NSThread (UE4 Mac: FCocoaGameThread, FCocoaRunLoopSource, MainThreadCall / GameThreadCall)
// =====================================================================================================================
// A real run loop per thread: version-0 sources with the schedule / cancel / perform callbacks, signalled from any
// thread, performed on the run loop's own thread while it runs in a matching mode. The main thread's run loop is
// driven by -[NSApplication run] (frameworks_core: the extra tick) and by CFRunLoopRunInMode on the main thread.

struct RlSource;
struct RunLoopObj : objc::ObjcObject {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<std::pair<RlSource*, std::string>> sources;
    std::vector<std::string> mode_stack;
    bool woken = false;
    bool is_main = false;
    std::atomic<bool> stop{false};  // CFRunLoopStop: the innermost run of this loop returns kCFRunLoopRunStopped
};
struct RlSource : objc::ObjcObject {
    uintptr_t ctx[10] = {};  // CFRunLoopSourceContext version 0
    std::atomic<bool> signaled{false};
    std::mutex mtx;
    std::vector<RunLoopObj*> loops;
    ~RlSource() {
        if (ctx[3]) reinterpret_cast<void (*)(const void*)>(ctx[3])(reinterpret_cast<const void*>(ctx[1]));
    }
    void* info() const { return reinterpret_cast<void*>(ctx[1]); }
};

objc::ObjcClass* g_cls_runloop = nullptr;
objc::ObjcClass* g_cls_rl_source = nullptr;
RunLoopObj* g_main_rl = nullptr;
thread_local RunLoopObj* t_rl = nullptr;
std::atomic<uint64_t> g_main_handled{0};

constexpr const char* kDefaultMode = "kCFRunLoopDefaultMode";
constexpr const char* kCommonModes = "kCFRunLoopCommonModes";
constexpr int32_t kRunFinished = 1, kRunStopped = 2, kRunTimedOut = 3, kRunHandledSource = 4;

RunLoopObj* new_run_loop(bool is_main) {
    auto* rl = objc::make_object<RunLoopObj>(g_cls_runloop);
    rl->is_main = is_main;
    return rl;  // never released: a thread's run loop lives as long as the process
}
RunLoopObj* current_run_loop() {
    if (t_rl) return t_rl;
    t_rl = on_main_thread() ? g_main_rl : new_run_loop(false);
    return t_rl;
}
RunLoopObj* as_run_loop(void* rl) {
    if (!rl) return nullptr;
    if (objc::object_class(rl) != g_cls_runloop) {
        UE4_ONCE("CFRunLoop function", "called with an object that is not a run loop of this runtime (ignored)");
        return nullptr;
    }
    return static_cast<RunLoopObj*>(rl);
}
bool mode_matches(const std::string& added, const std::string& running) {
    if (added == running) return true;
    if (added == kCommonModes) {
        return running == kDefaultMode || running == "NSModalPanelRunLoopMode" || running == "NSEventTrackingRunLoopMode";
    }
    return false;
}
bool any_signaled_locked(RunLoopObj* rl, const std::string& mode) {
    for (auto& [s, m] : rl->sources) {
        if (s->signaled.load(std::memory_order_acquire) && mode_matches(m, mode)) return true;
    }
    return false;
}
// Performs the signalled sources of `mode` (all of them, or only the first); returns how many ran.
int perform_signaled(RunLoopObj* rl, const std::string& mode, bool only_one) {
    std::vector<RlSource*> todo;
    {
        std::lock_guard lock(rl->mtx);
        for (auto& [s, m] : rl->sources) {
            if (!mode_matches(m, mode)) continue;
            if (s->signaled.exchange(false, std::memory_order_acq_rel)) {
                objc::retain_object(s);
                todo.push_back(s);
                if (only_one) break;
            }
        }
    }
    static std::atomic<bool> s_logged_main{false}, s_logged_other{false};
    if (!todo.empty() && !(rl->is_main ? s_logged_main : s_logged_other).exchange(true)) {
        MLR_LOGI(kTag, "Run loop source performed for the first time on %s (mode '%s', perform %s)",
                 rl->is_main ? "the main thread" : "a game thread", mode.c_str(),
                 caller_text(reinterpret_cast<void*>(todo[0]->ctx[9])).c_str());
    }
    for (RlSource* s : todo) {
        if (s->ctx[9]) reinterpret_cast<void (*)(void*)>(s->ctx[9])(s->info());
        objc::release_object(s);
    }
    return static_cast<int>(todo.size());
}

// The main thread's sources, at every turn of the main run loop (frameworks_core extra tick).
void main_loop_extra_tick() {
    if (!g_main_rl) return;
    static bool s_checked = false;
    if (!s_checked) {
        s_checked = true;
        if (!on_main_thread()) {
            MLR_LOGW(kTag, "The main run loop turns on a thread that is not the one recorded as main at start-up");
        }
    }
    std::string mode = kDefaultMode;
    {
        std::lock_guard lock(g_main_rl->mtx);
        if (!g_main_rl->mode_stack.empty()) mode = g_main_rl->mode_stack.back();
    }
    const int n = perform_signaled(g_main_rl, mode, false);
    if (n > 0) g_main_handled.fetch_add(static_cast<uint64_t>(n), std::memory_order_relaxed);
}

void* ue4_cf_runloop_get_current() { return current_run_loop(); }
void* ue4_cf_runloop_get_main() { return g_main_rl; }

void* ue4_cf_runloop_source_create(void*, long, const uintptr_t* context) {
    if (!context) return nullptr;
    if (context[0] != 0) {
        MLR_LOGW(kTag, "CFRunLoopSourceCreate: version %lu context (Mach port source) is not supported, from %s",
                 static_cast<unsigned long>(context[0]), caller_text(__builtin_return_address(0)).c_str());
        return nullptr;
    }
    auto* s = objc::make_object<RlSource>(g_cls_rl_source);
    std::memcpy(s->ctx, context, sizeof(s->ctx));
    if (s->ctx[2]) {  // retain(info) returns the info to keep
        s->ctx[1] = reinterpret_cast<uintptr_t>(
            reinterpret_cast<const void* (*)(const void*)>(s->ctx[2])(reinterpret_cast<const void*>(s->ctx[1])));
    }
    return s;
}
void ue4_cf_runloop_add_source(void* rl_raw, void* src_raw, void* mode_obj) {
    RunLoopObj* rl = as_run_loop(rl_raw);
    if (!rl || !src_raw) return;
    auto* s = static_cast<RlSource*>(src_raw);
    const std::string mode = mode_obj ? cf_string_utf8(mode_obj) : kDefaultMode;
    {
        std::lock_guard lock(rl->mtx);
        for (auto& [es, em] : rl->sources) {
            if (es == s && em == mode) return;
        }
        objc::retain_object(s);
        rl->sources.emplace_back(s, mode);
    }
    {
        std::lock_guard lock(s->mtx);
        if (std::find(s->loops.begin(), s->loops.end(), rl) == s->loops.end()) s->loops.push_back(rl);
    }
    if (s->ctx[7]) reinterpret_cast<void (*)(void*, void*, void*)>(s->ctx[7])(s->info(), rl, mode_obj);
}
void ue4_cf_runloop_remove_source(void* rl_raw, void* src_raw, void* mode_obj) {
    RunLoopObj* rl = as_run_loop(rl_raw);
    if (!rl || !src_raw) return;
    auto* s = static_cast<RlSource*>(src_raw);
    const std::string mode = mode_obj ? cf_string_utf8(mode_obj) : kDefaultMode;
    bool removed = false;
    {
        std::lock_guard lock(rl->mtx);
        for (auto it = rl->sources.begin(); it != rl->sources.end(); ++it) {
            if (it->first == s && it->second == mode) {
                rl->sources.erase(it);
                removed = true;
                break;
            }
        }
    }
    if (!removed) return;
    if (s->ctx[8]) reinterpret_cast<void (*)(void*, void*, void*)>(s->ctx[8])(s->info(), rl, mode_obj);
    objc::release_object(s);
}
void wake_loop(RunLoopObj* rl) {
    {
        std::lock_guard lock(rl->mtx);
        rl->woken = true;
    }
    rl->cv.notify_all();
    if (rl->is_main) wake_main_run_loop_now();
}
void ue4_cf_runloop_source_signal(void* src_raw) {
    if (!src_raw) return;
    auto* s = static_cast<RlSource*>(src_raw);
    s->signaled.store(true, std::memory_order_release);
    std::vector<RunLoopObj*> loops;
    {
        std::lock_guard lock(s->mtx);
        loops = s->loops;
    }
    for (RunLoopObj* rl : loops) {
        rl->cv.notify_all();  // CFRunLoopWakeUp is still the caller's job; a waiting loop re-checks its sources
        if (rl->is_main) wake_main_run_loop_now();
    }
}
void ue4_cf_runloop_wakeup(void* rl_raw) {
    if (RunLoopObj* rl = as_run_loop(rl_raw)) wake_loop(rl);
}
void* ue4_cf_runloop_copy_current_mode(void* rl_raw) {
    RunLoopObj* rl = as_run_loop(rl_raw);
    if (!rl) return nullptr;
    std::lock_guard lock(rl->mtx);
    if (!rl->mode_stack.empty()) return cf_make_string(rl->mode_stack.back());
    return rl->is_main ? cf_make_string(kDefaultMode) : nullptr;  // the main thread runs -[NSApplication run]
}

int32_t run_in_mode(const std::string& mode, double seconds, bool return_after_source) {
    RunLoopObj* rl = current_run_loop();
    if (!rl->is_main) {
        std::lock_guard lock(rl->mtx);
        bool any = false;
        for (auto& [s, m] : rl->sources) any = any || mode_matches(m, mode);
        if (!any) return kRunFinished;
    }
    using clock = std::chrono::steady_clock;
    const double secs = std::isfinite(seconds) ? std::clamp(seconds, 0.0, 1.0e7) : 1.0e7;
    const auto deadline = clock::now() + std::chrono::microseconds(static_cast<int64_t>(secs * 1e6));
    {
        std::lock_guard lock(rl->mtx);
        rl->mode_stack.push_back(mode);
    }
    int32_t result = kRunTimedOut;
    for (;;) {
        int handled = 0;
        if (rl->is_main) {
            // Main-queue blocks count as a handled source, as in CoreFoundation (its dispatch port). Until 0.3.24 they
            // did not, and a wait with distantFuture never returned once nothing else came: Cyberpunk 2077's
            // -[GameWindow toggleWindowFullscreen:] wait (GOG 0x10458dab8) checks its window between calls, so the Epic
            // copy, which gets this run loop, stood on a black screen (issue 6, 0.3.23 log).
            const uint64_t before = g_main_handled.load(std::memory_order_relaxed);
            const uint64_t blocks_before = darwin_dispatch_main_queue_blocks_run();
            main_run_loop_tick();  // its extra tick performs this mode's sources
            handled = static_cast<int>(g_main_handled.load(std::memory_order_relaxed) - before) +
                      static_cast<int>(darwin_dispatch_main_queue_blocks_run() - blocks_before);
        } else {
            handled = perform_signaled(rl, mode, return_after_source);
        }
        if (handled > 0 && return_after_source) {
            result = kRunHandledSource;
            break;
        }
        if (rl->stop.exchange(false, std::memory_order_acq_rel)) {
            result = kRunStopped;
            break;
        }
        const auto now = clock::now();
        if (now >= deadline) break;
        const auto left_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        if (rl->is_main) {
            main_run_loop_wait(std::max<int64_t>(1, std::min<int64_t>(left_ms, 50)));
        } else {
            std::unique_lock lock(rl->mtx);
            rl->cv.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(100)),
                              [&] { return rl->woken || rl->stop.load() || any_signaled_locked(rl, mode); });
            rl->woken = false;
        }
    }
    {
        std::lock_guard lock(rl->mtx);
        rl->mode_stack.pop_back();
    }
    return result;
}
int32_t ue4_cf_runloop_run_in_mode(void* mode_obj, double seconds, bool return_after_source) {
    return run_in_mode(mode_obj ? cf_string_utf8(mode_obj) : kDefaultMode, seconds, return_after_source);
}
// CFRunLoopRun: the default mode until CFRunLoopStop, or until the loop has no source in it (kCFRunLoopRunFinished),
// as CoreFoundation does. Unity's player calls it (UnityPlayer.dylib +0xd4535c) and stops it (+0xd43380).
void cf_runloop_run() {
    for (;;) {
        const int32_t r = run_in_mode(kDefaultMode, 1.0e10, false);
        if (r == kRunStopped || r == kRunFinished) return;
    }
}
void cf_runloop_stop(void* rl_raw) {
    if (RunLoopObj* rl = as_run_loop(rl_raw)) {
        rl->stop.store(true, std::memory_order_release);
        wake_loop(rl);
    }
}

// NSRunLoop: the CFRunLoop objects are of class NSRunLoop (-getCFRunLoop answers self).
void* nsrl_current(objc::ObjcClass*, objc::SEL) { return current_run_loop(); }
void* nsrl_main(objc::ObjcClass*, objc::SEL) { return g_main_rl; }
void* nsrl_get_cf(objc::ObjcObject* self, objc::SEL) { return self; }
constexpr double kCfAbsoluteEpochOffset = 978307200.0;  // 2001-01-01 in Unix time
double cf_absolute_now() {
    timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return static_cast<double>(ts.tv_sec) + ts.tv_nsec / 1e9 - kCfAbsoluteEpochOffset;
}
struct NSDateObj : objc::ObjcObject {
    double abs_time;  // seconds since 2001-01-01 UTC
};
bool nsrl_run_mode_before_date(objc::ObjcObject* self, objc::SEL, void* mode, void* date) {
    double secs = 0.0;
    if (date) {
        secs = static_cast<NSDateObj*>(date)->abs_time - cf_absolute_now();
    }
    if (self != current_run_loop()) UE4_ONCE("-[NSRunLoop runMode:beforeDate:]", "run loop of another thread");
    return run_in_mode(mode ? cf_string_utf8(mode) : kDefaultMode, secs, true) != kRunFinished;
}
void nsrl_run(objc::ObjcObject*, objc::SEL) {
    for (;;) {
        if (run_in_mode(kDefaultMode, 1.0e7, false) == kRunFinished) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}
void* nsrl_current_mode(objc::ObjcObject* self, objc::SEL) { return ue4_cf_runloop_copy_current_mode(self); }

// NSThread: state in a side table (a guest subclass, FCocoaGameThread, lays its ivars out after Apple's NSThread).
struct ThreadInfo {
    void* target = nullptr;
    objc::SEL selector = nullptr;
    void* argument = nullptr;
    size_t stack_size = 0;
    std::string name;
    std::atomic<bool> cancelled{false}, started{false}, finished{false};
    bool is_main = false;
    std::atomic<void*> dictionary{nullptr};  // -threadDictionary, made on first use
};
objc::ObjcClass* g_cls_nsthread = nullptr;
std::mutex g_thread_mtx;
std::unordered_map<const void*, ThreadInfo*> g_thread_infos;
objc::ObjcObject* g_main_nsthread = nullptr;
thread_local objc::ObjcObject* t_current_nsthread = nullptr;

ThreadInfo* thread_info(const void* self) {
    std::lock_guard lock(g_thread_mtx);
    ThreadInfo*& info = g_thread_infos[self];
    if (!info) {
        info = new ThreadInfo();
        // Goes with the object: until 0.3.8 it stayed, and a new NSThread at the same address was "already started" and
        // its -start did nothing.
        objc::set_object_dtor(static_cast<objc::ObjcObject*>(const_cast<void*>(self)), +[](objc::ObjcObject* o) {
            ThreadInfo* gone = nullptr;
            {
                std::lock_guard l(g_thread_mtx);
                auto it = g_thread_infos.find(o);
                if (it == g_thread_infos.end()) return;
                gone = it->second;
                g_thread_infos.erase(it);
            }
            for (void* v : {gone->target, gone->argument, gone->dictionary.load()}) {
                if (v) objc::release_object(static_cast<objc::ObjcObject*>(v));
            }
            delete gone;
        });
    }
    return info;
}
objc::ObjcObject* current_nsthread() {
    if (t_current_nsthread) return t_current_nsthread;
    if (on_main_thread()) {
        if (!g_main_nsthread) {
            g_main_nsthread = objc::alloc_object(g_cls_nsthread, sizeof(objc::ObjcObject));
            ThreadInfo* i = thread_info(g_main_nsthread);
            i->is_main = true;
            i->name = "main";
            i->started = true;
        }
        t_current_nsthread = g_main_nsthread;
    } else {
        t_current_nsthread = objc::alloc_object(g_cls_nsthread, sizeof(objc::ObjcObject));
        thread_info(t_current_nsthread)->started = true;
    }
    return t_current_nsthread;
}
void* nsthread_current(objc::ObjcClass*, objc::SEL) { return current_nsthread(); }
void* nsthread_main_thread(objc::ObjcClass*, objc::SEL) {
    if (!g_main_nsthread) {
        g_main_nsthread = objc::alloc_object(g_cls_nsthread, sizeof(objc::ObjcObject));
        ThreadInfo* i = thread_info(g_main_nsthread);
        i->is_main = true;
        i->name = "main";
        i->started = true;
    }
    return g_main_nsthread;
}
bool nsthread_cls_is_main(objc::ObjcClass*, objc::SEL) { return on_main_thread(); }
bool nsthread_is_main(objc::ObjcObject* self, objc::SEL) { return thread_info(self)->is_main; }
void* nsthread_init(objc::ObjcObject* self, objc::SEL) {
    if (self) thread_info(self);
    return self;
}
void* nsthread_init_target(objc::ObjcObject* self, objc::SEL, void* target, objc::SEL sel, void* arg) {
    if (!self) return nullptr;
    ThreadInfo* i = thread_info(self);
    i->target = target;
    i->selector = sel;
    i->argument = arg;
    objc::retain_object(static_cast<objc::ObjcObject*>(target));
    objc::retain_object(static_cast<objc::ObjcObject*>(arg));
    return self;
}
void nsthread_set_stack_size(objc::ObjcObject* self, objc::SEL, uint64_t size) { thread_info(self)->stack_size = size; }
uint64_t nsthread_stack_size(objc::ObjcObject* self, objc::SEL) {
    const size_t s = thread_info(self)->stack_size;
    return s ? s : 512 * 1024;
}
void nsthread_set_name(objc::ObjcObject* self, objc::SEL, void* name) {
    ThreadInfo* i = thread_info(self);
    i->name = name ? cf_string_utf8(name) : "";
    if (self == t_current_nsthread && !i->name.empty()) {
        char n[16];
        std::snprintf(n, sizeof(n), "%s", i->name.c_str());
        pthread_setname_np(pthread_self(), n);
    }
}
void* nsthread_name(objc::ObjcObject* self, objc::SEL) { return cf_make_string(thread_info(self)->name); }
// -[NSThread threadDictionary]: one NSMutableDictionary per thread object, made on first use. Mono's
// mono-threads-mach keeps its MonoDeadLetter there for every thread it registers (SoC 0.1.100: unanswered, the
// message went to nil). The dictionary lives as long as the thread object, which here is never freed for threads
// this runtime did not start, so the dead letter's -dealloc (Mono's detach on thread exit) does not run; Mono
// detaches those threads through its own pthread key destructor as well.
void* nsthread_thread_dictionary(objc::ObjcObject* self, objc::SEL) {
    if (!self) return nullptr;
    ThreadInfo* i = thread_info(self);
    if (void* d = i->dictionary.load(std::memory_order_acquire)) return d;
    objc::ObjcClass* cls = objc::lookup_class("NSMutableDictionary");
    void* made = cls ? msg(cls, "dictionary") : nullptr;  // +1: kept by the thread object
    void* expected = nullptr;
    if (made && !i->dictionary.compare_exchange_strong(expected, made, std::memory_order_acq_rel)) {
        objc::release_object(static_cast<objc::ObjcObject*>(made));
        return expected;
    }
    return made;
}
void nsthread_cancel(objc::ObjcObject* self, objc::SEL) { thread_info(self)->cancelled = true; }
bool nsthread_is_cancelled(objc::ObjcObject* self, objc::SEL) { return thread_info(self)->cancelled; }
bool nsthread_is_finished(objc::ObjcObject* self, objc::SEL) { return thread_info(self)->finished; }
bool nsthread_is_executing(objc::ObjcObject* self, objc::SEL) {
    ThreadInfo* i = thread_info(self);
    return i->started && !i->finished;
}
// -[NSThread main]: the target / selector given at init (a subclass overrides it and calls super).
void nsthread_main(objc::ObjcObject* self, objc::SEL) {
    ThreadInfo* i = thread_info(self);
    if (i->target && i->selector) msg<void>(i->target, i->selector, i->argument);
}
void* nsthread_entry(void* arg) {
    auto* self = static_cast<objc::ObjcObject*>(arg);
    t_current_nsthread = self;
    ThreadInfo* i = thread_info(self);
    if (!i->name.empty()) {
        char n[16];
        std::snprintf(n, sizeof(n), "%s", i->name.c_str());
        pthread_setname_np(pthread_self(), n);
    }
    MLR_LOGI(kTag, "NSThread %p (class %s, '%s') running -main on tid %d", static_cast<void*>(self),
             (objc::object_class(self) && objc::object_class(self)->name) ? objc::object_class(self)->name : "?",
             i->name.c_str(), static_cast<int>(gettid()));
    {
        objc::AutoreleasePoolScope pool;
        msg<void>(self, "main");
    }
    i->finished = true;
    t_current_nsthread = nullptr;
    MLR_LOGI(kTag, "NSThread %p finished -main", static_cast<void*>(self));
    objc::release_object(self);
    return nullptr;
}
void nsthread_start(objc::ObjcObject* self, objc::SEL) {
    ThreadInfo* i = thread_info(self);
    if (i->started.exchange(true)) return;
    objc::retain_object(self);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    size_t stack = i->stack_size ? i->stack_size : 8u << 20;
    stack = std::max<size_t>(stack, 1u << 20);
    stack = (stack + 0xffff) & ~static_cast<size_t>(0xffff);
    pthread_attr_setstacksize(&attr, stack);
    pthread_t t{};
    const int rc = pthread_create(&t, &attr, &nsthread_entry, self);
    pthread_attr_destroy(&attr);
    MLR_LOGI(kTag, "-[NSThread start] %p (class %s, stack %zu KiB) -> rc %d", static_cast<void*>(self),
             (objc::object_class(self) && objc::object_class(self)->name) ? objc::object_class(self)->name : "?",
             stack / 1024, rc);
    if (rc != 0) {
        i->started = false;
        objc::release_object(self);
    }
}
void nsthread_detach_new(objc::ObjcClass*, objc::SEL, objc::SEL sel, void* target, void* arg) {
    objc::ObjcObject* t = objc::alloc_object(g_cls_nsthread, sizeof(objc::ObjcObject));
    nsthread_init_target(t, nullptr, target, sel, arg);
    nsthread_start(t, nullptr);
    objc::release_object(t);  // the running thread holds it
}
void nsthread_sleep(objc::ObjcClass*, objc::SEL, double secs) {
    if (secs > 0) std::this_thread::sleep_for(std::chrono::microseconds(static_cast<int64_t>(secs * 1e6)));
}

// =====================================================================================================================
// CoreFoundation: CFBundle, CFLocale, CFUUID, CFURL
// =====================================================================================================================
void* main_bundle() {
    objc::ObjcClass* cls = objc::lookup_class("NSBundle");
    return cls ? msg(cls, "mainBundle") : nullptr;
}
std::string bundle_dir() {
    void* b = main_bundle();
    void* p = b ? msg(b, "bundlePath") : nullptr;
    return p ? cf_string_utf8(p) : std::string();
}
// Top-level <key>/<string> pairs of Contents/Info.plist (XML, as the game ships it).
// Read once per bundle: another one becomes the main bundle when a launcher starts the game through exec.
const std::unordered_map<std::string, std::string>& info_plist() {
    static std::mutex s_mtx;
    static std::map<std::string, const std::unordered_map<std::string, std::string>> s_maps;  // its entries never move
    const std::string bundle = bundle_dir();
    std::lock_guard lock(s_mtx);
    if (auto it = s_maps.find(bundle); it != s_maps.end()) return it->second;
    return s_maps.emplace(bundle, [&bundle] {
        std::unordered_map<std::string, std::string> m;
        const std::string path = bundle + "/Contents/Info.plist";
        vfs::ensure_file(path);  // a network game (runtime/vfs)
        std::ifstream f(path);
        if (!f) {
            MLR_LOGW(kTag, "Info.plist not readable at %s: CFBundle / NSBundle info keys answer nil", path.c_str());
            return m;
        }
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string text = ss.str();
        static const std::regex re(R"(<key>([^<]*)</key>\s*<string>([^<]*)</string>)");
        for (auto it = std::sregex_iterator(text.begin(), text.end(), re); it != std::sregex_iterator(); ++it) {
            m.emplace((*it)[1].str(), (*it)[2].str());
        }
        MLR_LOGI(kTag, "Info.plist: %zu string keys (CFBundleIdentifier '%s', CFBundleShortVersionString '%s')",
                 m.size(), m.count("CFBundleIdentifier") ? m.at("CFBundleIdentifier").c_str() : "",
                 m.count("CFBundleShortVersionString") ? m.at("CFBundleShortVersionString").c_str() : "");
        return m;
    }()).first->second;
}
void* info_value(void* key) {
    if (!key) return nullptr;
    const auto& m = info_plist();
    auto it = m.find(cf_string_utf8(key));
    return it == m.end() ? nullptr : cf_make_string(it->second);
}
void* nsbundle_object_for_info_key(objc::ObjcObject*, objc::SEL, void* key) { return info_value(key); }
void* nsbundle_info_dictionary(objc::ObjcObject*, objc::SEL) {
    static std::mutex s_mtx;
    static std::map<const void*, void*> s_dicts;  // by info_plist()'s map: one per bundle
    const auto& info = info_plist();
    std::lock_guard lock(s_mtx);
    if (auto it = s_dicts.find(&info); it != s_dicts.end()) return it->second;
    return s_dicts[&info] = [&info] {
        std::vector<const void*> keys, vals;
        for (const auto& [k, v] : info) {
            keys.push_back(cf_make_string(k));
            vals.push_back(cf_make_string(v));
        }
        return g_cf_dict_create ? g_cf_dict_create(nullptr, keys.data(), vals.data(), static_cast<long>(keys.size()),
                                                   nullptr, nullptr)
                                : nullptr;
    }();
}
void* resource_path_for(void* name, void* type, void* subdir) {
    std::string file = name ? cf_string_utf8(name) : "";
    const std::string ext = type ? cf_string_utf8(type) : "";
    if (!ext.empty()) file += (ext[0] == '.' ? "" : ".") + ext;
    std::string dir = bundle_dir() + "/Contents/Resources";
    if (subdir) dir += "/" + cf_string_utf8(subdir);
    const std::string path = dir + "/" + file;
    if (::access(path.c_str(), F_OK) != 0) return nullptr;
    return cf_make_string(path);
}
void* nsbundle_path_for_resource(objc::ObjcObject*, objc::SEL, void* name, void* type) {
    return resource_path_for(name, type, nullptr);
}
void* nsbundle_path_for_resource_dir(objc::ObjcObject*, objc::SEL, void* name, void* type, void* dir) {
    return resource_path_for(name, type, dir);
}
void* path_to_url(void* path) {
    objc::ObjcClass* url_cls = objc::lookup_class("NSURL");
    return (path && url_cls) ? msg(url_cls, "fileURLWithPath:", path) : nullptr;
}

// -[NSBundle URLForResource:withExtension:] of the main bundle: a file URL in Contents/Resources, nil when the file is
// not there. Every name asked is logged once (Unity asks one early in PlayerMain, SoC 0.1.100, which was unanswered).
void* nsbundle_url_for_resource(objc::ObjcObject*, objc::SEL, void* name, void* ext) {
    void* path = resource_path_for(name, ext, nullptr);
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_logged;
    const std::string asked = (name ? cf_string_utf8(name) : std::string()) + "." + (ext ? cf_string_utf8(ext) : "");
    bool first = false;
    {
        std::lock_guard lock(s_mtx);
        first = s_logged.insert(asked).second;
    }
    if (first) {
        MLR_LOGI(kTag, "-[NSBundle(main) URLForResource:'%s'] -> %s, from %s", asked.c_str(),
                 path ? "found in Contents/Resources" : "not in Contents/Resources (nil)",
                 caller_text(__builtin_return_address(0)).c_str());
    }
    return path_to_url(path);
}

void* ue4_cf_bundle_get_main() { return main_bundle(); }
void* ue4_cf_bundle_get_info_value(void*, void* key) { return info_value(key); }
void* ue4_cf_bundle_copy_resource_url(void*, void* name, void* type, void* subdir) {
    return path_to_url(resource_path_for(name, type, subdir));
}
// Loadable bundles of the game (Contents/PlugIns/<name>.bundle, native plugins of Unity and Mono's P/Invoke):
// CFBundleCreate gives a bundle object for a folder that holds Contents/MacOS/<CFBundleExecutable>; the executable
// is loaded as a Mach-O by the runtime's dlopen when it is first needed (CFBundleLoadExecutable or the first
// CFBundleGetFunctionPointerForName), and functions are looked up in it with dlsym. One object per path, kept for the
// life of the process as CFBundle does (CFBundleCreate on the same path answers the same bundle, +1). A folder that
// is not there or has no executable answers NULL, logged once per path.
struct PluginBundle {
    std::string path;        // the .bundle folder
    std::string executable;  // Contents/MacOS/<CFBundleExecutable>
    void* handle = nullptr;  // the runtime's dlopen handle once loaded
    bool load_failed = false;
};
std::recursive_mutex g_plugin_mtx;  // recursive: a plugin's initializers may ask CFBundle again while it loads
std::unordered_map<std::string, objc::ObjcObject*> g_plugin_by_path;
std::unordered_map<const void*, PluginBundle> g_plugins;  // bundle object -> state

objc::ObjcClass* plugin_bundle_class() {
    static objc::ObjcClass* const s_cls = [] {
        objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
        return objc::register_class("MLRPluginBundle", nsobj);
    }();
    return s_cls;
}
std::string plugin_executable_name(const std::string& bundle) {
    std::ifstream f(bundle + "/Contents/Info.plist");
    if (f) {
        std::stringstream ss;
        ss << f.rdbuf();
        const std::string text = ss.str();
        static const std::regex re(R"(<key>CFBundleExecutable</key>\s*<string>([^<]*)</string>)");
        std::smatch m;
        if (std::regex_search(text, m, re)) return m[1].str();
    }
    // No (XML) Info.plist: the executable is named after the bundle, as Xcode makes it.
    std::string name = bundle.substr(bundle.find_last_of('/') + 1);
    const size_t dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}
// The bundle's state, nullptr for anything that is not a plugin bundle (the main bundle among others).
PluginBundle* plugin_of(const void* bundle) {
    if (!bundle) return nullptr;
    auto it = g_plugins.find(bundle);
    return it == g_plugins.end() ? nullptr : &it->second;
}
bool plugin_load_locked(PluginBundle& p) {
    if (p.handle) return true;
    if (p.load_failed) return false;
    p.handle = darwin_dlopen(p.executable.c_str(), 0);
    p.load_failed = p.handle == nullptr;
    MLR_LOGI(kTag, "Plugin bundle %s: executable %s %s", p.path.c_str(), p.executable.c_str(),
             p.handle ? "loaded" : "did not load (see the dlopen line above)");
    return p.handle != nullptr;
}

void* ue4_cf_bundle_create(void*, void* url) {
    const std::string path = url ? cf_string_utf8(msg(url, "path")) : std::string();
    std::string dir = path;
    while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
    std::lock_guard lock(g_plugin_mtx);
    if (auto it = g_plugin_by_path.find(dir); it != g_plugin_by_path.end()) {
        if (it->second) objc::retain_object(it->second);
        return it->second;
    }
    objc::ObjcObject* obj = nullptr;
    struct stat st{};
    if (!dir.empty() && ::stat(dir.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
        const std::string exe = dir + "/Contents/MacOS/" + plugin_executable_name(dir);
        if (::access(exe.c_str(), F_OK) == 0) {
            obj = objc::alloc_object(plugin_bundle_class(), sizeof(objc::ObjcObject));
            PluginBundle& p = g_plugins[obj];
            p.path = dir;
            p.executable = exe;
            MLR_LOGI(kTag, "CFBundleCreate(%s) from %s: plugin bundle, executable %s", dir.c_str(),
                     caller_text(__builtin_return_address(0)).c_str(), exe.c_str());
        } else {
            MLR_LOGW(kTag, "CFBundleCreate(%s) from %s: folder without its executable %s (NULL)", dir.c_str(),
                     caller_text(__builtin_return_address(0)).c_str(), exe.c_str());
        }
    } else {
        MLR_LOGW(kTag, "CFBundleCreate(%s) from %s: no such bundle folder (NULL)", path.empty() ? "(null)" : path.c_str(),
                 caller_text(__builtin_return_address(0)).c_str());
    }
    g_plugin_by_path[dir] = obj;  // the cache keeps one reference; the caller gets its own
    if (obj) objc::retain_object(obj);
    return obj;
}
uint8_t cf_bundle_load_executable(void* bundle) {
    std::lock_guard lock(g_plugin_mtx);
    PluginBundle* p = plugin_of(bundle);
    if (!p) return bundle == main_bundle() ? 1 : 0;  // the main executable is loaded
    return plugin_load_locked(*p) ? 1 : 0;
}
uint8_t cf_bundle_is_executable_loaded(void* bundle) {
    std::lock_guard lock(g_plugin_mtx);
    PluginBundle* p = plugin_of(bundle);
    if (!p) return bundle == main_bundle() ? 1 : 0;
    return p->handle ? 1 : 0;
}
void* cf_bundle_lookup(void* bundle, void* name, const char* what) {
    const std::string n = name ? cf_string_utf8(name) : std::string();
    void* handle = nullptr;
    {
        std::lock_guard lock(g_plugin_mtx);
        if (PluginBundle* p = plugin_of(bundle)) {
            if (plugin_load_locked(*p)) handle = p->handle;
        }
    }
    if (handle && !n.empty()) return darwin_dlsym(handle, n.c_str());  // dlsym logs the result
    MLR_LOGW(kTag, "%s('%s') on bundle %p from %s: not a loaded plugin bundle (NULL)", what, n.c_str(), bundle,
             caller_text(__builtin_return_address(0)).c_str());
    return nullptr;
}
void* ue4_cf_bundle_get_function(void* bundle, void* name) {
    return cf_bundle_lookup(bundle, name, "CFBundleGetFunctionPointerForName");
}
void* cf_bundle_get_data(void* bundle, void* name) {
    return cf_bundle_lookup(bundle, name, "CFBundleGetDataPointerForName");
}
void* ue4_cf_url_copy_file_system_path(void* url, long) {
    if (!url) return nullptr;
    void* p = msg(url, "path");
    if (p) objc::retain_object(static_cast<objc::ObjcObject*>(p));
    return p;
}

void* g_locale = nullptr;
void* ue4_cf_locale_copy_current() {
    if (!g_locale) g_locale = make_opaque();
    objc::retain_object(static_cast<objc::ObjcObject*>(g_locale));
    return g_locale;
}
void* ue4_cf_locale_get_value(void*, void* key) {
    const std::string k = key ? cf_string_utf8(key) : "";
    static std::unordered_map<std::string, void*> s_cache;
    static std::mutex s_mtx;
    std::lock_guard lock(s_mtx);
    void*& v = s_cache[k];
    if (v) return v;
    // The phone's locale (darwin::system_locale, from the launcher's MACHLATOR_LOCALE).
    const darwin::SystemLocale& l = darwin::system_locale();
    if (k.find("LanguageCode") != std::string::npos) v = cf_make_string(l.language);
    else if (k.find("CountryCode") != std::string::npos) v = cf_make_string(l.country);
    else if (k.find("Identifier") != std::string::npos) v = cf_make_string(l.identifier);
    else if (k.find("DecimalSeparator") != std::string::npos) v = cf_make_string(l.decimal_separator);
    else if (k.find("GroupingSeparator") != std::string::npos) v = cf_make_string(l.grouping_separator);
    else if (k.find("CurrencyCode") != std::string::npos || k == "currency") v = cf_make_string(l.currency);
    else if (k.find("CurrencySymbol") != std::string::npos) v = cf_make_string(l.currency_symbol);
    // The phone's locale is language[-REGION] (no script part): NULL, as for "en_US" on a Mac.
    else if (k.find("ScriptCode") != std::string::npos) return nullptr;
    else if (k.find("UsesMetric") != std::string::npos || k == "kCFLocaleMeasurementSystemKey") {
        if (k == "kCFLocaleMeasurementSystemKey") {
            v = cf_make_string(l.metric ? "Metric" : "U.S.");
        } else {
            auto** b = static_cast<void**>(g_resolver->resolve("CoreFoundation", l.metric ? "_kCFBooleanTrue" : "_kCFBooleanFalse", true));
            v = b ? *b : nullptr;
        }
    } else {
        MLR_LOGW(kTag, "CFLocaleGetValue('%s'): not known here (NULL)", k.c_str());
        return nullptr;
    }
    return v;
}

struct CfUuidObj : objc::ObjcObject {
    uint8_t bytes[16];
};
void* ue4_cf_uuid_create(void*) {
    auto* u = static_cast<CfUuidObj*>(objc::alloc_object(g_cls_opaque, sizeof(CfUuidObj)));
    ue4_uuid_generate(u->bytes);
    return u;
}
struct CfUuidBytes {
    uint8_t b[16];
};
CfUuidBytes ue4_cf_uuid_get_bytes(void* uuid) {
    CfUuidBytes r{};
    if (uuid) std::memcpy(r.b, static_cast<CfUuidObj*>(uuid)->bytes, 16);
    return r;
}

// =====================================================================================================================
// Foundation / AppKit functions
// =====================================================================================================================
struct NSRectD {
    double x, y, w, h;
};
bool ue4_ns_contains_rect(NSRectD a, NSRectD b) {
    return b.w > 0 && b.h > 0 && a.x <= b.x && a.y <= b.y && a.x + a.w >= b.x + b.w && a.y + a.h >= b.y + b.h;
}
bool ue4_ns_equal_rects(NSRectD a, NSRectD b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }
NSRectD ue4_ns_intersection_rect(NSRectD a, NSRectD b) {
    const double x0 = std::max(a.x, b.x), y0 = std::max(a.y, b.y);
    const double x1 = std::min(a.x + a.w, b.x + b.w), y1 = std::min(a.y + a.h, b.y + b.h);
    if (x1 <= x0 || y1 <= y0) return NSRectD{0, 0, 0, 0};
    return NSRectD{x0, y0, x1 - x0, y1 - y0};
}
NSRectD ue4_ns_union_rect(NSRectD a, NSRectD b) {
    if (a.w <= 0 || a.h <= 0) return b;
    if (b.w <= 0 || b.h <= 0) return a;
    const double x0 = std::min(a.x, b.x), y0 = std::min(a.y, b.y);
    const double x1 = std::max(a.x + a.w, b.x + b.w), y1 = std::max(a.y + a.h, b.y + b.h);
    return NSRectD{x0, y0, x1 - x0, y1 - y0};
}
std::string home_dir() {
    const char* h = getenv("HOME");
    return h ? h : "/data/local/tmp";
}
void* ue4_ns_home_directory() { return cf_make_string(home_dir()); }
void* ue4_ns_user_name() { return cf_make_string("player"); }
void* ue4_ns_string_from_selector(objc::SEL sel) { return sel ? cf_make_string(sel) : nullptr; }
void (*g_uncaught_handler)(void*) = nullptr;
void ue4_ns_set_uncaught_exception_handler(void (*fn)(void*)) { g_uncaught_handler = fn; }
// NSSearchPathForDirectoriesInDomains(directory, domainMask, expandTilde): the user domain under HOME.
void* ue4_ns_search_path(uint64_t dir, uint64_t, bool) {
    const std::string home = home_dir();
    std::string path;
    switch (dir) {
        case 5: path = home + "/Library"; break;                          // NSLibraryDirectory
        case 9: path = home + "/Documents"; break;                        // NSDocumentDirectory
        case 12: path = home + "/Desktop"; break;                         // NSDesktopDirectory
        case 13: path = home + "/Library/Caches"; break;                  // NSCachesDirectory
        case 14: path = home + "/Library/Application Support"; break;     // NSApplicationSupportDirectory
        case 15: path = home + "/Downloads"; break;                       // NSDownloadsDirectory
        case 99: path = home + "/Library/Caches/TemporaryItems"; break;  // NSItemReplacementDirectory
        default:
            MLR_LOGW(kTag, "NSSearchPathForDirectoriesInDomains(%llu): not mapped, answers HOME",
                     static_cast<unsigned long long>(dir));
            path = home;
    }
    return make_array({cf_make_string(path)});
}
void ue4_ns_accessibility_noop(void*, void*) {}
void ue4_ns_accessibility_noop3(void*, void*, void*) {}
void* ue4_ns_accessibility_role_description(void*, void*) { return cf_make_string(""); }
long ue4_ns_run_informational_alert_panel(void* title, void* fmt, void*, void*, void*) {
    MLR_LOGW(kTag, "NSRunInformationalAlertPanel('%s': '%s') from %s: logged, answers the default button",
             title ? cf_string_utf8(title).c_str() : "", fmt ? cf_string_utf8(fmt).c_str() : "",
             caller_text(__builtin_return_address(0)).c_str());
    return 1;
}

// =====================================================================================================================
// CoreGraphics
// =====================================================================================================================
int ue4_cg_acquire_fade(float, uint32_t* token) {
    if (token) *token = 1;
    return 0;
}
int ue4_cg_ok1(uint32_t) { return 0; }
int ue4_cg_display_fade(uint32_t, float, float, float, float, float, float, int) { return 0; }
// CGColor: an object with its colour space name and components (red, green, blue, alpha for the RGB spaces), read
// back by CGColorGetComponents / GetNumberOfComponents / GetAlpha. Retain and release are CFRetain / CFRelease's.
struct CGColorObj {
    objc::ObjcObject base;
    const char* space;
    long count;
    double comps[5];
};
objc::ObjcClass* g_cls_cgcolor = nullptr;
struct CAFrameRateRangeF {
    float minimum, maximum, preferred;
};
void* make_cg_color(const char* space, const double* comps, long count) {
    auto* c = reinterpret_cast<CGColorObj*>(objc::alloc_object(g_cls_cgcolor, sizeof(CGColorObj)));
    c->space = space;
    c->count = std::clamp<long>(count, 0, 5);
    for (long i = 0; i < c->count; ++i) c->comps[i] = comps ? comps[i] : 0.0;
    return c;
}
bool is_cg_color(const void* c) {
    return c && g_cls_cgcolor && objc::object_class(c) == g_cls_cgcolor;
}
void* ue4_cg_color_create(void*, const double* comps) { return make_cg_color("kCGColorSpaceDeviceRGB", comps, 4); }
void* ue4_cg_color_space_rgb() { return make_opaque(); }
// Hiding the cursor nests on macOS: each CGDisplayHideCursor needs a CGDisplayShowCursor (the count: cursor_hide).
bool ue4_cg_cursor_is_visible() { return cursor_mode() != kCursorLocked && !cursor_hidden(); }
int ue4_cg_hide_cursor(uint32_t) {
    cursor_hide();
    return 0;
}
int ue4_cg_show_cursor(uint32_t) {
    cursor_unhide();
    return 0;
}
void* ue4_cg_display_mode_retain(void* mode) {
    objc::retain_object(static_cast<objc::ObjcObject*>(mode));
    return mode;
}
int ue4_cg_register_reconfig(void*, void*) { return 0; }
struct CGSizeD {
    double w, h;
};
CGSizeD ue4_cg_display_screen_size(uint32_t) { return CGSizeD{527.0, 296.0}; }  // a 24" panel, in millimetres
int ue4_cg_display_set_mode(uint32_t display, void*, void*) {
    MLR_LOGI(kTag, "CGDisplaySetDisplayMode(display %u): accepted, the Android screen keeps its mode", display);
    return 0;
}
void* ue4_cg_null1(void*) { return nullptr; }
void* ue4_cg_null2(void*, uint32_t) { return nullptr; }
void* ue4_cg_session_dict() { return make_empty_dict(); }

// =====================================================================================================================
// CoreVideo: CVDisplayLink (UE4's frame pacer), CVMetalTextureCache / CVPixelBuffer (movies: av_media, av_objects)
// =====================================================================================================================
struct CVTimeStampD {
    uint32_t version;
    int32_t video_time_scale;
    int64_t video_time;
    uint64_t host_time;
    double rate_scalar;
    int64_t video_refresh_period;
    uint8_t smpte[24];
    uint64_t flags;
    uint64_t reserved;
};
static_assert(sizeof(CVTimeStampD) == 80, "CVTimeStamp is 80 bytes");
using CVOutputCallback = int32_t (*)(void*, const CVTimeStampD*, const CVTimeStampD*, uint64_t, uint64_t*, void*);
struct DisplayLinkObj : objc::ObjcObject {
    std::atomic<CVOutputCallback> callback{nullptr};
    std::atomic<void*> context{nullptr};
    std::atomic<bool> running{false};
    std::atomic<uint32_t> run{0};  // which start the pacing thread belongs to
    uint32_t display = 1;
};
objc::ObjcClass* g_cls_display_link = nullptr;
double refresh_hz() {
    const float hz = get_display_config().refresh_hz;
    return hz >= 20.0f ? hz : 60.0;
}
// --- The panel's refreshes, for the link's ticks (vsync_pacer.hpp) ---
// The system's frame callbacks (the Choreographer of a thread with a looper of its own) carry the time of each
// refresh. They are asked for only while a display link runs: about 120 wake-ups a second on a thread that does
// nothing else. The times are CLOCK_MONOTONIC, the clock the link's thread sleeps by.
std::atomic<int64_t> g_panel_refresh_ns{0}, g_panel_period_ns{0};
std::atomic<int> g_links_running{0};
std::atomic<bool> g_free_display_link{false};  // set_free_display_link
int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}
}  // namespace
thread_local bool t_display_link_thread = false;
bool on_display_link_thread() { return t_display_link_thread; }
int64_t panel_refresh_period_ns() {
    const int64_t seen = g_panel_refresh_ns.load(std::memory_order_relaxed);
    if (seen <= 0 || monotonic_ns() - seen > vsync::kStaleNs) return 0;
    return g_panel_period_ns.load(std::memory_order_relaxed);
}
namespace {
#ifdef __ANDROID__
struct PanelWatch {
    vsync::PeriodEstimator estimate;
    AChoreographer* choreographer = nullptr;
    bool posted = false;
};
void panel_refresh_seen(int64_t frame_time_ns, void* data) {
    auto* w = static_cast<PanelWatch*>(data);
    w->posted = false;
    g_panel_period_ns.store(w->estimate.on_refresh(frame_time_ns), std::memory_order_relaxed);
    g_panel_refresh_ns.store(frame_time_ns, std::memory_order_relaxed);
    if (g_links_running.load(std::memory_order_relaxed) > 0) {
        AChoreographer_postFrameCallback64(w->choreographer, &panel_refresh_seen, w);
        w->posted = true;
    }
}
void start_panel_watch() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        std::thread([] {
            pthread_setname_np(pthread_self(), "mlr-panel-vsync");
            static PanelWatch w;  // outlives every callback
            ALooper* looper = ALooper_prepare(0);
            w.choreographer = AChoreographer_getInstance();
            if (!looper || !w.choreographer) {
                MLR_LOGW(kTag, "CVDisplayLink: no frame callbacks from the system (looper %p, choreographer %p): the "
                         "link keeps its own timer", static_cast<void*>(looper), static_cast<void*>(w.choreographer));
                return;
            }
            for (;;) {
                if (!w.posted && g_links_running.load(std::memory_order_relaxed) > 0) {
                    AChoreographer_postFrameCallback64(w.choreographer, &panel_refresh_seen, &w);
                    w.posted = true;
                }
                ALooper_pollOnce(250, nullptr, nullptr, nullptr);  // runs the callback; wakes to look for a new link
            }
        }).detach();
    });
}
#else
void start_panel_watch() {}
#endif

int32_t ue4_cv_display_link_create(void** out) {
    if (!out) return -6661;  // kCVReturnInvalidArgument
    *out = objc::make_object<DisplayLinkObj>(g_cls_display_link);
    return 0;
}
int32_t ue4_cv_display_link_set_callback(void* link, CVOutputCallback cb, void* ctx) {
    if (!link) return -6661;
    auto* l = static_cast<DisplayLinkObj*>(link);
    l->context.store(ctx);
    l->callback.store(cb);
    return 0;
}
int32_t ue4_cv_display_link_start(void* link) {
    if (!link) return -6661;
    auto* l = static_cast<DisplayLinkObj*>(link);
    if (l->running.exchange(true)) return 0;
    objc::retain_object(l);
    MLR_LOGI(kTag, "CVDisplayLinkStart(%p): callback %p at %.1f Hz", link, reinterpret_cast<void*>(l->callback.load()),
             refresh_hz());
    // A start right after a stop: the old thread may still sleep in its period and would go on next to the new one
    // (callbacks at twice the rate until 0.3.8).
    const uint32_t mine = l->run.fetch_add(1) + 1;
    std::thread([l, mine] {
        pthread_setname_np(pthread_self(), "CVDisplayLink");
        t_display_link_thread = true;
        g_links_running.fetch_add(1);
        if (!g_free_display_link.load(std::memory_order_relaxed)) start_panel_watch();
        int64_t last = 0, video_time = 0;
        int followed = -1;      // refreshes per tick at the last tick (0 = own timer), -1 before the first
        uint32_t changes = 0;
        // What the ticks did, every 10 s: a game that shows fewer frames than there were ticks had no frame ready
        // at some of them; a callback that runs past the next tick costs that tick (as on a Mac).
        int64_t win_start = monotonic_ns(), cb_sum = 0, cb_max = 0;
        uint32_t win_ticks = 0, win_long = 0, win_skipped = 0;
        while (l->running.load() && l->run.load() == mine) {
            const int64_t nominal = static_cast<int64_t>(1e9 / refresh_hz());
            // Each tick on a refresh of the panel when the system tells them (vsync_pacer.hpp); a timer of its own
            // otherwise, as it was until 0.3.68.
            vsync::Panel panel;
            if (!g_free_display_link.load(std::memory_order_relaxed)) {
                panel = {g_panel_refresh_ns.load(std::memory_order_relaxed), g_panel_period_ns.load(std::memory_order_relaxed)};
            }
            const vsync::Tick tick = vsync::next_tick(last, nominal, panel, monotonic_ns());
            if (tick.refreshes != followed) {
                followed = tick.refreshes;
                darwin::placement::set_frame_tick_ns(followed > 0 ? tick.period_ns : nominal);
                if (++changes <= 6 || changes % 64 == 0) {
                    if (followed > 0) {
                        MLR_LOGI(kTag, "CVDisplayLink: ticks follow the panel, one every %d refresh(es) of %.3f ms = %.3f ms "
                                 "(the game was told %.3f ms); change #%u", followed,
                                 static_cast<double>(panel.period_ns) / 1e6, static_cast<double>(tick.period_ns) / 1e6,
                                 static_cast<double>(nominal) / 1e6, changes);
                    } else {
                        MLR_LOGI(kTag, "CVDisplayLink: ticks come from its own timer, %.3f ms apart (%s); change #%u",
                                 static_cast<double>(nominal) / 1e6,
                                 g_free_display_link.load(std::memory_order_relaxed) ? "launcher Debug switch"
                                 : panel.period_ns <= 0 ? "no refresh of the panel seen yet"
                                 : "the panel's refreshes do not divide the game's period, or none was seen lately",
                                 changes);
                    }
                }
            }
            timespec until{};
            until.tv_sec = static_cast<time_t>(tick.at_ns / 1'000'000'000LL);
            until.tv_nsec = static_cast<long>(tick.at_ns % 1'000'000'000LL);
            while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, nullptr) == EINTR) {}
            if (last > 0 && tick.period_ns > 0 && tick.at_ns - last > tick.period_ns * 3 / 2) {
                win_skipped += static_cast<uint32_t>((tick.at_ns - last + tick.period_ns / 2) / tick.period_ns - 1);
            }
            last = tick.at_ns;
            if (!l->running.load() || l->run.load() != mine) break;
            CVOutputCallback cb = l->callback.load();
            if (!cb) continue;
            const int64_t period = tick.period_ns;
            video_time += period;
            CVTimeStampD t_now{}, t_out{};
            for (CVTimeStampD* t : {&t_now, &t_out}) {
                t->video_time_scale = 1000000000;
                t->video_refresh_period = period;
                t->rate_scalar = 1.0;
                t->flags = 0x1 | 0x2 | 0x8 | 0x10;  // video time, host time, rate scalar, refresh period valid
            }
            t_now.host_time = darwin_mach_absolute_time();
            t_now.video_time = video_time;
            t_out.host_time = t_now.host_time + static_cast<uint64_t>(period);
            t_out.video_time = video_time + period;
            uint64_t flags_out = 0;
            const int64_t cb_start = monotonic_ns();
            {
                objc::AutoreleasePoolScope pool;
                cb(l, &t_now, &t_out, 0, &flags_out, l->context.load());
            }
            const int64_t cb_end = monotonic_ns();
            ++win_ticks;
            cb_sum += cb_end - cb_start;
            cb_max = std::max(cb_max, cb_end - cb_start);
            if (cb_end > tick.at_ns + period) ++win_long;
            if (cb_end - win_start >= 10'000'000'000LL) {
                MLR_LOGI(kTag, "CVDisplayLink %.1fs: %u ticks %.3f ms apart (%s), the game's callback took avg %.2f max %.1f "
                         "ms; %u callbacks ran past the next tick, %u ticks were passed over",
                         static_cast<double>(cb_end - win_start) / 1e9, win_ticks, static_cast<double>(period) / 1e6,
                         followed > 0 ? "on the panel's refreshes" : "its own timer",
                         win_ticks ? static_cast<double>(cb_sum) / 1e6 / win_ticks : 0.0, static_cast<double>(cb_max) / 1e6,
                         win_long, win_skipped);
                win_start = cb_end;
                cb_sum = cb_max = 0;
                win_ticks = win_long = win_skipped = 0;
            }
        }
        g_links_running.fetch_sub(1);
        objc::release_object(l);
    }).detach();
    return 0;
}
int32_t ue4_cv_display_link_stop(void* link) {
    if (link) static_cast<DisplayLinkObj*>(link)->running.store(false);
    return 0;
}
double ue4_cv_display_link_period(void*) { return 1.0 / refresh_hz(); }
// CVDisplayLinkCreateWithCGDisplay: the one display (Unity's player, UnityPlayer.dylib +0x7ac800, then asks the
// nominal period for the screen's refresh rate).
int32_t cv_display_link_create_with_display(uint32_t display, void** out) {
    const int32_t r = ue4_cv_display_link_create(out);
    if (r == 0 && out && *out) static_cast<DisplayLinkObj*>(*out)->display = display;
    return r;
}
// CVTime {int64 timeValue; int32 timeScale; int32 flags}: one frame of the screen's rate, in 1/1000 s steps of the
// rate (60 Hz -> 1000 / 60000).
struct CVTime {
    int64_t time_value;
    int32_t time_scale;
    int32_t flags;
};
CVTime cv_display_link_nominal_period(void*) {
    return CVTime{1000, static_cast<int32_t>(std::lround(refresh_hz() * 1000.0)), 0};
}
uint32_t ue4_cv_display_link_get_display(void* link) { return link ? static_cast<DisplayLinkObj*>(link)->display : 0; }
int32_t ue4_cv_display_link_set_display(void* link, uint32_t d) {
    if (link) static_cast<DisplayLinkObj*>(link)->display = d;
    return 0;
}
void ue4_cv_release(void* obj) { objc::release_object(static_cast<objc::ObjcObject*>(obj)); }

// =====================================================================================================================
// IOKit: power management, registry (errors); HID is iokit_hid.cpp
// =====================================================================================================================
constexpr int32_t kIOReturnError = static_cast<int32_t>(0xE00002BC);
void* ue4_io_null1(void*) { return nullptr; }
void* ue4_io_null2(void*, void*) { return nullptr; }
int32_t ue4_iohid_accel(void*, void*, double* out) {
    if (out) *out = 0.0;
    return kIOReturnError;
}
int32_t ue4_iohid_set_accel(void*, void*, double) { return kIOReturnError; }
int32_t ue4_io_master_port(uint32_t, uint32_t* out) {
    if (out) *out = 0x0c03;
    return 0;
}
int32_t ue4_iopm_assertion_create(void* type, uint32_t, void* name, uint32_t* id) {
    static std::atomic<uint32_t> s_next{1};
    if (id) *id = s_next.fetch_add(1);
    MLR_LOGI(kTag, "IOPMAssertionCreateWithName(%s, '%s'): accepted", type ? cf_string_utf8(type).c_str() : "",
             name ? cf_string_utf8(name).c_str() : "");
    return 0;
}
// IOPMAssertionCreateWithDescription(type, name, details, reason, bundle path, double timeout, timeout action, &id):
// Rewired_OSX P/Invokes it (and IOPMAssertionRelease) to keep the screen saver off while a pad is used; missing, it was
// an EntryPointNotFoundException inside Rewired's Update (issue 29). The timeout comes in d0, the rest in x0-x6.
int32_t ue4_iopm_assertion_create_desc(void* type, void* name, void*, void*, void*, double, void*, uint32_t* id) {
    static std::atomic<uint32_t> s_next{0x10000};
    if (id) *id = s_next.fetch_add(1);
    static std::atomic<uint32_t> s_logs{0};
    if (s_logs.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "IOPMAssertionCreateWithDescription(%s, '%s'): accepted", type ? cf_string_utf8(type).c_str() : "",
                 name ? cf_string_utf8(name).c_str() : "");
    }
    return 0;
}
int32_t ue4_iopm_assertion_release(uint32_t) { return 0; }
void* ue4_iops_copy_info() { return make_empty_dict(); }
void* ue4_iops_copy_list(void*) { return make_array({}); }
void* ue4_iops_get_description(void*, void*) { return nullptr; }
// --- A two-entry IORegistry: the GPU of an Apple-silicon Mac --------------------------------------------------------
// FMacPlatformGPUManager (behind FMacPlatformMisc::GetGPUDescriptors) lists IOServiceMatching("AppleARMIODevice"),
// keeps the entry whose "device_type" data starts with "sgx", walks its IOService children for the one whose
// IOMatchCategory is "IOAccelerator" and reads CFBundleIdentifier, vendor-id, MetalPluginName, IOGLBundleName and
// model from it (disassembly of LiesofP 1.5.0 at 0x1019eb248 / 0x1019eb590). FMetalDynamicRHI indexes that array
// without a check, so an empty registry is a crash in its constructor. The values are those of an M1 Mac (the only
// GPU family the Mac build supports); the Vulkan device behind Metal is the phone's.
constexpr uint32_t kIoGpuEntry = 0x5001;   // AppleARMIODevice "sgx"
constexpr uint32_t kIoAccelEntry = 0x5002; // its IOAccelerator child (AGXAcceleratorG13G)
constexpr uint32_t kIoEn0Entry = 0x5003;   // the built-in network interface en0, when its address is set
constexpr uint64_t kIoAccelRegistryId = 0x100000a1cULL;
// --- en0: the Mac's network interface, for Mac App Store receipt validation ------------------------------------------
// Apple's receipt validation sample, which Resident Evil Village (App Store, jp.co.capcom.VillageUS) carries (disassembly
// at 0x10815fce8 / 0x10815fdf8): IOMainPort, IOBSDNameMatching(port, 0, "en0"), IOServiceGetMatchingServices, for each
// service IORegistryEntryCreateCFProperty(service, "IOBuiltin") must be a CFBoolean equal to the wanted value ("en0"
// built-in, then "en1" built-in, then "en0" any), then IORegistryEntrySearchCFProperty(service, "IOService",
// "IOMACAddress", NULL, recursive | parents) is the 6-byte GUID. SHA-1(GUID + opaque value + bundle id) must equal the
// receipt's hash, so only the address of the Mac the receipt was issued for passes: the player gives it in the launcher.
std::mutex g_mac_mtx;
uint8_t g_mac_address[6] = {};
bool g_mac_set = false;  // guarded by g_mac_mtx
void* (*g_cf_data_create)(void*, const uint8_t*, long) = nullptr;
const void* (*g_cf_dict_get_value)(const void*, const void*) = nullptr;
std::mutex g_io_mtx;
struct IoIterator {
    std::vector<uint32_t> items;
    size_t pos = 0;
};
std::unordered_map<uint32_t, IoIterator> g_io_iterators;  // guarded by g_io_mtx
uint32_t g_io_next_iterator = 0x6001;

uint32_t io_make_iterator(std::vector<uint32_t> items) {
    std::lock_guard<std::mutex> lock(g_io_mtx);
    const uint32_t h = g_io_next_iterator++;
    g_io_iterators[h] = IoIterator{std::move(items), 0};
    return h;
}
void* io_make_dict(const std::vector<std::pair<const char*, void*>>& entries) {
    if (!g_cf_dict_create) return nullptr;
    std::vector<void*> keys;
    std::vector<void*> vals;
    for (const auto& [k, v] : entries) {
        if (!v) continue;
        keys.push_back(cf_make_string(k));
        vals.push_back(v);
    }
    return g_cf_dict_create(nullptr, const_cast<const void**>(keys.data()), const_cast<const void**>(vals.data()),
                            static_cast<long>(keys.size()), nullptr, nullptr);
}
void* io_data(const void* bytes, size_t len) {
    return g_cf_data_create ? g_cf_data_create(nullptr, static_cast<const uint8_t*>(bytes), static_cast<long>(len))
                            : nullptr;
}
// The properties of one entry (a new dictionary per call: the caller owns and releases it).
void* io_entry_properties(uint32_t entry) {
    if (entry == kIoGpuEntry) {
        static const char kSgx[] = "sgx";
        return io_make_dict({{"device_type", io_data(kSgx, sizeof(kSgx))}, {"name", io_data("gpu", 4)}});
    }
    if (entry == kIoAccelEntry) {
        const uint32_t vendor = 0x106b;  // Apple
        return io_make_dict({{"IOMatchCategory", cf_make_string("IOAccelerator")},
                             {"IOClass", cf_make_string("AGXAcceleratorG13G")},
                             {"CFBundleIdentifier", cf_make_string("com.apple.AGXG13G")},
                             {"vendor-id", io_data(&vendor, sizeof(vendor))},
                             {"MetalPluginName", cf_make_string("AGXMetalG13G")},
                             {"model", cf_make_string("Apple M1")}});
    }
    if (entry == kIoEn0Entry) {
        uint8_t mac[6];
        {
            std::lock_guard<std::mutex> lock(g_mac_mtx);
            if (!g_mac_set) return nullptr;
            std::memcpy(mac, g_mac_address, sizeof(mac));
        }
        auto** yes = g_resolver ? static_cast<void**>(g_resolver->resolve("CoreFoundation", "_kCFBooleanTrue", true)) : nullptr;
        return io_make_dict({{"IOBSDName", cf_make_string("en0")},
                             {"IOBuiltin", yes ? *yes : nullptr},
                             {"IOMACAddress", io_data(mac, sizeof(mac))}});
    }
    if (entry == kHidPadService) return hid_service_properties();  // the virtual pad's IOHIDDevice (iokit_hid.cpp)
    return nullptr;
}
void* ue4_io_service_matching(const char* name) {
    return io_make_dict({{"IOProviderClass", cf_make_string(name ? name : "")}});
}
// IOBSDNameMatching(mainPort, options, bsdName): the matching dictionary { IOBSDName = name }, as IOKit's.
void* ue4_io_bsd_name_matching(uint32_t, uint32_t, const char* name) {
    return io_make_dict({{"IOBSDName", cf_make_string(name ? name : "")}});
}
int32_t ue4_io_service_get_matching_services(uint32_t, void* matching, uint32_t* it) {
    auto value_of = [&](const char* key) -> std::string {
        const void* v = (matching && g_cf_dict_get_value) ? g_cf_dict_get_value(matching, cf_make_string(key)) : nullptr;
        return v ? cf_string_utf8(v) : std::string();
    };
    const std::string name = value_of("IOProviderClass");
    const std::string bsd = value_of("IOBSDName");
    std::vector<uint32_t> items;
    if (name == "AppleARMIODevice") items.push_back(kIoGpuEntry);
    bool mac_set = false;
    {
        std::lock_guard<std::mutex> lock(g_mac_mtx);
        mac_set = g_mac_set;
    }
    if (bsd == "en0" && mac_set) items.push_back(kIoEn0Entry);
    if (!bsd.empty()) {
        MLR_LOGI(kTag, "IOServiceGetMatchingServices(IOBSDName '%s'): %zu entr%s%s", bsd.c_str(), items.size(),
                 items.size() == 1 ? "y" : "ies",
                 bsd != "en0" ? " (only en0 is known here)"
                 : mac_set    ? " (en0 with the Mac's address from the launcher)"
                              : " - no Mac network address is set in the launcher, so there is no en0: a Mac App Store "
                                "game cannot match its receipt and quits (exit 173)");
    } else {
        MLR_LOGI(kTag, "IOServiceGetMatchingServices(%s): %zu entr%s", name.c_str(), items.size(),
                 items.size() == 1 ? "y" : "ies");
    }
    if (it) *it = io_make_iterator(std::move(items));
    return 0;
}
uint32_t ue4_io_iterator_next(uint32_t it) {
    std::lock_guard<std::mutex> lock(g_io_mtx);
    auto found = g_io_iterators.find(it);
    if (found == g_io_iterators.end() || found->second.pos >= found->second.items.size()) return 0;
    return found->second.items[found->second.pos++];
}
int32_t ue4_io_object_release(uint32_t obj) {
    std::lock_guard<std::mutex> lock(g_io_mtx);
    g_io_iterators.erase(obj);
    return 0;
}
int32_t ue4_io_registry_create_properties(uint32_t entry, void** props, void*, uint32_t) {
    void* d = io_entry_properties(entry);
    if (props) *props = d;
    return d ? 0 : kIOReturnError;
}
int32_t ue4_io_registry_child_iterator(uint32_t entry, const char*, uint32_t* it) {
    std::vector<uint32_t> items;
    if (entry == kIoGpuEntry) items.push_back(kIoAccelEntry);
    if (it) *it = io_make_iterator(std::move(items));
    return 0;
}
void* ue4_io_registry_search_property(uint32_t entry, const char*, void* key, void*, uint32_t) {
    void* d = io_entry_properties(entry);
    if (!d) return nullptr;
    if (!key) {
        objc::release_object(static_cast<objc::ObjcObject*>(d));
        return nullptr;
    }
    void* v = g_cf_dict_get_value ? const_cast<void*>(g_cf_dict_get_value(d, key)) : nullptr;
    if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));  // a Copy-rule result
    objc::release_object(static_cast<objc::ObjcObject*>(d));
    if (entry == kIoEn0Entry) {
        MLR_LOGI(kTag, "IORegistryEntrySearchCFProperty(en0, '%s'): %s", cf_string_utf8(key).c_str(),
                 v ? "found (the Mac's address from the launcher)" : "not found (NULL)");
    }
    return v;
}
// IORegistryEntryCreateCFProperty(entry, key, allocator, options): the entry's own property (no parent search), a
// Copy-rule result; NULL for a property the entry does not have, as IOKit.
void* ue4_io_registry_create_property(uint32_t entry, void* key, void*, uint32_t) {
    void* d = io_entry_properties(entry);
    if (!d) return nullptr;
    if (!key) {
        objc::release_object(static_cast<objc::ObjcObject*>(d));
        return nullptr;
    }
    void* v = g_cf_dict_get_value ? const_cast<void*>(g_cf_dict_get_value(d, key)) : nullptr;
    if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));
    objc::release_object(static_cast<objc::ObjcObject*>(d));
    return v;
}
int32_t ue4_io_registry_entry_id(uint32_t entry, uint64_t* id) {
    const bool known = entry == kIoGpuEntry || entry == kIoAccelEntry || entry == kIoEn0Entry || entry == kHidPadService;
    if (id) {
        *id = !known                    ? 0
              : entry == kIoAccelEntry  ? kIoAccelRegistryId
              : entry == kIoEn0Entry    ? kIoAccelRegistryId + 0x100
              : entry == kHidPadService ? kIoAccelRegistryId + 0x200
                                        : kIoAccelRegistryId - 1;
    }
    return known ? 0 : kIOReturnError;
}
// The registry's entries are fixed (never freed): retaining one has nothing to count (kIOReturnSuccess, as IOKit for a
// valid object). Rewired retains the virtual pad's service (IOHIDDeviceGetService) and drops the device without it.
int32_t io_object_retain(uint32_t) { return 0; }
const char* io_entry_class(uint32_t entry) {
    switch (entry) {
        case kIoGpuEntry: return "AppleARMIODevice";
        case kIoAccelEntry: return "AGXAcceleratorG13G";
        case kIoEn0Entry: return "IOEthernetInterface";
        case kHidPadService: return "IOHIDDevice";
        default: return nullptr;
    }
}
int32_t io_object_get_class(uint32_t obj, char* name) {
    const char* c = io_entry_class(obj);
    if (!name) return kIOReturnError;
    std::snprintf(name, 128, "%s", c ? c : "");
    return c ? 0 : kIOReturnError;
}
bool io_object_conforms_to(uint32_t obj, const char* cls) {
    const char* c = io_entry_class(obj);
    if (!c || !cls) return false;
    if (std::strcmp(c, cls) == 0) return true;
    return obj == kHidPadService && (std::strcmp(cls, "IOService") == 0 || std::strcmp(cls, "IORegistryEntry") == 0);
}
bool io_object_is_equal_to(uint32_t a, uint32_t b) { return a == b; }
int32_t io_registry_entry_get_name(uint32_t entry, char* name) {
    const char* n = entry == kHidPadService ? "Controller" : io_entry_class(entry);
    if (!name || !n) return kIOReturnError;
    std::snprintf(name, 128, "%s", n);
    return 0;
}
// IORegistryEntryGetPath(entry, plane, char path[512]): "<plane>:/<name>" for the entries this registry has (no parents
// are modelled, so the path is one step long); code that tells devices apart by their registry path gets a stable,
// distinct text for each. Missing until 0.3.60.
int32_t io_registry_entry_get_path(uint32_t entry, const char* plane, char* path) {
    char name[128];
    if (!path || io_registry_entry_get_name(entry, name) != 0) return kIOReturnError;
    uint64_t id = 0;
    ue4_io_registry_entry_id(entry, &id);
    std::snprintf(path, 512, "%s:/%s@%llx", plane && *plane ? plane : "IOService", name, static_cast<unsigned long long>(id));
    return 0;
}
// No parents are modelled (the pad has no USB device entry above it): kIOReturnNoDevice, parent MACH_PORT_NULL.
int32_t io_registry_entry_get_parent(uint32_t entry, const char*, uint32_t* parent) {
    if (parent) *parent = 0;
    if (entry == kHidPadService) UE4_ONCE("IORegistryEntryGetParentEntry", "the virtual pad has no parent entry (kIOReturnNoDevice)");
    return static_cast<int32_t>(0xE00002C0);
}
int32_t ue4_io_service_open(uint32_t, uint32_t, uint32_t, uint32_t* connect) {
    if (connect) *connect = 0;
    UE4_ONCE("IOServiceOpen", "no IOKit services here (kIOReturnError)");
    return kIOReturnError;
}

// =====================================================================================================================
// Carbon / CoreServices: keyboard layout
// =====================================================================================================================
// One input source: the U.S. keyboard layout ('uchr' data from carbon_keylayout.cpp). The Copy functions return it
// retained (the caller releases it); its properties follow the Get rule and live as long as the source.
void* g_tis_source = nullptr;
void* g_tis_layout_data = nullptr;
void* tis_source() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_tis_source = make_opaque();
        const auto& uchr = us_keyboard_uchr();
        g_tis_layout_data = g_cf_data_create ? g_cf_data_create(nullptr, uchr.data(), static_cast<long>(uchr.size())) : nullptr;
        MLR_LOGI(kTag, "Keyboard input source: U.S. layout, 'uchr' data %zu bytes", uchr.size());
    });
    return g_tis_source;
}
void* ue4_tis_copy_current_layout() {
    void* s = tis_source();
    objc::retain_object(static_cast<objc::ObjcObject*>(s));
    return s;
}
void* ue4_tis_get_property(void* source, void* key) {
    if (!source) return nullptr;
    tis_source();
    const std::string k = key ? cf_string_utf8(key) : "";
    static std::mutex s_mtx;
    static std::unordered_map<std::string, void*> s_values;
    if (k == "TISPropertyUnicodeKeyLayoutData") return g_tis_layout_data;
    std::lock_guard lock(s_mtx);
    void*& v = s_values[k];
    if (v) return v;
    if (k == "TISPropertyInputSourceID") v = cf_make_string("com.apple.keylayout.US");
    else if (k == "TISPropertyLocalizedName") v = cf_make_string("U.S.");
    else if (k == "TISPropertyInputSourceType") v = cf_make_string("TISTypeKeyboardLayout");
    else if (k == "TISPropertyInputSourceCategory") v = cf_make_string("TISCategoryKeyboardInputSource");
    else if (k == "TISPropertyInputSourceLanguages") v = make_array({cf_make_string("en")});
    else MLR_LOGW(kTag, "TISGetInputSourceProperty('%s'): not a property of this input source (NULL)", k.c_str());
    return v;
}
uint8_t ue4_lm_get_kbd_type() { return 40; }  // gestaltUSBAndyANSIKbd: an ANSI keyboard
int32_t ue4_uc_key_translate(const void* layout, uint16_t code, uint16_t action, uint32_t mods, uint32_t kbd_type,
                             uint32_t options, uint32_t* dead_key_state, unsigned long max_len,
                             unsigned long* actual_length, uint16_t* chars) {
    const int32_t r =
        uc_key_translate(layout, code, action, mods, kbd_type, options, dead_key_state, max_len, actual_length, chars);
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true, std::memory_order_relaxed)) {
        // Which keyboard path a game uses: UE builds its key-to-character map with this at start.
        MLR_LOGI("MLR_INPUT", "Input path: UCKeyTranslate (first call: key %u action %u mods 0x%x -> status %d, %lu "
                 "UTF-16 unit(s), first 0x%x)", code, action, mods, r, actual_length ? *actual_length : 0ul,
                 (chars && actual_length && *actual_length) ? chars[0] : 0u);
    }
    return r;
}

// =====================================================================================================================
// CoreMedia / MediaToolbox / Security / AudioToolbox / CoreAudio
// =====================================================================================================================
struct CMTimeD {
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    int64_t epoch;
};
static_assert(sizeof(CMTimeD) == 24);
CMTimeD ue4_cm_time_make_with_seconds(double seconds, int32_t timescale) {
    CMTimeD t{};
    if (timescale <= 0) timescale = 600;
    if (!std::isfinite(seconds)) {
        t.flags = std::isnan(seconds) ? 0 : (seconds > 0 ? 0x5 : 0x9);  // invalid, +inf, -inf
        return t;
    }
    t.value = static_cast<int64_t>(std::llround(seconds * timescale));
    t.timescale = timescale;
    t.flags = 1;  // kCMTimeFlags_Valid
    return t;
}
double ue4_cm_time_get_seconds(CMTimeD t) {
    if (!(t.flags & 1)) return NAN;
    if (t.flags & 0x4) return INFINITY;
    if (t.flags & 0x8) return -INFINITY;
    return t.timescale ? static_cast<double>(t.value) / t.timescale : 0.0;
}
void* ue4_cm_null1(void*) { return nullptr; }
constexpr int32_t kErrSecCSUnimplemented = -67072;

// --- Code signatures: SecStaticCode / SecCode / SecRequirement (code_signature.hpp) --------------------------------
// The question a program asks of a file it downloaded (Path of Exile's updater of its new version): signed by whoever
// signed me, and whole? The signature is read and checked here; there is no trust store and no system service, so a
// requirement is only ever "the same signer as this code" (SecCodeCopyDesignatedRequirement of a code).
constexpr int32_t kErrSecCSStaticCodeNotFound = -67068, kErrSecCSUnsigned = -67062, kErrSecCSSignatureFailed = -67061,
                  kErrSecCSObjectRequired = -67069, kErrSecCSReqFailed = -67050;
constexpr uint32_t kSecCSDoNotValidateExecutable = 1u << 1, kSecCSDoNotValidateResources = 1u << 2;
struct SecCodeObj : objc::ObjcObject {
    bool requirement = false;  // a SecRequirementRef: `code` is the signer it asks for
    bool read = false;         // `code` holds a signature
    bool own = false;          // the running game's own program or bundle (SecCodeCopySelf, or its path)
    std::string why;           // what reading it said, when it did not
    codesign::Code code;
};
// The game's bundle, as a path to compare with: no trailing '/'.
bool sec_is_own_bundle(std::string path) {
    std::string own = app_bundle_dir();
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    while (own.size() > 1 && own.back() == '/') own.pop_back();
    return !own.empty() && path == own;
}
objc::ObjcClass* sec_code_class() {
    static objc::ObjcClass* const s_cls = objc::register_class("MLRSecCode", objc::lookup_class("NSObject"), sizeof(SecCodeObj));
    return s_cls;
}
bool sec_is_code(const void* o) { return o && objc::object_class(o) == sec_code_class(); }
// The executable of "<bundle>/Contents" ("" when it is no bundle's).
std::string sec_bundle_program(const std::string& contents) {
    struct stat st{};
    if (::stat(contents.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return {};
    const std::string macos = contents + "/MacOS/";
    const std::string named = macos + plugin_executable_name(contents.substr(0, contents.size() - std::strlen("/Contents")));
    if (::stat(named.c_str(), &st) == 0 && S_ISREG(st.st_mode)) return named;
    std::string only;  // a binary Info.plist: the only program in Contents/MacOS
    if (DIR* d = ::opendir(macos.c_str())) {
        int count = 0;
        while (dirent* e = ::readdir(d)) {
            if (e->d_name[0] == '.') continue;
            only = macos + e->d_name;
            ++count;
        }
        ::closedir(d);
        if (count != 1) only.clear();
    }
    return only;
}
SecCodeObj* sec_new_code(const std::string& host_path) {
    auto* c = objc::make_object<SecCodeObj>(sec_code_class());
    c->read = codesign::read_code(host_path, &sec_bundle_program, &c->code, &c->why);
    MLR_LOGI(kTag, "Code signature of '%s': %s", host_path.c_str(),
             c->read ? (c->code.cms.empty() ? "ad hoc" : ("signed, " + c->code.identifier() + " (team " + c->code.team() + ")").c_str())
                     : c->why.c_str());
    return c;
}
int32_t sec_static_code_create(void* url, uint32_t, void** out) {
    if (out) *out = nullptr;
    if (!url || !out) return kErrSecCSObjectRequired;
    const std::string path = darwin::remap_darwin_path(cf_string_utf8(msg(url, "path")).c_str());
    struct stat st{};
    if (path.empty() || ::stat(path.c_str(), &st) != 0) {
        MLR_LOGW(kTag, "SecStaticCodeCreateWithPath('%s'): not there", path.c_str());
        return kErrSecCSStaticCodeNotFound;
    }
    SecCodeObj* c = sec_new_code(path);
    c->own = sec_is_own_bundle(path);
    *out = c;
    return 0;
}
int32_t sec_code_copy_self(uint32_t, void** out) {
    if (!out) return kErrSecCSObjectRequired;
    const std::string& bundle = app_bundle_dir();
    SecCodeObj* c = sec_new_code(bundle);
    c->own = true;
    *out = c;
    return 0;
}
int32_t sec_copy_requirement(void* code, uint32_t, void** out) {
    if (out) *out = nullptr;
    if (!sec_is_code(code) || !out) return kErrSecCSObjectRequired;
    const auto* c = static_cast<const SecCodeObj*>(code);
    if (!c->read) return kErrSecCSUnsigned;
    auto* r = objc::make_object<SecCodeObj>(sec_code_class());
    r->requirement = true;
    r->read = true;
    r->code = c->code;
    *out = r;
    return 0;
}
// What is read again besides the signature: as the flags ask, except for the running game's own program or bundle,
// whose files were read to run it. That check is the signature alone: a UE game checks its own bundle at the start
// (RoboCop: Rogue City, SecStaticCodeCreateWithPath of it, then SecStaticCodeCheckValidity), and its bundle seals the
// paks: 0.4.0 and 0.4.1 hashed tens of GB there and the game stood without a first frame for minutes.
int32_t sec_check(const char* fn, void* code, uint32_t flags, void* requirement) {
    if (!sec_is_code(code)) return kErrSecCSObjectRequired;
    const auto* c = static_cast<const SecCodeObj*>(code);
    if (!c->read) {
        MLR_LOGW(kTag, "%s('%s'): %s", fn, c->code.path.c_str(), c->why.c_str());
        return c->why.find("not signed") != std::string::npos || c->why.find("no signature") != std::string::npos ? kErrSecCSUnsigned
                                                                                                            : kErrSecCSSignatureFailed;
    }
    const auto* req = sec_is_code(requirement) ? static_cast<const SecCodeObj*>(requirement) : nullptr;
    if (requirement && !req) {
        MLR_LOGW(kTag, "%s('%s'): a requirement not made here is not understood", fn, c->code.path.c_str());
        return kErrSecCSReqFailed;
    }
    const codesign::Code& signer = req ? req->code : c->code;
    if (signer.cms.empty() || c->code.cms.empty()) {
        MLR_LOGW(kTag, "%s('%s'): an ad hoc signature names no signer to compare", fn, c->code.path.c_str());
        return kErrSecCSReqFailed;
    }
    codesign::Checks checks;
    checks.executable = !c->own && !(flags & kSecCSDoNotValidateExecutable);
    checks.resources = !c->own && !(flags & kSecCSDoNotValidateResources);
    const char* what = c->own ? ", the running game's own: signature only"
                       : checks.executable && checks.resources ? ""
                       : checks.executable ? ", program only"
                       : checks.resources ? ", sealed files only" : ", signature only";
    std::string why;
    const auto t0 = std::chrono::steady_clock::now();
    const bool ok = codesign::verify(c->code, signer, &why, checks);
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    if (ok) {
        MLR_LOGI(kTag, "%s('%s', flags 0x%x%s): valid, signed like '%s' (%lld ms)", fn, c->code.path.c_str(), flags, what,
                 signer.path.c_str(), ms);
        return 0;
    }
    MLR_LOGW(kTag, "%s('%s', flags 0x%x%s): not valid: %s (%lld ms)", fn, c->code.path.c_str(), flags, what, why.c_str(), ms);
    return kErrSecCSSignatureFailed;
}
int32_t sec_static_check(void* code, uint32_t flags, void* requirement) {
    return sec_check("SecStaticCodeCheckValidity", code, flags, requirement);
}
int32_t sec_static_check_with_errors(void* code, uint32_t flags, void* requirement, void** errors) {
    if (errors) *errors = nullptr;
    return sec_check("SecStaticCodeCheckValidityWithErrors", code, flags, requirement);
}
int32_t sec_code_check(void* code, uint32_t flags, void* requirement) {
    return sec_check("SecCodeCheckValidity", code, flags, requirement);
}
int32_t sec_code_check_with_errors(void* code, uint32_t flags, void* requirement, void** errors) {
    if (errors) *errors = nullptr;
    return sec_check("SecCodeCheckValidityWithErrors", code, flags, requirement);
}
// A requirement written as text is not understood here; what the game asked for goes to the log (the first four).
int32_t sec_requirement_create(void* text, uint32_t, void** out) {
    if (out) *out = nullptr;
    static std::atomic<int> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGW(kTag, "SecRequirementCreateWithString('%s'): a requirement written as text is not understood here "
                 "(errSecCSUnimplemented)", text ? cf_string_utf8(text).c_str() : "");
    }
    return kErrSecCSUnimplemented;
}
void* ue4_sec_null1(void*) { return nullptr; }
void* ue4_sec_null2(void*, void** error) {
    if (error) *error = nullptr;
    return nullptr;
}
void* ue4_sec_policy_basic() { return make_opaque(); }
int32_t ue4_sec_trust_create(void*, void*, void** out) {
    if (out) *out = nullptr;
    return -25300;  // errSecItemNotFound
}
bool ue4_sec_trust_evaluate(void*, void** error) {
    if (error) *error = nullptr;
    return false;
}

constexpr int32_t kAudioUnspecifiedError = 0x77686174;  // 'what'
int32_t ue4_au_ok1(void*) { return 0; }
int32_t ue4_au_ok2(void*, int32_t) { return 0; }
int32_t ue4_au_ok3(void*, int32_t, uint32_t) { return 0; }
int32_t ue4_au_graph_update(void*, int32_t* out) {
    if (out) *out = 0;
    return 0;
}
void* ue4_audio_component_register(const void*, void*, uint32_t, void*) { return nullptr; }
int32_t ue4_audio_converter_new(const void*, const void*, void** out) {
    if (out) *out = nullptr;
    UE4_ONCE("AudioConverterNew", "not supported ('fmt?')");
    return 0x666d743f;  // 'fmt?'
}
int32_t ue4_audio_converter_fill(void*, void*, void*, uint32_t*, void*, void*) { return 0x666d743f; }
int32_t ue4_audio_unit_render(void*, uint32_t*, const void*, uint32_t, uint32_t, void*) { return -10867; }
int32_t ue4_audio_device_create_ioproc(uint32_t, void*, void*, void** out) {
    if (out) *out = nullptr;
    UE4_ONCE("AudioDeviceCreateIOProcID", "not supported (audio goes through the AudioUnit path)");
    return kAudioUnspecifiedError;
}
int32_t ue4_audio_device_ok2(uint32_t, void*) { return 0; }
bool ue4_audio_object_has_property(uint32_t, const void*) { return false; }
int32_t ue4_audio_object_listener(uint32_t, const void*, void*, void*) { return 0; }

// =====================================================================================================================
// Steam API (libsteam_api.dylib is never mapped): no Steam client, the game runs offline
// =====================================================================================================================
bool g_steam_drm_free = false;

bool ue4_steam_restart_app(uint32_t appid) {
    MLR_LOGI(kTag, "SteamAPI_RestartAppIfNecessary(%u) -> false (no Steam client here)", appid);
    return false;
}
bool ue4_steam_init() {
    if (g_steam_drm_free) {
        MLR_LOGI(kTag, "SteamAPI_Init -> true (Steam DRM-free: the game believes Steam is here)");
        return true;
    }
    MLR_LOGI(kTag, "SteamAPI_Init -> false: Steam is not available, the game runs without it");
    return false;
}
// The flat init of Steamworks 1.58+ (Steamworks.NET 2024+ calls only this one; Songs of Conquest 1.12.21 log 203752):
// ESteamAPIInitResult SteamInternal_SteamAPI_Init(const char* interface_versions, SteamErrMsg* out_err /* char[1024] */).
// The same answer as SteamAPI_Init above: k_ESteamAPIInitResult_NoSteamClient (2) with its message -- a failure, nothing
// is faked; without the export the game got EntryPointNotFoundException and its start stopped there.
int32_t ue4_steam_internal_init(const char*, char* out_err) {
    if (g_steam_drm_free) {
        MLR_LOGI(kTag, "SteamInternal_SteamAPI_Init -> OK (Steam DRM-free: the game believes Steam is here)");
        if (out_err) out_err[0] = '\0';
        return 0;
    }
    MLR_LOGI(kTag, "SteamInternal_SteamAPI_Init -> NoSteamClient: Steam is not available, the game runs without it");
    if (out_err) std::snprintf(out_err, 1024, "%s", "Steam client is not running");
    return 2;
}
// The questions Steamworks.NET asks before (or instead of) init, answered as a Mac without a running Steam client
// answers them. Saleblazers (Unity IL2CPP, 0.2.22): BaseGameInstance.SetupOnlineSubsystems calls
// SteamAPI_IsSteamRunning first; without the export it got EntryPointNotFoundException (earlier SteamAPI_GetHSteamPipe)
// and NullReferenceExceptions after it.
bool ue4_steam_is_running() {
    static std::atomic<bool> s_logged{false};
    if (g_steam_drm_free) {
        if (!s_logged.exchange(true)) MLR_LOGI(kTag, "SteamAPI_IsSteamRunning -> true (Steam DRM-free)");
        return true;
    }
    if (!s_logged.exchange(true)) MLR_LOGI(kTag, "SteamAPI_IsSteamRunning -> false (offline: no Steam client here)");
    return false;
}
// ESteamAPIInitResult SteamAPI_InitFlat(SteamErrMsg* out_err): the same failure as SteamInternal_SteamAPI_Init.
int32_t ue4_steam_init_flat(char* out_err) {
    if (g_steam_drm_free) {
        MLR_LOGI(kTag, "SteamAPI_InitFlat -> OK (Steam DRM-free: the game believes Steam is here)");
        if (out_err) out_err[0] = '\0';
        return 0;
    }
    MLR_LOGI(kTag, "SteamAPI_InitFlat -> NoSteamClient: Steam is not available, the game runs without it");
    if (out_err) std::snprintf(out_err, 1024, "%s", "Steam client is not running");
    return 2;
}
bool ue4_steam_false() { return false; }
void ue4_steam_void_pipe(int32_t) {}
// SteamAPI_ManualDispatch_GetNextCallback(HSteamPipe, CallbackMsg_t*): no pipe, so never a callback.
bool ue4_steam_no_callback(int32_t, void*) { return false; }
// SteamAPI_ManualDispatch_GetAPICallResult(pipe, call, out, size, expected, failed*): no call ever completes.
bool ue4_steam_no_call_result(int32_t, uint64_t, void*, int32_t, int32_t, bool* failed) {
    if (failed) *failed = true;
    return false;
}
void ue4_steam_void_ptr_u64(void*, uint64_t) {}
void* ue4_steam_null0() { return nullptr; }
uint64_t ue4_steam_zero64() { return 0; }
void ue4_steam_void() {}
void ue4_steam_void2(void*, int) {}
void ue4_steam_void1(void*) {}
int32_t ue4_steam_zero() { return 0; }
bool ue4_steam_false4(uint32_t, uint16_t, uint16_t, int) { return false; }
void* ue4_steam_null2(int32_t, const char*) { return nullptr; }
void* ue4_steam_null1(const char*) { return nullptr; }
// DRM-free: Steamworks.NET checks GetHSteamPipe/SteamClient after SteamAPI_Init and considers
// init failed when they return 0/null.  Return non-zero handles and a non-null sentinel so the
// managed wrapper sets s_bInitialized = true and the game proceeds past the Steam check screen.
static uint8_t g_steam_drm_sentinel[64] = {};
int32_t ue4_steam_drm_handle() { return g_steam_drm_free ? 1 : 0; }
void* ue4_steam_drm_iface() { return g_steam_drm_free ? (void*)g_steam_drm_sentinel : nullptr; }
void* ue4_steam_drm_iface1(const char*) { return g_steam_drm_free ? (void*)g_steam_drm_sentinel : nullptr; }
void* ue4_steam_drm_iface2(int32_t, const char*) { return g_steam_drm_free ? (void*)g_steam_drm_sentinel : nullptr; }
// Steamworks.NET's CSteamAPIContext.Init() asks the ISteamClient for every interface through the flat accessor
// SteamAPI_ISteamClient_GetISteam<Iface>(ISteamClient*, HSteamUser, HSteamPipe, version) (a few take only the pipe --
// the unread integer is harmless on arm64). Hand each the sentinel so Init() stores non-null interface pointers and
// returns true; without them the managed P/Invoke threw EntryPointNotFoundException and SteamManager.Awake() failed.
void* ue4_steam_drm_client_iface(void*, int32_t, int32_t, const char*) {
    return g_steam_drm_free ? (void*)g_steam_drm_sentinel : nullptr;
}
// GetAuthSessionTicket(self, pTicket, cbMaxTicket, pcbTicket, ...): offline, no ticket -> zero the out length and
// return k_HAuthTicketInvalid (0), so the caller gets an empty, invalid ticket instead of reading uninitialized memory.
uint32_t ue4_steam_drm_auth_ticket(void*, void*, int32_t, uint32_t* pcb) {
    if (pcb) *pcb = 0;
    return 0;
}
// Flat-API stubs for the functions Steamworks.NET P/Invokes after a successful init.
bool ue4_steam_drm_true_v(void*) { return g_steam_drm_free; }
uint64_t ue4_steam_drm_steamid(void*) { return g_steam_drm_free ? 76561198000000001ULL : 0; }
const char* ue4_steam_drm_name(void*) { return "Player"; }
const char* ue4_steam_drm_lang(void*) { return "english"; }
bool ue4_steam_drm_false_v(void*) { return false; }
void ue4_steam_drm_void_v(void*) {}
bool ue4_steam_drm_set_rich(void*, const char*, const char*) { return g_steam_drm_free; }
int ue4_steam_drm_zero_v(void*) { return 0; }
int ue4_steam_drm_zero_vi(void*, int) { return 0; }
// SteamInternal_ContextInit: { void (*init)(void* ctx); uintptr_t counter; ctx }: the init runs once (it asks for the
// interfaces, which are all NULL here) and the context address is returned.
void* ue4_steam_context_init(void* data) {
    if (!data) return nullptr;
    auto* words = static_cast<uintptr_t*>(data);
    if (words[1] != 1) {
        words[1] = 1;
        if (words[0]) reinterpret_cast<void (*)(void*)>(words[0])(&words[2]);
    }
    return &words[2];
}

// UE4 keeps the text of a fatal error in GErrorHist (TCHAR = UTF-32 on Mac) and only NSLogs "Spinning after fatal
// error.." once a second after it (Shipping writes no log file). Logged once, from the game's exported globals.
// The globals are private (N_PEXT) in the shipped binary, so they are found by their address in the LiesofP 1.5.0
// symbol table (nlist: _GErrorHist 0x10638b5e0, _GErrorExceptionDescription 0x1063b4190) plus the image slide.
std::string read_tchar_global(const char* symbol, uint64_t vmaddr_1_5_0, size_t max_chars) {
    if (!g_dyld) return {};
    loader::LoadedImage* img = g_dyld->find_loaded(app_executable_name());
    if (!img) return {};
    const auto* p = static_cast<const uint32_t*>(g_dyld->lookup_symbol(img, symbol));
    if (!p) {
        const uintptr_t a = static_cast<uintptr_t>(vmaddr_1_5_0 + img->slide);
        if (a < img->span_start || a + max_chars * 4 > img->span_start + img->span_size) {
            return "<" + std::string(symbol) + " outside the image>";
        }
        p = reinterpret_cast<const uint32_t*>(a);
    }
    std::string out;
    // First bytes in hex, so the character width is visible in the log whatever it is.
    char hex[3 * 16 + 1] = {};
    const auto* raw = reinterpret_cast<const uint8_t*>(p);
    for (int i = 0; i < 16; ++i) snprintf(hex + i * 3, 4, "%02x ", raw[i]);
    MLR_LOGI(kTag, "%s at %p starts with: %s", symbol, static_cast<const void*>(p), hex);
    // Two ASCII characters in the first 32-bit word mean 2-byte TCHARs (UTF-16).
    const bool utf16 = (p[0] >> 16) != 0 && (p[0] >> 16) < 0x80 && (p[0] & 0xFFFF) < 0x80;
    const auto* p16 = reinterpret_cast<const uint16_t*>(p);
    for (size_t i = 0; i < max_chars && (utf16 ? p16[i] : p[i]); ++i) {
        const uint32_t c = utf16 ? p16[i] : p[i];
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += '?';
        }
    }
    return out;
}
void ue4_nslog_observer(const std::string& text) {
    static std::atomic<bool> s_reported{false};
    if (text.find("fatal error") == std::string::npos || s_reported.exchange(true)) return;
    const std::string hist = read_tchar_global("_GErrorHist", 0x10638b5e0ULL, 16384);
    const std::string desc = read_tchar_global("_GErrorExceptionDescription", 0x1063b4190ULL, 4096);
    MLR_LOGE(kTag, "UE4 fatal error. GErrorExceptionDescription: %s", desc.empty() ? "(empty)" : desc.c_str());
    // Line by line: the history holds the message and the call stack UE4 walked.
    size_t pos = 0;
    int lines = 0;
    while (pos < hist.size() && lines < 80) {
        size_t nl = hist.find('\n', pos);
        if (nl == std::string::npos) nl = hist.size();
        std::string line = hist.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty()) {
            MLR_LOGE(kTag, "UE4 GErrorHist: %s", line.c_str());
            ++lines;
        }
        pos = nl + 1;
    }
    if (hist.empty()) MLR_LOGE(kTag, "UE4 GErrorHist: (empty)");
    flush_log();
}

// --- AppKit pieces UE4's Mac application layer asks for (selectors from the device logs) ----------------------------
// NSBitmapImageRep and NSImage live in the core extras (frameworks_appkit_extra.inl): FMacCursor::CreateCursorFromRGBABuffer
// makes a rep with initWithBitmapDataPlanes:NULL ..., copies the cursor PNG's pixels to -bitmapData and hands it to
// NSImage / NSCursor (the game's cursor images are not drawn on the phone; the mouse mode of the on-screen controls
// draws an arrow of its own).
void register_ue4_appkit_extras(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    (void)resolver;
    (void)nsobj;
    if (objc::ObjcClass* img = objc::lookup_class("NSImage")) {
        // The image keeps no pixels here: nothing draws it.
        objc::register_method(img, "addRepresentation:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, void*) {}));
        objc::register_method(img, "removeRepresentation:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, void*) {}));
    }
    if (objc::ObjcClass* cur = objc::lookup_class("NSCursor")) {
        // The system cursors UE4's FMacCursor loads at start: one shared object per kind (nothing is drawn).
        for (const char* sel : {"IBeamCursor", "resizeLeftRightCursor", "resizeUpDownCursor", "crosshairCursor",
                                "pointingHandCursor", "openHandCursor", "closedHandCursor", "operationNotAllowedCursor",
                                "disappearingItemCursor", "dragCopyCursor", "dragLinkCursor", "contextualMenuCursor",
                                "IBeamCursorForVerticalLayout", "resizeLeftCursor", "resizeRightCursor",
                                "resizeUpCursor", "resizeDownCursor"}) {
            objc::register_class_method(cur, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
                static objc::ObjcObject* const s_cursor = objc::alloc_object(c, sizeof(objc::ObjcObject));
                return s_cursor;
            }));
        }
    }

    if (objc::ObjcClass* app = objc::lookup_class("NSApplication")) {
        // The game is the only, frontmost application on the phone.
        objc::register_method(app, "isActive", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
        objc::register_method(app, "windowWithWindowNumber:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, int64_t n) -> void* {
            UE4_ONCE("windowWithWindowNumber", "-[NSApplication windowWithWindowNumber:] answers nil (window lookup by "
                     "number is not kept here)");
            (void)n;
            return nullptr;
        }));
    }
    if (objc::ObjcClass* win = objc::lookup_class("NSWindow")) {
        objc::register_method(win, "setHasShadow:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, bool) {}));
        objc::register_method(win, "hasShadow", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return false; }));
        objc::register_method(win, "center", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) {}));
        // UE4 (FMacApplication) skips mouse events for a window that ignores them: the game window never does.
        objc::register_method(win, "ignoresMouseEvents", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return false; }));
        objc::register_method(win, "setIgnoresMouseEvents:", reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, bool) {}));
        // Class method: the window under a screen point. 0 = none (UE4 then asks its own windows by frame).
        objc::register_class_method(win, "windowNumberAtPoint:belowWindowWithWindowNumber:",
                                    reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, double, double, int64_t) -> int64_t { return 0; }));
    }
    if (objc::ObjcClass* ev = objc::lookup_class("NSEvent")) {
        // Global monitors see events of other applications: there are none.
        objc::register_class_method(ev, "addGlobalMonitorForEventsMatchingMask:handler:",
                                    reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, uint64_t, void*) -> void* {
                                        return reinterpret_cast<void*>(2);
                                    }));
    }
    // +[NSOperationQueue mainQueue] / currentQueue: in the core since 0.1.68 (frameworks_core.cpp).
}

}  // namespace

void* rl_source_create_host(void* info, void (*perform)(void*)) {
    uintptr_t ctx[10] = {};
    ctx[1] = reinterpret_cast<uintptr_t>(info);
    ctx[9] = reinterpret_cast<uintptr_t>(perform);
    return ue4_cf_runloop_source_create(nullptr, 0, ctx);
}
void rl_source_schedule_host(void* run_loop, void* source, void* mode, bool add) {
    if (add) {
        ue4_cf_runloop_add_source(run_loop, source, mode);
    } else {
        ue4_cf_runloop_remove_source(run_loop, source, mode);
    }
}
void rl_source_signal_host(void* source) { ue4_cf_runloop_source_signal(source); }

// =====================================================================================================================
void register_darwin_compat_shims(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld) {
    g_dyld = &dyld;
    g_resolver = &resolver;
    g_main_pthread = pthread_self();
    set_nslog_observer(&ue4_nslog_observer);
    g_cf_array_create = reinterpret_cast<decltype(g_cf_array_create)>(
        resolver.resolve("CoreFoundation", "_CFArrayCreate", true));
    g_cf_dict_create = reinterpret_cast<decltype(g_cf_dict_create)>(
        resolver.resolve("CoreFoundation", "_CFDictionaryCreate", true));
    g_cf_data_create = reinterpret_cast<decltype(g_cf_data_create)>(
        resolver.resolve("CoreFoundation", "_CFDataCreate", true));
    g_cf_dict_get_value = reinterpret_cast<decltype(g_cf_dict_get_value)>(
        resolver.resolve("CoreFoundation", "_CFDictionaryGetValue", true));

    objc::ObjcClass* nsobj = objc::lookup_class("NSObject");
    g_cls_opaque = objc::register_class("__MachlatorOpaqueCF", nsobj);
    g_cls_display_link = objc::register_class("__CVDisplayLink", nsobj, sizeof(DisplayLinkObj));
    g_cls_rl_source = objc::register_class("__NSCFRunLoopSource", nsobj, sizeof(RlSource));

    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, reinterpret_cast<void*>(fn));
    };
    const char* sys = "libSystem.B.dylib";
    register_curl_shims(resolver);

    // --- Data imports (run 0.1.2: bound to function stubs, so the game read code bytes as values) --------------------
    // FMacPlatformMemory::GetConstants reads vm_page_size: a stub address there made BinnedPageSize ~0x72a0..., the
    // first mmap failed and the game aborted with out-of-memory. The symbol's address is the variable's address.
    {
        static uintptr_t s_vm_page_size = static_cast<uintptr_t>(getpagesize());
        static uintptr_t s_vm_page_mask = s_vm_page_size - 1;
        static int s_vm_page_shift = __builtin_ctzl(s_vm_page_size);
        reg(sys, "_vm_page_size", &s_vm_page_size);
        reg(sys, "_vm_page_mask", &s_vm_page_mask);
        reg(sys, "_vm_page_shift", &s_vm_page_shift);
        reg(sys, "_environ", &environ);
        // NDR_record_t: mig_vers, if_vers, reserved1, mig_encoding, int_rep (1 = little endian), char_rep, float_rep,
        // reserved2.
        static uint8_t s_ndr_record[8] = {0, 0, 0, 0, 1, 0, 0, 0};
        reg(sys, "_NDR_record", s_ndr_record);
        static in6_addr s_in6_loopback = IN6ADDR_LOOPBACK_INIT;  // same 16-byte layout on both
        reg(sys, "_in6addr_loopback", &s_in6_loopback);
    }
    // String constants: the symbol is an NSString* variable. Values are Apple's where code compares them with text
    // from elsewhere (Info.plist keys, locale keys); notification and attribute names only have to be distinct.
    auto reg_str = [&](const char* lib, const char* sym, const char* text) {
        auto** slot = new void*(cf_make_string(text));
        resolver.register_host_library_symbol(lib, sym, slot);
    };
    auto reg_str_named = [&](const char* lib, const char* sym) { reg_str(lib, sym, sym + 1); };
    reg_str("CoreFoundation", "_kCFBundleNameKey", "CFBundleName");
    reg_str("CoreFoundation", "_kCFBundleVersionKey", "CFBundleVersion");
    reg_str("CoreFoundation", "_kCFLocaleCountryCode", "kCFLocaleCountryCodeKey");
    reg_str("CoreFoundation", "_kCFLocaleLanguageCode", "kCFLocaleLanguageCodeKey");
    reg_str("CoreFoundation", "_kCFRunLoopDefaultMode", "kCFRunLoopDefaultMode");
    reg_str("CoreFoundation", "_NSLocaleCurrencyCode", "currency");
    reg_str("CoreFoundation", "_NSLocaleCurrencySymbol", "currencySymbol");
    for (const char* s : {"_NSURLContentModificationDateKey", "_NSURLVolumeSupportsCaseSensitiveNamesKey", "_NSURLFileSizeKey",
                          "_NSURLIsUbiquitousItemKey", "_NSURLUbiquitousItemDownloadingStatusKey",
                          "_NSURLUbiquitousItemDownloadingStatusNotDownloaded", "_NSURLUbiquitousItemDownloadingStatusCurrent",
                          "_NSURLUbiquitousItemDownloadingStatusDownloaded", "_NSURLUbiquitousItemDownloadRequestedKey",
                          "_NSURLUbiquitousItemDownloadingErrorKey"}) {
        reg_str_named("CoreFoundation", s);
    }
    {
        static void* s_system_allocator = nullptr;  // CFAllocatorRef NULL = the default allocator
        reg("CoreFoundation", "_kCFAllocatorSystemDefault", &s_system_allocator);
    }
    reg_str("Foundation", "_NSFilePosixPermissions", "NSFilePosixPermissions");
    reg_str("Foundation", "_NSFileModificationDate", "NSFileModificationDate");
    reg_str("Foundation", "_NSFileCreationDate", "NSFileCreationDate");
    reg_str("Foundation", "_NSFileSystemFreeSize", "NSFileSystemFreeSize");
    reg_str("Foundation", "_NSKeyValueChangeNewKey", "new");
    reg_str("Foundation", "_NSURLAuthenticationMethodServerTrust", "NSURLAuthenticationMethodServerTrust");
    reg_str("AppKit", "_NSModalPanelRunLoopMode", "NSModalPanelRunLoopMode");
    reg_str("AppKit", "_NSPasteboardTypeString", "public.utf8-plain-text");
    reg_str("AppKit", "_NSPasteboardTypeFileURL", "public.file-url");
    // The AppKit notification names (NSWindowDid...Notification) are the core's (frameworks_ext.cpp): the game compares
    // them by pointer with the names of the notifications the core posts.
    for (const char* s : {"_NSBackgroundColorAttributeName",
                          "_NSCalibratedRGBColorSpace", "_NSDocumentTypeDocumentAttribute", "_NSGlyphInfoAttributeName",
                          "_NSMarkedClauseSegmentAttributeName", "_NSParagraphStyleAttributeName",
                          "_NSPlainTextDocumentType", "_NSStrokeColorAttributeName", "_NSStrokeWidthAttributeName",
                          "_NSUnderlineStyleAttributeName", "_NSAccessibilityAnnouncementKey",
                          "_NSAccessibilityAnnouncementRequestedNotification", "_NSAccessibilityPriorityKey",
                          "_NSAccessibilityUIElementDestroyedNotification", "_NSAccessibilityValueChangedNotification",
                          "_NSAccessibilityButtonRole", "_NSAccessibilityCheckBoxRole", "_NSAccessibilityComboBoxRole",
                          "_NSAccessibilityImageRole", "_NSAccessibilityLayoutAreaRole", "_NSAccessibilityLinkRole",
                          "_NSAccessibilitySecureTextFieldSubrole", "_NSAccessibilitySliderRole",
                          "_NSAccessibilityStaticTextRole", "_NSAccessibilityTextFieldRole",
                          "_NSAccessibilityTextLinkSubrole", "_NSAccessibilityUnknownRole",
                          "_NSAccessibilityWindowRole"}) {
        reg_str_named("AppKit", s);
    }
    reg_str("AVFoundation", "_AVMediaTypeAudio", "soun");
    reg_str("AVFoundation", "_AVMediaTypeVideo", "vide");
    reg_str("AVFoundation", "_AVMediaTypeClosedCaption", "clcp");
    reg_str("AVFoundation", "_AVMediaTypeSubtitle", "sbtl");
    reg_str("AVFoundation", "_AVMediaTypeText", "text");
    reg_str("AVFoundation", "_AVMediaTypeTimecode", "tmcd");
    for (const char* s : {"_AVPlayerItemDidPlayToEndTimeNotification", "_AVPlayerItemFailedToPlayToEndTimeNotification",
                          "_AVPlayerItemFailedToPlayToEndTimeErrorKey", "_AVPlayerItemPlaybackStalledNotification",
                          "_AVURLAssetPreferPreciseDurationAndTimingKey", "_AVAudioTimePitchAlgorithmSpectral",
                          "_AVAudioTimePitchAlgorithmTimeDomain", "_AVAudioTimePitchAlgorithmVarispeed"}) {
        reg_str_named("AVFoundation", s);
    }
    reg_str("CoreVideo", "_kCVPixelBufferOpenGLCompatibilityKey", "OpenGLCompatibility");
    reg_str("CoreVideo", "_kCVImageBufferPixelAspectRatioKey", "CVPixelAspectRatio");
    reg_str("CoreVideo", "_kCVImageBufferPixelAspectRatioHorizontalSpacingKey", "HorizontalSpacing");
    reg_str("CoreVideo", "_kCVImageBufferPixelAspectRatioVerticalSpacingKey", "VerticalSpacing");
    reg_str("CoreMedia", "_kCMFormatDescriptionExtension_Depth", "Depth");
    reg_str("CoreVideo", "_kCVPixelBufferPixelFormatTypeKey", "PixelFormatType");
    reg_str("CoreVideo", "_kCVPixelBufferMetalCompatibilityKey", "MetalCompatibility");
    reg_str("CoreVideo", "_kCVPixelBufferBytesPerRowAlignmentKey", "BytesPerRowAlignment");
    // Output settings of AVAssetReaderTrackOutput (Unity 6's movie reader builds them; Apple's values, which
    // frameworks_core.cpp reads back by name).
    reg_str("CoreVideo", "_kCVPixelBufferWidthKey", "Width");
    reg_str("CoreVideo", "_kCVPixelBufferHeightKey", "Height");
    for (const char* s : {"_AVFormatIDKey", "_AVSampleRateKey", "_AVNumberOfChannelsKey", "_AVLinearPCMBitDepthKey",
                          "_AVLinearPCMIsBigEndianKey", "_AVLinearPCMIsFloatKey", "_AVLinearPCMIsNonInterleaved"}) {
        reg_str_named("AVFAudio", s);
        reg_str_named("AVFoundation", s);
    }
    // Clean aperture and colour primaries (format description extensions, which none of this runtime's tracks has).
    reg_str("AVFoundation", "_AVVideoCleanApertureWidthKey", "CleanApertureWidth");
    reg_str("AVFoundation", "_AVVideoCleanApertureHeightKey", "CleanApertureHeight");
    reg_str("AVFoundation", "_AVVideoCleanApertureHorizontalOffsetKey", "CleanApertureHorizontalOffset");
    reg_str("AVFoundation", "_AVVideoCleanApertureVerticalOffsetKey", "CleanApertureVerticalOffset");
    reg_str("CoreVideo", "_kCVImageBufferCleanApertureKey", "CVCleanAperture");
    reg_str("CoreVideo", "_kCVImageBufferCleanApertureWidthKey", "Width");
    reg_str("CoreVideo", "_kCVImageBufferCleanApertureHeightKey", "Height");
    reg_str("CoreVideo", "_kCVImageBufferCleanApertureHorizontalOffsetKey", "HorizontalOffset");
    reg_str("CoreVideo", "_kCVImageBufferCleanApertureVerticalOffsetKey", "VerticalOffset");
    reg_str("CoreVideo", "_kCVImageBufferColorPrimariesKey", "CVImageBufferColorPrimaries");
    reg_str("CoreVideo", "_kCVImageBufferColorPrimaries_ITU_R_709_2", "ITU_R_709_2");
    reg_str("CoreVideo", "_kCVImageBufferColorPrimaries_SMPTE_C", "SMPTE_C");
    reg_str("CoreMedia", "_kCMFormatDescriptionColorPrimaries_ITU_R_2020", "ITU_R_2020");
    reg_str("CoreVideo", "_kCVMetalTextureCacheMaximumTextureAgeKey", "MaximumTextureAge");
    reg_str("CoreMedia", "_kCMFormatDescriptionExtension_FullRangeVideo", "FullRangeVideo");
    reg_str("CoreGraphics", "_kCGColorSpaceITUR_709", "kCGColorSpaceITUR_709");
    reg_str("GameController", "_GCKeyboardDidConnectNotification", "GCKeyboardDidConnectNotification");
    reg_str("GameController", "_GCKeyboardDidDisconnectNotification", "GCKeyboardDidDisconnectNotification");
    reg_str("QuartzCore", "_kCAFilterNearest", "nearest");
    reg_str("Carbon", "_kTISPropertyUnicodeKeyLayoutData", "TISPropertyUnicodeKeyLayoutData");
    reg_str("Carbon", "_kTISPropertyLocalizedName", "TISPropertyLocalizedName");
    reg_str("Carbon", "_kTISPropertyInputSourceID", "TISPropertyInputSourceID");
    reg_str("Carbon", "_kTISPropertyInputSourceType", "TISPropertyInputSourceType");
    reg_str("Carbon", "_kTISPropertyInputSourceCategory", "TISPropertyInputSourceCategory");
    reg_str("Carbon", "_kTISPropertyInputSourceLanguages", "TISPropertyInputSourceLanguages");
    reg_str("Security", "_kSecAttrKeyType", "type");
    reg_str("Security", "_kSecAttrKeySizeInBits", "bsiz");
    reg_str("Security", "_kSecAttrKeyTypeRSA", "42");
    reg_str("Security", "_kSecAttrKeyTypeECSECPrimeRandom", "73");
    {
        static uint32_t s_io_master_port = 0;  // mach_port_t MACH_PORT_NULL: "the default master port"
        reg("IOKit", "_kIOMasterPortDefault", &s_io_master_port);
    }
    // CFHash / CFCopyDescription: strings and numbers by value (the dictionaries' key text), other objects by address.
    reg("CoreFoundation", "_CFHash", +[](const void* obj) -> uint64_t {
        return obj ? std::hash<std::string>{}(cf_dictionary_key(obj)) : 0;
    });
    reg("CoreFoundation", "_CFCopyDescription", +[](const void* obj) -> void* {
        return cf_make_string(obj ? cf_dictionary_key(obj) : std::string("(null)"));
    });

    // --- What a UE 5 game imports beyond the above (Palworld 1.0.3, log 20261206_122839) --------------------------------
    // Each either does what its name says or refuses in the way the caller is told to expect, and says so in the log
    // the first time it is called (UE4_ONCE), so that a run shows which of them the game really uses.
    reg_str("CoreFoundation", "_kCFBundleIdentifierKey", "CFBundleIdentifier");
    {
        static int s_null_allocator_object = 0;  // kCFAllocatorNull: "do not free the bytes", told apart by address
        static void* s_null_allocator = &s_null_allocator_object;
        reg("CoreFoundation", "_kCFAllocatorNull", &s_null_allocator);
    }
    reg("CoreFoundation", "_CFBundleGetIdentifier", +[](void*) -> void* {
        const auto& m = info_plist();
        auto it = m.find("CFBundleIdentifier");
        return it == m.end() ? nullptr : cf_make_string(it->second);
    });
    reg("CoreFoundation", "_CFBundleGetInfoDictionary", +[](void*) -> void* { return nsbundle_info_dictionary(nullptr, nullptr); });
    reg("CoreFoundation", "_CFBundleCopyExecutableURL", +[](void* bundle) -> void* {
        // A plugin bundle's own executable (2026-12-07): until 0.2.11 every bundle answered the MAIN executable, so
        // Unity (CFBundleCreate -> CFBundleCopyExecutableURL -> dlopen) got the already-loaded main image for each
        // plugin, and every dlsym on it failed: Disco Elysium's InControlNative / AmplifyTextureNative and Songs of
        // Conquest's steam_api.bundle (EntryPointNotFoundException).
        {
            std::string exe;
            {
                std::lock_guard lock(g_plugin_mtx);
                if (PluginBundle* p = plugin_of(bundle)) exe = p->executable;
            }
            if (!exe.empty()) {
                MLR_LOGI(kTag, "CFBundleCopyExecutableURL(plugin bundle %p) from %s -> %s", bundle,
                         caller_text(__builtin_return_address(0)).c_str(), exe.c_str());
                void* url = path_to_url(cf_make_string(exe));
                if (url) objc::retain_object(static_cast<objc::ObjcObject*>(url));
                return url;
            }
        }
        const auto& m = info_plist();
        auto it = m.find("CFBundleExecutable");
        if (it == m.end()) return nullptr;
        void* url = path_to_url(cf_make_string(bundle_dir() + "/Contents/MacOS/" + it->second));
        if (url) objc::retain_object(static_cast<objc::ObjcObject*>(url));  // a "Copy" function: the caller releases
        return url;
    });
    reg("CoreFoundation", "_CFPreferencesGetAppBooleanValue", +[](void* key, void*, uint8_t* exists) -> uint8_t {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        void* v = (ud && key) ? msg(ud, "objectForKey:", key) : nullptr;
        if (exists) *exists = v ? 1 : 0;
        return v && msg<bool>(ud, "boolForKey:", key) ? 1 : 0;
    });
    // --- What Unity's player imports beyond the above (UnityPlayer.dylib 2020.3.12f1, Disco Elysium, 0.1.80 log
    // 224030; call sites from the binary) ----------------------------------------------------------------------------
    // The app's preferences are NSUserDefaults' store: what the game sets with
    // CFPreferencesSetAppValue it reads back (Civilization VI 1.4.6 sets and lists keys: unresolved until 0.2.89).
    reg("CoreFoundation", "_CFPreferencesCopyAppValue", +[](void* key, void*) -> void* {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        void* v = (ud && key) ? msg(ud, "objectForKey:", key) : nullptr;
        static std::atomic<uint32_t> s_logs{0};
        if (s_logs.fetch_add(1, std::memory_order_relaxed) < 16) {
            MLR_LOGI(kTag, "CFPreferencesCopyAppValue('%s') -> %s (first 16 logged)",
                     key ? cf_string_utf8(key).c_str() : "", v ? "a value" : "NULL");
        }
        if (v) objc::retain_object(static_cast<objc::ObjcObject*>(v));  // "Copy": the caller releases
        return v;
    });
    reg("CoreFoundation", "_CFPreferencesSetAppValue", +[](void* key, void* value, void*) {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        if (!ud || !key) return;
        msg<void>(ud, "setObject:forKey:", value, key);
    });
    reg("CoreFoundation", "_CFPreferencesAppSynchronize", +[](void*) -> uint8_t {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        return ud && msg<bool>(ud, "synchronize") ? 1 : 0;
    });
    reg("CoreFoundation", "_CFPreferencesCopyKeyList", +[](void*, void*, void*) -> void* {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        void* dict = ud ? msg(ud, "dictionaryRepresentation") : nullptr;
        return dict ? msg(dict, "allKeys") : nullptr;  // a new array: the caller's "Copy" reference
    });
    reg("CoreFoundation", "_CFPreferencesGetAppIntegerValue", +[](void* key, void*, uint8_t* exists) -> long {
        void* ud = msg(objc::lookup_class("NSUserDefaults"), "standardUserDefaults");
        void* v = (ud && key) ? msg(ud, "objectForKey:", key) : nullptr;
        if (exists) *exists = v ? 1 : 0;
        return v ? static_cast<long>(msg<int64_t>(ud, "integerForKey:", key)) : 0;
    });
    reg("CoreFoundation", "_CFStringHasPrefix", +[](void* s, void* prefix) -> uint8_t {
        if (!s || !prefix) return 0;
        const std::string a = cf_string_utf8(s), p = cf_string_utf8(prefix);
        return a.size() >= p.size() && a.compare(0, p.size(), p) == 0 ? 1 : 0;
    });
    reg("CoreFoundation", "_CFStringHasSuffix", +[](void* s, void* suffix) -> uint8_t {
        if (!s || !suffix) return 0;
        const std::string a = cf_string_utf8(s), p = cf_string_utf8(suffix);
        return a.size() >= p.size() && a.compare(a.size() - p.size(), p.size(), p) == 0 ? 1 : 0;
    });
    // UTF-16 unit at an index, as CFString counts.
    reg("CoreFoundation", "_CFStringGetCharacterAtIndex", +[](void* s, long index) -> uint16_t {
        const std::u16string u = cf_string_utf16(s);
        return index >= 0 && static_cast<size_t>(index) < u.size() ? static_cast<uint16_t>(u[index]) : 0;
    });
    // CFStringGetCharactersPtr(string): the string's UTF-16 units in place when it keeps them so, else NULL ("may
    // return NULL at any time; be prepared to call CFStringGetCharacters", CFString.h). The strings here are kept as
    // UTF-8: always NULL, and CFStringGetCharacters(string, range, buffer) copies the units (a CFRange is two
    // registers). The Long Dark 2.61 (Rewired 1.1.59.1 reading the product name of a HID game pad, 0.3.59 log
    // 20261213_150108): both were missing, an EntryPointNotFoundException, and Rewired gave the game pad up.
    reg("CoreFoundation", "_CFStringGetCharactersPtr", +[](void*) -> const uint16_t* { return nullptr; });
    reg("CoreFoundation", "_CFStringGetCharacters", +[](void* s, long location, long length, uint16_t* buffer) {
        if (!s || !buffer || location < 0 || length <= 0) return;
        const std::u16string u = cf_string_utf16(s);
        for (long i = 0; i < length; ++i) {
            const size_t at = static_cast<size_t>(location) + static_cast<size_t>(i);
            buffer[i] = at < u.size() ? static_cast<uint16_t>(u[at]) : 0;
        }
    });
    // The other calls with which such code copies a property out (a HID device's are strings, numbers, an array of
    // usage pairs and the report descriptor's bytes); none of them was registered.
    // CFNumberGetType / CFNumberGetByteSize / CFNumberIsFloatType: a number here keeps a 64-bit integer or a double,
    // not the type it was made with. It is reported as the smaller of SInt32 / SInt64 that holds the value: IOKit's HID
    // properties (VendorID, ProductID, the usages ...) are 32-bit numbers, a UniqueID a 64-bit one, and code that reads
    // by size must find them so. The Long Dark 2.61 (0.3.60 log 20261213_153211): after the strings Rewired asked for
    // CFNumberGetTypeID and CFNumberGetByteSize; the second was missing and the game pad was given up again.
    reg("CoreFoundation", "_CFNumberGetType", +[](void* n) -> long {
        CfNumberValue v;
        if (!n || !cf_number_value(n, &v)) return 0;
        if (v.is_float) return 6;  // kCFNumberFloat64Type
        return v.i >= INT32_MIN && v.i <= INT32_MAX && !v.is_unsigned ? 3 /* kCFNumberSInt32Type */ : 4 /* SInt64 */;
    });
    reg("CoreFoundation", "_CFNumberGetByteSize", +[](void* n) -> long {
        CfNumberValue v;
        if (!n || !cf_number_value(n, &v)) return 0;
        return !v.is_float && !v.is_unsigned && v.i >= INT32_MIN && v.i <= INT32_MAX ? 4 : 8;
    });
    reg("CoreFoundation", "_CFNumberIsFloatType", +[](void* n) -> uint8_t {
        CfNumberValue v;
        return n && cf_number_value(n, &v) && v.is_float ? 1 : 0;
    });
    // CFStringGetSystemEncoding: kCFStringEncodingMacRoman (0), what macOS answers for the common locales; the strings
    // of this runtime are converted from and to UTF-8 whatever encoding a caller then names for ASCII text.
    reg("CoreFoundation", "_CFStringGetSystemEncoding", +[]() -> uint32_t { return 0; });
    reg("CoreFoundation", "_CFArrayGetValues", +[](void* a, long location, long length, const void** values) {
        if (!a || !values || location < 0 || length <= 0 || cf_kind_of(a) != CfKind::kArray) return;
        const long count = msg<long>(a, "count");
        for (long i = 0; i < length; ++i) {
            values[i] = location + i < count ? msg<const void*>(a, "objectAtIndex:", location + i) : nullptr;
        }
    });
    reg("CoreFoundation", "_CFDataGetBytes", +[](void* d, long location, long length, uint8_t* buffer) {
        if (!d || !buffer || location < 0 || length <= 0 || cf_kind_of(d) != CfKind::kData) return;
        const auto* bytes = msg<const uint8_t*>(d, "bytes");
        const long size = msg<long>(d, "length");
        if (!bytes || location >= size) return;
        std::memcpy(buffer, bytes + location, static_cast<size_t>(std::min(length, size - location)));
    });
    reg("CoreFoundation", "_CFURLCreateWithFileSystemPath", +[](void*, void* path, long /*style*/, uint8_t) -> void* {
        void* url = path_to_url(path);
        if (url) objc::retain_object(static_cast<objc::ObjcObject*>(url));  // "Create": the caller releases
        return url;
    });
    // CFURLCreateWithBytes(allocator, bytes, length, encoding, baseURL): a URL from its text ("https://host/..."), as
    // +[NSURL URLWithString:] makes it. Unity's web request job builds the server URL with it before the proxy lookup
    // (SoC 0.1.100: called on 'Background Job.'). The bytes are taken as UTF-8 / ASCII, which every URL encoding the
    // callers pass agrees with for URL text; a base URL is not applied (logged once).
    reg("CoreFoundation", "_CFURLCreateWithBytes", +[](void*, const uint8_t* bytes, long length, uint32_t encoding,
                                                       void* base) -> void* {
        if (!bytes || length < 0) return nullptr;
        if (base) {
            static std::atomic<bool> s_logged{false};
            if (!s_logged.exchange(true))
                MLR_LOGW(kTag, "CFURLCreateWithBytes: base URL ignored (encoding 0x%x), from %s", encoding,
                         caller_text(__builtin_return_address(0)).c_str());
        }
        objc::ObjcClass* url_cls = objc::lookup_class("NSURL");
        void* text = cf_make_string(std::string(reinterpret_cast<const char*>(bytes), static_cast<size_t>(length)));
        void* url = (url_cls && text) ? msg(url_cls, "URLWithString:", text) : nullptr;
        if (url) objc::retain_object(static_cast<objc::ObjcObject*>(url));  // "Create": the caller releases
        return url;
    });
    // CFNotificationCenter: there are no other processes and no system notifications here, so the centers are one
    // token each and observers are accepted and never called. Unity's player observes the distributed center at
    // start (SoC 0.1.100: unresolved before). Each observer name is logged once.
    static char s_center_local = 0, s_center_distributed = 0, s_center_darwin = 0;
    reg("CoreFoundation", "_CFNotificationCenterGetLocalCenter", +[]() -> void* { return &s_center_local; });
    reg("CoreFoundation", "_CFNotificationCenterGetDistributedCenter", +[]() -> void* { return &s_center_distributed; });
    reg("CoreFoundation", "_CFNotificationCenterGetDarwinNotifyCenter", +[]() -> void* { return &s_center_darwin; });
    reg("CoreFoundation", "_CFNotificationCenterAddObserver",
        +[](void* center, const void*, void* callback, void* name, const void*, long) {
            static std::mutex s_mtx;
            static std::unordered_set<std::string> s_names;
            const std::string n = name ? cf_string_utf8(name) : std::string("(all)");
            std::lock_guard lock(s_mtx);
            if (s_names.insert(n).second) {
                MLR_LOGI(kTag, "CFNotificationCenterAddObserver(%s center, '%s', callback %p): accepted, never posted",
                         center == &s_center_distributed ? "distributed"
                         : center == &s_center_darwin    ? "Darwin"
                                                         : "local",
                         n.c_str(), callback);
            }
        });
    reg("CoreFoundation", "_CFNotificationCenterRemoveObserver", +[](void*, const void*, void*, const void*) {});
    reg("CoreFoundation", "_CFNotificationCenterRemoveEveryObserver", +[](void*, const void*) {});
    reg("CoreFoundation", "_CFNotificationCenterPostNotification", +[](void*, void*, const void*, void*, uint8_t) {});
    // CFURLCreateCopyDeletingLastPathComponent / CFURLCreateCopyAppendingPathComponent: NSURL's own methods, retained
    // for "Create" (Civilization VI 1.4.6 builds its folders with them; unresolved until 0.2.89: every path was nil).
    reg("CoreFoundation", "_CFURLCreateCopyDeletingLastPathComponent", +[](void*, void* url) -> void* {
        void* out = url ? msg(url, "URLByDeletingLastPathComponent") : nullptr;
        if (out) objc::retain_object(static_cast<objc::ObjcObject*>(out));
        return out;
    });
    reg("CoreFoundation", "_CFURLCreateCopyAppendingPathComponent",
        +[](void*, void* url, void* component, uint8_t is_dir) -> void* {
            void* out = (url && component)
                            ? msg(url, "URLByAppendingPathComponent:isDirectory:", component, static_cast<bool>(is_dir))
                            : nullptr;
            if (out) objc::retain_object(static_cast<objc::ObjcObject*>(out));
            return out;
        });
    // CFURLGetFileSystemRepresentation(url, resolveAgainstBase, buffer, maxBufLen): the path as a C string.
    reg("CoreFoundation", "_CFURLGetFileSystemRepresentation", +[](void* url, uint8_t, uint8_t* buf, long max) -> uint8_t {
        if (!url || !buf || max <= 0) return 0;
        void* p = msg(url, "path");
        const std::string s = p ? cf_string_utf8(p) : std::string();
        if (s.empty() || static_cast<long>(s.size()) + 1 > max) return 0;
        std::memcpy(buf, s.c_str(), s.size() + 1);
        return 1;
    });
    reg("CoreFoundation", "_CFBundleCopyPrivateFrameworksURL", +[](void*) -> void* {
        void* url = path_to_url(cf_make_string(bundle_dir() + "/Contents/Frameworks"));
        if (url) objc::retain_object(static_cast<objc::ObjcObject*>(url));
        return url;
    });
    // NSClassFromString: a class this runtime knows (host or the game's), nil otherwise. Unity's Metal setup asks for
    // ~30 classes by name (UnityPlayer.dylib +0xd18d4c ...); each class that is not there is logged once.
    reg("Foundation", "_NSClassFromString", +[](void* name) -> void* {
        if (!name) return nullptr;
        const std::string n = cf_string_utf8(name);
        note_controller_api(n);
        objc::ObjcClass* cls = objc::lookup_class(n.c_str());
        if (!cls) {
            static std::mutex s_mtx;
            static std::unordered_set<std::string> s_logged;
            std::lock_guard lock(s_mtx);
            if (s_logged.insert(n).second) {
                MLR_LOGW(kTag, "NSClassFromString('%s') -> nil: no such class here (caller %s)", n.c_str(),
                         caller_text(__builtin_return_address(0)).c_str());
            }
        }
        return cls;
    });
    // Gestalt (CoreServices): the version selectors answer the macOS version NSProcessInfo reports (15.5.0); 'sysv'
    // stops at 0x1090 as on every macOS since 10.10. Other selectors: gestaltUndefSelectorErr.
    reg("CoreServices", "_Gestalt", +[](uint32_t selector, int32_t* response) -> int16_t {
        int32_t v = 0;
        switch (selector) {
            case 0x73797331: v = 15; break;      // 'sys1' major
            case 0x73797332: v = 5; break;       // 'sys2' minor
            case 0x73797333: v = 0; break;       // 'sys3' bug fix
            case 0x73797376: v = 0x1090; break;  // 'sysv'
            default: {
                const char sel[5] = {static_cast<char>(selector >> 24), static_cast<char>(selector >> 16),
                                     static_cast<char>(selector >> 8), static_cast<char>(selector), 0};
                MLR_LOGW(kTag, "Gestalt('%s') not known here: gestaltUndefSelectorErr", sel);
                return -5551;
            }
        }
        if (response) *response = v;
        return 0;
    });
    reg("CoreGraphics", "_CGRectGetMidX", +[](double x, double, double w, double) -> double { return x + w / 2; });
    reg("CoreGraphics", "_CGRectGetMidY", +[](double, double y, double, double h) -> double { return y + h / 2; });
    // IL2CPP's GameAssembly.dylib (imports no runtime source named before 0.1.89; each with its macOS meaning).
    reg(sys, "_strlcpy", +[](char* dst, const char* src, size_t n) -> size_t { return strlcpy(dst, src, n); });
    reg(sys, "_scalbn", +[](double x, int e) -> double { return std::scalbn(x, e); });
    reg(sys, "_logb", +[](double x) -> double { return std::logb(x); });
    // tcflush: Darwin's TCIFLUSH / TCOFLUSH / TCIOFLUSH are 1 / 2 / 3, Linux's 0 / 1 / 2.
    reg(sys, "_tcflush", +[](int fd, int queue) -> int {
        if (queue < 1 || queue > 3) {
            set_errno_darwin(darwin::kDarwinEINVAL);
            return -1;
        }
        return ::tcflush(fd, queue - 1) == 0 ? 0 : fail_with_host_errno();
    });
    // Cancellation is not implemented (pthread_cancel is logged and ignored, darwin_crt.cpp); the state is kept per
    // thread so that what a caller sets it reads back. PTHREAD_CANCEL_ENABLE 1, DISABLE 0 (Darwin's values).
    reg(sys, "_pthread_setcancelstate", +[](int state, int* old) -> int {
        static thread_local int s_state = 1;
        if (state != 0 && state != 1) return darwin::kDarwinEINVAL;
        if (old) *old = s_state;
        s_state = state;
        return 0;
    });
    // The same for the type (SDL's timer thread, Civilization VI): PTHREAD_CANCEL_DEFERRED 2, ASYNCHRONOUS 0.
    reg(sys, "_pthread_setcanceltype", +[](int type, int* old) -> int {
        static thread_local int s_type = 2;
        if (type != 0 && type != 2) return darwin::kDarwinEINVAL;
        if (old) *old = s_type;
        s_type = type;
        return 0;
    });
    // proc_name(pid, buffer, size): the process's name (the executable's file name, at most 2 * MAXCOMLEN = 32
    // characters, as the kernel keeps it); 0 with ESRCH for another process.
    reg(sys, "_proc_name", +[](int pid, char* buf, uint32_t size) -> int {
        if (pid != getpid()) {
            set_errno_darwin(darwin::kDarwinESRCH);
            return 0;
        }
        if (!buf || size == 0) return 0;
        const std::string& name = app_executable_name();
        const size_t n = std::min<size_t>({name.size(), 32, size - 1});
        std::memcpy(buf, name.data(), n);
        buf[n] = '\0';
        return static_cast<int>(n);
    });
    // Carbon's GetCurrentEventTime: seconds since start-up as a double (in d0; the unresolved stub returned nothing
    // there). The same clock as NSEvent timestamps.
    reg("Carbon", "_GetCurrentEventTime", +[]() -> double {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) * 1e-9;
    });
    // UpdateSystemActivity (keeps a Mac from sleeping while the game runs): the Android activity keeps the screen on.
    reg("CoreServices", "_UpdateSystemActivity", +[](uint8_t) -> int16_t { return 0; });
    reg_str("CoreFoundation", "_kCFLocaleScriptCode", "kCFLocaleScriptCodeKey");
    reg("CoreFoundation", "_CFLocaleGetIdentifier", +[](void*) -> void* {
        static void* s_id = cf_make_string(darwin::system_locale().identifier);
        return s_id;
    });
    // CoreAudio's pre-10.5 HAL calls (FMOD's CoreAudio output inside UnityPlayer.dylib, +0x1099d74 .. +0x109c4cc):
    // the same properties as AudioObjectGetPropertyData & co. (audio_shim.cpp) with the address built from the old
    // arguments: hardware = the system object, global scope; a device: input / output scope, element = channel.
    {
        struct Addr {
            uint32_t selector, scope, element;
        };
        using GetSize = int32_t (*)(uint32_t, const Addr*, uint32_t, const void*, uint32_t*);
        using GetData = int32_t (*)(uint32_t, const Addr*, uint32_t, const void*, uint32_t*, void*);
        using SetData = int32_t (*)(uint32_t, const Addr*, uint32_t, const void*, uint32_t, const void*);
        static GetSize s_get_size = nullptr;
        static GetData s_get_data = nullptr;
        static SetData s_set_data = nullptr;
        s_get_size = reinterpret_cast<GetSize>(resolver.resolve("CoreAudio", "_AudioObjectGetPropertyDataSize", true));
        s_get_data = reinterpret_cast<GetData>(resolver.resolve("CoreAudio", "_AudioObjectGetPropertyData", true));
        s_set_data = reinterpret_cast<SetData>(resolver.resolve("CoreAudio", "_AudioObjectSetPropertyData", true));
        constexpr uint32_t kGlobal = 0x676c6f62;  // 'glob'
        constexpr uint32_t kInput = 0x696e7074;   // 'inpt'
        constexpr uint32_t kOutput = 0x6f757470;  // 'outp'
        constexpr int32_t kUnknownProperty = 0x77686f3f;  // 'who?'
        reg("CoreAudio", "_AudioHardwareGetProperty", +[](uint32_t id, uint32_t* io_size, void* out) -> int32_t {
            const Addr a{id, kGlobal, 0};
            return s_get_data ? s_get_data(1, &a, 0, nullptr, io_size, out) : kUnknownProperty;
        });
        reg("CoreAudio", "_AudioHardwareGetPropertyInfo", +[](uint32_t id, uint32_t* out_size, uint8_t* writable) -> int32_t {
            const Addr a{id, kGlobal, 0};
            if (writable) *writable = 0;
            uint32_t size = 0;
            const int32_t r = s_get_size ? s_get_size(1, &a, 0, nullptr, &size) : kUnknownProperty;
            if (r == 0 && out_size) *out_size = size;
            return r;
        });
        reg("CoreAudio", "_AudioDeviceGetProperty",
            +[](uint32_t dev, uint32_t channel, uint8_t is_input, uint32_t id, uint32_t* io_size, void* out) -> int32_t {
                const Addr a{id, is_input ? kInput : kOutput, channel};
                return s_get_data ? s_get_data(dev, &a, 0, nullptr, io_size, out) : kUnknownProperty;
            });
        reg("CoreAudio", "_AudioDeviceGetPropertyInfo",
            +[](uint32_t dev, uint32_t channel, uint8_t is_input, uint32_t id, uint32_t* out_size, uint8_t* writable) -> int32_t {
                const Addr a{id, is_input ? kInput : kOutput, channel};
                if (writable) *writable = 0;
                uint32_t size = 0;
                const int32_t r = s_get_size ? s_get_size(dev, &a, 0, nullptr, &size) : kUnknownProperty;
                if (r == 0 && out_size) *out_size = size;
                return r;
            });
        reg("CoreAudio", "_AudioDeviceSetProperty",
            +[](uint32_t dev, const void* /*when*/, uint32_t channel, uint8_t is_input, uint32_t id, uint32_t size,
                const void* data) -> int32_t {
                const Addr a{id, is_input ? kInput : kOutput, channel};
                return s_set_data ? s_set_data(dev, &a, 0, nullptr, size, data) : kUnknownProperty;
            });
        // The one output device never changes: a listener is accepted and never called.
        reg("CoreAudio", "_AudioHardwareAddPropertyListener", +[](uint32_t id, void*, void*) -> int32_t {
            static std::atomic<uint32_t> s_logs{0};
            if (s_logs.fetch_add(1, std::memory_order_relaxed) < 8) {
                MLR_LOGI(kTag, "AudioHardwareAddPropertyListener('%c%c%c%c'): accepted; the output device never changes",
                         static_cast<char>(id >> 24), static_cast<char>(id >> 16), static_cast<char>(id >> 8),
                         static_cast<char>(id));
            }
            return 0;
        });
    }
    reg("CoreFoundation", "_CFDataCreateWithBytesNoCopy", +[](void* alloc, const uint8_t* bytes, long len, void* /*deallocator*/) -> void* {
        // The bytes are copied (a CFData of this runtime owns its bytes); the caller's buffer is never freed here.
        UE4_ONCE("CFDataCreateWithBytesNoCopy", "the bytes are copied; the original buffer is left to the caller");
        using Create = void* (*)(void*, const uint8_t*, long);
        static const Create create = reinterpret_cast<Create>(g_resolver->resolve("CoreFoundation", "_CFDataCreate", true));
        return create ? create(alloc, bytes, len) : nullptr;
    });
    // The keychain: nothing is stored on this device for the game. Adding is refused, a deletion finds nothing.
    reg_str("Security", "_kSecAttrAccount", "acct");
    reg_str("Security", "_kSecAttrDescription", "desc");
    reg_str("Security", "_kSecAttrService", "svce");
    reg_str("Security", "_kSecAttrType", "type");
    reg_str("Security", "_kSecClassGenericPassword", "genp");
    reg_str("Security", "_kSecMatchLimitOne", "m_LimitOne");
    reg_str("Security", "_kSecReturnData", "r_Data");
    reg_str("Security", "_kSecUseAuthenticationUI", "u_AuthUI");
    reg_str("Security", "_kSecUseAuthenticationUISkip", "u_AuthUIS");
    reg_str("Security", "_kSecValueData", "v_Data");
    reg("Security", "_SecItemAdd", +[](const void*, void** result) -> int32_t {
        UE4_ONCE("SecItemAdd", "no keychain here: errSecNotAvailable");
        if (result) *result = nullptr;
        return -25291;  // errSecNotAvailable
    });
    reg("Security", "_SecItemDelete", +[](const void*) -> int32_t {
        UE4_ONCE("SecItemDelete", "no keychain here: errSecItemNotFound");
        return -25300;  // errSecItemNotFound
    });
    reg("Security", "_SecTrustGetTrustResult", +[](const void*, uint32_t* result) -> int32_t {
        if (result) *result = 5u;  // kSecTrustResultRecoverableTrustFailure, as this runtime's SecTrustEvaluate answers
        return 0;
    });
    // Pictures drawn with CoreGraphics (bitmap contexts, images made from bytes): not here. A context or an image
    // cannot be made (NULL, which the callers check), and the calls on one do nothing.
    reg_str_named("CoreGraphics", "_kCGColorSpaceGenericGrayGamma2_2");
    reg_str_named("CoreGraphics", "_kCGColorSpaceSRGB");
    reg_str_named("ImageIO", "_kCGImageDestinationLossyCompressionQuality");
    reg("CoreGraphics", "_CGEventSourceKeyState", +[](int32_t, uint16_t key) -> uint8_t { return key_held(key) ? 1 : 0; });
    reg("CoreGraphics", "_CGBitmapContextCreate", +[](void*, size_t w, size_t h, size_t, size_t, void*, uint32_t) -> void* {
        UE4_ONCE("CGBitmapContextCreate", "bitmap contexts are not available: NULL");
        (void)w; (void)h;
        return nullptr;
    });
    reg("CoreGraphics", "_CGBitmapContextGetData", +[](void*) -> void* { return nullptr; });
    reg("CoreGraphics", "_CGContextDrawImage", +[](void*, double, double, double, double, void*) {});
    reg("CoreGraphics", "_CGContextRelease", +[](void*) {});
    reg("CoreGraphics", "_CGDataProviderCreateWithCFData", +[](void*) -> void* {
        UE4_ONCE("CGDataProviderCreateWithCFData", "data providers are not available: NULL");
        return nullptr;
    });
    reg("CoreGraphics", "_CGDataProviderRelease", +[](void*) {});
    reg("CoreGraphics", "_CGImageCreate", +[](size_t, size_t, size_t, size_t, size_t, void*, uint32_t, void*) -> void* {
        UE4_ONCE("CGImageCreate", "images cannot be made from bytes here: NULL");
        return nullptr;
    });
    for (const char* s : {"_kCIContextUseSoftwareRenderer", "_kCIInputAspectRatioKey", "_kCIInputImageKey", "_kCIInputScaleKey"}) {
        reg_str_named("CoreImage", s);
    }
    // CoreMedia time values (CMTime: value, timescale, flags, epoch; 24 bytes; flags 1 = valid, 4 = +infinity).
    {
        struct CMTime {
            int64_t value;
            int32_t timescale;
            uint32_t flags;
            int64_t epoch;
        };
        struct CMTimeRange {
            CMTime start, duration;
        };
        static CMTime s_zero{0, 1, 1, 0};
        static CMTime s_positive_infinity{0, 0, 5, 0};
        reg("CoreMedia", "_kCMTimeZero", &s_zero);
        reg("CoreMedia", "_kCMTimePositiveInfinity", &s_positive_infinity);
        static CMTime s_negative_infinity{0, 0, 9, 0}, s_invalid{0, 0, 0, 0};
        reg("CoreMedia", "_kCMTimeNegativeInfinity", &s_negative_infinity);
        reg("CoreMedia", "_kCMTimeInvalid", &s_invalid);
        reg("CoreMedia", "_CMTimeMake", +[](int64_t value, int32_t timescale) -> CMTime { return CMTime{value, timescale, 1, 0}; });
        // Arithmetic and comparison (0.2.47: Resident Evil Village's movie player compares a frame duration with
        // CMTimeMake(1, 1); unresolved, the comparison read "equal" and the movie was never ready). Exact for valid
        // times: cross products in 128 bits; +/- infinity and invalid times are ordered as CoreMedia orders them
        // (invalid < -inf < finite < +inf).
        static auto rank = +[](const CMTime& t) -> int {
            if (!(t.flags & 1)) return 0;
            if (t.flags & 0x8) return 1;
            if (t.flags & 0x4) return 3;
            return 2;
        };
        reg("CoreMedia", "_CMTimeCompare", +[](CMTime a, CMTime b) -> int32_t {
            const int ra = rank(a), rb = rank(b);
            if (ra != rb || ra != 2) return ra < rb ? -1 : (ra > rb ? 1 : 0);
            if (a.timescale <= 0 || b.timescale <= 0) return 0;
            const __int128 l = static_cast<__int128>(a.value) * b.timescale;
            const __int128 r = static_cast<__int128>(b.value) * a.timescale;
            return l < r ? -1 : (l > r ? 1 : 0);
        });
        reg("CoreMedia", "_CMTimeAdd", +[](CMTime a, CMTime b) -> CMTime {
            if (rank(a) != 2 || rank(b) != 2) return rank(a) != 2 ? a : b;
            if (a.timescale == b.timescale) return CMTime{a.value + b.value, a.timescale, 1, 0};
            const int32_t ts = std::max(a.timescale, b.timescale);
            const double s = static_cast<double>(a.value) / a.timescale + static_cast<double>(b.value) / b.timescale;
            return CMTime{static_cast<int64_t>(std::llround(s * ts)), ts, 1, 0};
        });
        reg("CoreMedia", "_CMTimeMultiplyByFloat64", +[](CMTime t, double m) -> CMTime {
            if (rank(t) != 2) return t;
            return CMTime{static_cast<int64_t>(std::llround(static_cast<double>(t.value) * m)), t.timescale, 1, 0};
        });
        reg("CoreMedia", "_CMTimeMultiply", +[](CMTime t, int32_t m) -> CMTime {
            if (rank(t) != 2) return t;
            return CMTime{t.value * m, t.timescale, 1, 0};
        });
        reg("CoreMedia", "_CMTimeRangeMake", +[](CMTime start, CMTime duration) -> CMTimeRange { return CMTimeRange{start, duration}; });
        reg("CoreMedia", "_CMTimeSubtract", +[](CMTime a, CMTime b) -> CMTime {
            if (rank(a) != 2 || rank(b) != 2) return rank(a) != 2 ? a : CMTime{0, 0, 0, 0};
            if (a.timescale == b.timescale) return CMTime{a.value - b.value, a.timescale, 1, 0};
            const int32_t ts = std::max(a.timescale, b.timescale);
            const double s = static_cast<double>(a.value) / a.timescale - static_cast<double>(b.value) / b.timescale;
            return CMTime{static_cast<int64_t>(std::llround(s * ts)), ts, 1, 0};
        });
        // Sample buffers of AVAssetReaderTrackOutput (frameworks/av_media): a picture (a CVPixelBuffer) or a block of
        // sound (interleaved float in a CMBlockBuffer). Times are in 1/90000 s, as the asset's tracks give them.
        static auto cm_us = +[](int64_t us) -> CMTime { return CMTime{us * 9 / 100, 90000, 1, 0}; };
        static auto sample = +[](const void* sb, av::SampleView* v) -> bool {
            if (av::sample_view(sb, v)) return true;
            if (sb) UE4_ONCE("CMSampleBuffer", "a sample buffer that is not one of the asset reader's: empty answers");
            return false;
        };
        reg("CoreMedia", "_CMSampleBufferGetTypeID", +[]() -> uint64_t { return av::kTypeIdSampleBuffer; });
        reg("CoreMedia", "_CMBlockBufferGetTypeID", +[]() -> uint64_t { return av::kTypeIdBlockBuffer; });
        reg("CoreMedia", "_CMSampleBufferGetImageBuffer", +[](void* sb) -> void* {
            av::SampleView v;
            return sample(sb, &v) ? v.image_buffer : nullptr;
        });
        reg("CoreMedia", "_CMSampleBufferGetDataBuffer", +[](void* sb) -> void* {
            av::SampleView v;
            return sample(sb, &v) ? v.block_buffer : nullptr;
        });
        reg("CoreMedia", "_CMSampleBufferGetNumSamples", +[](void* sb) -> int64_t {
            av::SampleView v;
            return sample(sb, &v) ? v.num_samples : 0;
        });
        reg("CoreMedia", "_CMSampleBufferIsValid", +[](void* sb) -> bool { av::SampleView v; return sample(sb, &v); });
        reg("CoreMedia", "_CMSampleBufferDataIsReady", +[](void* sb) -> bool { av::SampleView v; return sample(sb, &v); });
        for (const char* s : {"_CMSampleBufferGetPresentationTimeStamp", "_CMSampleBufferGetOutputPresentationTimeStamp",
                              "_CMSampleBufferGetDecodeTimeStamp"}) {
            reg("CoreMedia", s, +[](void* sb) -> CMTime {
                av::SampleView v;
                return sample(sb, &v) ? cm_us(v.pts_us) : CMTime{0, 0, 0, 0};  // invalid
            });
        }
        for (const char* s : {"_CMSampleBufferGetDuration", "_CMSampleBufferGetOutputDuration"}) {
            reg("CoreMedia", s, +[](void* sb) -> CMTime {
                av::SampleView v;
                return sample(sb, &v) ? cm_us(v.duration_us) : CMTime{0, 0, 0, 0};
            });
        }
        reg("CoreMedia", "_CMSampleBufferGetTotalSampleSize", +[](void* sb) -> size_t {
            av::SampleView v;
            uint8_t* d = nullptr;
            size_t n = 0;
            return sample(sb, &v) && v.block_buffer && av::block_view(v.block_buffer, &d, &n) ? n : 0;
        });
        // The sound as one interleaved buffer: the AudioBufferList points into the sample's own block buffer, which is
        // handed out retained (Unity's player: one buffer, 16-byte alignment asked for, which a vector of floats has
        // in practice and malloc guarantees).
        reg("CoreMedia", "_CMSampleBufferGetAudioBufferListWithRetainedBlockBuffer",
            +[](void* sb, size_t* size_needed, void* abl, size_t abl_size, void*, void*, uint32_t, void** block_out) -> int32_t {
                constexpr int32_t kArrayTooSmall = -12737, kInvalidSampleData = -12736;
                constexpr size_t kOneBufferList = 24;  // mNumberBuffers (padded), then one AudioBuffer
                if (size_needed) *size_needed = kOneBufferList;
                if (block_out) *block_out = nullptr;
                av::SampleView v;
                uint8_t* data = nullptr;
                size_t bytes = 0;
                if (!sample(sb, &v) || v.video || !av::block_view(v.block_buffer, &data, &bytes)) return kInvalidSampleData;
                if (!abl) return 0;
                if (abl_size < kOneBufferList) return kArrayTooSmall;
                auto* p = static_cast<uint8_t*>(abl);
                const uint32_t one = 1, channels = static_cast<uint32_t>(v.channels), size = static_cast<uint32_t>(bytes);
                std::memcpy(p, &one, 4);
                std::memcpy(p + 8, &channels, 4);
                std::memcpy(p + 12, &size, 4);
                std::memcpy(p + 16, &data, 8);
                if (block_out) {
                    objc::retain_object(static_cast<objc::ObjcObject*>(v.block_buffer));
                    *block_out = v.block_buffer;
                }
                return 0;
            });
        reg("CoreMedia", "_CMBlockBufferGetDataLength", +[](void* bb) -> size_t {
            uint8_t* d = nullptr;
            size_t n = 0;
            return av::block_view(bb, &d, &n) ? n : 0;
        });
        reg("CoreMedia", "_CMBlockBufferCopyDataBytes", +[](void* bb, size_t offset, size_t len, void* dst) -> int32_t {
            uint8_t* d = nullptr;
            size_t n = 0;
            if (!av::block_view(bb, &d, &n) || !dst) return -12702;  // kCMBlockBufferBadCustomBlockSourceErr
            if (offset > n || len > n - offset) return -12706;       // kCMBlockBufferBadOffsetParameterErr
            std::memcpy(dst, d + offset, len);
            return 0;
        });
        reg("CoreMedia", "_CMBlockBufferGetDataPointer", +[](void* bb, size_t offset, size_t* len_at, size_t* total, char** ptr) -> int32_t {
            uint8_t* d = nullptr;
            size_t n = 0;
            if (!av::block_view(bb, &d, &n) || offset > n) return -12706;
            if (len_at) *len_at = n - offset;
            if (total) *total = n;
            if (ptr) *ptr = reinterpret_cast<char*>(d + offset);
            return 0;
        });
    }
    reg("CoreVideo", "_CVPixelBufferGetTypeID", +[]() -> uint64_t { return av::kTypeIdPixelBuffer; });
    reg_str("CoreVideo", "_kCVPixelBufferIOSurfacePropertiesKey", "IOSurfaceProperties");
    reg("CoreVideo", "_CVImageBufferGetEncodedSize", +[](void*) -> CGSizeD { return CGSizeD{}; });
    for (const char* s : {"_NSURLErrorFailingURLPeerTrustErrorKey", "_NSURLErrorFailingURLStringErrorKey", "_NSURLErrorDomain",
                          "_NSUbiquityIdentityDidChangeNotification",
                          "_NSUbiquitousKeyValueStoreDidChangeExternallyNotification",
                          "_NSUbiquitousKeyValueStoreChangedKeysKey", "_NSUbiquitousKeyValueStoreChangeReasonKey",
                          "_NSURLAuthenticationMethodClientCertificate",
                          "_NSMetadataQueryDidUpdateNotification", "_NSMetadataQueryDidFinishGatheringNotification",
                          "_NSMetadataQueryUbiquitousDocumentsScope", "_NSMetadataItemPathKey", "_NSMetadataItemURLKey",
                          "_NSMetadataUbiquitousItemDownloadingErrorKey", "_NSMetadataUbiquitousItemDownloadingStatusDownloaded",
                          "_NSMetadataUbiquitousItemDownloadingStatusCurrent", "_NSMetadataUbiquitousItemDownloadingStatusKey",
                          "_NSMetadataUbiquitousItemIsDownloadingKey", "_NSMetadataUbiquitousItemPercentDownloadedKey",
                          "_NSMetadataUbiquitousItemUploadingErrorKey", "_NSMetadataUbiquitousItemIsUploadedKey",
                          "_NSMetadataUbiquitousItemIsUploadingKey", "_NSMetadataUbiquitousItemPercentUploadedKey"}) {
        reg_str_named("Foundation", s);
    }
    for (const char* s : {"_CHHapticDynamicParameterIDHapticIntensityControl", "_CHHapticEventParameterIDHapticIntensity",
                          "_CHHapticEventTypeHapticContinuous"}) {
        reg_str_named("CoreHaptics", s);
    }
    // CoreAudio's clock is the host clock, in nanoseconds here (mach_absolute_time with a 1/1 timebase).
    reg("CoreAudio", "_AudioGetCurrentHostTime", +[]() -> uint64_t { return darwin_mach_absolute_time(); });
    reg("CoreAudio", "_AudioConvertHostTimeToNanos", +[](uint64_t host) -> uint64_t { return host; });
    reg("CoreAudio", "_AudioHardwareUnload", +[]() -> int32_t { return 0; });
    reg("CoreAudio", "_AudioObjectIsPropertySettable", +[](uint32_t, const void*, uint8_t* settable) -> int32_t {
        if (settable) *settable = 0;
        return 0;
    });
    reg("CoreServices", "_LSRegisterURL", +[](void*, uint8_t) -> int32_t { return 0; });
    reg("CoreServices", "_LSSetDefaultHandlerForURLScheme", +[](void*, void*) -> int32_t {
        UE4_ONCE("LSSetDefaultHandlerForURLScheme", "URL schemes are not registered with a system here: accepted, nothing done");
        return 0;
    });
    // libSystem: processes, users, network interfaces, contexts. Nothing of this exists for a game on a phone.
    reg(sys, "_fork", +[]() -> int {
        UE4_ONCE("fork", "no child processes: -1 (ENOSYS)");
        set_errno_darwin(78);
        return -1;
    });
    reg(sys, "_execlp", +[](const char*, const char*) -> int {
        UE4_ONCE("execlp", "no other programs to run: -1 (ENOENT)");
        set_errno_darwin(2);
        return -1;
    });
    reg(sys, "_waitpid", +[](int, int*, int) -> int {
        set_errno_darwin(10);  // ECHILD: there are no children
        return -1;
    });
    reg(sys, "_if_nametoindex", +[](const char* name) -> unsigned { return ::if_nametoindex(name); });
    reg(sys, "_inet_aton", +[](const char* text, in_addr* out) -> int { return ::inet_aton(text, out); });
    // Android has no /etc/protocols: Bionic's getprotobyname returns NULL for every name, and libwebsockets (EOS SDK)
    // reads ->p_proto of getprotobyname("tcp") unchecked (0.2.20 Palworld: SIGSEGV at 0x10 on 'LibwebsocketsTh').
    // The IANA numbers of the protocols a game can ask for, in Darwin's struct protoent {p_name, p_aliases, p_proto}.
    reg(sys, "_getprotobyname", +[](const char* name) -> void* { return darwin_protoent(name, -1); });
    reg(sys, "_getprotobynumber", +[](int proto) -> void* { return darwin_protoent(nullptr, proto); });
    reg(sys, "_getpwuid", +[](unsigned) -> void* {
        UE4_ONCE("getpwuid", "no user database: NULL");
        return nullptr;
    });
    reg(sys, "_initgroups", +[](const char*, int) -> int { return 0; });
    reg(sys, "_setgid", +[](unsigned) -> int { return 0; });
    reg(sys, "_setuid", +[](unsigned) -> int { return 0; });
    reg(sys, "_proc_pidinfo", +[](int, int flavor, uint64_t, void*, int) -> int {
        UE4_ONCE("proc_pidinfo", "no process information: 0 bytes");
        (void)flavor;
        return 0;
    });
    reg(sys, "_pthread_mutexattr_setpolicy_np", +[](void*, int) -> int { return 0; });  // a fairness hint
    reg(sys, "_sendmsg", +[](int, const void*, int) -> long {
        UE4_ONCE("sendmsg", "not available (the message header differs between the systems): -1 (ENOTSUP)");
        set_errno_darwin(45);
        return -1;
    });
    reg(sys, "_writev", +[](int fd, const iovec* iov, int count) -> long {
        const long n = ::writev(fd, iov, count);  // the same structure on both systems
        if (n < 0) set_errno_darwin(darwin::linux_errno_to_darwin(errno));
        return n;
    });
    reg(sys, "_getcontext", +[](void*) -> int {
        UE4_ONCE("getcontext", "user contexts are not available: -1 (ENOTSUP)");
        set_errno_darwin(45);
        return -1;
    });
    reg(sys, "_setcontext", +[](const void*) -> int {
        set_errno_darwin(45);
        return -1;
    });
    reg(sys, "_makecontext", +[](void*, void (*)(), int) { UE4_ONCE("makecontext", "user contexts are not available: nothing done"); });
    reg(sys, "_removefile", +[](const char* path, void*, uint32_t flags) -> int {
        UE4_ONCE("removefile", "one file or empty folder is removed; a recursive removal is not done");
        using Remove = int (*)(const char*);
        static const Remove remove_fn = reinterpret_cast<Remove>(g_resolver->resolve("libSystem.B.dylib", "_remove", true));
        (void)flags;
        return (remove_fn && path) ? remove_fn(path) : -1;
    });
    reg(sys, "_malloc_zone_from_ptr", +[](const void* p) -> void* { return p ? ue4_malloc_default_zone() : nullptr; });
    // host_info(HOST_BASIC_INFO = 1): processors and memory; other flavors are refused and named in the log.
    reg(sys, "_host_info", +[](uint32_t, int flavor, int32_t* info, uint32_t* count) -> int {
        if (flavor != 1 || !info || !count || *count < 12) {
            UE4_ONCE("host_info", "only HOST_BASIC_INFO is answered: KERN_INVALID_ARGUMENT for another flavor");
            return 4;
        }
        const int cpus = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
        const uint64_t mem = static_cast<uint64_t>(sysconf(_SC_PHYS_PAGES)) * static_cast<uint64_t>(sysconf(_SC_PAGESIZE));
        std::memset(info, 0, 12 * sizeof(int32_t));
        info[0] = cpus;                                           // max_cpus
        info[1] = cpus;                                           // avail_cpus
        info[2] = static_cast<int32_t>(std::min<uint64_t>(mem, 0x7FFFFFFFu));  // memory_size (32 bits; max_mem below)
        info[3] = 0x0100000C;                                     // cpu_type: CPU_TYPE_ARM64
        info[4] = 2;                                              // cpu_subtype: ARM64E-less "ARM64_V8"
        info[6] = cpus;                                           // physical_cpu
        info[7] = cpus;                                           // physical_cpu_max
        info[8] = cpus;                                           // logical_cpu
        info[9] = cpus;                                           // logical_cpu_max
        std::memcpy(&info[10], &mem, sizeof(mem));                // max_mem (64 bits)
        *count = 12;
        return 0;
    });

    // --- libSystem: C library ----------------------------------------------------------------------------------------
    reg(sys, "___isfinitef", +[](float f) -> int { return std::isfinite(f) ? 1 : 0; });
    reg(sys, "_putchar", &::putchar);
    reg(sys, "_inet_addr", &::inet_addr);
    // hostent has the same layout; only AF_INET6 differs (Darwin 30, Linux 10). Lookups are offline-only anyway.
    reg(sys, "_gethostbyname", +[](const char* name) -> hostent* {
        UE4_ONCE("gethostbyname", "host resolver used");
        hostent* h = ::gethostbyname(name);
        if (h && h->h_addrtype == AF_INET6) h->h_addrtype = 30;
        return h;
    });
    reg(sys, "_gethostbyaddr", +[](const void* addr, socklen_t len, int type) -> hostent* {
        UE4_ONCE("gethostbyaddr", "host resolver used");
        hostent* h = ::gethostbyaddr(addr, len, type == 30 ? AF_INET6 : type);
        if (h && h->h_addrtype == AF_INET6) h->h_addrtype = 30;
        return h;
    });
    reg(sys, "_abs", static_cast<int (*)(int)>(&::abs));
    reg(sys, "_bsearch", &::bsearch);
    reg(sys, "_frexpf", static_cast<float (*)(float, int*)>(&::frexpf));
    reg(sys, "_sinhf", static_cast<float (*)(float)>(&::sinhf));
    reg(sys, "_srand", &::srand);
    reg(sys, "_getppid", &ue4_getppid);
    reg(sys, "_pause", &ue4_pause);
    reg(sys, "__Exit", &ue4_exit_now);
    reg(sys, "_flock", &ue4_flock);
    reg(sys, "_mkstemp", &ue4_mkstemp);
    reg(sys, "_getrusage", &ue4_getrusage);
    reg(sys, "_getprogname", &ue4_getprogname);
    reg(sys, "_kill", &ue4_kill);
    reg(sys, "_raise", &ue4_raise);
    reg(sys, "_pthread_kill", &ue4_pthread_kill);
    reg(sys, "_getrlimit", &ue4_getrlimit);
    reg(sys, "_setrlimit", &ue4_setrlimit);
    reg(sys, "_setpriority", &ue4_setpriority);
    reg(sys, "_statfs", &ue4_statfs);
    reg(sys, "_ioctl", &ue4_darwin_ioctl);
    reg(sys, "_tcgetattr", &ue4_tc_enotty);
    reg(sys, "_tcsetattr", +[](int, int, void*) -> int {
        set_errno_darwin(darwin::kDarwinENOTTY);
        return -1;
    });
    reg(sys, "_waitid", &ue4_waitid);
    reg(sys, "_posix_spawn", &ue4_posix_spawn);
    reg(sys, "_posix_spawn_file_actions_init", &ue4_spawn_obj_init);
    reg(sys, "_posix_spawn_file_actions_destroy", &ue4_spawn_ok);
    reg(sys, "_posix_spawn_file_actions_adddup2", &ue4_spawn_ok);
    reg(sys, "_posix_spawn_file_actions_addchdir_np", &ue4_spawn_ok);
    reg(sys, "_posix_spawnattr_init", &ue4_spawn_obj_init);
    reg(sys, "_posix_spawnattr_destroy", &ue4_spawn_ok);
    reg(sys, "_posix_spawnattr_setflags", &ue4_spawn_ok);
    reg(sys, "_setsockopt", &ue4_setsockopt);
    reg(sys, "_getsockopt", &ue4_getsockopt);
    reg(sys, "_getsockname", &ue4_getsockname);
    reg(sys, "_getpeername", &ue4_getpeername);
    reg(sys, "_getnameinfo", &ue4_getnameinfo);
    reg(sys, "_recvmsg", &ue4_recvmsg);
    reg(sys, "_sigaltstack", &ue4_sigaltstack);
    reg(sys, "_pthread_atfork", &ue4_pthread_atfork);
    reg(sys, "_pthread_from_mach_thread_np", &ue4_pthread_from_mach_thread_np);
    reg(sys, "_pthread_getschedparam", &ue4_pthread_getschedparam);
    reg(sys, "_backtrace", &ue4_backtrace);
    reg(sys, "_uuid_generate", &ue4_uuid_generate);
    reg(sys, "_CC_SHA256", &ue4_cc_sha256);
    {
        namespace cc = darwin::cc;
        reg(sys, "_CC_MD4", &cc::md4);
        reg(sys, "_CC_MD4_Init", &cc::md4_init);
        reg(sys, "_CC_MD4_Update", &cc::md4_update);
        reg(sys, "_CC_MD4_Final", &cc::md4_final);
        reg(sys, "_CC_MD5", &cc::md5);
        reg(sys, "_CC_MD5_Init", &cc::md5_init);
        reg(sys, "_CC_MD5_Update", &cc::md5_update);
        reg(sys, "_CC_MD5_Final", &cc::md5_final);
        reg(sys, "_CC_SHA1", &cc::sha1);
        reg(sys, "_CC_SHA1_Init", &cc::sha1_init);
        reg(sys, "_CC_SHA1_Update", &cc::sha1_update);
        reg(sys, "_CC_SHA1_Final", &cc::sha1_final);
        reg(sys, "_CC_SHA224", &cc::sha224);
        reg(sys, "_CC_SHA224_Init", &cc::sha224_init);
        reg(sys, "_CC_SHA224_Update", &cc::sha256_update);
        reg(sys, "_CC_SHA224_Final", &cc::sha224_final);
        reg(sys, "_CC_SHA256_Init", &cc::sha256_init);
        reg(sys, "_CC_SHA256_Update", &cc::sha256_update);
        reg(sys, "_CC_SHA256_Final", &cc::sha256_final);
        reg(sys, "_CC_SHA384", &cc::sha384);
        reg(sys, "_CC_SHA384_Init", &cc::sha384_init);
        reg(sys, "_CC_SHA384_Update", &cc::sha512_update);
        reg(sys, "_CC_SHA384_Final", &cc::sha384_final);
        reg(sys, "_CC_SHA512", &cc::sha512);
        reg(sys, "_CC_SHA512_Init", &cc::sha512_init);
        reg(sys, "_CC_SHA512_Update", &cc::sha512_update);
        reg(sys, "_CC_SHA512_Final", &cc::sha512_final);
    }
    reg(sys, "_OSAtomicEnqueue", &ue4_osatomic_enqueue);
    reg(sys, "_OSAtomicDequeue", &ue4_osatomic_dequeue);
    reg(sys, "_OSSpinLockLock", &ue4_osspinlock_lock);
    reg(sys, "_OSSpinLockUnlock", &ue4_osspinlock_unlock);
    reg(sys, "_OSMemoryBarrier", &ue4_os_memory_barrier);
    for (const char* n : {"_OSAtomicCompareAndSwap32", "_OSAtomicCompareAndSwap32Barrier", "_OSAtomicCompareAndSwapInt",
                          "_OSAtomicCompareAndSwapIntBarrier"}) reg(sys, n, &ue4_osatomic_cas32);
    for (const char* n : {"_OSAtomicCompareAndSwap64", "_OSAtomicCompareAndSwap64Barrier", "_OSAtomicCompareAndSwapLong",
                          "_OSAtomicCompareAndSwapLongBarrier", "_OSAtomicCompareAndSwapPtr", "_OSAtomicCompareAndSwapPtrBarrier"}) {
        reg(sys, n, &ue4_osatomic_cas64);  // long and pointers are 64 bits on arm64
    }
    for (const char* n : {"_OSAtomicAdd32", "_OSAtomicAdd32Barrier"}) reg(sys, n, &ue4_osatomic_add32);
    for (const char* n : {"_OSAtomicAdd64", "_OSAtomicAdd64Barrier"}) reg(sys, n, &ue4_osatomic_add64);
    for (const char* n : {"_OSAtomicIncrement32", "_OSAtomicIncrement32Barrier"}) reg(sys, n, &ue4_osatomic_inc32);
    for (const char* n : {"_OSAtomicDecrement32", "_OSAtomicDecrement32Barrier"}) reg(sys, n, &ue4_osatomic_dec32);
    for (const char* n : {"_OSAtomicIncrement64", "_OSAtomicIncrement64Barrier"}) reg(sys, n, &ue4_osatomic_inc64);
    for (const char* n : {"_OSAtomicDecrement64", "_OSAtomicDecrement64Barrier"}) reg(sys, n, &ue4_osatomic_dec64);
    for (const char* n : {"_OSAtomicOr32", "_OSAtomicOr32Barrier"}) reg(sys, n, &ue4_osatomic_or32);
    for (const char* n : {"_OSAtomicAnd32", "_OSAtomicAnd32Barrier"}) reg(sys, n, &ue4_osatomic_and32);
    for (const char* n : {"_OSAtomicXor32", "_OSAtomicXor32Barrier"}) reg(sys, n, &ue4_osatomic_xor32);
    for (const char* n : {"_OSAtomicOr32Orig", "_OSAtomicOr32OrigBarrier"}) reg(sys, n, &ue4_osatomic_or32_orig);
    for (const char* n : {"_OSAtomicAnd32Orig", "_OSAtomicAnd32OrigBarrier"}) reg(sys, n, &ue4_osatomic_and32_orig);
    for (const char* n : {"_OSAtomicXor32Orig", "_OSAtomicXor32OrigBarrier"}) reg(sys, n, &ue4_osatomic_xor32_orig);
    reg(sys, "__Block_copy", &darwin_Block_copy);
    reg(sys, "__Block_release", &darwin_Block_release);
    reg(sys, "_dispatch_retain", &ue4_dispatch_retain);
    reg(sys, "_dispatch_time", &ue4_dispatch_time);
    reg(sys, "_os_unfair_lock_lock", &ue4_os_unfair_lock_lock);
    reg(sys, "__os_log_internal", &ue4_os_log_internal);
    reg(sys, "__os_log_default", &g_os_log_default);
    reg(sys, "_os_log_create", +[](const char* subsystem, const char* category) -> void* {
        return new OsLogObj{subsystem ? subsystem : "", category ? category : ""};  // os_log objects live for the run
    });
    // Every level but debug is written (the run's log is the only place it can go). OS_LOG_TYPE_DEBUG (2) is off by
    // default on a Mac, so a game there skips building those messages; here it answered "enabled" until 2026-12-08
    // and the game formatted every debug line for nothing (they were then written at Info). On with the Debug log.
    reg(sys, "_os_log_type_enabled", +[](void*, uint8_t type) -> bool {
        return type != 0x02 || ::machlator::min_log_level() == ::machlator::LogLevel::Debug;
    });
    for (const char* n : {"__os_log_impl", "__os_log_error_impl", "__os_log_fault_impl", "__os_log_debug_impl"}) {
        reg(sys, n, +[](void*, void* log, uint8_t type, const char* fmt, const uint8_t* buf, uint32_t size) {
            os_log_emit(log, type, fmt, buf, size);
        });
    }
    reg(sys, "___darwin_check_fd_set_overflow", &ue4_check_fd_set_overflow);
    reg(sys, "_voucher_mach_msg_set", &ue4_voucher_mach_msg_set);
    reg(sys, "_notify_register_dispatch", &ue4_notify_register_dispatch);
    reg(sys, "_notify_cancel", &ue4_notify_cancel);
    reg(sys, "_proc_pidpath", &ue4_proc_pidpath);
    // dyld
    reg(sys, "__dyld_image_count", &ue4_dyld_image_count);
    reg(sys, "__dyld_get_image_header", &ue4_dyld_get_image_header);
    reg(sys, "__dyld_get_image_name", &ue4_dyld_get_image_name);
    reg(sys, "__dyld_register_func_for_add_image", &ue4_dyld_register_add_image);
    reg(sys, "__dyld_register_func_for_remove_image", &ue4_dyld_register_remove_image);
    // IL2CPP (GameAssembly.dylib +0x18d1f8 .. +0x18d2b4, il2cpp::os::Image): the slide of its own image and its
    // __TEXT,__text section, read from the mapped header (addr + slide = where the code is).
    reg(sys, "__dyld_get_image_vmaddr_slide", +[](uint32_t idx) -> intptr_t {
        if (!g_dyld || idx >= g_dyld->image_count()) return 0;
        return g_dyld->image_vmaddr_slide(dyld_public_to_internal(idx));
    });
    reg(sys, "_getsectbynamefromheader_64", +[](const uint8_t* mh, const char* seg, const char* sect) -> const void* {
        if (!mh || !seg || !sect) return nullptr;
        uint32_t magic = 0, ncmds = 0;
        std::memcpy(&magic, mh, 4);
        std::memcpy(&ncmds, mh + 16, 4);
        if (magic != 0xfeedfacfu) return nullptr;
        const uint8_t* p = mh + 32;
        for (uint32_t i = 0; i < ncmds; ++i) {
            uint32_t cmd = 0, size = 0;
            std::memcpy(&cmd, p, 4);
            std::memcpy(&size, p + 4, 4);
            if (cmd == 0x19) {  // LC_SEGMENT_64: section_64 entries of 80 bytes follow the 72-byte command
                uint32_t nsects = 0;
                std::memcpy(&nsects, p + 64, 4);
                for (uint32_t s = 0; s < nsects; ++s) {
                    const uint8_t* sc = p + 72 + 80 * s;
                    if (std::strncmp(reinterpret_cast<const char*>(sc), sect, 16) == 0 &&
                        std::strncmp(reinterpret_cast<const char*>(sc + 16), seg, 16) == 0) {
                        return sc;
                    }
                }
            }
            if (size == 0) break;
            p += size;
        }
        return nullptr;
    });
    // Mach
    reg(sys, "_mach_host_self", &ue4_mach_host_self);
    reg(sys, "_mach_thread_self", &ue4_mach_thread_self);
    reg(sys, "_mach_port_allocate", &ue4_mach_port_allocate);
    reg(sys, "_mach_port_deallocate", &ue4_mach_port_ok2);
    // mach_port_type(task, name, &type): libsteam_api asks it of its ipctool ports (Civilization VI 1.4.6, unresolved
    // until 0.2.89: the type was left unset). Every name here is a port this process holds both rights to.
    reg(sys, "_mach_port_type", +[](uint32_t, uint32_t name, uint32_t* type) -> int {
        if (name == 0 || name == ~0u) return 15;  // KERN_INVALID_NAME
        if (type) *type = 0x30000u;              // MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_RECEIVE
        return 0;
    });
    reg(sys, "_mach_port_insert_right", &ue4_mach_port_ok4);
    reg(sys, "_mach_port_mod_refs", &ue4_mach_port_ok4);
    reg(sys, "_mach_port_move_member", &ue4_mach_port_ok3);
    reg(sys, "_mach_port_request_notification", &ue4_mach_port_request_notification);
    reg(sys, "_mig_get_reply_port", &ue4_mig_get_reply_port);
    reg(sys, "_mig_put_reply_port", &ue4_mig_port_noop);
    reg(sys, "_mig_dealloc_reply_port", &ue4_mig_port_noop);
    reg(sys, "_mach_msg", &ue4_mach_msg);
    reg(sys, "_mach_msg_destroy", &ue4_mach_msg_destroy);
    reg(sys, "_task_get_exception_ports", &ue4_get_exception_ports);
    reg(sys, "_thread_get_exception_ports", &ue4_get_exception_ports);
    reg(sys, "_task_swap_exception_ports", &ue4_swap_exception_ports);
    reg(sys, "_thread_swap_exception_ports", &ue4_swap_exception_ports);
    reg(sys, "_exception_raise", &ue4_kern_failure);
    reg(sys, "_exception_raise_state", &ue4_kern_failure);
    reg(sys, "_exception_raise_state_identity", &ue4_kern_failure);
    reg(sys, "_thread_get_state", &ue4_kern_failure);
    reg(sys, "_thread_suspend", &ue4_kern_failure);
    reg(sys, "_thread_resume", &ue4_kern_failure);
    reg(sys, "_task_threads", &ue4_task_threads);
    reg(sys, "_task_info", &ue4_task_info);
    reg(sys, "_host_statistics", &ue4_host_statistics);
    reg(sys, "_mach_vm_allocate", &ue4_mach_vm_allocate);
    reg(sys, "_mach_vm_deallocate", &ue4_mach_vm_deallocate);
    reg(sys, "_vm_allocate", &ue4_vm_allocate);
    reg(sys, "_vm_deallocate", &ue4_mach_vm_deallocate);
    reg(sys, "_mach_vm_map", &ue4_mach_vm_map);
    reg(sys, "_mach_make_memory_entry_64", &ue4_mach_make_memory_entry_64);
    reg(sys, "_mach_vm_read_overwrite", &ue4_mach_vm_read_overwrite);
    // malloc zones
    reg(sys, "_malloc_create_zone", &ue4_malloc_create_zone);
    reg(sys, "_malloc_default_zone", &ue4_malloc_default_zone);
    reg(sys, "_malloc_destroy_zone", &ue4_malloc_destroy_zone);
    reg(sys, "_malloc_size", &ue4_malloc_size);
    reg(sys, "_malloc_zone_check", &ue4_malloc_zone_check);
    reg(sys, "_malloc_zone_malloc", &zone_malloc);
    reg(sys, "_malloc_zone_free", &zone_free);
    reg(sys, "_malloc_zone_realloc", &zone_realloc);
    reg(sys, "_malloc_zone_memalign", &zone_memalign);
    reg(sys, "_malloc_zone_calloc", &zone_calloc);
    reg(sys, "_malloc_zone_valloc", &zone_valloc);
    // malloc_set_zone_name: the zone keeps its own copy of the name (malloc_get_zone_name, malloc_zone_print read it).
    reg(sys, "_malloc_set_zone_name", +[](DarwinMallocZone* z, const char* name) {
        if (!z) return;
        z->zone_name = name ? strdup(name) : nullptr;  // the old name may be a literal: it is not freed
    });
    reg(sys, "_malloc_get_zone_name", +[](DarwinMallocZone* z) -> const char* { return z ? z->zone_name : nullptr; });
    // malloc_zone_statistics(zone, stats): malloc_statistics_t {blocks_in_use (u32), size_in_use, max_size_in_use,
    // size_allocated}. Every zone here is the process heap, so each answers for the heap (zone NULL = all zones).
    reg(sys, "_malloc_zone_statistics", +[](DarwinMallocZone*, void* stats) {
        if (!stats) return;
        struct MallocStatistics {
            uint32_t blocks_in_use;
            size_t size_in_use, max_size_in_use, size_allocated;
        } s{};
        const struct mallinfo mi = ::mallinfo();
        s.blocks_in_use = static_cast<uint32_t>(mi.ordblks + mi.hblks);
        s.size_in_use = static_cast<size_t>(mi.uordblks) + static_cast<size_t>(mi.hblkhd);
        s.size_allocated = static_cast<size_t>(mi.arena) + static_cast<size_t>(mi.hblkhd);
        static std::atomic<size_t> s_max{0};
        size_t prev = s_max.load();
        while (s.size_in_use > prev && !s_max.compare_exchange_weak(prev, s.size_in_use)) {}
        s.max_size_in_use = std::max(prev, s.size_in_use);
        std::memcpy(stats, &s, sizeof(s));
    });

    // --- CoreFoundation ---------------------------------------------------------------------------------------------
    const char* cf = "CoreFoundation";
    reg(cf, "_CFRunLoopGetCurrent", &ue4_cf_runloop_get_current);
    reg(cf, "_CFRunLoopGetMain", &ue4_cf_runloop_get_main);
    reg(cf, "_CFRunLoopSourceCreate", &ue4_cf_runloop_source_create);
    reg(cf, "_CFRunLoopAddSource", &ue4_cf_runloop_add_source);
    reg(cf, "_CFRunLoopRemoveSource", &ue4_cf_runloop_remove_source);
    reg(cf, "_CFRunLoopSourceSignal", &ue4_cf_runloop_source_signal);
    reg(cf, "_CFRunLoopWakeUp", &ue4_cf_runloop_wakeup);
    reg(cf, "_CFRunLoopCopyCurrentMode", &ue4_cf_runloop_copy_current_mode);
    reg(cf, "_CFRunLoopRunInMode", &ue4_cf_runloop_run_in_mode);
    reg(cf, "_CFRunLoopRun", &cf_runloop_run);
    reg(cf, "_CFRunLoopStop", &cf_runloop_stop);
    reg(cf, "_CFBundleGetMainBundle", &ue4_cf_bundle_get_main);
    reg(cf, "_CFBundleGetValueForInfoDictionaryKey", &ue4_cf_bundle_get_info_value);
    reg(cf, "_CFBundleCopyResourceURL", &ue4_cf_bundle_copy_resource_url);
    reg(cf, "_CFBundleCreate", &ue4_cf_bundle_create);
    reg(cf, "_CFBundleGetFunctionPointerForName", &ue4_cf_bundle_get_function);
    reg(cf, "_CFBundleGetDataPointerForName", &cf_bundle_get_data);
    reg(cf, "_CFBundleLoadExecutable", &cf_bundle_load_executable);
    reg(cf, "_CFBundleLoadExecutableAndReturnError", +[](void* bundle, void** error) -> uint8_t {
        if (error) *error = nullptr;  // the reason is in the "Plugin bundle" / dlopen lines
        return cf_bundle_load_executable(bundle);
    });
    reg(cf, "_CFBundleIsExecutableLoaded", &cf_bundle_is_executable_loaded);
    reg(cf, "_CFURLCopyFileSystemPath", &ue4_cf_url_copy_file_system_path);
    reg(cf, "_CFLocaleCopyCurrent", &ue4_cf_locale_copy_current);
    reg(cf, "_CFLocaleGetValue", &ue4_cf_locale_get_value);
    reg(cf, "_CFUUIDCreate", &ue4_cf_uuid_create);
    reg(cf, "_CFUUIDGetUUIDBytes", &ue4_cf_uuid_get_bytes);

    // --- Foundation / AppKit ----------------------------------------------------------------------------------------
    const char* fnd = "Foundation";
    reg(fnd, "_NSContainsRect", &ue4_ns_contains_rect);
    reg(fnd, "_NSEqualRects", &ue4_ns_equal_rects);
    reg(fnd, "_NSIntersectionRect", &ue4_ns_intersection_rect);
    reg(fnd, "_NSUnionRect", &ue4_ns_union_rect);
    reg(fnd, "_NSHomeDirectory", &ue4_ns_home_directory);
    reg(fnd, "_NSUserName", &ue4_ns_user_name);
    reg(fnd, "_NSStringFromSelector", &ue4_ns_string_from_selector);
    reg(fnd, "_NSSetUncaughtExceptionHandler", &ue4_ns_set_uncaught_exception_handler);
    reg(fnd, "_NSSearchPathForDirectoriesInDomains", &ue4_ns_search_path);
    const char* ak = "AppKit";
    reg(ak, "_NSAccessibilityPostNotification", &ue4_ns_accessibility_noop);
    reg(ak, "_NSAccessibilityPostNotificationWithUserInfo", &ue4_ns_accessibility_noop3);
    reg(ak, "_NSAccessibilityRoleDescription", &ue4_ns_accessibility_role_description);
    reg(ak, "_NSRunInformationalAlertPanel", &ue4_ns_run_informational_alert_panel);

    // --- CoreGraphics -----------------------------------------------------------------------------------------------
    const char* cg = "CoreGraphics";
    reg(cg, "_CGAcquireDisplayFadeReservation", &ue4_cg_acquire_fade);
    reg(cg, "_CGReleaseDisplayFadeReservation", &ue4_cg_ok1);
    reg(cg, "_CGDisplayFade", &ue4_cg_display_fade);
    reg(cg, "_CGColorCreate", &ue4_cg_color_create);
    reg(cg, "_CGColorSpaceCreateDeviceRGB", &ue4_cg_color_space_rgb);
    reg(cg, "_CGCursorIsVisible", &ue4_cg_cursor_is_visible);
    reg(cg, "_CGDisplayHideCursor", &ue4_cg_hide_cursor);
    reg(cg, "_CGDisplayShowCursor", &ue4_cg_show_cursor);
    g_cls_cgcolor = objc::register_class("__CGColor", nsobj, sizeof(CGColorObj));
    reg(cg, "_CGColorCreateSRGB", +[](double r, double g, double b, double a) -> void* {
        const double c[4] = {r, g, b, a};
        return make_cg_color("kCGColorSpaceSRGB", c, 4);
    });
    reg(cg, "_CGColorCreateGenericRGB", +[](double r, double g, double b, double a) -> void* {
        const double c[4] = {r, g, b, a};
        return make_cg_color("kCGColorSpaceGenericRGB", c, 4);
    });
    reg(cg, "_CGColorCreateGenericGray", +[](double gray, double a) -> void* {
        const double c[2] = {gray, a};
        return make_cg_color("kCGColorSpaceGenericGray", c, 2);
    });
    reg(cg, "_CGColorGetComponents", +[](void* c) -> const double* {
        return is_cg_color(c) ? static_cast<CGColorObj*>(c)->comps : nullptr;
    });
    reg(cg, "_CGColorGetNumberOfComponents", +[](void* c) -> size_t {
        return is_cg_color(c) ? static_cast<size_t>(static_cast<CGColorObj*>(c)->count) : 0;
    });
    reg(cg, "_CGColorGetAlpha", +[](void* c) -> double {
        if (!is_cg_color(c)) return 1.0;
        auto* o = static_cast<CGColorObj*>(c);
        return o->count ? o->comps[o->count - 1] : 1.0;
    });
    reg(cg, "_CGColorRelease", +[](void* c) {
        if (c) objc::release_object(static_cast<objc::ObjcObject*>(c));
    });
    reg(cg, "_CGColorRetain", +[](void* c) -> void* {
        if (c) objc::retain_object(static_cast<objc::ObjcObject*>(c));
        return c;
    });
    reg_str_named(cg, "_kCGColorSpaceExtendedLinearSRGB");
    reg_str_named(cg, "_kCGColorSpaceExtendedSRGB");
    reg_str_named(cg, "_kCGColorSpaceDisplayP3");
    // QuartzCore: CAFrameRateRangeDefault {minimum 0, maximum 0, preferred 0} = "the display's rate".
    {
        static float s_frame_rate_range_default[3] = {0.f, 0.f, 0.f};
        reg("QuartzCore", "_CAFrameRateRangeDefault", s_frame_rate_range_default);
        reg("QuartzCore", "_CAFrameRateRangeMake", +[](float mn, float mx, float pref) -> CAFrameRateRangeF {
            return CAFrameRateRangeF{mn, mx, pref};
        });
    }
    reg(cg, "_CGDisplayModeRetain", &ue4_cg_display_mode_retain);
    reg(cg, "_CGDisplayRegisterReconfigurationCallback", &ue4_cg_register_reconfig);
    reg(cg, "_CGDisplayRemoveReconfigurationCallback", &ue4_cg_register_reconfig);
    reg(cg, "_CGDisplayScreenSize", &ue4_cg_display_screen_size);
    reg(cg, "_CGDisplaySetDisplayMode", &ue4_cg_display_set_mode);
    reg(cg, "_CGFontCreateWithFontName", &ue4_cg_null1);
    reg(cg, "_CGFontCopyTableTags", &ue4_cg_null1);
    reg(cg, "_CGFontCopyTableForTag", &ue4_cg_null2);
    reg(cg, "_CGSessionCopyCurrentDictionary", &ue4_cg_session_dict);

    // --- CoreVideo --------------------------------------------------------------------------------------------------
    const char* cv = "CoreVideo";
    reg(cv, "_CVDisplayLinkCreateWithActiveCGDisplays", &ue4_cv_display_link_create);
    reg(cv, "_CVDisplayLinkSetOutputCallback", &ue4_cv_display_link_set_callback);
    reg(cv, "_CVDisplayLinkStart", &ue4_cv_display_link_start);
    reg(cv, "_CVDisplayLinkStop", &ue4_cv_display_link_stop);
    reg(cv, "_CVDisplayLinkRelease", &ue4_cv_release);
    reg(cv, "_CVDisplayLinkGetActualOutputVideoRefreshPeriod", &ue4_cv_display_link_period);
    reg(cv, "_CVDisplayLinkCreateWithCGDisplay", &cv_display_link_create_with_display);
    reg(cv, "_CVDisplayLinkGetNominalOutputVideoRefreshPeriod", &cv_display_link_nominal_period);
    reg(cv, "_CVDisplayLinkGetCurrentCGDisplay", &ue4_cv_display_link_get_display);
    reg(cv, "_CVDisplayLinkSetCurrentCGDisplay", &ue4_cv_display_link_set_display);
    reg(cv, "_CVMetalTextureCacheCreate", &av::metal_texture_cache_create);
    reg(cv, "_CVMetalTextureCacheCreateTextureFromImage", &av::metal_texture_from_image);
    reg(cv, "_CVMetalTextureCacheFlush", &av::metal_texture_cache_flush);
    reg(cv, "_CVMetalTextureGetTexture", &av::metal_texture_of);
    // Pixel buffers of AVPlayerItemVideoOutput (frameworks/av_media): NV12 (plane 0 luma, plane 1 CbCr) or BGRA (not
    // planar), as the output was asked for. Anything else (no other source of pixel buffers here) reads as an empty one.
    static auto view = +[](const void* pb) -> av::PixelBufferView {
        av::PixelBufferView v;
        av::pixel_buffer_view(pb, &v);
        return v;
    };
    reg(cv, "_CVPixelBufferGetBytesPerRow", +[](const void* pb) -> size_t { return view(pb).stride[0]; });
    reg(cv, "_CVPixelBufferGetHeight", +[](const void* pb) -> size_t { return size_t(view(pb).height); });
    reg(cv, "_CVPixelBufferGetWidth", +[](const void* pb) -> size_t { return size_t(view(pb).width); });
    reg(cv, "_CVPixelBufferGetHeightOfPlane", +[](const void* pb, size_t i) -> size_t {
        const av::PixelBufferView v = view(pb);
        return i < size_t(v.planes) ? size_t(v.plane_height[i]) : 0;
    });
    reg(cv, "_CVPixelBufferGetWidthOfPlane", +[](const void* pb, size_t i) -> size_t {
        const av::PixelBufferView v = view(pb);
        return i < size_t(v.planes) ? size_t(v.plane_width[i]) : 0;
    });
    reg(cv, "_CVPixelBufferGetBytesPerRowOfPlane", +[](const void* pb, size_t i) -> size_t {
        const av::PixelBufferView v = view(pb);
        return i < size_t(v.planes) ? v.stride[i] : 0;
    });
    reg(cv, "_CVPixelBufferGetBaseAddressOfPlane", +[](const void* pb, size_t i) -> void* {
        const av::PixelBufferView v = view(pb);
        return i < size_t(v.planes) ? v.base[i] : nullptr;
    });
    reg(cv, "_CVPixelBufferGetBaseAddress", +[](const void* pb) -> void* { return view(pb).base[0]; });
    reg(cv, "_CVPixelBufferGetPlaneCount", +[](const void* pb) -> size_t { return size_t(view(pb).planes); });
    reg(cv, "_CVPixelBufferIsPlanar", +[](const void* pb) -> bool { return view(pb).planes != 0; });
    reg(cv, "_CVPixelBufferGetPixelFormatType", +[](const void* pb) -> uint32_t { return view(pb).format; });
    reg(cv, "_CVPixelBufferGetDataSize", +[](const void* pb) -> size_t { return view(pb).bytes; });
    // The pictures are in memory the CPU reads: locking has nothing to do (kCVReturnSuccess; kCVReturnInvalidArgument
    // for a buffer that is not one).
    reg(cv, "_CVPixelBufferLockBaseAddress", +[](const void* pb, uint64_t) -> int32_t { return view(pb).base[0] ? 0 : -6661; });
    reg(cv, "_CVPixelBufferUnlockBaseAddress", +[](const void* pb, uint64_t) -> int32_t { return view(pb).base[0] ? 0 : -6661; });
    reg(cv, "_CVPixelBufferRelease", &ue4_cv_release);
    reg(cv, "_CVBufferRelease", &ue4_cv_release);
    reg(cv, "_CVPixelBufferRetain", +[](void* pb) -> void* { if (pb) objc::retain_object(static_cast<objc::ObjcObject*>(pb)); return pb; });
    reg(cv, "_CVBufferRetain", +[](void* pb) -> void* { if (pb) objc::retain_object(static_cast<objc::ObjcObject*>(pb)); return pb; });

    // --- IOKit ------------------------------------------------------------------------------------------------------
    const char* io = "IOKit";
    // IOHIDManager / Device / Element / Value / Queue: iokit_hid.cpp, the virtual gamepad as a HID game pad. Until
    // 0.3.28 the managers here never had a device ("controllers come through GameController"): The Long Dark (Unity's
    // player and Rewired look for pads only with IOHIDManager) never saw the pad.
    register_iokit_hid(resolver);
    // IORegisterForSystemPower: no sleep / wake notifications on Android; MACH_PORT_NULL is IOKit's "failed" answer.
    reg(io, "_IORegisterForSystemPower", +[](void*, void** port_ref, void*, uint32_t* notifier) -> uint32_t {
        UE4_ONCE("IORegisterForSystemPower", "no sleep / wake notifications here: MACH_PORT_NULL (failure)");
        if (port_ref) *port_ref = nullptr;
        if (notifier) *notifier = 0;
        return 0;
    });
    reg(io, "_IONotificationPortGetRunLoopSource", &ue4_io_null1);
    reg(io, "_IOHIDGetAccelerationWithKey", &ue4_iohid_accel);
    reg(io, "_IOHIDSetAccelerationWithKey", &ue4_iohid_set_accel);
    reg(io, "_IOMasterPort", &ue4_io_master_port);
    reg(io, "_IOPMAssertionCreateWithName", &ue4_iopm_assertion_create);
    reg(io, "_IOPMAssertionCreateWithDescription", &ue4_iopm_assertion_create_desc);
    reg(io, "_IOPMAssertionRelease", &ue4_iopm_assertion_release);
    reg(io, "_IOPSCopyPowerSourcesInfo", &ue4_iops_copy_info);
    reg(io, "_IOPSCopyPowerSourcesList", &ue4_iops_copy_list);
    reg(io, "_IOPSGetPowerSourceDescription", &ue4_iops_get_description);
    reg(io, "_IORegistryEntryCreateCFProperties", &ue4_io_registry_create_properties);
    reg(io, "_IORegistryEntrySearchCFProperty", &ue4_io_registry_search_property);
    reg(io, "_IOServiceMatching", &ue4_io_service_matching);
    reg(io, "_IOBSDNameMatching", &ue4_io_bsd_name_matching);
    reg(io, "_IORegistryEntryCreateCFProperty", &ue4_io_registry_create_property);
    reg(io, "_IOServiceGetMatchingServices", &ue4_io_service_get_matching_services);
    reg(io, "_IOIteratorNext", &ue4_io_iterator_next);
    reg(io, "_IOObjectRelease", &ue4_io_object_release);
    reg(io, "_IOObjectRetain", &io_object_retain);
    reg(io, "_IOObjectGetClass", &io_object_get_class);
    reg(io, "_IOObjectConformsTo", &io_object_conforms_to);
    reg(io, "_IOObjectIsEqualTo", &io_object_is_equal_to);
    reg(io, "_IORegistryEntryGetName", &io_registry_entry_get_name);
    reg(io, "_IORegistryEntryGetPath", &io_registry_entry_get_path);
    reg(io, "_IORegistryEntryGetParentEntry", &io_registry_entry_get_parent);
    reg(io, "_IORegistryEntryGetChildIterator", &ue4_io_registry_child_iterator);
    reg(io, "_IORegistryEntryGetRegistryEntryID", &ue4_io_registry_entry_id);
    reg(io, "_IOServiceOpen", &ue4_io_service_open);
    reg(io, "_KextManagerCopyLoadedKextInfo", &ue4_io_null2);
    reg(io, "_KextManagerCreateURLForBundleIdentifier", &ue4_io_null2);

    // --- Carbon / CoreServices --------------------------------------------------------------------------------------
    reg("Carbon", "_TISCopyCurrentKeyboardLayoutInputSource", &ue4_tis_copy_current_layout);
    reg("Carbon", "_TISCopyCurrentKeyboardInputSource", &ue4_tis_copy_current_layout);
    reg("Carbon", "_TISCopyCurrentASCIICapableKeyboardLayoutInputSource", &ue4_tis_copy_current_layout);
    reg("Carbon", "_TISGetInputSourceProperty", &ue4_tis_get_property);
    reg("Carbon", "_LMGetKbdType", &ue4_lm_get_kbd_type);
    reg("CoreServices", "_UCKeyTranslate", &ue4_uc_key_translate);

    // --- CoreMedia / MediaToolbox / Security --------------------------------------------------------------------------
    reg("CoreMedia", "_CMTimeMakeWithSeconds", &ue4_cm_time_make_with_seconds);
    reg("CoreMedia", "_CMTimeGetSeconds", &ue4_cm_time_get_seconds);
    reg("CoreMedia", "_CMFormatDescriptionGetExtensions", &ue4_cm_null1);
    // Format descriptions of a movie's tracks from the AVFoundation shim (frameworks/av_media).
    reg("CoreMedia", "_CMFormatDescriptionGetMediaSubType", +[](const void* fd) -> uint32_t {
        const auto* d = av::format_description(fd);
        return d ? d->fourcc : 0u;
    });
    reg("CoreMedia", "_CMFormatDescriptionGetMediaType", +[](const void* fd) -> uint32_t {
        const auto* d = av::format_description(fd);
        return !d ? 0u : d->video ? 0x76696465u /* 'vide' */ : 0x736f756eu /* 'soun' */;
    });
    // No extension is known (a pixel aspect ratio other than 1:1 would be one): NULL, CoreMedia's answer for "not there".
    reg("CoreMedia", "_CMFormatDescriptionGetExtension", +[](const void*, const void*) -> const void* { return nullptr; });
    struct VideoDimensions {
        int32_t width, height;
    };
    reg("CoreMedia", "_CMVideoFormatDescriptionGetDimensions", +[](const void* fd) -> VideoDimensions {
        const auto* d = av::format_description(fd);
        return d && d->video ? VideoDimensions{d->width, d->height} : VideoDimensions{0, 0};
    });
    reg("CoreMedia", "_CMVideoFormatDescriptionGetPresentationDimensions", +[](const void* fd, bool, bool) -> CGSizeD {
        const auto* d = av::format_description(fd);
        CGSizeD s{};
        if (d && d->video) s = CGSizeD{static_cast<double>(d->width), static_cast<double>(d->height)};
        return s;
    });
    reg("CoreMedia", "_CMAudioFormatDescriptionGetStreamBasicDescription", +[](const void* fd) -> const void* {
        const auto* d = av::format_description(fd);
        return d && !d->video ? &d->audio.asbd : nullptr;
    });
    reg("CoreMedia", "_CMAudioFormatDescriptionGetRichestDecodableFormat", +[](const void* fd) -> const void* {
        const auto* d = av::format_description(fd);
        return d && !d->video ? &d->audio : nullptr;
    });
    reg("MediaToolbox", "_MTAudioProcessingTapCreate", &av::audio_tap_create);
    reg("MediaToolbox", "_MTAudioProcessingTapGetSourceAudio", &av::audio_tap_source_audio);
    reg("MediaToolbox", "_MTAudioProcessingTapGetStorage", &av::audio_tap_storage);
    const char* sec = "Security";
    // The signature of a file against the running program's own (Path of Exile's updater: SecStaticCodeCreateWithPath of
    // its new version, SecCodeCopySelf, its designated requirement, then the check). Read and checked here; a requirement
    // written as text is not understood (SecRequirementCreateWithString stays unimplemented, its text is logged).
    reg(sec, "_SecStaticCodeCreateWithPath", &sec_static_code_create);
    reg(sec, "_SecRequirementCreateWithString", &sec_requirement_create);
    reg(sec, "_SecStaticCodeCheckValidityWithErrors", &sec_static_check_with_errors);
    reg(sec, "_SecStaticCodeCheckValidity", &sec_static_check);
    reg(sec, "_SecCodeCheckValidity", &sec_code_check);
    reg(sec, "_SecCodeCheckValidityWithErrors", &sec_code_check_with_errors);
    reg(sec, "_SecCodeCopySelf", &sec_code_copy_self);
    reg(sec, "_SecCodeCopyDesignatedRequirement", &sec_copy_requirement);
    reg(sec, "_SecKeyCopyAttributes", &ue4_sec_null1);
    reg(sec, "_SecKeyCopyExternalRepresentation", &ue4_sec_null2);
    reg(sec, "_SecPolicyCreateBasicX509", &ue4_sec_policy_basic);
    reg(sec, "_SecTrustCreateWithCertificates", &ue4_sec_trust_create);
    reg(sec, "_SecTrustEvaluateWithError", &ue4_sec_trust_evaluate);
    // Keychain identities and the CDSA (CSSM) key API. Control's libCoherentGTCore.dylib (the UI's WebKit) imports them
    // for two paths only (who calls what: tools in docs/control_unresolved_imports.txt): WebCore's
    // signedPublicKeyAndChallengeString (the HTML <keygen> element: SecKeyCreatePair, SecAsn1*, CSSM_*,
    // SecTrustedApplicationCreateFromPath, SecAccessCopySelectedACLList) and curl's SecureTransport client
    // certificate (_darwinssl_connect_common -> SecPKCS12Import). The game's interface has no <keygen> and no client
    // certificate, and Android has no keychain to make or import a key into: each call fails as macOS does when the
    // keychain or the operation is not available, with a log line naming the caller.
    constexpr int32_t kErrSecUnimplemented = -4, kErrSecNotAvailable = -25291;
    reg(sec, "_SecPKCS12Import", +[](const void*, const void*, void** items) -> int32_t {
        UE4_ONCE("SecPKCS12Import", "no keychain to import an identity into: errSecNotAvailable");
        if (items) *items = nullptr;
        return kErrSecNotAvailable;
    });
    reg(sec, "_SecKeyCreatePair", +[](void*, uint32_t, uint32_t, uint64_t, uint32_t, uint32_t, uint32_t, uint32_t, void*,
                                      void** pub, void** priv) -> int32_t {
        UE4_ONCE("SecKeyCreatePair", "no keychain to keep a key pair in: errSecNotAvailable");
        if (pub) *pub = nullptr;
        if (priv) *priv = nullptr;
        return kErrSecNotAvailable;
    });
    reg(sec, "_SecTrustedApplicationCreateFromPath", +[](const char*, void** app) -> int32_t {
        UE4_ONCE("SecTrustedApplicationCreateFromPath", "no keychain access control: errSecNotAvailable");
        if (app) *app = nullptr;
        return kErrSecNotAvailable;
    });
    reg(sec, "_SecAccessCopySelectedACLList", +[](const void*, uint32_t, void** list) -> int32_t {
        UE4_ONCE("SecAccessCopySelectedACLList", "no keychain access control: errSecNotAvailable");
        if (list) *list = nullptr;
        return kErrSecNotAvailable;
    });
    // Keys only SecKeyCreatePair makes (it makes none): nothing to answer about.
    reg(sec, "_SecKeyGetCSPHandle", +[](const void*, uint64_t* csp) -> int32_t {
        UE4_ONCE("SecKeyGetCSPHandle", "no CSSM key here: errSecUnimplemented");
        if (csp) *csp = 0;
        return kErrSecUnimplemented;
    });
    reg(sec, "_SecKeyGetCSSMKey", +[](const void*, const void** key) -> int32_t {
        UE4_ONCE("SecKeyGetCSSMKey", "no CSSM key here: errSecUnimplemented");
        if (key) *key = nullptr;
        return kErrSecUnimplemented;
    });
    reg(sec, "_SecKeyGetCredentials", +[](const void*, uint32_t, uint32_t, const void** cred) -> int32_t {
        UE4_ONCE("SecKeyGetCredentials", "no CSSM key here: errSecUnimplemented");
        if (cred) *cred = nullptr;
        return kErrSecUnimplemented;
    });
    // SecAsn1Coder: what <keygen> encodes its signed public key with. The coder is not made, so nothing reaches the
    // encode / decode calls; they fail too if called with one.
    reg(sec, "_SecAsn1CoderCreate", +[](void** coder) -> int32_t {
        UE4_ONCE("SecAsn1CoderCreate", "ASN.1 coder for <keygen> not available: errSecUnimplemented");
        if (coder) *coder = nullptr;
        return kErrSecUnimplemented;
    });
    reg(sec, "_SecAsn1CoderRelease", +[](void*) -> int32_t { return 0; });
    reg(sec, "_SecAsn1DecodeData", +[](void*, const void*, const void*, void*) -> int32_t { return kErrSecUnimplemented; });
    reg(sec, "_SecAsn1EncodeItem", +[](void*, const void*, const void*, void*) -> int32_t { return kErrSecUnimplemented; });
    // The ASN.1 templates of Security's SecAsn1Templates.h (SecAsn1Template: kind, offset, sub-template, size).
    {
        struct Asn1Template {
            uint32_t kind;
            uint32_t offset;
            const void* sub;
            uint32_t size;
        };
        constexpr uint32_t kSeq = 0x30, kOid = 0x06, kBitString = 0x03, kIa5 = 0x16, kOptional = 0x100, kAny = 0x400,
                           kInline = 0x800;
        static const Asn1Template s_ia5[] = {{kIa5, 0, nullptr, 16 /* sizeof(SecAsn1Item) */}, {0, 0, nullptr, 0}};
        static const Asn1Template s_alg_id[] = {{kSeq, 0, nullptr, 32 /* SecAsn1AlgId */},
                                                {kOid, 0, nullptr, 0},
                                                {kOptional | kAny, 16, nullptr, 0},
                                                {0, 0, nullptr, 0}};
        static const Asn1Template s_spki[] = {{kSeq, 0, nullptr, 48 /* SecAsn1PubKeyInfo */},
                                              {kInline, 0, s_alg_id, 0},
                                              {kBitString, 32, nullptr, 0},
                                              {0, 0, nullptr, 0}};
        reg(sec, "_kSecAsn1IA5StringTemplate", const_cast<Asn1Template*>(s_ia5));
        reg(sec, "_kSecAsn1AlgorithmIDTemplate", const_cast<Asn1Template*>(s_alg_id));
        reg(sec, "_kSecAsn1SubjectPublicKeyInfoTemplate", const_cast<Asn1Template*>(s_spki));
        // CSSMOID_MD5WithRSA: CSSM_OID {Length, Data} of 1.2.840.113549.1.1.4.
        static const uint8_t s_md5rsa_bytes[] = {0x2a, 0x86, 0x48, 0x86, 0xf7, 0x0d, 0x01, 0x01, 0x04};
        struct CssmData {
            size_t length;
            const uint8_t* data;
        };
        static CssmData s_md5rsa = {sizeof(s_md5rsa_bytes), s_md5rsa_bytes};
        reg(sec, "_CSSMOID_MD5WithRSA", &s_md5rsa);
    }
    reg_str(sec, "_kSecImportExportPassphrase", "passphrase");
    // CSSM (CDSA): no cryptographic service provider here. The memory functions are real (what CSSM hands its callers
    // for freeing what it allocated); every context and key operation fails with "not implemented".
    reg(sec, "_CSSM_GetAPIMemoryFunctions", +[](uint64_t, void** funcs) -> uint32_t {
        if (!funcs) return static_cast<uint32_t>(-50);  // errSecParam
        funcs[0] = reinterpret_cast<void*>(+[](size_t n, void*) -> void* { return std::malloc(n); });
        funcs[1] = reinterpret_cast<void*>(+[](void* p, void*) { std::free(p); });
        funcs[2] = reinterpret_cast<void*>(+[](void* p, size_t n, void*) -> void* { return std::realloc(p, n); });
        funcs[3] = reinterpret_cast<void*>(+[](uint32_t num, size_t n, void*) -> void* { return std::calloc(num, n); });
        funcs[4] = nullptr;  // AllocRef
        return 0;
    });
    for (const char* name : {"_CSSM_CSP_CreateSignatureContext", "_CSSM_CSP_CreateSymmetricContext", "_CSSM_DeleteContext",
                             "_CSSM_FreeKey", "_CSSM_SignData", "_CSSM_UpdateContextAttributes", "_CSSM_WrapKey"}) {
        reg(sec, name, +[]() -> uint32_t {
            UE4_ONCE("CSSM", "no CSSM cryptographic service provider: errSecUnimplemented (every CSSM_* call)");
            return static_cast<uint32_t>(kErrSecUnimplemented);
        });
    }

    // --- AudioToolbox / CoreAudio: what the shared audio shim does not cover ---------------------------------------
    const char* at = "AudioToolbox";
    reg(at, "_AUGraphDisconnectNodeInput", &ue4_au_ok3);
    reg(at, "_AUGraphRemoveNode", &ue4_au_ok2);
    reg(at, "_AUGraphUpdate", &ue4_au_graph_update);
    reg(at, "_AudioComponentRegister", &ue4_audio_component_register);
    reg(at, "_AudioConverterNew", &ue4_audio_converter_new);
    reg(at, "_AudioConverterDispose", &ue4_au_ok1);
    reg(at, "_AudioConverterReset", &ue4_au_ok1);
    reg(at, "_AudioConverterFillComplexBuffer", &ue4_audio_converter_fill);
    reg(at, "_AudioUnitRender", &ue4_audio_unit_render);
    const char* ca = "CoreAudio";
    reg(ca, "_AudioDeviceCreateIOProcID", &ue4_audio_device_create_ioproc);
    reg(ca, "_AudioDeviceDestroyIOProcID", &ue4_audio_device_ok2);
    reg(ca, "_AudioDeviceStart", &ue4_audio_device_ok2);
    reg(ca, "_AudioDeviceStop", &ue4_audio_device_ok2);
    reg(ca, "_AudioObjectHasProperty", &ue4_audio_object_has_property);
    reg(ca, "_AudioObjectAddPropertyListener", &ue4_audio_object_listener);
    reg(ca, "_AudioObjectRemovePropertyListener", &ue4_audio_object_listener);

    // --- Steam API --------------------------------------------------------------------------------------------------
    // Steam mode (the launcher's per-game choice, steam_bridge.cpp): the game's own libsteam_api.dylib is mapped and
    // talks to Valve's Android client. Otherwise the offline shim below stands in for it.
    if (!register_steam_bridge(resolver, dyld)) {
    dyld.add_host_provided_dylib("libsteam_api.dylib");
    const char* st = "libsteam_api.dylib";
    reg(st, "_SteamAPI_RestartAppIfNecessary", &ue4_steam_restart_app);
    reg(st, "_SteamAPI_Init", &ue4_steam_init);
    reg(st, "_SteamInternal_SteamAPI_Init", &ue4_steam_internal_init);
    reg(st, "_SteamAPI_Shutdown", &ue4_steam_void);
    reg(st, "_SteamAPI_RunCallbacks", &ue4_steam_void);
    reg(st, "_SteamAPI_RegisterCallback", &ue4_steam_void2);
    reg(st, "_SteamAPI_UnregisterCallback", &ue4_steam_void1);
    reg(st, "_SteamAPI_GetHSteamUser", &ue4_steam_drm_handle);
    // Steamworks.NET's flat API before / around init (handles 0 = none, as the real library returns without Steam).
    reg(st, "_SteamAPI_IsSteamRunning", &ue4_steam_is_running);
    reg(st, "_SteamAPI_InitSafe", &ue4_steam_init);
    reg(st, "_SteamAPI_InitFlat", &ue4_steam_init_flat);
    reg(st, "_SteamAPI_GetHSteamPipe", &ue4_steam_drm_handle);
    reg(st, "_SteamGameServer_GetHSteamPipe", &ue4_steam_zero);
    reg(st, "_SteamAPI_ReleaseCurrentThreadMemory", &ue4_steam_void);
    reg(st, "_SteamAPI_SetTryCatchCallbacks", &ue4_steam_void1);
    reg(st, "_SteamAPI_RegisterCallResult", &ue4_steam_void_ptr_u64);
    reg(st, "_SteamAPI_UnregisterCallResult", &ue4_steam_void_ptr_u64);
    reg(st, "_SteamAPI_ManualDispatch_Init", &ue4_steam_void);
    reg(st, "_SteamAPI_ManualDispatch_RunFrame", &ue4_steam_void_pipe);
    reg(st, "_SteamAPI_ManualDispatch_GetNextCallback", &ue4_steam_no_callback);
    reg(st, "_SteamAPI_ManualDispatch_FreeLastCallback", &ue4_steam_void_pipe);
    reg(st, "_SteamAPI_ManualDispatch_GetAPICallResult", &ue4_steam_no_call_result);
    reg(st, "_SteamClient", &ue4_steam_drm_iface);
    reg(st, "_SteamInternal_CreateInterface", &ue4_steam_drm_iface1);
    reg(st, "_SteamGameServer_BSecure", &ue4_steam_false);
    reg(st, "_SteamGameServer_GetSteamID", &ue4_steam_zero64);
    reg(st, "_SteamGameServer_GetHSteamUser", &ue4_steam_zero);
    reg(st, "_SteamGameServer_RunCallbacks", &ue4_steam_void);
    reg(st, "_SteamGameServer_Shutdown", &ue4_steam_void);
    reg(st, "_SteamInternal_ContextInit", &ue4_steam_context_init);
    reg(st, "_SteamInternal_FindOrCreateUserInterface", &ue4_steam_drm_iface2);
    reg(st, "_SteamInternal_FindOrCreateGameServerInterface", &ue4_steam_drm_iface2);
    reg(st, "_SteamInternal_GameServer_Init", &ue4_steam_false4);
    // DRM-free: global interface accessors (Steamworks.NET checks these after init).
    reg(st, "_SteamUser", &ue4_steam_drm_iface);
    reg(st, "_SteamFriends", &ue4_steam_drm_iface);
    reg(st, "_SteamUtils", &ue4_steam_drm_iface);
    reg(st, "_SteamMatchmaking", &ue4_steam_drm_iface);
    reg(st, "_SteamUserStats", &ue4_steam_drm_iface);
    reg(st, "_SteamApps", &ue4_steam_drm_iface);
    reg(st, "_SteamNetworking", &ue4_steam_drm_iface);
    reg(st, "_SteamRemoteStorage", &ue4_steam_drm_iface);
    reg(st, "_SteamScreenshots", &ue4_steam_drm_iface);
    reg(st, "_SteamHTTP", &ue4_steam_drm_iface);
    reg(st, "_SteamController", &ue4_steam_drm_iface);
    reg(st, "_SteamUGC", &ue4_steam_drm_iface);
    reg(st, "_SteamMusic", &ue4_steam_drm_iface);
    reg(st, "_SteamInput", &ue4_steam_drm_iface);
    // DRM-free: the flat ISteamClient accessors CSteamAPIContext.Init() resolves, one per interface. Init() stops at
    // the first one it cannot find, so the whole set is registered (the game only uses the ones it actually calls).
    reg(st, "_SteamAPI_ISteamClient_GetISteamUser", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamFriends", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamUtils", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamMatchmaking", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamMatchmakingServers", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamUserStats", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamApps", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamNetworking", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamRemoteStorage", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamScreenshots", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamHTTP", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamController", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamUGC", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamAppList", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamMusic", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamMusicRemote", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamHTMLSurface", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamInventory", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamVideo", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamParentalSettings", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamInput", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamParties", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamRemotePlay", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_GetISteamGameSearch", &ue4_steam_drm_client_iface);
    reg(st, "_SteamAPI_ISteamClient_SetWarningMessageHook", &ue4_steam_drm_void_v);  // debug hook: ignored
    // DRM-free: Steamworks.NET flat API stubs (the first functions called after successful init).
    reg(st, "_SteamAPI_ISteamUserStats_RequestCurrentStats", &ue4_steam_drm_true_v);
    reg(st, "_SteamAPI_ISteamUser_GetSteamID", &ue4_steam_drm_steamid);
    reg(st, "_SteamAPI_ISteamUser_BLoggedOn", &ue4_steam_drm_true_v);
    reg(st, "_SteamAPI_ISteamUser_GetAuthSessionTicket", &ue4_steam_drm_auth_ticket);
    reg(st, "_SteamAPI_ISteamFriends_GetPersonaName", &ue4_steam_drm_name);
    reg(st, "_SteamAPI_ISteamFriends_SetRichPresence", &ue4_steam_drm_set_rich);
    reg(st, "_SteamAPI_ISteamFriends_GetFriendCount", &ue4_steam_drm_zero_v);
    reg(st, "_SteamAPI_ISteamApps_GetCurrentGameLanguage", &ue4_steam_drm_lang);
    reg(st, "_SteamAPI_ISteamApps_BIsSubscribed", &ue4_steam_drm_true_v);
    reg(st, "_SteamAPI_ISteamApps_BIsSubscribedApp", &ue4_steam_drm_true_v);
    reg(st, "_SteamAPI_ISteamApps_GetDLCCount", &ue4_steam_drm_zero_v);
    reg(st, "_SteamAPI_ISteamUtils_GetAppID", &ue4_steam_drm_zero_v);
    reg(st, "_SteamAPI_ISteamUtils_IsSteamRunningOnSteamDeck", &ue4_steam_drm_false_v);
    // Not in Big Picture mode. Valheim asks on every click into a text field and when it is submitted
    // (GuiInputField.VirtualKeyboardAvailable): without the export Mono threw EntryPointNotFoundException out of the
    // click handler, so the field did not take the click (log 2026-12-13 022054).
    reg(st, "_SteamAPI_ISteamUtils_IsSteamInBigPictureMode", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamUserStats_GetStat", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamUserStats_SetStat", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamUserStats_StoreStats", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamUserStats_GetAchievement", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamUserStats_SetAchievement", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamRemoteStorage_FileWrite", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamRemoteStorage_FileRead", &ue4_steam_drm_zero_vi);
    reg(st, "_SteamAPI_ISteamRemoteStorage_FileExists", &ue4_steam_drm_false_v);
    // Cloud off (local saves): SteamCloud.IsEnabled -> FileHelpers.CloudStorageSupportedAndEnabled decides the save path
    // in PlatformInitializer.InitializeSaveDataStorage(); an unresolved accessor there aborted platform init (black screen).
    reg(st, "_SteamAPI_ISteamRemoteStorage_IsCloudEnabledForAccount", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamRemoteStorage_IsCloudEnabledForApp", &ue4_steam_drm_false_v);
    reg(st, "_SteamAPI_ISteamRemoteStorage_BeginFileWriteBatch", &ue4_steam_drm_true_v);
    reg(st, "_SteamAPI_ISteamRemoteStorage_EndFileWriteBatch", &ue4_steam_drm_true_v);
    // SteamManager.Awake() calls this right after init; offline -> availability "unknown" (0), no auth attempted.
    reg(st, "_SteamAPI_ISteamNetworkingSockets_InitAuthentication", &ue4_steam_drm_zero_v);
    }

    // --- Run loops and threads --------------------------------------------------------------------------------------
    g_cls_runloop = objc::lookup_class("NSRunLoop");
    if (!g_cls_runloop) g_cls_runloop = objc::register_class("NSRunLoop", nsobj);
    g_main_rl = new_run_loop(true);
    set_main_run_loop_extra_tick(&main_loop_extra_tick);
    objc::register_class_method(g_cls_runloop, "currentRunLoop", reinterpret_cast<objc::IMP>(&nsrl_current));
    objc::register_class_method(g_cls_runloop, "mainRunLoop", reinterpret_cast<objc::IMP>(&nsrl_main));
    objc::register_method(g_cls_runloop, "getCFRunLoop", reinterpret_cast<objc::IMP>(&nsrl_get_cf));
    objc::register_method(g_cls_runloop, "runMode:beforeDate:", reinterpret_cast<objc::IMP>(&nsrl_run_mode_before_date));
    objc::register_method(g_cls_runloop, "run", reinterpret_cast<objc::IMP>(&nsrl_run));
    objc::register_method(g_cls_runloop, "currentMode", reinterpret_cast<objc::IMP>(&nsrl_current_mode));

    g_cls_nsthread = objc::lookup_class("NSThread");
    if (!g_cls_nsthread) {
        g_cls_nsthread = objc::register_class("NSThread", nsobj);
        resolver.register_host_symbol("_OBJC_CLASS_$_NSThread", g_cls_nsthread);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSThread", g_cls_nsthread->isa);
    }
    register_ue4_appkit_extras(resolver, nsobj);
    objc::register_class_method(g_cls_nsthread, "currentThread", reinterpret_cast<objc::IMP>(&nsthread_current));
    objc::register_class_method(g_cls_nsthread, "mainThread", reinterpret_cast<objc::IMP>(&nsthread_main_thread));
    objc::register_class_method(g_cls_nsthread, "isMainThread", reinterpret_cast<objc::IMP>(&nsthread_cls_is_main));
    objc::register_class_method(g_cls_nsthread, "detachNewThreadSelector:toTarget:withObject:",
                                reinterpret_cast<objc::IMP>(&nsthread_detach_new));
    objc::register_class_method(g_cls_nsthread, "sleepForTimeInterval:", reinterpret_cast<objc::IMP>(&nsthread_sleep));
    objc::register_method(g_cls_nsthread, "init", reinterpret_cast<objc::IMP>(&nsthread_init));
    objc::register_method(g_cls_nsthread, "initWithTarget:selector:object:",
                          reinterpret_cast<objc::IMP>(&nsthread_init_target));
    objc::register_method(g_cls_nsthread, "setStackSize:", reinterpret_cast<objc::IMP>(&nsthread_set_stack_size));
    objc::register_method(g_cls_nsthread, "stackSize", reinterpret_cast<objc::IMP>(&nsthread_stack_size));
    objc::register_method(g_cls_nsthread, "setName:", reinterpret_cast<objc::IMP>(&nsthread_set_name));
    objc::register_method(g_cls_nsthread, "name", reinterpret_cast<objc::IMP>(&nsthread_name));
    objc::register_method(g_cls_nsthread, "start", reinterpret_cast<objc::IMP>(&nsthread_start));
    objc::register_method(g_cls_nsthread, "main", reinterpret_cast<objc::IMP>(&nsthread_main));
    objc::register_method(g_cls_nsthread, "cancel", reinterpret_cast<objc::IMP>(&nsthread_cancel));
    objc::register_method(g_cls_nsthread, "isCancelled", reinterpret_cast<objc::IMP>(&nsthread_is_cancelled));
    objc::register_method(g_cls_nsthread, "isFinished", reinterpret_cast<objc::IMP>(&nsthread_is_finished));
    objc::register_method(g_cls_nsthread, "isExecuting", reinterpret_cast<objc::IMP>(&nsthread_is_executing));
    objc::register_method(g_cls_nsthread, "isMainThread", reinterpret_cast<objc::IMP>(&nsthread_is_main));
    objc::register_method(g_cls_nsthread, "threadDictionary", reinterpret_cast<objc::IMP>(&nsthread_thread_dictionary));

    if (objc::ObjcClass* bundle = objc::lookup_class("NSBundle")) {
        objc::register_method(bundle, "objectForInfoDictionaryKey:",
                              reinterpret_cast<objc::IMP>(&nsbundle_object_for_info_key));
        objc::register_method(bundle, "infoDictionary", reinterpret_cast<objc::IMP>(&nsbundle_info_dictionary));
        // The Info.plist with the bundle's InfoPlist.strings applied; the plist's own values (the development
        // language's) stand in for it. RE Village reads it at start (0x10815ece8); until 0.2.17 it got nil.
        objc::register_method(bundle, "localizedInfoDictionary", reinterpret_cast<objc::IMP>(&nsbundle_info_dictionary));
        objc::register_method(bundle, "pathForResource:ofType:",reinterpret_cast<objc::IMP>(&nsbundle_path_for_resource));
        objc::register_method(bundle, "pathForResource:ofType:inDirectory:",
                              reinterpret_cast<objc::IMP>(&nsbundle_path_for_resource_dir));
        objc::register_method(bundle, "URLForResource:withExtension:",
                              reinterpret_cast<objc::IMP>(&nsbundle_url_for_resource));
    }

    // The libSystem calls with macOS behaviour (darwin_libsystem_ext.cpp): they replace the fallbacks above of the same
    // name (contexts, Mach thread suspension, getifaddrs, getpwuid, sendmsg / recvmsg, termios, posix_spawn).
    darwin::register_libsystem_ext(resolver);
    register_core_haptics(resolver);

    MLR_LOGI(kTag, "Lies of P shims registered: libSystem / Mach / malloc zones, CFRunLoop + NSThread (main thread tid "
             "%d), CoreVideo display link, IOKit, Carbon, CoreMedia, Security, Steam API (%s)",
             static_cast<int>(gettid()), g_steam_drm_free ? "offline, DRM-free" : "offline");
}

std::string format_os_log_message(const char* fmt, const uint8_t* buf, uint32_t size) {
    return os_log_format(fmt, buf, size);
}

bool set_mac_address(const std::string& text) {
    // Hex digits only; ':', '-', '.' and spaces between them are separators. Exactly twelve digits make an address.
    std::string hex;
    for (char c : text) {
        if (std::isxdigit(static_cast<unsigned char>(c))) hex.push_back(c);
        else if (c != ':' && c != '-' && c != '.' && c != ' ') hex = "!";
        if (hex == "!") break;
    }
    std::lock_guard<std::mutex> lock(g_mac_mtx);
    g_mac_set = false;
    if (text.empty()) return true;
    if (hex.size() != 12) {
        MLR_LOGW(kTag, "Mac network address from the launcher (%zu characters) is not six bytes (aa:bb:cc:dd:ee:ff): no en0",
                 text.size());
        return false;
    }
    for (int i = 0; i < 6; ++i) g_mac_address[i] = static_cast<uint8_t>(std::stoul(hex.substr(i * 2, 2), nullptr, 16));
    g_mac_set = true;
    MLR_LOGI(kTag, "Mac network address from the launcher: en0 %02x:%02x:**:**:**:%02x (for Mac App Store receipt checks)",
             g_mac_address[0], g_mac_address[1], g_mac_address[5]);
    return true;
}

void set_free_display_link(bool on) { g_free_display_link.store(on, std::memory_order_relaxed); }

void set_steam_drm_free(bool on) {
    g_steam_drm_free = on;
    if (on) MLR_LOGI(kTag, "Steam DRM-free: the offline Steam API shim will pretend init succeeded");
}

static uint64_t steam_offline_zero() { return 0; }

void* steam_offline_stub(const char* symbol) {
    if (!g_steam_drm_free || !symbol) return nullptr;
    const char* s = symbol[0] == '_' ? symbol + 1 : symbol;
    if (std::strncmp(s, "SteamAPI_", 9) != 0 && std::strncmp(s, "SteamInternal_", 14) != 0) return nullptr;
    static std::mutex m;
    static std::set<std::string> seen;
    {
        std::lock_guard<std::mutex> lock(m);
        if (seen.insert(s).second)
            MLR_LOGI(kTag, "%s: not in the offline Steam API shim; answers 0 / false / none (Steam DRM-free)", s);
    }
    return reinterpret_cast<void*>(&steam_offline_zero);
}

bool guest_image_loaded(const char* needle) {
    if (!g_dyld || !needle || !*needle) return false;
    const uint32_t n = g_dyld->image_count();
    for (uint32_t i = 0; i < n; ++i) {
        const char* name = g_dyld->image_name(i);
        if (name && std::strstr(name, needle)) return true;
    }
    return false;
}

}  // namespace machlator::frameworks
