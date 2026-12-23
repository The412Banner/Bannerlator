#ifndef DDNATV_HOST_TEST
#if defined(__aarch64__)

#define LOADER_PATCH_SVC 0xd4000001u
#define LOADER_PATCH_NOP 0xd503201fu
#define LOADER_PATCH_ENOSYS 0x928004a0u
#define LOADER_PATCH_ROBUST 0xd2800c68u
#define LOADER_PATCH_CLONE3 0xd2803668u
#define LOADER_PATCH_RSEQ 0xd28024a8u
#define LOADER_PATCH_WINDOW 16
#define LOADER_PATCH_FILES 4

struct loader_sig {
    uint64_t dev, ino, size, mtime_s, mtime_ns;
};

static const char *const g_loader_paths[LOADER_PATCH_FILES] = {
    "/usr/lib/ld-linux-aarch64.so.1",
    "/usr/lib/aarch64-linux-gnu/ld-linux-aarch64.so.1",
    "/usr/lib/aarch64-linux-gnu/libc.so.6",
    "/usr/lib/libc.so.6",
};
static const char g_loader_stamp[] = "/etc/droiddeck/loader-patched";
static struct loader_sig g_loader_known[LOADER_PATCH_FILES];
static int g_loader_known_count = -1;

static uint32_t loader_get32(const unsigned char *d, size_t at) {
    uint32_t v;
    memcpy(&v, d + at, sizeof(v));
    return v;
}

static void loader_put32(unsigned char *d, size_t at, uint32_t v) {
    memcpy(d + at, &v, sizeof(v));
}

static int loader_patch_termios(unsigned char *d, size_t pos, size_t end) {
    uint32_t movz = loader_get32(d, pos);
    if ((movz & 0x7fe00000u) != 0x52800000u) return 0;
    uint32_t low = (movz >> 5) & 0xffffu;
    if (low < 0x542a || low > 0x542d) return 0;
    uint32_t reg = movz & 0x1fu;
    size_t limit = pos + 4 + 4 * 4;
    if (limit > end) limit = end;
    for (size_t next = pos + 4; next < limit; next += 4) {
        uint32_t movk = loader_get32(d, next);
        if ((movk & 0x7fe00000u) == 0x72a00000u && (movk & 0x1fu) == reg) {
            uint32_t high = (movk >> 5) & 0xffffu;
            uint32_t request;
            if (high == 0x802c && low == 0x542a) request = 0x5401;
            else if (high == 0x402c && low != 0x542a) request = 0x5402 + (low - 0x542b);
            else return 0;
            loader_put32(d, pos, (movz & ~0x1fu & ~(0xffffu << 5)) | (request << 5) | reg);
            loader_put32(d, next, LOADER_PATCH_NOP);
            return 1;
        }
        if ((movk & 0x1fu) == reg || ((movk >> 5) & 0x1fu) == reg || ((movk >> 10) & 0x1fu) == reg ||
            ((movk >> 16) & 0x1fu) == reg)
            return 0;
    }
    return 0;
}

static int loader_patch_image(unsigned char *d, size_t size) {
    if (size < 64 || d[0] != 0x7f || d[1] != 'E' || d[4] != 2 || d[5] != 1) return 0;
    uint16_t machine, phentsize, phnum;
    uint64_t phoff;
    memcpy(&machine, d + 18, 2);
    memcpy(&phoff, d + 32, 8);
    memcpy(&phentsize, d + 54, 2);
    memcpy(&phnum, d + 56, 2);
    if (machine != 183 || phentsize < 56 || phoff > size) return 0;
    int patched = 0;
    for (uint32_t i = 0; i < phnum; i++) {
        uint64_t at = phoff + (uint64_t)i * phentsize;
        if (size < 56 || at > size - 56) break;
        if (loader_get32(d, at) != 1 || (loader_get32(d, at + 4) & 1) == 0) continue;
        uint64_t offset, filesz;
        memcpy(&offset, d + at + 8, 8);
        memcpy(&filesz, d + at + 32, 8);
        if (offset >= size) continue;
        size_t pos = (size_t)((offset + 3) & ~(uint64_t)3);
        size_t end = (size_t)((filesz < size - offset ? offset + filesz : size) & ~(uint64_t)3);
        while (pos + 4 <= end) {
            if (loader_patch_termios(d, pos, end)) {
                patched++;
                pos += 4;
                continue;
            }
            uint32_t insn = loader_get32(d, pos);
            uint32_t replacement = 0;
            if (insn == LOADER_PATCH_ROBUST) replacement = LOADER_PATCH_NOP;
            else if (insn == LOADER_PATCH_CLONE3 || insn == LOADER_PATCH_RSEQ) replacement = LOADER_PATCH_ENOSYS;
            if (replacement) {
                size_t limit = pos + 4 + LOADER_PATCH_WINDOW * 4;
                if (limit > end) limit = end;
                for (size_t next = pos + 4; next < limit; next += 4) {
                    uint32_t following = loader_get32(d, next);
                    if (following == LOADER_PATCH_SVC) {
                        loader_put32(d, next, replacement);
                        patched++;
                        break;
                    }
                    if (following == LOADER_PATCH_ENOSYS || (following & 0x1fu) == 8) break;
                }
            }
            pos += 4;
        }
    }
    return patched;
}

static size_t loader_join(char *out, size_t size, const char *a, size_t a_len, const char *b) {
    size_t b_len = strlen(b);
    if (a_len + b_len + 1 > size) return 0;
    memcpy(out, a, a_len);
    memcpy(out + a_len, b, b_len + 1);
    return a_len + b_len;
}

static int loader_temp_open(char *out, size_t size, const char *path, size_t len, const char *suffix, mode_t mode) {
    char tag[40];
    size_t n = loader_join(tag, sizeof(tag), suffix, strlen(suffix), ".");
    if (!n) return -1;
    char digits[24];
    int d = 0;
    for (long v = syscall(SYS_gettid); d == 0 || v > 0; v /= 10) digits[d++] = (char)('0' + v % 10);
    if (n + (size_t)d + 1 > sizeof(tag)) return -1;
    for (int i = 0; i < d; i++) tag[n + (size_t)i] = digits[d - 1 - i];
    tag[n + (size_t)d] = 0;
    size_t base = loader_join(out, size, path, len, tag);
    if (!base || base + 4 > size) return -1;
    for (int attempt = 0; attempt < 16; attempt++) {
        if (attempt) {
            out[base] = '.';
            out[base + 1] = (char)('a' + attempt);
            out[base + 2] = 0;
        }
        int fd = (int)syscall(SYS_openat, AT_FDCWD, out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
        if (fd >= 0 || errno != EEXIST) return fd;
    }
    return -1;
}

static void loader_sig_of(const struct stat *st, struct loader_sig *sig) {
    sig->dev = (uint64_t)st->st_dev;
    sig->ino = (uint64_t)st->st_ino;
    sig->size = (uint64_t)st->st_size;
    sig->mtime_s = (uint64_t)st->st_mtim.tv_sec;
    sig->mtime_ns = (uint64_t)st->st_mtim.tv_nsec;
}

static int loader_sig_listed(const struct loader_sig *sig, const struct loader_sig *list, int count) {
    for (int i = 0; i < count; i++)
        if (memcmp(sig, &list[i], sizeof(*sig)) == 0) return 1;
    return 0;
}

static int loader_current(struct loader_sig *sigs, char paths[][PATH_MAX]) {
    int count = 0;
    for (int i = 0; i < LOADER_PATCH_FILES; i++) {
        char path[PATH_MAX];
        if (!loader_join(path, sizeof(path), g_ddnatv_root, g_ddnatv_root_len, g_loader_paths[i])) continue;
        struct stat st;
        if (syscall(SYS_newfstatat, AT_FDCWD, path, &st, 0) != 0 || !S_ISREG(st.st_mode)) continue;
        struct loader_sig sig;
        loader_sig_of(&st, &sig);
        int seen = 0;
        for (int j = 0; j < count; j++)
            if (sigs[j].dev == sig.dev && sigs[j].ino == sig.ino) seen = 1;
        if (seen) continue;
        sigs[count] = sig;
        if (paths) memcpy(paths[count], path, strlen(path) + 1);
        count++;
    }
    return count;
}

static int loader_read_stamp(struct loader_sig *list) {
    char path[PATH_MAX];
    if (!loader_join(path, sizeof(path), g_ddnatv_root, g_ddnatv_root_len, g_loader_stamp)) return 0;
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    long got = syscall(SYS_read, fd, list, sizeof(struct loader_sig) * LOADER_PATCH_FILES);
    syscall(SYS_close, fd);
    return got > 0 ? (int)(got / (long)sizeof(struct loader_sig)) : 0;
}

static int loader_write_all(int fd, const unsigned char *data, size_t size) {
    while (size > 0) {
        long n = syscall(SYS_write, fd, data, size);
        if (n <= 0) return 0;
        data += n;
        size -= (size_t)n;
    }
    return 1;
}

static void loader_write_stamp(const struct loader_sig *list, int count) {
    char path[PATH_MAX], temp[PATH_MAX];
    size_t len = loader_join(path, sizeof(path), g_ddnatv_root, g_ddnatv_root_len, g_loader_stamp);
    if (!len) return;
    int fd = loader_temp_open(temp, sizeof(temp), path, len, ".new", 0644);
    if (fd < 0) return;
    int written = loader_write_all(fd, (const unsigned char *)list, sizeof(struct loader_sig) * (size_t)count);
    syscall(SYS_close, fd);
    if (!written || syscall(SYS_renameat, AT_FDCWD, temp, AT_FDCWD, path) != 0) syscall(SYS_unlinkat, AT_FDCWD, temp, 0);
}

static int loader_holds(const char *path, const struct loader_sig *sig) {
    struct stat st;
    struct loader_sig now;
    if (syscall(SYS_newfstatat, AT_FDCWD, path, &st, AT_SYMLINK_NOFOLLOW) != 0) return 0;
    loader_sig_of(&st, &now);
    return memcmp(&now, sig, sizeof(now)) == 0;
}

static int loader_install(const char *temp, const char *target, const struct loader_sig *expected, const struct loader_sig *made) {
    if (syscall(SYS_renameat2, AT_FDCWD, temp, AT_FDCWD, target, RENAME_EXCHANGE) == 0) {
        if (loader_holds(temp, expected)) {
            syscall(SYS_unlinkat, AT_FDCWD, temp, 0);
            return 1;
        }
        if (syscall(SYS_renameat2, AT_FDCWD, temp, AT_FDCWD, target, RENAME_EXCHANGE) == 0) {
            if (loader_holds(temp, made)) syscall(SYS_unlinkat, AT_FDCWD, temp, 0);
        } else if (errno == ENOENT) {
            syscall(SYS_renameat2, AT_FDCWD, temp, AT_FDCWD, target, RENAME_NOREPLACE);
        }
        return 0;
    }
    int ok = 0;
    if (errno == EINVAL || errno == ENOSYS) {
        ok = loader_holds(target, expected) && syscall(SYS_renameat, AT_FDCWD, temp, AT_FDCWD, target) == 0;
    }
    if (!ok) syscall(SYS_unlinkat, AT_FDCWD, temp, 0);
    return ok;
}

static int loader_repatch_file(const char *path, const struct loader_sig *expected, struct loader_sig *result) {
    int fd = (int)syscall(SYS_openat, AT_FDCWD, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char link[64], target[PATH_MAX];
    static const char fd_dir[] = "/proc/self/fd/";
    memcpy(link, fd_dir, sizeof(fd_dir) - 1);
    char digits[16];
    int n = 0;
    for (int v = fd; n == 0 || v > 0; v /= 10) digits[n++] = (char)('0' + v % 10);
    for (int i = 0; i < n; i++) link[sizeof(fd_dir) - 1 + i] = digits[n - 1 - i];
    link[sizeof(fd_dir) - 1 + n] = 0;
    long target_len = syscall(SYS_readlinkat, AT_FDCWD, link, target, sizeof(target) - 32);
    struct stat st;
    if (target_len <= 0 || syscall(SYS_fstat, fd, &st) != 0) {
        syscall(SYS_close, fd);
        return 0;
    }
    target[target_len] = 0;
    struct loader_sig opened;
    loader_sig_of(&st, &opened);
    if (memcmp(&opened, expected, sizeof(opened)) != 0) {
        syscall(SYS_close, fd);
        return 0;
    }
    size_t size = (size_t)st.st_size;
    void *map = (void *)syscall(SYS_mmap, NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    syscall(SYS_close, fd);
    if (map == MAP_FAILED) return 0;
    int patched = loader_patch_image((unsigned char *)map, size);
    int ok = 0;
    if (patched == 0) {
        *result = *expected;
        ok = 1;
    } else {
        char temp[PATH_MAX];
        int out = loader_temp_open(temp, sizeof(temp), target, (size_t)target_len, ".ddpatch", st.st_mode & 07777);
        if (out >= 0) {
            int written = loader_write_all(out, (const unsigned char *)map, size);
            struct stat made;
            written = written && syscall(SYS_fchmod, out, st.st_mode & 07777) == 0 && syscall(SYS_fstat, out, &made) == 0;
            syscall(SYS_close, out);
            if (!written) {
                syscall(SYS_unlinkat, AT_FDCWD, temp, 0);
            } else {
                struct loader_sig made_sig;
                loader_sig_of(&made, &made_sig);
                if (loader_install(temp, target, expected, &made_sig)) {
                    *result = made_sig;
                    ok = 1;
                }
            }
        }
    }
    syscall(SYS_munmap, map, size);
    return ok;
}

static void ddnatv_repatch_loader(void) {
    int saved_errno = errno;
    init_ddnatv_hook();
    if (g_ddnatv_root_len == 0) {
        errno = saved_errno;
        return;
    }
    struct loader_sig current[LOADER_PATCH_FILES];
    char paths[LOADER_PATCH_FILES][PATH_MAX];
    int count = loader_current(current, paths);
    if (count == g_loader_known_count && memcmp(current, g_loader_known, sizeof(struct loader_sig) * (size_t)count) == 0) {
        errno = saved_errno;
        return;
    }
    struct loader_sig stamp[LOADER_PATCH_FILES];
    int stamped = loader_read_stamp(stamp);
    int ok = 1, changed = 0;
    for (int i = 0; i < count; i++) {
        if (loader_sig_listed(&current[i], stamp, stamped)) continue;
        changed = 1;
        struct loader_sig made;
        if (loader_repatch_file(paths[i], &current[i], &made)) current[i] = made;
        else ok = 0;
    }
    if (!ok) {
        errno = saved_errno;
        return;
    }
    if (changed && count > 0) loader_write_stamp(current, count);
    g_loader_known_count = count;
    if (count > 0) memcpy(g_loader_known, current, sizeof(struct loader_sig) * (size_t)count);
    errno = saved_errno;
}

#else

static void ddnatv_repatch_loader(void) {
}

#endif
#endif
