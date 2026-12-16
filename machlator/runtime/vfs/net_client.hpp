#pragma once

// Client of Machlator Host (tools/machlator_host.py, the protocol is described at its top): the phone's side of the
// link to a PC that lends it games over the local network, read-only. Plain POSIX sockets; nothing of Android.

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::vfs {

constexpr uint16_t kHostTcpPort = 47632;
constexpr uint16_t kHostUdpPort = 47631;
constexpr uint32_t kProtoVersion = 1;
constexpr uint32_t kMaxRead = 1u << 20;

// Status of a call: 0, a Linux errno number from the host, or kTransportError (the connection is gone).
constexpr int kTransportError = -1;

enum EntryType : uint8_t { kTypeOther = 0, kTypeFile = 1, kTypeDir = 2, kTypeLink = 3 };

struct NetEntry {
    uint8_t type = 0;
    uint64_t size = 0;
    int64_t mtime_ns = 0;
    uint32_t mode = 0;
};

struct NetTreeItem {
    std::string rel;
    NetEntry e;
    std::string target;  // links: relative target inside the root
};

// A paired PC: where it is and the key the pairing gave.
struct PairedHost {
    std::string addr;
    uint16_t port = kHostTcpPort;
    std::string client_id;
    std::vector<uint8_t> key;  // 32 bytes
};

struct DiscoveredHost {
    std::string id;
    std::string name;
    std::string addr;
    uint16_t port = 0;
    uint32_t version = 0;
};

class NetConn {
public:
    NetConn() = default;
    ~NetConn();
    NetConn(const NetConn&) = delete;
    NetConn& operator=(const NetConn&) = delete;

    // Connects and authenticates (HELLO + AUTH). On failure `err` says why, in words for the player.
    bool connect(const PairedHost& host, int timeout_ms, std::string& err);
    bool connected() const { return fd_ >= 0; }
    void close();
    const std::string& server_name() const { return server_name_; }
    const std::string& server_id() const { return server_id_; }

    int roots(std::vector<std::string>& out);
    int stat(uint32_t root, const std::string& rel, bool nofollow, NetEntry& e);
    int tree(uint32_t root, const std::string& rel, uint32_t max_entries, std::vector<NetTreeItem>& out,
             bool& truncated);
    int find_apps(uint32_t root, uint32_t max_depth, std::vector<std::string>& out);
    int open(uint32_t root, const std::string& rel, uint32_t& handle, uint64_t& size, int64_t& mtime_ns);
    int close_handle(uint32_t handle);
    // Up to kMaxRead bytes at `offset` into `out`; `got` = bytes read (0 at the end of the file).
    int pread(uint32_t handle, uint64_t offset, uint32_t len, uint8_t* out, uint32_t& got);
    int ping();

    // Pipelined reads (protocol v1 as it is: requests carry increasing numbers and the host answers each connection's
    // requests in order, so several may be sent before the first reply arrives; a v1 host needs no change).
    // send_preads sends one PREAD per range in a single write and returns their numbers; recv_pread takes the reply to
    // `seq` (the next one on the connection): `data` points into `body`, `got` bytes.
    struct ReadRange {
        uint64_t offset;
        uint32_t len;
    };
    bool send_preads(uint32_t handle, const std::vector<ReadRange>& ranges, std::vector<uint32_t>& seqs);
    int recv_pread(uint32_t seq, uint32_t len, std::vector<uint8_t>& body, const uint8_t*& data, uint32_t& got);

    // Unauthenticated steps of the pairing (net_client.cpp: pair_begin / pair_finish).
    bool raw_connect(const std::string& addr, uint16_t port, int timeout_ms, std::string& err);
    bool hello(const std::string& client_id, bool& known, uint8_t nonce_c[16], uint8_t nonce_s[16], std::string& err);
    bool send_frame(uint8_t op, uint32_t seq, const std::vector<uint8_t>& payload);
    bool recv_frame(uint8_t& op, uint32_t& seq, std::vector<uint8_t>& payload, int timeout_ms);
    uint32_t next_seq() { return ++seq_; }

private:
    int call(uint8_t op, const std::vector<uint8_t>& req, std::vector<uint8_t>& body, size_t& at);
    int recv_reply(uint8_t op, uint32_t seq, std::vector<uint8_t>& body, size_t& at);
    void encode_frame(uint8_t op, uint32_t seq, const std::vector<uint8_t>& payload, std::vector<uint8_t>& out) const;

    int fd_ = -1;
    bool keyed_ = false;
    uint8_t key_[32] = {};
    uint32_t seq_ = 0;
    std::string server_name_;
    std::string server_id_;
};

// PCs that answer the discovery broadcast within `timeout_ms` (every interface's broadcast address and
// 255.255.255.255). `direct` (optional): an address to ask as well, for networks that drop broadcasts.
std::vector<DiscoveredHost> discover_hosts(int timeout_ms, const std::string& direct = "");

// Pairing, in two steps so the phone can show the code while the PC waits for it:
// pair_begin connects, runs the Diffie-Hellman exchange and returns a handle (> 0) and the six-digit code;
// pair_finish waits for the PC's answer (the code typed there) and returns the client id and key. The handle is
// released by pair_finish or pair_cancel.
int pair_begin(const std::string& addr, uint16_t port, const std::string& phone_name, std::string& code,
               std::string& host_id, std::string& host_name, std::string& err);
bool pair_finish(int handle, int timeout_ms, std::string& client_id, std::vector<uint8_t>& key, std::string& err);
void pair_cancel(int handle);

}  // namespace machlator::vfs
