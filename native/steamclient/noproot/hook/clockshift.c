// Part of libddnatv-hook.so, included by ddnatv-hook.c.
//
// A session restored from a snapshot finds the kernel's monotonic clock somewhere else than it left it:
// hours ahead when it was kept that long (periodic timers then fire for every period missed, and Wine's
// threads spin through them), or days behind when the device restarted (every deadline its programs hold
// is far in the future, and nothing wakes). A restored session keeps its own timeline instead, which goes
// on from where it stopped. Its monotonic and boot clocks read apart from the kernel's by a shift (the
// vDSO's clock_gettime is routed here), and the system calls that take an absolute deadline on those
// clocks are trapped by a seccomp filter and made with the deadline moved onto the kernel's timeline.
// Nothing here is active in a session that was never restored.
//
// Not covered: POSIX timers set to an absolute time (timer_settime), FUTEX_WAIT_REQUEUE_PI, io_uring
// timeouts, and what /proc/uptime and sysinfo() report.

#if defined(__aarch64__)

#include <dlfcn.h>
#include <elf.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/auxv.h>

#ifndef SYS_SECCOMP
#define SYS_SECCOMP 1
#endif
#define CLOCKSHIFT_TRAP 0x44c5  // this filter's traps, told from Android's (0) and a program's own
#define CLOCKSHIFT_FILE "/tmp/.dd-clock-shift"

// A trapped call made again by this library carries a mark in an argument the call does not read, and the
// filter lets a marked call through. The mark is the same in every process, so one filter serves a program
// and the programs it starts, whose copies of this library sit at other addresses.
#define SHIFT_MARK 0x000044c55ca1ab1eULL

static int64_t g_shift_mono_ns, g_shift_boot_ns;
static int g_shift_vdso_done, g_shift_filter_done;
static uintptr_t g_shift_vdso_entry;

static long shift_syscall(long nr, long a, long b, long c, long d, long e, long f) {
    register long x8 __asm__("x8") = nr;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    register long x3 __asm__("x3") = d;
    register long x4 __asm__("x4") = e;
    register long x5 __asm__("x5") = f;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

// The calls that leave their sixth argument free.
static long shift_marked(long nr, long a, long b, long c, long d, long e) {
    return shift_syscall(nr, a, b, c, d, e, (long)SHIFT_MARK);
}

static int64_t shift_of_clock(long clock) {
    switch (clock) {
    case 1: case 4: case 6: return g_shift_mono_ns;  // MONOTONIC, MONOTONIC_RAW, MONOTONIC_COARSE
    case 7: case 9: return g_shift_boot_ns;          // BOOTTIME, BOOTTIME_ALARM
    default: return 0;
    }
}

struct shift_ts {
    int64_t sec, nsec;
};

static void shift_add(struct shift_ts *ts, int64_t ns) {
    int64_t total = ts->sec * 1000000000LL + ts->nsec + ns;
    if (total < 0) total = 0;
    ts->sec = total / 1000000000LL;
    ts->nsec = total % 1000000000LL;
}

// What the vDSO's clock_gettime does from now on.
long ddh_shifted_clock_gettime(long clock, struct shift_ts *ts) {
    long r = shift_marked(113, clock, (long)ts, 0, 0, 0);
    int64_t shift = shift_of_clock(clock);
    if (r == 0 && ts && shift) shift_add(ts, shift);
    return r;
}

// The timerfd's clock, or a negative errno when it cannot be read.
static long shift_fd_clock(long fd) {
    char path[48] = "/proc/self/fdinfo/", text[256];
    char *o = path + 18, digits[12];
    int n = 0;
    if (fd < 0) return -EBADF;
    do digits[n++] = (char)('0' + fd % 10); while ((fd /= 10) > 0);
    while (n > 0) *o++ = digits[--n];
    *o = 0;
    long f = shift_syscall(56, -100, (long)path, 0x80000 /* O_CLOEXEC */, 0, 0, 0);
    if (f < 0) return f;
    long got = shift_syscall(63, f, (long)text, sizeof(text) - 1, 0, 0, 0);
    shift_syscall(57, f, 0, 0, 0, 0, 0);
    if (got < 0) return got;
    if (got == 0) return -EIO;
    text[got] = 0;
    const char *at = strstr(text, "clockid:");
    return at ? atol(at + 8) : -EINVAL;  // not a timerfd, which the call itself refuses with EINVAL
}

// One trapped call, made with its deadline on the kernel's timeline. Returns what the call returned.
static long shift_trapped(long nr, const unsigned long long *x) {
    struct shift_ts moved;
    switch (nr) {
    case 113: {  // clock_gettime, a program's own raw call
        long r = shift_marked(113, (long)x[0], (long)x[1], 0, 0, 0);
        int64_t shift = shift_of_clock((long)x[0]);
        if (r == 0 && x[1] && shift) shift_add((struct shift_ts *)x[1], shift);
        return r;
    }
    case 115: {  // clock_nanosleep(clock, TIMER_ABSTIME, deadline, remain)
        int64_t shift = shift_of_clock((long)x[0]);
        if (!shift || !x[2]) break;
        moved = *(const struct shift_ts *)x[2];
        shift_add(&moved, -shift);
        return shift_marked(115, (long)x[0], (long)x[1], (long)&moved, (long)x[3], 0);
    }
    case 86: {  // timerfd_settime(fd, TFD_TIMER_ABSTIME, new, old)
        // Through a duplicate, so the clock read and the call reach one timer if another thread reuses fd.
        // A clock that cannot be read fails the call: armed unmoved, the deadline would be wrong.
        long own = shift_syscall(23, (long)x[0], 0, 0, 0, 0, 0);
        if (own < 0) return own;
        long clock = shift_fd_clock(own), r = clock;
        if (clock >= 0) {
            int64_t shift = shift_of_clock(clock);
            struct shift_ts set[2];
            const void *given = (const void *)x[2];
            if (shift && given) {
                memcpy(set, given, sizeof(set));
                if (set[1].sec || set[1].nsec) shift_add(&set[1], -shift);
                given = set;
            }
            r = shift_marked(86, own, (long)x[1], (long)given, (long)x[3], 0);
        }
        shift_syscall(57, own, 0, 0, 0, 0, 0);
        return r;
    }
    case 98: {  // futex(word, FUTEX_WAIT_BITSET or FUTEX_LOCK_PI2, value, deadline, unused, bits)
        if (!g_shift_mono_ns || !x[3]) break;
        moved = *(const struct shift_ts *)x[3];
        shift_add(&moved, -g_shift_mono_ns);
        return shift_syscall(98, (long)x[0], (long)x[1], (long)x[2], (long)&moved, (long)SHIFT_MARK, (long)x[5]);
    }
    case 449: {  // futex_waitv(waiters, count, flags, deadline, clock)
        int64_t shift = shift_of_clock((long)x[4]);
        if (!shift || !x[3]) break;
        moved = *(const struct shift_ts *)x[3];
        shift_add(&moved, -shift);
        return shift_marked(449, (long)x[0], (long)x[1], (long)x[2], (long)&moved, (long)x[4]);
    }
    }
    if (nr == 98) return shift_syscall(98, (long)x[0], (long)x[1], (long)x[2], (long)x[3], (long)SHIFT_MARK, (long)x[5]);
    return shift_marked(nr, (long)x[0], (long)x[1], (long)x[2], (long)x[3], (long)x[4]);
}

// From the SIGSYS handler: 1 when the trap was this filter's and has been answered.
static int clockshift_sigsys(siginfo_t *info, ucontext_t *uc) {
    if (info->si_code != SYS_SECCOMP || info->si_errno != CLOCKSHIFT_TRAP) return 0;
    uc->uc_mcontext.regs[0] = (unsigned long long)shift_trapped(info->si_syscall, uc->uc_mcontext.regs);
    return 1;
}

static const Elf64_Sym *shift_vdso_symbol(uintptr_t base, const char *want, uintptr_t *bias) {
    const Elf64_Ehdr *eh = (const Elf64_Ehdr *)base;
    if (memcmp(eh->e_ident, ELFMAG, SELFMAG) != 0) return NULL;
    const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff);
    const Elf64_Dyn *dyn = NULL;
    uintptr_t load = 0;
    int have_load = 0;
    for (int i = 0; i < eh->e_phnum; i++) {
        if (ph[i].p_type == PT_LOAD && !have_load) {
            load = base + ph[i].p_offset - ph[i].p_vaddr;
            have_load = 1;
        }
        if (ph[i].p_type == PT_DYNAMIC) dyn = (const Elf64_Dyn *)(base + ph[i].p_offset);
    }
    if (!dyn || !have_load) return NULL;
    const Elf64_Sym *syms = NULL;
    const char *strings = NULL;
    const uint32_t *hash = NULL;
    for (; dyn->d_tag != DT_NULL; dyn++) {
        if (dyn->d_tag == DT_SYMTAB) syms = (const Elf64_Sym *)(load + dyn->d_un.d_ptr);
        if (dyn->d_tag == DT_STRTAB) strings = (const char *)(load + dyn->d_un.d_ptr);
        if (dyn->d_tag == DT_HASH) hash = (const uint32_t *)(load + dyn->d_un.d_ptr);
    }
    if (!syms || !strings || !hash) return NULL;
    for (uint32_t i = 0; i < hash[1]; i++)
        if (syms[i].st_value && strcmp(strings + syms[i].st_name, want) == 0) {
            *bias = load;
            return &syms[i];
        }
    return NULL;
}

// Routes the vDSO's clock_gettime to ddh_shifted_clock_gettime(): every reader of the clock ends there,
// libc's and those that look the function up themselves.
static void shift_patch_vdso(void) {
    if (g_shift_vdso_done) return;
    uintptr_t base = (uintptr_t)getauxval(AT_SYSINFO_EHDR), bias = 0;
    if (!base) return;
    const Elf64_Sym *sym = shift_vdso_symbol(base, "__kernel_clock_gettime", &bias);
    if (!sym) return;
    uint32_t *entry = (uint32_t *)(bias + sym->st_value);
    // From its first instruction: one that signs the return address must not run, as nothing here
    // authenticates it. A landing pad takes its place, for the indirect calls that arrive.
    uint32_t code[5] = {0xd503245f /* bti c */, 0x58000050 /* ldr x16, .+8 */, 0xd61f0200 /* br x16 */, 0, 0};
    uintptr_t to = (uintptr_t)ddh_shifted_clock_gettime;
    memcpy(&code[3], &to, sizeof(to));
    uintptr_t page = (uintptr_t)entry & ~(uintptr_t)4095;
    size_t span = ((uintptr_t)entry + sizeof(code) - page + 4095) & ~(size_t)4095;
    g_shift_vdso_entry = (uintptr_t)entry;
    if (shift_syscall(226, (long)page, (long)span, PROT_READ | PROT_WRITE, 0, 0, 0) != 0) return;
    memcpy(entry, code, sizeof(code));
    // Not guarded again: some kernels' vDSO functions have no landing pads, and guarding the page would
    // fault every indirect call into the others.
    shift_syscall(226, (long)page, (long)span, PROT_READ | PROT_EXEC, 0, 0, 0);
    __builtin___clear_cache((char *)entry, (char *)entry + sizeof(code));
    g_shift_vdso_done = 1;
}

// A sealed vDSO (CONFIG_MSEAL_SYSTEM_MAPPINGS) cannot be written. glibc keeps the address of its
// clock_gettime in ld.so's read-only data, where libc's readers of the clock find it: that is routed instead.
// Programs that look the vDSO up themselves still read the kernel's clock. Not from a restore: dlsym() would
// run on the restorer's thread pointer.
static void shift_route_libc(void) {
    if (g_shift_vdso_done || !g_shift_vdso_entry) return;
    void *ro = dlsym(RTLD_DEFAULT, "_rtld_global_ro");
    Dl_info info;
    const Elf64_Sym *sym = NULL;
    if (!ro || !dladdr1(ro, &info, (void **)&sym, RTLD_DL_SYMENT) || !sym || !sym->st_size) return;
    uintptr_t to = (uintptr_t)ddh_shifted_clock_gettime;
    for (uintptr_t *slot = ro; (char *)(slot + 1) <= (char *)ro + sym->st_size; slot++) {
        if (*slot != g_shift_vdso_entry) continue;
        uintptr_t size = getauxval(AT_PAGESZ) ? getauxval(AT_PAGESZ) : 4096, page = (uintptr_t)slot & ~(size - 1);
        if (shift_syscall(226, (long)page, (long)size, PROT_READ | PROT_WRITE, 0, 0, 0) != 0) return;
        *slot = to;
        shift_syscall(226, (long)page, (long)size, PROT_READ, 0, 0, 0);
        g_shift_vdso_done = 1;
    }
}

#define SHIFT_ARG_LO(n) (offsetof(struct seccomp_data, args) + 8 * (n))
#define SHIFT_ARG_HI(n) (offsetof(struct seccomp_data, args) + 8 * (n) + 4)
#define SHIFT_LOAD(at) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, (at))
#define SHIFT_JEQ(k, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (k), (yes), (no))
#define SHIFT_ALLOW BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define SHIFT_TRAP BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP | CLOCKSHIFT_TRAP)
// four instructions, ending each block: allowed when argument n holds the mark, else trapped
#define SHIFT_UNLESS_MARKED(n)                                                               \
    SHIFT_LOAD(SHIFT_ARG_LO(n)), SHIFT_JEQ((uint32_t)SHIFT_MARK, 0, 3), SHIFT_LOAD(SHIFT_ARG_HI(n)), \
        SHIFT_JEQ((uint32_t)(SHIFT_MARK >> 32), 0, 1), SHIFT_ALLOW, SHIFT_TRAP

static int shift_install_filter(void) {
    if (g_shift_filter_done) return 0;
    // Each block starts with the call number in the accumulator and ends in its own allow and trap.
    struct sock_filter f[] = {
        SHIFT_LOAD(offsetof(struct seccomp_data, arch)),
        SHIFT_JEQ(0xc00000b7 /* AUDIT_ARCH_AARCH64 */, 1, 0),
        SHIFT_ALLOW,
        SHIFT_LOAD(offsetof(struct seccomp_data, nr)),

        // futex: FUTEX_WAIT_BITSET and FUTEX_LOCK_PI2 with a deadline on the monotonic clock (15)
        SHIFT_JEQ(98, 0, 15),
        SHIFT_LOAD(SHIFT_ARG_LO(1)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 256 /* FUTEX_CLOCK_REALTIME */, 11, 0),
        BPF_STMT(BPF_ALU | BPF_AND | BPF_K, 127),
        SHIFT_JEQ(9, 1, 0),
        SHIFT_JEQ(13, 0, 8),
        SHIFT_LOAD(SHIFT_ARG_LO(3)),
        SHIFT_JEQ(0, 0, 2),
        SHIFT_LOAD(SHIFT_ARG_HI(3)),
        SHIFT_JEQ(0, 4, 0),
        SHIFT_UNLESS_MARKED(4),

        // clock_gettime of a shifted clock (11)
        SHIFT_JEQ(113, 0, 11),
        SHIFT_LOAD(SHIFT_ARG_LO(0)),
        SHIFT_JEQ(1, 3, 0),
        SHIFT_JEQ(4, 2, 0),
        SHIFT_JEQ(6, 1, 0),
        SHIFT_JEQ(7, 0, 4),
        SHIFT_UNLESS_MARKED(5),

        // clock_nanosleep and timerfd_settime to an absolute time (8)
        SHIFT_JEQ(115, 1, 0),
        SHIFT_JEQ(86, 0, 8),
        SHIFT_LOAD(SHIFT_ARG_LO(1)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, 1, 0, 4),
        SHIFT_UNLESS_MARKED(5),

        // futex_waitv with a deadline (10)
        SHIFT_JEQ(449, 0, 10),
        SHIFT_LOAD(SHIFT_ARG_LO(3)),
        SHIFT_JEQ(0, 0, 2),
        SHIFT_LOAD(SHIFT_ARG_HI(3)),
        SHIFT_JEQ(0, 4, 0),
        SHIFT_UNLESS_MARKED(5),

        SHIFT_ALLOW,
    };
    struct sock_fprog prog = {(unsigned short)(sizeof(f) / sizeof(f[0])), f};
    shift_syscall(167 /* prctl */, 38 /* PR_SET_NO_NEW_PRIVS */, 1, 0, 0, 0, 0);
    long r = shift_syscall(277 /* seccomp */, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, (long)&prog, 0, 0, 0);
    if (r != 0) r = shift_syscall(277, SECCOMP_SET_MODE_FILTER, 0, (long)&prog, 0, 0, 0);
    if (r == 0) g_shift_filter_done = 1;
    return (int)r;
}

// A filter a parent installed is inherited and already traps: an unmarked raw read of the clock then comes
// back shifted.
static int shift_filter_inherited(void) {
    struct shift_ts trapped = {0, 0}, kernel = {0, 0};
    if (shift_syscall(113, 1, (long)&trapped, 0, 0, 0, 0) != 0) return 0;
    if (shift_marked(113, 1, (long)&kernel, 0, 0, 0) != 0) return 0;
    int64_t apart = (trapped.sec - kernel.sec) * 1000000000LL + trapped.nsec - kernel.nsec;
    int64_t off = apart - g_shift_mono_ns, half = g_shift_mono_ns / 2;
    if (off < 0) off = -off;
    if (half < 0) half = -half;
    return off < half;
}

// Called by a restore in each process it restored, before its threads run, and at start-up below.
__attribute__((visibility("default"))) int ddh_clock_shift(int64_t mono_ns, int64_t boot_ns) {
    // a restored process brings these from the one that was saved: its vDSO and filters are new
    g_shift_vdso_done = g_shift_filter_done = 0;
    g_shift_mono_ns = mono_ns;
    g_shift_boot_ns = boot_ns;
    if (!g_shift_mono_ns && !g_shift_boot_ns) return 0;
    shift_patch_vdso();
    if (g_shift_mono_ns && shift_filter_inherited()) {
        g_shift_filter_done = 1;
        return 0;
    }
    return shift_install_filter();
}

// A program started in a session that runs on a shifted clock.
__attribute__((constructor(102))) static void clockshift_start(void) {
    const char *root = getenv("DDNATV_ROOT");
    if (!root || !*root) return;
    // The snapshot tool reads the kernel's clocks: it works the shift out, and its restore workers become
    // the restored processes, which get theirs from it.
    // A restorer runs under the saved program's name and arguments, so the tool is known by its mapping.
    long mfd = shift_syscall(56, -100, (long)"/proc/self/maps", 0x80000, 0, 0, 0);
    if (mfd >= 0) {
        char maps[4096 + 16];
        size_t kept = 0;
        int tool = 0;
        for (long n; !tool && (n = shift_syscall(63, mfd, (long)(maps + kept), 4096, 0, 0, 0)) > 0;) {
            size_t have = kept + (size_t)n;
            maps[have] = 0;
            tool = strstr(maps, "/ddsnap\n") != NULL;
            // the end of this piece again with the next, for a name that straddles the two
            kept = have < 8 ? have : 8;
            memmove(maps, maps + have - kept, kept);
        }
        shift_syscall(57, mfd, 0, 0, 0, 0, 0);
        if (tool) return;
    }
    char path[512];
    size_t n = strlen(root);
    if (n + sizeof(CLOCKSHIFT_FILE) > sizeof(path)) return;
    memcpy(path, root, n);
    memcpy(path + n, CLOCKSHIFT_FILE, sizeof(CLOCKSHIFT_FILE));
    long fd = shift_syscall(56, -100, (long)path, 0x80000, 0, 0, 0);
    if (fd < 0) return;
    int64_t shifts[2] = {0, 0};
    long got = shift_syscall(63, fd, (long)shifts, sizeof(shifts), 0, 0, 0);
    shift_syscall(57, fd, 0, 0, 0, 0, 0);
    if (got != (long)sizeof(shifts)) return;
    ddh_clock_shift(shifts[0], shifts[1]);
    if (shifts[0] || shifts[1]) shift_route_libc();
}

#else

static int clockshift_sigsys(siginfo_t *info, ucontext_t *uc) {
    (void)info;
    (void)uc;
    return 0;
}

#endif
