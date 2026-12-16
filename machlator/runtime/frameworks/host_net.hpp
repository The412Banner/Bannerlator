#pragma once

// The network the game reaches through Foundation and Security (frameworks_net.inl): NSURLConnection's HTTP(S)
// requests and the certificate checks of SecTrust go to the host's own network stack, which the launcher provides
// (android-app/.../HostNet.kt through jni_bridge.cpp): Android's HTTP client with the phone's TLS and its trusted
// certificate authorities. runtime/ itself has no TLS and does not know Android: without a provider every request
// fails as "not connected to the internet" and every certificate check as "not trusted".

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace machlator {
namespace loader {
class SymbolResolver;
}

namespace frameworks {

using HttpHeaders = std::vector<std::pair<std::string, std::string>>;

// How far the answer's body has come while the request runs: written by the host as it reads (from the request's
// thread), read by whoever waits for it. Counted from 0 for every answer (each answer of a redirect again).
struct HostHttpProgress {
    std::atomic<int64_t> received{0};
    std::atomic<int64_t> expected{-1};  // the body's length when the answer said it, else -1
};

struct HostHttpRequest {
    std::string method = "GET";
    std::string url;
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int timeout_ms = 60000;
    bool follow_redirects = true;  // Foundation does; libcurl is told by its caller (curl_shims.cpp follows them itself)
    std::shared_ptr<HostHttpProgress> progress;  // optional: filled while the body is read
};

struct HostHttpResponse {
    int status = 0;         // the HTTP status when a response came
    std::string url;        // the final URL (after redirects)
    HttpHeaders headers;
    std::vector<uint8_t> body;
    int error = 0;          // 0 = a response came; else an NSURLError code (-1001 timed out, -1003 no host, ...)
    std::string message;    // why, in words, when error != 0
};

// Certificates of a chain (DER, the server's first), the host name to check it for ("" = any), the game's own
// anchors (empty = the system's) and whether only those anchors count. true = trusted; `why` says why not.
struct HostTrustQuery {
    std::vector<std::vector<uint8_t>> chain;
    std::string host;
    std::vector<std::vector<uint8_t>> anchors;
    bool anchors_only = false;
};

using HostHttpFn = void (*)(const HostHttpRequest& req, HostHttpResponse& resp);
using HostTrustFn = bool (*)(const HostTrustQuery& q, std::string& why);

// One request on the calling thread, logged under MLR_NET (method, host and path only).
void host_http_request(const HostHttpRequest& req, HostHttpResponse& resp);

// Set by the launcher before the game starts (nullptr = no provider).
void set_host_net(HostHttpFn http, HostTrustFn trust);

// NSURLConnection, NSHTTPURLResponse, SecCertificate / SecPolicy / SecTrust / SecKey of a server's chain and the
// keychain's generic passwords (kept in the game's home folder). Registered after the other framework shims: these
// replace their fallbacks of the same name.
void register_host_net_shims(loader::SymbolResolver& resolver);

}  // namespace frameworks
}  // namespace machlator
