/*
 * libandroid10_compat.so — libc functions that Android only added in API 30 (Android 11).
 *
 * The imagefs libraries (libxshmfence, glib, gnutls, ...) and the bundled Turnip drivers were built
 * against API 30 and import memfd_create, the C11 thread functions, thrd_exit and statx with the
 * LIBC_R version. On Android 10 and older the system libc lacks them, so dlopen fails with
 * "cannot locate symbol": libGL/libEGL (via libxshmfence) -> no OpenGL, Turnip -> no Vulkan driver.
 *
 * Loaded via LD_PRELOAD only when the device runs API < 30 (GuestProgramLauncherComponent).
 * bionic matches an unversioned definition in a preloaded library to a versioned reference, so
 * these definitions satisfy the @LIBC_R imports. Types follow bionic's <threads.h>
 * (mtx_t = pthread_mutex_t, cnd_t = pthread_cond_t, thrd_t = pthread_t, once_flag = pthread_once_t).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/stat.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define EXPORT __attribute__((visibility("default")))

/* <threads.h> values (bionic) */
enum { c11_mtx_plain = 0x1, c11_mtx_recursive = 0x2, c11_mtx_timed = 0x4 };
enum { c11_thrd_success = 0, c11_thrd_busy = 1, c11_thrd_error = 2, c11_thrd_nomem = 3, c11_thrd_timedout = 4 };

typedef int (*c11_thrd_start_t)(void *);
typedef void (*c11_tss_dtor_t)(void *);

static int map_error(int err)
{
    switch (err) {
    case 0: return c11_thrd_success;
    case ETIMEDOUT: return c11_thrd_timedout;
    case EBUSY: return c11_thrd_busy;
    case ENOMEM: return c11_thrd_nomem;
    default: return c11_thrd_error;
    }
}

/* ---- memfd_create ---- */

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

EXPORT int memfd_create(const char *name, unsigned int flags)
{
#ifdef __NR_memfd_create
    int fd = (int)syscall(__NR_memfd_create, name, flags);
    if (fd >= 0 || errno != ENOSYS) return fd;
#endif
    /* Kernel without memfd (< 3.17): an unlinked temp file gives the same fd semantics. */
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    char path[512];
    snprintf(path, sizeof(path), "%s/memfd-XXXXXX", dir);
    int fd2 = mkostemp(path, (flags & MFD_CLOEXEC) ? O_CLOEXEC : 0);
    if (fd2 < 0) return -1;
    unlink(path);
    return fd2;
}

/* ---- call_once ---- */

EXPORT void call_once(pthread_once_t *flag, void (*func)(void))
{
    pthread_once(flag, func);
}

/* ---- mutexes ---- */

EXPORT int mtx_init(pthread_mutex_t *m, int type)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, (type & c11_mtx_recursive) ? PTHREAD_MUTEX_RECURSIVE : PTHREAD_MUTEX_NORMAL);
    int r = pthread_mutex_init(m, &attr);
    pthread_mutexattr_destroy(&attr);
    return map_error(r);
}

EXPORT void mtx_destroy(pthread_mutex_t *m) { pthread_mutex_destroy(m); }
EXPORT int mtx_lock(pthread_mutex_t *m) { return map_error(pthread_mutex_lock(m)); }
EXPORT int mtx_trylock(pthread_mutex_t *m) { return map_error(pthread_mutex_trylock(m)); }
EXPORT int mtx_unlock(pthread_mutex_t *m) { return map_error(pthread_mutex_unlock(m)); }
EXPORT int mtx_timedlock(pthread_mutex_t *m, const struct timespec *ts) { return map_error(pthread_mutex_timedlock(m, ts)); }

/* ---- condition variables ---- */

EXPORT int cnd_init(pthread_cond_t *c) { return map_error(pthread_cond_init(c, NULL)); }
EXPORT void cnd_destroy(pthread_cond_t *c) { pthread_cond_destroy(c); }
EXPORT int cnd_signal(pthread_cond_t *c) { return map_error(pthread_cond_signal(c)); }
EXPORT int cnd_broadcast(pthread_cond_t *c) { return map_error(pthread_cond_broadcast(c)); }
EXPORT int cnd_wait(pthread_cond_t *c, pthread_mutex_t *m) { return map_error(pthread_cond_wait(c, m)); }
EXPORT int cnd_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *ts)
{
    return map_error(pthread_cond_timedwait(c, m, ts));
}

/* ---- threads ---- */

struct thrd_data {
    c11_thrd_start_t func;
    void *arg;
};

static void *thrd_trampoline(void *p)
{
    struct thrd_data d = *(struct thrd_data *)p;
    free(p);
    return (void *)(intptr_t)d.func(d.arg);
}

EXPORT int thrd_create(pthread_t *thr, c11_thrd_start_t func, void *arg)
{
    struct thrd_data *d = malloc(sizeof(*d));
    if (!d) return c11_thrd_nomem;
    d->func = func;
    d->arg = arg;
    int r = pthread_create(thr, NULL, thrd_trampoline, d);
    if (r != 0) {
        free(d);
        return r == ENOMEM ? c11_thrd_nomem : c11_thrd_error;
    }
    return c11_thrd_success;
}

EXPORT pthread_t thrd_current(void) { return pthread_self(); }
EXPORT int thrd_equal(pthread_t a, pthread_t b) { return pthread_equal(a, b); }
EXPORT int thrd_detach(pthread_t thr) { return map_error(pthread_detach(thr)); }
EXPORT void thrd_yield(void) { sched_yield(); }

EXPORT int thrd_join(pthread_t thr, int *res)
{
    void *ret = NULL;
    if (pthread_join(thr, &ret) != 0) return c11_thrd_error;
    if (res) *res = (int)(intptr_t)ret;
    return c11_thrd_success;
}

EXPORT __attribute__((noreturn)) void thrd_exit(int res)
{
    pthread_exit((void *)(intptr_t)res);
}

EXPORT int thrd_sleep(const struct timespec *req, struct timespec *rem)
{
    if (nanosleep(req, rem) == 0) return 0;
    return errno == EINTR ? -1 : -2;
}

/* ---- thread-specific storage ---- */

EXPORT int tss_create(pthread_key_t *key, c11_tss_dtor_t dtor) { return map_error(pthread_key_create(key, dtor)); }
EXPORT void tss_delete(pthread_key_t key) { pthread_key_delete(key); }
EXPORT void *tss_get(pthread_key_t key) { return pthread_getspecific(key); }
EXPORT int tss_set(pthread_key_t key, void *val) { return map_error(pthread_setspecific(key, val)); }

/* ---- statx ---- */

/* Filled from fstatat: the statx syscall may be outside the app seccomp allowlist before API 30
 * (a blocked syscall kills the process), so it is never called here. */
EXPORT int statx(int dirfd, const char *path, int flags, unsigned int mask, struct statx *buf)
{
    (void)mask;
    struct stat st;
    int at_flags = flags & (AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH | AT_NO_AUTOMOUNT);
    if (fstatat(dirfd, path, &st, at_flags) != 0) return -1;

    memset(buf, 0, sizeof(*buf));
    buf->stx_mask = STATX_BASIC_STATS;
    buf->stx_blksize = (uint32_t)st.st_blksize;
    buf->stx_nlink = (uint32_t)st.st_nlink;
    buf->stx_uid = st.st_uid;
    buf->stx_gid = st.st_gid;
    buf->stx_mode = (uint16_t)st.st_mode;
    buf->stx_ino = st.st_ino;
    buf->stx_size = (uint64_t)st.st_size;
    buf->stx_blocks = (uint64_t)st.st_blocks;
    buf->stx_atime.tv_sec = st.st_atim.tv_sec;
    buf->stx_atime.tv_nsec = (uint32_t)st.st_atim.tv_nsec;
    buf->stx_mtime.tv_sec = st.st_mtim.tv_sec;
    buf->stx_mtime.tv_nsec = (uint32_t)st.st_mtim.tv_nsec;
    buf->stx_ctime.tv_sec = st.st_ctim.tv_sec;
    buf->stx_ctime.tv_nsec = (uint32_t)st.st_ctim.tv_nsec;
    buf->stx_rdev_major = major(st.st_rdev);
    buf->stx_rdev_minor = minor(st.st_rdev);
    buf->stx_dev_major = major(st.st_dev);
    buf->stx_dev_minor = minor(st.st_dev);
    return 0;
}
