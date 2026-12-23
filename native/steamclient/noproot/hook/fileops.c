// Part of libddnatv-hook.so, included by ddnatv-hook.c (one translation unit, so the
// parts share their static functions and are built with the same command as before).
//
// Other file operations: access, chmod, unlink, mkdir, rename, readlink, extended attributes,
// links, times, truncate, statfs, the working directory, realpath and scandir.

#ifndef DDNATV_HOST_TEST

// Hook faccessat
int faccessat(int dirfd, const char *pathname, int mode, int flags) {
    init_ddnatv_hook();
    if (!pathname) {
        errno = EFAULT;
        return -1;
    }
    DDNATV_AT_REMAP(dirfd, pathname);

    struct stat st;
    int stat_flags = (flags & AT_SYMLINK_NOFOLLOW) ? AT_SYMLINK_NOFOLLOW : 0;
    if (fstatat(dirfd, pathname, &st, stat_flags) != 0) {
        return -1;
    }

    if (mode == F_OK) {
        return 0;
    }

    if (mode & X_OK) {
        if (S_ISDIR(st.st_mode)) return 0;
        if ((st.st_mode & 0111) != 0) return 0;
        if (strstr(pathname, "/bin/") || strstr(pathname, "/sbin/")) return 0;
        errno = EACCES;
        return -1;
    }

    return 0;
}

int faccessat2(int dirfd, const char *pathname, int mode, int flags) {
    return faccessat(dirfd, pathname, mode, flags);
}

// Hook access
int access(const char *pathname, int mode) {
    return faccessat(AT_FDCWD, pathname, mode, 0);
}

// Hook euidaccess and eaccess
int euidaccess(const char *pathname, int mode) {
    return faccessat(AT_FDCWD, pathname, mode, AT_EACCESS);
}

int eaccess(const char *pathname, int mode) {
    return faccessat(AT_FDCWD, pathname, mode, AT_EACCESS);
}

// Hook chmod
int chmod(const char *pathname, mode_t mode) {
    static int (*orig_chmod)(const char *, mode_t) = NULL;
    if (!orig_chmod) orig_chmod = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "chmod");
    if (!orig_chmod) return -1;
    char buf[PATH_MAX];
    const char *target = rewrite_path_follow(pathname, buf, sizeof(buf));
    int ret = orig_chmod(target, mode);
    if (ret != 0 && ((mode & 06000) != 0 || errno == EPERM || errno == EACCES || errno == ENOSYS)) {
        ret = orig_chmod(target, mode & 01777);
    }
    if (ret != 0 && (errno == EPERM || errno == EACCES)) {
        errno = 0;
        return 0;
    }
    return ret;
}

// Hook fchmod
int fchmod(int fd, mode_t mode) {
    static int (*orig_fchmod)(int, mode_t) = NULL;
    if (!orig_fchmod) orig_fchmod = (int (*)(int, mode_t))dlsym(RTLD_NEXT, "fchmod");
    if (!orig_fchmod) return -1;
    int ret = orig_fchmod(fd, mode);
    if (ret != 0 && ((mode & 06000) != 0 || errno == EPERM || errno == EACCES || errno == ENOSYS)) {
        ret = orig_fchmod(fd, mode & 01777);
    }
    if (ret != 0 && (errno == EPERM || errno == EACCES)) {
        errno = 0;
        return 0;
    }
    return ret;
}

// Hook fchmodat
int fchmodat(int dirfd, const char *pathname, mode_t mode, int flags) {
    static int (*orig_fchmodat)(int, const char *, mode_t, int) = NULL;
    if (!orig_fchmodat) orig_fchmodat = (int (*)(int, const char *, mode_t, int))dlsym(RTLD_NEXT, "fchmodat");
    if (!orig_fchmodat) return -1;
    DDNATV_AT_REMAP(dirfd, pathname);
    char buf[PATH_MAX];
    const char *target = (pathname && pathname[0] == '/') ? rewrite_path(pathname, buf, sizeof(buf)) : pathname;
    int ret = orig_fchmodat(dirfd, target, mode, flags);
    if (ret != 0 && ((mode & 06000) != 0 || errno == EPERM || errno == EACCES || errno == ENOSYS)) {
        ret = orig_fchmodat(dirfd, target, mode & 01777, flags);
    }
    if (ret != 0 && (errno == EPERM || errno == EACCES)) {
        errno = 0;
        return 0;
    }
    return ret;
}

// Hook unlink
int unlink(const char *pathname) {
    static int (*orig_unlink)(const char *) = NULL;
    if (!orig_unlink) orig_unlink = (int (*)(const char *))dlsym(RTLD_NEXT, "unlink");
    char buf[PATH_MAX];
    char stable[PATH_MAX];
    int alias = pathname && ctx_sock_stable_path(pathname, stable, sizeof(stable));
    const char *target = alias ? stable : rewrite_path(pathname, buf, sizeof(buf));
    if (!alias) unlink_mapped_unix_socket(target);
    dev_t hl_dev = 0;
    ino_t hl_ino = 0;
    int hardlinked = lookup_emulated_hardlink_at(AT_FDCWD, target, &hl_dev, &hl_ino);
    int ret = orig_unlink(target);
    if (ret != 0 && refused_in_repaired_dir(AT_FDCWD, target)) {
        // The name could not be looked up while its directory was closed
        hardlinked = lookup_emulated_hardlink_at(AT_FDCWD, target, &hl_dev, &hl_ino);
        ret = orig_unlink(target);
    }
    if (ret == 0 && hardlinked) unregister_emulated_hardlink(hl_dev, hl_ino);
    return ret;
}

// Hook unlinkat
int unlinkat(int dirfd, const char *pathname, int flags) {
    static int (*orig_unlinkat)(int, const char *, int) = NULL;
    if (!orig_unlinkat) orig_unlinkat = (int (*)(int, const char *, int))dlsym(RTLD_NEXT, "unlinkat");
    DDNATV_AT_REMAP(dirfd, pathname);
    char buf[PATH_MAX];
    char stable[PATH_MAX];
    int alias = pathname && ctx_sock_stable_path(pathname, stable, sizeof(stable));
    const char *target = alias ? stable : ((pathname && pathname[0] == '/') ? rewrite_path(pathname, buf, sizeof(buf)) : pathname);
    if (alias) dirfd = AT_FDCWD;
    dev_t hl_dev = 0;
    ino_t hl_ino = 0;
    int hardlinked = 0;
    if (target) {
        if (!alias) unlink_mapped_unix_socket(target);
        hardlinked = lookup_emulated_hardlink_at(dirfd, target, &hl_dev, &hl_ino);
    }
    int ret = orig_unlinkat ? orig_unlinkat(dirfd, target, flags) : -1;
    if (ret != 0 && orig_unlinkat && refused_in_repaired_dir(dirfd, target)) {
        hardlinked = target ? lookup_emulated_hardlink_at(dirfd, target, &hl_dev, &hl_ino) : 0;
        ret = orig_unlinkat(dirfd, target, flags);
    }
    if (ret == 0 && hardlinked) unregister_emulated_hardlink(hl_dev, hl_ino);
    return ret;
}

// Hook rmdir
int rmdir(const char *pathname) {
    static int (*orig_rmdir)(const char *) = NULL;
    if (!orig_rmdir) orig_rmdir = (int (*)(const char *))dlsym(RTLD_NEXT, "rmdir");
    char buf[PATH_MAX];
    const char *target = rewrite_path(pathname, buf, sizeof(buf));
    int ret = orig_rmdir(target);
    if (ret != 0 && refused_in_repaired_dir(AT_FDCWD, target)) ret = orig_rmdir(target);
    return ret;
}

// glibc's remove() calls its internal unlinkat, which no preload can see: GLib's g_file_delete()
// got ENOENT for every guest path, and Flatpak could not replace an app's "current" link
int remove(const char *pathname) {
    if (unlink(pathname) == 0) return 0;
    if (errno != EISDIR) return -1;
    return rmdir(pathname);
}

// glob() and nftw() walk directories with glibc's internal calls too. glob() is given the hook's
// own through GLOB_ALTDIRFUNC; nftw() walks the mapped directory and its callback is given guest paths.
static int glob_alt_stat(const char *path, void *st) { return stat(path, (struct stat *)st); }
static int glob_alt_lstat(const char *path, void *st) { return lstat(path, (struct stat *)st); }
static void *glob_alt_opendir(const char *path) { return opendir(path); }
static void *glob_alt_readdir(void *dir) { return readdir((DIR *)dir); }
static void glob_alt_closedir(void *dir) { closedir((DIR *)dir); }

int glob(const char *pattern, int flags, int (*errfunc)(const char *, int), glob_t *pglob) {
    static int (*orig_glob)(const char *, int, int (*)(const char *, int), glob_t *) = NULL;
    if (!orig_glob) orig_glob = (int (*)(const char *, int, int (*)(const char *, int), glob_t *))dlsym(RTLD_NEXT, "glob");
    if (pglob && !(flags & GLOB_ALTDIRFUNC)) {
        init_ddnatv_hook();
        pglob->gl_closedir = glob_alt_closedir;
        pglob->gl_readdir = (struct dirent *(*)(void *))glob_alt_readdir;
        pglob->gl_opendir = glob_alt_opendir;
        pglob->gl_lstat = (int (*)(const char *, struct stat *))glob_alt_lstat;
        pglob->gl_stat = (int (*)(const char *, struct stat *))glob_alt_stat;
        flags |= GLOB_ALTDIRFUNC;
    }
    return orig_glob ? orig_glob(pattern, flags, errfunc, pglob) : GLOB_NOSPACE;
}

int glob64(const char *pattern, int flags, int (*errfunc)(const char *, int), glob64_t *pglob) {
    return glob(pattern, flags, errfunc, (glob_t *)pglob);
}

static __thread struct {
    const char *host, *guest;
    size_t host_len, guest_len;
    int (*nftw_fn)(const char *, const struct stat *, int, struct FTW *);
    int (*ftw_fn)(const char *, const struct stat *, int);
} t_walk;

static const char *walk_guest_path(const char *path, char *buf, size_t size, int *base) {
    if (!t_walk.host || strncmp(path, t_walk.host, t_walk.host_len) != 0) return path;
    const char *rest = path + t_walk.host_len;
    if (*rest != '\0' && *rest != '/') return path;
    // a walk of "/" gives "/etc", not "//etc"
    size_t guest_len = (t_walk.guest_len == 1 && *rest == '/') ? 0 : t_walk.guest_len;
    size_t n = ddnatv_append(buf, size, 0, t_walk.guest, guest_len);
    ddnatv_append(buf, size, n, rest, strlen(rest));
    if (base) *base = *base - (int)t_walk.host_len + (int)guest_len;
    return buf;
}

static int walk_nftw_cb(const char *path, const struct stat *st, int type, struct FTW *ftwbuf) {
    char buf[PATH_MAX];
    struct FTW guest_ftw = *ftwbuf;
    return t_walk.nftw_fn(walk_guest_path(path, buf, sizeof(buf), &guest_ftw.base), st, type, &guest_ftw);
}

static int walk_ftw_cb(const char *path, const struct stat *st, int type) {
    char buf[PATH_MAX];
    return t_walk.ftw_fn(walk_guest_path(path, buf, sizeof(buf), NULL), st, type);
}

int nftw(const char *dir, int (*fn)(const char *, const struct stat *, int, struct FTW *), int fds, int flags) {
    static int (*orig_nftw)(const char *, int (*)(const char *, const struct stat *, int, struct FTW *), int, int) = NULL;
    if (!orig_nftw) orig_nftw = (int (*)(const char *, int (*)(const char *, const struct stat *, int, struct FTW *), int, int))dlsym(RTLD_NEXT, "nftw");
    if (!orig_nftw) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    const char *target = rewrite_path(dir, buf, sizeof(buf));
    if (target == dir || !fn) return orig_nftw(dir, fn, fds, flags);
    __typeof__(t_walk) saved = t_walk;
    t_walk.host = target; t_walk.host_len = strlen(target);
    while (t_walk.host_len > 1 && target[t_walk.host_len - 1] == '/') t_walk.host_len--;
    t_walk.guest = dir; t_walk.guest_len = strlen(dir);
    while (t_walk.guest_len > 1 && dir[t_walk.guest_len - 1] == '/') t_walk.guest_len--;
    t_walk.nftw_fn = fn;
    int ret = orig_nftw(target, walk_nftw_cb, fds, flags);
    t_walk = saved;
    return ret;
}

int nftw64(const char *dir, int (*fn)(const char *, const struct stat64 *, int, struct FTW *), int fds, int flags) {
    return nftw(dir, (int (*)(const char *, const struct stat *, int, struct FTW *))fn, fds, flags);
}

int ftw(const char *dir, int (*fn)(const char *, const struct stat *, int), int fds) {
    static int (*orig_ftw)(const char *, int (*)(const char *, const struct stat *, int), int) = NULL;
    if (!orig_ftw) orig_ftw = (int (*)(const char *, int (*)(const char *, const struct stat *, int), int))dlsym(RTLD_NEXT, "ftw");
    if (!orig_ftw) { errno = ENOSYS; return -1; }
    char buf[PATH_MAX];
    const char *target = rewrite_path(dir, buf, sizeof(buf));
    if (target == dir || !fn) return orig_ftw(dir, fn, fds);
    __typeof__(t_walk) saved = t_walk;
    t_walk.host = target; t_walk.host_len = strlen(target);
    while (t_walk.host_len > 1 && target[t_walk.host_len - 1] == '/') t_walk.host_len--;
    t_walk.guest = dir; t_walk.guest_len = strlen(dir);
    while (t_walk.guest_len > 1 && dir[t_walk.guest_len - 1] == '/') t_walk.guest_len--;
    t_walk.ftw_fn = fn;
    int ret = orig_ftw(target, walk_ftw_cb, fds);
    t_walk = saved;
    return ret;
}

int ftw64(const char *dir, int (*fn)(const char *, const struct stat64 *, int), int fds) {
    return ftw(dir, (int (*)(const char *, const struct stat *, int))fn, fds);
}

// The app is root for the programs it runs, and root enters and writes every directory whatever its
// mode; the app does not. dpkg makes each new directory with mode 0 and sets the mode a moment later,
// and a chmod that fails is reported as done (see chmod), which left directories nobody could put a
// file in: "Permission denied" in /usr/share/applications and others (#44). So a directory always
// keeps its owner's read, write and search rights.
#define NEW_DIR_OWNER_RIGHTS S_IRWXU

// Hook mkdir
int mkdir(const char *pathname, mode_t mode) {
    static int (*orig_mkdir)(const char *, mode_t) = NULL;
    if (!orig_mkdir) orig_mkdir = (int (*)(const char *, mode_t))dlsym(RTLD_NEXT, "mkdir");
    char buf[PATH_MAX];
    const char *target = rewrite_path(pathname, buf, sizeof(buf));
    int ret = orig_mkdir(target, mode | NEW_DIR_OWNER_RIGHTS);
    if (ret != 0 && refused_in_repaired_dir(AT_FDCWD, target)) ret = orig_mkdir(target, mode | NEW_DIR_OWNER_RIGHTS);
    return ret;
}

// Hook mkdirat
int mkdirat(int dirfd, const char *pathname, mode_t mode) {
    static int (*orig_mkdirat)(int, const char *, mode_t) = NULL;
    if (!orig_mkdirat) orig_mkdirat = (int (*)(int, const char *, mode_t))dlsym(RTLD_NEXT, "mkdirat");
    DDNATV_AT_REMAP(dirfd, pathname);
    char buf[PATH_MAX];
    const char *target = (pathname && pathname[0] == '/') ? rewrite_path(pathname, buf, sizeof(buf)) : pathname;
    int ret = orig_mkdirat(dirfd, target, mode | NEW_DIR_OWNER_RIGHTS);
    if (ret != 0 && refused_in_repaired_dir(dirfd, target)) ret = orig_mkdirat(dirfd, target, mode | NEW_DIR_OWNER_RIGHTS);
    return ret;
}

static void ensure_dir_exists(const char *path) {
    if (!path || path[0] == '\0') return;
    char tmp[PATH_MAX];
    strncpy(tmp, path, sizeof(tmp) - 1);
    tmp[sizeof(tmp) - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

// Hook inotify_add_watch
int inotify_add_watch(int fd, const char *pathname, uint32_t mask) {
    static int (*orig_inotify_add_watch)(int, const char *, uint32_t) = NULL;
    if (!orig_inotify_add_watch) orig_inotify_add_watch = (int (*)(int, const char *, uint32_t))dlsym(RTLD_NEXT, "inotify_add_watch");
    if (!pathname) return -1;
    char buf[PATH_MAX];
    const char *target = rewrite_path(pathname, buf, sizeof(buf));
    if (!orig_inotify_add_watch) return -1;
    unsigned restores = __atomic_load_n(&g_watch_restores, __ATOMIC_ACQUIRE);
    int wd = orig_inotify_add_watch(fd, target, mask);
    if (wd < 0 && errno == ENOENT && (mask & IN_ONLYDIR)) {
        ensure_dir_exists(target);
        wd = orig_inotify_add_watch(fd, target, mask);
    }
    while (wd > 0) {
        unsigned mine = watch_noted(fd, wd, mask, target);
        unsigned now = __atomic_load_n(&g_watch_restores, __ATOMIC_ACQUIRE);
        if (now == restores) break;
        // A restore came after the kernel added the watch, maybe before it was noted and so not replayed:
        // added again on the restored instance, which gives the replayed watch's number if it was. Not when
        // another thread changed or removed the watch since: the replay carried that, the later state.
        restores = now;
        // a record that could not be made (no memory) is repaired too: the replay had nothing of it
        if (mine && watch_seq_of(fd, wd) != mine) break;
        int again = orig_inotify_add_watch(fd, target, mask & ~IN_MASK_CREATE);
        if (again != wd) watch_forget(fd, wd);
        wd = again;
    }
    return wd;
}

// Hook rename
int rename(const char *oldpath, const char *newpath) {
    static int (*orig_rename)(const char *, const char *) = NULL;
    if (!orig_rename) orig_rename = (int (*)(const char *, const char *))dlsym(RTLD_NEXT, "rename");
    char buf1[PATH_MAX];
    char buf2[PATH_MAX];
    const char *target_old = rewrite_path(oldpath, buf1, sizeof(buf1));
    const char *target_new = rewrite_path(newpath, buf2, sizeof(buf2));
    dev_t hl_dev = 0;
    ino_t hl_ino = 0;
    int hardlinked = lookup_emulated_hardlink_at(AT_FDCWD, target_new, &hl_dev, &hl_ino);
    int ret = orig_rename(target_old, target_new);
    if (ret != 0 && errno == EACCES) {
        // Both directories: the old name is taken out of one, the new put in the other
        int refused = errno;
        int fixed_old = refused_in_repaired_dir(AT_FDCWD, target_old);
        errno = refused;
        int fixed_new = refused_in_repaired_dir(AT_FDCWD, target_new);
        if (fixed_old || fixed_new) {
            hardlinked = lookup_emulated_hardlink_at(AT_FDCWD, target_new, &hl_dev, &hl_ino);
            ret = orig_rename(target_old, target_new);
        }
    }
    if (ret == 0 && hardlinked) unregister_emulated_hardlink(hl_dev, hl_ino);
    return ret;
}

// Hook renameat
int renameat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath) {
    static int (*orig_renameat)(int, const char *, int, const char *) = NULL;
    if (!orig_renameat) orig_renameat = (int (*)(int, const char *, int, const char *))dlsym(RTLD_NEXT, "renameat");
    DDNATV_AT_REMAP_NAMED(olddirfd, oldpath, ddnatv_at_old);
    DDNATV_AT_REMAP_NAMED(newdirfd, newpath, ddnatv_at_new);
    char buf1[PATH_MAX];
    char buf2[PATH_MAX];
    const char *target_old = (oldpath && oldpath[0] == '/') ? rewrite_path(oldpath, buf1, sizeof(buf1)) : oldpath;
    const char *target_new = (newpath && newpath[0] == '/') ? rewrite_path(newpath, buf2, sizeof(buf2)) : newpath;
    dev_t hl_dev = 0;
    ino_t hl_ino = 0;
    int hardlinked = lookup_emulated_hardlink_at(newdirfd, target_new, &hl_dev, &hl_ino);
    int ret = orig_renameat(olddirfd, target_old, newdirfd, target_new);
    if (ret != 0 && errno == EACCES) {
        int refused = errno;
        int fixed_old = refused_in_repaired_dir(olddirfd, target_old);
        errno = refused;
        int fixed_new = refused_in_repaired_dir(newdirfd, target_new);
        if (fixed_old || fixed_new) {
            hardlinked = lookup_emulated_hardlink_at(newdirfd, target_new, &hl_dev, &hl_ino);
            ret = orig_renameat(olddirfd, target_old, newdirfd, target_new);
        }
    }
    if (ret == 0 && hardlinked) unregister_emulated_hardlink(hl_dev, hl_ino);
    return ret;
}

// Hook renameat2
int renameat2(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, unsigned int flags) {
    static int (*orig_renameat2)(int, const char *, int, const char *, unsigned int) = NULL;
    if (!orig_renameat2) {
        orig_renameat2 = (int (*)(int, const char *, int, const char *, unsigned int))dlsym(RTLD_NEXT, "renameat2");
        if (!orig_renameat2) return renameat(olddirfd, oldpath, newdirfd, newpath);
    }
    DDNATV_AT_REMAP_NAMED(olddirfd, oldpath, ddnatv_at_old);
    DDNATV_AT_REMAP_NAMED(newdirfd, newpath, ddnatv_at_new);
    char buf1[PATH_MAX];
    char buf2[PATH_MAX];
    const char *target_old = (oldpath && oldpath[0] == '/') ? rewrite_path(oldpath, buf1, sizeof(buf1)) : oldpath;
    const char *target_new = (newpath && newpath[0] == '/') ? rewrite_path(newpath, buf2, sizeof(buf2)) : newpath;
    dev_t hl_dev = 0;
    ino_t hl_ino = 0;
    // RENAME_EXCHANGE keeps both files, so nothing is replaced.
    int hardlinked = !(flags & RENAME_EXCHANGE) && lookup_emulated_hardlink_at(newdirfd, target_new, &hl_dev, &hl_ino);
    int ret = orig_renameat2(olddirfd, target_old, newdirfd, target_new, flags);
    if (ret != 0 && errno == EACCES) {
        int refused = errno;
        int fixed_old = refused_in_repaired_dir(olddirfd, target_old);
        errno = refused;
        int fixed_new = refused_in_repaired_dir(newdirfd, target_new);
        if (fixed_old || fixed_new) {
            hardlinked = !(flags & RENAME_EXCHANGE) && lookup_emulated_hardlink_at(newdirfd, target_new, &hl_dev, &hl_ino);
            ret = orig_renameat2(olddirfd, target_old, newdirfd, target_new, flags);
        }
    }
    if (ret == 0 && hardlinked) unregister_emulated_hardlink(hl_dev, hl_ino);
    return ret;
}

static ssize_t copy_readlink_result(char *buf, size_t bufsiz, const char *out, ssize_t ret) {
    if (ret <= 0 || out == buf) return ret;
    size_t n = (size_t)ret < bufsiz ? (size_t)ret : bufsiz;
    memcpy(buf, out, n);
    if (n < bufsiz) buf[n] = '\0';
    return (ssize_t)n;
}

// Hook readlink
ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    if (is_proc_self_exe(pathname)) {
        ssize_t exe_len = handle_proc_self_exe(buf, bufsiz);
        if (exe_len >= 0) return exe_len;
    } else {
        ssize_t exe_len = handle_proc_other_exe(pathname, buf, bufsiz);
        if (exe_len >= 0) return exe_len;
    }
    static ssize_t (*orig_readlink)(const char *, char *, size_t) = NULL;
    if (!orig_readlink) orig_readlink = (ssize_t (*)(const char *, char *, size_t))dlsym(RTLD_NEXT, "readlink");
    char pbuf[PATH_MAX];
    const char *target = rewrite_path(pathname, pbuf, sizeof(pbuf));
    char whole[PATH_MAX];
    char *out = bufsiz && bufsiz < sizeof(whole) ? whole : buf;
    size_t outsiz = out == whole ? sizeof(whole) : bufsiz;
    ssize_t ret = orig_readlink ? orig_readlink(target, out, outsiz) : -1;
    if (ret < 0 && errno == ENOENT) {
        char alt[PATH_MAX];
        const char *retry = usrmerge_retry_path(target, alt, sizeof(alt));
        if (retry) ret = orig_readlink(retry, out, outsiz);
    }
    return copy_readlink_result(buf, bufsiz, out, postprocess_readlink(pathname, out, ret, outsiz));
}

// Hook readlinkat
ssize_t readlinkat(int dirfd, const char *pathname, char *buf, size_t bufsiz) {
    static ssize_t (*orig_readlinkat)(int, const char *, char *, size_t) = NULL;
    if (!orig_readlinkat) orig_readlinkat = (ssize_t (*)(int, const char *, char *, size_t))dlsym(RTLD_NEXT, "readlinkat");
    const char *given = pathname;
    DDNATV_AT_REMAP(dirfd, pathname);
    // after the remap: "proc/self/exe" relative to a descriptor for "/" is /proc/self/exe as well
    {
        ssize_t exe_len = handle_proc_exe_at(dirfd, pathname, buf, bufsiz);
        if (exe_len >= 0) return exe_len;
    }
    if (is_proc_self_exe(pathname)) {
        ssize_t exe_len = handle_proc_self_exe(buf, bufsiz);
        if (exe_len >= 0) return exe_len;
    } else {
        ssize_t exe_len = handle_proc_other_exe(pathname, buf, bufsiz);
        if (exe_len >= 0) return exe_len;
    }
    char pbuf[PATH_MAX];
    const char *target = (pathname && pathname[0] == '/') ? rewrite_path(pathname, pbuf, sizeof(pbuf)) : pathname;
    char whole[PATH_MAX];
    char *out = bufsiz && bufsiz < sizeof(whole) ? whole : buf;
    size_t outsiz = out == whole ? sizeof(whole) : bufsiz;
    ssize_t ret = orig_readlinkat ? orig_readlinkat(dirfd, target, out, outsiz) : -1;
    if (ret < 0 && errno == ENOENT && pathname && pathname[0] == '/') {
        char alt[PATH_MAX];
        const char *retry = usrmerge_retry_path(target, alt, sizeof(alt));
        if (retry) ret = orig_readlinkat(dirfd, retry, out, outsiz);
    }
    return copy_readlink_result(buf, bufsiz, out, postprocess_named_readlink(pathname, pathname == given ? pathname : NULL, out, ret, outsiz));
}

// Fortified readlink variants used by dpkg / update-alternatives
ssize_t __readlink_chk(const char *pathname, char *buf, size_t bufsiz, size_t buflen) {
    return readlink(pathname, buf, bufsiz);
}

ssize_t __readlinkat_chk(int dirfd, const char *pathname, char *buf, size_t bufsiz, size_t buflen) {
    return readlinkat(dirfd, pathname, buf, bufsiz);
}

// Ubuntu's programs find Android's SELinux (enforcing) through libselinux and then ask its policy
// questions it has no answers for. The one that mattered: PAM's pam_rootok, which lets root
// change its own entries, asks "may this user be root" and was refused, so chfn, chsh and
// `adduser --gecos` (the installation of PostgreSQL) failed with "PAM: Authentication failure".
// Ubuntu does not use SELinux, so for its programs it is off, as its labels are hidden below.
int is_selinux_enabled(void) { return 0; }

// Extended attributes take the same paths as stat(). Without these hooks coreutils read
// security.selinux with the Ubuntu path itself: `ls -l` printed an error line for every file
// Android lacks (/etc/os-release) and showed Android's own label for the ones it has
// (/etc/passwd). Ubuntu does not use SELinux, so its label is hidden altogether: `ls -l` looks as
// on Ubuntu and cp/tar/rsync do not try to copy Android's labels.
ssize_t getxattr(const char *path, const char *name, void *value, size_t size) {
    static ssize_t (*orig_getxattr)(const char *, const char *, void *, size_t) = NULL;
    if (!orig_getxattr) orig_getxattr = (ssize_t (*)(const char *, const char *, void *, size_t))dlsym(RTLD_NEXT, "getxattr");
    if (is_selinux_xattr(name) || (name && strcmp(name, "security.capability") == 0)) {
        errno = ENODATA;
        return -1;
    }
    char pbuf[PATH_MAX];
    return orig_getxattr ? orig_getxattr(rewrite_path_follow(path, pbuf, sizeof(pbuf)), name, value, size) : -1;
}

ssize_t lgetxattr(const char *path, const char *name, void *value, size_t size) {
    static ssize_t (*orig_lgetxattr)(const char *, const char *, void *, size_t) = NULL;
    if (!orig_lgetxattr) orig_lgetxattr = (ssize_t (*)(const char *, const char *, void *, size_t))dlsym(RTLD_NEXT, "lgetxattr");
    if (is_selinux_xattr(name) || (name && strcmp(name, "security.capability") == 0)) {
        errno = ENODATA;
        return -1;
    }
    char pbuf[PATH_MAX];
    return orig_lgetxattr ? orig_lgetxattr(rewrite_path(path, pbuf, sizeof(pbuf)), name, value, size) : -1;
}

ssize_t listxattr(const char *path, char *list, size_t size) {
    static ssize_t (*orig_listxattr)(const char *, char *, size_t) = NULL;
    if (!orig_listxattr) orig_listxattr = (ssize_t (*)(const char *, char *, size_t))dlsym(RTLD_NEXT, "listxattr");
    char pbuf[PATH_MAX];
    ssize_t ret = orig_listxattr ? orig_listxattr(rewrite_path_follow(path, pbuf, sizeof(pbuf)), list, size) : -1;
    return size > 0 ? drop_selinux_xattr(list, ret) : ret;
}

ssize_t llistxattr(const char *path, char *list, size_t size) {
    static ssize_t (*orig_llistxattr)(const char *, char *, size_t) = NULL;
    if (!orig_llistxattr) orig_llistxattr = (ssize_t (*)(const char *, char *, size_t))dlsym(RTLD_NEXT, "llistxattr");
    char pbuf[PATH_MAX];
    ssize_t ret = orig_llistxattr ? orig_llistxattr(rewrite_path(path, pbuf, sizeof(pbuf)), list, size) : -1;
    return size > 0 ? drop_selinux_xattr(list, ret) : ret;
}

ssize_t fgetxattr(int fd, const char *name, void *value, size_t size) {
    static ssize_t (*orig_fgetxattr)(int, const char *, void *, size_t) = NULL;
    if (!orig_fgetxattr) orig_fgetxattr = (ssize_t (*)(int, const char *, void *, size_t))dlsym(RTLD_NEXT, "fgetxattr");
    if (is_selinux_xattr(name) || (name && strcmp(name, "security.capability") == 0)) {
        errno = ENODATA;
        return -1;
    }
    return orig_fgetxattr ? orig_fgetxattr(fd, name, value, size) : -1;
}

ssize_t flistxattr(int fd, char *list, size_t size) {
    static ssize_t (*orig_flistxattr)(int, char *, size_t) = NULL;
    if (!orig_flistxattr) orig_flistxattr = (ssize_t (*)(int, char *, size_t))dlsym(RTLD_NEXT, "flistxattr");
    ssize_t ret = orig_flistxattr ? orig_flistxattr(fd, list, size) : -1;
    return size > 0 ? drop_selinux_xattr(list, ret) : ret;
}

int setxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    if (name && strcmp(name, "security.capability") == 0) return 0;
    static int (*orig_setxattr)(const char *, const char *, const void *, size_t, int) = NULL;
    if (!orig_setxattr) orig_setxattr = (int (*)(const char *, const char *, const void *, size_t, int))dlsym(RTLD_NEXT, "setxattr");
    char pbuf[PATH_MAX];
    return orig_setxattr ? orig_setxattr(rewrite_path_follow(path, pbuf, sizeof(pbuf)), name, value, size, flags) : -1;
}

int lsetxattr(const char *path, const char *name, const void *value, size_t size, int flags) {
    if (name && strcmp(name, "security.capability") == 0) return 0;
    static int (*orig_lsetxattr)(const char *, const char *, const void *, size_t, int) = NULL;
    if (!orig_lsetxattr) orig_lsetxattr = (int (*)(const char *, const char *, const void *, size_t, int))dlsym(RTLD_NEXT, "lsetxattr");
    char pbuf[PATH_MAX];
    return orig_lsetxattr ? orig_lsetxattr(rewrite_path(path, pbuf, sizeof(pbuf)), name, value, size, flags) : -1;
}

int removexattr(const char *path, const char *name) {
    if (name && strcmp(name, "security.capability") == 0) return 0;
    static int (*orig_removexattr)(const char *, const char *) = NULL;
    if (!orig_removexattr) orig_removexattr = (int (*)(const char *, const char *))dlsym(RTLD_NEXT, "removexattr");
    char pbuf[PATH_MAX];
    return orig_removexattr ? orig_removexattr(rewrite_path(path, pbuf, sizeof(pbuf)), name) : -1;
}

int lremovexattr(const char *path, const char *name) {
    if (name && strcmp(name, "security.capability") == 0) return 0;
    static int (*orig_lremovexattr)(const char *, const char *) = NULL;
    if (!orig_lremovexattr) orig_lremovexattr = (int (*)(const char *, const char *))dlsym(RTLD_NEXT, "lremovexattr");
    char pbuf[PATH_MAX];
    return orig_lremovexattr ? orig_lremovexattr(rewrite_path(path, pbuf, sizeof(pbuf)), name) : -1;
}

int fsetxattr(int fd, const char *name, const void *value, size_t size, int flags) {
    static int (*orig)(int, const char *, const void *, size_t, int) = NULL;
    if (name && strcmp(name, "security.capability") == 0) return 0;
    if (!orig) orig = dlsym(RTLD_NEXT, "fsetxattr");
    return orig ? orig(fd, name, value, size, flags) : -1;
}

int fremovexattr(int fd, const char *name) {
    static int (*orig)(int, const char *) = NULL;
    if (name && strcmp(name, "security.capability") == 0) return 0;
    if (!orig) orig = dlsym(RTLD_NEXT, "fremovexattr");
    return orig ? orig(fd, name) : -1;
}

// Hook symlink
int symlink(const char *target, const char *linkpath) {
    static int (*orig_symlink)(const char *, const char *) = NULL;
    if (!orig_symlink) orig_symlink = (int (*)(const char *, const char *))dlsym(RTLD_NEXT, "symlink");
    char pbuf[PATH_MAX], tbuf[PATH_MAX];
    const char *newlink = rewrite_path(linkpath, pbuf, sizeof(pbuf));
    const char *newtarget = (target && target[0] == '/') ? rewrite_path(target, tbuf, sizeof(tbuf)) : target;
    int ret = orig_symlink ? orig_symlink(newtarget, newlink) : -1;
    if (ret != 0 && orig_symlink && refused_in_repaired_dir(AT_FDCWD, newlink)) ret = orig_symlink(newtarget, newlink);
    return ret;
}

// Hook symlinkat
int symlinkat(const char *target, int newdirfd, const char *linkpath) {
    static int (*orig_symlinkat)(const char *, int, const char *) = NULL;
    if (!orig_symlinkat) orig_symlinkat = (int (*)(const char *, int, const char *))dlsym(RTLD_NEXT, "symlinkat");
    DDNATV_AT_REMAP(newdirfd, linkpath);
    char pbuf[PATH_MAX], tbuf[PATH_MAX];
    const char *newlink = (linkpath && linkpath[0] == '/') ? rewrite_path(linkpath, pbuf, sizeof(pbuf)) : linkpath;
    const char *newtarget = (target && target[0] == '/') ? rewrite_path(target, tbuf, sizeof(tbuf)) : target;
    int ret = orig_symlinkat ? orig_symlinkat(newtarget, newdirfd, newlink) : -1;
    if (ret != 0 && orig_symlinkat && refused_in_repaired_dir(newdirfd, newlink)) ret = orig_symlinkat(newtarget, newdirfd, newlink);
    return ret;
}

// Hook linkat
int linkat(int olddirfd, const char *oldpath, int newdirfd, const char *newpath, int flags) {
    static int (*orig_linkat)(int, const char *, int, const char *, int) = NULL;
    if (!orig_linkat) orig_linkat = (int (*)(int, const char *, int, const char *, int))dlsym(RTLD_NEXT, "linkat");
    DDNATV_AT_REMAP_NAMED(olddirfd, oldpath, ddnatv_at_old);
    DDNATV_AT_REMAP_NAMED(newdirfd, newpath, ddnatv_at_new);
    char obuf[PATH_MAX], nbuf[PATH_MAX];
    const char *rold = (oldpath && oldpath[0] == '/') ? rewrite_path(oldpath, obuf, sizeof(obuf)) : oldpath;
    const char *rnew = (newpath && newpath[0] == '/') ? rewrite_path(newpath, nbuf, sizeof(nbuf)) : newpath;
    int ret = orig_linkat ? orig_linkat(olddirfd, rold, newdirfd, rnew, flags) : -1;
    if (ret != 0 && orig_linkat && refused_in_repaired_dir(newdirfd, rnew)) ret = orig_linkat(olddirfd, rold, newdirfd, rnew, flags);
    if (ret != 0 && (errno == EXDEV || errno == EPERM || errno == EACCES || errno == ENOTSUP || errno == ENOSYS)) {
        ret = ddnatv_emulate_hardlinkat(olddirfd, rold, newdirfd, rnew);
    }
    return ret;
}

// Hook link
int link(const char *oldpath, const char *newpath) {
    return linkat(AT_FDCWD, oldpath, AT_FDCWD, newpath, 0);
}

// Hook utime / utimes / lutimes / futimesat / utimensat
int utime(const char *filename, const struct utimbuf *times) {
    static int (*orig_utime)(const char *, const struct utimbuf *) = NULL;
    if (!orig_utime) orig_utime = (int (*)(const char *, const struct utimbuf *))dlsym(RTLD_NEXT, "utime");
    char buf[PATH_MAX];
    const char *target = rewrite_path_follow(filename, buf, sizeof(buf));
    return orig_utime ? orig_utime(target, times) : -1;
}

int utimes(const char *filename, const struct timeval times[2]) {
    static int (*orig_utimes)(const char *, const struct timeval[2]) = NULL;
    if (!orig_utimes) orig_utimes = (int (*)(const char *, const struct timeval[2]))dlsym(RTLD_NEXT, "utimes");
    char buf[PATH_MAX];
    const char *target = rewrite_path_follow(filename, buf, sizeof(buf));
    return orig_utimes ? orig_utimes(target, times) : -1;
}

int lutimes(const char *filename, const struct timeval times[2]) {
    static int (*orig_lutimes)(const char *, const struct timeval[2]) = NULL;
    if (!orig_lutimes) orig_lutimes = (int (*)(const char *, const struct timeval[2]))dlsym(RTLD_NEXT, "lutimes");
    char buf[PATH_MAX];
    const char *target = rewrite_path(filename, buf, sizeof(buf));
    return orig_lutimes ? orig_lutimes(target, times) : -1;
}

int futimesat(int dirfd, const char *pathname, const struct timeval times[2]) {
    static int (*orig_futimesat)(int, const char *, const struct timeval[2]) = NULL;
    if (!orig_futimesat) orig_futimesat = (int (*)(int, const char *, const struct timeval[2]))dlsym(RTLD_NEXT, "futimesat");
    char buf[PATH_MAX];
    const char *target = (pathname && pathname[0] == '/') ? rewrite_path(pathname, buf, sizeof(buf)) : pathname;
    return orig_futimesat ? orig_futimesat(dirfd, target, times) : -1;
}

int utimensat(int dirfd, const char *pathname, const struct timespec times[2], int flags) {
    static int (*orig_utimensat)(int, const char *, const struct timespec[2], int) = NULL;
    if (!orig_utimensat) orig_utimensat = (int (*)(int, const char *, const struct timespec[2], int))dlsym(RTLD_NEXT, "utimensat");
    DDNATV_AT_REMAP(dirfd, pathname);
    char buf[PATH_MAX];
    const char *target = (pathname && pathname[0] == '/') ? rewrite_path(pathname, buf, sizeof(buf)) : pathname;
    return orig_utimensat ? orig_utimensat(dirfd, target, times, flags) : -1;
}

// Hook truncate
int truncate(const char *path, off_t length) {
    static int (*orig_truncate)(const char *, off_t) = NULL;
    if (!orig_truncate) orig_truncate = (int (*)(const char *, off_t))dlsym(RTLD_NEXT, "truncate");
    char buf[PATH_MAX];
    const char *target = rewrite_path_follow(path, buf, sizeof(buf));
    return orig_truncate(target, length);
}

// Hook statfs / statfs64 / statvfs / statvfs64
int statfs(const char *path, struct statfs *buf) {
    static int (*orig_statfs)(const char *, struct statfs *) = NULL;
    if (!orig_statfs) orig_statfs = (int (*)(const char *, struct statfs *))dlsym(RTLD_NEXT, "statfs");
    char pbuf[PATH_MAX];
    const char *target = rewrite_path_follow(path, pbuf, sizeof(pbuf));
    return orig_statfs ? orig_statfs(target, buf) : -1;
}

int statvfs(const char *path, struct statvfs *buf) {
    static int (*orig_statvfs)(const char *, struct statvfs *) = NULL;
    if (!orig_statvfs) orig_statvfs = (int (*)(const char *, struct statvfs *))dlsym(RTLD_NEXT, "statvfs");
    char pbuf[PATH_MAX];
    const char *target = rewrite_path_follow(path, pbuf, sizeof(pbuf));
    return orig_statvfs ? orig_statvfs(target, buf) : -1;
}

// Hook chdir
int chdir(const char *path) {
    static int (*orig_chdir)(const char *) = NULL;
    if (!orig_chdir) orig_chdir = (int (*)(const char *))dlsym(RTLD_NEXT, "chdir");
    char buf[PATH_MAX];
    const char *target = rewrite_path_follow(path, buf, sizeof(buf));
    return orig_chdir ? orig_chdir(target) : -1;
}

// Hook fchdir
int fchdir(int fd) {
    static int (*orig_fchdir)(int) = NULL;
    if (!orig_fchdir) orig_fchdir = (int (*)(int))dlsym(RTLD_NEXT, "fchdir");
    return orig_fchdir ? orig_fchdir(fd) : -1;
}

static int is_current_folder(const char *path) {
    struct stat named, here;
    return call_orig_syscall(SYS_newfstatat, (unsigned long)AT_FDCWD, (unsigned long)path, (unsigned long)&named, 0, 0, 0) == 0 &&
        call_orig_syscall(SYS_newfstatat, (unsigned long)AT_FDCWD, (unsigned long)".", (unsigned long)&here, 0, 0, 0) == 0 &&
        named.st_dev == here.st_dev && named.st_ino == here.st_ino;
}

// Android gives each app process its own mount namespace, so a folder that one guest process opened and
// another made its current one (wineserver opens a game's folders) is "(unreachable)" to the kernel.
// glibc then looks for its name by listing every folder up to "/". 0 when the name is not that folder here.
static size_t cwd_of_other_namespace(char *out, size_t outsz) {
    static const char mark[] = "(unreachable)";
    char given[PATH_MAX], target[PATH_MAX];
    int converted = 0;
    long n = call_orig_syscall(SYS_getcwd, (unsigned long)given, sizeof(given), 0, 0, 0, 0);
    if (n <= (long)sizeof(mark) || memcmp(given, mark, sizeof(mark) - 1) != 0 || given[sizeof(mark) - 1] != '/') return 0;
    const char *raw = given + sizeof(mark) - 1;
    size_t len = strnlen(raw, (size_t)n - (sizeof(mark) - 1));
    if (len >= outsz) return 0;
    memcpy(out, raw, len + 1);
    size_t guest = guest_path_of_mount_source(out, len, outsz, &converted);
    if (converted) return is_current_folder(rewrite_path_follow(out, target, sizeof(target))) ? guest : 0;
    return is_current_folder(raw) ? len : 0;
}

// Hook getcwd
char *getcwd(char *buf, size_t size) {
    static char *(*orig_getcwd)(char *, size_t) = NULL;
    if (!orig_getcwd) orig_getcwd = (char *(*)(char *, size_t))dlsym(RTLD_NEXT, "getcwd");
    char other[PATH_MAX];
    int saved = errno;
    size_t len = buf && !size ? 0 : cwd_of_other_namespace(other, sizeof(other));
    errno = saved;
    if (len) {
        if (size && len >= size) {
            errno = ERANGE;
            return NULL;
        }
        if (!buf && !(buf = malloc(size ? size : len + 1))) return NULL;
        return memcpy(buf, other, len + 1);
    }
    char *res = orig_getcwd ? orig_getcwd(buf, size) : NULL;
    if (res && !buf) return guest_path_of_allocated_mount_source(res);
    if (res) guest_path_of_mount_source(res, strlen(res), size, NULL);
    return res;
}

extern void __chk_fail(void) __attribute__((__noreturn__));
char *__getcwd_chk(char *buf, size_t size, size_t buflen) {
    if (size > buflen) __chk_fail();
    return getcwd(buf, size);
}

// Hook realpath and canonicalize_file_name
char *realpath(const char *path, char *resolved_path) {
    static char *(*orig_realpath)(const char *, char *) = NULL;
    if (!orig_realpath) orig_realpath = (char *(*)(const char *, char *))dlsym(RTLD_NEXT, "realpath");
    if (!path) {
        errno = EINVAL;
        return NULL;
    }
    init_ddnatv_hook();
    if (is_proc_self_exe(path)) {
        char tmp[PATH_MAX];
        ssize_t n = handle_proc_self_exe(tmp, sizeof(tmp) - 1);
        if (n > 0) {
            tmp[n] = '\0';
            if (resolved_path) {
                strncpy(resolved_path, tmp, PATH_MAX - 1);
                resolved_path[PATH_MAX - 1] = '\0';
                return resolved_path;
            } else {
                return strdup(tmp);
            }
        }
    }
    char pbuf[PATH_MAX];
    const char *target = rewrite_path(path, pbuf, sizeof(pbuf));
    char *res = orig_realpath ? orig_realpath(target, resolved_path) : NULL;
    if (res && g_ddnatv_root[0] != '\0' && !is_rootfs_real_path(path)) {
        size_t rlen = g_ddnatv_root_len;
        if (strncmp(res, g_ddnatv_root, rlen) == 0 && (res[rlen] == '/' || res[rlen] == '\0')) {
            size_t rem_len = strlen(res + rlen);
            if (rem_len == 0) {
                res[0] = '/';
                res[1] = '\0';
            } else {
                memmove(res, res + rlen, rem_len + 1);
            }
        }
    }
    if (res && !resolved_path) return guest_path_of_allocated_mount_source(res);
    if (res) guest_path_of_mount_source(res, strlen(res), PATH_MAX, NULL);
    return res;
}

char *__realpath_chk(const char *path, char *resolved_path, size_t resolved_len) {
    return realpath(path, resolved_path);
}

char *canonicalize_file_name(const char *path) {
    return realpath(path, NULL);
}

// Hook scandir and scandir64
int scandir(const char *dirp, struct dirent ***namelist,
            int (*filter)(const struct dirent *),
            int (*compar)(const struct dirent **, const struct dirent **)) {
    static int (*orig_scandir)(const char *, struct dirent ***,
                               int (*)(const struct dirent *),
                               int (*)(const struct dirent **, const struct dirent **)) = NULL;
    if (!orig_scandir) orig_scandir = (int (*)(const char *, struct dirent ***,
                               int (*)(const struct dirent *),
                               int (*)(const struct dirent **, const struct dirent **)))dlsym(RTLD_NEXT, "scandir");
    char buf[PATH_MAX];
    const char *target = rewrite_path(dirp, buf, sizeof(buf));
    return orig_scandir ? orig_scandir(target, namelist, filter, compar) : -1;
}

#if defined(__LP64__)
// Export 64-bit Large File Support (LFS) symbol aliases on 64-bit platforms so that
// calls from libraries compiled with LFS (such as libstdc++ calling fopen64) are intercepted.
__asm__(
    ".globl open64\n"        ".set open64, open\n"
    ".globl openat64\n"      ".set openat64, openat\n"
    ".globl __open64_2\n"    ".set __open64_2, __open_2\n"
    ".globl __openat64_2\n"  ".set __openat64_2, __openat_2\n"
    ".globl creat64\n"       ".set creat64, creat\n"
    ".globl fopen64\n"     ".set fopen64, fopen\n"
    ".globl freopen64\n"   ".set freopen64, freopen\n"
    ".globl stat64\n"      ".set stat64, stat\n"
    ".globl lstat64\n"     ".set lstat64, lstat\n"
    ".globl fstatat64\n"   ".set fstatat64, fstatat\n"
    ".globl truncate64\n"  ".set truncate64, truncate\n"
    ".globl statfs64\n"    ".set statfs64, statfs\n"
    ".globl statvfs64\n"   ".set statvfs64, statvfs\n"
    ".globl scandir64\n"   ".set scandir64, scandir\n"
    ".globl mkstemp64\n"   ".set mkstemp64, mkstemp\n"
    ".globl mkostemp64\n"  ".set mkostemp64, mkostemp\n"
    ".globl mkstemps64\n"  ".set mkstemps64, mkstemps\n"
    ".globl mkostemps64\n" ".set mkostemps64, mkostemps\n"
    ".globl tmpfile64\n"   ".set tmpfile64, tmpfile\n"
);
#endif

#endif /* !DDNATV_HOST_TEST */
