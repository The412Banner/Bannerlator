#ifndef DD_GUEST_DNS_H
#define DD_GUEST_DNS_H

#include <errno.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef DD_GUEST_DNS_SOCKET
#define DD_GUEST_DNS_SOCKET "/run/nscd/socket"
#endif
#ifndef DD_GUEST_DNS_MARKER
#define DD_GUEST_DNS_MARKER "/run/nscd/.droiddeck-name-service"
#endif

enum { DNS_HIT, DNS_MISS, DNS_RETRY };
enum { GUEST_DNS_MAX_ADDRS = 32 };
struct guest_dns_address {
    int family;
    unsigned char bytes[16];
};

static int dns_read_full(int fd, void *buf, size_t len) {
    unsigned char *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, MSG_WAITALL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n;
        len -= (size_t)n;
    }
    return 1;
}

// Native has an already translated host path; PRoot passes the guest path to connect.
static int dd_guest_dns_lookup(const char *root, const char *name, struct guest_dns_address *out, int *count,
                               int (*connect_fn)(int, const struct sockaddr *, socklen_t)) {
    *count = 0;
    size_t key_size = strnlen(name, 1024) + 1;
    if (key_size < 2 || key_size > 1024) return DNS_MISS;

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    int len = snprintf(addr.sun_path, sizeof(addr.sun_path), "%s" DD_GUEST_DNS_SOCKET, root);
    if (len < 0 || len >= (int)sizeof(addr.sun_path)) return DNS_RETRY;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return DNS_RETRY;
    struct timeval timeout = {.tv_sec = 2};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    int result = DNS_RETRY;
    if (!connect_fn || connect_fn(fd, (const struct sockaddr *)&addr, sizeof(addr)) != 0) goto done;

    // nscd request header: protocol v2, GETAI, NUL-terminated key.
    unsigned char request[12 + 1024];
    const int32_t header[] = {2, 14, (int32_t)key_size};
    memcpy(request, header, sizeof(header));
    memcpy(request + sizeof(header), name, key_size);
    size_t sent = 0, request_len = sizeof(header) + key_size;
    while (sent < request_len) {
        ssize_t n = send(fd, request + sent, request_len - sent, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) goto done;
        sent += (size_t)n;
    }

    int32_t reply[6]; // version, found, count, address bytes, canonical-name bytes, h_errno
    if (!dns_read_full(fd, reply, sizeof(reply)) || reply[0] != 2) goto done;
    if (reply[1] == 0 && reply[5] == HOST_NOT_FOUND) { result = DNS_MISS; goto done; }
    if (reply[1] != 1 || reply[2] < 1 || reply[2] > GUEST_DNS_MAX_ADDRS ||
        reply[3] < 4 * reply[2] || reply[3] > 16 * reply[2] || reply[4] != 0) goto done;
    unsigned char addresses[16 * GUEST_DNS_MAX_ADDRS], families[GUEST_DNS_MAX_ADDRS];
    if (!dns_read_full(fd, addresses, (size_t)reply[3]) ||
        !dns_read_full(fd, families, (size_t)reply[2])) goto done;
    size_t offset = 0;
    for (int i = 0; i < reply[2]; i++) {
        int family = families[i];
        size_t width = family == AF_INET ? 4 : family == AF_INET6 ? 16 : 0;
        if (!width || offset + width > (size_t)reply[3]) goto done;
        out[i].family = family;
        memcpy(out[i].bytes, addresses + offset, width);
        offset += width;
    }
    if (offset != (size_t)reply[3]) goto done;
    *count = reply[2];
    result = DNS_HIT;
done:
    close(fd);
    return result;
}

#endif
