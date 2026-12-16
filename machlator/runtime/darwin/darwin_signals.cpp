#include "darwin_abi.hpp"

#include <sys/ucontext.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "../core/logger.hpp"

extern "C" bool darwin_is_jit_address(uintptr_t addr);  // darwin_memory.cpp

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_SIG";

struct DarwinSigaction {
    void* handler;  // void (*)(int) or void (*)(int, siginfo_t*, void*)
    uint32_t sa_mask;
    int32_t sa_flags;
};

int darwin_sig_to_linux(int dsig) {
    switch (dsig) {
        case 7: return 0;         // Darwin SIGEMT: no Linux signal (7 is SIGBUS there)
        case 29: return 0;        // Darwin SIGINFO: no Linux signal (29 is SIGIO there)
        case 10: return SIGBUS;   // Darwin SIGBUS=10 -> Linux 7
        case 12: return SIGSYS;   // Darwin SIGSYS=12 -> Linux 31
        case 16: return SIGURG;   // Darwin SIGURG=16 -> Linux 23
        case 17: return SIGSTOP;  // Darwin SIGSTOP=17 -> Linux 19
        case 18: return SIGTSTP;  // Darwin SIGTSTP=18 -> Linux 20
        case 19: return SIGCONT;  // Darwin SIGCONT=19 -> Linux 18
        case 20: return SIGCHLD;  // Darwin SIGCHLD=20 -> Linux 17
        case 23: return SIGIO;    // Darwin SIGIO=23 -> Linux 29
        case 30: return SIGUSR1;  // Darwin SIGUSR1=30 -> Linux 10
        case 31: return SIGUSR2;  // Darwin SIGUSR2=31 -> Linux 12
        default: return dsig;     // 1..6, 8, 9, 11(SIGSEGV), 13..15 match
    }
}

void darwin_sigset_to_linux(uint32_t dmask, sigset_t* lset) {
    sigemptyset(lset);
    for (int s = 1; s < 32; ++s) {
        if (dmask & (1u << (s - 1))) {
            int ls = darwin_sig_to_linux(s);
            if (ls > 0 && ls < 64) sigaddset(lset, ls);
        }
    }
}

uint32_t linux_sigset_to_darwin(const sigset_t* lset) {
    uint32_t dmask = 0;
    if (!lset) return 0;
    for (int s = 1; s < 32; ++s) {
        int ls = darwin_sig_to_linux(s);
        if (ls > 0 && sigismember(lset, ls) == 1) {
            dmask |= (1u << (s - 1));
        }
    }
    return dmask;
}

// Darwin sigprocmask how: SIG_BLOCK=1, SIG_UNBLOCK=2, SIG_SETMASK=3
// Linux sigprocmask how:  SIG_BLOCK=0, SIG_UNBLOCK=1, SIG_SETMASK=2
int darwin_how_to_linux(int dhow) {
    if (dhow == 1) return SIG_BLOCK;
    if (dhow == 2) return SIG_UNBLOCK;
    if (dhow == 3) return SIG_SETMASK;
    return SIG_SETMASK;
}

}  // namespace

extern "C" int darwin_sigprocmask(int how, const uint32_t* set, uint32_t* oset) {
    sigset_t lset{};
    sigset_t loset{};
    if (set) darwin_sigset_to_linux(*set, &lset);
    int r = sigprocmask(darwin_how_to_linux(how), set ? &lset : nullptr, oset ? &loset : nullptr);
    if (r == 0 && oset) *oset = linux_sigset_to_darwin(&loset);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_pthread_sigmask(int how, const uint32_t* set, uint32_t* oset) {
    sigset_t lset{};
    sigset_t loset{};
    if (set) darwin_sigset_to_linux(*set, &lset);
    int r = pthread_sigmask(darwin_how_to_linux(how), set ? &lset : nullptr, oset ? &loset : nullptr);
    if (r == 0 && oset) *oset = linux_sigset_to_darwin(&loset);
    return linux_errno_to_darwin(r);
}

namespace {
// Fatal signals stay with the runtime's crash handlers (they log the faulting thread, registers and the guest call
// chain, then hand on to the system for a tombstone). A guest handler for them would get Linux siginfo/ucontext
// layouts where it reads Darwin ones (UE4's FMacPlatformCrashContext reports "access memory at address 0x0" from the
// wrong si_addr offset and then spins forever). The guest's handler is kept aside, so the guest reads back what it set.
bool runtime_keeps_signal(int lsig) {
    return lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL || lsig == SIGFPE || lsig == SIGTRAP ||
           lsig == SIGABRT || lsig == SIGSYS;
}
// Exception: a plain handler(int) without SA_SIGINFO is a probe (OpenSSL's armcap runs an instruction under a SIGILL
// handler that siglongjmps back) and reads no layout, so it is installed; the runtime's handler comes back as soon as
// the guest restores what it had (SIG_DFL or its crash handler).
DarwinSigaction g_guest_fatal_actions[65] = {};
struct sigaction g_runtime_fatal_actions[65] = {};
bool g_runtime_fatal_saved[65] = {};

bool is_probe_handler(const DarwinSigaction* act) {
    const auto h = reinterpret_cast<uintptr_t>(act->handler);
    return h > 1 && !(act->sa_flags & 0x0040 /* SA_SIGINFO */);
}

// What the guest set for each signal it handles itself (by Linux number), and whether the kernel calls
// guest_signal_thunk for it (a real handler) or has SIG_DFL / SIG_IGN / something the guest never set.
DarwinSigaction g_guest_actions[65] = {};
bool g_guest_thunked[65] = {};
void guest_signal_thunk(int lsig, siginfo_t* info, void* uctx);

}  // namespace

extern "C" int darwin_sigaction(int sig, const DarwinSigaction* act, DarwinSigaction* oact) {
    int lsig = darwin_sig_to_linux(sig);
    const bool fatal = lsig > 0 && lsig < 65 && runtime_keeps_signal(lsig);
    if (fatal) {
        const DarwinSigaction previous = g_guest_fatal_actions[lsig];
        if (act) {
            if (!g_runtime_fatal_saved[lsig]) {
                sigaction(lsig, nullptr, &g_runtime_fatal_actions[lsig]);
                g_runtime_fatal_saved[lsig] = true;
            }
            g_guest_fatal_actions[lsig] = *act;
        }
        if (!act || !is_probe_handler(act)) {
            if (act) {
                sigaction(lsig, &g_runtime_fatal_actions[lsig], nullptr);
                if (reinterpret_cast<uintptr_t>(act->handler) > 1) {
                    MLR_LOGI(kTag, "Guest crash handler %p for signal %d (Darwin %d) kept aside: the runtime's crash "
                             "handler stays", act->handler, lsig, sig);
                }
            }
            if (oact) *oact = previous;
            return 0;
        }
        // A probe handler: installed below like any other; the guest reads back its own previous action.
        if (oact) {
            *oact = previous;
            oact = nullptr;
        }
    }
    // Darwin signals without a Linux counterpart (SIGEMT 7, SIGINFO 29): accepted, never delivered. Their numbers
    // are other signals on Linux (SIGBUS, SIGIO), which until 2026-12-08 got the handler instead.
    if (lsig <= 0 || lsig >= 65) {
        if (sig == 7 || sig == 29) {
            if (oact) *oact = DarwinSigaction{};
            return 0;
        }
        *darwin_errno_ptr() = kDarwinEINVAL;
        return -1;
    }
    // A guest handler is entered through guest_signal_thunk, which gives it the Darwin signal number and Darwin's
    // siginfo_t / ucontext_t. Until 2026-12-08 the handler itself was installed and got the Linux number (SIGUSR1 is 10
    // here and 30 on Darwin, where 10 is SIGBUS) and the Linux layouts. SIG_DFL / SIG_IGN go to the kernel as they are.
    const DarwinSigaction previous_guest = g_guest_actions[lsig];
    const bool previous_thunked = g_guest_thunked[lsig];
    struct sigaction lact{};
    struct sigaction loact{};
    if (act) {
        const bool real_handler = reinterpret_cast<uintptr_t>(act->handler) > 1;
        if (real_handler) {
            lact.sa_sigaction = &guest_signal_thunk;
            lact.sa_flags = SA_SIGINFO;
        } else {
            lact.sa_handler = reinterpret_cast<void (*)(int)>(act->handler);
            lact.sa_flags = 0;
        }
        if (act->sa_flags & 0x0002 /* SA_RESTART */) lact.sa_flags |= SA_RESTART;
        if (act->sa_flags & 0x0004 /* SA_RESETHAND */) lact.sa_flags |= SA_RESETHAND;
        if (act->sa_flags & 0x0010 /* SA_NODEFER */) lact.sa_flags |= SA_NODEFER;
        // Darwin's bit values differ from Linux's; until 2026-12-09 these three were dropped, so a handler meant for
        // the alternate stack (a stack-overflow handler) ran on the overflowed stack.
        if (act->sa_flags & 0x0001 /* SA_ONSTACK */) lact.sa_flags |= SA_ONSTACK;
        if (act->sa_flags & 0x0008 /* SA_NOCLDSTOP */) lact.sa_flags |= SA_NOCLDSTOP;
        if (act->sa_flags & 0x0020 /* SA_NOCLDWAIT */) lact.sa_flags |= SA_NOCLDWAIT;
        darwin_sigset_to_linux(act->sa_mask, &lact.sa_mask);
        // Published before the kernel can call the thunk for it.
        g_guest_actions[lsig] = *act;
        g_guest_thunked[lsig] = real_handler;
    }
    int r = sigaction(lsig, act ? &lact : nullptr, oact ? &loact : nullptr);
    if (r < 0 && act) {
        g_guest_actions[lsig] = previous_guest;
        g_guest_thunked[lsig] = previous_thunked;
    }
    if (r == 0 && oact) {
        if (previous_thunked) {
            *oact = previous_guest;  // what the guest set, not the thunk
        } else {
            oact->handler = (loact.sa_flags & SA_SIGINFO)
                                ? reinterpret_cast<void*>(loact.sa_sigaction)
                                : reinterpret_cast<void*>(loact.sa_handler);
            oact->sa_mask = linux_sigset_to_darwin(&loact.sa_mask);
            oact->sa_flags = 0;
            if (loact.sa_flags & SA_SIGINFO) oact->sa_flags |= 0x0040;
            if (loact.sa_flags & SA_ONSTACK) oact->sa_flags |= 0x0001;
            if (loact.sa_flags & SA_RESTART) oact->sa_flags |= 0x0002;
            if (loact.sa_flags & SA_RESETHAND) oact->sa_flags |= 0x0004;
            if (loact.sa_flags & SA_NOCLDSTOP) oact->sa_flags |= 0x0008;
            if (loact.sa_flags & SA_NODEFER) oact->sa_flags |= 0x0010;
            if (loact.sa_flags & SA_NOCLDWAIT) oact->sa_flags |= 0x0020;
        }
    }
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

// --- Faults in the guest's JIT code go to the guest's handler, in Darwin layouts ----------------------------------------
// A JIT runtime turns faults in the code it generated into language exceptions: Mono's SIGSEGV handler
// (mono_sigsegv_signal_handler -> mono_arch_handle_exception) maps a fault at a managed null dereference to a
// NullReferenceException by rewriting the interrupted context (PC to its exception trampoline) and returning. Songs of
// Conquest (Unity Mono, 0.1.95) installs it for SIGSEGV / SIGBUS / SIGFPE / SIGILL; above, the runtime keeps its
// crash handler for those, so without this any managed NullReferenceException would end the process as a crash.
// Only a hardware fault (si_code > 0) whose PC is in MAP_JIT memory is dispatched, and only to a guest SA_SIGINFO
// handler. The handler gets Darwin's siginfo_t, ucontext_t and arm64 mcontext (es / ss / ns); what it changed in ss and
// ns is written back into the Linux context. If it changed nothing it did not handle the fault: the runtime's crash
// report follows as before. A fault anywhere else (the runtime, Android, the guest's own images) never goes there.
namespace {
// Darwin siginfo_t (the si_* names are macros in Bionic's headers, hence d_*).
struct DarwinSiginfo {
    int32_t d_signo;
    int32_t d_errno;
    int32_t d_code;
    int32_t d_pid;
    uint32_t d_uid;
    int32_t d_status;
    void* d_addr;
    uint64_t d_value;
    int64_t d_band;
    uint64_t pad[7];
};
static_assert(sizeof(DarwinSiginfo) == 104);
static_assert(offsetof(DarwinSiginfo, d_addr) == 24);

struct DarwinMcontext64 {
    uint64_t far;  // __es
    uint32_t esr;
    uint32_t exception;
    uint64_t x[29];  // __ss
    uint64_t fp, lr, sp, pc;
    uint32_t cpsr, ss_pad;
    __uint128_t v[32];  // __ns
    uint32_t fpsr, fpcr;
};
static_assert(offsetof(DarwinMcontext64, x) == 16);
static_assert(offsetof(DarwinMcontext64, v) == 288);
static_assert(sizeof(DarwinMcontext64) == 816);

struct DarwinUcontext {
    int32_t uc_onstack;
    uint32_t uc_sigmask;
    void* ss_sp;  // uc_stack
    size_t ss_size;
    int32_t ss_flags;
    void* uc_link;
    size_t uc_mcsize;
    DarwinMcontext64* uc_mcontext;
};
static_assert(sizeof(DarwinUcontext) == 56);
static_assert(offsetof(DarwinUcontext, uc_mcontext) == 48);

int linux_sig_to_darwin(int lsig) {
    switch (lsig) {
        case SIGBUS: return 10;
        case SIGSYS: return 12;
        case SIGURG: return 16;
        case SIGSTOP: return 17;
        case SIGTSTP: return 18;
        case SIGCONT: return 19;
        case SIGCHLD: return 20;
        case SIGIO: return 23;
        case SIGUSR1: return 30;
        case SIGUSR2: return 31;
        default: return lsig;
    }
}

// si_code of a hardware fault. SEGV_*, BUS_* and TRAP_* have the same numbers; FPE_* and ILL_* are ordered differently.
int linux_fault_code_to_darwin(int lsig, int code) {
    if (lsig == SIGFPE) {
        static const int kFpe[] = {0, 7, 8, 1, 2, 3, 4, 5, 6};  // INTDIV INTOVF FLTDIV FLTOVF FLTUND FLTRES FLTINV FLTSUB
        return code >= 1 && code <= 8 ? kFpe[code] : code;
    }
    if (lsig == SIGILL) {
        static const int kIll[] = {0, 1, 4, 5, 2, 3, 6, 7, 8};  // ILLOPC ILLOPN ILLADR ILLTRP PRVOPC PRVREG COPROC BADSTK
        return code >= 1 && code <= 8 ? kIll[code] : code;
    }
    return code;
}

// The FP/SIMD and ESR records in the Linux signal frame (struct fpsimd_context / esr_context).
uint8_t* find_frame_record(ucontext_t* uc, uint32_t want_magic, uint32_t min_size) {
    auto* rec = reinterpret_cast<uint8_t*>(uc->uc_mcontext.__reserved);
    for (size_t off = 0; off + 8 <= sizeof(uc->uc_mcontext.__reserved);) {
        uint32_t magic, size;
        std::memcpy(&magic, rec + off, 4);
        std::memcpy(&size, rec + off + 4, 4);
        if (magic == 0 || size == 0) return nullptr;
        if (magic == want_magic && size >= min_size) return rec + off;
        off += size;
    }
    return nullptr;
}

std::atomic<uint64_t> g_guest_faults_handled{0};

// Entry of every guest signal handler (darwin_sigaction): the handler gets the Darwin signal number and, with
// SA_SIGINFO, Darwin's siginfo_t and a ucontext_t with the interrupted thread's registers (read-only: what the handler
// changes there is not written back; only faults in JIT code are resumed from a changed context, guest_fault_dispatch).
void guest_signal_thunk(int lsig, siginfo_t* info, void* uctx) {
    if (lsig <= 0 || lsig >= 65) return;
    const DarwinSigaction act = g_guest_actions[lsig];
    if (reinterpret_cast<uintptr_t>(act.handler) <= 1) return;
    if (act.sa_flags & 0x0004 /* SA_RESETHAND */) {  // the kernel went back to SIG_DFL when it called us
        g_guest_actions[lsig].handler = nullptr;
        g_guest_thunked[lsig] = false;
    }
    const int saved_errno = errno;
    const int dsig = linux_sig_to_darwin(lsig);
    if (!(act.sa_flags & 0x0040 /* SA_SIGINFO */)) {
        reinterpret_cast<void (*)(int)>(act.handler)(dsig);
        errno = saved_errno;
        return;
    }
    DarwinSiginfo dinfo{};
    dinfo.d_signo = dsig;
    DarwinMcontext64 mc{};
    DarwinUcontext duc{};
    duc.uc_mcsize = sizeof(DarwinMcontext64);
    duc.uc_mcontext = &mc;
    if (info) {
        dinfo.d_errno = info->si_errno;
        if (info->si_code > 0) {  // raised by the kernel for this thread: a fault code and address
            dinfo.d_code = linux_fault_code_to_darwin(lsig, info->si_code);
            dinfo.d_addr = info->si_addr;
            dinfo.d_pid = getpid();
            dinfo.d_uid = getuid();
        } else {  // sent (kill, pthread_kill, sigqueue, a timer): SI_USER is 0 on both systems
            dinfo.d_pid = info->si_pid;
            dinfo.d_uid = info->si_uid;
            if (lsig == SIGCHLD) dinfo.d_status = info->si_status;
        }
    }
#if defined(__aarch64__)
    if (auto* uc = static_cast<ucontext_t*>(uctx)) {
        mc.far = reinterpret_cast<uint64_t>(dinfo.d_addr);
        for (int i = 0; i < 29; ++i) mc.x[i] = uc->uc_mcontext.regs[i];
        mc.fp = uc->uc_mcontext.regs[29];
        mc.lr = uc->uc_mcontext.regs[30];
        mc.sp = uc->uc_mcontext.sp;
        mc.pc = uc->uc_mcontext.pc;
        mc.cpsr = static_cast<uint32_t>(uc->uc_mcontext.pstate);
        if (const uint8_t* fpsimd = find_frame_record(uc, 0x46508001 /* FPSIMD_MAGIC */, 16 + 512)) {
            std::memcpy(&mc.fpsr, fpsimd + 8, 4);
            std::memcpy(&mc.fpcr, fpsimd + 12, 4);
            std::memcpy(mc.v, fpsimd + 16, 512);
        }
        duc.uc_sigmask = linux_sigset_to_darwin(&uc->uc_sigmask);
        duc.ss_sp = uc->uc_stack.ss_sp;
        duc.ss_size = uc->uc_stack.ss_size;
        duc.ss_flags = uc->uc_stack.ss_flags;
    }
#else
    (void)uctx;
#endif
    reinterpret_cast<void (*)(int, DarwinSiginfo*, DarwinUcontext*)>(act.handler)(dsig, &dinfo, &duc);
    errno = saved_errno;
}
}  // namespace

bool guest_fault_dispatch(int lsig, void* info_raw, void* uctx_raw) {
#if defined(__aarch64__)
    if (!(lsig == SIGSEGV || lsig == SIGBUS || lsig == SIGILL || lsig == SIGFPE || lsig == SIGTRAP)) return false;
    auto* info = static_cast<siginfo_t*>(info_raw);
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
    if (!info || !uc || info->si_code <= 0) return false;  // sent by a thread (kill, abort): not a fault
    const DarwinSigaction act = g_guest_fatal_actions[lsig];
    if (reinterpret_cast<uintptr_t>(act.handler) <= 1 || !(act.sa_flags & 0x0040 /* SA_SIGINFO */)) return false;
    if (!darwin_is_jit_address(static_cast<uintptr_t>(uc->uc_mcontext.pc))) return false;

    const int dsig = linux_sig_to_darwin(lsig);
    DarwinSiginfo dinfo{};
    dinfo.d_signo = dsig;
    dinfo.d_code = linux_fault_code_to_darwin(lsig, info->si_code);
    dinfo.d_pid = getpid();
    dinfo.d_uid = getuid();
    dinfo.d_addr = info->si_addr;

    DarwinMcontext64 mc{};
    mc.far = reinterpret_cast<uint64_t>(info->si_addr);
    if (const uint8_t* esr = find_frame_record(uc, 0x45535201 /* ESR_MAGIC */, 16)) {
        uint64_t v = 0;
        std::memcpy(&v, esr + 8, 8);
        mc.esr = static_cast<uint32_t>(v);
    }
    // EXC_BAD_ACCESS 1, EXC_BAD_INSTRUCTION 2, EXC_ARITHMETIC 3, EXC_BREAKPOINT 6
    mc.exception = lsig == SIGILL ? 2 : lsig == SIGFPE ? 3 : lsig == SIGTRAP ? 6 : 1;
    for (int i = 0; i < 29; ++i) mc.x[i] = uc->uc_mcontext.regs[i];
    mc.fp = uc->uc_mcontext.regs[29];
    mc.lr = uc->uc_mcontext.regs[30];
    mc.sp = uc->uc_mcontext.sp;
    mc.pc = uc->uc_mcontext.pc;
    mc.cpsr = static_cast<uint32_t>(uc->uc_mcontext.pstate);
    uint8_t* fpsimd = find_frame_record(uc, 0x46508001 /* FPSIMD_MAGIC */, 16 + 512);
    if (fpsimd) {
        std::memcpy(&mc.fpsr, fpsimd + 8, 4);
        std::memcpy(&mc.fpcr, fpsimd + 12, 4);
        std::memcpy(mc.v, fpsimd + 16, 512);
    }
    const DarwinMcontext64 before = mc;

    DarwinUcontext duc{};
    duc.uc_onstack = 1;
    duc.uc_sigmask = linux_sigset_to_darwin(&uc->uc_sigmask);
    duc.ss_sp = uc->uc_stack.ss_sp;
    duc.ss_size = uc->uc_stack.ss_size;
    duc.ss_flags = uc->uc_stack.ss_flags;
    duc.uc_mcsize = sizeof(DarwinMcontext64);
    duc.uc_mcontext = &mc;

    const uint64_t n = g_guest_faults_handled.fetch_add(1, std::memory_order_relaxed);
    reinterpret_cast<void (*)(int, DarwinSiginfo*, DarwinUcontext*)>(act.handler)(dsig, &dinfo, &duc);

    const bool gp_changed = std::memcmp(&before.x, &mc.x, offsetof(DarwinMcontext64, v) - offsetof(DarwinMcontext64, x)) != 0;
    const bool fp_changed = std::memcmp(&before.v, &mc.v, sizeof(mc.v) + 8) != 0;
    if (!gp_changed && !fp_changed) return false;  // not handled: the runtime's crash report follows
    for (int i = 0; i < 29; ++i) uc->uc_mcontext.regs[i] = mc.x[i];
    uc->uc_mcontext.regs[29] = mc.fp;
    uc->uc_mcontext.regs[30] = mc.lr;
    uc->uc_mcontext.sp = mc.sp;
    uc->uc_mcontext.pc = mc.pc;
    // Only the condition flags come back; the other PSTATE bits stay the kernel's.
    uc->uc_mcontext.pstate = (uc->uc_mcontext.pstate & ~0xf0000000ull) | (mc.cpsr & 0xf0000000u);
    if (fpsimd && fp_changed) {
        std::memcpy(fpsimd + 8, &mc.fpsr, 4);
        std::memcpy(fpsimd + 12, &mc.fpcr, 4);
        std::memcpy(fpsimd + 16, mc.v, 512);
    }
    if (n < 4) {
        MLR_LOGI(kTag, "Fault in JIT code (signal %d, Darwin %d, code %d, addr %p, pc %#llx) handled by the guest's "
                 "handler %p: resumes at %#llx (first 4 logged)", lsig, dsig, info->si_code, info->si_addr,
                 static_cast<unsigned long long>(before.pc), act.handler, static_cast<unsigned long long>(mc.pc));
    }
    return true;
#else
    (void)lsig; (void)info_raw; (void)uctx_raw;
    return false;
#endif
}

extern "C" void* darwin_signal(int sig, void* handler) {
    DarwinSigaction act{handler, 0, 0};
    DarwinSigaction old{};
    if (darwin_sigaction(sig, &act, &old) != 0) {
        return reinterpret_cast<void*>(-1);
    }
    return old.handler;
}

// Pure ARM64 Darwin jmp_buf (192B) / sigjmp_buf (196B) layout:
// +0..+175:  x19..x30, sp, d8..d15 (21 * 8 = 168 bytes)
// +176..+179: savemask (int32)
// +180..+183: saved darwin sigmask (uint32)
#if defined(__aarch64__)
extern "C" int darwin_setjmp(void* env);
extern "C" void darwin_longjmp(void* env, int val);
extern "C" int darwin_sigsetjmp(void* env, int savemask);
extern "C" void darwin_siglongjmp(void* env, int val);

extern "C" void mlr_save_sigmask_helper(void* env, int savemask) {
    *reinterpret_cast<int32_t*>(static_cast<uint8_t*>(env) + 176) = savemask;
    if (savemask != 0) {
        uint32_t mask = 0;
        darwin_sigprocmask(1 /* SIG_BLOCK */, nullptr, &mask);
        *reinterpret_cast<uint32_t*>(static_cast<uint8_t*>(env) + 180) = mask;
    }
}

extern "C" void mlr_restore_sigmask_helper(void* env) {
    int32_t savemask = *reinterpret_cast<const int32_t*>(static_cast<const uint8_t*>(env) + 176);
    if (savemask != 0) {
        uint32_t mask = *reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(env) + 180);
        darwin_sigprocmask(3 /* SIG_SETMASK */, &mask, nullptr);
    }
}

__asm__(
    ".text\n"
    ".align 4\n"
    ".global darwin_setjmp\n"
    ".type darwin_setjmp, %function\n"
    "darwin_setjmp:\n"
    "  mov x1, #0\n"
    ".global darwin_sigsetjmp\n"
    ".type darwin_sigsetjmp, %function\n"
    "darwin_sigsetjmp:\n"
    "  stp x19, x20, [x0, #0]\n"
    "  stp x21, x22, [x0, #16]\n"
    "  stp x23, x24, [x0, #32]\n"
    "  stp x25, x26, [x0, #48]\n"
    "  stp x27, x28, [x0, #64]\n"
    "  stp x29, x30, [x0, #80]\n"
    "  mov x9, sp\n"
    "  str x9, [x0, #96]\n"
    "  stp d8,  d9,  [x0, #104]\n"
    "  stp d10, d11, [x0, #120]\n"
    "  stp d12, d13, [x0, #136]\n"
    "  stp d14, d15, [x0, #152]\n"
    "  stp x29, x30, [sp, #-16]!\n"
    "  bl  mlr_save_sigmask_helper\n"
    "  ldp x29, x30, [sp], #16\n"
    "  mov w0, #0\n"
    "  ret\n"

    ".align 4\n"
    ".global darwin_longjmp\n"
    ".type darwin_longjmp, %function\n"
    "darwin_longjmp:\n"
    ".global darwin_siglongjmp\n"
    ".type darwin_siglongjmp, %function\n"
    "darwin_siglongjmp:\n"
    "  stp x0, x1, [sp, #-16]!\n"
    "  bl  mlr_restore_sigmask_helper\n"
    "  ldp x0, x1, [sp], #16\n"
    "  ldp x19, x20, [x0, #0]\n"
    "  ldp x21, x22, [x0, #16]\n"
    "  ldp x23, x24, [x0, #32]\n"
    "  ldp x25, x26, [x0, #48]\n"
    "  ldp x27, x28, [x0, #64]\n"
    "  ldp x29, x30, [x0, #80]\n"
    "  ldr x9, [x0, #96]\n"
    "  mov sp, x9\n"
    "  ldp d8,  d9,  [x0, #104]\n"
    "  ldp d10, d11, [x0, #120]\n"
    "  ldp d12, d13, [x0, #136]\n"
    "  ldp d14, d15, [x0, #152]\n"
    "  cmp w1, #0\n"
    "  csinc w0, w1, wzr, ne\n"
    "  ret\n"
);
#endif

}  // namespace machlator::darwin
