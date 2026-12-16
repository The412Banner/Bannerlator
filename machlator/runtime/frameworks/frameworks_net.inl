// Part of frameworks_core.cpp (included there at namespace machlator::frameworks level, after frameworks_core_extra.inl):
// the network the game reaches through Foundation and Security, on the host's network stack (host_net.hpp).
//
// Why (Palworld 0.2.17 log 014642): the EOS SDK (libEOSSDK-Mac-Shipping.dylib) and UE's HTTP module send their
// requests with NSURLConnection, which until 0.2.20 refused every connection ("no network in this runtime"), so Epic
// Online Services never got past its first request. The EOS SDK also checks the TLS chains of its web socket
// (libwebsockets + its own OpenSSL) with SecTrust, and keeps its sign-in in the keychain (SecItem*).
//
//  - NSURLConnection: the request goes to the host (Android's HTTP client: the phone's TLS, its trusted authorities,
//    gzip, redirects). The delegate hears what it would on macOS, in that order, on a worker thread of the
//    connection: didSendBodyData, didReceiveResponse, didReceiveData, connectionDidFinishLoading / didFailWithError.
//    A server-trust authentication challenge is not sent: the host's TLS has already checked the chain the way
//    -performDefaultHandlingForAuthenticationChallenge: would.
//  - SecCertificate / SecPolicy / SecTrust / SecKey: a chain is checked by the host against the system's authorities
//    (or the game's own anchors) and the host name; the keys are read out of the certificates (host_net_util.cpp).
//  - The keychain: generic passwords (service + account -> data), kept in the game's home folder in one file
//    (Library/Keychains/machlator-keychain.bin, mode 0600). Nothing leaves the app's private storage.
//
// MLR_NET logs each request (method, host, path; never a query, a header or a body) and each certificate check;
// requests to Epic's services and checks of their chains are also logged under MLR_EOS as PASS / FAIL lines.

namespace {

constexpr const char* kNetTag = "MLR_NET";
constexpr const char* kEosTag = "MLR_EOS";

std::atomic<HostHttpFn> g_host_http{nullptr};
std::atomic<HostTrustFn> g_host_trust{nullptr};

bool is_epic_host(const std::string& host) {
    auto ends = [&](const char* s) {
        const size_t n = std::strlen(s);
        return host.size() >= n && host.compare(host.size() - n, n, s) == 0;
    };
    return ends("epicgames.dev") || ends("epicgames.com") || ends("epicgames.net") || ends("ol.epicgames.com");
}

// The first lines about each (method, host, path) and every failure, so a run of polls does not fill the log.
bool net_log_first(const std::string& key) {
    static std::mutex s_mtx;
    static std::unordered_map<std::string, uint32_t> s_seen;
    std::lock_guard lock(s_mtx);
    if (s_seen.size() > 2048) return false;
    return s_seen[key]++ < 2;
}

const char* url_error_text(int code) {
    switch (code) {
        case -1001: return "timed out";
        case -1003: return "host not found";
        case -1004: return "cannot connect to the host";
        case -1005: return "connection lost";
        case -1009: return "not connected to the internet";
        case -1200: return "secure connection failed";
        case -1202: return "server certificate not trusted";
        case -999: return "cancelled";
        default: return "network error";
    }
}

// Request fields read through the request object's own methods (an NSMutableURLRequest of ours or a guest subclass).
HostHttpRequest snapshot_request(void* req) {
    HostHttpRequest r;
    if (!req) return r;
    if (void* u = fw_msg(req, "URL")) r.url = cf_string_utf8(fw_msg(u, "absoluteString"));
    if (void* m = fw_msg(req, "HTTPMethod")) r.method = cf_string_utf8(m);
    if (r.method.empty()) r.method = "GET";
    const double t = fw_msg<double>(req, "timeoutInterval");
    r.timeout_ms = (t > 0.0 && t < 3600.0) ? static_cast<int>(t * 1000.0) : 60000;
    if (void* h = fw_msg(req, "allHTTPHeaderFields"); h && cf_kind_of(h) == CfKind::kDictionary) {
        for (const auto& [k, v] : static_cast<CFDictObj*>(h)->kv) {
            if (!k.empty() && (k[0] == '\x01' || k[0] == '\x02')) continue;
            r.headers.emplace_back(k, cf_string_utf8(v));
        }
    }
    if (void* b = fw_msg(req, "HTTPBody")) {
        const auto* p = static_cast<const uint8_t*>(fw_msg<const void*>(b, "bytes"));
        const uint64_t n = fw_msg<uint64_t>(b, "length");
        if (p && n) r.body.assign(p, p + n);
    }
    return r;
}

// --- NSHTTPURLResponse ---------------------------------------------------------------------------------------------
struct HttpResponseObj : objc::ObjcObject {
    int status = 0;
    std::string url;
    HttpHeaders headers;  // canonical names
};
objc::ObjcClass* g_cls_http_response = nullptr;

const std::string* response_header(const HttpResponseObj* r, std::string_view name) {
    for (const auto& [k, v] : r->headers) {
        if (net::header_name_equal(k, name)) return &v;
    }
    return nullptr;
}

void* make_http_response(const HostHttpResponse& resp, const std::string& request_url) {
    auto* r = objc::make_object<HttpResponseObj>(g_cls_http_response);
    r->status = resp.status;
    r->url = resp.url.empty() ? request_url : resp.url;
    for (const auto& [k, v] : resp.headers) {
        const std::string name = net::canonical_header_name(k);
        bool merged = false;
        for (auto& [k2, v2] : r->headers) {
            if (k2 == name) {  // a repeated header: one value, comma-separated, as Foundation gives it
                v2 += ", " + v;
                merged = true;
                break;
            }
        }
        if (!merged) r->headers.emplace_back(name, v);
    }
    return r;
}

void* make_url_error(int code, const std::string& message, const std::string& url) {
    static void* const s_domain = make_nsstring("NSURLErrorDomain");
    auto* info = new_dict();
    info->kv["NSLocalizedDescription"] = make_nsstring(message.empty() ? url_error_text(code) : message);
    info->kv["NSErrorFailingURLStringKey"] = make_nsstring(url);
    info->kv["NSErrorFailingURLKey"] = fw_msg(g_cls_nsurl, "URLWithString:", make_nsstring(url));
    return make_error(s_domain, code, info);
}

void perform_host_request(const HostHttpRequest& req, HostHttpResponse& resp) {
    HostHttpFn fn = g_host_http.load(std::memory_order_acquire);
    if (!fn) {
        resp.error = -1009;
        resp.message = "the launcher gave this runtime no network";
    } else {
        fn(req, resp);
    }
    const std::string where = net::url_for_log(req.url);
    const std::string host = net::url_host(req.url);
    const bool ok = resp.error == 0;
    if (!ok || net_log_first(req.method + " " + where)) {
        if (ok) {
            MLR_LOGI(kNetTag, "%s %s -> %d (%zu bytes)", req.method.c_str(), where.c_str(), resp.status,
                     resp.body.size());
        } else {
            MLR_LOGW(kNetTag, "%s %s -> error %d (%s): %s", req.method.c_str(), where.c_str(), resp.error,
                     url_error_text(resp.error), resp.message.c_str());
        }
        if (is_epic_host(host)) {
            const bool pass = ok && resp.status < 500;
            MLR_LOGI(kEosTag, "%s HTTP %s %s -> %s", pass ? "PASS" : "FAIL", req.method.c_str(), where.c_str(),
                     ok ? std::to_string(resp.status).c_str() : url_error_text(resp.error));
            // Epic's refusal (4xx): its errorCode and errorMessage only (a JSON error object carries no token). Up to
            // 0.2.36 a refused sign-in showed only "-> 400" (DREDGE: which code was refused, and why, was not known).
            if (ok && resp.status >= 400 && resp.status < 500) {
                const std::string body(resp.body.begin(), resp.body.end());
                auto field = [&](const char* key) -> std::string {
                    const std::string k = std::string("\"") + key + "\"";
                    size_t at = body.find(k);
                    if (at == std::string::npos) return {};
                    at = body.find(':', at + k.size());
                    if (at == std::string::npos) return {};
                    at = body.find('"', at);
                    if (at == std::string::npos) return {};
                    const size_t end = body.find('"', at + 1);
                    return end == std::string::npos ? std::string() : body.substr(at + 1, std::min<size_t>(end - at - 1, 240));
                };
                // The kind of sign-in asked for (the form's grant_type: exchange_code, refresh_token, device_code ...),
                // never the rest of the form.
                std::string grant;
                const std::string form(req.body.begin(), req.body.end());
                const size_t g = form.find("grant_type=");
                if (g != std::string::npos) grant = form.substr(g + 11, std::min<size_t>(form.find('&', g) - g - 11, 40));
                MLR_LOGW(kEosTag, "Epic refused %s %s%s%s: %s | %s", req.method.c_str(), where.c_str(),
                         grant.empty() ? "" : " grant_type=", grant.c_str(), field("errorCode").c_str(),
                         field("errorMessage").c_str());
            }
        }
    }
}

// --- NSURLConnection -------------------------------------------------------------------------------------------------
struct UrlConnection {
    void* request = nullptr;   // retained
    void* delegate = nullptr;  // retained while the connection runs (as Foundation does)
    bool started = false;
    std::atomic<bool> cancelled{false};
};
std::mutex g_conn_mtx;
std::unordered_map<const void*, std::shared_ptr<UrlConnection>> g_conns;

std::shared_ptr<UrlConnection> conn_of(const void* self) {
    std::lock_guard lock(g_conn_mtx);
    auto it = g_conns.find(self);
    return it == g_conns.end() ? nullptr : it->second;
}

bool delegate_responds(void* delegate, const char* sel) {
    return delegate && fw_msg<bool>(delegate, "respondsToSelector:", objc::register_selector(sel));
}

void run_connection(objc::ObjcObject* self, std::shared_ptr<UrlConnection> c) {
    const HostHttpRequest req = snapshot_request(c->request);
    HostHttpResponse resp;
    perform_host_request(req, resp);
    void* d = c->delegate;
    {
        objc::AutoreleasePoolScope pool;
        if (!c->cancelled.load() && !req.body.empty() &&
            delegate_responds(d, "connection:didSendBodyData:totalBytesWritten:totalBytesExpectedToWrite:")) {
            const int64_t n = static_cast<int64_t>(req.body.size());
            fw_msg<void>(d, "connection:didSendBodyData:totalBytesWritten:totalBytesExpectedToWrite:", self, n, n, n);
        }
    }
    if (resp.error != 0) {
        objc::AutoreleasePoolScope pool;
        if (!c->cancelled.load() && delegate_responds(d, "connection:didFailWithError:")) {
            fw_msg<void>(d, "connection:didFailWithError:", self, make_url_error(resp.error, resp.message, req.url));
        }
    } else {
        {
            objc::AutoreleasePoolScope pool;
            void* r = make_http_response(resp, req.url);
            if (!c->cancelled.load() && delegate_responds(d, "connection:didReceiveResponse:")) {
                fw_msg<void>(d, "connection:didReceiveResponse:", self, r);
            }
            objc::autorelease_object(static_cast<objc::ObjcObject*>(r));
        }
        constexpr size_t kChunk = 1u << 20;
        for (size_t at = 0; at < resp.body.size() && !c->cancelled.load(); at += kChunk) {
            objc::AutoreleasePoolScope pool;
            const size_t n = std::min(kChunk, resp.body.size() - at);
            void* data = objc::autorelease_object(new_data(resp.body.data() + at, n));
            if (delegate_responds(d, "connection:didReceiveData:")) fw_msg<void>(d, "connection:didReceiveData:", self, data);
        }
        objc::AutoreleasePoolScope pool;
        if (!c->cancelled.load() && delegate_responds(d, "connectionDidFinishLoading:")) {
            fw_msg<void>(d, "connectionDidFinishLoading:", self);
        }
    }
    {
        std::lock_guard lock(g_conn_mtx);
        c->delegate = nullptr;
    }
    if (d) objc::release_object(static_cast<objc::ObjcObject*>(d));
    objc::release_object(self);  // the reference the running connection held
}

void start_connection(objc::ObjcObject* self) {
    auto c = conn_of(self);
    if (!c) return;
    {
        std::lock_guard lock(g_conn_mtx);
        if (c->started) return;
        c->started = true;
    }
    objc::retain_object(self);
    std::thread([self, c]() {
        pthread_setname_np(pthread_self(), "mlr-http");
        run_connection(self, c);
    }).detach();
}

void* connection_init(objc::ObjcObject* self, void* req, void* delegate, bool start) {
    if (!self) return nullptr;
    auto c = std::make_shared<UrlConnection>();
    if (req) {
        c->request = req;  // read when the connection starts (snapshot_request)
        objc::retain_object(static_cast<objc::ObjcObject*>(req));
    }
    c->delegate = delegate;
    if (delegate) objc::retain_object(static_cast<objc::ObjcObject*>(delegate));
    {
        std::lock_guard lock(g_conn_mtx);
        g_conns[self] = c;
    }
    objc::set_object_dtor(self, +[](objc::ObjcObject* o) {
        std::shared_ptr<UrlConnection> gone;
        {
            std::lock_guard lock(g_conn_mtx);
            auto it = g_conns.find(o);
            if (it == g_conns.end()) return;
            gone = it->second;
            g_conns.erase(it);
        }
        if (gone->request) objc::release_object(static_cast<objc::ObjcObject*>(gone->request));
        if (gone->delegate) objc::release_object(static_cast<objc::ObjcObject*>(gone->delegate));
    });
    if (start) start_connection(self);
    return self;
}

// --- Security: certificates, policies, trust, keys -------------------------------------------------------------------
struct SecCertObj : objc::ObjcObject {
    std::vector<uint8_t> der;
};
struct SecPolicyObj : objc::ObjcObject {
    bool ssl = false;
    std::string host;
};
struct SecKeyObj : objc::ObjcObject {
    net::CertKey key;
};
struct SecTrustObj : objc::ObjcObject {
    std::vector<SecCertObj*> certs;    // retained
    std::vector<SecCertObj*> anchors;  // retained
    bool anchors_only = false;
    std::string host;
    bool ssl = false;
    int result = 0;  // SecTrustResultType: 0 invalid (not evaluated), 4 unspecified (trusted), 5 recoverable failure
    std::string why;
    ~SecTrustObj() {
        for (auto* c : certs) objc::release_object(c);
        for (auto* c : anchors) objc::release_object(c);
    }
};
objc::ObjcClass* g_cls_sec_cert = nullptr;
objc::ObjcClass* g_cls_sec_policy = nullptr;
objc::ObjcClass* g_cls_sec_key = nullptr;
objc::ObjcClass* g_cls_sec_trust = nullptr;
std::mutex g_trust_mtx;  // guards a trust object's fields (games evaluate on network threads)

template <typename T>
T* as_sec(const void* p, objc::ObjcClass* cls) {
    return (p && plausible_object(p) && instance_of(p, cls)) ? static_cast<T*>(const_cast<void*>(p)) : nullptr;
}

// The certificates (or policies) of a single object or of a CFArray of them.
template <typename T>
std::vector<T*> sec_list(const void* p, objc::ObjcClass* cls) {
    std::vector<T*> out;
    if (!p) return out;
    if (T* one = as_sec<T>(p, cls)) {
        out.push_back(one);
    } else if (cf_kind_of(p) == CfKind::kArray) {
        for (void* it : static_cast<const CFArrayObj*>(p)->items) {
            if (T* t = as_sec<T>(it, cls)) out.push_back(t);
        }
    }
    return out;
}

void* sec_certificate_create_with_data(void*, const void* data) {
    if (!data || cf_kind_of(data) != CfKind::kData) return nullptr;
    const auto& bytes = static_cast<const CFDataObj*>(data)->bytes;
    if (!net::certificate_key(bytes.data(), bytes.size())) {
        MLR_LOGW(kNetTag, "SecCertificateCreateWithData: %zu bytes that are not an X.509 certificate: NULL", bytes.size());
        return nullptr;
    }
    auto* c = objc::make_object<SecCertObj>(g_cls_sec_cert);
    c->der = bytes;
    return c;
}
void* sec_certificate_copy_data(const void* cert) {
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    return c ? new_data(c->der.data(), c->der.size()) : nullptr;
}
void* sec_policy_create_ssl(uint8_t server, const void* hostname) {
    auto* p = objc::make_object<SecPolicyObj>(g_cls_sec_policy);
    p->ssl = true;
    if (server && hostname) p->host = cf_string_utf8(hostname);
    return p;
}
void* sec_policy_create_basic() { return objc::make_object<SecPolicyObj>(g_cls_sec_policy); }

void trust_set_policies_locked(SecTrustObj* t, const void* policies) {
    t->ssl = false;
    t->host.clear();
    for (auto* p : sec_list<SecPolicyObj>(policies, g_cls_sec_policy)) {
        t->ssl = t->ssl || p->ssl;
        if (!p->host.empty()) t->host = p->host;
    }
    t->result = 0;
}

int32_t sec_trust_create(const void* certs, const void* policies, void** out) {
    if (!out) return -50;  // errSecParam
    *out = nullptr;
    auto list = sec_list<SecCertObj>(certs, g_cls_sec_cert);
    if (list.empty()) return -50;
    auto* t = objc::make_object<SecTrustObj>(g_cls_sec_trust);
    for (auto* c : list) {
        objc::retain_object(c);
        t->certs.push_back(c);
    }
    {
        std::lock_guard lock(g_trust_mtx);
        trust_set_policies_locked(t, policies);
    }
    *out = t;
    return 0;
}
int32_t sec_trust_set_policies(void* trust, const void* policies) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return -50;
    std::lock_guard lock(g_trust_mtx);
    trust_set_policies_locked(t, policies);
    return 0;
}
int32_t sec_trust_set_anchors(void* trust, const void* anchors) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return -50;
    auto list = sec_list<SecCertObj>(anchors, g_cls_sec_cert);
    std::lock_guard lock(g_trust_mtx);
    for (auto* c : t->anchors) objc::release_object(c);
    t->anchors.clear();
    for (auto* c : list) {
        objc::retain_object(c);
        t->anchors.push_back(c);
    }
    t->anchors_only = !list.empty();  // as on macOS: setting anchors trusts only them until told otherwise
    t->result = 0;
    return 0;
}
int32_t sec_trust_set_anchors_only(void* trust, uint8_t only) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return -50;
    std::lock_guard lock(g_trust_mtx);
    t->anchors_only = only != 0;
    t->result = 0;
    return 0;
}
int32_t sec_trust_ok_setter(void*, const void*) { return 0; }  // verify date / network fetch: the host decides

bool evaluate_trust(SecTrustObj* t, std::string& why) {
    HostTrustQuery q;
    {
        std::lock_guard lock(g_trust_mtx);
        if (t->result != 0) {
            why = t->why;
            return t->result == 4;
        }
        for (auto* c : t->certs) q.chain.push_back(c->der);
        for (auto* c : t->anchors) q.anchors.push_back(c->der);
        q.anchors_only = t->anchors_only;
        q.host = t->host;
    }
    bool ok = false;
    if (HostTrustFn fn = g_host_trust.load(std::memory_order_acquire)) {
        ok = fn(q, why);
    } else {
        why = "the launcher gave this runtime no certificate check";
    }
    {
        std::lock_guard lock(g_trust_mtx);
        t->result = ok ? 4 : 5;
        t->why = why;
    }
    const std::string key = "trust " + q.host + (ok ? " ok " + why.substr(0, 160) : " fail");
    if (!ok || net_log_first(key)) {
        if (ok) {
            MLR_LOGI(kNetTag, "SecTrust: chain of %zu certificate(s) for '%s'%s trusted: %s", q.chain.size(),
                     q.host.c_str(), q.host.empty() ? " (policy without a host name: no name check)" : "",
                     why.c_str());
        } else {
            MLR_LOGW(kNetTag, "SecTrust: chain of %zu certificate(s) for '%s' NOT trusted: %s", q.chain.size(),
                     q.host.c_str(), why.c_str());
        }
        if (is_epic_host(q.host)) {
            MLR_LOGI(kEosTag, "%s TLS chain of %s%s%s", ok ? "PASS" : "FAIL", q.host.c_str(), ok ? "" : ": ",
                     ok ? "" : why.c_str());
        }
    }
    return ok;
}

uint8_t sec_trust_evaluate_with_error(void* trust, void** error) {
    if (error) *error = nullptr;
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    std::string why = "not a trust object";
    if (t && evaluate_trust(t, why)) return 1;
    if (error) {
        static void* const s_domain = make_nsstring("NSOSStatusErrorDomain");
        auto* info = new_dict();
        info->kv["NSLocalizedDescription"] = make_nsstring(why);
        *error = make_error(s_domain, -67843 /* errSecNotTrusted */, info);
    }
    return 0;
}
int32_t sec_trust_evaluate(void* trust, uint32_t* result) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return -50;
    std::string why;
    const bool ok = evaluate_trust(t, why);
    if (result) *result = ok ? 4u /* kSecTrustResultUnspecified */ : 5u /* kSecTrustResultRecoverableTrustFailure */;
    return 0;
}
int32_t sec_trust_get_result(void* trust, uint32_t* result) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return -50;
    std::lock_guard lock(g_trust_mtx);
    if (result) *result = static_cast<uint32_t>(t->result);
    return 0;
}
long sec_trust_count(void* trust) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return 0;
    std::lock_guard lock(g_trust_mtx);
    return static_cast<long>(t->certs.size());
}
void* sec_trust_cert_at(void* trust, long i) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return nullptr;
    std::lock_guard lock(g_trust_mtx);
    return (i >= 0 && static_cast<size_t>(i) < t->certs.size()) ? t->certs[static_cast<size_t>(i)] : nullptr;
}
void* sec_trust_copy_chain(void* trust) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return nullptr;
    auto* a = new_array();
    std::lock_guard lock(g_trust_mtx);
    for (auto* c : t->certs) a->items.push_back(c);
    make_owning_array(a);  // retains the certificates
    return a;
}
void* make_sec_key(const std::vector<uint8_t>& der) {
    auto k = net::certificate_key(der.data(), der.size());
    if (!k || k->alg == net::KeyAlg::kUnknown) return nullptr;
    auto* key = objc::make_object<SecKeyObj>(g_cls_sec_key);
    key->key = std::move(*k);
    return key;
}
void* sec_trust_copy_key(void* trust) {
    auto* t = as_sec<SecTrustObj>(trust, g_cls_sec_trust);
    if (!t) return nullptr;
    std::vector<uint8_t> leaf;
    {
        std::lock_guard lock(g_trust_mtx);
        if (t->certs.empty()) return nullptr;
        leaf = t->certs.front()->der;
    }
    return make_sec_key(leaf);
}
void* sec_certificate_copy_key(void* cert) {
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    return c ? make_sec_key(c->der) : nullptr;
}
void* sec_key_copy_external(void* key, void** error) {
    if (error) *error = nullptr;
    auto* k = as_sec<SecKeyObj>(key, g_cls_sec_key);
    return k ? new_data(k->key.key.data(), k->key.key.size()) : nullptr;
}
void* sec_key_copy_attributes(void* key) {
    auto* k = as_sec<SecKeyObj>(key, g_cls_sec_key);
    if (!k) return nullptr;
    auto* d = new_dict();
    d->kv["type"] = make_nsstring(k->key.alg == net::KeyAlg::kRsa ? "42" : "73");
    d->kv["bsiz"] = new_number(k->key.bits, k->key.bits, false);
    d->kv["kcls"] = make_nsstring("0");  // kSecAttrKeyClassPublic
    return d;
}

// --- The keychain: generic passwords ---------------------------------------------------------------------------------
std::mutex g_kc_mtx;
std::vector<net::KeychainItem> g_kc_items;
bool g_kc_loaded = false;

std::string keychain_path() {
    const char* home = ::getenv("HOME");
    if (!home || !*home) return {};
    return std::string(home) + "/Library/Keychains/machlator-keychain.bin";
}
void keychain_load_locked() {
    if (g_kc_loaded) return;
    g_kc_loaded = true;
    const std::string path = keychain_path();
    if (path.empty()) return;
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return;
    std::vector<uint8_t> bytes;
    uint8_t buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) bytes.insert(bytes.end(), buf, buf + n);
    std::fclose(f);
    if (!net::decode_keychain(bytes, g_kc_items)) {
        MLR_LOGW(kNetTag, "Keychain: %s is not a keychain file of this runtime (%zu bytes): starting empty",
                 path.c_str(), bytes.size());
    } else {
        MLR_LOGI(kNetTag, "Keychain: %zu item(s) read", g_kc_items.size());
    }
}
bool keychain_save_locked() {
    const std::string path = keychain_path();
    if (path.empty()) return false;
    const std::string dir = path.substr(0, path.rfind('/'));
    ::mkdir((dir.substr(0, dir.rfind('/'))).c_str(), 0700);
    ::mkdir(dir.c_str(), 0700);
    const std::string tmp = path + ".part";
    const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    const auto bytes = net::encode_keychain(g_kc_items);
    size_t at = 0;
    while (at < bytes.size()) {
        const ssize_t w = ::write(fd, bytes.data() + at, bytes.size() - at);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) break;
        at += static_cast<size_t>(w);
    }
    const bool ok = at == bytes.size() && ::fsync(fd) == 0;
    ::close(fd);
    return ok && ::rename(tmp.c_str(), path.c_str()) == 0;
}

struct KcQuery {
    bool generic = false;
    bool has_service = false, has_account = false;
    std::string service, account, label;
    const void* data = nullptr;
    bool return_data = false, return_attributes = false, all = false;
};
std::string kc_text(const CFDictObj* d, const char* key, bool* present = nullptr) {
    auto it = d->kv.find(key);
    if (present) *present = it != d->kv.end() && it->second;
    return it == d->kv.end() || !it->second ? std::string() : cf_string_utf8(it->second);
}
bool kc_true(const CFDictObj* d, const char* key) {
    auto it = d->kv.find(key);
    return it != d->kv.end() && it->second && it->second != g_cf_boolean_false_ptr;
}
bool kc_parse(const void* dict, KcQuery& q) {
    if (!dict || cf_kind_of(dict) != CfKind::kDictionary) return false;
    const auto* d = static_cast<const CFDictObj*>(dict);
    q.generic = kc_text(d, "class") == "genp";
    q.service = kc_text(d, "svce", &q.has_service);
    q.account = kc_text(d, "acct", &q.has_account);
    q.label = kc_text(d, "labl");
    if (q.label.empty()) q.label = kc_text(d, "desc");
    if (auto it = d->kv.find("v_Data"); it != d->kv.end()) q.data = it->second;
    q.return_data = kc_true(d, "r_Data");
    q.return_attributes = kc_true(d, "r_Attributes");
    q.all = kc_text(d, "m_Limit") == "m_LimitAll";
    return true;
}
bool kc_matches(const net::KeychainItem& it, const KcQuery& q) {
    return (!q.has_service || it.service == q.service) && (!q.has_account || it.account == q.account);
}
std::vector<uint8_t> kc_bytes(const void* data) {
    if (!data || cf_kind_of(data) != CfKind::kData) return {};
    return static_cast<const CFDataObj*>(data)->bytes;
}
void kc_log(const char* op, const KcQuery& q, int32_t status) {
    // Names only: never the stored data.
    MLR_LOGI(kNetTag, "Keychain %s (service '%s', account '%s') -> %d", op, q.service.c_str(), q.account.c_str(),
             static_cast<int>(status));
}

int32_t sec_item_add(const void* attrs, void** result) {
    if (result) *result = nullptr;
    KcQuery q;
    if (!kc_parse(attrs, q)) return -50;
    if (!q.generic) {
        kc_log("add of a class other than generic password", q, -4);
        return -4;  // errSecUnimplemented
    }
    std::lock_guard lock(g_kc_mtx);
    keychain_load_locked();
    for (const auto& it : g_kc_items) {
        if (it.service == q.service && it.account == q.account) {
            kc_log("add: already there", q, -25299);
            return -25299;  // errSecDuplicateItem
        }
    }
    net::KeychainItem it;
    it.service = q.service;
    it.account = q.account;
    it.label = q.label;
    it.data = kc_bytes(q.data);
    g_kc_items.push_back(std::move(it));
    const bool saved = keychain_save_locked();
    kc_log(saved ? "add" : "add (kept for this run only: the file could not be written)", q, 0);
    return 0;
}
int32_t sec_item_copy_matching(const void* query, void** result) {
    if (result) *result = nullptr;
    KcQuery q;
    if (!kc_parse(query, q)) return -50;
    if (!q.generic) return -25300;
    std::lock_guard lock(g_kc_mtx);
    keychain_load_locked();
    std::vector<const net::KeychainItem*> found;
    for (const auto& it : g_kc_items) {
        if (kc_matches(it, q)) found.push_back(&it);
    }
    if (found.empty()) {
        kc_log("find: none", q, -25300);
        return -25300;  // errSecItemNotFound
    }
    if (!q.all) found.resize(1);
    auto make_one = [&](const net::KeychainItem* it) -> void* {
        if (q.return_attributes) {
            auto* d = new_dict();
            d->kv["class"] = make_nsstring("genp");
            d->kv["svce"] = make_nsstring(it->service);
            d->kv["acct"] = make_nsstring(it->account);
            if (!it->label.empty()) d->kv["labl"] = make_nsstring(it->label);
            if (q.return_data) d->kv["v_Data"] = new_data(it->data.data(), it->data.size());
            return d;
        }
        return new_data(it->data.data(), it->data.size());
    };
    if (result && (q.return_data || q.return_attributes)) {
        if (q.all) {
            auto* a = new_array();
            for (const auto* it : found) a->items.push_back(make_one(it));
            make_owning_array(a);  // retains each item: drop the reference make_one gave
            for (void* v : a->items) objc::release_object(static_cast<objc::ObjcObject*>(v));
            *result = a;
        } else {
            *result = make_one(found.front());
        }
    }
    kc_log("find", q, 0);
    return 0;
}
int32_t sec_item_update(const void* query, const void* changes) {
    KcQuery q, c;
    if (!kc_parse(query, q) || !changes || cf_kind_of(changes) != CfKind::kDictionary) return -50;
    if (!q.generic) return -25300;
    const auto* cd = static_cast<const CFDictObj*>(changes);
    std::lock_guard lock(g_kc_mtx);
    keychain_load_locked();
    int n = 0;
    for (auto& it : g_kc_items) {
        if (!kc_matches(it, q)) continue;
        if (auto f = cd->kv.find("v_Data"); f != cd->kv.end()) it.data = kc_bytes(f->second);
        if (auto f = cd->kv.find("labl"); f != cd->kv.end() && f->second) it.label = cf_string_utf8(f->second);
        ++n;
    }
    if (n == 0) {
        kc_log("update: none", q, -25300);
        return -25300;
    }
    keychain_save_locked();
    kc_log("update", q, 0);
    return 0;
}
int32_t sec_item_delete(const void* query) {
    KcQuery q;
    if (!kc_parse(query, q)) return -50;
    if (!q.generic) return -25300;
    std::lock_guard lock(g_kc_mtx);
    keychain_load_locked();
    const size_t before = g_kc_items.size();
    g_kc_items.erase(std::remove_if(g_kc_items.begin(), g_kc_items.end(),
                                    [&](const net::KeychainItem& it) { return kc_matches(it, q); }),
                     g_kc_items.end());
    if (g_kc_items.size() == before) {
        kc_log("delete: none", q, -25300);
        return -25300;
    }
    keychain_save_locked();
    kc_log("delete", q, 0);
    return 0;
}

// --- The system's trusted root certificates (Unity's TLS: SecTrustSettingsCopyCertificates, the SecKeychain search of
// SystemRootCertificates.keychain) -- the phone's own root store, read from Android's certificate folders. --------------
std::mutex g_roots_mtx;
std::vector<SecCertObj*> g_roots;  // retained forever (the store of this process)
bool g_roots_loaded = false;

const std::vector<SecCertObj*>& system_roots() {
    std::lock_guard lock(g_roots_mtx);
    if (g_roots_loaded) return g_roots;
    g_roots_loaded = true;
    // Android 14+: the Conscrypt APEX carries the updatable store; older: /system/etc/security/cacerts.
    const char* dirs[] = {"/apex/com.android.conscrypt/cacerts", "/system/etc/security/cacerts"};
    const char* used = nullptr;
    for (const char* d : dirs) {
        DIR* dir = opendir(d);
        if (!dir) continue;
        while (dirent* e = readdir(dir)) {
            if (e->d_name[0] == '.') continue;
            std::ifstream f(std::string(d) + "/" + e->d_name, std::ios::binary);
            const std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            for (auto& der : net::pem_certificates(text)) {
                if (!net::certificate_key(der.data(), der.size())) continue;
                auto* c = objc::make_object<SecCertObj>(g_cls_sec_cert);
                c->der = std::move(der);
                g_roots.push_back(c);
            }
        }
        closedir(dir);
        if (!g_roots.empty()) {
            used = d;
            break;
        }
    }
    MLR_LOGI(kNetTag, "System root certificates: %zu from %s", g_roots.size(), used ? used : "nowhere (none readable)");
    return g_roots;
}

// SecTrustSettingsCopyCertificates(domain, &array): the system domain (2) is the phone's root store; the user (0) and
// admin (1) domains have no trust settings here (errSecNoTrustSettings), as on a Mac nobody changed.
int32_t sec_trust_settings_copy_certificates(int32_t domain, void** out) {
    if (out) *out = nullptr;
    if (domain != 2) return -25263;
    const auto& roots = system_roots();
    if (roots.empty()) return -25263;
    if (out) {
        auto* a = new_array();
        for (auto* c : roots) a->items.push_back(c);
        make_owning_array(a);  // retains the certificates
        *out = a;
    }
    return 0;
}
// SecTrustCopyAnchorCertificates(&array): the system's anchors -- the phone's root store. Unity's TLS lists the trusted
// roots with it (UnityPlayer imports it next to the SecKeychain search; Saleblazers, Unity 6000.3, 0.2.22: "Curl error
// 60 ... UnityTls error code: 7" with nothing trusted).
int32_t sec_trust_copy_anchor_certificates(void** out) {
    if (!out) return -50;
    *out = nullptr;
    const auto& roots = system_roots();
    auto* a = new_array();
    for (auto* c : roots) a->items.push_back(c);
    make_owning_array(a);  // retains the certificates
    *out = a;
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) {
        MLR_LOGI(kNetTag, "SecTrustCopyAnchorCertificates -> %zu root certificates of the phone", roots.size());
    }
    return 0;
}
// SecCertificateGetData(cert, CSSM_DATA*): the DER in place ({size_t Length; uint8_t* Data}, valid while the
// certificate lives).
int32_t sec_certificate_get_data(const void* cert, void* cssm_data) {
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    if (!c || !cssm_data) return -50;
    struct CssmData {
        size_t length;
        uint8_t* data;
    };
    auto* d = static_cast<CssmData*>(cssm_data);
    d->length = c->der.size();
    d->data = c->der.data();
    return 0;
}

// SecCertificateCopyValues(cert, keys, &error): the property dictionaries of the OIDs asked for (all known ones when
// keys is NULL). Unity 6's TLS calls it for every root of the store with the issuer and subject names (Saleblazers,
// 6000.3, log 0.2.22 090633: unresolved, so it got NULL for the first root and trusted none -- "Curl error 60 ...
// UnityTls error code: 7"). Known here, as macOS gives them: the issuer / subject names ({type: section, value: array of
// {type: string, label: attribute OID, value: text}}) and the validity dates ({type: date, value: CFNumber
// CFAbsoluteTime}). Other OIDs are left out of the result and named in the log once each.
constexpr const char* kOidIssuerName = "2.16.840.1.113741.2.1.1.1.5";
constexpr const char* kOidNotBefore = "2.16.840.1.113741.2.1.1.1.6";
constexpr const char* kOidNotAfter = "2.16.840.1.113741.2.1.1.1.7";
constexpr const char* kOidSubjectName = "2.16.840.1.113741.2.1.1.1.8";
void* sec_certificate_copy_values(const void* cert, const void* keys, void** error) {
    if (error) *error = nullptr;
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    if (!c) return nullptr;
    double nb = 0, na = 0;
    const bool have_dates = net::certificate_validity(c->der.data(), c->der.size(), nb, na);
    net::NameAttrs issuer, subject;
    const bool have_names = net::certificate_names(c->der.data(), c->der.size(), issuer, subject);
    auto* out = new_dict();
    auto add_name = [&](const char* oid, const char* label, const net::NameAttrs& attrs) {
        auto* arr = new_array();
        for (const auto& [aoid, text] : attrs) {
            auto* item = new_dict();
            item->kv["type"] = make_nsstring("string");
            item->kv["label"] = make_nsstring(aoid);
            item->kv["localized label"] = make_nsstring(aoid);
            item->kv["value"] = make_nsstring(text);
            arr->items.push_back(item);
        }
        auto* p = new_dict();
        p->kv["type"] = make_nsstring("section");
        p->kv["label"] = make_nsstring(label);
        p->kv["localized label"] = make_nsstring(label);
        p->kv["value"] = arr;
        out->kv[oid] = p;
    };
    auto add_date = [&](const char* oid, const char* label, double t) {
        auto* p = new_dict();
        p->kv["type"] = make_nsstring("date");
        p->kv["label"] = make_nsstring(label);
        p->kv["localized label"] = make_nsstring(label);
        p->kv["value"] = new_number(static_cast<int64_t>(t), t, true);
        out->kv[oid] = p;
    };
    std::vector<std::string> wanted;
    if (keys && cf_kind_of(keys) == CfKind::kArray) {
        for (void* k : static_cast<const CFArrayObj*>(keys)->items) wanted.push_back(cf_string_utf8(k));
    } else {
        wanted = {kOidIssuerName, kOidNotBefore, kOidNotAfter, kOidSubjectName};
    }
    for (const auto& oid : wanted) {
        if (oid == kOidIssuerName && have_names) {
            add_name(kOidIssuerName, "Issuer Name", issuer);
        } else if (oid == kOidSubjectName && have_names) {
            add_name(kOidSubjectName, "Subject Name", subject);
        } else if (oid == kOidNotBefore && have_dates) {
            add_date(kOidNotBefore, "Not Valid Before", nb);
        } else if (oid == kOidNotAfter && have_dates) {
            add_date(kOidNotAfter, "Not Valid After", na);
        } else {
            static std::mutex s_mtx;
            static std::unordered_set<std::string> s_seen;
            std::lock_guard lock(s_mtx);
            if (s_seen.size() < 32 && s_seen.insert(oid).second) {
                MLR_LOGW(kNetTag, "SecCertificateCopyValues: OID %s not provided (left out of the result)", oid.c_str());
            }
        }
    }
    return out;
}
void* sec_certificate_copy_summary(const void* cert) {
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    if (!c) return nullptr;
    net::NameAttrs issuer, subject;
    if (!net::certificate_names(c->der.data(), c->der.size(), issuer, subject) || subject.empty()) {
        return make_nsstring("");
    }
    for (const char* oid : {"2.5.4.3", "2.5.4.10", "2.5.4.11"}) {
        for (const auto& [aoid, text] : subject) {
            if (aoid == oid && !text.empty()) return make_nsstring(text);
        }
    }
    return make_nsstring(subject.front().second);
}
// SecPolicyCopyProperties(policy): {SecPolicyOid, SecPolicyName (the SSL host), SecPolicyClient}.
void* sec_policy_copy_properties(const void* policy) {
    auto* p = as_sec<SecPolicyObj>(policy, g_cls_sec_policy);
    if (!p) return nullptr;
    auto* d = new_dict();
    // kSecPolicyAppleSSL / kSecPolicyAppleX509Basic as macOS spells their OIDs.
    d->kv["SecPolicyOid"] = make_nsstring(p->ssl ? "1.2.840.113635.100.1.3" : "1.2.840.113635.100.1.2");
    if (!p->host.empty()) d->kv["SecPolicyName"] = make_nsstring(p->host);
    return d;
}

// SecTrustSettingsCopyTrustSettings(cert, domain, &settings): a system root is trusted for everything (an empty array);
// anything else has no settings.
int32_t sec_trust_settings_copy_trust_settings(const void* cert, int32_t domain, void** out) {
    if (out) *out = nullptr;
    auto* c = as_sec<SecCertObj>(cert, g_cls_sec_cert);
    if (!c || domain != 2) return -25263;
    for (auto* r : system_roots()) {
        if (r == c || r->der == c->der) {
            if (out) *out = new_array();
            return 0;
        }
    }
    return -25263;
}

// SecKeychainOpen / SearchCreateFromAttributes / SearchCopyNext / ItemCopyContent / ItemFreeContent over the root store
// (Unity opens /System/Library/Keychains/SystemRootCertificates.keychain and lists its certificates). Other keychains
// do not exist here (errSecNoSuchKeychain); a search lists certificates (kSecCertificateItemClass) only.
struct KeychainFileObj : objc::ObjcObject {
    bool roots = false;
};
struct KeychainSearchObj : objc::ObjcObject {
    size_t next = 0;
};
objc::ObjcClass* g_cls_keychain = nullptr;
objc::ObjcClass* g_cls_kc_search = nullptr;
constexpr uint32_t kSecCertificateItemClass = 0x80001000;

int32_t sec_keychain_open(const char* path, void** out) {
    if (out) *out = nullptr;
    const bool roots = path && std::strstr(path, "SystemRootCertificates.keychain") != nullptr;
    MLR_LOGI(kNetTag, "SecKeychainOpen(%s): %s", path ? path : "(null)",
             roots ? "the phone's root certificates" : "no such keychain here");
    if (!roots) return -25294;
    auto* k = objc::make_object<KeychainFileObj>(g_cls_keychain);
    k->roots = true;
    if (out) *out = k;
    return 0;
}
int32_t sec_keychain_search_create(const void* keychains, uint32_t item_class, const void*, void** out) {
    if (out) *out = nullptr;
    bool roots = false;
    if (auto* k = as_sec<KeychainFileObj>(keychains, g_cls_keychain)) {
        roots = k->roots;
    } else if (keychains && cf_kind_of(keychains) == CfKind::kArray) {
        for (void* it : static_cast<const CFArrayObj*>(keychains)->items) {
            if (auto* k2 = as_sec<KeychainFileObj>(it, g_cls_keychain)) roots = roots || k2->roots;
        }
    }
    if (!roots || item_class != kSecCertificateItemClass) {
        MLR_LOGW(kNetTag, "SecKeychainSearchCreateFromAttributes: item class 0x%x outside the root store: empty", item_class);
    }
    auto* s = objc::make_object<KeychainSearchObj>(g_cls_kc_search);
    s->next = (roots && item_class == kSecCertificateItemClass) ? 0 : SIZE_MAX;
    if (out) *out = s;
    return 0;
}
int32_t sec_keychain_search_copy_next(void* search, void** item) {
    if (item) *item = nullptr;
    auto* s = as_sec<KeychainSearchObj>(search, g_cls_kc_search);
    if (!s) return -50;
    const auto& roots = system_roots();
    if (s->next >= roots.size()) return -25300;  // errSecItemNotFound: the end
    SecCertObj* c = roots[s->next++];
    objc::retain_object(c);
    if (item) *item = c;
    return 0;
}
// ItemCopyContent(item, &class, attrs, &length, &data): a certificate item's content is its DER (malloc'ed).
int32_t sec_keychain_item_copy_content(const void* item, uint32_t* item_class, void* attrs, uint32_t* length, void** data) {
    auto* c = as_sec<SecCertObj>(item, g_cls_sec_cert);
    if (!c) return -50;
    if (item_class) *item_class = kSecCertificateItemClass;
    (void)attrs;  // attribute lists are not filled (none asked for by the callers seen)
    if (length) *length = static_cast<uint32_t>(c->der.size());
    if (data) {
        void* p = std::malloc(c->der.size());
        if (!p) return -108;
        std::memcpy(p, c->der.data(), c->der.size());
        *data = p;
    }
    return 0;
}
int32_t sec_keychain_item_free_content(void*, void* data) {
    std::free(data);
    return 0;
}

}  // namespace

void host_http_request(const HostHttpRequest& req, HostHttpResponse& resp) { perform_host_request(req, resp); }

void set_host_net(HostHttpFn http, HostTrustFn trust) {
    g_host_http.store(http, std::memory_order_release);
    g_host_trust.store(trust, std::memory_order_release);
    MLR_LOGI(kNetTag, "Host network: HTTP %s, certificate checks %s", http ? "from the launcher" : "none",
             trust ? "from the launcher" : "none");
}

void register_host_net_shims(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, ObjcClass* super) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = objc::register_class(name, super);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))

    // --- NSHTTPURLResponse ---
    g_cls_http_response = cls_or_new("NSHTTPURLResponse", nsobj);
    cls_or_new("NSURLResponse", nsobj);
    M(g_cls_http_response, "statusCode", +[](HttpResponseObj* self, SEL) -> int64_t { return self ? self->status : 0; });
    M(g_cls_http_response, "URL", +[](HttpResponseObj* self, SEL) -> void* {
        return self ? fw_msg(g_cls_nsurl, "URLWithString:", make_nsstring(self->url)) : nullptr;
    });
    M(g_cls_http_response, "allHeaderFields", +[](HttpResponseObj* self, SEL) -> void* {
        auto* d = new_dict();
        if (self) {
            for (const auto& [k, v] : self->headers) d->kv[k] = make_nsstring(v);
        }
        return objc::autorelease_object(d);
    });
    M(g_cls_http_response, "valueForHTTPHeaderField:", +[](HttpResponseObj* self, SEL, void* name) -> void* {
        const std::string* v = self ? response_header(self, cf_string_utf8(name)) : nullptr;
        return v ? objc::autorelease_object(make_nsstring(*v)) : nullptr;
    });
    M(g_cls_http_response, "expectedContentLength", +[](HttpResponseObj* self, SEL) -> int64_t {
        const std::string* v = self ? response_header(self, "Content-Length") : nullptr;
        return v ? std::strtoll(v->c_str(), nullptr, 10) : -1;
    });
    M(g_cls_http_response, "MIMEType", +[](HttpResponseObj* self, SEL) -> void* {
        const std::string* v = self ? response_header(self, "Content-Type") : nullptr;
        if (!v) return nullptr;
        std::string t = v->substr(0, v->find(';'));
        while (!t.empty() && t.back() == ' ') t.pop_back();
        return objc::autorelease_object(make_nsstring(t));
    });
    M(g_cls_http_response, "textEncodingName", +[](HttpResponseObj* self, SEL) -> void* {
        const std::string* v = self ? response_header(self, "Content-Type") : nullptr;
        const size_t at = v ? v->find("charset=") : std::string::npos;
        if (at == std::string::npos) return nullptr;
        std::string cs = v->substr(at + 8);
        cs = cs.substr(0, cs.find_first_of("; "));
        return objc::autorelease_object(make_nsstring(cs));
    });
    CM(g_cls_http_response, "localizedStringForStatusCode:", +[](ObjcClass*, SEL, int64_t code) -> void* {
        return objc::autorelease_object(make_nsstring("HTTP " + std::to_string(code)));
    });

    // --- NSURLConnection ---
    ObjcClass* uc = cls_or_new("NSURLConnection", nsobj);
    M(uc, "initWithRequest:delegate:startImmediately:", +[](ObjcObject* self, SEL, void* req, void* d, bool start) -> void* {
        return connection_init(self, req, d, start);
    });
    M(uc, "initWithRequest:delegate:", +[](ObjcObject* self, SEL, void* req, void* d) -> void* {
        return connection_init(self, req, d, true);
    });
    CM(uc, "connectionWithRequest:delegate:", +[](ObjcClass* c, SEL, void* req, void* d) -> void* {
        void* self = fw_msg(c, "alloc");
        return objc::autorelease_object(static_cast<ObjcObject*>(connection_init(static_cast<ObjcObject*>(self), req, d, true)));
    });
    M(uc, "start", +[](ObjcObject* self, SEL) { start_connection(self); });
    M(uc, "cancel", +[](ObjcObject* self, SEL) {
        if (auto c = conn_of(self)) c->cancelled.store(true);
    });
    for (const char* sel : {"scheduleInRunLoop:forMode:", "unscheduleFromRunLoop:forMode:"}) {
        M(uc, sel, +[](ObjcObject*, SEL, void*, void*) {});  // the delegate is told on the connection's own thread
    }
    M(uc, "setDelegateQueue:", +[](ObjcObject*, SEL, void*) {});
    for (const char* sel : {"originalRequest", "currentRequest"}) {
        M(uc, sel, +[](ObjcObject* self, SEL) -> void* {
            auto c = conn_of(self);
            return c ? c->request : nullptr;
        });
    }
    CM(uc, "canHandleRequest:", +[](ObjcClass*, SEL, void* req) -> bool {
        const std::string u = req ? cf_string_utf8(fw_msg(fw_msg(req, "URL"), "absoluteString")) : std::string();
        return u.rfind("http://", 0) == 0 || u.rfind("https://", 0) == 0;
    });
    CM(uc, "sendSynchronousRequest:returningResponse:error:", +[](ObjcClass*, SEL, void* req, void** response, void** error) -> void* {
        if (response) *response = nullptr;
        if (error) *error = nullptr;
        const HostHttpRequest r = snapshot_request(req);
        HostHttpResponse resp;
        perform_host_request(r, resp);
        if (resp.error != 0) {
            if (error) *error = objc::autorelease_object(static_cast<ObjcObject*>(make_url_error(resp.error, resp.message, r.url)));
            return nullptr;
        }
        if (response) *response = objc::autorelease_object(static_cast<ObjcObject*>(make_http_response(resp, r.url)));
        return objc::autorelease_object(new_data(resp.body.data(), resp.body.size()));
    });

    // --- Security ---
    g_cls_sec_cert = objc::register_class("MlrSecCertificate", nsobj);
    g_cls_sec_policy = objc::register_class("MlrSecPolicy", nsobj);
    g_cls_sec_key = objc::register_class("MlrSecKey", nsobj);
    g_cls_sec_trust = objc::register_class("MlrSecTrust", nsobj);
    g_cls_keychain = objc::register_class("MlrSecKeychain", nsobj);
    g_cls_kc_search = objc::register_class("MlrSecKeychainSearch", nsobj);
    auto reg = [&](const char* name, auto fn) {
        resolver.register_host_library_symbol("Security", name, reinterpret_cast<void*>(fn));
    };
    reg("_SecCertificateCreateWithData", &sec_certificate_create_with_data);
    reg("_SecCertificateCopyData", &sec_certificate_copy_data);
    reg("_SecCertificateCopySubjectSummary", &sec_certificate_copy_summary);
    reg("_SecCertificateCopyKey", &sec_certificate_copy_key);
    reg("_SecCertificateCopyPublicKey", &sec_certificate_copy_key);
    reg("_SecPolicyCreateSSL", &sec_policy_create_ssl);
    reg("_SecPolicyCreateBasicX509", &sec_policy_create_basic);
    reg("_SecTrustCreateWithCertificates", &sec_trust_create);
    reg("_SecTrustSetPolicies", &sec_trust_set_policies);
    reg("_SecTrustSetAnchorCertificates", &sec_trust_set_anchors);
    reg("_SecTrustSetAnchorCertificatesOnly", &sec_trust_set_anchors_only);
    reg("_SecTrustSetVerifyDate", &sec_trust_ok_setter);
    reg("_SecTrustSetNetworkFetchAllowed", +[](void*, uint8_t) -> int32_t { return 0; });
    reg("_SecTrustEvaluateWithError", &sec_trust_evaluate_with_error);
    reg("_SecTrustEvaluate", &sec_trust_evaluate);
    reg("_SecTrustGetTrustResult", &sec_trust_get_result);
    reg("_SecTrustGetCertificateCount", &sec_trust_count);
    reg("_SecTrustGetCertificateAtIndex", &sec_trust_cert_at);
    reg("_SecTrustCopyCertificateChain", &sec_trust_copy_chain);
    reg("_SecTrustCopyPublicKey", &sec_trust_copy_key);
    reg("_SecTrustCopyKey", &sec_trust_copy_key);
    reg("_SecKeyCopyExternalRepresentation", &sec_key_copy_external);
    reg("_SecKeyCopyAttributes", &sec_key_copy_attributes);
    reg("_SecItemAdd", &sec_item_add);
    reg("_SecItemCopyMatching", &sec_item_copy_matching);
    reg("_SecItemUpdate", &sec_item_update);
    reg("_SecItemDelete", &sec_item_delete);
    reg("_SecTrustSettingsCopyCertificates", &sec_trust_settings_copy_certificates);
    reg("_SecTrustSettingsCopyTrustSettings", &sec_trust_settings_copy_trust_settings);
    reg("_SecTrustCopyAnchorCertificates", &sec_trust_copy_anchor_certificates);
    reg("_SecCertificateGetData", &sec_certificate_get_data);
    reg("_SecCertificateCopyValues", &sec_certificate_copy_values);
    reg("_SecPolicyCopyProperties", &sec_policy_copy_properties);
    reg("_SecKeychainOpen", &sec_keychain_open);
    reg("_SecKeychainSearchCreateFromAttributes", &sec_keychain_search_create);
    reg("_SecKeychainSearchCopyNext", &sec_keychain_search_copy_next);
    reg("_SecKeychainItemCopyContent", &sec_keychain_item_copy_content);
    reg("_SecKeychainItemFreeContent", &sec_keychain_item_free_content);
    // The keys and values of the dictionaries above, with the texts macOS gives them (the functions above read them).
    auto reg_text = [&](const char* name, const char* text) {
        auto** slot = new void*(make_nsstring(text));
        resolver.register_host_library_symbol("Security", name, slot);
    };
    reg_text("_kSecClass", "class");
    reg_text("_kSecClassGenericPassword", "genp");
    reg_text("_kSecAttrService", "svce");
    reg_text("_kSecAttrAccount", "acct");
    reg_text("_kSecAttrLabel", "labl");
    reg_text("_kSecAttrDescription", "desc");
    reg_text("_kSecAttrType", "type");
    reg_text("_kSecAttrAccessible", "pdmn");
    reg_text("_kSecAttrAccessibleAfterFirstUnlock", "ck");
    reg_text("_kSecAttrAccessibleWhenUnlocked", "ak");
    reg_text("_kSecAttrSynchronizable", "sync");
    reg_text("_kSecValueData", "v_Data");
    reg_text("_kSecReturnData", "r_Data");
    reg_text("_kSecReturnAttributes", "r_Attributes");
    reg_text("_kSecReturnRef", "r_Ref");
    reg_text("_kSecMatchLimit", "m_Limit");
    reg_text("_kSecMatchLimitOne", "m_LimitOne");
    reg_text("_kSecMatchLimitAll", "m_LimitAll");
    reg_text("_kSecUseAuthenticationUI", "u_AuthUI");
    reg_text("_kSecUseAuthenticationUISkip", "u_AuthUIS");
    reg_text("_kSecAttrKeyType", "type");
    reg_text("_kSecAttrKeySizeInBits", "bsiz");
    reg_text("_kSecAttrKeyClass", "kcls");
    reg_text("_kSecAttrKeyTypeRSA", "42");
    reg_text("_kSecAttrKeyTypeECSECPrimeRandom", "73");
    reg_text("_kSecAttrKeyTypeEC", "73");
    // SecCertificateCopyValues / SecPolicyCopyProperties keys and values.
    reg_text("_kSecPropertyKeyType", "type");
    reg_text("_kSecPropertyKeyLabel", "label");
    reg_text("_kSecPropertyKeyLocalizedLabel", "localized label");
    reg_text("_kSecPropertyKeyValue", "value");
    reg_text("_kSecPropertyTypeDate", "date");
    reg_text("_kSecPropertyTypeSection", "section");
    reg_text("_kSecPropertyTypeString", "string");
    reg_text("_kSecOIDX509V1IssuerName", kOidIssuerName);
    reg_text("_kSecOIDX509V1SubjectName", kOidSubjectName);
    reg_text("_kSecOIDX509V1ValidityNotBefore", kOidNotBefore);
    reg_text("_kSecOIDX509V1ValidityNotAfter", kOidNotAfter);
    reg_text("_kSecPolicyOid", "SecPolicyOid");
    reg_text("_kSecPolicyName", "SecPolicyName");
    reg_text("_kSecPolicyAppleSSL", "1.2.840.113635.100.1.3");
    reg_text("_kSecPolicyAppleX509Basic", "1.2.840.113635.100.1.2");
#undef M
#undef CM
    MLR_LOGI(kNetTag, "NSURLConnection, SecTrust and the keychain registered (host network: %s)",
             g_host_http.load() ? "yes" : "not set yet");
}
