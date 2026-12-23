// Part of libddnatv-hook.so, included by ddnatv-hook.c (one translation unit, so the
// parts share their static functions and are built with the same command as before).
//
// Name resolution: read the guest configuration, and hand ordinary host lookups to Android
// over the guest’s private name-service socket.

// ---- DNS packets and servers -------------------------------------------------------------
// Pure functions (no syscalls apart from if_nametoindex), so tests/native can check them directly.

#define DDNATV_DNS_MAX_SERVERS 8

typedef struct {
    struct sockaddr_storage addr;
    socklen_t len;
} ddnatv_dns_server_t;

// Fills `server` with the DNS server `text` (an IPv4 or IPv6 address, IPv6 optionally with a
// "%interface" scope) on port 53. Returns 0 for loopback and unspecified addresses (nothing answers
// there on Android), for a link-local IPv6 address without a scope, and for anything invalid.
static int dns_server_from_string(const char *text, ddnatv_dns_server_t *server) {
    memset(server, 0, sizeof(*server));
    if (!text) return 0;
    struct in_addr a4;
    if (inet_pton(AF_INET, text, &a4) == 1) {
        if ((ntohl(a4.s_addr) >> 24) == 127 || a4.s_addr == 0) return 0;
        struct sockaddr_in *sin = (struct sockaddr_in *)&server->addr;
        sin->sin_family = AF_INET;
        sin->sin_port = htons(53);
        sin->sin_addr = a4;
        server->len = sizeof(*sin);
        return 1;
    }
    char host[INET6_ADDRSTRLEN + IF_NAMESIZE + 2];
    if (strlen(text) >= sizeof(host)) return 0;
    strcpy(host, text);
    unsigned int scope = 0;
    char *pct = strchr(host, '%');
    if (pct) {
        *pct++ = '\0';
        if (*pct >= '0' && *pct <= '9') {
            scope = (unsigned int)strtoul(pct, NULL, 10);
        } else {
            scope = if_nametoindex(pct);
        }
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) != 1) return 0;
    if (IN6_IS_ADDR_LOOPBACK(&a6) || IN6_IS_ADDR_UNSPECIFIED(&a6)) return 0;
    if (IN6_IS_ADDR_V4MAPPED(&a6) && (a6.s6_addr[12] == 127 || (a6.s6_addr[12] | a6.s6_addr[13] | a6.s6_addr[14] | a6.s6_addr[15]) == 0)) return 0;
    if (IN6_IS_ADDR_LINKLOCAL(&a6) && scope == 0) return 0;
    struct sockaddr_in6 *sin6 = (struct sockaddr_in6 *)&server->addr;
    sin6->sin6_family = AF_INET6;
    sin6->sin6_port = htons(53);
    sin6->sin6_addr = a6;
    sin6->sin6_scope_id = scope;
    server->len = sizeof(*sin6);
    return 1;
}

// The "nameserver" lines of a resolv.conf, in order: up to `max` usable servers, IPv4 and IPv6.
static int parse_nameservers(const char *text, ddnatv_dns_server_t *out, int max) {
    int count = 0;
    const char *line = text;
    while (line && *line && count < max) {
        const char *next = strchr(line, '\n');
        size_t len = next ? (size_t)(next - line) : strlen(line);
        char buf[256];
        if (len >= sizeof(buf)) len = sizeof(buf) - 1;
        memcpy(buf, line, len);
        buf[len] = '\0';
        char *p = buf;
        while (*p == ' ' || *p == '\t') p++;
        if (strncmp(p, "nameserver", 10) == 0 && (p[10] == ' ' || p[10] == '\t')) {
            p += 10;
            while (*p == ' ' || *p == '\t') p++;
            char *end = p;
            while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '#' && *end != ';') end++;
            *end = '\0';
            if (dns_server_from_string(p, &out[count])) count++;
        }
        line = next ? next + 1 : NULL;
    }
    return count;
}

#define DDNATV_HOSTS_MAX_ADDRS 32

typedef struct {
    int family;
    unsigned char bytes[16];
} ddnatv_host_addr_t;

enum {
    DDNATV_HOSTS_SRC_NONE = 0,
    DDNATV_HOSTS_SRC_FILES = 1,
    DDNATV_HOSTS_SRC_DNS = 2,
};

enum {
    DDNATV_NSS_ST_SUCCESS = 0,
    DDNATV_NSS_ST_NOTFOUND = 1,
    DDNATV_NSS_ST_UNAVAIL = 2,
    DDNATV_NSS_ST_TRYAGAIN = 3,
};

enum {
    DDNATV_NSS_ACT_CONTINUE = 0,
    DDNATV_NSS_ACT_RETURN = 1,
};

#define DDNATV_HOSTS_NSS_MAX 16

typedef struct {
    unsigned char order[DDNATV_HOSTS_NSS_MAX];
    unsigned char action[DDNATV_HOSTS_NSS_MAX][4];
    int count;
} ddnatv_hosts_nss_t;

static void ddnatv_nss_init_actions(unsigned char actions[4]) {
    actions[DDNATV_NSS_ST_SUCCESS] = DDNATV_NSS_ACT_RETURN;
    actions[DDNATV_NSS_ST_NOTFOUND] = DDNATV_NSS_ACT_CONTINUE;
    actions[DDNATV_NSS_ST_UNAVAIL] = DDNATV_NSS_ACT_CONTINUE;
    actions[DDNATV_NSS_ST_TRYAGAIN] = DDNATV_NSS_ACT_CONTINUE;
}

static int ddnatv_ascii_ieq_n(const char *a, size_t alen, const char *b, size_t blen) {
    if (alen != blen) return 0;
    for (size_t i = 0; i < alen; i++) {
        unsigned char ca = (unsigned char)a[i];
        unsigned char cb = (unsigned char)b[i];
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return 0;
    }
    return 1;
}

static size_t ddnatv_trim_trailing_dot(const char *s, size_t len) {
    if (len > 1 && s[len - 1] == '.') return len - 1;
    return len;
}

static void parse_hosts_line(const char *line, const char *wanted, int family_filter,
                             ddnatv_host_addr_t *out, int *count, int max,
                             char *canon_out, size_t canon_cap) {
    if (!line || !wanted || !out || !count || *count >= max) return;
    size_t wlen = ddnatv_trim_trailing_dot(wanted, strlen(wanted));
    if (wlen == 0 || (wlen == 1 && wanted[0] == '.')) return;

    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (!*p || *p == '\n' || *p == '\r' || *p == '#') return;

    const char *ip_start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '#') p++;
    size_t ip_len = (size_t)(p - ip_start);
    if (ip_len == 0 || ip_len >= INET6_ADDRSTRLEN) return;

    char ip_buf[INET6_ADDRSTRLEN];
    memcpy(ip_buf, ip_start, ip_len);
    ip_buf[ip_len] = '\0';

    ddnatv_host_addr_t addr;
    memset(&addr, 0, sizeof(addr));
    if (inet_pton(AF_INET, ip_buf, addr.bytes) == 1) {
        addr.family = AF_INET;
    } else if (inet_pton(AF_INET6, ip_buf, addr.bytes) == 1) {
        addr.family = AF_INET6;
    } else {
        return;
    }
    if (family_filter != AF_UNSPEC && family_filter != addr.family) return;

    const char *canon_start = NULL;
    size_t canon_len = 0;
    int matched = 0;
    while (*p && *p != '\r' && *p != '\n' && *p != '#') {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\r' || *p == '\n' || *p == '#') break;
        const char *tok_start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '#') p++;
        size_t tok_len = (size_t)(p - tok_start);
        if (!canon_start) {
            canon_start = tok_start;
            canon_len = tok_len;
        }
        size_t cmp_len = ddnatv_trim_trailing_dot(tok_start, tok_len);
        if (ddnatv_ascii_ieq_n(tok_start, cmp_len, wanted, wlen)) {
            matched = 1;
            break;
        }
    }
    if (!matched) return;

    size_t width = addr.family == AF_INET ? 4 : 16;
    for (int i = 0; i < *count; i++) {
        if (out[i].family == addr.family && memcmp(out[i].bytes, addr.bytes, width) == 0) return;
    }
    out[(*count)++] = addr;
    if (canon_out && canon_cap > 0 && canon_out[0] == '\0' && canon_start && canon_len > 0) {
        size_t n = canon_len < canon_cap - 1 ? canon_len : canon_cap - 1;
        memcpy(canon_out, canon_start, n);
        canon_out[n] = '\0';
    }
}

static int parse_hosts_nss_actions(const char *start, const char *end, unsigned char actions[4]) {
    const char *p = start;
    int any = 0;
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end) break;
        int negated = 0;
        if (*p == '!') {
            negated = 1;
            p++;
            while (p < end && (*p == ' ' || *p == '\t')) p++;
        }
        const char *st_start = p;
        while (p < end && *p != '=' && *p != ' ' && *p != '\t') p++;
        size_t st_len = (size_t)(p - st_start);
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p >= end || *p != '=') return 0;
        p++;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        const char *act_start = p;
        while (p < end && *p != ' ' && *p != '\t') p++;
        size_t act_len = (size_t)(p - act_start);

        int st = -1;
        if (ddnatv_ascii_ieq_n(st_start, st_len, "success", 7)) st = DDNATV_NSS_ST_SUCCESS;
        else if (ddnatv_ascii_ieq_n(st_start, st_len, "notfound", 8)) st = DDNATV_NSS_ST_NOTFOUND;
        else if (ddnatv_ascii_ieq_n(st_start, st_len, "unavail", 7)) st = DDNATV_NSS_ST_UNAVAIL;
        else if (ddnatv_ascii_ieq_n(st_start, st_len, "tryagain", 8)) st = DDNATV_NSS_ST_TRYAGAIN;
        else return 0;

        int act = -1;
        if (ddnatv_ascii_ieq_n(act_start, act_len, "return", 6)) act = DDNATV_NSS_ACT_RETURN;
        else if (ddnatv_ascii_ieq_n(act_start, act_len, "continue", 8)) act = DDNATV_NSS_ACT_CONTINUE;
        else if (ddnatv_ascii_ieq_n(act_start, act_len, "merge", 5)) act = DDNATV_NSS_ACT_CONTINUE;
        else return 0;

        if (actions) {
            if (negated) {
                for (int i = 0; i < 4; i++) {
                    if (i != st) actions[i] = (unsigned char)act;
                }
            } else {
                actions[st] = (unsigned char)act;
            }
        }
        any = 1;
    }
    return any;
}

static int ddnatv_nss_flush_pending(ddnatv_hosts_nss_t *out, int *pending_src,
                                    const unsigned char pending_actions[4]) {
    if (*pending_src == DDNATV_HOSTS_SRC_NONE) return 1;
    if (out->count > 0 && out->order[out->count - 1] == (unsigned char)*pending_src) {
        unsigned char *prev = out->action[out->count - 1];
        for (int i = 0; i < 4; i++) {
            if (pending_actions[i] == DDNATV_NSS_ACT_RETURN) {
                prev[i] = DDNATV_NSS_ACT_RETURN;
            }
        }
        *pending_src = DDNATV_HOSTS_SRC_NONE;
        return 1;
    }
    if (out->count >= DDNATV_HOSTS_NSS_MAX) return 0;
    int idx = out->count++;
    out->order[idx] = (unsigned char)*pending_src;
    memcpy(out->action[idx], pending_actions, 4);
    *pending_src = DDNATV_HOSTS_SRC_NONE;
    return 1;
}

static int parse_hosts_nss_spec(const char *spec, ddnatv_hosts_nss_t *out) {
    if (!spec || !out) return 0;
    ddnatv_hosts_nss_t tmp;
    memset(&tmp, 0, sizeof(tmp));
    int pending_src = DDNATV_HOSTS_SRC_NONE;
    unsigned char pending_actions[4];
    ddnatv_nss_init_actions(pending_actions);
    int seen_service = 0;
    const char *p = spec;
    while (*p && *p != '\r' && *p != '\n' && *p != '#') {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p || *p == '\r' || *p == '\n' || *p == '#') break;
        if (*p == '[') {
            if (!seen_service) return 0;
            p++;
            const char *act_start = p;
            while (*p && *p != ']' && *p != '\r' && *p != '\n' && *p != '#') p++;
            if (*p != ']') return 0;
            const char *act_end = p;
            p++;
            unsigned char *target = pending_src != DDNATV_HOSTS_SRC_NONE ? pending_actions : NULL;
            if (!parse_hosts_nss_actions(act_start, act_end, target)) return 0;
            continue;
        }
        if (*p == ']') return 0;
        const char *start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '[' && *p != ']' && *p != '\r' && *p != '\n' && *p != '#') p++;
        size_t len = (size_t)(p - start);
        if (!ddnatv_nss_flush_pending(&tmp, &pending_src, pending_actions)) return 0;
        seen_service = 1;
        int src = DDNATV_HOSTS_SRC_NONE;
        if (ddnatv_ascii_ieq_n(start, len, "files", 5)) {
            src = DDNATV_HOSTS_SRC_FILES;
        } else if (ddnatv_ascii_ieq_n(start, len, "dns", 3) ||
                   ddnatv_ascii_ieq_n(start, len, "droiddeck_android", 17) ||
                   ddnatv_ascii_ieq_n(start, len, "droiddeck_proot", 15)) {
            src = DDNATV_HOSTS_SRC_DNS;
        }
        if (src != DDNATV_HOSTS_SRC_NONE) {
            pending_src = src;
            ddnatv_nss_init_actions(pending_actions);
        }
    }
    if (!ddnatv_nss_flush_pending(&tmp, &pending_src, pending_actions)) return 0;
    *out = tmp;
    return 1;
}

static int parse_nsswitch_hosts(const char *text, ddnatv_hosts_nss_t *out) {
    if (!text) return 0;
    const char *line = text;
    while (line && *line) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p && *p != '#' && *p != '\r' && *p != '\n') {
            const char *key_start = p;
            while (*p && *p != ':' && *p != ' ' && *p != '\t' && *p != '#' && *p != '\r' && *p != '\n') p++;
            size_t key_len = (size_t)(p - key_start);
            while (*p == ' ' || *p == '\t') p++;
            if (*p == ':' && ddnatv_ascii_ieq_n(key_start, key_len, "hosts", 5)) {
                return parse_hosts_nss_spec(p + 1, out);
            }
        }
        const char *nl = strchr(line, '\n');
        line = nl ? nl + 1 : NULL;
    }
    return 0;
}

// ---- Sockets bound to a port the program chose ----------------------------------------------
// Which descriptors are TCP/UDP sockets that bind() gave a port the program asked for (not 0,
// where the kernel picks one). listen() reports only those to the app, which connects to a
// reported port to see whether it serves web pages (sockets.c). Descriptors past the bitmap
// are taken as not chosen: they are not reported.
#define DDNATV_CHOSEN_PORT_FDS 65536
static unsigned char g_chosen_port_fds[DDNATV_CHOSEN_PORT_FDS / 8];

static void set_chosen_port_fd(int fd, int chosen) {
    if (fd < 0 || fd >= DDNATV_CHOSEN_PORT_FDS) return;
    unsigned char bit = (unsigned char)(1u << (fd & 7));
    // Written only when it changes: a page of the bitmap is copied for a forked child only then
    if (chosen) {
        if (!(__atomic_load_n(&g_chosen_port_fds[fd >> 3], __ATOMIC_RELAXED) & bit))
            __atomic_fetch_or(&g_chosen_port_fds[fd >> 3], bit, __ATOMIC_RELAXED);
    } else if (__atomic_load_n(&g_chosen_port_fds[fd >> 3], __ATOMIC_RELAXED) & bit) {
        __atomic_fetch_and(&g_chosen_port_fds[fd >> 3], (unsigned char)~bit, __ATOMIC_RELAXED);
    }
}

static int is_chosen_port_fd(int fd) {
    if (fd < 0 || fd >= DDNATV_CHOSEN_PORT_FDS) return 0;
    return (__atomic_load_n(&g_chosen_port_fds[fd >> 3], __ATOMIC_RELAXED) >> (fd & 7)) & 1;
}

#ifndef DDNATV_HOST_TEST

// DNS resolution hooking and localhost DNS redirect
#define DNS_REDIRECT_MAX 256
typedef union {
    struct sockaddr sa;
    struct sockaddr_in in;
    struct sockaddr_in6 in6;
} dns_endpoint_t;
static struct {
    ino_t socket;
    dns_endpoint_t orig, target;
    uint64_t used;
} g_dns_redirects[DNS_REDIRECT_MAX];
static int g_dns_redirect_count = 0;
static uint64_t g_dns_redirect_clock = 0;
static pthread_mutex_t g_dns_mutex = PTHREAD_MUTEX_INITIALIZER;

static void dns_fork_hold(void) { pthread_mutex_lock(&g_dns_mutex); }
static void dns_unlock(void) { pthread_mutex_unlock(&g_dns_mutex); }
__attribute__((constructor(101))) static void dns_register_fork(void) { pthread_atfork(dns_fork_hold, dns_unlock, dns_unlock); }

static void dns_lock(void) { pthread_mutex_lock(&g_dns_mutex); }

static socklen_t endpoint_length(sa_family_t family) {
    return family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
}

static int same_endpoint(const dns_endpoint_t *a, const dns_endpoint_t *b) {
    if (a->sa.sa_family != b->sa.sa_family) return 0;
    if (a->sa.sa_family == AF_INET) {
        return a->in.sin_port == b->in.sin_port && a->in.sin_addr.s_addr == b->in.sin_addr.s_addr;
    }
    return a->in6.sin6_port == b->in6.sin6_port && IN6_ARE_ADDR_EQUAL(&a->in6.sin6_addr, &b->in6.sin6_addr);
}

static ino_t socket_identity(int fd) {
    struct stat st;
    return syscall(SYS_fstat, fd, &st) == 0 && S_ISSOCK(st.st_mode) ? st.st_ino : 0;
}

static int find_dns_redirect(ino_t socket, const dns_endpoint_t *target) {
    for (int i = 0; i < g_dns_redirect_count; i++) {
        if (g_dns_redirects[i].socket == socket && same_endpoint(&g_dns_redirects[i].target, target)) return i;
    }
    return -1;
}

static void record_dns_redirect(int fd, const struct sockaddr *orig, const struct sockaddr_storage *target) {
    ino_t socket = socket_identity(fd);
    if (!socket) return;
    dns_endpoint_t to;
    memcpy(&to, target, sizeof(to));
    dns_lock();
    int slot = find_dns_redirect(socket, &to);
    if (slot < 0 && g_dns_redirect_count < DNS_REDIRECT_MAX) {
        slot = g_dns_redirect_count;
        __atomic_store_n(&g_dns_redirect_count, slot + 1, __ATOMIC_RELEASE);
    } else if (slot < 0) {
        slot = 0;
        for (int i = 1; i < DNS_REDIRECT_MAX; i++) {
            if (g_dns_redirects[i].used < g_dns_redirects[slot].used) slot = i;
        }
    }
    g_dns_redirects[slot].socket = socket;
    memcpy(&g_dns_redirects[slot].orig, orig, endpoint_length(orig->sa_family));
    g_dns_redirects[slot].target = to;
    g_dns_redirects[slot].used = ++g_dns_redirect_clock;
    dns_unlock();
}

int close(int fd) {
    static int (*orig_close)(int) = NULL;
    if (!orig_close) orig_close = (int (*)(int))dlsym(RTLD_NEXT, "close");
    uint64_t ticket = kept_close_begin();
    // The ARM translator's memory file (privileged.c): left open, as if it were closed
    if (kept_any() > 0 && is_kept_fd(fd)) {
        kept_close_end(ticket);
        return 0;
    }
    set_chosen_port_fd(fd, 0);
    forget_proc_root_fd(fd);
    int r = orig_close ? orig_close(fd) : -1;
    int saved = errno;
    kept_close_end(ticket);
    errno = saved;
    return r;
}

int dup2(int oldfd, int newfd) {
    static int (*orig_dup2)(int, int) = NULL;
    if (!orig_dup2) orig_dup2 = (int (*)(int, int))dlsym(RTLD_NEXT, "dup2");
    int pidfd_from = -1, locked = 0;
    if (oldfd != newfd) {
        // the bookkeeping's own locks before the pidfd's: its holder waits on nothing else
        set_chosen_port_fd(newfd, is_chosen_port_fd(oldfd));
        locked = ddh_parent_pidfd_lock(newfd);
        pidfd_from = ddh_parent_pidfd_moves(newfd);
    }
    int ret = orig_dup2 ? orig_dup2(oldfd, newfd) : -1;
    ddh_parent_pidfd_settle(pidfd_from, ret >= 0);
    int saved = errno;
    ddh_parent_pidfd_unlock(locked);
    errno = saved;
    if (ret >= 0) copy_proc_root_fd(oldfd, ret);
    return ret;
}

int dup3(int oldfd, int newfd, int flags) {
    static int (*orig_dup3)(int, int, int) = NULL;
    if (!orig_dup3) orig_dup3 = (int (*)(int, int, int))dlsym(RTLD_NEXT, "dup3");
    int pidfd_from = -1, locked = 0;
    if (oldfd != newfd) {
        // the bookkeeping's own locks before the pidfd's: its holder waits on nothing else
        set_chosen_port_fd(newfd, is_chosen_port_fd(oldfd));
        locked = ddh_parent_pidfd_lock(newfd);
        pidfd_from = ddh_parent_pidfd_moves(newfd);
    }
    int ret = orig_dup3 ? orig_dup3(oldfd, newfd, flags) : -1;
    ddh_parent_pidfd_settle(pidfd_from, ret >= 0);
    int saved = errno;
    ddh_parent_pidfd_unlock(locked);
    errno = saved;
    if (ret >= 0) copy_proc_root_fd(oldfd, ret);
    return ret;
}

// A DNS query to 127.0.0.0/8 or ::1 (or ::ffff:127.x), where nothing listens on Android.
static inline int is_loopback_dns(const struct sockaddr *addr, socklen_t addrlen) {
    if (!addr || addrlen < sizeof(sa_family_t)) return 0;
    if (addr->sa_family == AF_INET && addrlen >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *sin = (const struct sockaddr_in *)addr;
        return (sin->sin_port == htons(53) && ((ntohl(sin->sin_addr.s_addr) >> 24) == 127));
    }
    if (addr->sa_family == AF_INET6 && addrlen >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)addr;
        if (sin6->sin6_port != htons(53)) return 0;
        return IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) ||
               (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr) && sin6->sin6_addr.s6_addr[12] == 127);
    }
    return 0;
}

static in_port_t read_local_dns_port(void) {
    char path[PATH_MAX], text[16];
    snprintf(path, sizeof(path), "%s/run/nscd/dns-port", g_ddnatv_root);
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    ssize_t n = read(fd, text, sizeof(text) - 1);
    close(fd);
    text[n > 0 ? n : 0] = '\0';
    long port = strtol(text, NULL, 10);
    return port > 0 && port < 65536 ? htons((uint16_t)port) : 0;
}

// The DNS servers in the rootfs resolv.conf (which the app writes from Android's network settings),
// read again at most every 5 seconds once it has named one.
static int get_dns_servers(ddnatv_dns_server_t *out, int max, in_port_t *local) {
    static ddnatv_dns_server_t cached[DDNATV_DNS_MAX_SERVERS];
    static int cached_count = 0;
    static in_port_t cached_local = 0;
    static time_t last_check = 0;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    dns_lock();
    if (cached_count && ts.tv_sec - last_check < 5) {
        int count = cached_count < max ? cached_count : max;
        memcpy(out, cached, (size_t)count * sizeof(cached[0]));
        if (local) *local = cached_local;
        dns_unlock();
        return count;
    }
    dns_unlock();

    init_ddnatv_hook();
    ddnatv_dns_server_t found[DDNATV_DNS_MAX_SERVERS];
    memset(found, 0, sizeof(found));
    char path[PATH_MAX];
    snprintf(path, sizeof(path), "%s/etc/resolv.conf", g_ddnatv_root[0] ? g_ddnatv_root : "");
    char text[4096];
    ssize_t n = -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        n = read(fd, text, sizeof(text) - 1);
        close(fd);
    }
    text[n > 0 ? n : 0] = '\0';
    int count = parse_nameservers(text, found, DDNATV_DNS_MAX_SERVERS);
    in_port_t found_local = count == 0 ? read_local_dns_port() : 0;
    if (found_local) {
        struct sockaddr_in *sin = (struct sockaddr_in *)&found[0].addr;
        sin->sin_family = AF_INET;
        sin->sin_port = found_local;
        sin->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        found[0].len = sizeof(*sin);
        count = 1;
    }
    dns_lock();
    memcpy(cached, found, sizeof(cached));
    cached_count = count;
    cached_local = found_local;
    last_check = ts.tv_sec;
    dns_unlock();
    if (count > max) count = max;
    memcpy(out, found, (size_t)count * sizeof(found[0]));
    if (local) *local = found_local;
    return count;
}

// Keep queries local when there is no address from the guest's configuration. Never
// forward to an external resolver by guessing an IP.
static socklen_t dns_redirect_target(const struct sockaddr *orig, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    ddnatv_dns_server_t servers[DDNATV_DNS_MAX_SERVERS];
    in_port_t local = 0;
    int n = get_dns_servers(servers, DDNATV_DNS_MAX_SERVERS, &local);
    socklen_t len = endpoint_length(orig->sa_family);
    memcpy(out, orig, len);
    for (int i = 0; i < n; i++) {
        if (servers[i].addr.ss_family == orig->sa_family) {
            memcpy(out, &servers[i].addr, servers[i].len);
            return servers[i].len;
        }
    }
    if (local && orig->sa_family == AF_INET6) {
        ((struct sockaddr_in6 *)out)->sin6_port = local;
        ((struct sockaddr_in6 *)out)->sin6_addr = in6addr_loopback;
    }
    return len;
}

// Puts the loopback address that a DNS socket was redirected from back into the source address of a
// reply (`cap` is the size of the caller's buffer), so resolvers that check the sender accept it.
static void restore_dns_source(int fd, struct sockaddr *addr, socklen_t cap, socklen_t *len) {
    if (!addr || cap < sizeof(sa_family_t) || !__atomic_load_n(&g_dns_redirect_count, __ATOMIC_ACQUIRE)) return;
    if (addr->sa_family != AF_INET && addr->sa_family != AF_INET6) return;
    socklen_t size = endpoint_length(addr->sa_family);
    if (cap < size) return;
    dns_endpoint_t from;
    memcpy(&from, addr, size);
    int local = addr->sa_family == AF_INET ? ntohl(from.in.sin_addr.s_addr) >> 24 == 127
                                           : IN6_IS_ADDR_LOOPBACK(&from.in6.sin6_addr);
    if (!local && from.in.sin_port != htons(53)) return;
    ino_t socket = socket_identity(fd);
    if (!socket) return;
    dns_lock();
    int slot = find_dns_redirect(socket, &from);
    if (slot >= 0) {
        g_dns_redirects[slot].used = ++g_dns_redirect_clock;
        memcpy(addr, &g_dns_redirects[slot].orig, size);
        if (len) *len = size;
    }
    dns_unlock();
}

// The direct native runtime has no chroot: glibc's internal open/connect calls do not
// use the guest path wrappers. Ask the same local Android bridge as PRoot, in one request
// for both address families, with the actual socket path inside the selected rootfs.
#include <nss.h>
#include "../guest_dns.h"

static pthread_mutex_t g_hosts_nss_mutex = PTHREAD_MUTEX_INITIALIZER;
static int g_hosts_nss_overridden = 0;
static ddnatv_hosts_nss_t g_hosts_nss_override;

int __nss_configure_lookup(const char *dbname, const char *service_line) {
    static int (*orig)(const char *, const char *) = NULL;
    if (!orig) orig = (int (*)(const char *, const char *))dlsym(RTLD_NEXT, "__nss_configure_lookup");
    ddnatv_hosts_nss_t parsed;
    int is_hosts = dbname && strcmp(dbname, "hosts") == 0 && service_line;
    if (is_hosts && !parse_hosts_nss_spec(service_line, &parsed)) {
        errno = EINVAL;
        return -1;
    }
    int ret = orig ? orig(dbname, service_line) : -1;
    if (ret == 0 && is_hosts) {
        pthread_mutex_lock(&g_hosts_nss_mutex);
        g_hosts_nss_override = parsed;
        g_hosts_nss_overridden = 1;
        pthread_mutex_unlock(&g_hosts_nss_mutex);
    }
    return ret;
}

static ddnatv_hosts_nss_t get_hosts_nss(void) {
    pthread_mutex_lock(&g_hosts_nss_mutex);
    if (g_hosts_nss_overridden) {
        ddnatv_hosts_nss_t nss = g_hosts_nss_override;
        pthread_mutex_unlock(&g_hosts_nss_mutex);
        return nss;
    }
    pthread_mutex_unlock(&g_hosts_nss_mutex);

    ddnatv_hosts_nss_t nss;
    nss.order[0] = DDNATV_HOSTS_SRC_FILES;
    nss.order[1] = DDNATV_HOSTS_SRC_DNS;
    ddnatv_nss_init_actions(nss.action[0]);
    ddnatv_nss_init_actions(nss.action[1]);
    nss.count = 2;

    int saved = errno;
    char path_buf[PATH_MAX];
    const char *path = rewrite_path_follow("/etc/nsswitch.conf", path_buf, sizeof(path_buf));
    FILE *f = path ? fopen(path, "re") : NULL;
    if (f) {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, f) >= 0) {
            if (parse_nsswitch_hosts(line, &nss)) break;
        }
        free(line);
        fclose(f);
    }
    errno = saved;
    return nss;
}

static int lookup_guest_hosts(const char *name, int family_filter,
                              struct guest_dns_address *out, int max,
                              char *canon_out, size_t canon_cap) {
    if (canon_out && canon_cap > 0) canon_out[0] = '\0';
    if (!name || !out || max <= 0) return -1;

    int saved = errno;
    char path_buf[PATH_MAX];
    const char *path = rewrite_path_follow("/etc/hosts", path_buf, sizeof(path_buf));
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) {
        errno = saved;
        return -1;
    }

    ddnatv_host_addr_t found[DDNATV_HOSTS_MAX_ADDRS];
    int limit = max < DDNATV_HOSTS_MAX_ADDRS ? max : DDNATV_HOSTS_MAX_ADDRS;
    int count = 0;
    char *line = NULL;
    size_t cap = 0;
    while (count < limit && getline(&line, &cap, f) >= 0) {
        parse_hosts_line(line, name, family_filter, found, &count, limit, canon_out, canon_cap);
    }
    int read_err = ferror(f);
    free(line);
    fclose(f);
    errno = saved;
    if (count == 0 && read_err) return -1;

    for (int i = 0; i < count; i++) {
        out[i].family = found[i].family;
        memcpy(out[i].bytes, found[i].bytes, sizeof(out[i].bytes));
    }
    return count;
}

static int dns_lookup(const char *name, struct guest_dns_address *out, int *count) {
    // The actual socket path is already translated, so bypass the native connect hook.
    int (*real_connect)(int, const struct sockaddr *, socklen_t) = dlsym(RTLD_NEXT, "connect");
    return dd_guest_dns_lookup(g_ddnatv_root, name, out, count, real_connect);
}

typedef struct {
    int queried;
    int status;
    int count;
    struct guest_dns_address addresses[GUEST_DNS_MAX_ADDRS];
} ddnatv_dns_cache_t;

static void ddnatv_copy_str(char *dst, size_t cap, const char *src) {
    if (!dst || cap == 0) return;
    size_t n = src ? strnlen(src, cap - 1) : 0;
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
}

static int resolve_guest_host_pass(const ddnatv_hosts_nss_t *nss, const char *node, int family,
                                   ddnatv_dns_cache_t *dns_cache,
                                   struct guest_dns_address *addresses, int *count,
                                   char *canon, size_t canon_cap) {
    if (canon && canon_cap > 0) canon[0] = '\0';
    *count = 0;
    int last_st = DDNATV_NSS_ST_NOTFOUND;
    for (int step = 0; step < nss->count; step++) {
        *count = 0;
        if (canon && canon_cap > 0) canon[0] = '\0';
        int nss_st = DDNATV_NSS_ST_NOTFOUND;
        if (nss->order[step] == DDNATV_HOSTS_SRC_FILES) {
            struct guest_dns_address tmp[GUEST_DNS_MAX_ADDRS];
            char tmp_canon[256];
            int n = lookup_guest_hosts(node, family, tmp, GUEST_DNS_MAX_ADDRS, tmp_canon, sizeof(tmp_canon));
            if (n > 0) {
                memcpy(addresses, tmp, (size_t)n * sizeof(*addresses));
                *count = n;
                ddnatv_copy_str(canon, canon_cap, tmp_canon);
                nss_st = DDNATV_NSS_ST_SUCCESS;
            } else if (n < 0) {
                nss_st = DDNATV_NSS_ST_UNAVAIL;
            }
        } else if (nss->order[step] == DDNATV_HOSTS_SRC_DNS) {
            if (!dns_cache->queried) {
                dns_cache->queried = 1;
                dns_cache->count = 0;
                dns_cache->status = dns_lookup(node, dns_cache->addresses, &dns_cache->count);
            }
            if (dns_cache->status == DNS_HIT) {
                struct guest_dns_address tmp[GUEST_DNS_MAX_ADDRS];
                int matched = 0;
                for (int i = 0; i < dns_cache->count && matched < GUEST_DNS_MAX_ADDRS; i++) {
                    if (family == AF_UNSPEC || family == dns_cache->addresses[i].family) {
                        tmp[matched++] = dns_cache->addresses[i];
                    }
                }
                if (matched > 0) {
                    memcpy(addresses, tmp, (size_t)matched * sizeof(*addresses));
                    *count = matched;
                    nss_st = DDNATV_NSS_ST_SUCCESS;
                }
            } else if (dns_cache->status == DNS_RETRY) {
                nss_st = DDNATV_NSS_ST_TRYAGAIN;
            }
        }
        last_st = nss_st;
        if (nss->action[step][nss_st] == DDNATV_NSS_ACT_RETURN) break;
    }
    return last_st;
}

static int resolve_guest_host(const char *node, int family, int include_mapped4, int include_all,
                              struct guest_dns_address *addresses, int *count,
                              char *canon, size_t canon_cap) {
    if (canon && canon_cap > 0) canon[0] = '\0';
    *count = 0;
    ddnatv_hosts_nss_t nss = get_hosts_nss();
    ddnatv_dns_cache_t dns_cache = {0};

    if (!include_mapped4) {
        return resolve_guest_host_pass(&nss, node, family, &dns_cache, addresses, count, canon, canon_cap);
    }

    int st6 = resolve_guest_host_pass(&nss, node, AF_INET6, &dns_cache, addresses, count, canon, canon_cap);
    if (st6 == DDNATV_NSS_ST_SUCCESS && !include_all) return DDNATV_NSS_ST_SUCCESS;

    struct guest_dns_address v4_addrs[GUEST_DNS_MAX_ADDRS];
    char v4_canon[256];
    int v4_count = 0;
    int st4 = resolve_guest_host_pass(&nss, node, AF_INET, &dns_cache, v4_addrs, &v4_count, v4_canon, sizeof(v4_canon));
    if (st6 == DDNATV_NSS_ST_SUCCESS) {
        if (st4 == DDNATV_NSS_ST_SUCCESS) {
            for (int i = 0; i < v4_count && *count < GUEST_DNS_MAX_ADDRS; i++) {
                addresses[(*count)++] = v4_addrs[i];
            }
        }
        return DDNATV_NSS_ST_SUCCESS;
    }
    if (st4 == DDNATV_NSS_ST_SUCCESS) {
        memcpy(addresses, v4_addrs, (size_t)v4_count * sizeof(*addresses));
        *count = v4_count;
        ddnatv_copy_str(canon, canon_cap, v4_canon);
        return DDNATV_NSS_ST_SUCCESS;
    }
    if (st6 == DDNATV_NSS_ST_TRYAGAIN || st4 == DDNATV_NSS_ST_TRYAGAIN) return DDNATV_NSS_ST_TRYAGAIN;
    if (st6 == DDNATV_NSS_ST_UNAVAIL && st4 == DDNATV_NSS_ST_UNAVAIL) return DDNATV_NSS_ST_UNAVAIL;
    return DDNATV_NSS_ST_NOTFOUND;
}

// glibc reads /etc/services with an open() of its own, which the path hooks never see, so a service
// name was looked up where Android has no such file: getaddrinfo(host, "https") failed with
// EAI_SERVICE. The rootfs's file is read here when glibc finds nothing. 0, ENOENT or ERANGE.
static int ddnatv_lookup_service(const char *name, int port, const char *proto,
                                 struct servent *out, char *buf, size_t buflen) {
    char path_buf[PATH_MAX];
    const char *path = rewrite_path("/etc/services", path_buf, sizeof(path_buf));
    FILE *f = path ? fopen(path, "re") : NULL;
    if (!f) return ENOENT;
    char line[512];
    int result = ENOENT;
    while (result == ENOENT && fgets(line, sizeof(line), f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *save = NULL;
        char *svc = strtok_r(line, " \t\r\n", &save);
        char *pp = svc ? strtok_r(NULL, " \t\r\n", &save) : NULL;
        char *slash = pp ? strchr(pp, '/') : NULL;
        if (!slash) continue;
        *slash = '\0';
        const char *svc_proto = slash + 1;
        int svc_port = atoi(pp);
        if (proto && strcmp(proto, svc_proto) != 0) continue;
        char *aliases[16];
        int naliases = 0;
        int matched = name ? strcmp(svc, name) == 0 : svc_port == port;
        for (char *a = strtok_r(NULL, " \t\r\n", &save); a && naliases < 15; a = strtok_r(NULL, " \t\r\n", &save)) {
            aliases[naliases++] = a;
            if (name && strcmp(a, name) == 0) matched = 1;
        }
        if (!matched) continue;
        // buf holds the alias pointers, then the strings
        size_t need = sizeof(char *) * (size_t)(naliases + 1) + strlen(svc) + 1 + strlen(svc_proto) + 1;
        for (int i = 0; i < naliases; i++) need += strlen(aliases[i]) + 1;
        if (need > buflen) { result = ERANGE; break; }
        char **list = (char **)(void *)buf;
        char *p = buf + sizeof(char *) * (size_t)(naliases + 1);
        out->s_name = strcpy(p, svc); p += strlen(svc) + 1;
        out->s_proto = strcpy(p, svc_proto); p += strlen(svc_proto) + 1;
        for (int i = 0; i < naliases; i++) { list[i] = strcpy(p, aliases[i]); p += strlen(aliases[i]) + 1; }
        list[naliases] = NULL;
        out->s_aliases = list;
        out->s_port = (int)htons((uint16_t)svc_port);
        result = 0;
    }
    fclose(f);
    return result;
}

int getservbyname_r(const char *name, const char *proto, struct servent *result_buf, char *buf, size_t buflen,
                    struct servent **result) {
    static int (*orig)(const char *, const char *, struct servent *, char *, size_t, struct servent **) = NULL;
    if (!orig) orig = (int (*)(const char *, const char *, struct servent *, char *, size_t, struct servent **))dlsym(RTLD_NEXT, "getservbyname_r");
    int ret = orig ? orig(name, proto, result_buf, buf, buflen, result) : ENOENT;
    if (ret == 0 && result && *result) return 0;
    if (!name || !result_buf || !buf) return ret;
    int err = ddnatv_lookup_service(name, 0, proto, result_buf, buf, buflen);
    if (result) *result = err == 0 ? result_buf : NULL;
    return err == ERANGE ? ERANGE : 0;
}

int getservbyport_r(int port, const char *proto, struct servent *result_buf, char *buf, size_t buflen,
                    struct servent **result) {
    static int (*orig)(int, const char *, struct servent *, char *, size_t, struct servent **) = NULL;
    if (!orig) orig = (int (*)(int, const char *, struct servent *, char *, size_t, struct servent **))dlsym(RTLD_NEXT, "getservbyport_r");
    int ret = orig ? orig(port, proto, result_buf, buf, buflen, result) : ENOENT;
    if (ret == 0 && result && *result) return 0;
    if (!result_buf || !buf) return ret;
    int err = ddnatv_lookup_service(NULL, ntohs((uint16_t)port), proto, result_buf, buf, buflen);
    if (result) *result = err == 0 ? result_buf : NULL;
    return err == ERANGE ? ERANGE : 0;
}

struct servent *getservbyname(const char *name, const char *proto) {
    static __thread struct servent entry;
    static __thread char buf[1024];
    struct servent *found = NULL;
    return getservbyname_r(name, proto, &entry, buf, sizeof(buf), &found) == 0 ? found : NULL;
}

struct servent *getservbyport(int port, const char *proto) {
    static __thread struct servent entry;
    static __thread char buf[1024];
    struct servent *found = NULL;
    return getservbyport_r(port, proto, &entry, buf, sizeof(buf), &found) == 0 ? found : NULL;
}

typedef int (*gai_fn)(const char *, const char *, const struct addrinfo *, struct addrinfo **);

static void append_addrinfo(struct addrinfo ***tail, struct addrinfo *list) {
    **tail = list;
    while (**tail) *tail = &(**tail)->ai_next;
}

// Let glibc construct and own addrinfo for each numeric address. It handles socket types,
// protocol/flag errors, numeric service validation and IPv4-mapped IPv6 formatting.
static int numeric_addrinfo(gai_fn libc_gai, const char *node, const char *service,
                            const struct addrinfo *hints, struct addrinfo **res) {
    int rc = libc_gai(node, service, hints, res);
    if (rc != EAI_SERVICE || !service || (hints->ai_flags & AI_NUMERICSERV)) return rc;

    // Glibc may not see the guest's /etc/services. Look up named services there by protocol.
    struct addrinfo **tail = res;
    const int socktypes[] = {SOCK_STREAM, SOCK_DGRAM};
    const int protocols[] = {IPPROTO_TCP, IPPROTO_UDP};
    const char *names[] = {"tcp", "udp"};
    for (int i = 0; i < 2; i++) {
        if ((hints->ai_socktype && hints->ai_socktype != socktypes[i]) ||
            (hints->ai_protocol && hints->ai_protocol != protocols[i])) continue;
        struct servent se, *found = NULL;
        char se_buf[2048], port[6];
        if (getservbyname_r(service, names[i], &se, se_buf, sizeof(se_buf), &found) != 0 || !found) continue;
        snprintf(port, sizeof(port), "%u", (unsigned)ntohs((uint16_t)found->s_port));
        struct addrinfo per_type = *hints, *list = NULL;
        per_type.ai_socktype = socktypes[i];
        per_type.ai_protocol = protocols[i];
        int status = libc_gai(node, port, &per_type, &list);
        if (status == EAI_MEMORY) { freeaddrinfo(*res); *res = NULL; return status; }
        if (status == 0) append_addrinfo(&tail, list);
    }
    return *res ? 0 : rc;
}

static int getaddrinfo_with_nss(const char *node, const char *service,
                                const struct addrinfo *hints, struct addrinfo **res,
                                int *nss_status_out) {
    if (nss_status_out) *nss_status_out = DDNATV_NSS_ST_NOTFOUND;
    gai_fn libc_gai = (gai_fn)dlsym(RTLD_NEXT, "getaddrinfo");
    if (!libc_gai) return EAI_FAIL;
    struct addrinfo effective = {0};
    if (hints) effective = *hints;
    // Android SELinux can block glibc's netlink address-family detection.
    effective.ai_flags &= ~AI_ADDRCONFIG;
    init_ddnatv_hook();
    if (!g_ddnatv_root[0]) return libc_gai(node, service, &effective, res);
    if (!res) return EAI_FAIL;
    *res = NULL;

    int numeric_only = effective.ai_flags & AI_NUMERICHOST;
    effective.ai_flags |= AI_NUMERICHOST;
    int rc = numeric_addrinfo(libc_gai, node, service, &effective, res);
    if (rc == 0 || !node || numeric_only ||
        (rc != EAI_NONAME && rc != EAI_NODATA && rc != EAI_ADDRFAMILY && rc != EAI_SERVICE)) {
        if (rc == 0 && nss_status_out) *nss_status_out = DDNATV_NSS_ST_SUCCESS;
        return rc;
    }
    // Preserve literal family errors, including glibc's historical short IPv4 forms and
    // scoped IPv6 literals. A colon is not a valid DNS hostname character.
    struct in_addr literal4;
    if (strchr(node, ':') || inet_aton(node, &literal4)) return rc;

    if (service) {
        // Validate the service independently of DNS. An unavailable name-service socket
        // must not turn an invalid service into a transient hostname error.
        const char *loopback = effective.ai_family == AF_INET6 ? "::1" : "127.0.0.1";
        struct addrinfo *service_only = NULL;
        int service_status = numeric_addrinfo(libc_gai, loopback, service, &effective, &service_only);
        freeaddrinfo(service_only);
        if (service_status != 0) return service_status;
    }

    const int family = effective.ai_family;
    int include_mapped4 = family == AF_INET6 && (effective.ai_flags & AI_V4MAPPED);
    int include_all = (effective.ai_flags & AI_ALL) != 0;

    struct guest_dns_address addresses[GUEST_DNS_MAX_ADDRS];
    char canon_buf[256];
    int count;
    int status = resolve_guest_host(node, family, include_mapped4, include_all, addresses, &count, canon_buf, sizeof(canon_buf));
    if (nss_status_out) *nss_status_out = status;
    if (status != DDNATV_NSS_ST_SUCCESS) return status == DDNATV_NSS_ST_TRYAGAIN ? EAI_AGAIN : EAI_NONAME;

    if (include_mapped4 && !(effective.ai_flags & AI_ALL))
        for (int i = 0; i < count; i++)
            if (addresses[i].family == AF_INET6) { include_mapped4 = 0; break; }

    int canon = effective.ai_flags & AI_CANONNAME;
    effective.ai_flags &= ~AI_CANONNAME;
    struct addrinfo **tail = res;
    rc = EAI_NONAME;
    for (int i = 0; i < count; i++) {
        const struct guest_dns_address *address = &addresses[i];
        if (family != AF_UNSPEC && family != address->family &&
            !(include_mapped4 && address->family == AF_INET)) continue;
        char ip[INET6_ADDRSTRLEN];
        if (!inet_ntop(address->family, address->bytes, ip, sizeof(ip))) continue;
        struct addrinfo *list = NULL;
        rc = numeric_addrinfo(libc_gai, ip, service, &effective, &list);
        if (rc != 0) {
            freeaddrinfo(*res);
            *res = NULL;
            return rc;
        }
        append_addrinfo(&tail, list);
    }
    if (!*res) return rc;
    if (canon) {
        const char *cname = canon_buf[0] ? canon_buf : node;
        (*res)->ai_canonname = strdup(cname);
        if (!(*res)->ai_canonname) { freeaddrinfo(*res); *res = NULL; return EAI_MEMORY; }
    }
    return 0;
}

int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
    return getaddrinfo_with_nss(node, service, hints, res, NULL);
}

// Legacy gethostbyname callers share the same Android-backed address list.
static int hostent_from_getaddrinfo(const char *name, int af, struct hostent *ret, char *buf, size_t buflen,
                                    struct hostent **result, int *herr, int *nss_status_out) {
    *result = NULL;
    if (nss_status_out) *nss_status_out = DDNATV_NSS_ST_NOTFOUND;
    if (!name || (af != AF_INET && af != AF_INET6)) { *herr = NO_RECOVERY; return EINVAL; }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = af;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;
    struct addrinfo *res = NULL;
    int nss_st = DDNATV_NSS_ST_NOTFOUND;
    int rc = getaddrinfo_with_nss(name, NULL, &hints, &res, &nss_st);
    if (nss_status_out) *nss_status_out = nss_st;
    if (rc != 0 || !res) {
        if (nss_st == DDNATV_NSS_ST_UNAVAIL) {
            *herr = NO_RECOVERY;
        } else {
            *herr = (rc == EAI_NONAME || rc == EAI_NODATA || rc == EAI_ADDRFAMILY) ? HOST_NOT_FOUND
                  : rc == EAI_AGAIN ? TRY_AGAIN : NO_RECOVERY;
        }
        if (res) freeaddrinfo(res);
        return rc == EAI_AGAIN ? EAGAIN : ENOENT;
    }
    size_t addr_len = af == AF_INET ? sizeof(struct in_addr) : sizeof(struct in6_addr);
    int count = 0;
    for (struct addrinfo *a = res; a && count < GUEST_DNS_MAX_ADDRS; a = a->ai_next) if (a->ai_family == af) count++;
    const char *canon = res->ai_canonname ? res->ai_canonname : name;
    size_t canon_len = strlen(canon) + 1;
    size_t need = sizeof(char *) * (size_t)(count + 1) + sizeof(char *) + addr_len * (size_t)count + canon_len + sizeof(void *);
    if (count == 0 || need > buflen) {
        freeaddrinfo(res);
        if (count == 0) { *herr = NO_DATA; return ENOENT; }
        *herr = NETDB_INTERNAL;
        return ERANGE;
    }
    // pointers first, aligned, then the addresses and the name
    char *p = buf + ((sizeof(void *) - ((uintptr_t)buf % sizeof(void *))) % sizeof(void *));
    char **addr_list = (char **)p;
    p += sizeof(char *) * (size_t)(count + 1);
    char **aliases = (char **)p;
    p += sizeof(char *);
    aliases[0] = NULL;
    int i = 0;
    for (struct addrinfo *a = res; a && i < count; a = a->ai_next) {
        if (a->ai_family != af) continue;
        const void *src = af == AF_INET ? (const void *)&((struct sockaddr_in *)a->ai_addr)->sin_addr
                                        : (const void *)&((struct sockaddr_in6 *)a->ai_addr)->sin6_addr;
        memcpy(p, src, addr_len);
        addr_list[i++] = p;
        p += addr_len;
    }
    addr_list[i] = NULL;
    memcpy(p, canon, canon_len);
    ret->h_name = p;
    ret->h_aliases = aliases;
    ret->h_addrtype = af;
    ret->h_length = (int)addr_len;
    ret->h_addr_list = addr_list;
    freeaddrinfo(res);
    *result = ret;
    *herr = 0;
    return 0;
}

int gethostbyname2_r(const char *name, int af, struct hostent *ret, char *buf, size_t buflen,
                     struct hostent **result, int *h_errnop) {
    static int (*orig)(const char *, int, struct hostent *, char *, size_t, struct hostent **, int *) = NULL;
    if (!orig) orig = (int (*)(const char *, int, struct hostent *, char *, size_t, struct hostent **, int *))dlsym(RTLD_NEXT, "gethostbyname2_r");
    int herr = 0;
    init_ddnatv_hook();
    int rc = orig && !g_ddnatv_root[0] ? orig(name, af, ret, buf, buflen, result, &herr) : ENOSYS;
    if (rc == 0 && result && *result) { if (h_errnop) *h_errnop = 0; return 0; }
    if (rc == ERANGE) { if (h_errnop) *h_errnop = herr; return rc; }
    int fallback_herr = 0;
    struct hostent *found = NULL;
    rc = hostent_from_getaddrinfo(name, af, ret, buf, buflen, &found, &fallback_herr, NULL);
    if (result) *result = found;
    if (h_errnop) *h_errnop = fallback_herr;
    return rc;
}

int gethostbyname_r(const char *name, struct hostent *ret, char *buf, size_t buflen,
                    struct hostent **result, int *h_errnop) {
    return gethostbyname2_r(name, AF_INET, ret, buf, buflen, result, h_errnop);
}

static __thread struct hostent t_hostent;
static __thread char t_hostent_buf[4096];

struct hostent *gethostbyname2(const char *name, int af) {
    struct hostent *result = NULL;
    int herr = 0;
    gethostbyname2_r(name, af, &t_hostent, t_hostent_buf, sizeof(t_hostent_buf), &result, &herr);
    h_errno = result ? 0 : herr;
    return result;
}

struct hostent *gethostbyname(const char *name) {
    return gethostbyname2(name, AF_INET);
}

// Whether a resolver state names a server other than loopback. glibc keeps IPv6 servers in the
// extension (their nsaddr_list entry has family 0), so an IPv6-only resolv.conf counts too.
// The network's own servers, IPv6 ones too (an IPv6-only network has no IPv4 server to ask), for a
// state glibc left with none it can use: it read no /etc/resolv.conf. glibc frees the IPv6 entries.
static void fill_fallback_servers(res_state statp) {
    ddnatv_dns_server_t servers[DDNATV_DNS_MAX_SERVERS];
    int n = get_dns_servers(servers, DDNATV_DNS_MAX_SERVERS, NULL);
    if (n == 0) return;
    for (int i = 0; i < MAXNS; i++) {
        free(statp->_u._ext.nsaddrs[i]);
        statp->_u._ext.nsaddrs[i] = NULL;
    }
    int count = 0;
    for (int i = 0; i < n && count < MAXNS; i++) {
        if (servers[i].addr.ss_family == AF_INET) {
            memcpy(&statp->nsaddr_list[count], &servers[i].addr, sizeof(struct sockaddr_in));
            statp->_u._ext.nsaddrs[count] = NULL;
            count++;
        } else if (servers[i].addr.ss_family == AF_INET6) {
            struct sockaddr_in6 *six = malloc(sizeof(*six));
            if (!six) continue;
            memcpy(six, &servers[i].addr, sizeof(*six));
            memset(&statp->nsaddr_list[count], 0, sizeof(statp->nsaddr_list[count]));
            statp->_u._ext.nsaddrs[count] = six;
            count++;
        }
    }
    statp->nscount = count;
}

static int res_state_has_usable_server(res_state statp) {
    for (int i = 0; i < statp->nscount && i < MAXNS; i++) {
        if (statp->nsaddr_list[i].sin_family == AF_INET) {
            in_addr_t a = statp->nsaddr_list[i].sin_addr.s_addr;
            if ((ntohl(a) >> 24) != 127 && a != 0) return 1;
        } else if (statp->_u._ext.nsaddrs[i] != NULL) {
            const struct in6_addr *a6 = &statp->_u._ext.nsaddrs[i]->sin6_addr;
            if (!IN6_IS_ADDR_LOOPBACK(a6) && !IN6_IS_ADDR_UNSPECIFIED(a6)) return 1;
        }
    }
    return 0;
}

int res_init(void) {
    static int (*orig_res_init)(void) = NULL;
    // glibc's symbols are __res_init and __res_ninit (resolv.h makes the names macros): looked up as
    // res_init and res_ninit they were never found, the state stayed without RES_INIT, and Chromium
    // (Steam's store) failed to read a DNS configuration
    if (!orig_res_init) orig_res_init = (int (*)(void))dlsym(RTLD_NEXT, "__res_init");
    if (!orig_res_init) orig_res_init = (int (*)(void))dlsym(RTLD_NEXT, "res_init");
    int ret = orig_res_init ? orig_res_init() : 0;
    res_state statp = __res_state();
    if (statp) {
        if (!res_state_has_usable_server(statp)) fill_fallback_servers(statp);
        statp->retrans = 1;
        statp->retry = 2;
    }
    return ret;
}

int res_ninit(res_state statp) {
    static int (*orig_res_ninit)(res_state) = NULL;
    if (!orig_res_ninit) orig_res_ninit = (int (*)(res_state))dlsym(RTLD_NEXT, "__res_ninit");
    if (!orig_res_ninit) orig_res_ninit = (int (*)(res_state))dlsym(RTLD_NEXT, "res_ninit");
    if (statp) {
        memset(statp, 0, sizeof(*statp));
        statp->_vcsock = -1;
        for (int i = 0; i < MAXNS; i++) {
            statp->_u._ext.nssocks[i] = -1;
        }
    }
    int ret = orig_res_ninit ? orig_res_ninit(statp) : 0;
    if (statp) {
        if (!res_state_has_usable_server(statp)) fill_fallback_servers(statp);
        statp->retrans = 1;
        statp->retry = 2;
    }
    return ret;
}

int res_nquery(res_state statp, const char *dname, int class, int type,
               unsigned char *answer, int anslen) {
    static int (*orig_res_nquery)(res_state, const char *, int, int, unsigned char *, int) = NULL;
    if (!orig_res_nquery) orig_res_nquery = (int (*)(res_state, const char *, int, int, unsigned char *, int))dlsym(RTLD_NEXT, "res_nquery");
    // DNS SRV queries are optional for APT mirrors and frequently cause delays or issues
    if (type == 33 /* T_SRV */) {
        h_errno = NO_DATA;
        return -1;
    }
    return orig_res_nquery ? orig_res_nquery(statp, dname, class, type, answer, anslen) : -1;
}

int res_query(const char *dname, int class, int type,
              unsigned char *answer, int anslen) {
    static int (*orig_res_query)(const char *, int, int, unsigned char *, int) = NULL;
    if (!orig_res_query) orig_res_query = (int (*)(const char *, int, int, unsigned char *, int))dlsym(RTLD_NEXT, "res_query");
    if (type == 33 /* T_SRV */) {
        h_errno = NO_DATA;
        return -1;
    }
    return orig_res_query ? orig_res_query(dname, class, type, answer, anslen) : -1;
}

int res_nsearch(res_state statp, const char *dname, int class, int type,
                unsigned char *answer, int anslen) {
    static int (*orig_res_nsearch)(res_state, const char *, int, int, unsigned char *, int) = NULL;
    if (!orig_res_nsearch) orig_res_nsearch = (int (*)(res_state, const char *, int, int, unsigned char *, int))dlsym(RTLD_NEXT, "res_nsearch");
    if (type == 33 /* T_SRV */) {
        h_errno = NO_DATA;
        return -1;
    }
    return orig_res_nsearch ? orig_res_nsearch(statp, dname, class, type, answer, anslen) : -1;
}

int res_search(const char *dname, int class, int type,
               unsigned char *answer, int anslen) {
    static int (*orig_res_search)(const char *, int, int, unsigned char *, int) = NULL;
    if (!orig_res_search) orig_res_search = (int (*)(const char *, int, int, unsigned char *, int))dlsym(RTLD_NEXT, "res_search");
    if (type == 33 /* T_SRV */) {
        h_errno = NO_DATA;
        return -1;
    }
    return orig_res_search ? orig_res_search(dname, class, type, answer, anslen) : -1;
}

enum nss_status _nss_droiddeck_android_gethostbyname4_r(const char *name, struct gaih_addrtuple **out,
        char *buf, size_t cap, int *err, int *herr, int32_t *ttl) {
    if (!name || !out || !buf) { *err = EINVAL; *herr = NO_RECOVERY; return NSS_STATUS_UNAVAIL; }
    *out = NULL;
    init_ddnatv_hook();
    struct guest_dns_address addresses[GUEST_DNS_MAX_ADDRS];
    char canon_buf[256];
    int count = 0;
    int result = resolve_guest_host(name, AF_UNSPEC, 0, 0, addresses, &count, canon_buf, sizeof(canon_buf));
    if (result != DDNATV_NSS_ST_SUCCESS) {
        if (result == DDNATV_NSS_ST_TRYAGAIN) {
            *err = EAGAIN;
            *herr = TRY_AGAIN;
            return NSS_STATUS_TRYAGAIN;
        }
        if (result == DDNATV_NSS_ST_UNAVAIL) {
            *err = ENOENT;
            *herr = NO_RECOVERY;
            return NSS_STATUS_UNAVAIL;
        }
        *err = ENOENT;
        *herr = HOST_NOT_FOUND;
        return NSS_STATUS_NOTFOUND;
    }
    const char *canon_name = canon_buf[0] ? canon_buf : name;
    size_t align = _Alignof(struct gaih_addrtuple);
    size_t pad = (-(uintptr_t)buf) & (align - 1);
    size_t bytes = (size_t)count * sizeof(struct gaih_addrtuple);
    size_t namesize = strlen(canon_name) + 1;
    if (pad > cap || bytes > cap - pad || namesize > cap - pad - bytes) {
        *err = ERANGE;
        *herr = NETDB_INTERNAL;
        return NSS_STATUS_TRYAGAIN;
    }
    struct gaih_addrtuple *items = (struct gaih_addrtuple *)(buf + pad);
    char *canon = buf + pad + bytes;
    memcpy(canon, canon_name, namesize);
    memset(items, 0, bytes);
    for (int j = 0; j < count; ++j) {
        items[j].next = j + 1 == count ? NULL : &items[j + 1];
        items[j].name = canon;
        items[j].family = addresses[j].family;
        memcpy(items[j].addr, addresses[j].bytes, addresses[j].family == AF_INET ? 4 : 16);
    }
    *out = items;
    *err = 0;
    *herr = NETDB_SUCCESS;
    if (ttl) *ttl = 0;
    return NSS_STATUS_SUCCESS;
}

enum nss_status _nss_droiddeck_android_gethostbyname2_r(const char *name, int family, struct hostent *host,
        char *buf, size_t cap, int *err, int *herr) {
    struct hostent *out = NULL;
    int nss_st = DDNATV_NSS_ST_NOTFOUND;
    *err = hostent_from_getaddrinfo(name, family, host, buf, cap, &out, herr, &nss_st);
    if (out && *err == 0) return NSS_STATUS_SUCCESS;
    if (*err == ERANGE || *herr == TRY_AGAIN) return NSS_STATUS_TRYAGAIN;
    if (nss_st == DDNATV_NSS_ST_UNAVAIL) return NSS_STATUS_UNAVAIL;
    return NSS_STATUS_NOTFOUND;
}

enum nss_status _nss_droiddeck_android_gethostbyname_r(const char *name, struct hostent *host,
        char *buf, size_t cap, int *err, int *herr) {
    return _nss_droiddeck_android_gethostbyname2_r(name, AF_INET, host, buf, cap, err, herr);
}

// Steam's Chromium explicitly looks up getaddrinfo in glibc. It bypasses the preload even
// though it loads this library. Select the same Android resolver inside glibc for that helper
// only; ordinary native guests retain the existing hooks. Do this once, before browser startup.
__attribute__((constructor)) static void ddnatv_configure_browser_dns(void) {
    const char *name = program_invocation_short_name;
    if (!name || strcmp(name, "steamwebhelper") != 0 || !g_ddnatv_root[0]) return;
    int (*configure)(const char *, const char *) = dlsym(RTLD_NEXT, "__nss_configure_lookup");
    if (configure) configure("hosts", "droiddeck_android");
}

#endif /* !DDNATV_HOST_TEST */
