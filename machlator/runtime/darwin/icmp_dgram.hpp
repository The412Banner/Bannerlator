#pragma once

// Ping without root: socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP). macOS and Linux both have it, but answer differently.
// macOS hands over the reply as it came: the IPv4 header first, the identifier the program sent. Linux leaves the header
// out and puts a number of its own in place of the identifier, so a Mac program never recognises its reply and waits until
// its time runs out (Path of Exile measures its servers that way, 0.3.92).
//
// No system headers: tested on the PC (tests/test_darwin/icmp_dgram_test.cpp).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace machlator::darwin::icmp {

constexpr size_t kIpHeader = 20;
constexpr uint8_t kEchoReply = 0, kEchoRequest = 8;

// The Internet checksum of n bytes, in host order.
inline uint16_t checksum(const uint8_t* p, size_t n) {
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < n; i += 2) sum += static_cast<uint32_t>(p[i] << 8 | p[i + 1]);
    if (n & 1) sum += static_cast<uint32_t>(p[n - 1] << 8);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return static_cast<uint16_t>(~sum);
}

// The identifiers of the echo requests a socket sent, by sequence number (the last 64).
class EchoIds {
public:
    void sent(const void* packet, size_t n) {
        const auto* p = static_cast<const uint8_t*>(packet);
        if (n < 8 || p[0] != kEchoRequest) return;
        const uint16_t seq = word(p + 6);
        last_ = word(p + 4);
        slots_[seq % slots_.size()] = {seq, last_, true};
    }
    uint16_t of(uint16_t seq) const {
        const Slot& s = slots_[seq % slots_.size()];
        return s.used && s.seq == seq ? s.id : last_;
    }
    static uint16_t word(const uint8_t* p) { return static_cast<uint16_t>(p[0] << 8 | p[1]); }

private:
    struct Slot {
        uint16_t seq = 0, id = 0;
        bool used = false;
    };
    std::array<Slot, 64> slots_{};
    uint16_t last_ = 0;
};

// What Linux received (the ICMP message alone, n bytes) as macOS gives it, cut to `cap` bytes. The addresses are in network
// order, as in a sockaddr_in. Returns the bytes written.
inline size_t to_darwin(uint8_t* out, size_t cap, const uint8_t* message, size_t n, const EchoIds& ids, uint32_t from,
                        uint32_t to) {
    uint8_t ip[kIpHeader] = {0x45};
    // BSD's way for such sockets: the length in host order and without the header.
    const auto length = static_cast<uint16_t>(std::min<size_t>(n, 0xFFFF));
    std::memcpy(ip + 2, &length, 2);
    ip[8] = 64;  // time to live: not known here
    ip[9] = 1;   // ICMP
    std::memcpy(ip + 12, &from, 4);
    std::memcpy(ip + 16, &to, 4);
    const size_t head = std::min(cap, kIpHeader);
    std::memcpy(out, ip, head);
    const size_t body = std::min(cap - head, n);
    std::memcpy(out + head, message, body);
    if (uint8_t* p = out + head; body == n && n >= 8 && p[0] == kEchoReply) {
        const uint16_t id = ids.of(EchoIds::word(p + 6));
        p[4] = static_cast<uint8_t>(id >> 8);
        p[5] = static_cast<uint8_t>(id);
        p[2] = p[3] = 0;
        const uint16_t sum = checksum(p, n);
        p[2] = static_cast<uint8_t>(sum >> 8);
        p[3] = static_cast<uint8_t>(sum);
    }
    return head + body;
}

}  // namespace machlator::darwin::icmp
