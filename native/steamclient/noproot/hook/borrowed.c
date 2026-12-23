#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif

typedef int (*ddnatv_once_fn)(pthread_once_t *, void (*)(void));

#define DDNATV_LEFT_SLOTS 20

struct ddnatv_shared {
    pid_t owner;
    int taking;
};

enum { DDNATV_SETUP_NONE, DDNATV_SETUP_RUNS, DDNATV_SETUP_SET_SIGCHLD };

static struct ddnatv_shared *g_shared;
static unsigned g_claimed, g_latest, g_taken;
static struct ddnatv_left { int busy; struct sigaction act; } g_left[DDNATV_LEFT_SLOTS];
static int g_borrowed_action;
static pthread_once_t g_once_done = PTHREAD_ONCE_INIT;
static __thread int t_borrowed_setup;
static __thread void (*t_once_init)(void);

static int (*get_real_sigaction(void))(int, const struct sigaction *, struct sigaction *);
static void ddnatv_adopt_sigchld(int alone);
static int ddnatv_keeps_sigchld(void);
static void ddnatv_set_sigchld(const struct sigaction *act);

static pid_t ddnatv_memory_owner(void) {
    return g_shared ? __atomic_load_n(&g_shared->owner, __ATOMIC_ACQUIRE) : 0;
}

static int ddnatv_borrows_memory(void) {
    pid_t owner = ddnatv_memory_owner();
    return owner && owner != (pid_t)syscall(SYS_getpid);
}

static int ddnatv_left_sigchld(struct sigaction *act, unsigned *latest) {
    do {
        *latest = __atomic_load_n(&g_latest, __ATOMIC_ACQUIRE);
        if (*latest == __atomic_load_n(&g_taken, __ATOMIC_ACQUIRE)) return 0;
        *act = g_left[*latest % DDNATV_LEFT_SLOTS].act;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
    } while (*latest != __atomic_load_n(&g_latest, __ATOMIC_RELAXED));
    return 1;
}

static void ddnatv_leave_sigchld(void) {
    for (int tries = 0, left = 0; !left && tries < 2 * DDNATV_LEFT_SLOTS; tries++) {
        unsigned mine = __atomic_add_fetch(&g_claimed, 1, __ATOMIC_RELAXED);
        struct ddnatv_left *slot = &g_left[mine % DDNATV_LEFT_SLOTS];
        if (__atomic_exchange_n(&slot->busy, 1, __ATOMIC_SEQ_CST)) continue;
        left = slot != &g_left[__atomic_load_n(&g_latest, __ATOMIC_SEQ_CST) % DDNATV_LEFT_SLOTS];
        if (left) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            get_real_sigaction()(SIGCHLD, NULL, &slot->act);
            __atomic_store_n(&g_latest, mine, __ATOMIC_SEQ_CST);
        }
        __atomic_store_n(&slot->busy, 0, __ATOMIC_RELEASE);
    }
}

static void ddnatv_take_sigchld(void) {
    unsigned latest;
    struct sigaction left;
    if (__atomic_load_n(&g_latest, __ATOMIC_ACQUIRE) == __atomic_load_n(&g_taken, __ATOMIC_ACQUIRE)) return;
    if (ddnatv_borrows_memory()) return;
    uint64_t block = ~(1ull << (SIGSYS - 1)), mask = 0;
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &block, &mask, sizeof(mask));
    while (__atomic_exchange_n(&g_shared->taking, 1, __ATOMIC_ACQUIRE)) sched_yield();
    while (ddnatv_left_sigchld(&left, &latest)) {
        if (ddnatv_memory_owner() || ddnatv_keeps_sigchld()) ddnatv_set_sigchld(&left);
        __atomic_store_n(&g_taken, latest, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&g_shared->taking, 0, __ATOMIC_RELEASE);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask));
}

static void ddnatv_forked(void) {
    ddnatv_take_sigchld();
    if (g_borrowed_action) ddnatv_adopt_sigchld(1);
    __atomic_store_n(&g_shared->owner, (pid_t)syscall(SYS_getpid), __ATOMIC_RELEASE);
}

static void ddnatv_once_nothing(void) {}

static ddnatv_once_fn ddnatv_real_once(void) {
    static ddnatv_once_fn real_once = NULL;
    ddnatv_once_fn once = __atomic_load_n(&real_once, __ATOMIC_ACQUIRE);
    if (once) return once;
    once = (ddnatv_once_fn)dlsym(RTLD_NEXT, "pthread_once");
    if (!once) return NULL;
    once(&g_once_done, ddnatv_once_nothing);
    __atomic_store_n(&real_once, once, __ATOMIC_RELEASE);
    return once;
}

static void ddnatv_track_memory_owner(void) {
    ddnatv_real_once();
    size_t size = (size_t)sysconf(_SC_PAGESIZE);
    void *page = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (page == MAP_FAILED) return;
    if (madvise(page, size, MADV_WIPEONFORK) != 0) {
        munmap(page, size);
        return;
    }
    g_shared = page;
    g_shared->owner = (pid_t)syscall(SYS_getpid);
    if (pthread_atfork(ddnatv_take_sigchld, NULL, ddnatv_forked) != 0) g_shared = NULL;
}

static void ddnatv_borrowed_init(void) {
    const int nested = t_borrowed_setup != DDNATV_SETUP_NONE;
    if (!nested) t_borrowed_setup = DDNATV_SETUP_RUNS;
    t_once_init();
    if (t_borrowed_setup == DDNATV_SETUP_SET_SIGCHLD) ddnatv_leave_sigchld();
    if (!nested) t_borrowed_setup = DDNATV_SETUP_NONE;
}

int pthread_once(pthread_once_t *control, void (*init)(void)) {
    ddnatv_once_fn once = ddnatv_real_once();
    if (!once) return ENOSYS;
    if (__atomic_load_n(control, __ATOMIC_ACQUIRE) != g_once_done && ddnatv_borrows_memory()) {
        t_once_init = init;
        return once(control, ddnatv_borrowed_init);
    }
    int result = once(control, init);
    ddnatv_take_sigchld();
    return result;
}
