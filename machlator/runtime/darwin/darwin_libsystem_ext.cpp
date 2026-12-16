#include "darwin_libsystem_ext.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <linux/fs.h>
#include <linux/futex.h>
#include <linux/if_link.h>
#include <malloc.h>
#include <net/if.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netpacket/packet.h>
#include <pthread.h>
#include <regex.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <termios.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <locale.h>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/logger.hpp"
#include "darwin_abi.hpp"
#include "fork_in_place.hpp"
#include "guest_pthread.hpp"
#include "icmp_dgram.hpp"
#include "darwin_libarchive.hpp"
#include "../vfs/net_vfs.hpp"

namespace machlator::darwin {
extern "C" FILE* darwin_fopen(const char* path, const char* mode);
extern "C" ssize_t darwin_read(int fd, void* buf, size_t n);
extern "C" int darwin_pthread_attr_set_qos_class_np(DarwinPthreadAttr* attr, int qos, int rel);
extern "C" int darwin_pthread_get_qos_class_np(pthread_t thr, int* qos, int* rel);
extern "C" void darwin_qos_note_main_thread();
}  // namespace machlator::darwin

// --- Darwin ucontext (arm64) ------------------------------------------------------------------------------------------
// The layout and the code follow Apple's libplatform (src/ucontext/arm64: getcontext.s, _setcontext.s, _ctx_start.s,
// asm_help.h; generic/makecontext.c, setcontext.c, getmcontext.c):
//   ucontext_t: uc_onstack @0 (int), uc_sigmask @4 (uint32), uc_stack {ss_sp @8, ss_size @16, ss_flags @24},
//   uc_link @32, uc_mcsize @40, uc_mcontext @48 (pointer), __mcontext_data @64 (816 bytes: exception state 16,
//   thread state 272, NEON state 528).
//   In the machine context: x0 @16, x19..x28 @168.., fp @248, lr @256, sp @264, pc @272, cpsr @280, v8..v15 (their
//   low halves d8..d15) @416 + 16 * (n - 8).
// getcontext keeps what a call keeps (x19-x28, fp, lr, sp, d8-d15) and makes the saved x0 zero, so setcontext returns a
// second time from getcontext with 0. makecontext puts up to 8 int arguments in w0-w7 through _ctx_start, which calls
// the function with x19 = the context and x20 = the function; when it returns, uc_link is resumed or, when there is
// none, the process exits with status 0.
extern "C" void* mlr_ctx_fill(void* ucp);
extern "C" void mlr_ctx_done(void* ucp);
extern "C" void mlr_makecontext_args(void* ucp, void (*func)(), int argc, const uint64_t* args);
extern "C" void mlr_makecontext_stk(void* ucp, void (*func)(), int argc, const uint64_t* stack_args);
extern "C" [[noreturn]] void mlr_ctx_restore(const void* mctx);
extern "C" void mlr_ctx_start();
extern "C" int mlr_darwin_sem_open_impl(const char* name, int oflag, uint64_t mode, uint64_t value, void** out);
__asm__(
    ".text\n"
    ".globl mlr_darwin_getcontext\n"
    ".type mlr_darwin_getcontext, %function\n"
    ".p2align 2\n"
    "mlr_darwin_getcontext:\n"
    "    stp x29, x30, [sp, #-16]!\n"
    "    mov x29, sp\n"
    "    bl mlr_ctx_fill\n"  // x0 = &__mcontext_data; x19-x28, d8-d15 are kept by the C code
    "    ldp x29, x30, [sp], #16\n"
    "    mov x11, sp\n"
    "    stp x29, x30, [x0, #248]\n"
    "    str x11, [x0, #264]\n"
    "    str x30, [x0, #272]\n"
    "    stp x19, x20, [x0, #168]\n"
    "    stp x21, x22, [x0, #184]\n"
    "    stp x23, x24, [x0, #200]\n"
    "    stp x25, x26, [x0, #216]\n"
    "    stp x27, x28, [x0, #232]\n"
    "    str xzr, [x0, #16]\n"
    "    str d8, [x0, #416]\n"
    "    str d9, [x0, #432]\n"
    "    str d10, [x0, #448]\n"
    "    str d11, [x0, #464]\n"
    "    str d12, [x0, #480]\n"
    "    str d13, [x0, #496]\n"
    "    str d14, [x0, #512]\n"
    "    str d15, [x0, #528]\n"
    "    mov x0, #0\n"
    "    ret\n"
    ".size mlr_darwin_getcontext, .-mlr_darwin_getcontext\n"
    "\n"
    ".globl mlr_ctx_restore\n"
    ".type mlr_ctx_restore, %function\n"
    ".p2align 2\n"
    "mlr_ctx_restore:\n"
    "    ldp x19, x20, [x0, #168]\n"
    "    ldp x21, x22, [x0, #184]\n"
    "    ldp x23, x24, [x0, #200]\n"
    "    ldp x25, x26, [x0, #216]\n"
    "    ldp x27, x28, [x0, #232]\n"
    "    ldr d8, [x0, #416]\n"
    "    ldr d9, [x0, #432]\n"
    "    ldr d10, [x0, #448]\n"
    "    ldr d11, [x0, #464]\n"
    "    ldr d12, [x0, #480]\n"
    "    ldr d13, [x0, #496]\n"
    "    ldr d14, [x0, #512]\n"
    "    ldr d15, [x0, #528]\n"
    "    ldp x10, x12, [x0, #248]\n"
    "    ldr x11, [x0, #264]\n"
    "    ldr x13, [x0, #272]\n"  // pc: resumes where the context says (equal to lr in the contexts made here)
    "    mov sp, x11\n"
    "    mov x29, x10\n"
    "    mov x30, x12\n"
    "    mov x0, #0\n"
    "    br x13\n"
    ".size mlr_ctx_restore, .-mlr_ctx_restore\n"
    "\n"
    ".globl mlr_ctx_start\n"
    ".type mlr_ctx_start, %function\n"
    ".p2align 2\n"
    "mlr_ctx_start:\n"
    "    ldp w0, w1, [sp], #32\n"
    "    ldp w2, w3, [sp, #-24]\n"
    "    ldp w4, w5, [sp, #-16]\n"
    "    ldp w6, w7, [sp, #-8]\n"
    "    blr x20\n"
    "    mov sp, x29\n"
    "    mov x0, x19\n"
    "    bl mlr_ctx_done\n"
    "    brk #666\n"
    ".size mlr_ctx_start, .-mlr_ctx_start\n"
    "\n"
    // makecontext(ucp, func, argc, ...): Darwin passes every variadic argument on the stack, in 8-byte slots.
    ".globl mlr_darwin_makecontext\n"
    ".type mlr_darwin_makecontext, %function\n"
    ".p2align 2\n"
    "mlr_darwin_makecontext:\n"
    "    mov x3, sp\n"
    "    b mlr_makecontext_stk\n"
    ".size mlr_darwin_makecontext, .-mlr_darwin_makecontext\n"
    "\n"
    // sem_open(name, oflag, ...): mode and value are variadic (on the stack) and read only with O_CREAT. The result
    // comes back through a slot on this frame.
    ".globl mlr_darwin_sem_open\n"
    ".type mlr_darwin_sem_open, %function\n"
    ".p2align 2\n"
    "mlr_darwin_sem_open:\n"
    "    ldr x2, [sp]\n"
    "    ldr x3, [sp, #8]\n"
    "    stp x29, x30, [sp, #-32]!\n"
    "    mov x29, sp\n"
    "    add x4, sp, #16\n"
    "    bl mlr_darwin_sem_open_impl\n"
    "    ldr x0, [sp, #16]\n"
    "    ldp x29, x30, [sp], #32\n"
    "    ret\n"
    ".size mlr_darwin_sem_open, .-mlr_darwin_sem_open\n"
    "\n"
    // execl / execlp / execle(path, arg0, ...): arg1 and what follows, up to the null pointer (and execle's environment
    // behind it), are variadic: on the stack. lr stays the caller's.
    ".globl mlr_darwin_execl\n"
    ".type mlr_darwin_execl, %function\n"
    ".p2align 2\n"
    "mlr_darwin_execl:\n"
    "    mov x2, sp\n"
    "    b mlr_execl_stk\n"
    ".size mlr_darwin_execl, .-mlr_darwin_execl\n"
    "\n"
    ".globl mlr_darwin_execle\n"
    ".type mlr_darwin_execle, %function\n"
    ".p2align 2\n"
    "mlr_darwin_execle:\n"
    "    mov x2, sp\n"
    "    b mlr_execle_stk\n"
    ".size mlr_darwin_execle, .-mlr_darwin_execle\n");
extern "C" int mlr_darwin_execl(const char* path, const char* arg0);
extern "C" int mlr_darwin_execle(const char* path, const char* arg0);
extern "C" void mlr_darwin_makecontext();
extern "C" void* mlr_darwin_sem_open();

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_SYS";

void set_err(int darwin_err) { *darwin_errno_ptr() = darwin_err; }
int fail_host() {
    sync_darwin_errno_from_host();
    return -1;
}

std::string caller_text(const void* caller) {
    char t[32];
    std::snprintf(t, sizeof(t), "%p", caller);
    return t;
}

struct LaunchData {  // launch_data_t, as far as a message to launchd needs it
    int type;
    std::string text;
};

// One line per name for a call that answers with a refusal or a partial result.
void log_once(const char* name, const void* caller, const char* what) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (s_seen.size() > 4096 || !s_seen.insert(name).second) return;
    }
    MLR_LOGW(kTag, "%s: %s (called from %s; logged once)", name, what, caller_text(caller).c_str());
}
#define SYS_ONCE(name, what) log_once(name, __builtin_return_address(0), what)

int futex_wait(std::atomic<uint32_t>* addr, uint32_t expected, const timespec* timeout = nullptr) {
    return static_cast<int>(syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAIT_PRIVATE, expected,
                                    timeout, nullptr, 0));
}
void futex_wake(std::atomic<uint32_t>* addr, int n) {
    syscall(SYS_futex, reinterpret_cast<uint32_t*>(addr), FUTEX_WAKE_PRIVATE, n, nullptr, nullptr, 0);
}

// Darwin signal numbers <-> Linux (1..6, 8, 9, 11, 13..15, 21, 22, 24..28 are the same).
int darwin_sig_to_host(int sig) {
    switch (sig) {
        case 7: return -1;  // SIGEMT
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
        default: return (sig > 0 && sig < 32) ? sig : -1;
    }
}
int host_sig_to_darwin(int sig) {
    for (int d = 1; d < 32; ++d) {
        if (darwin_sig_to_host(d) == sig) return d;
    }
    return -1;
}
void darwin_sigset_to_host(uint32_t mask, sigset_t* out) {
    sigemptyset(out);
    for (int d = 1; d < 32; ++d) {
        if (!(mask & (1u << (d - 1)))) continue;
        const int h = darwin_sig_to_host(d);
        if (h > 0) sigaddset(out, h);
    }
}
uint32_t host_sigset_to_darwin(const sigset_t* in) {
    uint32_t mask = 0;
    for (int h = 1; h < 32; ++h) {
        if (sigismember(in, h) != 1) continue;
        const int d = host_sig_to_darwin(h);
        if (d > 0) mask |= 1u << (d - 1);
    }
    return mask;
}

// Darwin struct timeval: tv_sec (8 bytes), tv_usec (int32) + 4 bytes of padding the caller may leave unset.
struct DarwinTimeval {
    int64_t tv_sec;
    int32_t tv_usec;
    int32_t pad;
};
static_assert(sizeof(DarwinTimeval) == 16);
timeval tv_from_darwin(const DarwinTimeval& d) { return timeval{static_cast<time_t>(d.tv_sec), static_cast<suseconds_t>(d.tv_usec)}; }
DarwinTimeval tv_to_darwin(const timeval& h) { return DarwinTimeval{h.tv_sec, static_cast<int32_t>(h.tv_usec), 0}; }

}  // namespace

// =====================================================================================================================
// ucontext
// =====================================================================================================================
namespace {
constexpr size_t kUcMcsize = 40, kUcMcontext = 48, kUcMcontextData = 64, kMcontextSize = 816;
constexpr size_t kUcSigmask = 4, kUcStackSp = 8, kUcStackSize = 16, kUcStackFlags = 24, kUcLink = 32;
template <typename T>
T& at(void* base, size_t off) { return *reinterpret_cast<T*>(static_cast<uint8_t*>(base) + off); }
template <typename T>
const T& at(const void* base, size_t off) { return *reinterpret_cast<const T*>(static_cast<const uint8_t*>(base) + off); }
}  // namespace

}  // namespace machlator::darwin

using namespace machlator::darwin;

// getcontext's C part (libplatform's populate_signal_stack_context): signal mask, stack, link, machine context size.
extern "C" void* mlr_ctx_fill(void* ucp) {
    sigset_t cur;
    pthread_sigmask(SIG_BLOCK, nullptr, &cur);
    stack_t alt{};
    sigaltstack(nullptr, &alt);
    at<int32_t>(ucp, 0) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<uint32_t>(ucp, kUcSigmask) = host_sigset_to_darwin(&cur);
    void* stack_lo = nullptr;
    size_t stack_size = 0;
    if (alt.ss_flags & SS_ONSTACK) {
        stack_lo = alt.ss_sp;
        stack_size = alt.ss_size;
    } else {
        pthread_attr_t a;
        if (pthread_getattr_np(pthread_self(), &a) == 0) {
            pthread_attr_getstack(&a, &stack_lo, &stack_size);
            pthread_attr_destroy(&a);
        }
    }
    at<void*>(ucp, kUcStackSp) = stack_lo;
    at<uint64_t>(ucp, kUcStackSize) = stack_size;
    at<int32_t>(ucp, kUcStackFlags) = (alt.ss_flags & SS_ONSTACK) ? 1 : 0;
    at<void*>(ucp, kUcLink) = nullptr;
    at<uint64_t>(ucp, kUcMcsize) = kMcontextSize;
    void* mctx = static_cast<uint8_t*>(ucp) + kUcMcontextData;
    at<void*>(ucp, kUcMcontext) = mctx;
    std::memset(mctx, 0, 16);  // exception state: none
    return mctx;
}

extern "C" int mlr_darwin_setcontext(const void* ucp) {
    if (!ucp || at<uint64_t>(ucp, kUcMcsize) == 0) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    sigset_t mask;
    darwin_sigset_to_host(at<uint32_t>(ucp, kUcSigmask), &mask);
    pthread_sigmask(SIG_SETMASK, &mask, nullptr);
    // As libplatform: the machine context inside the ucontext, whatever uc_mcontext points at.
    mlr_ctx_restore(static_cast<const uint8_t*>(ucp) + kUcMcontextData);
}

extern "C" void mlr_makecontext_args(void* ucp, void (*func)(), int argc, const uint64_t* args) {
    if (!ucp) return;
    void* mctx = static_cast<uint8_t*>(ucp) + kUcMcontextData;
    at<void*>(ucp, kUcMcontext) = mctx;
    auto* ss_sp = at<uint8_t*>(ucp, kUcStackSp);
    const uint64_t ss_size = at<uint64_t>(ucp, kUcStackSize);
    if (!ss_sp || argc < 0 || argc > 262144 /* NCARGS */) {
        at<uint64_t>(ucp, kUcMcsize) = 0;
        return;
    }
    std::memset(ss_sp, 0, ss_size);
    const uintptr_t fp = (reinterpret_cast<uintptr_t>(ss_sp) + ss_size) & ~uintptr_t{15};
    const int padded = std::max(argc, 8);
    const uintptr_t sp = (fp - 4 * static_cast<uintptr_t>(padded)) & ~uintptr_t{15};
    auto* slots = reinterpret_cast<int32_t*>(sp);
    for (int i = 0; i < argc; ++i) slots[i] = static_cast<int32_t>(args[i]);
    at<uint64_t>(mctx, 248) = fp;
    at<uint64_t>(mctx, 256) = reinterpret_cast<uint64_t>(&mlr_ctx_start);
    at<uint64_t>(mctx, 264) = sp;
    at<uint64_t>(mctx, 272) = reinterpret_cast<uint64_t>(&mlr_ctx_start);
    at<uint64_t>(mctx, 168) = reinterpret_cast<uint64_t>(ucp);   // x19
    at<uint64_t>(mctx, 176) = reinterpret_cast<uint64_t>(func);  // x20
    at<uint64_t>(ucp, kUcMcsize) = kMcontextSize;
}

extern "C" void mlr_makecontext_stk(void* ucp, void (*func)(), int argc, const uint64_t* stack_args) {
    mlr_makecontext_args(ucp, func, argc, stack_args);
}

extern "C" void mlr_ctx_done(void* ucp) {
    void* link = at<void*>(ucp, kUcLink);
    if (!link) {
        MLR_LOGW(kTag, "makecontext function returned with no uc_link: the process exits with status 0, as on macOS");
        machlator::flush_log();
        ::_exit(0);
    }
    at<uint64_t>(ucp, kUcMcsize) = 0;
    mlr_darwin_setcontext(link);
    __builtin_trap();
}

namespace machlator::darwin {
namespace {

// =====================================================================================================================
// Named semaphores (renderer.dylib): sem_open / sem_close / sem_unlink / sem_post / sem_wait / sem_trywait
// =====================================================================================================================
// Darwin has only named POSIX semaphores. Each name is one counter in this process (no other process can open it
// here); the counter is a futex word. sem_t* is the object's address. Darwin limits: SEM_VALUE_MAX 32767, a name of at
// most PSEMNAMLEN 31 characters.
struct NamedSem {
    std::atomic<uint32_t> value{0};
    std::atomic<uint32_t> waiters{0};
    int opens = 0;
    bool unlinked = false;
    std::string name;
};
std::mutex g_sem_mtx;
std::unordered_map<std::string, NamedSem*> g_sems;
std::unordered_set<NamedSem*> g_sem_live;

NamedSem* sem_checked(void* s) {
    std::lock_guard lock(g_sem_mtx);
    auto* n = static_cast<NamedSem*>(s);
    return g_sem_live.count(n) ? n : nullptr;
}

int sem_post_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    n->value.fetch_add(1, std::memory_order_release);
    if (n->waiters.load(std::memory_order_acquire)) futex_wake(&n->value, 1);
    return 0;
}
bool sem_try_take(NamedSem* n) {
    uint32_t v = n->value.load(std::memory_order_relaxed);
    while (v > 0) {
        if (n->value.compare_exchange_weak(v, v - 1, std::memory_order_acquire)) return true;
    }
    return false;
}
int sem_wait_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    while (!sem_try_take(n)) {
        n->waiters.fetch_add(1, std::memory_order_acq_rel);
        if (n->value.load(std::memory_order_acquire) == 0) futex_wait(&n->value, 0);
        n->waiters.fetch_sub(1, std::memory_order_acq_rel);
    }
    return 0;
}
int sem_trywait_impl(void* s) {
    NamedSem* n = sem_checked(s);
    if (!n) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    if (sem_try_take(n)) return 0;
    set_err(kDarwinEAGAIN);
    return -1;
}
void sem_drop_locked(NamedSem* n) {
    if (n->opens == 0 && n->unlinked) {
        g_sem_live.erase(n);
        delete n;
    }
}
int sem_close_impl(void* s) {
    std::lock_guard lock(g_sem_mtx);
    auto* n = static_cast<NamedSem*>(s);
    if (!g_sem_live.count(n) || n->opens <= 0) {
        set_err(kDarwinEINVAL);
        return -1;
    }
    --n->opens;
    sem_drop_locked(n);
    return 0;
}
int sem_unlink_impl(const char* name) {
    std::lock_guard lock(g_sem_mtx);
    auto it = name ? g_sems.find(name) : g_sems.end();
    if (it == g_sems.end()) {
        set_err(kDarwinENOENT);
        return -1;
    }
    NamedSem* n = it->second;
    g_sems.erase(it);
    n->unlinked = true;
    sem_drop_locked(n);
    return 0;
}
int sem_unsupported(void*) {
    SYS_ONCE("sem_init/sem_destroy/sem_getvalue", "unnamed semaphores do not exist on macOS: -1 (ENOSYS)");
    set_err(kDarwinENOSYS);
    return -1;
}

}  // namespace
}  // namespace machlator::darwin

extern "C" int mlr_darwin_sem_open_impl(const char* name, int oflag, uint64_t mode, uint64_t value, void** out) {
    constexpr int kOCreat = 0x200, kOExcl = 0x800;
    void* const kSemFailed = reinterpret_cast<void*>(intptr_t{-1});  // SEM_FAILED
    *out = kSemFailed;
    (void)mode;
    if (!name) {
        set_err(kDarwinEINVAL);
        return 0;
    }
    if (std::strlen(name) > 31) {
        set_err(kDarwinENAMETOOLONG);
        return 0;
    }
    std::lock_guard lock(g_sem_mtx);
    auto it = g_sems.find(name);
    if (it != g_sems.end()) {
        if ((oflag & kOCreat) && (oflag & kOExcl)) {
            set_err(kDarwinEEXIST);
            return 0;
        }
        ++it->second->opens;
        *out = it->second;
        return 0;
    }
    if (!(oflag & kOCreat)) {
        set_err(kDarwinENOENT);
        return 0;
    }
    if (static_cast<uint32_t>(value) > 32767) {
        set_err(kDarwinEINVAL);
        return 0;
    }
    auto* n = new NamedSem;
    n->value.store(static_cast<uint32_t>(value));
    n->opens = 1;
    n->name = name;
    g_sems[name] = n;
    g_sem_live.insert(n);
    MLR_LOGI(kTag, "sem_open('%s', create, value %u) -> %p", name, static_cast<unsigned>(value), static_cast<void*>(n));
    *out = n;
    return 0;
}

namespace machlator::darwin {
namespace {

// =====================================================================================================================
// Mach threads (libWTF: JavaScriptCore's garbage collector suspends each thread and reads its registers)
// =====================================================================================================================
// A Mach thread port here is the kernel thread id (mach_thread_self, pthread_mach_thread_np). thread_suspend sends the
// thread a real-time signal; its handler stores the registers of the interrupted code and waits on a futex until
// thread_resume. Suspensions nest (a count, as Mach's). The handler only uses async-signal-safe calls (futex, gettid).
constexpr int kKernSuccess = 0, kKernInvalidArgument = 4, kKernFailure = 5;
constexpr int kArmThreadState = 1, kArmThreadState64 = 6, kArmExceptionState64 = 7, kArmNeonState64 = 17;
constexpr uint32_t kThreadState64Count = 68, kNeonState64Count = 130, kExceptionState64Count = 4;

struct ThreadSlot {
    std::atomic<int32_t> tid{0};
    std::atomic<uint32_t> parked{0};      // 1 while the thread waits in the handler
    std::atomic<uint32_t> resume_gen{0};  // bumped by thread_resume
    int suspend_count = 0;                // under g_suspend_mtx
    uint64_t regs[34] = {};               // x0..x28, fp, lr, sp, pc, cpsr
    uint32_t fpsr = 0, fpcr = 0;
    bool have_fp = false;
    __uint128_t v[32] = {};
    // thread_set_state on the parked thread: the handler writes these back into its signal frame before it returns.
    bool regs_dirty = false, fp_dirty = false;
    // thread_abort / thread_abort_safely while suspended: an interrupting signal follows the resume.
    bool abort_pending = false;
};
constexpr int kMaxSlots = 1024;
ThreadSlot g_slots[kMaxSlots];
std::mutex g_suspend_mtx;
int g_suspend_signal = 0;

ThreadSlot* slot_find(int32_t tid) {
    for (auto& s : g_slots) {
        if (s.tid.load(std::memory_order_acquire) == tid) return &s;
    }
    return nullptr;
}
ThreadSlot* slot_get(int32_t tid) {
    if (ThreadSlot* s = slot_find(tid)) return s;
    for (auto& s : g_slots) {
        int32_t expected = 0;
        if (s.tid.compare_exchange_strong(expected, tid, std::memory_order_acq_rel)) return &s;
    }
    // A table of dead threads' slots: a slot whose thread is gone is taken over.
    for (auto& s : g_slots) {
        const int32_t t = s.tid.load(std::memory_order_acquire);
        if (s.suspend_count == 0 && syscall(SYS_tgkill, getpid(), t, 0) != 0) {
            s.tid.store(tid, std::memory_order_release);
            return &s;
        }
    }
    return nullptr;
}

void suspend_handler(int, siginfo_t*, void* uc_raw) {
    const int saved_errno = errno;
    ThreadSlot* s = slot_find(static_cast<int32_t>(syscall(SYS_gettid)));
    if (!s) {
        errno = saved_errno;
        return;
    }
    const uint32_t gen = s->resume_gen.load(std::memory_order_acquire);
    auto* uc = static_cast<ucontext_t*>(uc_raw);
    s->regs_dirty = s->fp_dirty = false;
    const mcontext_t& m = uc->uc_mcontext;
    for (int i = 0; i < 31; ++i) s->regs[i] = m.regs[i];  // x0..x28, fp (x29), lr (x30)
    s->regs[31] = m.sp;
    s->regs[32] = m.pc;
    s->regs[33] = m.pstate;
    s->have_fp = false;
    // The FP/SIMD record in the signal frame (struct fpsimd_context, magic 0x46508001).
    const auto* rec = reinterpret_cast<const uint8_t*>(m.__reserved);
    for (size_t off = 0; off + 8 <= sizeof(m.__reserved);) {
        uint32_t magic, size;
        std::memcpy(&magic, rec + off, 4);
        std::memcpy(&size, rec + off + 4, 4);
        if (magic == 0 || size == 0) break;
        if (magic == 0x46508001 && size >= 16 + 512) {
            std::memcpy(&s->fpsr, rec + off + 8, 4);
            std::memcpy(&s->fpcr, rec + off + 12, 4);
            std::memcpy(s->v, rec + off + 16, 512);
            s->have_fp = true;
            break;
        }
        off += size;
    }
    s->parked.store(1, std::memory_order_release);
    futex_wake(&s->parked, 8);
    while (s->resume_gen.load(std::memory_order_acquire) == gen) futex_wait(&s->resume_gen, gen);
    if (s->regs_dirty) {
        // thread_set_state: x0..x28, fp, lr, sp, pc; of CPSR only the condition flags.
        auto& wm = uc->uc_mcontext;
        for (int i = 0; i < 31; ++i) wm.regs[i] = s->regs[i];
        wm.sp = s->regs[31];
        wm.pc = s->regs[32];
        wm.pstate = (wm.pstate & ~0xf0000000ull) | (s->regs[33] & 0xf0000000ull);
        s->regs_dirty = false;
    }
    if (s->fp_dirty) {
        auto* wrec = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
        for (size_t off = 0; off + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
            uint32_t magic, size;
            std::memcpy(&magic, wrec + off, 4);
            std::memcpy(&size, wrec + off + 4, 4);
            if (magic == 0 || size == 0) break;
            if (magic == 0x46508001 && size >= 16 + 512) {
                std::memcpy(wrec + off + 8, &s->fpsr, 4);
                std::memcpy(wrec + off + 12, &s->fpcr, 4);
                std::memcpy(wrec + off + 16, s->v, 512);
                break;
            }
            off += size;
        }
        s->fp_dirty = false;
    }
    s->parked.store(0, std::memory_order_release);
    futex_wake(&s->parked, 8);
    errno = saved_errno;
}

void install_suspend_handler() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_suspend_signal = SIGRTMIN + 9;
        struct sigaction sa {};
        sa.sa_sigaction = &suspend_handler;
        sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        if (sigaction(g_suspend_signal, &sa, nullptr) != 0) {
            MLR_LOGE(kTag, "Mach thread suspension: sigaction(%d) failed: %s", g_suspend_signal, std::strerror(errno));
            g_suspend_signal = 0;
        } else {
            MLR_LOGI(kTag, "Mach thread suspension: signal %d parks a suspended thread", g_suspend_signal);
        }
    });
}

// thread_abort / thread_abort_safely: Mach makes a thread blocked in a system call return from it (interrupted). Here
// a real-time signal whose handler does nothing and is installed WITHOUT SA_RESTART: a blocking call the thread is in
// returns EINTR (Darwin's number is the same, 4), as Mono's mono_threads_suspend_abort_syscall expects; a thread that
// is not in a system call just runs the empty handler.
int g_abort_signal = 0;
void abort_handler(int, siginfo_t*, void*) {}
void install_abort_handler() {
    static std::once_flag s_once;
    std::call_once(s_once, [] {
        g_abort_signal = SIGRTMIN + 10;
        struct sigaction sa {};
        sa.sa_sigaction = &abort_handler;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;  // no SA_RESTART: that is the point
        sigemptyset(&sa.sa_mask);
        if (sigaction(g_abort_signal, &sa, nullptr) != 0) {
            MLR_LOGE(kTag, "thread_abort: sigaction(%d) failed: %s", g_abort_signal, std::strerror(errno));
            g_abort_signal = 0;
        } else {
            MLR_LOGI(kTag, "thread_abort: signal %d interrupts a blocking system call (EINTR)", g_abort_signal);
        }
    });
}
void send_abort_signal(int32_t tid) {
    install_abort_handler();
    if (g_abort_signal) syscall(SYS_tgkill, getpid(), tid, g_abort_signal);
}

bool wait_parked(ThreadSlot* s, uint32_t want, int timeout_ms) {
    for (int waited = 0; s->parked.load(std::memory_order_acquire) != want;) {
        timespec ts{0, 10 * 1000 * 1000};
        futex_wait(&s->parked, want ? 0u : 1u, &ts);
        if ((waited += 10) >= timeout_ms) return s->parked.load(std::memory_order_acquire) == want;
    }
    return true;
}

}  // namespace

int mach_thread_suspend(uint32_t port) {
    install_suspend_handler();
    const auto tid = static_cast<int32_t>(port);
    if (!g_suspend_signal || tid <= 0) return kKernInvalidArgument;
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_get(tid);
    if (!s) return kKernFailure;
    if (s->suspend_count++ > 0) return kKernSuccess;
    if (tid == static_cast<int32_t>(gettid())) {
        // A thread suspending itself sleeps until another thread resumes it.
        lock.unlock();
        syscall(SYS_tgkill, getpid(), tid, g_suspend_signal);
        return kKernSuccess;
    }
    if (syscall(SYS_tgkill, getpid(), tid, g_suspend_signal) != 0) {
        --s->suspend_count;
        return kKernInvalidArgument;  // the thread is gone
    }
    if (!wait_parked(s, 1, 5000)) {
        MLR_LOGW(kTag, "thread_suspend(%d): the thread did not stop within 5 s (signal %d blocked?)", tid,
                 g_suspend_signal);
        // It will park when the signal arrives; the count stays, so thread_resume releases it then.
    }
    return kKernSuccess;
}

int mach_thread_resume(uint32_t port) {
    const auto tid = static_cast<int32_t>(port);
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_find(tid);
    if (!s || s->suspend_count <= 0) return kKernFailure;
    if (--s->suspend_count > 0) return kKernSuccess;
    const bool abort_after = s->abort_pending;
    s->abort_pending = false;
    s->resume_gen.fetch_add(1, std::memory_order_acq_rel);
    futex_wake(&s->resume_gen, 8);
    wait_parked(s, 0, 2000);
    if (abort_after) send_abort_signal(tid);
    return kKernSuccess;
}

namespace {
int fill_state(const ThreadSlot& s, int flavor, uint32_t* state, uint32_t* count) {
    if (flavor == kArmThreadState64 || flavor == kArmThreadState) {
        uint32_t* out = state;
        if (flavor == kArmThreadState) {  // arm_unified_thread_state: {flavor, count} then the 64-bit state
            if (*count < kThreadState64Count + 2) return kKernInvalidArgument;
            out[0] = kArmThreadState64;
            out[1] = kThreadState64Count;
            out += 2;
        } else if (*count < kThreadState64Count) {
            return kKernInvalidArgument;
        }
        std::memcpy(out, s.regs, 33 * 8);                    // x0..x28, fp, lr, sp, pc
        out[66] = static_cast<uint32_t>(s.regs[33]);           // cpsr
        out[67] = 0;                                           // flags / padding
        *count = flavor == kArmThreadState ? kThreadState64Count + 2 : kThreadState64Count;
        return kKernSuccess;
    }
    if (flavor == kArmNeonState64) {
        if (*count < kNeonState64Count) return kKernInvalidArgument;
        std::memcpy(state, s.v, 512);
        state[128] = s.fpsr;
        state[129] = s.fpcr;
        *count = kNeonState64Count;
        return kKernSuccess;
    }
    if (flavor == kArmExceptionState64) {  // far, esr, exception: no exception is being handled
        if (*count < kExceptionState64Count) return kKernInvalidArgument;
        std::memset(state, 0, 16);
        *count = kExceptionState64Count;
        return kKernSuccess;
    }
    return kKernInvalidArgument;
}
}  // namespace

int mach_thread_get_state(uint32_t port, int flavor, uint32_t* state, uint32_t* count) {
    if (!state || !count) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    if (flavor != kArmThreadState64 && flavor != kArmThreadState && flavor != kArmNeonState64 &&
        flavor != kArmExceptionState64) {
        MLR_LOGW(kTag, "thread_get_state(flavor %d) from %s: not a flavor of arm64 (KERN_INVALID_ARGUMENT)", flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernInvalidArgument;
    }
    if (tid == static_cast<int32_t>(gettid())) {
        // The calling thread's own state: what it is at this call (macOS gives the state at the kernel entry).
        ThreadSlot me;
        __asm__ volatile(
            "stp x19, x20, [%0, #152]\n"
            "stp x21, x22, [%0, #168]\n"
            "stp x23, x24, [%0, #184]\n"
            "stp x25, x26, [%0, #200]\n"
            "stp x27, x28, [%0, #216]\n"
            "stp x29, x30, [%0, #232]\n"
            "mov x9, sp\n"
            "str x9, [%0, #248]\n"
            "adr x9, .\n"
            "str x9, [%0, #256]\n"
            :
            : "r"(me.regs)
            : "x9", "memory");
        return fill_state(me, flavor, state, count);
    }
    std::unique_lock lock(g_suspend_mtx);
    ThreadSlot* s = slot_find(tid);
    const bool suspended = s && s->suspend_count > 0 && s->parked.load(std::memory_order_acquire) == 1;
    if (suspended) return fill_state(*s, flavor, state, count);
    lock.unlock();
    // A running thread: stopped for the read, as the kernel reads the saved state of a thread that is not running.
    if (mach_thread_suspend(port) != kKernSuccess) return kKernInvalidArgument;
    int rc;
    {
        std::lock_guard l2(g_suspend_mtx);
        ThreadSlot* t = slot_find(tid);
        rc = t ? fill_state(*t, flavor, state, count) : kKernFailure;
    }
    mach_thread_resume(port);
    return rc;
}

// thread_set_state(thread, flavor, state, count): ARM_THREAD_STATE64 (6), ARM_UNIFIED_THREAD_STATE (1, a {flavor 6,
// count} header then the 64-bit state) and ARM_NEON_STATE64 (17). Mono's suspend machinery on macOS
// (mono_threads_suspend_begin_async_resume) reads a suspended thread with thread_get_state, points its PC at a
// callback and writes it back before thread_resume. A parked thread takes the new state when it resumes; a running one
// is stopped for the write and resumed, as Mach does it.
int mach_thread_set_state(uint32_t port, int flavor, const uint32_t* state, uint32_t count) {
    if (!state) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    if (flavor != kArmThreadState64 && flavor != kArmThreadState && flavor != kArmNeonState64) {
        MLR_LOGW(kTag, "thread_set_state(flavor %d, count %u) from %s: not supported (KERN_INVALID_ARGUMENT)", flavor,
                 count, caller_text(__builtin_return_address(0)).c_str());
        return kKernInvalidArgument;
    }
    const uint32_t* in = state;
    if (flavor == kArmThreadState) {
        if (count < kThreadState64Count + 2 || state[0] != static_cast<uint32_t>(kArmThreadState64)) {
            return kKernInvalidArgument;
        }
        in += 2;
    } else if (flavor == kArmThreadState64 && count < kThreadState64Count) {
        return kKernInvalidArgument;
    } else if (flavor == kArmNeonState64 && count < kNeonState64Count) {
        return kKernInvalidArgument;
    }
    if (tid == static_cast<int32_t>(gettid())) {
        MLR_LOGW(kTag, "thread_set_state(flavor %d) on the calling thread from %s: not supported (KERN_FAILURE)", flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernFailure;
    }
    auto apply = [&](ThreadSlot& s) {
        if (flavor == kArmNeonState64) {
            std::memcpy(s.v, in, 512);
            s.fpsr = in[128];
            s.fpcr = in[129];
            s.fp_dirty = s.have_fp;
        } else {
            std::memcpy(s.regs, in, 33 * 8);  // x0..x28, fp, lr, sp, pc
            s.regs[33] = in[66];               // cpsr
            s.regs_dirty = true;
        }
    };
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "thread_set_state(thread %d, flavor %d) from %s (first 4 logged)", tid, flavor,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_find(tid);
        if (s && s->suspend_count > 0 && s->parked.load(std::memory_order_acquire) == 1) {
            apply(*s);
            return kKernSuccess;
        }
    }
    if (mach_thread_suspend(port) != kKernSuccess) return kKernInvalidArgument;
    int rc = kKernFailure;
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_find(tid);
        if (s && s->parked.load(std::memory_order_acquire) == 1) {
            apply(*s);
            rc = kKernSuccess;
        }
    }
    mach_thread_resume(port);
    return rc;
}

// thread_abort / thread_abort_safely: a suspended thread is interrupted when it is resumed (Mono suspends, aborts,
// resumes); a running one at once.
int mach_thread_abort(uint32_t port, bool safely) {
    const auto tid = static_cast<int32_t>(port);
    if (tid <= 0) return kKernInvalidArgument;
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
        MLR_LOGI(kTag, "thread_abort%s(thread %d) from %s (first 4 logged)", safely ? "_safely" : "", tid,
                 caller_text(__builtin_return_address(0)).c_str());
    }
    {
        std::lock_guard lock(g_suspend_mtx);
        ThreadSlot* s = slot_find(tid);
        if (s && s->suspend_count > 0) {
            s->abort_pending = true;
            return kKernSuccess;
        }
    }
    if (tid == static_cast<int32_t>(gettid())) return kKernSuccess;  // not in a system call right now
    install_abort_handler();
    if (!g_abort_signal) return kKernFailure;
    return syscall(SYS_tgkill, getpid(), tid, g_abort_signal) == 0 ? kKernSuccess : kKernInvalidArgument;
}

namespace {

// thread_info(thread, flavor, info, *count): THREAD_BASIC_INFO 3, THREAD_IDENTIFIER_INFO 4, THREAD_EXTENDED_INFO 5,
// from /proc/self/task/<tid>/stat (state, utime, stime in clock ticks, priority, nice).
struct ProcTaskStat {
    char state = 'R';
    uint64_t utime_ticks = 0, stime_ticks = 0;
    long nice = 0;
    char comm[64] = {};
};
bool read_task_stat(int32_t tid, ProcTaskStat& out) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/stat", tid);
    FILE* f = std::fopen(path, "re");
    if (!f) return false;
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = 0;
    char* open = std::strchr(buf, '(');
    char* close = std::strrchr(buf, ')');
    if (!open || !close) return false;
    std::snprintf(out.comm, sizeof(out.comm), "%.*s", static_cast<int>(close - open - 1), open + 1);
    // after ")": state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime cutime cstime
    // priority nice
    unsigned long long ut = 0, st = 0;
    long prio = 0, nice = 0;
    char state = 'R';
    if (std::sscanf(close + 2, "%c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu %*d %*d %ld %ld", &state, &ut, &st,
                    &prio, &nice) < 3) {
        return false;
    }
    out.state = state;
    out.utime_ticks = ut;
    out.stime_ticks = st;
    out.nice = nice;
    return true;
}

int mach_thread_info(uint32_t port, int flavor, int32_t* info, uint32_t* count) {
    if (!info || !count) return kKernInvalidArgument;
    const auto tid = static_cast<int32_t>(port);
    ProcTaskStat ps;
    if (!read_task_stat(tid, ps)) return kKernInvalidArgument;  // no such thread
    const long hz = sysconf(_SC_CLK_TCK) > 0 ? sysconf(_SC_CLK_TCK) : 100;
    const uint64_t user_us = ps.utime_ticks * 1000000ULL / static_cast<uint64_t>(hz);
    const uint64_t sys_us = ps.stime_ticks * 1000000ULL / static_cast<uint64_t>(hz);
    // TH_STATE_RUNNING 1, STOPPED 2, WAITING 3, UNINTERRUPTIBLE 4, HALTED 5
    const int run_state = ps.state == 'R' ? 1 : ps.state == 'S' ? 3 : ps.state == 'D' ? 4 : ps.state == 'T' ? 2 : 5;
    int suspend_count = 0;
    {
        std::lock_guard lock(g_suspend_mtx);
        if (ThreadSlot* s = slot_find(tid)) suspend_count = s->suspend_count;
    }
    const int priority = std::clamp(31 - static_cast<int>(ps.nice), 0, 63);
    if (flavor == 3) {  // THREAD_BASIC_INFO
        if (*count < 10) return kKernInvalidArgument;
        int32_t b[10] = {static_cast<int32_t>(user_us / 1000000), static_cast<int32_t>(user_us % 1000000),
                         static_cast<int32_t>(sys_us / 1000000), static_cast<int32_t>(sys_us % 1000000),
                         0 /* cpu_usage */, 1 /* POLICY_TIMESHARE */, run_state, 0 /* flags */, suspend_count, 0};
        std::memcpy(info, b, sizeof(b));
        *count = 10;
        return kKernSuccess;
    }
    if (flavor == 4) {  // THREAD_IDENTIFIER_INFO: thread_id, thread_handle, dispatch_qaddr
        if (*count < 6) return kKernInvalidArgument;
        const uint64_t v[3] = {static_cast<uint64_t>(tid), static_cast<uint64_t>(tid), 0};
        std::memcpy(info, v, sizeof(v));
        *count = 6;
        return kKernSuccess;
    }
    if (flavor == 5) {  // THREAD_EXTENDED_INFO
        if (*count < 28) return kKernInvalidArgument;
        struct {
            uint64_t user_ns, system_ns;
            int32_t cpu_usage, policy, run_state, flags, sleep_time, curpri, priority, maxpriority;
            char name[64];
        } e{};
        static_assert(sizeof(e) == 112);
        e.user_ns = user_us * 1000;
        e.system_ns = sys_us * 1000;
        e.policy = 1;
        e.run_state = run_state;
        e.curpri = e.priority = priority;
        e.maxpriority = 63;
        std::snprintf(e.name, sizeof(e.name), "%s", ps.comm);
        std::memcpy(info, &e, sizeof(e));
        *count = 28;
        return kKernSuccess;
    }
    MLR_LOGW(kTag, "thread_info(flavor %d) from %s: not answered (KERN_INVALID_ARGUMENT)", flavor,
             caller_text(__builtin_return_address(0)).c_str());
    return kKernInvalidArgument;
}

// --- pthread *_np -----------------------------------------------------------------------------------------------------
pthread_t g_game_main = 0;
std::mutex g_port_mtx;
std::unordered_map<uint32_t, pthread_t> g_pthread_by_port;

// `t` may be the game's handle (guest_pthread.hpp); the map holds host pthread_t values.
uint32_t port_of(pthread_t t) {
    if (t) {
        t = guest_to_host(t);
        if (!t) return 0;  // MACH_PORT_NULL: the thread is gone
    }
    const pid_t tid = (t == 0 || pthread_equal(t, pthread_self())) ? gettid() : pthread_gettid_np(t);
    std::lock_guard lock(g_port_mtx);
    g_pthread_by_port[static_cast<uint32_t>(tid)] = t ? t : pthread_self();
    return static_cast<uint32_t>(tid);
}

struct StackOverride {
    pthread_t thread;
    uint8_t* lo;
    size_t size;
};
std::mutex g_stack_override_mtx;
std::vector<StackOverride> g_stack_overrides;

bool thread_stack(pthread_t t, uint8_t** lo, size_t* size) {
    {
        std::lock_guard lock(g_stack_override_mtx);
        for (const StackOverride& o : g_stack_overrides) {
            if (pthread_equal(o.thread, t)) {
                *lo = o.lo;
                *size = o.size;
                return true;
            }
        }
    }
    pthread_attr_t a;
    if (pthread_getattr_np(t, &a) != 0) return false;
    void* base = nullptr;
    size_t sz = 0;
    pthread_attr_getstack(&a, &base, &sz);
    pthread_attr_destroy(&a);
    *lo = static_cast<uint8_t*>(base);
    *size = sz;
    return base != nullptr;
}

// --- mach_vm_remap ------------------------------------------------------------------------------------------------------
struct MapInfo {
    uintptr_t lo = 0, hi = 0;
    int prot = 0;
    bool shared = false;
};
bool find_mapping(uintptr_t addr, MapInfo& out) {
    FILE* f = std::fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (std::fgets(line, sizeof(line), f)) {
        unsigned long lo = 0, hi = 0;
        char perms[8] = {};
        if (std::sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) != 3) continue;
        if (addr >= lo && addr < hi) {
            out.lo = lo;
            out.hi = hi;
            out.prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
                       (perms[2] == 'x' ? PROT_EXEC : 0);
            out.shared = perms[3] == 's';
            found = true;
            break;
        }
    }
    std::fclose(f);
    return found;
}

// mach_vm_remap(target, *address, size, mask, flags, src_task, src_address, copy, *cur_prot, *max_prot, inheritance)
int mach_vm_remap_impl(uint32_t, uint64_t* address, uint64_t size, uint64_t mask, int flags, uint32_t,
                       uint64_t src, int copy, int* cur_prot, int* max_prot, int) {
    constexpr int kAnywhere = 0x1, kOverwrite = 0x4000;
    constexpr int kNoSpace = 3, kInvalidAddress = 1;
    if (!address || size == 0) return kKernInvalidArgument;
    const uint64_t pg = static_cast<uint64_t>(getpagesize());
    const size_t len = static_cast<size_t>((size + (src & (pg - 1)) + pg - 1) & ~(pg - 1));
    const uintptr_t src_page = static_cast<uintptr_t>(src & ~(pg - 1));
    MapInfo mi;
    if (!find_mapping(src_page, mi) || src_page + len > mi.hi) return kInvalidAddress;
    void* want = (flags & kAnywhere) ? nullptr : reinterpret_cast<void*>(*address);
    if (want && reinterpret_cast<uintptr_t>(want) < (uintptr_t{1} << 32)) return kNoSpace;  // ART's heap lives there
    (void)mask;
    void* dst = MAP_FAILED;
    if (copy) {
        const int fixed = want ? ((flags & kOverwrite) ? MAP_FIXED : 0x100000 /* MAP_FIXED_NOREPLACE */) : 0;
        dst = ::mmap(want, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | fixed, -1, 0);
        if (dst == MAP_FAILED) return kNoSpace;
        std::memcpy(dst, reinterpret_cast<void*>(src_page), len);
        ::mprotect(dst, len, mi.prot);
    } else if (mi.shared) {
        // A shared mapping: mremap with old size 0 maps the same pages a second time.
        const int mflags = MREMAP_MAYMOVE | (want ? MREMAP_FIXED : 0);
        dst = want ? ::mremap(reinterpret_cast<void*>(src_page), 0, len, mflags, want)
                   : ::mremap(reinterpret_cast<void*>(src_page), 0, len, mflags);
        if (dst == MAP_FAILED) return kNoSpace;
    } else {
        MLR_LOGW(kTag, "mach_vm_remap(share 0x%llx, %llu bytes) from %s: private anonymous memory cannot be mapped "
                 "twice on Linux (KERN_FAILURE); the caller's fallback is used",
                 static_cast<unsigned long long>(src), static_cast<unsigned long long>(size),
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernFailure;
    }
    *address = reinterpret_cast<uint64_t>(dst) + (src & (pg - 1));
    if (cur_prot) *cur_prot = mi.prot;
    if (max_prot) *max_prot = PROT_READ | PROT_WRITE | PROT_EXEC;
    return kKernSuccess;
}

// --- file calls -------------------------------------------------------------------------------------------------------
int utimes_impl(const char* path, const DarwinTimeval* tv) {
    const std::string host = remap_darwin_path(path);
    note_host_path_changed(host);
    timeval h[2];
    if (tv) {
        h[0] = tv_from_darwin(tv[0]);
        h[1] = tv_from_darwin(tv[1]);
    }
    return ::utimes(host.c_str(), tv ? h : nullptr) == 0 ? 0 : fail_host();
}
int futimes_impl(int fd, const DarwinTimeval* tv) {
    timeval h[2];
    if (tv) {
        h[0] = tv_from_darwin(tv[0]);
        h[1] = tv_from_darwin(tv[1]);
    }
    return ::futimes(fd, tv ? h : nullptr) == 0 ? 0 : fail_host();
}
// Darwin UTIME_NOW -1, UTIME_OMIT -2; Linux (1 << 30) - 1 and (1 << 30) - 2.
timespec ts_from_darwin(const DarwinTimespec& d) {
    timespec t{static_cast<time_t>(d.tv_sec), static_cast<long>(d.tv_nsec)};
    if (d.tv_nsec == -1) t.tv_nsec = UTIME_NOW;
    else if (d.tv_nsec == -2) t.tv_nsec = UTIME_OMIT;
    return t;
}
int futimens_impl(int fd, const DarwinTimespec* ts) {
    timespec h[2];
    if (ts) {
        h[0] = ts_from_darwin(ts[0]);
        h[1] = ts_from_darwin(ts[1]);
    }
    return ::futimens(fd, ts ? h : nullptr) == 0 ? 0 : fail_host();
}

// Darwin struct statfs (arm64, 64-bit inodes): 2168 bytes.
struct DarwinStatfs {
    uint32_t f_bsize;
    int32_t f_iosize;
    uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    int32_t f_fsid[2];
    uint32_t f_owner, f_type, f_flags, f_fssubtype;
    char f_fstypename[16];
    char f_mntonname[1024];
    char f_mntfromname[1024];
    uint32_t f_flags_ext;
    uint32_t f_reserved[7];
};
static_assert(sizeof(DarwinStatfs) == 2168);
int fstatfs_impl(int fd, DarwinStatfs* out) {
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    struct statvfs sv {};
    if (::fstatvfs(fd, &sv) != 0) return fail_host();
    std::memset(out, 0, sizeof(*out));
    out->f_bsize = static_cast<uint32_t>(sv.f_frsize ? sv.f_frsize : sv.f_bsize);
    out->f_iosize = static_cast<int32_t>(sv.f_bsize);
    out->f_blocks = sv.f_blocks;
    out->f_bfree = sv.f_bfree;
    out->f_bavail = sv.f_bavail;
    out->f_files = sv.f_files;
    out->f_ffree = sv.f_ffree;
    out->f_owner = getuid();
    out->f_type = 0x1a;  // apfs, as statfs answers for a path
    std::strncpy(out->f_fstypename, "apfs", sizeof(out->f_fstypename) - 1);
    std::strncpy(out->f_mntonname, "/", sizeof(out->f_mntonname) - 1);
    std::strncpy(out->f_mntfromname, "/dev/disk1s1", sizeof(out->f_mntfromname) - 1);
    return 0;
}

int fsctl_impl(const char* path, unsigned long request, void*, unsigned int) {
    MLR_LOGW(kTag, "fsctl('%s', 0x%lx) from %s: file-system controls of APFS/HFS+ do not exist on Android's file "
             "systems: -1 (ENOTSUP)", path ? path : "(null)", request, caller_text(__builtin_return_address(0)).c_str());
    set_err(kDarwinENOTSUP);
    return -1;
}

// clonefile(src, dst, flags): a copy-on-write clone (FICLONE) where the file system has it; Android's ext4 / f2fs do
// not, and macOS answers ENOTSUP for a volume without clones -- LLVM's copy_file then copies with copyfile.
// A Mac's extended attributes (com.apple.quarantine and the like): no file here has one, so a name is always "not found"
// (ENOATTR) for a file that exists.
int no_xattr(const char* path) {
    struct stat st{};
    if (!path || ::stat(remap_darwin_path(path).c_str(), &st) != 0) return fail_host();
    set_err(kDarwinENOATTR);
    return -1;
}

// Through darwin_read for every part, so that a network game's file reads through its cache; ends at a short read.
ssize_t readv_impl(int fd, const iovec* iov, int count) {
    if (count < 0 || count > 1024 || (count > 0 && !iov)) {
        set_err(22);  // EINVAL
        return -1;
    }
    ssize_t total = 0;
    for (int i = 0; i < count; ++i) {
        if (iov[i].iov_len == 0) continue;
        const ssize_t r = darwin_read(fd, iov[i].iov_base, iov[i].iov_len);
        if (r < 0) return total > 0 ? total : -1;
        total += r;
        if (static_cast<size_t>(r) < iov[i].iov_len) break;
    }
    return total;
}

int mkfifo_impl(const char* path, uint32_t mode) {
    if (!path) {
        set_err(14);  // EFAULT
        return -1;
    }
    const std::string host = remap_darwin_path(path);
    note_host_path_changed(host);
    return ::mkfifo(host.c_str(), mode & 07777) == 0 ? 0 : fail_host();
}

int clonefile_impl(const char* src, const char* dst, uint32_t) {
    const std::string hs = remap_darwin_path(src);
    // A network game's file (runtime/vfs): the source is fetched whole, the copy lands in the overlay.
    const vfs::OpenPlan dplan = vfs::plan_open(remap_darwin_path(dst), O_WRONLY | O_CREAT | O_EXCL, true);
    const std::string& hd = dplan.path;
    note_host_path_changed(hd);
    if (!vfs::ensure_file(hs) || dplan.err) {
        set_err(kDarwinEIO);
        return -1;
    }
    const int in = ::open(hs.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail_host();
    struct stat st {};
    ::fstat(in, &st);
    const int out = ::open(hd.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, st.st_mode & 07777);
    if (out < 0) {
        ::close(in);
        return fail_host();
    }
    const int rc = ::ioctl(out, FICLONE, in);
    const int err = errno;
    ::close(in);
    ::close(out);
    if (rc == 0) return 0;
    ::unlink(hd.c_str());
    set_err(err == EXDEV ? kDarwinEXDEV : kDarwinENOTSUP);
    return -1;
}

// The bytes (COPYFILE_DATA 8) and the mode and times (COPYFILE_STAT 2) of `in` (whose stat is `st`) into `out`.
int copy_fd_contents(int in, int out, const struct stat& st, uint32_t flags) {
    int rc = 0;
    if (flags & 8) {
        std::vector<char> buf(1 << 20);
        for (;;) {
            const ssize_t n = ::read(in, buf.data(), buf.size());
            if (n < 0) {
                rc = fail_host();
                break;
            }
            if (n == 0) break;
            for (ssize_t done = 0; done < n;) {
                const ssize_t w = ::write(out, buf.data() + done, static_cast<size_t>(n - done));
                if (w < 0) {
                    rc = fail_host();
                    break;
                }
                done += w;
            }
            if (rc) break;
        }
    }
    if (rc == 0 && (flags & 2)) {
        ::fchmod(out, st.st_mode & 07777);
        const timespec times[2] = {st.st_atim, st.st_mtim};
        ::futimens(out, times);
    }
    return rc;
}

// copyfile(from, to, state, flags): COPYFILE_DATA 8 copies the bytes, COPYFILE_STAT 2 the mode and times; ACLs and
// extended attributes (1, 4) are not kept on Android's files and are skipped, as macOS skips them where a volume has
// none. COPYFILE_EXCL 1 << 17, COPYFILE_RECURSIVE 1 << 15 (a folder is refused: ENOTSUP).
int copyfile_impl(const char* from, const char* to, void* state, uint32_t flags) {
    if (state) SYS_ONCE("copyfile", "a copyfile_state_t is not used: the call copies as with NULL");
    if (flags & (1u << 15)) {
        set_err(kDarwinENOTSUP);
        return -1;
    }
    const std::string hf = remap_darwin_path(from);
    const int oflags = O_WRONLY | O_CREAT | O_CLOEXEC | ((flags & (1u << 17)) ? O_EXCL : O_TRUNC);
    // A network game's file (runtime/vfs): the source is fetched whole, the copy lands in the overlay.
    const vfs::OpenPlan tplan = vfs::plan_open(remap_darwin_path(to), oflags, true);
    const std::string& ht = tplan.path;
    note_host_path_changed(ht);
    if (!vfs::ensure_file(hf) || tplan.err) {
        set_err(kDarwinEIO);
        return -1;
    }
    const int in = ::open(hf.c_str(), O_RDONLY | O_CLOEXEC);
    if (in < 0) return fail_host();
    struct stat st {};
    if (::fstat(in, &st) != 0 || S_ISDIR(st.st_mode)) {
        ::close(in);
        set_err(S_ISDIR(st.st_mode) ? kDarwinEISDIR : kDarwinEIO);
        return -1;
    }
    const int out = ::open(ht.c_str(), oflags, st.st_mode & 07777);
    if (out < 0) {
        const int r = fail_host();
        ::close(in);
        return r;
    }
    const int rc = copy_fd_contents(in, out, st, flags);
    ::close(in);
    ::close(out);
    return rc;
}

// fcopyfile(from_fd, to_fd, state, flags): copyfile between two open descriptors (guest descriptors are host ones),
// the bytes from each one's current offset, as macOS copies them. 0.3.35: unresolved, so .NET's File.Copy
// (SystemNative_CopyFile: fcopyfile(in, out, NULL, COPYFILE_ALL)) left the copy empty: Paralives' new game is a copy
// of Main.mod/DefaultNewGames, and loading the empty copy threw NullReferenceException in SavedGameManager.LoadNewGame.
int fcopyfile_impl(int from_fd, int to_fd, void* state, uint32_t flags) {
    if (state) SYS_ONCE("fcopyfile", "a copyfile_state_t is not used: the call copies as with NULL");
    struct stat st {};
    if (::fstat(from_fd, &st) != 0) return fail_host();
    if (S_ISDIR(st.st_mode)) {
        set_err(kDarwinEISDIR);
        return -1;
    }
    return copy_fd_contents(from_fd, to_fd, st, flags);
}

// --- uname, confstr, getpwuid -----------------------------------------------------------------------------------------
// struct utsname on Darwin: five fields of 256 characters. The values are the macOS this runtime presents (sysctl
// kern.ostype / kern.osrelease / kern.version / hw.machine, darwin_sysctl_env.cpp).
int uname_impl(char* out) {
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    std::memset(out, 0, 5 * 256);
    struct utsname h {};
    ::uname(&h);
    std::snprintf(out, 256, "Darwin");
    std::snprintf(out + 256, 256, "%s", h.nodename[0] ? h.nodename : "localhost");
    std::snprintf(out + 512, 256, "24.5.0");
    std::snprintf(out + 768, 256,
                  "Darwin Kernel Version 24.5.0: Thu Apr 17 11:00:00 PDT 2025; root:xnu-11417.121.6~2/RELEASE_ARM64_T8132");
    std::snprintf(out + 1024, 256, "arm64");
    return 0;
}

std::string env_dir(const char* var, const char* fallback) {
    const char* v = std::getenv(var);
    std::string s = (v && *v) ? v : fallback;
    if (s.empty() || s.back() != '/') s += '/';
    return s;
}
// confstr: _CS_PATH 1; _CS_DARWIN_USER_DIR 65536, _CS_DARWIN_USER_TEMP_DIR 65537, _CS_DARWIN_USER_CACHE_DIR 65538
// (macOS answers with a trailing '/'). The length with the terminating NUL; 0 and EINVAL for an unknown name.
size_t confstr_impl(int name, char* buf, size_t len) {
    std::string v;
    switch (name) {
        case 1: v = "/usr/bin:/bin:/usr/sbin:/sbin"; break;
        case 65536: v = env_dir("HOME", "/data/local/tmp"); break;
        case 65537: v = env_dir("TMPDIR", "/data/local/tmp"); break;
        case 65538: v = env_dir("HOME", "/data/local/tmp") + "Library/Caches/"; break;
        default:
            MLR_LOGW(kTag, "confstr(%d) from %s: not a known name (EINVAL)", name,
                     caller_text(__builtin_return_address(0)).c_str());
            set_err(kDarwinEINVAL);
            return 0;
    }
    if (buf && len) {
        const size_t n = std::min(len - 1, v.size());
        std::memcpy(buf, v.data(), n);
        buf[n] = 0;
    }
    return v.size() + 1;
}

// Darwin struct passwd (72 bytes): name, passwd, uid, gid, change, class, gecos, dir, shell, expire.
struct DarwinPasswd {
    const char* pw_name;
    const char* pw_passwd;
    uint32_t pw_uid;
    uint32_t pw_gid;
    int64_t pw_change;
    const char* pw_class;
    const char* pw_gecos;
    const char* pw_dir;
    const char* pw_shell;
    int64_t pw_expire;
};
static_assert(sizeof(DarwinPasswd) == 72);
void fill_passwd(DarwinPasswd* p, uint32_t uid, const char* name, const char* home) {
    p->pw_name = name;
    p->pw_passwd = "*";
    p->pw_uid = uid;
    p->pw_gid = uid;
    p->pw_change = 0;
    p->pw_class = "";
    p->pw_gecos = "Player";
    p->pw_dir = home;
    p->pw_shell = "/bin/zsh";
    p->pw_expire = 0;
}
// The one user of this process: the app's uid, named "player" (NSUserName), home = HOME.
DarwinPasswd* getpwuid_impl(uint32_t uid) {
    if (uid != getuid() && uid != geteuid()) return nullptr;  // macOS: no entry, errno untouched
    static DarwinPasswd s_pw;
    static std::string s_home;
    s_home = env_dir("HOME", "/data/local/tmp");
    if (s_home.size() > 1) s_home.pop_back();
    fill_passwd(&s_pw, uid, "player", s_home.c_str());
    return &s_pw;
}
int getpwuid_r_impl(uint32_t uid, DarwinPasswd* pw, char* buf, size_t buflen, DarwinPasswd** result) {
    if (result) *result = nullptr;
    if (uid != getuid() && uid != geteuid()) return 0;  // not found
    std::string home = env_dir("HOME", "/data/local/tmp");
    if (home.size() > 1) home.pop_back();
    const size_t need = 7 + home.size() + 1;
    if (!pw || !buf || buflen < need) return kDarwinERANGE;
    std::memcpy(buf, "player", 7);
    std::memcpy(buf + 7, home.c_str(), home.size() + 1);
    fill_passwd(pw, uid, buf, buf + 7);
    if (result) *result = pw;
    return 0;
}
// getpwnam_r: the one user, "player" (see getpwuid_impl); any other name is not found (0, *result NULL).
int getpwnam_r_impl(const char* name, DarwinPasswd* pw, char* buf, size_t buflen, DarwinPasswd** result) {
    if (result) *result = nullptr;
    if (!name || std::strcmp(name, "player") != 0) return 0;
    return getpwuid_r_impl(getuid(), pw, buf, buflen, result);
}
// struct group has the same layout in both libraries (name, passwd, gid, members); the one group is the user's own,
// "player", with the user as its member. getgrgid_r / getgrnam_r: 0 with *result NULL when not found, ERANGE when the
// buffer is too small.
struct DarwinGroup {
    char* gr_name;
    char* gr_passwd;
    uint32_t gr_gid;
    char** gr_mem;
};
static_assert(sizeof(DarwinGroup) == 32);
int group_r(uint32_t gid, DarwinGroup* gr, char* buf, size_t buflen, DarwinGroup** result) {
    if (result) *result = nullptr;
    if (gid != getgid() && gid != getegid()) return 0;
    // buf: [char* mem[2]] "player\0" "*\0"
    const size_t need = 2 * sizeof(char*) + 7 + 2;
    if (!gr || !buf || buflen < need) return kDarwinERANGE;
    auto** mem = reinterpret_cast<char**>(buf);
    char* name = buf + 2 * sizeof(char*);
    std::memcpy(name, "player", 7);
    std::memcpy(name + 7, "*", 2);
    mem[0] = name;
    mem[1] = nullptr;
    gr->gr_name = name;
    gr->gr_passwd = name + 7;
    gr->gr_gid = gid;
    gr->gr_mem = mem;
    if (result) *result = gr;
    return 0;
}

// --- regex: NetBSD's regex in Bionic and Apple's (from FreeBSD / TRE) share regex_t's 32-byte layout, the flag bits and
// the error numbers; regoff_t is 64-bit in both. Darwin-only cflags: REG_ENHANCED 0x100, REG_MINIMAL 0x200.
int regcomp_impl(regex_t* re, const char* pattern, int cflags) {
    if (cflags & 0x300) {
        SYS_ONCE("regcomp", "REG_ENHANCED / REG_MINIMAL (Apple extensions) are not available: compiled without them");
    }
    return ::regcomp(re, pattern, cflags & 0xff);
}

// --- sendmsg / recvmsg: Darwin msghdr has 32-bit iovlen / controllen; control messages have a 12-byte header aligned
// to 4 (Linux: 16 bytes, aligned to 8). SOL_SOCKET is 0xffff on Darwin, 1 on Linux; SCM_RIGHTS is 1 on both.
struct DarwinMsghdr {
    void* msg_name;
    uint32_t msg_namelen;
    iovec* msg_iov;
    int32_t msg_iovlen;
    void* msg_control;
    uint32_t msg_controllen;
    int32_t msg_flags;
};
static_assert(sizeof(DarwinMsghdr) == 48);
constexpr size_t dalign(size_t n) { return (n + 3) & ~size_t{3}; }
constexpr int kDarwinSolSocket = 0xffff;

int af_to_host(int af) { return af == 30 ? AF_INET6 : af; }
int af_to_darwin(int af) { return af == AF_INET6 ? 30 : af; }
socklen_t sockaddr_to_host(const void* in, socklen_t len, sockaddr_storage& h) {
    std::memset(&h, 0, sizeof(h));
    if (!in || len < 2) return 0;
    const socklen_t n = std::min<socklen_t>(len, sizeof(h));
    std::memcpy(&h, in, n);
    h.ss_family = static_cast<sa_family_t>(af_to_host(static_cast<const uint8_t*>(in)[1]));
    return n;
}
socklen_t sockaddr_to_darwin(const sockaddr_storage& h, socklen_t hlen, void* out, socklen_t cap) {
    uint8_t tmp[sizeof(sockaddr_storage)] = {};
    std::memcpy(tmp, &h, std::min<size_t>(hlen, sizeof(tmp)));
    tmp[0] = static_cast<uint8_t>(hlen);
    tmp[1] = static_cast<uint8_t>(af_to_darwin(h.ss_family));
    if (out && cap) std::memcpy(out, tmp, std::min<socklen_t>(cap, hlen));
    return hlen;
}
int msg_flags_to_host(int f) {
    int h = f & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
    if (f & 0x8) h |= MSG_EOR;
    if (f & 0x40) h |= MSG_WAITALL;
    if (f & 0x80) h |= MSG_DONTWAIT;
    if (f & 0x80000) h |= MSG_NOSIGNAL;
    return h;
}
int msg_flags_to_darwin(int h) {
    int f = h & (MSG_OOB | MSG_PEEK | MSG_DONTROUTE);
    if (h & MSG_EOR) f |= 0x8;
    if (h & MSG_TRUNC) f |= 0x10;
    if (h & MSG_CTRUNC) f |= 0x20;
    return f;
}
// Darwin control messages -> Linux. false when a message cannot be expressed (EINVAL).
bool cmsgs_to_host(const DarwinMsghdr* m, std::vector<uint8_t>& out) {
    out.clear();
    const auto* p = static_cast<const uint8_t*>(m->msg_control);
    for (size_t off = 0; p && off + 12 <= m->msg_controllen;) {
        uint32_t len;
        int32_t level, type;
        std::memcpy(&len, p + off, 4);
        std::memcpy(&level, p + off + 4, 4);
        std::memcpy(&type, p + off + 8, 4);
        if (len < 12 || off + len > m->msg_controllen) return false;
        const size_t data = len - 12;
        const size_t at_ = out.size();
        out.resize(at_ + CMSG_SPACE(data));
        auto* c = reinterpret_cast<cmsghdr*>(out.data() + at_);
        c->cmsg_len = CMSG_LEN(data);
        c->cmsg_level = level == kDarwinSolSocket ? SOL_SOCKET : level;
        c->cmsg_type = type;
        if (level != kDarwinSolSocket || type != SCM_RIGHTS) {
            SYS_ONCE("sendmsg control message", "a control message other than SCM_RIGHTS is passed with its numbers as is");
        }
        std::memcpy(CMSG_DATA(c), p + off + 12, data);
        off += dalign(len);
    }
    return true;
}
// Linux control messages -> Darwin, into the caller's buffer; sets MSG_CTRUNC when it does not fit.
uint32_t cmsgs_to_darwin(msghdr& hm, DarwinMsghdr* m) {
    auto* out = static_cast<uint8_t*>(m->msg_control);
    const uint32_t cap = out ? m->msg_controllen : 0;
    uint32_t used = 0;
    for (cmsghdr* c = CMSG_FIRSTHDR(&hm); c; c = CMSG_NXTHDR(&hm, c)) {
        const size_t data = c->cmsg_len - CMSG_LEN(0);
        const uint32_t len = static_cast<uint32_t>(12 + data);
        if (used + len > cap) {
            m->msg_flags |= 0x20;  // MSG_CTRUNC
            break;
        }
        const int32_t level = c->cmsg_level == SOL_SOCKET ? kDarwinSolSocket : c->cmsg_level;
        const int32_t type = c->cmsg_type;
        std::memcpy(out + used, &len, 4);
        std::memcpy(out + used + 4, &level, 4);
        std::memcpy(out + used + 8, &type, 4);
        std::memcpy(out + used + 12, CMSG_DATA(c), data);
        used += static_cast<uint32_t>(std::min<size_t>(dalign(len), cap - used));
    }
    return used;
}
// Socket journal (MLR_NET, 0.2.22: a Palworld join left no trace below HTTP): per socket its creation, bind, connect,
// the first datagrams sent and received with their addresses, and every error other than "would block" with both errno
// values -- at most kJournalPerFd lines per socket and kJournalTotal in all. Addresses are the game's peers (servers,
// relays, players); no payload is logged.
namespace sockjournal {
constexpr uint32_t kJournalPerFd = 6;
constexpr uint32_t kJournalTotal = 600;
std::mutex g_mtx;
std::unordered_map<int, uint32_t> g_lines;  // fd -> lines logged since socket() / accept()
uint32_t g_total = 0;
constexpr const char* kNetTag = "MLR_NET";

std::string addr_text(const sockaddr_storage& h) {
    char ip[INET6_ADDRSTRLEN] = "?";
    if (h.ss_family == AF_INET) {
        const auto* a = reinterpret_cast<const sockaddr_in*>(&h);
        inet_ntop(AF_INET, &a->sin_addr, ip, sizeof(ip));
        return std::string(ip) + ":" + std::to_string(ntohs(a->sin_port));
    }
    if (h.ss_family == AF_INET6) {
        const auto* a = reinterpret_cast<const sockaddr_in6*>(&h);
        inet_ntop(AF_INET6, &a->sin6_addr, ip, sizeof(ip));
        return "[" + std::string(ip) + "]:" + std::to_string(ntohs(a->sin6_port));
    }
    return "family " + std::to_string(h.ss_family);
}
// Whether one more line for `fd` may be logged (`fresh`: the socket was just made, its count restarts).
bool take(int fd, bool fresh = false) {
    std::lock_guard lock(g_mtx);
    if (g_total >= kJournalTotal) return false;
    uint32_t& n = g_lines[fd];
    if (fresh) n = 0;
    if (n >= kJournalPerFd) return false;
    ++n;
    ++g_total;
    return true;
}
const char* type_text(int type) {
    switch (type & 0xf) {
        case SOCK_STREAM: return "TCP";
        case SOCK_DGRAM: return "UDP";
        case SOCK_RAW: return "raw";
        default: return "other";
    }
}
// "errno 101 (Linux) = 51 (Darwin) Network is unreachable"
std::string err_text(int host_errno) {
    return "errno " + std::to_string(host_errno) + " (Linux) = " + std::to_string(linux_errno_to_darwin(host_errno)) +
           " (Darwin) " + std::strerror(host_errno);
}
bool would_block(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINPROGRESS || e == EINTR; }
}  // namespace sockjournal

bool sockjournal_take(int fd) { return sockjournal::take(fd); }
bool sockjournal_would_block(int e) { return sockjournal::would_block(e); }
std::string sockjournal_addr(const sockaddr_storage& h) { return sockjournal::addr_text(h); }
std::string sockjournal_err(int e) { return sockjournal::err_text(e); }

ssize_t sendmsg_impl(int fd, const DarwinMsghdr* m, int flags) {
    if (!m) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    sockaddr_storage name{};
    msghdr hm{};
    if (m->msg_name) {
        hm.msg_name = &name;
        hm.msg_namelen = sockaddr_to_host(m->msg_name, m->msg_namelen, name);
    }
    hm.msg_iov = m->msg_iov;
    hm.msg_iovlen = static_cast<size_t>(std::max(m->msg_iovlen, 0));
    std::vector<uint8_t> ctl;
    if (m->msg_control && m->msg_controllen) {
        if (!cmsgs_to_host(m, ctl)) {
            set_err(kDarwinEINVAL);
            return -1;
        }
        hm.msg_control = ctl.data();
        hm.msg_controllen = ctl.size();
    }
    const ssize_t n = ::sendmsg(fd, &hm, msg_flags_to_host(flags) | MSG_NOSIGNAL);
    const int e = errno;
    if ((n >= 0 || !sockjournal_would_block(e)) && sockjournal_take(fd)) {
        MLR_LOGD("MLR_NET", "sendmsg(fd %d, %s) -> %s", fd, m->msg_name ? sockjournal_addr(name).c_str() : "connected peer",
                 n >= 0 ? (std::to_string(n) + " bytes").c_str() : sockjournal_err(e).c_str());
    }
    errno = e;
    return n < 0 ? fail_host() : n;
}
ssize_t recvmsg_impl(int fd, DarwinMsghdr* m, int flags) {
    if (!m) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    sockaddr_storage name{};
    msghdr hm{};
    hm.msg_name = m->msg_name ? &name : nullptr;
    hm.msg_namelen = m->msg_name ? sizeof(name) : 0;
    hm.msg_iov = m->msg_iov;
    hm.msg_iovlen = static_cast<size_t>(std::max(m->msg_iovlen, 0));
    std::vector<uint8_t> ctl;
    if (m->msg_control && m->msg_controllen) {
        ctl.resize(m->msg_controllen * 2 + 64);  // Linux headers are larger
        hm.msg_control = ctl.data();
        hm.msg_controllen = ctl.size();
    }
    const ssize_t n = ::recvmsg(fd, &hm, msg_flags_to_host(flags));
    const int e = errno;
    if ((n >= 0 || !sockjournal_would_block(e)) && sockjournal_take(fd)) {
        MLR_LOGD("MLR_NET", "recvmsg(fd %d) -> %s from %s", fd,
                 n >= 0 ? (std::to_string(n) + " bytes").c_str() : sockjournal_err(e).c_str(),
                 n >= 0 && m->msg_name && hm.msg_namelen ? sockjournal_addr(name).c_str() : "-");
    }
    errno = e;
    if (n < 0) return fail_host();
    if (m->msg_name) m->msg_namelen = sockaddr_to_darwin(name, hm.msg_namelen, m->msg_name, m->msg_namelen);
    m->msg_flags = msg_flags_to_darwin(hm.msg_flags);
    m->msg_controllen = hm.msg_controllen ? cmsgs_to_darwin(hm, m) : 0;
    return n;
}

// --- Sockets with Darwin addresses (0.2.20) -------------------------------------------------------------------------
// The game builds and reads sockaddrs in Darwin's layout (sa_len in byte 0, the family in byte 1, AF_INET6 = 30) and
// its flags with Darwin's values (MSG_WAITALL 0x40 is Linux's MSG_DONTWAIT; MSG_DONTWAIT is 0x80). Until 0.2.20
// socket / connect / bind / sendto / recvfrom / accept / getaddrinfo went to Bionic as they were: an address the game
// filled in itself (a UDP socket bound to INADDR_ANY, as the EOS SDK's P2P layer does) read as family 0x0210 and
// failed with EAFNOSUPPORT, socket(AF_INET6) asked Linux for AF_TIPC, and getaddrinfo gave Linux sockaddrs that the
// game's getsockname / recvmsg (already converted) did not match. Now every address crosses in Darwin's form, and a
// send never raises SIGPIPE (Darwin code relies on SO_NOSIGPIPE, which Linux does not have).

// Sockets for ping (icmp_dgram.hpp). recv and recvfrom turn their replies into macOS's; recvmsg and read do not.
std::atomic<bool> g_icmp_any{false};
std::mutex g_icmp_mtx;
std::unordered_map<int, icmp::EchoIds> g_icmp_ids;  // by descriptor, under g_icmp_mtx

void icmp_socket_made(int fd) {
    std::lock_guard lock(g_icmp_mtx);
    g_icmp_ids[fd] = {};
    if (!g_icmp_any.exchange(true)) {
        MLR_LOGI(sockjournal::kNetTag, "The game pings (an ICMP datagram socket): replies get their IP header and the "
                 "identifier that was sent, as on a Mac");
    }
}

bool is_icmp_socket(int fd) {
    if (!g_icmp_any.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(g_icmp_mtx);
    const auto it = g_icmp_ids.find(fd);
    if (it == g_icmp_ids.end()) return false;
    int type = 0, protocol = 0;
    socklen_t tl = sizeof(type), pl = sizeof(protocol);
    if (::getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &tl) == 0 && type == SOCK_DGRAM &&
        ::getsockopt(fd, SOL_SOCKET, SO_PROTOCOL, &protocol, &pl) == 0 && protocol == IPPROTO_ICMP) {
        return true;
    }
    g_icmp_ids.erase(it);  // closed since: the number is something else's now
    return false;
}

void icmp_sent(int fd, const void* buf, size_t n) {
    if (!buf || !is_icmp_socket(fd)) return;
    std::lock_guard lock(g_icmp_mtx);
    g_icmp_ids[fd].sent(buf, n);
}

// recvfrom of such a socket.
ssize_t icmp_receive(int fd, void* buf, size_t n, int host_flags, sockaddr_storage& from, socklen_t& from_len) {
    if (!buf || n <= icmp::kIpHeader) {
        return ::recvfrom(fd, buf, n, host_flags, reinterpret_cast<sockaddr*>(&from), &from_len);
    }
    std::vector<uint8_t> in(std::min<size_t>(n - icmp::kIpHeader, 65535));
    const ssize_t r = ::recvfrom(fd, in.data(), in.size(), host_flags, reinterpret_cast<sockaddr*>(&from), &from_len);
    const int e = errno;
    if (r >= 0) {
        sockaddr_storage own{};
        socklen_t ol = sizeof(own);
        (void)::getsockname(fd, reinterpret_cast<sockaddr*>(&own), &ol);
        std::lock_guard lock(g_icmp_mtx);
        return static_cast<ssize_t>(icmp::to_darwin(static_cast<uint8_t*>(buf), n, in.data(), static_cast<size_t>(r), g_icmp_ids[fd],
                                                    reinterpret_cast<const sockaddr_in&>(from).sin_addr.s_addr,
                                                    reinterpret_cast<const sockaddr_in&>(own).sin_addr.s_addr));
    }
    errno = e;
    return r;
}

int socket_impl(int domain, int type, int protocol) {
    const int fd = ::socket(af_to_host(domain), type, protocol);
    const int e = errno;
    if (fd < 0) {
        MLR_LOGW(sockjournal::kNetTag, "socket(family %d, %s, proto %d) failed: %s", domain,
                 sockjournal::type_text(type), protocol, sockjournal::err_text(e).c_str());
        errno = e;
        return fail_host();
    }
    const int gfd = guest_fd_adopt(fd);
    if (af_to_host(domain) == AF_INET && type == SOCK_DGRAM && protocol == IPPROTO_ICMP) icmp_socket_made(gfd);
    if (sockjournal::take(gfd, true)) {
        MLR_LOGD(sockjournal::kNetTag, "socket(%s, %s, proto %d) -> fd %d", af_to_host(domain) == AF_INET6 ? "IPv6" :
                 af_to_host(domain) == AF_INET ? "IPv4" : "other family", sockjournal::type_text(type), protocol, gfd);
    }
    return gfd;
}
int connect_impl(int fd, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = sockaddr_to_host(addr, len, h);
    const int r = ::connect(fd, addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if (sockjournal::take(fd)) {
        MLR_LOGI(sockjournal::kNetTag, "connect(fd %d, %s) -> %s", fd, sockjournal::addr_text(h).c_str(),
                 r == 0 ? "0" : (e == EINPROGRESS ? "in progress (non-blocking)" : sockjournal::err_text(e).c_str()));
    }
    errno = e;
    return r == 0 ? 0 : fail_host();
}
int bind_impl(int fd, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = sockaddr_to_host(addr, len, h);
    const int r = ::bind(fd, addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if (sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "bind(fd %d, %s) -> %s", fd, sockjournal::addr_text(h).c_str(),
                 r == 0 ? "0" : sockjournal::err_text(e).c_str());
    }
    errno = e;
    return r == 0 ? 0 : fail_host();
}
ssize_t send_impl(int fd, const void* buf, size_t n, int flags) {
    icmp_sent(fd, buf, n);
    const ssize_t r = ::send(fd, buf, n, msg_flags_to_host(flags) | MSG_NOSIGNAL);
    if (r < 0) {
        const int e = errno;
        if (!sockjournal::would_block(e) && sockjournal::take(fd)) {
            MLR_LOGW(sockjournal::kNetTag, "send(fd %d, %zu bytes) failed: %s", fd, n, sockjournal::err_text(e).c_str());
        }
        errno = e;
        return fail_host();
    }
    return r;
}
ssize_t sendto_impl(int fd, const void* buf, size_t n, int flags, const void* addr, socklen_t len) {
    sockaddr_storage h{};
    const socklen_t hl = addr ? sockaddr_to_host(addr, len, h) : 0;
    icmp_sent(fd, buf, n);
    const ssize_t r = ::sendto(fd, buf, n, msg_flags_to_host(flags) | MSG_NOSIGNAL,
                               addr ? reinterpret_cast<const sockaddr*>(&h) : nullptr, hl);
    const int e = errno;
    if ((r >= 0 || !sockjournal::would_block(e)) && sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "sendto(fd %d, %zu bytes, %s) -> %s", fd, n,
                 addr ? sockjournal::addr_text(h).c_str() : "connected peer",
                 r >= 0 ? std::to_string(r).c_str() : sockjournal::err_text(e).c_str());
    }
    errno = e;
    return r < 0 ? fail_host() : r;
}
// A close() from another thread ends a blocked recv / accept on macOS; on Linux the call sleeps on. While one of these
// is in a call that may block, darwin_close shuts the socket down first (socket_wait_wake).
struct SocketWait {
    int fd;
    explicit SocketWait(int f) : fd(f) { socket_wait_add(fd, 1); }
    ~SocketWait() {
        const int e = errno;
        socket_wait_add(fd, -1);
        errno = e;
    }
    SocketWait(const SocketWait&) = delete;
    SocketWait& operator=(const SocketWait&) = delete;
};

ssize_t recv_impl(int fd, void* buf, size_t n, int flags) {
    const SocketWait wait(fd);
    sockaddr_storage from{};
    socklen_t from_len = sizeof(from);
    const ssize_t r = is_icmp_socket(fd) ? icmp_receive(fd, buf, n, msg_flags_to_host(flags), from, from_len)
                                         : ::recv(fd, buf, n, msg_flags_to_host(flags));
    if (r < 0) {
        const int e = errno;
        if (!sockjournal::would_block(e) && sockjournal::take(fd)) {
            MLR_LOGW(sockjournal::kNetTag, "recv(fd %d) failed: %s", fd, sockjournal::err_text(e).c_str());
        }
        errno = e;
        return fail_host();
    }
    return r;
}
ssize_t recvfrom_impl(int fd, void* buf, size_t n, int flags, void* addr, socklen_t* len) {
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    const SocketWait wait(fd);
    const ssize_t r = is_icmp_socket(fd)
                          ? icmp_receive(fd, buf, n, msg_flags_to_host(flags), h, hl)
                          : ::recvfrom(fd, buf, n, msg_flags_to_host(flags), reinterpret_cast<sockaddr*>(&h), &hl);
    const int e = errno;
    if ((r >= 0 || !sockjournal::would_block(e)) && sockjournal::take(fd)) {
        MLR_LOGD(sockjournal::kNetTag, "recvfrom(fd %d) -> %s from %s", fd,
                 r >= 0 ? (std::to_string(r) + " bytes").c_str() : sockjournal::err_text(e).c_str(),
                 r >= 0 && hl ? sockjournal::addr_text(h).c_str() : "-");
    }
    errno = e;
    if (r < 0) return fail_host();
    if (addr && len) *len = hl ? sockaddr_to_darwin(h, hl, addr, *len) : 0;
    return r;
}
int accept_impl(int fd, void* addr, socklen_t* len) {
    sockaddr_storage h{};
    socklen_t hl = sizeof(h);
    const SocketWait wait(fd);
    const int c = ::accept(fd, reinterpret_cast<sockaddr*>(&h), &hl);
    if (c < 0) return fail_host();
    if (addr && len) *len = sockaddr_to_darwin(h, hl, addr, *len);
    const int gc = guest_fd_adopt(c);
    if (sockjournal::take(gc, true)) {
        MLR_LOGI(sockjournal::kNetTag, "accept(fd %d) -> fd %d from %s", fd, gc, sockjournal::addr_text(h).c_str());
    }
    return gc;
}

// Darwin struct addrinfo has Bionic's field order (ai_canonname before ai_addr); its addresses are Darwin's and
// AI_NUMERICSERV is 0x1000 (Bionic 8). Bionic refuses AI_V4MAPPED / AI_ALL (EAI_BADFLAGS): dropped, as they only add
// IPv4-mapped IPv6 results. Each node of the list given to the game is one allocation (freeaddrinfo_impl).
struct DarwinAddrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    socklen_t ai_addrlen;
    char* ai_canonname;
    void* ai_addr;
    DarwinAddrinfo* ai_next;
};
int ai_flags_to_host(int f) {
    int h = f & (AI_PASSIVE | AI_CANONNAME | AI_NUMERICHOST | AI_ADDRCONFIG);
    if (f & 0x1000) h |= AI_NUMERICSERV;
    return h;
}
int getaddrinfo_impl(const char* node, const char* service, const DarwinAddrinfo* hints, DarwinAddrinfo** res) {
    if (!res) return EAI_FAIL;
    *res = nullptr;
    addrinfo hh{};
    if (hints) {
        hh.ai_flags = ai_flags_to_host(hints->ai_flags);
        hh.ai_family = af_to_host(hints->ai_family);
        hh.ai_socktype = hints->ai_socktype;
        hh.ai_protocol = hints->ai_protocol;
    }
    addrinfo* host = nullptr;
    const int rc = ::getaddrinfo(node, service, hints ? &hh : nullptr, &host);
    if (rc != 0) {
        if (rc == EAI_SYSTEM) set_err(linux_errno_to_darwin(errno));
        return rc;
    }
    DarwinAddrinfo** tail = res;
    for (const addrinfo* a = host; a; a = a->ai_next) {
        if (!a->ai_addr || a->ai_addrlen < 2) continue;
        const size_t cn = a->ai_canonname ? std::strlen(a->ai_canonname) + 1 : 0;
        auto* block = static_cast<uint8_t*>(std::calloc(1, sizeof(DarwinAddrinfo) + sizeof(sockaddr_storage) + cn));
        if (!block) break;
        auto* d = reinterpret_cast<DarwinAddrinfo*>(block);
        d->ai_flags = hints ? hints->ai_flags : 0;
        d->ai_family = af_to_darwin(a->ai_family);
        d->ai_socktype = a->ai_socktype;
        d->ai_protocol = a->ai_protocol;
        sockaddr_storage h{};
        const socklen_t hl = std::min<socklen_t>(a->ai_addrlen, sizeof(h));
        std::memcpy(&h, a->ai_addr, hl);
        d->ai_addr = block + sizeof(DarwinAddrinfo);
        d->ai_addrlen = sockaddr_to_darwin(h, hl, d->ai_addr, sizeof(sockaddr_storage));
        if (cn) {
            d->ai_canonname = reinterpret_cast<char*>(block + sizeof(DarwinAddrinfo) + sizeof(sockaddr_storage));
            std::memcpy(d->ai_canonname, a->ai_canonname, cn);
        }
        *tail = d;
        tail = &d->ai_next;
    }
    ::freeaddrinfo(host);
    return *res ? 0 : EAI_NONAME;
}
void freeaddrinfo_impl(DarwinAddrinfo* p) {
    while (p) {
        DarwinAddrinfo* next = p->ai_next;
        std::free(p);
        p = next;
    }
}

// --- getifaddrs: Darwin struct ifaddrs (same field order), sockaddrs with sa_len, AF_INET6 30, link-layer entries as
// AF_LINK (18) sockaddr_dl with an if_data record, IFF_MULTICAST 0x8000 (Linux 0x1000).
struct DarwinIfaddrs {
    DarwinIfaddrs* ifa_next;
    char* ifa_name;
    uint32_t ifa_flags;
    void* ifa_addr;
    void* ifa_netmask;
    void* ifa_dst;  // ifa_dstaddr / ifa_broadaddr (a macro name in Bionic's ifaddrs.h)
    void* ifa_data_;
};
struct DarwinIfData {
    uint8_t ifi_type, ifi_typelen, ifi_physical, ifi_addrlen, ifi_hdrlen, ifi_recvquota, ifi_xmitquota, ifi_unused1;
    uint32_t ifi_mtu, ifi_metric, ifi_baudrate, ifi_ipackets, ifi_ierrors, ifi_opackets, ifi_oerrors, ifi_collisions,
        ifi_ibytes, ifi_obytes, ifi_imcasts, ifi_omcasts, ifi_iqdrops, ifi_noproto, ifi_recvtiming, ifi_xmittiming;
    int32_t ifi_lastchange_sec, ifi_lastchange_usec;
    uint32_t ifi_unused2, ifi_hwassist, ifi_reserved1, ifi_reserved2;
};
static_assert(sizeof(DarwinIfData) == 96);

size_t darwin_sockaddr_size(const sockaddr* sa) {
    if (!sa) return 0;
    switch (sa->sa_family) {
        case AF_INET: return sizeof(sockaddr_in);
        case AF_INET6: return sizeof(sockaddr_in6);
        case AF_PACKET: {
            const auto* ll = reinterpret_cast<const sockaddr_ll*>(sa);
            return 8 + std::max<size_t>(12, IFNAMSIZ + ll->sll_halen);
        }
        default: return 0;
    }
}
// Writes the Darwin form of `sa` at `out` (darwin_sockaddr_size bytes).
void put_darwin_sockaddr(const sockaddr* sa, const char* ifname, uint8_t* out) {
    const size_t n = darwin_sockaddr_size(sa);
    if (sa->sa_family == AF_PACKET) {
        const auto* ll = reinterpret_cast<const sockaddr_ll*>(sa);
        const size_t nlen = std::min<size_t>(std::strlen(ifname), IFNAMSIZ);
        out[0] = static_cast<uint8_t>(n);
        out[1] = 18;  // AF_LINK
        const uint16_t index = static_cast<uint16_t>(ll->sll_ifindex);
        std::memcpy(out + 2, &index, 2);
        out[4] = ll->sll_hatype == 1 ? 6 /* IFT_ETHER */ : ll->sll_hatype == 772 ? 0x18 /* IFT_LOOP */ : 1;
        out[5] = static_cast<uint8_t>(nlen);
        out[6] = ll->sll_halen;
        out[7] = 0;
        std::memcpy(out + 8, ifname, nlen);
        std::memcpy(out + 8 + nlen, ll->sll_addr, ll->sll_halen);
        return;
    }
    std::memcpy(out, sa, n);
    out[0] = static_cast<uint8_t>(n);
    out[1] = static_cast<uint8_t>(af_to_darwin(sa->sa_family));
}
int getifaddrs_impl(DarwinIfaddrs** list) {
    if (!list) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    *list = nullptr;
    ifaddrs* host = nullptr;
    if (::getifaddrs(&host) != 0) return fail_host();
    DarwinIfaddrs** tail = list;
    for (ifaddrs* h = host; h; h = h->ifa_next) {
        const sockaddr* addrs[3] = {h->ifa_addr, h->ifa_netmask, h->ifa_dstaddr};
        if (h->ifa_addr && !darwin_sockaddr_size(h->ifa_addr)) continue;  // a family macOS does not list
        const bool link = h->ifa_addr && h->ifa_addr->sa_family == AF_PACKET;
        size_t total = sizeof(DarwinIfaddrs) + std::strlen(h->ifa_name) + 1 + (link ? sizeof(DarwinIfData) : 0) + 8;
        for (const sockaddr* sa : addrs) total += (darwin_sockaddr_size(sa) + 7) & ~size_t{7};
        auto* block = static_cast<uint8_t*>(std::calloc(1, total));
        if (!block) break;
        auto* d = reinterpret_cast<DarwinIfaddrs*>(block);
        size_t off = sizeof(DarwinIfaddrs);
        void** slots[3] = {&d->ifa_addr, &d->ifa_netmask, &d->ifa_dst};
        for (int i = 0; i < 3; ++i) {
            if (!addrs[i] || !darwin_sockaddr_size(addrs[i])) continue;
            // A link entry's netmask has no meaning on macOS; Linux gives none either.
            put_darwin_sockaddr(addrs[i], h->ifa_name, block + off);
            *slots[i] = block + off;
            off += (darwin_sockaddr_size(addrs[i]) + 7) & ~size_t{7};
        }
        if (link) {
            auto* id = reinterpret_cast<DarwinIfData*>(block + off);
            const auto* ll = reinterpret_cast<const sockaddr_ll*>(h->ifa_addr);
            id->ifi_type = ll->sll_hatype == 1 ? 6 : ll->sll_hatype == 772 ? 0x18 : 1;
            id->ifi_addrlen = ll->sll_halen;
            id->ifi_hdrlen = 14;
            if (const auto* st = static_cast<const rtnl_link_stats*>(h->ifa_data)) {
                id->ifi_ipackets = st->rx_packets;
                id->ifi_opackets = st->tx_packets;
                id->ifi_ibytes = st->rx_bytes;
                id->ifi_obytes = st->tx_bytes;
                id->ifi_ierrors = st->rx_errors;
                id->ifi_oerrors = st->tx_errors;
                id->ifi_iqdrops = st->rx_dropped;
                id->ifi_imcasts = st->multicast;
                id->ifi_collisions = st->collisions;
            }
            d->ifa_data_ = id;
            off += sizeof(DarwinIfData);
        }
        d->ifa_name = reinterpret_cast<char*>(block + off);
        std::strcpy(d->ifa_name, h->ifa_name);
        uint32_t f = h->ifa_flags & 0x3ff;
        if (h->ifa_flags & IFF_MULTICAST) f |= 0x8000;
        d->ifa_flags = f;
        *tail = d;
        tail = &d->ifa_next;
    }
    ::freeifaddrs(host);
    return 0;
}
void freeifaddrs_impl(DarwinIfaddrs* list) {
    while (list) {
        DarwinIfaddrs* next = list->ifa_next;
        std::free(list);
        list = next;
    }
}

// --- termios: Darwin struct termios is 72 bytes (64-bit flag words, 20 control characters, speeds as numbers). A game
// on a phone has no terminal: isatty is false for every descriptor, so the common answer is ENOTTY, as macOS gives for
// a file or a pipe. A real terminal (none exists for an app) would be converted below.
struct DarwinTermios {
    uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_cc[20];
    uint8_t pad[4];
    uint64_t c_ispeed, c_ospeed;
};
static_assert(sizeof(DarwinTermios) == 72);
struct FlagPair {
    uint64_t darwin;
    tcflag_t host;
};
constexpr FlagPair kIflags[] = {{0x1, IGNBRK}, {0x2, BRKINT}, {0x4, IGNPAR}, {0x8, PARMRK}, {0x10, INPCK},
                                {0x20, ISTRIP}, {0x40, INLCR}, {0x80, IGNCR}, {0x100, ICRNL}, {0x200, IXON},
                                {0x400, IXOFF}, {0x800, IXANY}, {0x2000, IMAXBEL}, {0x4000, IUTF8}};
constexpr FlagPair kOflags[] = {{0x1, OPOST}, {0x2, ONLCR}, {0x4, TAB3}, {0x10, OCRNL}, {0x20, ONOCR}, {0x40, ONLRET}};
constexpr FlagPair kCflags[] = {{0x400, CSTOPB}, {0x800, CREAD},   {0x1000, PARENB},
                                {0x2000, PARODD}, {0x4000, HUPCL}, {0x8000, CLOCAL}};
constexpr FlagPair kLflags[] = {{0x1, ECHOKE},  {0x2, ECHOE},    {0x4, ECHOK},       {0x8, ECHO},
                                {0x10, ECHONL}, {0x20, ECHOPRT}, {0x40, ECHOCTL},    {0x80, ISIG},
                                {0x100, ICANON}, {0x400, IEXTEN}, {0x400000, TOSTOP}, {0x800000, FLUSHO},
                                {0x20000000, PENDIN}, {0x80000000, NOFLSH}};
// Darwin c_cc index -> Linux c_cc index.
constexpr int kCcMap[][2] = {{0, VEOF},     {1, VEOL},   {2, VEOL2},  {3, VERASE},  {4, VWERASE}, {5, VKILL},
                             {6, VREPRINT}, {8, VINTR},  {9, VQUIT},  {10, VSUSP},  {12, VSTART}, {13, VSTOP},
                             {14, VLNEXT},  {15, VDISCARD}, {16, VMIN}, {17, VTIME}};
constexpr struct {
    speed_t host;
    uint64_t baud;
} kSpeeds[] = {{B0, 0},          {B50, 50},         {B75, 75},         {B110, 110},       {B134, 134},
               {B150, 150},      {B200, 200},       {B300, 300},       {B600, 600},       {B1200, 1200},
               {B1800, 1800},    {B2400, 2400},     {B4800, 4800},     {B9600, 9600},     {B19200, 19200},
               {B38400, 38400},  {B57600, 57600},   {B115200, 115200}, {B230400, 230400}, {B460800, 460800},
               {B921600, 921600}};
uint64_t speed_to_baud(speed_t s) {
    for (const auto& e : kSpeeds) {
        if (e.host == s) return e.baud;
    }
    return 9600;
}
speed_t baud_to_speed(uint64_t b) {
    for (const auto& e : kSpeeds) {
        if (e.baud == b) return e.host;
    }
    return B9600;
}
int tcgetattr_impl(int fd, DarwinTermios* out) {
    termios t{};
    if (::tcgetattr(fd, &t) != 0) return fail_host();
    if (!out) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    std::memset(out, 0, sizeof(*out));
    for (const auto& p : kIflags) if (t.c_iflag & p.host) out->c_iflag |= p.darwin;
    for (const auto& p : kOflags) if ((t.c_oflag & p.host) == p.host) out->c_oflag |= p.darwin;
    for (const auto& p : kCflags) if (t.c_cflag & p.host) out->c_cflag |= p.darwin;
    switch (t.c_cflag & CSIZE) {
        case CS6: out->c_cflag |= 0x100; break;
        case CS7: out->c_cflag |= 0x200; break;
        case CS8: out->c_cflag |= 0x300; break;
        default: break;
    }
    if (t.c_cflag & CRTSCTS) out->c_cflag |= 0x30000;
    for (const auto& p : kLflags) if (t.c_lflag & p.host) out->c_lflag |= p.darwin;
    for (const auto& m : kCcMap) out->c_cc[m[0]] = t.c_cc[m[1]];
    out->c_ispeed = speed_to_baud(cfgetispeed(&t));
    out->c_ospeed = speed_to_baud(cfgetospeed(&t));
    return 0;
}
int tcsetattr_impl(int fd, int action, const DarwinTermios* in) {
    if (!in) {
        set_err(kDarwinEFAULT);
        return -1;
    }
    termios t{};
    if (::tcgetattr(fd, &t) != 0) return fail_host();
    t.c_iflag = t.c_oflag = t.c_lflag = 0;
    t.c_cflag &= ~(CSIZE | CSTOPB | CREAD | PARENB | PARODD | HUPCL | CLOCAL | CRTSCTS);
    for (const auto& p : kIflags) if (in->c_iflag & p.darwin) t.c_iflag |= p.host;
    for (const auto& p : kOflags) if (in->c_oflag & p.darwin) t.c_oflag |= p.host;
    for (const auto& p : kCflags) if (in->c_cflag & p.darwin) t.c_cflag |= p.host;
    const tcflag_t sizes[4] = {CS5, CS6, CS7, CS8};
    t.c_cflag |= sizes[(in->c_cflag >> 8) & 3];
    if (in->c_cflag & 0x30000) t.c_cflag |= CRTSCTS;
    for (const auto& p : kLflags) if (in->c_lflag & p.darwin) t.c_lflag |= p.host;
    for (const auto& m : kCcMap) t.c_cc[m[1]] = in->c_cc[m[0]];
    cfsetispeed(&t, baud_to_speed(in->c_ispeed));
    cfsetospeed(&t, baud_to_speed(in->c_ospeed));
    return ::tcsetattr(fd, action & 3, &t) == 0 ? 0 : fail_host();  // TCSASOFT 0x10 has no Linux meaning
}

// --- setitimer / getitimer: struct itimerval is two Darwin timevals. ITIMER_REAL/VIRTUAL/PROF are 0/1/2 on both.
int setitimer_impl(int which, const DarwinTimeval* nv, DarwinTimeval* ov) {
    itimerval hn{}, ho{};
    if (nv) {
        hn.it_interval = tv_from_darwin(nv[0]);
        hn.it_value = tv_from_darwin(nv[1]);
    }
    if (::setitimer(which, nv ? &hn : nullptr, &ho) != 0) return fail_host();
    if (ov) {
        ov[0] = tv_to_darwin(ho.it_interval);
        ov[1] = tv_to_darwin(ho.it_value);
    }
    return 0;
}
int getitimer_impl(int which, DarwinTimeval* ov) {
    itimerval ho{};
    if (::getitimer(which, &ho) != 0) return fail_host();
    if (ov) {
        ov[0] = tv_to_darwin(ho.it_interval);
        ov[1] = tv_to_darwin(ho.it_value);
    }
    return 0;
}

// --- exec / posix_spawn: the program named is a macOS executable (or a path of the Mac); Android's kernel cannot run a
// Mach-O file. exec replaces the calling program, and the runner does that inside this process (set_exec_handler): a
// small launcher in front of the game (Valheim's Contents/MacOS/load, 0.3.12 log 20261210_205458) ends in one.
// posix_spawn would need a second process beside this one: macOS's own answers for a program that cannot run, ENOENT
// when the path does not exist, else ENOEXEC. LLVM's ExecuteAndWait (libmetalirconverter) reports it to its caller.
int exec_error(const char* path, const char* what, const void* caller) {
    const std::string host = path ? remap_darwin_path(path) : std::string();
    struct stat st {};
    const bool exists = !host.empty() && ::stat(host.c_str(), &st) == 0;
    MLR_LOGW(kTag, "%s('%s') from %s: a macOS program cannot be run on Android -> %s", what, path ? path : "(null)",
             caller_text(caller).c_str(), exists ? "ENOEXEC" : "ENOENT");
    return exists ? kDarwinENOEXEC : kDarwinENOENT;
}
ExecPrepareFn g_exec_prepare = nullptr;  // set before the game runs
void (*g_exec_commit)() = nullptr;

std::vector<std::string> string_list(char* const* list) {
    std::vector<std::string> out;
    for (; list && *list; ++list) out.emplace_back(*list);
    return out;
}
// True when the runner takes the program: every object made here is gone when this returns, so exec_commit may leave the
// stack without unwinding it. False: errno is set.
[[gnu::noinline]] bool exec_accepted(const char* what, const char* path, char* const* argv, char* const* envp,
                                     bool has_env, const void* caller) {
    if (!path || !*path) {
        set_err(kDarwinENOENT);
        return false;
    }
    if (!g_exec_prepare || !g_exec_commit) {
        set_err(exec_error(path, what, caller));
        return false;
    }
    MLR_LOGI(kTag, "%s('%s') from %s", what, path, caller_text(caller).c_str());
    const int err = g_exec_prepare(remap_darwin_path(path), string_list(argv), string_list(envp), has_env);
    if (err != 0) set_err(err);
    return err == 0;
}
// execl's arguments as one array: arg0, then the stack's up to the null pointer. `after` = what follows that pointer.
[[gnu::noinline]] bool execl_accepted(const char* what, const char* path, const char* arg0, char* const* stack,
                                      bool with_env, const void* caller) {
    std::vector<char*> argv;
    char* const* after = stack;
    if (arg0) {
        argv.push_back(const_cast<char*>(arg0));
        while (*after) argv.push_back(*after++);
        ++after;
    }
    argv.push_back(nullptr);
    char* const* envp = with_env ? *reinterpret_cast<char* const* const*>(after) : nullptr;
    return exec_accepted(what, path, argv.data(), envp, with_env, caller);
}

// --- exec in the child's part of a fork (fork_in_place.hpp): the way a Mac program starts another one beside itself.
// The program is handed to the runner as posix_spawn's is (spawn_program), and the child's part is over: fork returns
// in the parent. A program the runner does not take is exec's error, and the child's part goes on to its own _exit.
[[gnu::noinline]] int spawn_from_list(const char* path, const char* arg0, char* const* stack, bool search, const void* caller) {
    std::vector<char*> argv;
    if (arg0) {
        argv.push_back(const_cast<char*>(arg0));
        for (char* const* a = stack; *a; ++a) argv.push_back(*a);
    }
    argv.push_back(nullptr);
    return spawn_program(nullptr, path, argv.data(), search, caller);
}
// Nothing with a destructor is alive when the child's part ends: fork_in_place::end_child leaves without unwinding.
int exec_in_fork_child(const char* what, const char* path, int err) {
    if (err != 0) {
        MLR_LOGW(kTag, "%s('%s') in the child's part of fork: the program is not started (Darwin errno %d), the call "
                 "returns -1 as a failed exec does", what, path ? path : "(null)", err);
        set_err(err);
        return -1;
    }
    MLR_LOGI(kTag, "%s('%s') in the child's part of fork: taken as the start of that program; the child's part ends "
             "here and fork returns in the parent", what, path ? path : "(null)");
    fork_in_place::end_child(true);
}

int execv_impl(const char* path, char* const* argv) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execv", path, spawn_program(nullptr, path, argv, false, __builtin_return_address(0)));
    if (exec_accepted("execv", path, argv, nullptr, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
int execvp_impl(const char* path, char* const* argv) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execvp", path, spawn_program(nullptr, path, argv, true, __builtin_return_address(0)));
    if (exec_accepted("execvp", path, argv, nullptr, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
int execve_impl(const char* path, char* const* argv, char* const* envp) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execve", path, spawn_program(nullptr, path, argv, false, __builtin_return_address(0)));
    if (exec_accepted("execve", path, argv, envp, true, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
}  // namespace
extern "C" int mlr_execl_stk(const char* path, const char* arg0, char* const* stack) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execl", path, spawn_from_list(path, arg0, stack, true, __builtin_return_address(0)));
    if (execl_accepted("execl", path, arg0, stack, false, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
extern "C" int mlr_execle_stk(const char* path, const char* arg0, char* const* stack) {
    if (fork_in_place::in_child())
        return exec_in_fork_child("execle", path, spawn_from_list(path, arg0, stack, false, __builtin_return_address(0)));
    if (execl_accepted("execle", path, arg0, stack, true, __builtin_return_address(0))) g_exec_commit();
    return -1;
}
void set_exec_handler(ExecPrepareFn prepare, void (*commit)()) {
    g_exec_prepare = prepare;
    g_exec_commit = commit;
}
namespace {
SpawnFn g_spawn = nullptr;
std::atomic<int> g_spawned_pid{70000};  // numbers given out for programs started this way (no real process)
}  // namespace
void set_spawn_handler(SpawnFn spawn) { g_spawn = spawn; }

int spawn_program(pid_t* pid, const char* path, char* const* argv, bool search, const void* caller) {
    if (pid) *pid = 0;
    if (!path || !*path) return kDarwinENOENT;
    std::vector<std::string> args = string_list(argv);
    if (args.empty()) args.emplace_back(path);
    std::string text;
    for (const std::string& a : args) text += (text.empty() ? "" : " ") + a;
    // `open` (/usr/bin/open, or found in PATH by posix_spawnp) is Launch Services' tool: the handler reads its arguments.
    const char* slash = std::strrchr(path, '/');
    const bool open_tool = std::strcmp(path, "/usr/bin/open") == 0 || (search && !slash && std::strcmp(path, "open") == 0);
    const std::string host = open_tool ? std::string("open") : remap_darwin_path(path);
    if (!g_spawn) {
        MLR_LOGW(kTag, "spawn('%s': %s) from %s: no runner to take it", path, text.c_str(), caller_text(caller).c_str());
        return exec_error(path, "posix_spawn", caller);
    }
    MLR_LOGI(kTag, "spawn('%s': %s) from %s", path, text.c_str(), caller_text(caller).c_str());
    const int err = g_spawn(host, args);
    if (err == 0 && pid) *pid = g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
    return err;
}

// --- fork / vfork ---------------------------------------------------------------------------------------------------
// No second process: the child's part of the caller runs first, in this thread, up to its exec or _exit, then fork
// returns again with the child's pid (fork_in_place.hpp says why and how). The Long Dark 2.61 starts its WINTERMUTE
// build with fork + exec (ExternalProcess.RunCommand; 0.3.63 log 20261213_162927: "fork: no child processes: -1
// (ENOSYS)", and the game quit with nothing started).
// A child's part that starts nothing makes the fork a failed one: -1, as every fork was before 0.3.64. Valheim's Mono
// runs /bin/ln this way (System.Diagnostics.Process); with a pid it would wait for a process that does not exist.
bool in_fork_child() { return fork_in_place::in_child(); }

void end_fork_child_on_exit(const char* what, int code) {
    if (!fork_in_place::in_child()) return;
    MLR_LOGI(kTag, "%s(%d) in the child's part of fork: the child ends without having started a program", what, code);
    fork_in_place::end_child(false);
}

namespace {
int fork_impl() {
    const int pid = g_spawned_pid.fetch_add(1, std::memory_order_relaxed);
    MLR_LOGI(kTag, "fork() from %s: no second process here - the child's part of the caller runs first, in this thread, "
             "up to its exec or _exit; then fork returns %d in the parent", caller_text(__builtin_return_address(0)).c_str(), pid);
    const int r = fork_in_place::begin(pid);
    if (r < 0) {
        if (r == fork_in_place::kNothingStarted) {
            MLR_LOGI(kTag, "fork(): no program was started, so there is no child: -1 (EAGAIN) in the parent");
        } else {
            MLR_LOGW(kTag, "fork(): not possible now (another fork is in its child's part, or the caller's frames "
                     "cannot be followed): -1 (EAGAIN)");
        }
        set_err(35);  // EAGAIN
        return -1;
    }
    if (r > 0) MLR_LOGI(kTag, "fork(): the child's part has ended; the caller goes on as the parent of %d", r);
    return r;
}
// setsid() in the child's part is the child making a session of its own: nothing to do for a program that is started
// by the launcher. Anywhere else the process is a group leader already, which is macOS's EPERM.
int setsid_impl() {
    if (fork_in_place::in_child()) return fork_in_place::state().child_pid;
    set_err(1);  // EPERM
    return -1;
}

int posix_spawn_impl(pid_t* pid, const char* path, const void*, const void*, char* const* argv, char* const*) {
    return spawn_program(pid, path, argv, false, __builtin_return_address(0));  // returns the error number
}
int posix_spawnp_impl(pid_t* pid, const char* path, const void*, const void*, char* const* argv, char* const*) {
    return spawn_program(pid, path, argv, true, __builtin_return_address(0));
}

// --- NSVersionOfLinkTimeLibrary(name): the current_version of the library the main executable was linked with, from
// its LC_LOAD_DYLIB commands; -1 when it was not linked with it (dyld's rule: the install name's leaf equals the name,
// or is "lib<name>" followed by '.' or '_').
loader::SymbolResolver* g_resolver = nullptr;
int32_t ns_version_of_link_time_library(const char* name) {
    if (!name || !g_resolver) return -1;
    using GetHeader = const void* (*)(uint32_t);
    static const auto get_header =
        reinterpret_cast<GetHeader>(g_resolver->resolve("libSystem.B.dylib", "__dyld_get_image_header", true));
    const auto* mh = get_header ? static_cast<const uint8_t*>(get_header(0)) : nullptr;
    if (!mh) return -1;
    uint32_t ncmds;
    std::memcpy(&ncmds, mh + 16, 4);
    const uint8_t* p = mh + 32;
    const std::string want = name, lib = "lib" + want;
    for (uint32_t i = 0; i < ncmds; ++i) {
        uint32_t cmd, size;
        std::memcpy(&cmd, p, 4);
        std::memcpy(&size, p + 4, 4);
        if (cmd == 0xc || cmd == 0x80000018 || cmd == 0x8000001f || cmd == 0x80000023) {
            uint32_t name_off, current;
            std::memcpy(&name_off, p + 8, 4);
            std::memcpy(&current, p + 16, 4);
            std::string install(reinterpret_cast<const char*>(p + name_off));
            const std::string leaf = install.substr(install.rfind('/') + 1);
            const bool match = leaf == want || (leaf.size() > lib.size() && leaf.compare(0, lib.size(), lib) == 0 &&
                                                (leaf[lib.size()] == '.' || leaf[lib.size()] == '_'));
            if (match) return static_cast<int32_t>(current);
        }
        p += size;
    }
    return -1;
}

}  // namespace

const SystemLocale& system_locale() {
    static const SystemLocale s_locale = [] {
        SystemLocale l;
        const char* env = std::getenv("MACHLATOR_LOCALE");
        std::string tag = (env && *env) ? env : "en-US";
        // BCP 47: language[-script][-REGION][-...]
        std::vector<std::string> parts;
        for (size_t s = 0; s <= tag.size();) {
            const size_t e = tag.find_first_of("-_", s);
            parts.push_back(tag.substr(s, e == std::string::npos ? std::string::npos : e - s));
            if (e == std::string::npos) break;
            s = e + 1;
        }
        l.language = parts.empty() || parts[0].empty() ? "en" : parts[0];
        for (size_t i = 1; i < parts.size(); ++i) {
            const std::string& p = parts[i];
            if (p.size() == 2 && std::isalpha(static_cast<unsigned char>(p[0]))) {
                l.country = p;
                for (char& c : l.country) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                break;
            }
        }
        if (l.country.empty()) l.country = l.language == "en" ? "US" : "";
        l.identifier = l.country.empty() ? l.language : l.language + "_" + l.country;
        l.tag = l.country.empty() ? l.language : l.language + "-" + l.country;
        static const std::unordered_map<std::string, std::pair<const char*, const char*>> kCurrency = {
            {"US", {"USD", "$"}},   {"RU", {"RUB", "₽"}}, {"GB", {"GBP", "£"}}, {"JP", {"JPY", "¥"}},
            {"CN", {"CNY", "¥"}}, {"KR", {"KRW", "₩"}}, {"BR", {"BRL", "R$"}}, {"PL", {"PLN", "zł"}},
            {"UA", {"UAH", "₴"}}, {"TR", {"TRY", "₺"}}, {"IN", {"INR", "₹"}}, {"CA", {"CAD", "$"}},
            {"AU", {"AUD", "$"}},   {"MX", {"MXN", "$"}},      {"KZ", {"KZT", "₸"}}, {"BY", {"BYN", "Br"}},
            {"CH", {"CHF", "CHF"}}, {"SE", {"SEK", "kr"}},     {"NO", {"NOK", "kr"}},     {"DK", {"DKK", "kr"}},
            {"CZ", {"CZK", "Kč"}}, {"TW", {"TWD", "$"}},  {"HK", {"HKD", "$"}},
        };
        static const std::unordered_set<std::string> kEuro = {"DE", "FR", "ES", "IT", "NL", "BE", "AT", "PT", "FI",
                                                              "IE", "GR", "SK", "SI", "LT", "LV", "EE", "LU", "MT", "CY"};
        if (auto it = kCurrency.find(l.country); it != kCurrency.end()) {
            l.currency = it->second.first;
            l.currency_symbol = it->second.second;
        } else if (kEuro.count(l.country)) {
            l.currency = "EUR";
            l.currency_symbol = "€";
        } else {
            l.currency = "USD";
            l.currency_symbol = "$";
        }
        const std::string& lang = l.language;
        const bool dot = lang == "en" || lang == "ja" || lang == "zh" || lang == "ko" || lang == "th" || lang == "he";
        l.decimal_separator = dot ? "." : ",";
        if (dot) l.grouping_separator = ",";
        else if (lang == "ru" || lang == "uk" || lang == "fr" || lang == "pl" || lang == "cs" || lang == "sv" ||
                 lang == "nb" || lang == "fi" || lang == "kk" || lang == "be") l.grouping_separator = " ";
        else l.grouping_separator = ".";
        l.metric = !(l.country == "US" || l.country == "LR" || l.country == "MM");
        MLR_LOGI(kTag, "System locale: '%s' -> %s (language %s, region %s, currency %s)", tag.c_str(),
                 l.identifier.c_str(), l.language.c_str(), l.country.c_str(), l.currency.c_str());
        return l;
    }();
    return s_locale;
}

void set_thread_stack_override(void* lo, size_t size) {
    const pthread_t self = pthread_self();
    std::lock_guard lock(g_stack_override_mtx);
    for (auto it = g_stack_overrides.begin(); it != g_stack_overrides.end(); ++it) {
        if (pthread_equal(it->thread, self)) {
            g_stack_overrides.erase(it);
            break;
        }
    }
    if (lo) g_stack_overrides.push_back({self, static_cast<uint8_t*>(lo), size});
    MLR_LOGI(kTag, "Thread %d: stack for pthread_get_stackaddr_np / _stacksize_np %s %p..%p", static_cast<int>(gettid()),
             lo ? "is now the runtime's" : "is the thread's own again", lo,
             lo ? static_cast<void*>(static_cast<uint8_t*>(lo) + size) : nullptr);
}

void register_libsystem_ext(loader::SymbolResolver& resolver) {
    g_resolver = &resolver;
    g_game_main = pthread_self();
    darwin_qos_note_main_thread();
    auto reg = [&](const char* lib, const char* name, auto fn) {
        resolver.register_host_library_symbol(lib, name, reinterpret_cast<void*>(fn));
    };
    const char* sys = "libSystem.B.dylib";

    // Named semaphores
    reg(sys, "_sem_open", &mlr_darwin_sem_open);
    reg(sys, "_sem_close", &sem_close_impl);
    reg(sys, "_sem_unlink", &sem_unlink_impl);
    reg(sys, "_sem_post", &sem_post_impl);
    reg(sys, "_sem_wait", &sem_wait_impl);
    reg(sys, "_sem_trywait", &sem_trywait_impl);
    reg(sys, "_sem_init", +[](void*, int, unsigned) -> int { return sem_unsupported(nullptr); });
    reg(sys, "_sem_destroy", &sem_unsupported);
    reg(sys, "_sem_getvalue", +[](void*, int*) -> int { return sem_unsupported(nullptr); });

    // Contexts
    reg(sys, "_getcontext", &mlr_darwin_getcontext);
    reg(sys, "_setcontext", &mlr_darwin_setcontext);
    reg(sys, "_makecontext", &mlr_darwin_makecontext);

    // Mach threads
    reg(sys, "_mach_thread_self", +[]() -> uint32_t { return port_of(pthread_self()); });
    reg(sys, "_pthread_mach_thread_np", +[](pthread_t t) -> uint32_t { return port_of(t); });
    reg(sys, "_pthread_from_mach_thread_np", +[](uint32_t port) -> pthread_t {
        if (port == static_cast<uint32_t>(gettid())) return guest_pthread_self();
        pthread_t host = 0;
        {
            std::lock_guard lock(g_port_mtx);
            auto it = g_pthread_by_port.find(port);
            if (it != g_pthread_by_port.end()) host = it->second;
        }
        return host ? guest_of_host(host) : 0;
    });
    reg(sys, "_thread_suspend", +[](uint32_t t) -> int { return mach_thread_suspend(t); });
    reg(sys, "_thread_resume", +[](uint32_t t) -> int { return mach_thread_resume(t); });
    reg(sys, "_thread_get_state", +[](uint32_t t, int flavor, uint32_t* state, uint32_t* count) -> int {
        return mach_thread_get_state(t, flavor, state, count);
    });
    reg(sys, "_thread_set_state", +[](uint32_t t, int flavor, const uint32_t* state, uint32_t count) -> int {
        return mach_thread_set_state(t, flavor, state, count);
    });
    reg(sys, "_thread_abort", +[](uint32_t t) -> int { return mach_thread_abort(t, false); });
    reg(sys, "_thread_abort_safely", +[](uint32_t t) -> int { return mach_thread_abort(t, true); });
    reg(sys, "_thread_info", &mach_thread_info);
    // Exception ports: set and accepted; a fault arrives here as a signal (the runtime's handlers), never as a Mach
    // exception message, so the port never receives one -- as on a Mac where no exception happens.
    reg(sys, "_task_set_exception_ports", +[](uint32_t, uint32_t mask, uint32_t port, int behavior, int flavor) -> int {
        MLR_LOGI(kTag, "task_set_exception_ports(mask 0x%x, port 0x%x, behavior %d, flavor %d) from %s: accepted; faults "
                 "are delivered as signals here", mask, port, behavior, flavor,
                 caller_text(__builtin_return_address(0)).c_str());
        return kKernSuccess;
    });
    reg(sys, "_thread_set_exception_ports", +[](uint32_t, uint32_t, uint32_t, int, int) -> int { return kKernSuccess; });

    // pthread *_np
    reg(sys, "_pthread_main_np", +[]() -> int { return pthread_equal(pthread_self(), g_game_main) ? 1 : 0; });
    // Darwin's stackaddr is the stack's top (highest address); size is the whole stack.
    reg(sys, "_pthread_get_stackaddr_np", +[](pthread_t t) -> void* {
        uint8_t* lo = nullptr;
        size_t size = 0;
        const pthread_t h = t ? guest_to_host(t) : pthread_self();
        return h && thread_stack(h, &lo, &size) ? lo + size : nullptr;
    });
    reg(sys, "_pthread_get_stacksize_np", +[](pthread_t t) -> size_t {
        uint8_t* lo = nullptr;
        size_t size = 0;
        const pthread_t h = t ? guest_to_host(t) : pthread_self();
        return h && thread_stack(h, &lo, &size) ? size : 0;
    });
    reg(sys, "_pthread_attr_set_qos_class_np", &darwin_pthread_attr_set_qos_class_np);
    reg(sys, "_pthread_get_qos_class_np", &darwin_pthread_get_qos_class_np);
    // The thread's scheduling: SCHED_OTHER (1) at the priority of its QoS class, as macOS reports it.
    reg(sys, "_pthread_getschedparam", +[](pthread_t t, int* policy, int* param) -> int {
        int qos = 0x15;
        darwin_pthread_get_qos_class_np(t, &qos, nullptr);
        if (policy) *policy = 1;
        if (param) *param = qos == 0x21 ? 47 : qos == 0x19 ? 37 : qos == 0x11 ? 20 : qos == 0x09 ? 4 : 31;
        return 0;
    });

    // Memory
    reg(sys, "_host_page_size", +[](uint32_t, uint64_t* size) -> int {
        if (!size) return kKernInvalidArgument;
        *size = static_cast<uint64_t>(getpagesize());
        return kKernSuccess;
    });
    reg(sys, "_mach_vm_remap", &mach_vm_remap_impl);
    // mlock is limited by RLIMIT_MEMLOCK on Android (64 KiB for an app): a larger request fails as on a Mac over its
    // limit (EAGAIN / ENOMEM), which callers treat as "not locked".
    reg(sys, "_mlock", +[](const void* a, size_t n) -> int { return ::mlock(a, n) == 0 ? 0 : fail_host(); });
    reg(sys, "_munlock", +[](const void* a, size_t n) -> int { return ::munlock(a, n) == 0 ? 0 : fail_host(); });
    // sys_cache_control(function, start, len): kCacheFunctionPrepareForExecution 1, kCacheFunctionFlushDcache 2.
    reg(sys, "_sys_cache_control", +[](int function, void* start, size_t len) -> int {
        auto* b = static_cast<char*>(start);
        if (function == 1) {
            __builtin___clear_cache(b, b + len);
            return 0;
        }
        if (function == 2) {
            for (uintptr_t p = reinterpret_cast<uintptr_t>(b) & ~uintptr_t{63}; p < reinterpret_cast<uintptr_t>(b) + len; p += 64) {
                __asm__ volatile("dc cvac, %0" : : "r"(p) : "memory");
            }
            __asm__ volatile("dsb ish" : : : "memory");
            return 0;
        }
        return kDarwinENOTSUP;
    });
    reg(sys, "_sys_icache_invalidate", +[](void* start, size_t len) {
        __builtin___clear_cache(static_cast<char*>(start), static_cast<char*>(start) + len);
    });

    // Files
    reg(sys, "_dup", +[](int fd) -> int {
        const int r = guest_fd_adopt(::dup(fd));  // the game's: its close() may close it
        if (r < 0) return fail_host();
        vfs::dup_fd(fd, r);  // a network game's file reads through its cache through the copy too
        return r;
    });
    reg(sys, "_fchmod", +[](int fd, mode_t m) -> int { return ::fchmod(fd, m & 07777) == 0 ? 0 : fail_host(); });
    // fchown: an app may not give a file away; macOS refuses a change of owner the same way (EPERM), and the same
    // owner is accepted.
    reg(sys, "_fchown", +[](int fd, uid_t u, gid_t g) -> int { return ::fchown(fd, u, g) == 0 ? 0 : fail_host(); });
    reg(sys, "_utimes", &utimes_impl);
    reg(sys, "_futimes", &futimes_impl);
    reg(sys, "_futimens", &futimens_impl);
    reg(sys, "_fstatfs", &fstatfs_impl);
    reg(sys, "_isatty", +[](int fd) -> int {
        if (::isatty(fd)) return 1;
        sync_darwin_errno_from_host();
        return 0;
    });
    reg(sys, "_fsctl", &fsctl_impl);
    reg(sys, "_clonefile", &clonefile_impl);
    reg(sys, "_copyfile", &copyfile_impl);
    reg(sys, "_fcopyfile", &fcopyfile_impl);
    reg(sys, "_fopen$DARWIN_EXTSN", &darwin_fopen);
    reg(sys, "_readv", &readv_impl);  // struct iovec is the same on both systems
    reg(sys, "_mkfifo", &mkfifo_impl);
    reg(sys, "_getxattr", +[](const char* path, const char*, void*, size_t, uint32_t, int) -> ssize_t {
        return no_xattr(path);
    });
    reg(sys, "_removexattr", +[](const char* path, const char*, int) -> int { return no_xattr(path); });

    // System, users, time
    reg(sys, "_uname", &uname_impl);
    reg(sys, "_confstr", &confstr_impl);
    reg(sys, "_getpwuid", &getpwuid_impl);
    reg(sys, "_getpwuid_r", &getpwuid_r_impl);
    reg(sys, "_getpwnam_r", &getpwnam_r_impl);
    reg(sys, "_getgrgid_r", +[](uint32_t gid, DarwinGroup* gr, char* buf, size_t len, DarwinGroup** res) -> int {
        return group_r(gid, gr, buf, len, res);
    });
    reg(sys, "_getgrnam_r", +[](const char* name, DarwinGroup* gr, char* buf, size_t len, DarwinGroup** res) -> int {
        if (res) *res = nullptr;
        if (!name || std::strcmp(name, "player") != 0) return 0;
        return group_r(getgid(), gr, buf, len, res);
    });
    // getpriority: PRIO_PROCESS / PGRP / USER are 0 / 1 / 2 on both; -1 with errno set only on an error (a nice of -1 is
    // a valid answer, so errno is cleared first, as the caller does).
    reg(sys, "_getpriority", +[](int which, id_t who) -> int {
        if (which > 2) {  // PRIO_DARWIN_THREAD 3, PRIO_DARWIN_PROCESS 4: 0 = not in the background state
            return 0;
        }
        errno = 0;
        const int r = ::getpriority(which, who);
        if (r == -1 && errno) return fail_host();
        return r;
    });
    reg(sys, "_asctime", static_cast<char* (*)(const tm*)>(&::asctime));
    reg(sys, "_ctime", static_cast<char* (*)(const time_t*)>(&::ctime));
    reg(sys, "_alarm", &::alarm);  // SIGALRM is 14 on both
    reg(sys, "_setitimer", &setitimer_impl);
    reg(sys, "_getitimer", &getitimer_impl);
    reg(sys, "_strxfrm_l", +[](char* d, const char* s, size_t n, locale_t loc) -> size_t {
        return loc ? ::strxfrm_l(d, s, n, loc) : ::strxfrm(d, s, n);
    });
    // EAI_* are the BSD numbers in both libraries (1 ADDRFAMILY .. 14 OVERFLOW).
    reg(sys, "_gai_strerror", +[](int code) -> const char* { return ::gai_strerror(code); });
    reg(sys, "_regcomp", &regcomp_impl);
    reg(sys, "_regexec", &::regexec);
    reg(sys, "_regerror", &::regerror);
    reg(sys, "_regfree", &::regfree);
    reg(sys, "_NSVersionOfLinkTimeLibrary", &ns_version_of_link_time_library);
    reg(sys, "_NSVersionOfRunTimeLibrary", &ns_version_of_link_time_library);

    // Network
    reg(sys, "_getifaddrs", &getifaddrs_impl);
    reg(sys, "_freeifaddrs", &freeifaddrs_impl);
    reg(sys, "_sendmsg", &sendmsg_impl);
    reg(sys, "_recvmsg", &recvmsg_impl);
    reg(sys, "_socket", &socket_impl);
    reg(sys, "_connect", &connect_impl);
    reg(sys, "_bind", &bind_impl);
    reg(sys, "_send", &send_impl);
    reg(sys, "_sendto", &sendto_impl);
    reg(sys, "_recv", &recv_impl);
    reg(sys, "_recvfrom", &recvfrom_impl);
    reg(sys, "_accept", &accept_impl);
    reg(sys, "_getaddrinfo", &getaddrinfo_impl);
    reg(sys, "_freeaddrinfo", &freeaddrinfo_impl);

    // Terminal
    reg(sys, "_tcgetattr", &tcgetattr_impl);
    reg(sys, "_tcsetattr", &tcsetattr_impl);

    // Processes
    reg(sys, "_execv", &execv_impl);
    reg(sys, "_execve", &execve_impl);
    reg(sys, "_execl", &mlr_darwin_execl);
    reg(sys, "_execlp", &mlr_darwin_execl);
    reg(sys, "_execle", &mlr_darwin_execle);
    reg(sys, "_execvp", &execvp_impl);
    reg(sys, "_fork", &fork_impl);
    reg(sys, "_vfork", &fork_impl);
    reg(sys, "_setsid", &setsid_impl);
    reg(sys, "_posix_spawn", &posix_spawn_impl);
    reg(sys, "_posix_spawnp", &posix_spawnp_impl);
    reg(sys, "_posix_spawn_file_actions_addopen", +[](void*, int, const char*, int, mode_t) -> int { return 0; });
    reg(sys, "_posix_spawn_file_actions_addclose", +[](void*, int) -> int { return 0; });
    // libproc: which processes have a file open, and what a descriptor of a process is. An app sees only itself here.
    reg(sys, "_proc_listpidspath", +[](uint32_t, uint32_t, const char*, uint32_t, void*, int) -> int {
        SYS_ONCE("proc_listpidspath", "other processes are not visible to an app: none");
        return 0;
    });
    reg(sys, "_proc_pidfdinfo", +[](int, int, int, void*, int) -> int {
        SYS_ONCE("proc_pidfdinfo", "no descriptor information: 0 bytes, ESRCH");
        set_err(kDarwinESRCH);
        return 0;
    });
    // launchd (libsteam_api asks it about the Steam client's port): there is none here, so no message gets an answer.
    reg(sys, "_launch_data_alloc", +[](int type) -> void* { return new LaunchData{type, {}}; });
    reg(sys, "_launch_data_new_string", +[](const char* text) -> void* {
        return new LaunchData{9 /* LAUNCH_DATA_STRING */, text ? text : ""};
    });
    // The dictionary would own what is put in; nobody reads it back, so the value is freed at once.
    reg(sys, "_launch_data_dict_insert", +[](LaunchData* dict, LaunchData* value, const char*) -> bool {
        if (value != dict) delete value;
        return dict != nullptr;
    });
    reg(sys, "_launch_data_free", +[](LaunchData* d) { delete d; });
    reg(sys, "_launch_msg", +[](const LaunchData*) -> void* {
        SYS_ONCE("launch_msg", "there is no launchd here: NULL, ECONNREFUSED");
        set_err(61);
        return nullptr;
    });

    // ncurses (libdxcompiler: LLVM's Process::FileHasColors / terminal width). There is no terminal and no terminfo
    // database for the game: setupterm fails with *errret = 0 ("terminal not found"), which LLVM reads as "no colours".
    const char* nc = "libncurses.5.4.dylib";
    reg(nc, "_setupterm", +[](const char* term, int fd, int* errret) -> int {
        static std::atomic<bool> s_logged{false};
        if (!s_logged.exchange(true)) {
            MLR_LOGI(kTag, "setupterm('%s', fd %d): no terminal here -> ERR, errret 0 (logged once)", term ? term : "",
                     fd);
        }
        if (errret) *errret = 0;
        return -1;  // ERR
    });
    reg(nc, "_tigetnum", +[](const char*) -> int { return -2; });  // no terminal: not a numeric capability
    reg(nc, "_set_curterm", +[](void*) -> void* { return nullptr; });
    reg(nc, "_del_curterm", +[](void*) -> int { return 0; });  // OK

    // libcurl (platform.dylib calls only curl_global_init; the curl it uses is inside libCoherentGTCore).
    reg("libcurl.4.dylib", "_curl_global_init", +[](long flags) -> int {
        MLR_LOGI(kTag, "curl_global_init(0x%lx) -> CURLE_OK", flags);
        return 0;
    });

    // libarchive (libmetalirconverter: MetalLibObjectWriter::writeSources and CreateDepArchiveForModule pack the shader
    // sources / dependencies into a tar.bz2 in memory): darwin_libarchive.cpp.
    const char* la = "libarchive.2.dylib";
    reg(la, "_archive_write_new", &mlr_archive_write_new);
    reg(la, "_archive_write_set_format_pax_restricted", &mlr_archive_write_set_format_pax_restricted);
    reg(la, "_archive_write_add_filter_bzip2", &mlr_archive_write_add_filter_bzip2);
    reg(la, "_archive_write_open_memory", &mlr_archive_write_open_memory);
    reg(la, "_archive_write_open", &mlr_archive_write_open);
    reg(la, "_archive_write_header", &mlr_archive_write_header);
    reg(la, "_archive_write_data", &mlr_archive_write_data);
    reg(la, "_archive_write_close", &mlr_archive_write_close);
    reg(la, "_archive_write_free", &mlr_archive_write_free);
    reg(la, "_archive_error_string", &mlr_archive_error_string);
    reg(la, "_archive_entry_new", &mlr_archive_entry_new);
    reg(la, "_archive_entry_free", &mlr_archive_entry_free);
    reg(la, "_archive_entry_clear", &mlr_archive_entry_clear);
    reg(la, "_archive_entry_set_pathname", &mlr_archive_entry_set_pathname);
    reg(la, "_archive_entry_set_size", &mlr_archive_entry_set_size);
    reg(la, "_archive_entry_set_filetype", &mlr_archive_entry_set_filetype);
    reg(la, "_archive_entry_set_perm", &mlr_archive_entry_set_perm);
    MLR_LOGI(kTag, "libSystem extensions registered (semaphores, Mach threads, contexts, POSIX structure translation)");
}

}  // namespace machlator::darwin
