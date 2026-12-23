// Processes restored from a session snapshot keep their old pids, which the session preload translates
// (tools/linuxfs/preload/pidmap.c). /proc names processes by their real ones, so a program finding its peers
// there would not know them: Steam asks lsof which process connected to it and compares the answer with the
// helper it started. In a restored session /proc is shown in old ids: a path naming an old id reaches the
// process, and the ids in a process's stat and status files are given as old ones. Its listing is the
// preload's (dd_pid_dirent).

// Weak references, not dlsym: a lookup that finds nothing allocates its error text, and these are reached from a
// program's first file opens, which an allocator may make from inside malloc.
extern int dd_pid_translating(void) __attribute__((weak));
extern int dd_pid_virtual(int) __attribute__((weak));
extern int dd_pid_real(int) __attribute__((weak));
#define g_pid_virtual dd_pid_virtual
#define g_pid_real dd_pid_real

static int proc_pids_on(void) {
    return dd_pid_translating && dd_pid_virtual && dd_pid_real && dd_pid_translating();
}

#ifndef DDNATV_HOST_TEST
// files.c: a status file's ids as the reader is shown them outside a restored session
static void proc_status_as_root(char *text, size_t *len);
// files.c: to the kernel past the hook's own syscall(), whose openat would take a real id for an old one
static long call_orig_syscall(long number, unsigned long a1, unsigned long a2, unsigned long a3, unsigned long a4, unsigned long a5, unsigned long a6);
#else
#define call_orig_syscall(n, a1, a2, a3, a4, a5, a6) syscall(n, a1, a2, a3, a4, a5, a6)
#endif

// "/proc/<id>[/task/<id>]..." or "/proc/self/task/<id>..." with old ids made real; NULL when there is nothing
// to change, and "" (which nothing opens) when the result does not fit in buf: the path as given would name
// another process.
static const char *proc_pid_path(const char *path, char *buf, size_t size) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return NULL;
    int self = strncmp(path + 6, "self/task/", 10) == 0;
    if ((!self && (path[6] < '1' || path[6] > '9')) || !proc_pids_on()) return NULL;
    char *p = (char *)path + 10;
    long pid = -1, real = -1;
    if (!self) {
        pid = strtol(path + 6, &p, 10);
        if (*p != '/' && *p != '\0') return NULL;
        real = g_pid_real((int)pid);
    }
    long tid = -1, real_tid = -1;
    const char *rest = p;
    if (strncmp(rest, "/task/", 6) == 0 && rest[6] >= '1' && rest[6] <= '9') {
        char *q;
        tid = strtol(rest + 6, &q, 10);
        if (*q == '/' || *q == '\0') {
            real_tid = g_pid_real((int)tid);
            rest = q;
        } else {
            tid = -1;
        }
    }
    if (real == pid && (tid < 0 || real_tid == tid)) return NULL;
    char dir[24] = "self";
    if (!self) snprintf(dir, sizeof(dir), "%ld", real);
    int n = tid < 0 ? snprintf(buf, size, "/proc/%s%s", dir, rest) : snprintf(buf, size, "/proc/%s/task/%ld%s", dir, real_tid, rest);
    return n > 0 && (size_t)n < size ? buf : "";
}

// Whether path is a process's (or thread's) stat or status file: 1 stat, 2 status.
static int proc_pid_file(const char *path) {
    if (!path || strncmp(path, "/proc/", 6) != 0) return 0;
    const char *p = path + 6;
    if (strncmp(p, "thread-self/", 12) == 0) p += 12;
    else {
        if (strncmp(p, "self/", 5) == 0) p += 5;
        else {
            if (*p < '1' || *p > '9') return 0;
            while (*p >= '0' && *p <= '9') p++;
            if (*p++ != '/') return 0;
        }
        if (strncmp(p, "task/", 5) == 0) {
            p += 5;
            if (*p < '1' || *p > '9') return 0;
            while (*p >= '0' && *p <= '9') p++;
            if (*p++ != '/') return 0;
        }
    }
    return !strcmp(p, "stat") ? 1 : !strcmp(p, "status") ? 2 : 0;
}

// Appends the decimal ids in [from, to) to out, each in old ids.
static size_t proc_pid_ids(char *out, size_t cap, size_t used, const char *from, const char *to) {
    while (from < to && used + 16 < cap) {
        if (*from < '0' || *from > '9') {
            out[used++] = *from++;
            continue;
        }
        char *end;
        long v = strtol(from, &end, 10);
        if (end > to) end = (char *)to;
        used += (size_t)snprintf(out + used, cap - used, "%ld", v > 0 ? (long)g_pid_virtual((int)v) : v);
        from = end;
    }
    return used;
}

// stat: the pid (field 1), parent, group, session and terminal group (4, 5, 6, 8); status: the id lines.
static size_t proc_pid_text(int kind, const char *in, size_t len, char *out, size_t cap) {
    size_t used = 0;
    if (kind == 1) {
        const char *open_paren = memchr(in, '(', len), *close_paren = NULL;
        for (const char *s = in + len; s > in; s--)
            if (s[-1] == ')') {
                close_paren = s - 1;
                break;
            }
        if (!open_paren || !close_paren || close_paren < open_paren) {
            memcpy(out, in, len < cap ? len : cap);
            return len < cap ? len : cap;
        }
        used = proc_pid_ids(out, cap, used, in, open_paren);
        size_t name = (size_t)(close_paren + 1 - open_paren);
        if (used + name >= cap) return 0;
        memcpy(out + used, open_paren, name);
        used += name;
        // " S ppid pgrp session tty tpgid ..." : fields 4, 5, 6 and 8 are ids
        const char *p = close_paren + 1, *end = in + len;
        for (int field = 2; p < end && used + 32 < cap;) {
            const char *next = p;
            while (next < end && *next == ' ') next++;
            const char *word_end = next;
            while (word_end < end && *word_end != ' ') word_end++;
            field++;
            memcpy(out + used, p, (size_t)(next - p));
            used += (size_t)(next - p);
            if (field == 4 || field == 5 || field == 6 || field == 8) used = proc_pid_ids(out, cap, used, next, word_end);
            else {
                if (used + (size_t)(word_end - next) >= cap) return 0;
                memcpy(out + used, next, (size_t)(word_end - next));
                used += (size_t)(word_end - next);
            }
            p = word_end;
            if (field == 8) {
                if (used + (size_t)(end - p) >= cap) return 0;
                memcpy(out + used, p, (size_t)(end - p));
                used += (size_t)(end - p);
                break;
            }
        }
        return used;
    }
    static const char *const k_ids[] = {"Tgid:", "Pid:", "PPid:", "TracerPid:", "NStgid:", "NSpid:", "NSpgid:", "NSsid:"};
    for (const char *line = in, *end = in + len; line < end && used + 64 < cap;) {
        const char *nl = memchr(line, '\n', (size_t)(end - line));
        const char *line_end = nl ? nl + 1 : end;
        int ids = 0;
        size_t key = 0;
        for (size_t i = 0; i < sizeof(k_ids) / sizeof(k_ids[0]) && !ids; i++) {
            key = strlen(k_ids[i]);
            ids = (size_t)(line_end - line) > key && memcmp(line, k_ids[i], key) == 0;
        }
        if (ids) {
            memcpy(out + used, line, key);
            used = proc_pid_ids(out, cap, used + key, line + key, line_end);
        } else {
            if (used + (size_t)(line_end - line) >= cap) return 0;
            memcpy(out + used, line, (size_t)(line_end - line));
            used += (size_t)(line_end - line);
        }
        line = line_end;
    }
    return used;
}

static int readonly_proc_copy(const char *name, const char *text, size_t len, int flags) {
    int mfd = (int)syscall(SYS_memfd_create, name, MFD_CLOEXEC);
    if (mfd < 0) return -2;
    for (size_t written = 0; written < len;) {
        ssize_t n = (ssize_t)syscall(SYS_write, mfd, text + written, len - written);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            syscall(SYS_close, mfd);
            return -2;
        }
        written += (size_t)n;
    }
    // Chromium checks O_ACCMODE on the copy before it shares a renderer's status over Mojo.
    char link[48];
    snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", mfd);
    int rd = (int)call_orig_syscall(SYS_openat, (unsigned long)AT_FDCWD, (unsigned long)link,
                                    O_RDONLY | (flags & (O_CLOEXEC | O_NONBLOCK)), 0, 0, 0);
    syscall(SYS_close, mfd);
    return rd < 0 ? -2 : rd;
}

// A relative name can contain a saved pid. Opening it again in the kernel could select another process.
static int finish_proc_read(int fd, const char *name, const char *text, size_t len, int flags) {
    int copy = len ? readonly_proc_copy(name, text, len, flags) : -2;
    if (copy >= 0) {
        // The original open reserved the lowest free descriptor, possibly stdin.
        long result = call_orig_syscall(SYS_dup3, copy, fd, flags & O_CLOEXEC, 0, 0, 0);
        syscall(SYS_close, copy);
        if (result == fd) return fd;
    }
    if (syscall(SYS_lseek, fd, 0, SEEK_SET) == 0 &&
        ((flags & O_CLOEXEC) || syscall(SYS_fcntl, fd, F_SETFD, 0) == 0)) return fd;
    int saved = errno;
    syscall(SYS_close, fd);
    errno = saved;
    return -1;
}

// A process's stat or status file in old ids, in a memory file; -2 when path is no such file, nothing
// is translated here, or it is opened for writing. [real_ids]: the ids in path are the kernel's already.
static int open_proc_pid_file(const char *path, int flags, int real_ids) {
    int kind = proc_pid_file(path);
    // O_DIRECTORY on a file is the kernel's to refuse (ENOTDIR), and O_PATH asks for a descriptor that reads
    // nothing: neither is a reason to hand out a memory file
    if (!kind || (flags & O_ACCMODE) != O_RDONLY || (flags & (O_DIRECTORY | O_PATH)) || !proc_pids_on()) return -2;
    char real_path[PATH_MAX];
    const char *real = real_ids ? NULL : proc_pid_path(path, real_path, sizeof(real_path));
    int fd = (int)call_orig_syscall(SYS_openat, (unsigned long)AT_FDCWD, (unsigned long)(real ? real : path),
                                    O_RDONLY | O_CLOEXEC | (flags & O_NONBLOCK), 0, 0, 0);
    if (fd < 0) return -1;
    char in[8192], out[8448];
    size_t len = 0;
    for (;;) {
        ssize_t n = (ssize_t)syscall(SYS_read, fd, in + len, sizeof(in) - 1 - len);
        if (n <= 0) break;
        len += (size_t)n;
        if (len >= sizeof(in) - 1) break;
    }
    size_t used = proc_pid_text(kind, in, len, out, sizeof(out) - 1);
#ifndef DDNATV_HOST_TEST
    if (kind == 2 && used) {
        out[used] = '\0';
        proc_status_as_root(out, &used);
    }
#endif
    return finish_proc_read(fd, kind == 1 ? "stat" : "status", out, used, flags);
}

// open_proc_pid_file() for name relative to dirfd: the directory's own ids are the kernel's, an id that
// name starts with below /proc or a task directory, or after a process directory's "task/", is the caller's.
static int open_proc_pid_file_at(int dirfd, const char *name, int flags) {
    if (dirfd < 0 || !name || name[0] == '/' || (flags & O_ACCMODE) != O_RDONLY) return -2;
    while (name[0] == '.' && name[1] == '/') name += 2;  // "./stat" is "stat"
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if ((strcmp(base, "stat") != 0 && strcmp(base, "status") != 0) || !proc_pids_on()) return -2;
    char link[48], path[PATH_MAX];
    snprintf(link, sizeof(link), "/proc/thread-self/fd/%d", dirfd);
    long n = call_orig_syscall(SYS_readlinkat, (unsigned long)AT_FDCWD, (unsigned long)link, (unsigned long)path, sizeof(path) - 1, 0, 0);
    if (n <= 0) return -2;
    path[n] = '\0';
    if (strcmp(path, "/proc") != 0 && strncmp(path, "/proc/", 6) != 0) return -2;
    if (strcmp(path, "/proc") == 0) {
        if ((size_t)n + 1 + strlen(name) >= sizeof(path)) return -2;
        path[n] = '/';
        memcpy(path + n + 1, name, strlen(name) + 1);
        return open_proc_pid_file(path, flags, 0);
    }
    const char *rest = name, *task = NULL;
    if (n > 5 && strcmp(path + n - 5, "/task") == 0) task = name;
    else if (n > 6 && strspn(path + 6, "0123456789") == (size_t)n - 6 && strncmp(name, "task/", 5) == 0) task = name + 5;
    long id = -1;
    if (task && task[0] >= '1' && task[0] <= '9') {
        char *end;
        long tid = strtol(task, &end, 10);
        if (*end == '/' || *end == '\0') {
            id = tid;
            rest = end;
        }
    }
    int used = id < 0 ? snprintf(path + n, sizeof(path) - (size_t)n, "/%s", rest)
                      : snprintf(path + n, sizeof(path) - (size_t)n, "%s/%d%s", task == name ? "" : "/task",
                                 g_pid_real((int)id), rest);
    if (used < 0 || (size_t)used >= sizeof(path) - (size_t)n) return -2;
    return open_proc_pid_file(path, flags, 1);
}
