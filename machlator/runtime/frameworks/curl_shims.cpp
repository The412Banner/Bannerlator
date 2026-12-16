#include "curl_shims.hpp"

#include <poll.h>
#include <pthread.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "../core/logger.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../loader/symbol_resolver.hpp"
#include "host_net_util.hpp"

#if defined(__aarch64__)
// curl_easy_setopt(handle, option, ...) and the others: the variadic argument is the caller's [sp].
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl mlr_curl_easy_setopt_va\n"
    "mlr_curl_easy_setopt_va:\n"
    "    ldr x2, [sp]\n"
    "    b mlr_curl_easy_setopt_arg\n"
    ".globl mlr_curl_getinfo_va\n"
    "mlr_curl_getinfo_va:\n"
    "    ldr x2, [sp]\n"
    "    b mlr_curl_getinfo_arg\n"
    ".globl mlr_curl_multi_setopt_va\n"
    "mlr_curl_multi_setopt_va:\n"
    "    ldr x2, [sp]\n"
    "    b mlr_curl_multi_setopt_arg\n"
    ".globl mlr_curl_share_setopt_va\n"
    "mlr_curl_share_setopt_va:\n"
    "    ldr x2, [sp]\n"
    "    b mlr_curl_share_setopt_arg\n"
    ".globl mlr_curl_formadd_va\n"
    "mlr_curl_formadd_va:\n"
    "    mov x2, sp\n"
    "    b mlr_curl_formadd_args\n");
extern "C" int mlr_curl_easy_setopt_va(void*, int, ...);
extern "C" int mlr_curl_getinfo_va(void*, int, ...);
extern "C" int mlr_curl_multi_setopt_va(void*, int, ...);
extern "C" int mlr_curl_share_setopt_va(void*, int, ...);
extern "C" int mlr_curl_formadd_va(void**, void**, ...);
#endif

namespace machlator::frameworks {
namespace {

constexpr const char* kTag = "MLR_NET";
using Clock = std::chrono::steady_clock;

enum CurlCode : int {
    kOk = 0,
    kUnsupportedProtocol = 1,
    kFailedInit = 2,
    kUrlMalformat = 3,
    kNotBuiltIn = 4,
    kCouldntResolveHost = 6,
    kCouldntConnect = 7,
    kHttpReturnedError = 22,
    kWriteError = 23,
    kReadError = 26,
    kOutOfMemory = 27,
    kOperationTimedout = 28,
    kSslConnectError = 35,
    kAbortedByCallback = 42,
    kBadFunctionArgument = 43,
    kTooManyRedirects = 47,
    kUnknownOption = 48,
    kGotNothing = 52,
    kRecvError = 56,
    kPeerFailedVerification = 60,
    kFilesizeExceeded = 63,
};
const char* code_text(int code) {
    switch (code) {
        case kOk: return "No error";
        case kUnsupportedProtocol: return "Unsupported protocol";
        case kFailedInit: return "Failed initialization";
        case kUrlMalformat: return "URL using bad/illegal format or missing URL";
        case kNotBuiltIn: return "A requested feature, protocol or option was not found built-in in this libcurl";
        case kCouldntResolveHost: return "Couldn't resolve host name";
        case kCouldntConnect: return "Couldn't connect to server";
        case kHttpReturnedError: return "HTTP response code said error";
        case kWriteError: return "Failed writing received data to disk/application";
        case kReadError: return "Failed to open/read local data from file/application";
        case kOutOfMemory: return "Out of memory";
        case kOperationTimedout: return "Timeout was reached";
        case kSslConnectError: return "SSL connect error";
        case kAbortedByCallback: return "Operation was aborted by an application callback";
        case kBadFunctionArgument: return "A libcurl function was given a bad argument";
        case kTooManyRedirects: return "Number of redirects hit maximum amount";
        case kUnknownOption: return "An unknown option was passed in to libcurl";
        case kGotNothing: return "Server returned nothing (no headers, no data)";
        case kRecvError: return "Failure when receiving data from the peer";
        case kPeerFailedVerification: return "SSL peer certificate or SSH remote key was not OK";
        case kFilesizeExceeded: return "Maximum file size exceeded";
        default: return "Unknown error";
    }
}
int code_of_host_error(int nsurl_error) {
    switch (nsurl_error) {
        case 0: return kOk;
        case -1001: return kOperationTimedout;
        case -1002: return kUnsupportedProtocol;
        case -1003: return kCouldntResolveHost;
        case -1004: case -1009: case -1022: return kCouldntConnect;
        case -1011: return kGotNothing;
        case -1200: return kSslConnectError;
        case -1202: return kPeerFailedVerification;
        default: return kRecvError;
    }
}

bool first_time(const std::string& what) {
    static std::mutex s_mtx;
    static std::set<std::string> s_seen;
    std::lock_guard lock(s_mtx);
    return s_seen.size() < 256 && s_seen.insert(what).second;
}

// ---- The structures a game may read itself ---------------------------------------------------------------------------
struct CurlSlist {
    char* data;
    CurlSlist* next;
};
struct CurlMsg {
    int msg;  // CURLMSG_DONE = 1
    void* easy;
    union {
        void* whatever;
        int result;
    } data;
};
struct FormPart {  // struct curl_httppost: `next` is its first field; the rest is this runtime's
    FormPart* next = nullptr;
    std::string name, content, file, filename, content_type;
    std::vector<std::string> headers;
    bool is_file = false;
};

// ---- URLs -------------------------------------------------------------------------------------------------------------
bool is_http_url(std::string_view url) {
    const auto starts = [&](std::string_view p) {
        return url.size() > p.size() && net::header_name_equal(url.substr(0, p.size()), p);
    };
    return starts("http://") || starts("https://");
}
// "/a/b/../c" -> "/a/c" (RFC 3986, 5.2.4).
std::string without_dots(const std::string& path) {
    std::vector<std::string> parts;
    bool folder = false;  // the path ends in a folder
    for (size_t at = 1; at <= path.size();) {
        const size_t end = std::min(path.find('/', at), path.size());
        const std::string part = path.substr(at, end - at);
        folder = part.empty() || part == "." || part == "..";
        if (part == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (part != "." && !(part.empty() && end == path.size())) {
            parts.push_back(part);
        }
        at = end + 1;
    }
    std::string out;
    for (const std::string& p : parts) out += "/" + p;
    return out.empty() || folder ? out + "/" : out;
}
// A Location header against the URL it came from.
std::string resolve_location(const std::string& base, const std::string& loc) {
    const size_t colon = loc.find(':');
    if (colon != std::string::npos && loc.compare(colon, 3, "://") == 0 && loc.find('/') == colon + 1) return loc;
    const size_t scheme_end = base.find("://");
    if (scheme_end == std::string::npos) return loc;
    if (loc.compare(0, 2, "//") == 0) return base.substr(0, scheme_end + 1) + loc;
    size_t path = base.find_first_of("/?#", scheme_end + 3);
    if (path == std::string::npos) path = base.size();
    const std::string origin = base.substr(0, path);
    if (!loc.empty() && loc[0] == '/') return origin + loc;
    std::string rest = base.substr(path, base.find_first_of("?#", path) - path);
    if (!loc.empty() && loc[0] == '?') return origin + (rest.empty() ? "/" : rest) + loc;
    const size_t slash = rest.rfind('/');
    rest = slash == std::string::npos ? "/" : rest.substr(0, slash + 1);
    const size_t query = std::min(loc.find_first_of("?#"), loc.size());
    return origin + without_dots(rest + loc.substr(0, query)) + loc.substr(query);
}
std::string base64(std::string_view in) {
    static const char* const kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < in.size(); i += 3) {
        uint32_t v = static_cast<uint8_t>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<uint8_t>(in[i + 1]) << 8;
        if (i + 2 < in.size()) v |= static_cast<uint8_t>(in[i + 2]);
        out += kAlphabet[v >> 18];
        out += kAlphabet[(v >> 12) & 63];
        out += i + 1 < in.size() ? kAlphabet[(v >> 6) & 63] : '=';
        out += i + 2 < in.size() ? kAlphabet[v & 63] : '=';
    }
    return out;
}

// ---- The easy handle --------------------------------------------------------------------------------------------------
using DataFn = size_t (*)(char* p, size_t size, size_t n, void* user);
using ProgressFn = int (*)(void* user, double dltotal, double dlnow, double ultotal, double ulnow);
using XferInfoFn = int (*)(void* user, int64_t dltotal, int64_t dlnow, int64_t ultotal, int64_t ulnow);

struct Options {
    std::string url, range, user_agent, referer, cookie, custom_request, user_password;
    bool has_user_agent = false;
    std::string user, password;
    const CurlSlist* headers = nullptr;  // the game's, alive until the transfer is over (libcurl's rule)
    const FormPart* form = nullptr;
    const char* post_fields = nullptr;   // the game's, unless copied
    std::string post_copy;
    bool post_copied = false;
    int64_t post_size = -1;
    int64_t in_size = -1;
    int64_t resume_from = 0;
    int64_t max_size = 0;
    long timeout_ms = 0, connect_timeout_ms = 0;
    long max_redirects = 30;
    long post_redir = 0;
    bool post = false, upload = false, nobody = false, http_get = false;
    bool follow = false, fail_on_error = false, header_in_body = false, no_progress = true, want_filetime = false;
    DataFn write = nullptr, header = nullptr, read = nullptr;
    void *write_data = nullptr, *header_data = nullptr, *read_data = nullptr, *progress_data = nullptr;
    ProgressFn progress = nullptr;
    XferInfoFn xferinfo = nullptr;
    char* error_buffer = nullptr;
    void* private_data = nullptr;
};

struct Info {  // what curl_easy_getinfo answers about the last transfer
    long status = 0, redirects = 0, header_size = 0, filetime = -1;
    double total = 0, uploaded = 0, downloaded = 0, content_length = -1;
    std::string url, content_type, redirect_url, scheme;
};

// One transfer on its worker thread. The thread owns it together with whoever waits for it: an abandoned one ends by
// itself and its answer is dropped.
struct Transfer {
    HostHttpRequest request;
    bool follow = false;
    long max_redirects = 30, post_redir = 0;
    bool keep_method = false;  // a custom request is sent again as it is

    std::mutex mtx;
    std::condition_variable cv;
    bool done = false;
    std::function<void()> on_done;  // a multi handle's wake-up

    // The answer, read only once `done` is true.
    HostHttpResponse response;
    std::string header_text;  // the header blocks of every answer on the way, as libcurl shows them
    long redirects = 0;
    std::string redirect_url;
    bool too_many = false;
    Clock::time_point started;
};

const std::string* header_of(const HostHttpResponse& r, std::string_view name) {
    for (const auto& [k, v] : r.headers) {
        if (net::header_name_equal(k, name)) return &v;
    }
    return nullptr;
}

void run_transfer(const std::shared_ptr<Transfer>& t) {
    HostHttpRequest req = t->request;
    req.follow_redirects = false;
    HostHttpResponse resp;
    for (;;) {
        resp = HostHttpResponse{};
        host_http_request(req, resp);
        if (resp.error != 0) break;
        t->header_text += "HTTP/1.1 " + std::to_string(resp.status) + " \r\n";
        for (const auto& [k, v] : resp.headers) t->header_text += k + ": " + v + "\r\n";
        t->header_text += "\r\n";
        const bool redirect = resp.status == 301 || resp.status == 302 || resp.status == 303 || resp.status == 307 ||
                              resp.status == 308;
        const std::string* loc = redirect ? header_of(resp, "Location") : nullptr;
        if (!loc || loc->empty()) break;
        const std::string next = resolve_location(req.url, *loc);
        if (!t->follow) {
            t->redirect_url = next;
            break;
        }
        if (t->max_redirects >= 0 && t->redirects >= t->max_redirects) {
            t->too_many = true;
            t->redirect_url = next;
            break;
        }
        if (!is_http_url(next)) break;
        ++t->redirects;
        const int bit = resp.status == 301 ? 1 : resp.status == 302 ? 2 : resp.status == 303 ? 4 : 0;
        if (bit != 0 && req.method == "POST" && !t->keep_method && !(t->post_redir & bit)) {
            req.method = "GET";
            req.body.clear();
            std::erase_if(req.headers, [](const auto& h) { return net::header_name_equal(h.first, "Content-Type"); });
        } else if (resp.status == 303 && req.method != "HEAD" && req.method != "GET" && !t->keep_method) {
            req.method = "GET";
            req.body.clear();
        }
        if (net::url_host(next) != net::url_host(req.url)) {  // a sign-in is for the host it was given for
            std::erase_if(req.headers, [](const auto& h) {
                return net::header_name_equal(h.first, "Authorization") || net::header_name_equal(h.first, "Cookie");
            });
        }
        req.url = next;
    }
    if (resp.url.empty()) resp.url = req.url;
    std::function<void()> wake;
    {
        std::lock_guard lock(t->mtx);
        t->response = std::move(resp);
        t->done = true;
        wake = std::move(t->on_done);
    }
    t->cv.notify_all();
    if (wake) wake();
}

constexpr uint32_t kEasyMagic = 0x4d4c5243;  // "MLRC"
struct Multi;
struct Easy {
    uint32_t magic = kEasyMagic;
    Options o;
    Info info;
    Multi* multi = nullptr;
    std::shared_ptr<Transfer> transfer;
    int start_error = kOk;
    bool reported = false;  // its CURLMSG_DONE is in the multi handle's queue
    Clock::time_point last_progress{};
};
Easy* easy_of(void* p) {
    auto* e = static_cast<Easy*>(p);
    return e && e->magic == kEasyMagic ? e : nullptr;
}

void set_error(Easy* e, int code, const std::string& text) {
    if (code == kOk || !e->o.error_buffer) return;
    std::snprintf(e->o.error_buffer, 256, "%s", text.empty() ? code_text(code) : text.c_str());
}

// multipart/form-data out of curl_formadd's parts.
bool encode_form(const FormPart* form, std::string& type, std::vector<uint8_t>& out, std::string& why) {
    static std::mutex s_mtx;
    static std::mt19937_64 s_random{std::random_device{}()};
    char boundary[48];
    {
        std::lock_guard lock(s_mtx);
        std::snprintf(boundary, sizeof(boundary), "------------------------%016llx",
                      static_cast<unsigned long long>(s_random()));
    }
    std::string body;
    for (const FormPart* p = form; p; p = p->next) {
        body += std::string("--") + boundary + "\r\nContent-Disposition: form-data; name=\"" + p->name + "\"";
        std::string content = p->content;
        std::string filename = p->filename;
        if (!p->file.empty()) {
            std::FILE* f = std::fopen(darwin::remap_darwin_path(p->file.c_str()).c_str(), "rb");
            if (!f) {
                why = "couldn't open file \"" + p->file + "\"";
                return false;
            }
            content.clear();
            char buf[16384];
            for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) content.append(buf, n);
            std::fclose(f);
            if (p->is_file && filename.empty()) filename = p->file.substr(p->file.rfind('/') + 1);
        }
        if (!filename.empty()) body += "; filename=\"" + filename + "\"";
        body += "\r\n";
        if (!p->content_type.empty()) {
            body += "Content-Type: " + p->content_type + "\r\n";
        } else if (!filename.empty()) {
            body += "Content-Type: application/octet-stream\r\n";
        }
        for (const std::string& h : p->headers) body += h + "\r\n";
        body += "\r\n" + content + "\r\n";
    }
    body += std::string("--") + boundary + "--\r\n";
    type = std::string("multipart/form-data; boundary=") + boundary;
    out.assign(body.begin(), body.end());
    return true;
}

// The request body a read callback supplies. Called on the game's thread, before the transfer starts.
int read_body(Easy* e, int64_t size, std::vector<uint8_t>& out) {
    const Options& o = e->o;
    char buf[16384];
    while (size < 0 || static_cast<int64_t>(out.size()) < size) {
        const size_t want = size < 0 ? sizeof(buf) : std::min<size_t>(sizeof(buf), static_cast<size_t>(size) - out.size());
        size_t n = 0;
        if (o.read) {
            n = o.read(buf, 1, want, o.read_data);
        } else if (o.read_data) {
            n = std::fread(buf, 1, want, static_cast<std::FILE*>(o.read_data));
        }
        if (n == 0x10000000) return kAbortedByCallback;  // CURL_READFUNC_ABORT
        if (n > want) return kReadError;                 // CURL_READFUNC_PAUSE too: there is nothing to resume
        if (n == 0) break;
        out.insert(out.end(), buf, buf + n);
    }
    return kOk;
}

int build_request(Easy* e, Transfer& t, std::string& why) {
    const Options& o = e->o;
    HostHttpRequest& r = t.request;
    r.url = o.url;
    if (r.url.empty()) return kUrlMalformat;
    if (r.url.find("://") == std::string::npos) r.url = "http://" + r.url;  // as libcurl guesses
    if (!is_http_url(r.url)) {
        why = "Protocol \"" + r.url.substr(0, r.url.find("://")) + "\" not supported or disabled in libcurl";
        return kUnsupportedProtocol;
    }
    const auto set = [&](const char* name, std::string value) {
        for (auto& [k, v] : r.headers) {
            if (net::header_name_equal(k, name)) return;  // the game's own line wins
        }
        r.headers.emplace_back(name, std::move(value));
    };
    std::set<std::string> removed;
    for (const CurlSlist* h = o.headers; h; h = h->next) {
        const std::string line = h->data ? h->data : "";
        const size_t colon = line.find_first_of(":;");
        if (colon == std::string::npos || colon == 0) continue;
        const std::string name = line.substr(0, colon);
        const size_t from = line.find_first_not_of(" \t", colon + 1);
        if (from == std::string::npos) {
            if (line[colon] == ';') r.headers.emplace_back(name, "");  // "Name;": the header without a value
            else removed.insert(net::canonical_header_name(name));     // "Name:": not sent at all
            continue;
        }
        if (line[colon] == ':') r.headers.emplace_back(name, line.substr(from, line.find_last_not_of(" \t\r\n") + 1 - from));
    }
    if (!removed.count("Accept")) set("Accept", "*/*");
    if (o.has_user_agent) set("User-Agent", o.user_agent);
    if (!o.referer.empty()) set("Referer", o.referer);
    if (!o.cookie.empty()) set("Cookie", o.cookie);
    std::string login = o.user_password;
    if (login.empty() && !o.user.empty()) login = o.user + ":" + o.password;
    if (!login.empty()) set("Authorization", "Basic " + base64(login));
    if (!o.range.empty()) set("Range", "bytes=" + o.range);
    else if (o.resume_from > 0 && !o.upload) set("Range", "bytes=" + std::to_string(o.resume_from) + "-");

    r.method = "GET";
    if (o.nobody) {
        r.method = "HEAD";
    } else if (o.upload) {
        r.method = "PUT";
        if (const int code = read_body(e, o.in_size, r.body); code != kOk) return code;
    } else if (o.form) {
        r.method = "POST";
        std::string type;
        if (!encode_form(o.form, type, r.body, why)) return kReadError;
        std::erase_if(r.headers, [](const auto& h) { return net::header_name_equal(h.first, "Content-Type"); });
        r.headers.emplace_back("Content-Type", type);
    } else if (o.post) {
        r.method = "POST";
        const char* fields = o.post_copied ? o.post_copy.data() : o.post_fields;
        if (fields) {
            const size_t n = o.post_copied ? o.post_copy.size()
                             : o.post_size >= 0 ? static_cast<size_t>(o.post_size) : std::strlen(fields);
            r.body.assign(fields, fields + n);
        } else if (o.read || o.read_data) {
            if (const int code = read_body(e, o.post_size, r.body); code != kOk) return code;
        }
        if (!removed.count("Content-Type")) set("Content-Type", "application/x-www-form-urlencoded");
    }
    if (!o.custom_request.empty()) {
        r.method = o.custom_request;
        t.keep_method = true;
    }
    // One limit for the host: the whole transfer's, or the connection's when only that is set (kept at a minute or
    // more, since the host applies it to every read as well).
    r.timeout_ms = static_cast<int>(o.timeout_ms > 0 ? std::min<long>(o.timeout_ms, 600000)
                                                     : std::clamp<long>(o.connect_timeout_ms, 60000, 600000));
    t.follow = o.follow;
    t.max_redirects = o.max_redirects;
    t.post_redir = o.post_redir;
    return kOk;
}

// Starts the transfer; on_done is called from its thread when the answer is there.
int start(Easy* e, std::function<void()> on_done) {
    auto t = std::make_shared<Transfer>();
    e->info = Info{};
    e->info.url = e->o.url;
    if (e->o.error_buffer) e->o.error_buffer[0] = '\0';
    std::string why;
    if (const int code = build_request(e, *t, why); code != kOk) {
        set_error(e, code, why);
        return code;
    }
    e->info.uploaded = static_cast<double>(t->request.body.size());
    t->request.progress = std::make_shared<HostHttpProgress>();
    t->on_done = std::move(on_done);
    t->started = Clock::now();
    e->last_progress = t->started;
    e->transfer = t;
    std::thread([t] {
        pthread_setname_np(pthread_self(), "mlr-curl");
        run_transfer(t);
    }).detach();
    return kOk;
}

// The game's progress callback; false = it wants the transfer stopped.
bool report_progress(Easy* e, int64_t total, int64_t now) {
    const Options& o = e->o;
    if (o.no_progress) return true;
    const auto up = static_cast<int64_t>(e->info.uploaded);
    if (o.xferinfo) return o.xferinfo(o.progress_data, total, now, up, up) == 0;
    if (o.progress) {
        return o.progress(o.progress_data, static_cast<double>(total), static_cast<double>(now),
                          static_cast<double>(up), static_cast<double>(up)) == 0;
    }
    return true;
}

// Hands `n` bytes to a write or header callback in the pieces libcurl makes (CURL_MAX_WRITE_SIZE).
bool deliver(DataFn fn, void* user, const char* p, size_t n) {
    while (n > 0) {
        const size_t part = std::min<size_t>(n, 16384);
        const size_t took = fn ? fn(const_cast<char*>(p), 1, part, user)
                               : std::fwrite(p, 1, part, user ? static_cast<std::FILE*>(user) : stdout);
        if (took != part) {
            if (took == 0x10000001 && first_time("CURL_WRITEFUNC_PAUSE")) {
                MLR_LOGW(kTag, "libcurl: a write callback asked to pause: not supported, the transfer fails");
            }
            return false;
        }
        p += part;
        n -= part;
    }
    return true;
}

// The answer of a finished transfer to the game's callbacks, on the thread that drives the handle.
int finish(Easy* e) {
    const std::shared_ptr<Transfer> t = std::move(e->transfer);
    e->transfer.reset();
    const Options& o = e->o;
    HostHttpResponse& r = t->response;
    Info& info = e->info;
    info.total = std::chrono::duration<double>(Clock::now() - t->started).count();
    info.url = r.url;
    info.redirects = t->redirects;
    info.redirect_url = t->redirect_url;
    info.scheme = net::header_name_equal(std::string_view(r.url).substr(0, 6), "https:") ? "HTTPS" : "HTTP";
    if (r.error != 0) {
        const int code = code_of_host_error(r.error);
        set_error(e, code, r.message);
        return code;
    }
    info.status = r.status;
    info.header_size = static_cast<long>(t->header_text.size());
    if (const std::string* v = header_of(r, "Content-Type")) info.content_type = *v;
    if (const std::string* v = header_of(r, "Content-Length")) info.content_length = std::strtod(v->c_str(), nullptr);
    else if (!r.body.empty()) info.content_length = static_cast<double>(r.body.size());
    if (const std::string* v = header_of(r, "Last-Modified"); v && o.want_filetime) {
        tm when{};
        if (strptime(v->c_str(), "%a, %d %b %Y %H:%M:%S", &when)) info.filetime = static_cast<long>(timegm(&when));
    }
    // Headers one line a call; a game that gave only a header destination gets them through its write callback.
    if (o.header || o.header_data || o.header_in_body) {
        const std::string& text = t->header_text;
        for (size_t at = 0; at < text.size();) {
            const size_t end = std::min(text.find("\r\n", at), text.size() - 2) + 2;
            if ((o.header || o.header_data) && !deliver(o.header ? o.header : o.write, o.header_data, &text[at], end - at)) {
                set_error(e, kWriteError, "Failed writing header");
                return kWriteError;
            }
            if (o.header_in_body && !deliver(o.write, o.write_data, &text[at], end - at)) {
                set_error(e, kWriteError, "");
                return kWriteError;
            }
            at = end;
        }
    }
    if (t->too_many) {
        set_error(e, kTooManyRedirects, "Maximum (" + std::to_string(t->max_redirects) + ") redirects followed");
        return kTooManyRedirects;
    }
    if (o.fail_on_error && r.status >= 400) {
        set_error(e, kHttpReturnedError, "The requested URL returned error: " + std::to_string(r.status));
        return kHttpReturnedError;
    }
    if (o.max_size > 0 && static_cast<int64_t>(r.body.size()) > o.max_size) {
        set_error(e, kFilesizeExceeded, "");
        return kFilesizeExceeded;
    }
    const auto total = static_cast<int64_t>(r.body.size());
    constexpr size_t kStep = 1u << 20;
    for (size_t at = 0; at < r.body.size(); at += kStep) {
        const size_t n = std::min(kStep, r.body.size() - at);
        if (!deliver(o.write, o.write_data, reinterpret_cast<const char*>(r.body.data()) + at, n)) {
            set_error(e, kWriteError, "Failure writing output to destination");
            return kWriteError;
        }
        info.downloaded = static_cast<double>(at + n);
        if (!report_progress(e, total, static_cast<int64_t>(at + n))) {
            set_error(e, kAbortedByCallback, "Callback aborted");
            return kAbortedByCallback;
        }
    }
    if (r.body.empty() && !report_progress(e, 0, 0)) return kAbortedByCallback;
    return kOk;
}

// What a running transfer needs from the game's thread now and then: its progress call and its time limit. kOk = go on.
// The progress is what the host has read so far (the bytes themselves reach the write callback when the answer is
// complete, in finish()). Up to 0.4.5 it was 0 of 0 until the end: Path of Exile's updater, which shows its download
// from these calls, stood at 0 for all of its 63 MB and then jumped to the end.
int tend(Easy* e) {
    const auto now = Clock::now();
    if (e->o.timeout_ms > 0 && now - e->transfer->started > std::chrono::milliseconds(e->o.timeout_ms)) {
        set_error(e, kOperationTimedout, "Operation timed out after " + std::to_string(e->o.timeout_ms) + " milliseconds");
        return kOperationTimedout;
    }
    if (now - e->last_progress > std::chrono::milliseconds(200)) {
        e->last_progress = now;
        int64_t total = 0, got = 0;
        if (const auto& p = e->transfer->request.progress) {
            total = std::max<int64_t>(p->expected.load(std::memory_order_relaxed), 0);
            got = p->received.load(std::memory_order_relaxed);
            // All of it only once the write callback has had it (finish): a game may take "now == total" for done.
            if (total > 0) got = std::min(got, total - 1);
            e->info.downloaded = static_cast<double>(got);
            if (total > 0) e->info.content_length = static_cast<double>(total);
        }
        if (!report_progress(e, total, got)) {
            set_error(e, kAbortedByCallback, "Callback aborted");
            return kAbortedByCallback;
        }
    }
    return kOk;
}

void* easy_init() { return new Easy(); }
void easy_cleanup(void* h);
void easy_reset(void* h) {
    if (Easy* e = easy_of(h)) e->o = Options{};
}
void* easy_duphandle(void* h) {
    Easy* e = easy_of(h);
    if (!e) return nullptr;
    auto* copy = new Easy();
    copy->o = e->o;
    return copy;
}
int easy_perform(void* h) {
    Easy* e = easy_of(h);
    if (!e) return kBadFunctionArgument;
    if (e->multi) return kFailedInit;
    if (const int code = start(e, nullptr); code != kOk) return code;
    const std::shared_ptr<Transfer> t = e->transfer;
    for (;;) {
        {
            std::unique_lock lock(t->mtx);
            if (t->cv.wait_for(lock, std::chrono::milliseconds(50), [&] { return t->done; })) break;
        }
        if (const int code = tend(e); code != kOk) {
            e->transfer.reset();  // the worker ends on its own
            e->info.total = std::chrono::duration<double>(Clock::now() - t->started).count();
            return code;
        }
    }
    return finish(e);
}
const char* easy_strerror(int code) { return code_text(code); }
int easy_pause(void* h, int) { return easy_of(h) ? kOk : kBadFunctionArgument; }

// ---- The multi handle -------------------------------------------------------------------------------------------------
struct Multi {
    // Shared with the workers' wake-ups, which may come after the handle is gone.
    struct Wake {
        std::mutex mtx;
        std::condition_variable cv;
        uint64_t count = 0;
        void signal() {
            {
                std::lock_guard lock(mtx);
                ++count;
            }
            cv.notify_all();
        }
    };
    std::vector<Easy*> handles;
    std::deque<CurlMsg> messages;
    CurlMsg current{};  // what curl_multi_info_read returned last: valid until the next call
    std::shared_ptr<Wake> wake = std::make_shared<Wake>();
    uint64_t seen = 0;  // wake-ups already answered
    long max_connections = 16;
};

void multi_report(Multi* m, Easy* e, int code) {
    CurlMsg msg{};
    msg.msg = 1;
    msg.easy = e;
    msg.data.result = code;
    m->messages.push_back(msg);
    e->reported = true;
}
long multi_running(const Multi* m) {
    return static_cast<long>(std::count_if(m->handles.begin(), m->handles.end(), [](const Easy* e) { return !e->reported; }));
}
void* multi_init() { return new Multi(); }
int multi_add_handle(Multi* m, void* h) {
    Easy* e = easy_of(h);
    if (!m) return 1;             // CURLM_BAD_HANDLE
    if (!e) return 2;             // CURLM_BAD_EASY_HANDLE
    if (e->multi) return 7;       // CURLM_ADDED_ALREADY
    e->multi = m;
    e->reported = false;
    e->transfer.reset();
    m->handles.push_back(e);
    return 0;
}
int multi_remove_handle(Multi* m, void* h) {
    Easy* e = easy_of(h);
    if (!m) return 1;
    if (!e) return 2;
    if (e->multi != m) return 0;
    e->multi = nullptr;
    e->transfer.reset();
    std::erase(m->handles, e);
    std::erase_if(m->messages, [&](const CurlMsg& msg) { return msg.easy == e; });
    return 0;
}
int multi_perform(Multi* m, int* running) {
    if (!m) return 1;
    {
        std::lock_guard lock(m->wake->mtx);
        m->seen = m->wake->count;
    }
    long active = 0;
    // By index: a callback may add or remove handles.
    for (size_t i = 0; i < m->handles.size(); ++i) {
        Easy* e = m->handles[i];
        if (e->reported || !e->transfer) continue;
        bool done;
        {
            std::lock_guard lock(e->transfer->mtx);
            done = e->transfer->done;
        }
        int code = kOk;
        if (done) {
            code = finish(e);
        } else {
            code = tend(e);
            if (code == kOk) {
                ++active;
                continue;
            }
            e->transfer.reset();
        }
        if (e->multi == m) multi_report(m, e, code);
    }
    for (size_t i = 0; i < m->handles.size() && active < m->max_connections; ++i) {
        Easy* e = m->handles[i];
        if (e->reported || e->transfer) continue;
        const int code = start(e, [wake = m->wake] { wake->signal(); });
        if (code == kOk) ++active;
        else if (e->multi == m) multi_report(m, e, code);
    }
    if (running) *running = static_cast<int>(multi_running(m));
    return 0;
}
CurlMsg* multi_info_read(Multi* m, int* left) {
    if (left) *left = 0;
    if (!m || m->messages.empty()) return nullptr;
    m->current = m->messages.front();
    m->messages.pop_front();
    if (left) *left = static_cast<int>(m->messages.size());
    return &m->current;
}
// struct curl_waitfd {curl_socket_t fd; short events; short revents;}: events 1 = in, 2 = priority, 4 = out.
struct WaitFd {
    int fd;
    short events, revents;
};
int multi_wait(Multi* m, WaitFd* extra, unsigned n_extra, int timeout_ms, int* numfds) {
    if (numfds) *numfds = 0;
    if (!m) return 1;
    const auto until = Clock::now() + std::chrono::milliseconds(std::max(timeout_ms, 0));
    std::vector<pollfd> fds;
    for (unsigned i = 0; extra && i < n_extra; ++i) {
        fds.push_back({extra[i].fd,
                       static_cast<short>((extra[i].events & 1 ? POLLIN : 0) | (extra[i].events & 2 ? POLLPRI : 0) |
                                          (extra[i].events & 4 ? POLLOUT : 0)), 0});
    }
    const bool idle = multi_running(m) == 0 && fds.empty();
    for (;;) {
        int ready = 0;
        if (!fds.empty() && ::poll(fds.data(), fds.size(), 0) > 0) {
            for (size_t i = 0; i < fds.size(); ++i) {
                const short r = fds[i].revents;
                extra[i].revents = static_cast<short>((r & POLLIN ? 1 : 0) | (r & POLLPRI ? 2 : 0) | (r & POLLOUT ? 4 : 0));
                if (r) ++ready;
            }
        }
        std::unique_lock lock(m->wake->mtx);
        if (m->wake->count != m->seen) ++ready;
        if (ready > 0) {
            m->seen = m->wake->count;
            if (numfds) *numfds = ready;
            return 0;
        }
        const auto now = Clock::now();
        if (idle || now >= until) return 0;
        // Extra descriptors are looked at every few milliseconds; a finished transfer wakes at once.
        const auto step = fds.empty() ? until : std::min(until, now + std::chrono::milliseconds(5));
        m->wake->cv.wait_until(lock, step, [&] { return m->wake->count != m->seen; });
    }
}
int multi_poll(Multi* m, WaitFd* extra, unsigned n_extra, int timeout_ms, int* numfds) {
    if (m && multi_running(m) == 0 && !n_extra) {  // unlike curl_multi_wait it waits with nothing to wait for
        if (numfds) *numfds = 0;
        std::unique_lock lock(m->wake->mtx);
        m->wake->cv.wait_for(lock, std::chrono::milliseconds(std::max(timeout_ms, 0)), [&] { return m->wake->count != m->seen; });
        m->seen = m->wake->count;
        return 0;
    }
    return multi_wait(m, extra, n_extra, timeout_ms, numfds);
}
int multi_wakeup(Multi* m) {
    if (!m) return 1;
    m->wake->signal();
    return 0;
}
// There is no socket of the game's to watch: max_fd -1, for which libcurl's manual says to wait a little and call
// curl_multi_perform again.
int multi_fdset(Multi* m, void*, void*, void*, int* max_fd) {
    if (max_fd) *max_fd = -1;
    return m ? 0 : 1;
}
int multi_timeout(Multi* m, long* ms) {
    if (!m) return 1;
    if (ms) {
        *ms = -1;
        for (const Easy* e : m->handles) {
            if (e->reported) continue;
            bool ready = !e->transfer;
            if (!ready) {
                std::lock_guard lock(e->transfer->mtx);
                ready = e->transfer->done;
            }
            *ms = ready ? 0 : *ms < 0 ? 10 : *ms;
            if (ready) break;
        }
    }
    return 0;
}
int multi_cleanup(Multi* m) {
    if (!m) return 1;
    for (Easy* e : m->handles) {
        e->multi = nullptr;
        e->transfer.reset();
    }
    delete m;
    return 0;
}
const char* multi_strerror(int code) {
    switch (code) {
        case -1: return "Please call curl_multi_perform() soon";
        case 0: return "No error";
        case 1: return "Invalid multi handle";
        case 2: return "Invalid easy handle";
        case 3: return "Out of memory";
        case 4: return "Internal error";
        case 5: return "Invalid socket argument";
        case 6: return "Unknown option";
        case 7: return "The easy handle is already added to a multi handle";
        default: return "Unknown error";
    }
}

void easy_cleanup(void* h) {
    Easy* e = easy_of(h);
    if (!e) return;
    if (e->multi) multi_remove_handle(e->multi, e);
    e->magic = 0;
    delete e;
}

// ---- Lists, strings, the share handle ---------------------------------------------------------------------------------
CurlSlist* slist_append(CurlSlist* list, const char* text) {
    if (!text) return nullptr;
    auto* n = static_cast<CurlSlist*>(std::malloc(sizeof(CurlSlist)));
    char* copy = strdup(text);
    if (!n || !copy) {
        std::free(n);
        std::free(copy);
        return nullptr;
    }
    n->data = copy;
    n->next = nullptr;
    if (!list) return n;
    CurlSlist* last = list;
    while (last->next) last = last->next;
    last->next = n;
    return list;
}
void slist_free_all(CurlSlist* list) {
    while (list) {
        CurlSlist* next = list->next;
        std::free(list->data);
        std::free(list);
        list = next;
    }
}
char* easy_escape(void*, const char* s, int length) {
    if (!s || length < 0) return nullptr;
    const std::string_view in(s, length ? static_cast<size_t>(length) : std::strlen(s));
    std::string out;
    for (const char c : in) {
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '.' ||
            c == '_' || c == '~') {
            out += c;
        } else {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%%%02X", static_cast<uint8_t>(c));
            out += hex;
        }
    }
    return strdup(out.c_str());
}
char* easy_unescape(void*, const char* s, int length, int* out_length) {
    if (!s || length < 0) return nullptr;
    const std::string_view in(s, length ? static_cast<size_t>(length) : std::strlen(s));
    const auto hex = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    auto* out = static_cast<char*>(std::malloc(in.size() + 1));
    if (!out) return nullptr;
    size_t n = 0;
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] == '%' && i + 2 < in.size() && hex(in[i + 1]) >= 0 && hex(in[i + 2]) >= 0) {
            out[n++] = static_cast<char>(hex(in[i + 1]) * 16 + hex(in[i + 2]));
            i += 2;
        } else {
            out[n++] = in[i];
        }
    }
    out[n] = '\0';
    if (out_length) *out_length = static_cast<int>(n);
    return out;
}

void* share_init() { return new uint64_t(0); }
int share_cleanup(uint64_t* share) {
    if (!share) return 3;  // CURLSHE_INVALID
    delete share;
    return 0;
}

void formfree(FormPart* form) {
    while (form) {
        FormPart* next = form->next;
        delete form;
        form = next;
    }
}

}  // namespace

// ---- The variadic calls -----------------------------------------------------------------------------------------------
extern "C" int mlr_curl_easy_setopt_arg(void* h, int option, uint64_t arg) {
    Easy* e = easy_of(h);
    if (!e) return kBadFunctionArgument;
    Options& o = e->o;
    const auto number = static_cast<int64_t>(arg);  // the long and curl_off_t options
    void* const pointer = reinterpret_cast<void*>(arg);
    const char* const text = static_cast<const char*>(pointer);
    const auto str = [&] { return std::string(text ? text : ""); };
    switch (option) {
        case 10001: o.write_data = pointer; break;
        case 10002: o.url = str(); break;
        case 10005: o.user_password = str(); break;
        case 10173: o.user = str(); break;
        case 10174: o.password = str(); break;
        case 10007: o.range = str(); break;
        case 10009: o.read_data = pointer; break;
        case 10010: o.error_buffer = static_cast<char*>(pointer); break;
        case 20011: o.write = reinterpret_cast<DataFn>(arg); break;
        case 20012: o.read = reinterpret_cast<DataFn>(arg); break;
        case 13: o.timeout_ms = static_cast<long>(number) * 1000; break;
        case 155: o.timeout_ms = static_cast<long>(number); break;
        case 78: o.connect_timeout_ms = static_cast<long>(number) * 1000; break;
        case 156: o.connect_timeout_ms = static_cast<long>(number); break;
        case 14: case 30115: o.in_size = number; break;
        case 10015:  // CURLOPT_POSTFIELDS: the game's memory; NULL with a size of 0 is an empty post
            o.post_fields = text;
            o.post_copied = false;
            o.post = true;
            break;
        case 10165:  // CURLOPT_COPYPOSTFIELDS: copied now, as many bytes as the size set before says
            o.post_copy = text ? (o.post_size >= 0 ? std::string(text, static_cast<size_t>(o.post_size)) : std::string(text)) : "";
            o.post_copied = text != nullptr;
            o.post_fields = nullptr;
            o.post = true;
            break;
        case 60: case 30120: o.post_size = number; break;
        case 10016: o.referer = str(); break;
        case 10018: o.user_agent = str(); o.has_user_agent = text != nullptr; break;
        case 21: case 30116: o.resume_from = number; break;
        case 114: case 30117: o.max_size = number; break;
        case 10022: o.cookie = str(); break;
        case 10023: o.headers = static_cast<const CurlSlist*>(pointer); break;
        case 10024:
            o.form = static_cast<const FormPart*>(pointer);
            if (o.form) o.nobody = o.upload = false;
            break;
        case 20079: o.header = reinterpret_cast<DataFn>(arg); break;
        case 10029: o.header_data = pointer; break;
        case 10036: o.custom_request = str(); break;
        case 42: o.header_in_body = number != 0; break;
        case 43: o.no_progress = number != 0; break;
        case 44: o.nobody = number != 0; break;
        case 45: o.fail_on_error = number != 0; break;
        case 46: case 54:  // CURLOPT_UPLOAD / PUT
            o.upload = number != 0;
            if (o.upload) o.nobody = o.post = false;
            break;
        case 47:
            o.post = number != 0;
            if (o.post) o.nobody = o.upload = false;
            break;
        case 80:  // CURLOPT_HTTPGET
            if (number) {
                o.nobody = o.upload = o.post = false;
                o.form = nullptr;
            }
            break;
        case 52: o.follow = number != 0; break;
        case 68: o.max_redirects = static_cast<long>(number); break;
        case 161: o.post_redir = static_cast<long>(number); break;
        case 69: o.want_filetime = number != 0; break;
        case 20056: o.progress = reinterpret_cast<ProgressFn>(arg); break;
        case 20219: o.xferinfo = reinterpret_cast<XferInfoFn>(arg); break;
        case 10057: o.progress_data = pointer; break;
        case 10103: o.private_data = pointer; break;
        // Nothing to do for these here, and nothing is lost: connection reuse, names, buffers, signals, HTTP version,
        // content decoding (the host asks for gzip and unpacks it), logging.
        case 41: case 53: case 58: case 71: case 74: case 75: case 84: case 92: case 98: case 99: case 102: case 113:
        case 121: case 136: case 178: case 213: case 214: case 215: case 216: case 225: case 226: case 237: case 244:
        case 10102: case 10100: case 10037: case 10104: case 107: case 32: case 19: case 20: case 181: case 182:
        case 10318: case 10319: case 10083: case 157: case 158: case 227: case 30145: case 30146: case 20148: case 10149:
            break;
        case 64: case 81:  // CURLOPT_SSL_VERIFYPEER / VERIFYHOST
            if (number == 0 && first_time("verify off")) {
                MLR_LOGI(kTag, "libcurl: the game turns a certificate check off (option %d): it is done all the same", option);
            }
            break;
        // What the game relies on for safety or cannot do without is refused, as a libcurl built without it does.
        case 10230:  // CURLOPT_PINNEDPUBLICKEY
        case 20108:  // CURLOPT_SSL_CTX_FUNCTION
        case 10109:
        case 10025: case 10087: case 10086: case 10026:  // client certificate and key
            if (first_time("refused " + std::to_string(option))) {
                MLR_LOGW(kTag, "libcurl: option %d (certificate pinning, TLS context or client certificate) is not "
                         "available: CURLE_NOT_BUILT_IN", option);
            }
            return kNotBuiltIn;
        default:
            if (first_time("option " + std::to_string(option))) {
                MLR_LOGW(kTag, "libcurl: option %d has no effect here (value 0x%llx)", option,
                         static_cast<unsigned long long>(arg));
            }
            break;
    }
    return kOk;
}

extern "C" int mlr_curl_getinfo_arg(void* h, int what, void* out) {
    Easy* e = easy_of(h);
    if (!e || !out) return kBadFunctionArgument;
    const Info& i = e->info;
    const int id = what & 0xfffff;
    const auto speed = [&](double bytes) { return i.total > 0 ? bytes / i.total : 0.0; };
    switch (what & 0xf00000) {
        case 0x100000: {  // char*
            const char* s = nullptr;
            switch (id) {
                case 1: s = i.url.c_str(); break;
                case 18: s = i.content_type.empty() ? nullptr : i.content_type.c_str(); break;
                case 21: s = static_cast<const char*>(e->o.private_data); break;
                case 31: s = i.redirect_url.empty() ? nullptr : i.redirect_url.c_str(); break;
                case 32: case 41: s = ""; break;  // addresses: not known here
                case 49: s = i.scheme.empty() ? nullptr : i.scheme.c_str(); break;
                default: break;
            }
            *static_cast<const char**>(out) = s;
            break;
        }
        case 0x200000: {
            long v = 0;
            switch (id) {
                case 2: v = i.status; break;
                case 11: v = i.header_size; break;
                case 14: v = i.filetime; break;
                case 20: v = i.redirects; break;
                case 29: v = -1; break;               // CURLINFO_LASTSOCKET: none of the game's
                case 46: v = 2; break;                // CURL_HTTP_VERSION_1_1
                case 48: v = i.scheme == "HTTPS" ? 2 : i.scheme == "HTTP" ? 1 : 0; break;
                default: break;
            }
            *static_cast<long*>(out) = v;
            break;
        }
        case 0x300000: {
            double v = 0;
            switch (id) {
                case 3: case 17: v = i.total; break;
                case 7: v = i.uploaded; break;
                case 8: v = i.downloaded; break;
                case 9: v = speed(i.downloaded); break;
                case 10: v = speed(i.uploaded); break;
                case 15: v = i.content_length; break;
                case 16: v = i.uploaded > 0 ? i.uploaded : -1; break;
                default: break;
            }
            *static_cast<double*>(out) = v;
            break;
        }
        case 0x400000: *static_cast<void**>(out) = nullptr; break;  // lists and TLS data: none
        case 0x500000: *static_cast<int*>(out) = -1; break;         // CURLINFO_ACTIVESOCKET: CURL_SOCKET_BAD
        case 0x600000: {
            double v = 0;
            switch (id) {
                case 7: v = i.uploaded; break;
                case 8: v = i.downloaded; break;
                case 9: v = speed(i.downloaded); break;
                case 10: v = speed(i.uploaded); break;
                case 14: v = static_cast<double>(i.filetime); break;
                case 15: v = i.content_length; break;
                case 16: v = i.uploaded > 0 ? i.uploaded : -1; break;
                case 50: case 54: v = i.total * 1e6; break;
                default: break;
            }
            *static_cast<int64_t*>(out) = static_cast<int64_t>(v);
            break;
        }
        default: return kUnknownOption;
    }
    return kOk;
}

extern "C" int mlr_curl_multi_setopt_arg(void* h, int option, uint64_t arg) {
    auto* m = static_cast<Multi*>(h);
    if (!m) return 1;
    switch (option) {
        case 13: m->max_connections = arg ? static_cast<long>(std::min<uint64_t>(arg, 64)) : 16; break;
        case 3: case 6: case 7: case 8: case 16: break;  // pipelining, connection cache and per-host limits
        default:
            if (first_time("multi option " + std::to_string(option))) {
                MLR_LOGW(kTag, "libcurl: multi option %d has no effect here", option);
            }
            break;
    }
    return 0;
}

extern "C" int mlr_curl_share_setopt_arg(void* share, int, uint64_t) {
    // Names, TLS sessions and connections are the host's own to share; lock functions are then never called.
    return share ? 0 : 3;
}

// curl_formadd(&first, &last, CURLFORM_COPYNAME, "name", CURLFORM_COPYCONTENTS, "text", ..., CURLFORM_END).
extern "C" int mlr_curl_formadd_args(void** first, void** last, const uint64_t* args) {
    if (!first || !last || !args) return 4;  // CURL_FORMADD_UNKNOWN_OPTION
    auto part = std::make_unique<FormPart>();
    const char* name = nullptr;
    const char* content = nullptr;
    uint64_t name_length = 0, content_length = 0;
    struct Pair {  // struct curl_forms
        int option;
        const char* value;
    };
    const Pair* array = nullptr;
    for (size_t at = 0;;) {
        int option;
        uint64_t value;
        if (array) {
            option = array->option;
            value = reinterpret_cast<uint64_t>(array->value);
            ++array;
            if (option == 17) {
                array = nullptr;
                continue;
            }
        } else {
            option = static_cast<int>(args[at++]);
            if (option == 17) break;  // CURLFORM_END
            value = args[at++];
        }
        const char* const text = reinterpret_cast<const char*>(value);
        switch (option) {
            case 1: case 2: name = text; break;              // COPYNAME, PTRNAME
            case 3: name_length = value; break;
            case 4: case 5: content = text; break;           // COPYCONTENTS, PTRCONTENTS
            case 6: case 20: content_length = value; break;  // CONTENTSLENGTH, CONTENTLEN
            case 7: part->file = text ? text : ""; break;    // FILECONTENT: the file's text as the value
            case 8: array = reinterpret_cast<const Pair*>(value); break;
            case 10:  // FILE: an upload under the file's name
                part->file = text ? text : "";
                part->is_file = true;
                break;
            case 11: part->filename = text ? text : ""; break;  // BUFFER: the name; the bytes follow
            case 12: content = text; break;
            case 13: content_length = value; break;
            case 14: part->content_type = text ? text : ""; break;
            case 15:
                for (auto* l = reinterpret_cast<const CurlSlist*>(value); l; l = l->next) part->headers.emplace_back(l->data);
                break;
            case 16: part->filename = text ? text : ""; break;
            default:
                MLR_LOGW(kTag, "curl_formadd: option %d is not supported", option);
                return 4;
        }
    }
    if (!name) return 5;  // CURL_FORMADD_INCOMPLETE
    part->name = name_length ? std::string(name, name_length) : std::string(name);
    if (content) part->content = content_length ? std::string(content, content_length) : std::string(content);
    FormPart* p = part.release();
    if (*last) static_cast<FormPart*>(*last)->next = p;
    if (!*first) *first = p;
    *last = p;
    return 0;
}

void register_curl_shims(loader::SymbolResolver& resolver) {
    const auto reg = [&](const char* name, auto fn) {
        resolver.register_host_library_symbol("libcurl.4.dylib", name, reinterpret_cast<void*>(fn));
    };
    reg("_curl_easy_init", &easy_init);
    reg("_curl_easy_cleanup", &easy_cleanup);
    reg("_curl_easy_reset", &easy_reset);
    reg("_curl_easy_duphandle", &easy_duphandle);
    reg("_curl_easy_perform", &easy_perform);
    reg("_curl_easy_pause", &easy_pause);
    reg("_curl_easy_strerror", &easy_strerror);
    reg("_curl_easy_escape", &easy_escape);
    reg("_curl_easy_unescape", &easy_unescape);
    reg("_curl_escape", +[](const char* s, int n) -> char* { return easy_escape(nullptr, s, n); });
    reg("_curl_unescape", +[](const char* s, int n) -> char* { return easy_unescape(nullptr, s, n, nullptr); });
    reg("_curl_free", +[](void* p) { std::free(p); });
    reg("_curl_version", +[]() -> const char* { return "libcurl/8.7.1 Machlator"; });
    reg("_curl_multi_init", &multi_init);
    reg("_curl_multi_cleanup", &multi_cleanup);
    reg("_curl_multi_add_handle", &multi_add_handle);
    reg("_curl_multi_remove_handle", &multi_remove_handle);
    reg("_curl_multi_perform", &multi_perform);
    reg("_curl_multi_info_read", &multi_info_read);
    reg("_curl_multi_fdset", &multi_fdset);
    reg("_curl_multi_timeout", &multi_timeout);
    reg("_curl_multi_wait", &multi_wait);
    reg("_curl_multi_poll", &multi_poll);
    reg("_curl_multi_wakeup", &multi_wakeup);
    reg("_curl_multi_strerror", &multi_strerror);
    reg("_curl_slist_append", &slist_append);
    reg("_curl_slist_free_all", &slist_free_all);
    reg("_curl_share_init", &share_init);
    reg("_curl_share_cleanup", &share_cleanup);
    reg("_curl_formfree", &formfree);
#if defined(__aarch64__)
    reg("_curl_easy_setopt", &mlr_curl_easy_setopt_va);
    reg("_curl_easy_getinfo", &mlr_curl_getinfo_va);
    reg("_curl_multi_setopt", &mlr_curl_multi_setopt_va);
    reg("_curl_share_setopt", &mlr_curl_share_setopt_va);
    reg("_curl_formadd", &mlr_curl_formadd_va);
#else
    reg("_curl_easy_setopt", &mlr_curl_easy_setopt_arg);
    reg("_curl_easy_getinfo", &mlr_curl_getinfo_arg);
    reg("_curl_multi_setopt", &mlr_curl_multi_setopt_arg);
    reg("_curl_share_setopt", &mlr_curl_share_setopt_arg);
    reg("_curl_formadd", &mlr_curl_formadd_args);
#endif
    MLR_LOGI(kTag, "libcurl registered on the host's network");
}

}  // namespace machlator::frameworks
