#include "net_client.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "../core/logger.hpp"
#include "net_crypto.hpp"

namespace machlator::vfs {
namespace {

constexpr const char* kTag = "MLR_NET";
constexpr size_t kTagLen = 16;
constexpr uint32_t kMaxFrame = 32u << 20;
constexpr int kIoTimeoutMs = 20000;

enum : uint8_t {
    kOpHello = 0x01,
    kOpAuth = 0x02,
    kOpPair = 0x03,
    kOpPairResult = 0x84,
    kOpRoots = 0x10,
    kOpStat = 0x11,
    kOpOpen = 0x14,
    kOpClose = 0x15,
    kOpPread = 0x16,
    kOpTree = 0x17,
    kOpFindApps = 0x18,
    kOpPing = 0x19,
};

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct Writer {
    std::vector<uint8_t> b;
    Writer& u8(uint8_t v) {
        b.push_back(v);
        return *this;
    }
    Writer& u16(uint16_t v) { return raw(&v, 2); }
    Writer& u32(uint32_t v) { return raw(&v, 4); }
    Writer& u64(uint64_t v) { return raw(&v, 8); }
    Writer& raw(const void* p, size_t n) {  // little-endian host (arm64)
        const auto* c = static_cast<const uint8_t*>(p);
        b.insert(b.end(), c, c + n);
        return *this;
    }
    Writer& str(const std::string& s) {
        u16(static_cast<uint16_t>(s.size() > 0xFFFF ? 0xFFFF : s.size()));
        return raw(s.data(), s.size() > 0xFFFF ? 0xFFFF : s.size());
    }
    Writer& blob(const std::vector<uint8_t>& v) {
        u32(static_cast<uint32_t>(v.size()));
        return raw(v.data(), v.size());
    }
};

struct Reader {
    const std::vector<uint8_t>& b;
    size_t at;
    bool bad = false;
    bool take(void* out, size_t n) {
        if (bad || at + n > b.size()) {
            bad = true;
            if (out) std::memset(out, 0, n);
            return false;
        }
        if (out) std::memcpy(out, b.data() + at, n);
        at += n;
        return true;
    }
    uint8_t u8() {
        uint8_t v = 0;
        take(&v, 1);
        return v;
    }
    uint16_t u16() {
        uint16_t v = 0;
        take(&v, 2);
        return v;
    }
    uint32_t u32() {
        uint32_t v = 0;
        take(&v, 4);
        return v;
    }
    int32_t i32() {
        int32_t v = 0;
        take(&v, 4);
        return v;
    }
    uint64_t u64() {
        uint64_t v = 0;
        take(&v, 8);
        return v;
    }
    int64_t i64() {
        int64_t v = 0;
        take(&v, 8);
        return v;
    }
    std::string str() {
        const uint16_t n = u16();
        if (bad || at + n > b.size()) {
            bad = true;
            return {};
        }
        std::string s(reinterpret_cast<const char*>(b.data() + at), n);
        at += n;
        return s;
    }
    NetEntry entry() {
        NetEntry e;
        e.type = u8();
        e.size = u64();
        e.mtime_ns = i64();
        e.mode = u32();
        return e;
    }
};

bool wait_fd(int fd, short events, int timeout_ms) {
    pollfd p{fd, events, 0};
    for (;;) {
        const int r = ::poll(&p, 1, timeout_ms);
        if (r > 0) return true;
        if (r == 0) return false;
        if (errno != EINTR) return false;
    }
}

bool read_exact(int fd, uint8_t* out, size_t n, int timeout_ms) {
    size_t done = 0;
    while (done < n) {
        if (!wait_fd(fd, POLLIN, timeout_ms)) return false;
        const ssize_t r = ::recv(fd, out + done, n - done, 0);
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

bool write_all(int fd, const uint8_t* p, size_t n) {
    size_t done = 0;
    while (done < n) {
        if (!wait_fd(fd, POLLOUT, kIoTimeoutMs)) return false;
        const ssize_t r = ::send(fd, p + done, n - done, MSG_NOSIGNAL);  // never SIGPIPE the game
        if (r < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (r <= 0) return false;
        done += static_cast<size_t>(r);
    }
    return true;
}

void frame_tag(const uint8_t key[32], char dir, const uint8_t head[9], const uint8_t* payload, size_t n,
               uint8_t out[kTagLen]) {
    HmacSha256 h(key, 32);
    h.update(&dir, 1);
    h.update(head, 9);
    h.update(payload, n);
    uint8_t full[32];
    h.final(full);
    std::memcpy(out, full, kTagLen);
}

}  // namespace

NetConn::~NetConn() { close(); }

void NetConn::close() {
    if (fd_ >= 0) ::close(fd_);
    fd_ = -1;
    keyed_ = false;
    seq_ = 0;
}

bool NetConn::raw_connect(const std::string& addr, uint16_t port, int timeout_ms, std::string& err) {
    close();
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string port_s = std::to_string(port);
    if (::getaddrinfo(addr.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
        err = "unreachable: bad address " + addr;
        return false;
    }
    int fd = -1;
    for (addrinfo* ai = res; ai; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK, ai->ai_protocol);
        if (fd < 0) continue;
        int r = ::connect(fd, ai->ai_addr, ai->ai_addrlen);
        if (r != 0 && errno == EINPROGRESS && wait_fd(fd, POLLOUT, timeout_ms)) {
            int so = 0;
            socklen_t sl = sizeof(so);
            ::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so, &sl);
            r = so == 0 ? 0 : -1;
            errno = so;
        }
        if (r == 0) break;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(res);
    if (fd < 0) {
        err = "unreachable: " + addr + ":" + port_s + " (" + std::strerror(errno) + ")";
        return false;
    }
    const int one = 1;
    ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    const int buf = 4 << 20;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    fd_ = fd;
    return true;
}

void NetConn::encode_frame(uint8_t op, uint32_t seq, const std::vector<uint8_t>& payload,
                           std::vector<uint8_t>& out) const {
    const uint32_t len = static_cast<uint32_t>(1 + 4 + payload.size() + (keyed_ ? kTagLen : 0));
    uint8_t head[9];
    std::memcpy(head, &len, 4);
    head[4] = op;
    std::memcpy(head + 5, &seq, 4);
    out.insert(out.end(), head, head + 9);
    out.insert(out.end(), payload.begin(), payload.end());
    if (keyed_) {
        uint8_t tag[kTagLen];
        frame_tag(key_, 'C', head, payload.data(), payload.size(), tag);
        out.insert(out.end(), tag, tag + kTagLen);
    }
}

bool NetConn::send_frame(uint8_t op, uint32_t seq, const std::vector<uint8_t>& payload) {
    if (fd_ < 0) return false;
    std::vector<uint8_t> out;
    out.reserve(9 + payload.size() + kTagLen);
    encode_frame(op, seq, payload, out);
    if (!write_all(fd_, out.data(), out.size())) {
        close();
        return false;
    }
    return true;
}

bool NetConn::recv_frame(uint8_t& op, uint32_t& seq, std::vector<uint8_t>& payload, int timeout_ms) {
    if (fd_ < 0) return false;
    uint8_t head[9];
    if (!read_exact(fd_, head, 4, timeout_ms)) {
        close();
        return false;
    }
    uint32_t len = 0;
    std::memcpy(&len, head, 4);
    const size_t tl = keyed_ ? kTagLen : 0;
    if (len < 5 + tl || len > kMaxFrame) {
        MLR_LOGW(kTag, "bad frame length %u from the PC; connection dropped", len);
        close();
        return false;
    }
    if (!read_exact(fd_, head + 4, 5, kIoTimeoutMs)) {
        close();
        return false;
    }
    op = head[4];
    std::memcpy(&seq, head + 5, 4);
    payload.resize(len - 5);
    if (!payload.empty() && !read_exact(fd_, payload.data(), payload.size(), kIoTimeoutMs)) {
        close();
        return false;
    }
    if (keyed_) {
        uint8_t want[kTagLen];
        frame_tag(key_, 'S', head, payload.data(), payload.size() - tl, want);
        if (!equal_ct(want, payload.data() + payload.size() - tl, kTagLen)) {
            MLR_LOGE(kTag, "a message from the PC failed its HMAC check (op 0x%02x): connection dropped", op);
            close();
            return false;
        }
        payload.resize(payload.size() - tl);
    }
    return true;
}

bool NetConn::hello(const std::string& client_id, bool& known, uint8_t nonce_c[16], uint8_t nonce_s[16],
                    std::string& err) {
    random_bytes(nonce_c, 16);
    Writer w;
    w.u32(kProtoVersion).str(client_id).raw(nonce_c, 16);
    const uint32_t seq = next_seq();
    if (!send_frame(kOpHello, seq, w.b)) {
        err = "unreachable: the connection closed";
        return false;
    }
    uint8_t op = 0;
    uint32_t rseq = 0;
    std::vector<uint8_t> body;
    if (!recv_frame(op, rseq, body, 8000) || op != (kOpHello | 0x80) || rseq != seq) {
        err = "bad_reply: not a Machlator Host";
        close();
        return false;
    }
    Reader r{body, 0};
    const int32_t status = r.i32();
    const uint32_t version = r.u32();
    server_id_ = r.str();
    server_name_ = r.str();
    r.take(nonce_s, 16);
    known = r.u8() != 0;
    if (r.bad) {
        err = "bad_reply: short HELLO";
        close();
        return false;
    }
    if (status != 0 || version != kProtoVersion) {
        err = "version: the PC speaks protocol " + std::to_string(version) + ", this phone " +
              std::to_string(kProtoVersion);
        close();
        return false;
    }
    return true;
}

bool NetConn::connect(const PairedHost& host, int timeout_ms, std::string& err) {
    if (host.key.size() != 32 || host.client_id.empty()) {
        err = "unknown_phone: not paired";
        return false;
    }
    if (!raw_connect(host.addr, host.port, timeout_ms, err)) return false;
    bool known = false;
    uint8_t nc[16], ns[16];
    if (!hello(host.client_id, known, nc, ns, err)) return false;
    if (!known) {
        err = "unknown_phone: the PC does not know this phone (pair again)";
        close();
        return false;
    }
    uint8_t msg[14 + 32];
    std::memcpy(msg, "mlr-session-v1", 14);
    std::memcpy(msg + 14, nc, 16);
    std::memcpy(msg + 30, ns, 16);
    hmac_sha256(host.key.data(), 32, msg, sizeof(msg), key_);
    keyed_ = true;
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpAuth, {}, body, at);
    if (st != 0) {
        err = "auth_failed: the PC did not prove the pairing key (pair again)";
        close();
        return false;
    }
    return true;
}

int NetConn::call(uint8_t op, const std::vector<uint8_t>& req, std::vector<uint8_t>& body, size_t& at) {
    const uint32_t seq = next_seq();
    if (!send_frame(op, seq, req)) return kTransportError;
    return recv_reply(op, seq, body, at);
}

int NetConn::recv_reply(uint8_t op, uint32_t seq, std::vector<uint8_t>& body, size_t& at) {
    uint8_t rop = 0;
    uint32_t rseq = 0;
    if (!recv_frame(rop, rseq, body, kIoTimeoutMs)) return kTransportError;
    if (rop != (op | 0x80) || rseq != seq || body.size() < 4) {
        MLR_LOGW(kTag, "unexpected reply op 0x%02x seq %u to op 0x%02x seq %u: connection dropped", rop, rseq, op,
                 seq);
        close();
        return kTransportError;
    }
    int32_t status = 0;
    std::memcpy(&status, body.data(), 4);
    at = 4;
    return status;
}

int NetConn::roots(std::vector<std::string>& out) {
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpRoots, {}, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    const uint32_t n = r.u32();
    out.clear();
    for (uint32_t i = 0; i < n && !r.bad; ++i) out.push_back(r.str());
    return r.bad ? EIO : 0;
}

int NetConn::stat(uint32_t root, const std::string& rel, bool nofollow, NetEntry& e) {
    Writer w;
    w.u32(root).str(rel).u8(nofollow ? 1 : 0);
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpStat, w.b, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    e = r.entry();
    return r.bad ? EIO : 0;
}

int NetConn::tree(uint32_t root, const std::string& rel, uint32_t max_entries, std::vector<NetTreeItem>& out,
                  bool& truncated) {
    Writer w;
    w.u32(root).str(rel).u32(max_entries);
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpTree, w.b, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    truncated = r.u8() != 0;
    const uint32_t n = r.u32();
    out.clear();
    out.reserve(n);
    for (uint32_t i = 0; i < n && !r.bad; ++i) {
        NetTreeItem it;
        it.rel = r.str();
        it.e = r.entry();
        if (it.e.type == kTypeLink) it.target = r.str();
        out.push_back(std::move(it));
    }
    return r.bad ? EIO : 0;
}

int NetConn::find_apps(uint32_t root, uint32_t max_depth, std::vector<std::string>& out) {
    Writer w;
    w.u32(root).u32(max_depth);
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpFindApps, w.b, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    const uint32_t n = r.u32();
    out.clear();
    for (uint32_t i = 0; i < n && !r.bad; ++i) out.push_back(r.str());
    return r.bad ? EIO : 0;
}

int NetConn::open(uint32_t root, const std::string& rel, uint32_t& handle, uint64_t& size, int64_t& mtime_ns) {
    Writer w;
    w.u32(root).str(rel);
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpOpen, w.b, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    handle = r.u32();
    size = r.u64();
    mtime_ns = r.i64();
    return r.bad ? EIO : 0;
}

int NetConn::close_handle(uint32_t handle) {
    Writer w;
    w.u32(handle);
    std::vector<uint8_t> body;
    size_t at = 0;
    return call(kOpClose, w.b, body, at);
}

int NetConn::pread(uint32_t handle, uint64_t offset, uint32_t len, uint8_t* out, uint32_t& got) {
    got = 0;
    if (len > kMaxRead) return EINVAL;
    Writer w;
    w.u32(handle).u64(offset).u32(len);
    std::vector<uint8_t> body;
    size_t at = 0;
    const int st = call(kOpPread, w.b, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    const uint32_t n = r.u32();
    if (r.bad || n > len || r.at + n > body.size()) return EIO;
    std::memcpy(out, body.data() + r.at, n);
    got = n;
    return 0;
}

bool NetConn::send_preads(uint32_t handle, const std::vector<ReadRange>& ranges, std::vector<uint32_t>& seqs) {
    seqs.clear();
    if (fd_ < 0) return false;
    std::vector<uint8_t> out;
    out.reserve(ranges.size() * (9 + 16 + kTagLen));
    for (const ReadRange& r : ranges) {
        if (r.len > kMaxRead) return false;
        Writer w;
        w.u32(handle).u64(r.offset).u32(r.len);
        const uint32_t seq = next_seq();
        encode_frame(kOpPread, seq, w.b, out);
        seqs.push_back(seq);
    }
    if (!write_all(fd_, out.data(), out.size())) {
        close();
        return false;
    }
    return true;
}

int NetConn::recv_pread(uint32_t seq, uint32_t len, std::vector<uint8_t>& body, const uint8_t*& data, uint32_t& got) {
    got = 0;
    data = nullptr;
    size_t at = 0;
    const int st = recv_reply(kOpPread, seq, body, at);
    if (st != 0) return st;
    Reader r{body, at};
    const uint32_t n = r.u32();
    if (r.bad || n > len || r.at + n > body.size()) return EIO;
    data = body.data() + r.at;
    got = n;
    return 0;
}

int NetConn::ping() {
    std::vector<uint8_t> body;
    size_t at = 0;
    return call(kOpPing, {}, body, at);
}

// --- Discovery ----------------------------------------------------------------------------------------------------------
std::vector<DiscoveredHost> discover_hosts(int timeout_ms, const std::string& direct) {
    std::vector<DiscoveredHost> out;
    const int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        MLR_LOGW(kTag, "discovery: no UDP socket (%s)", std::strerror(errno));
        return out;
    }
    const int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    uint8_t req[16];
    std::memcpy(req, "MLRDISC1", 8);
    random_bytes(req + 8, 8);
    std::vector<in_addr> targets;
    in_addr all{};
    all.s_addr = htonl(INADDR_BROADCAST);
    targets.push_back(all);
    ifaddrs* ifs = nullptr;
    if (::getifaddrs(&ifs) == 0) {
        for (ifaddrs* i = ifs; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) ||
                (i->ifa_flags & IFF_LOOPBACK) || !(i->ifa_flags & IFF_BROADCAST) || !i->ifa_broadaddr) {
                continue;
            }
            targets.push_back(reinterpret_cast<sockaddr_in*>(i->ifa_broadaddr)->sin_addr);
        }
        ::freeifaddrs(ifs);
    }
    if (!direct.empty()) {
        in_addr a{};
        if (::inet_pton(AF_INET, direct.c_str(), &a) == 1) targets.push_back(a);
    }
    for (const in_addr& t : targets) {
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(kHostUdpPort);
        sa.sin_addr = t;
        ::sendto(fd, req, sizeof(req), 0, reinterpret_cast<sockaddr*>(&sa), sizeof(sa));
    }
    const int64_t end = now_ms() + timeout_ms;
    for (;;) {
        const int64_t left = end - now_ms();
        if (left <= 0 || !wait_fd(fd, POLLIN, static_cast<int>(left))) break;
        uint8_t buf[600];
        sockaddr_in from{};
        socklen_t fl = sizeof(from);
        const ssize_t n = ::recvfrom(fd, buf, sizeof(buf), 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n < 16 + 6 || std::memcmp(buf, "MLRHOST1", 8) != 0 || std::memcmp(buf + 8, req + 8, 8) != 0) continue;
        std::vector<uint8_t> body(buf + 16, buf + n);
        Reader r{body, 0};
        DiscoveredHost h;
        h.port = r.u16();
        h.version = r.u32();
        h.id = r.str();
        h.name = r.str();
        if (r.bad) continue;
        char ip[INET_ADDRSTRLEN] = {};
        ::inet_ntop(AF_INET, &from.sin_addr, ip, sizeof(ip));
        h.addr = ip;
        bool dup = false;
        for (const auto& o : out) dup = dup || o.id == h.id;
        if (!dup) out.push_back(std::move(h));
    }
    ::close(fd);
    MLR_LOGI(kTag, "discovery: %zu PC(s) answered (%zu addresses asked)", out.size(), targets.size());
    return out;
}

// --- Pairing ------------------------------------------------------------------------------------------------------------
namespace {

struct PairState {
    NetConn conn;
    std::vector<uint8_t> key;  // pair key (32)
};

std::mutex g_pair_mutex;
std::map<int, std::unique_ptr<PairState>> g_pairs;
int g_next_pair = 1;

}  // namespace

int pair_begin(const std::string& addr, uint16_t port, const std::string& phone_name, std::string& code,
               std::string& host_id, std::string& host_name, std::string& err) {
    auto st = std::make_unique<PairState>();
    if (!st->conn.raw_connect(addr, port, 5000, err)) return 0;
    bool known = false;
    uint8_t nc[16], ns[16];
    if (!st->conn.hello("", known, nc, ns, err)) return 0;
    host_id = st->conn.server_id();
    host_name = st->conn.server_name();
    std::vector<uint8_t> priv, a;
    dh_keypair(priv, a);
    Writer w;
    w.str(phone_name).blob(a);
    const uint32_t seq = st->conn.next_seq();
    uint8_t op = 0;
    uint32_t rseq = 0;
    std::vector<uint8_t> body;
    if (!st->conn.send_frame(kOpPair, seq, w.b) || !st->conn.recv_frame(op, rseq, body, 15000) ||
        op != (kOpPair | 0x80) || rseq != seq) {
        err = "bad_reply: the PC did not answer the pairing request";
        return 0;
    }
    Reader r{body, 0};
    const int32_t status = r.i32();
    const uint32_t blen = r.u32();
    std::vector<uint8_t> b;
    if (!r.bad && blen == kDhBytes && r.at + blen <= body.size()) b.assign(body.begin() + r.at, body.begin() + r.at + blen);
    std::vector<uint8_t> s;
    if (status != 0 || b.size() != kDhBytes || !dh_shared(priv, b, s)) {
        err = "bad_reply: the PC's key exchange value is not valid";
        return 0;
    }
    const char* sas_label = "mlr-sas-v1";
    std::vector<uint8_t> msg(sas_label, sas_label + std::strlen(sas_label));
    msg.insert(msg.end(), s.begin(), s.end());
    msg.insert(msg.end(), a.begin(), a.end());
    msg.insert(msg.end(), b.begin(), b.end());
    uint8_t h[32];
    sha256(msg.data(), msg.size(), h);
    const uint32_t v = (uint32_t{h[0]} << 24 | uint32_t{h[1]} << 16 | uint32_t{h[2]} << 8 | h[3]) % 1000000u;
    char buf[8];
    std::snprintf(buf, sizeof(buf), "%06u", v);
    code = buf;
    std::vector<uint8_t> km;
    const char* label = "mlr-pair-key-v1";
    km.insert(km.end(), label, label + std::strlen(label));
    km.insert(km.end(), a.begin(), a.end());
    km.insert(km.end(), b.begin(), b.end());
    st->key.resize(32);
    hmac_sha256(s.data(), s.size(), km.data(), km.size(), st->key.data());
    std::lock_guard lock(g_pair_mutex);
    const int handle = g_next_pair++;
    g_pairs[handle] = std::move(st);
    MLR_LOGI(kTag, "pairing with %s (%s): key exchange done, waiting for the code on the PC", host_name.c_str(),
             addr.c_str());
    return handle;
}

bool pair_finish(int handle, int timeout_ms, std::string& client_id, std::vector<uint8_t>& key, std::string& err) {
    std::unique_ptr<PairState> st;
    {
        std::lock_guard lock(g_pair_mutex);
        auto it = g_pairs.find(handle);
        if (it == g_pairs.end()) {
            err = "cancelled";
            return false;
        }
        st = std::move(it->second);
        g_pairs.erase(it);
    }
    uint8_t op = 0;
    uint32_t seq = 0;
    std::vector<uint8_t> body;
    if (!st->conn.recv_frame(op, seq, body, timeout_ms) || op != kOpPairResult) {
        err = "timeout: no answer from the PC";
        return false;
    }
    Reader r{body, 0};
    const int32_t status = r.i32();
    client_id = r.str();
    uint8_t confirm[32];
    r.take(confirm, 32);
    if (r.bad || status != 0 || client_id.empty()) {
        err = "refused: the code was not confirmed on the PC";
        return false;
    }
    std::string msg = "mlr-pair-ok-v1" + client_id;
    uint8_t want[32];
    hmac_sha256(st->key.data(), 32, msg.data(), msg.size(), want);
    if (!equal_ct(want, confirm, 32)) {
        err = "auth_failed: the PC's confirmation does not match the key";
        return false;
    }
    key = st->key;
    MLR_LOGI(kTag, "paired with %s (client id %s)", st->conn.server_name().c_str(), client_id.c_str());
    return true;
}

void pair_cancel(int handle) {
    std::lock_guard lock(g_pair_mutex);
    g_pairs.erase(handle);
}

}  // namespace machlator::vfs
