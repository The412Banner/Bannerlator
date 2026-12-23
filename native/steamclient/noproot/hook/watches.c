// Inotify watches belong to the instance, which a snapshot restore makes anew and empty: a program would
// never hear of a file again (Steam watches /dev/input for controllers). Each watch added is noted here, in
// memory the restore brings back, and ddnatv_rewatch() adds them again with the same watch descriptors.

struct ddnatv_watch {
    int fd, wd;
    uint32_t mask;
    char *path;
    // which noting made the record as it is (watch_noted's return)
    unsigned seq;
};

// On the heap, which the restore brings back too; grown as watches are added.
static struct ddnatv_watch *g_watches;
static int g_nwatches;
static int g_watches_lock;
// Counts the restores this process has been through (ddnatv_rewatch).
static unsigned g_watch_restores;
static unsigned g_watch_seq;

static void watches_lock(void) {
    while (__atomic_exchange_n(&g_watches_lock, 1, __ATOMIC_ACQUIRE)) {
    }
}

static void watches_unlock(void) { __atomic_store_n(&g_watches_lock, 0, __ATOMIC_RELEASE); }

// Returns the record's version, 0 when it could not be noted.
static unsigned watch_noted(int fd, int wd, uint32_t mask, const char *host_path) {
    if (wd <= 0) return 0;
    char *copy = strdup(host_path);
    if (!copy) return 0;
    for (;;) {
        watches_lock();
        struct ddnatv_watch *free_slot = NULL, *slot = NULL;
        for (int i = 0; i < g_nwatches && !slot; i++) {
            if (g_watches[i].fd == fd && g_watches[i].wd == wd) slot = &g_watches[i];
            else if (!g_watches[i].wd && !free_slot) free_slot = &g_watches[i];
        }
        if (!slot) slot = free_slot;
        if (slot) {
            // IN_MASK_ADD widens the watch the path already has
            slot->mask = (mask & IN_MASK_ADD) && slot == free_slot ? mask & ~IN_MASK_ADD
                         : (mask & IN_MASK_ADD)                    ? slot->mask | (mask & ~IN_MASK_ADD)
                                                                   : mask;
            char *old = slot->path;
            slot->path = copy;
            slot->fd = fd;
            unsigned seq = ++g_watch_seq ? g_watch_seq : ++g_watch_seq;
            slot->seq = seq;
            // last: a restore that stops this thread here replays only complete records
            __atomic_store_n(&slot->wd, wd, __ATOMIC_RELEASE);
            watches_unlock();
            free(old);
            return seq;
        }
        int had = g_nwatches;
        watches_unlock();
        int want = had ? had * 2 : 64;
        struct ddnatv_watch *more = calloc((size_t)want, sizeof(*more)), *old = more;
        if (!more) {
            free(copy);
            return 0;
        }
        watches_lock();
        if (g_nwatches == had) {
            if (had) memcpy(more, g_watches, sizeof(*more) * (size_t)had);
            old = g_watches;
            g_watches = more;
            g_nwatches = want;
        }
        watches_unlock();
        free(old);
    }
}

// The version of the record for (fd, wd), 0 when there is none.
static unsigned watch_seq_of(int fd, int wd) {
    unsigned seq = 0;
    watches_lock();
    for (int i = 0; i < g_nwatches && !seq; i++)
        if (g_watches[i].fd == fd && g_watches[i].wd == wd) seq = g_watches[i].seq;
    watches_unlock();
    return seq;
}

// wd 0 forgets every watch noted under fd.
static void watch_forget(int fd, int wd) {
    watches_lock();
    for (int i = 0; i < g_nwatches; i++)
        if (g_watches[i].fd == fd && g_watches[i].wd && (!wd || g_watches[i].wd == wd)) g_watches[i].wd = 0;
    watches_unlock();
}

int inotify_rm_watch(int fd, int wd) {
    static int (*orig_inotify_rm_watch)(int, int) = NULL;
    if (!orig_inotify_rm_watch) orig_inotify_rm_watch = (int (*)(int, int))dlsym(RTLD_NEXT, "inotify_rm_watch");
    if (!orig_inotify_rm_watch) return -1;
    int r = orig_inotify_rm_watch(fd, wd);
    if (wd > 0) watch_forget(fd, wd);
    return r;
}

// A new instance starts with no watches: those noted under its number belonged to one since closed.
int inotify_init1(int flags) {
    static int (*orig_inotify_init1)(int) = NULL;
    if (!orig_inotify_init1) orig_inotify_init1 = (int (*)(int))dlsym(RTLD_NEXT, "inotify_init1");
    if (!orig_inotify_init1) return -1;
    int fd = orig_inotify_init1(flags);
    if (fd >= 0) watch_forget(fd, 0);
    return fd;
}

int inotify_init(void) {
    static int (*orig_inotify_init)(void) = NULL;
    if (!orig_inotify_init) orig_inotify_init = (int (*)(void))dlsym(RTLD_NEXT, "inotify_init");
    if (!orig_inotify_init) return -1;
    int fd = orig_inotify_init();
    if (fd >= 0) watch_forget(fd, 0);
    return fd;
}

#if defined(__aarch64__)
static long watch_syscall(long n, long a, long b, long c) {
    register long x8 __asm__("x8") = n;
    register long x0 __asm__("x0") = a;
    register long x1 __asm__("x1") = b;
    register long x2 __asm__("x2") = c;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2) : "memory");
    return x0;
}

// Called by the snapshot restore in a restored process before its threads run: raw system calls only,
// and no thread-local state (the thread pointer is still the restorer's).
__attribute__((visibility("default"))) void ddnatv_rewatch(void) {
    g_watch_restores++;
    for (int i = 0; i < g_nwatches; i++) {
        struct ddnatv_watch *w = &g_watches[i];
        if (!w->wd) continue;
        int fd = w->fd, done = 0;
        for (int j = 0; j < i; j++) done |= g_watches[j].wd && g_watches[j].fd == fd;
        if (done) continue;
        // this instance's watches in order: a gap is filled with a watch removed at once, so the next
        // one gets the number the program knows
        for (int next = 1;;) {
            struct ddnatv_watch *lowest = NULL;
            for (int j = i; j < g_nwatches; j++)
                if (g_watches[j].wd >= next && g_watches[j].fd == fd && (!lowest || g_watches[j].wd < lowest->wd)) lowest = &g_watches[j];
            // a gap costs a watch added and removed per number skipped; the bound only stops a runaway
            if (!lowest || lowest->wd - next > (1 << 22)) break;
            while (next < lowest->wd) {
                long dummy = watch_syscall(__NR_inotify_add_watch, fd, (long)"/", IN_DELETE_SELF);
                if (dummy <= 0) break;
                watch_syscall(__NR_inotify_rm_watch, fd, dummy, 0);
                next = (int)dummy + 1;
            }
            long wd = watch_syscall(__NR_inotify_add_watch, fd, (long)lowest->path, lowest->mask);
            if (wd <= 0) {
                // gone since: its number is skipped like a gap
                wd = watch_syscall(__NR_inotify_add_watch, fd, (long)"/", IN_DELETE_SELF);
                if (wd > 0) watch_syscall(__NR_inotify_rm_watch, fd, wd, 0);
            }
            if (wd <= 0) break;
            // A path recorded under two numbers (its directory was replaced while watched) gets the first's
            // again: past the recorded one either way, or this never ends.
            next = (int)(wd > lowest->wd ? wd : lowest->wd) + 1;
        }
    }
}
#endif
