#include "libcxx_bridge.hpp"
#include "libcxx_layout.hpp"

#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cwchar>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <locale>
#include <mutex>
#include <new>
#include <random>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "darwin_abi.hpp"
#include "darwin_crt.hpp"
#include "guest_pthread.hpp"
#include "../vfs/net_vfs.hpp"

#include <fcntl.h>

// Direct declarations of NDK libc++abi / libc++ symbols that have identical C++ ABI
extern "C" {
void* __cxa_allocate_exception(size_t thrown_size);
void __cxa_free_exception(void* thrown_exception);
void __cxa_throw(void* thrown_exception, void* tinfo, void (*dest)(void*));
void* __cxa_begin_catch(void* exceptionObject);
void __cxa_end_catch();
void __cxa_rethrow();
void __cxa_bad_typeid();
void __cxa_pure_virtual();
int __cxa_guard_acquire(uint64_t* guard);
void __cxa_guard_release(uint64_t* guard);
void __cxa_guard_abort(uint64_t* guard);
void* __dynamic_cast(const void* sub, const void* src, const void* dst, ptrdiff_t src2dst_offset);
int __gxx_personality_v0(int, int, uint64_t, void*, void*);
void _Unwind_Resume(void*);
}

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_CXX";

using NewFn = void* (*)(size_t);
using DeleteFn = void (*)(void*);

loader::SymbolResolver* g_resolver = nullptr;

// The guest's operator new / delete (whatever "__Znwm" / "__ZdlPv" bind to, the host's unless an image overrides
// them), so that strings the bridge grows can be freed by the game and vice versa. Resolved once, on first use: by
// then every image is mapped and bound (only guest code calls the bridge). Until the runtime audit of 2026-11-30
// every allocation looked the symbols up again (two std::string temporaries and the resolver's maps per call).
std::atomic<NewFn> g_guest_new{nullptr};
std::atomic<DeleteFn> g_guest_delete{nullptr};
std::mutex g_guest_alloc_mtx;  // first resolution only

NewFn guest_new_fn() {
    if (NewFn fn = g_guest_new.load(std::memory_order_acquire)) return fn;
    if (!g_resolver) return static_cast<NewFn>(&::operator new);  // before register_libcxx_symbols: not cached
    std::lock_guard lock(g_guest_alloc_mtx);
    NewFn fn = g_guest_new.load(std::memory_order_relaxed);
    if (!fn) {
        void* p = g_resolver->resolve("<WEAK_LOOKUP>", "__Znwm", true);
        fn = p ? reinterpret_cast<NewFn>(p) : static_cast<NewFn>(&::operator new);
        g_guest_new.store(fn, std::memory_order_release);
    }
    return fn;
}

DeleteFn guest_delete_fn() {
    if (DeleteFn fn = g_guest_delete.load(std::memory_order_acquire)) return fn;
    if (!g_resolver) return static_cast<DeleteFn>(&::operator delete);
    std::lock_guard lock(g_guest_alloc_mtx);
    DeleteFn fn = g_guest_delete.load(std::memory_order_relaxed);
    if (!fn) {
        void* p = g_resolver->resolve("<WEAK_LOOKUP>", "__ZdlPv", true);
        fn = p ? reinterpret_cast<DeleteFn>(p) : static_cast<DeleteFn>(&::operator delete);
        g_guest_delete.store(fn, std::memory_order_release);
    }
    return fn;
}

}  // namespace

void* guest_alloc(size_t sz) { return guest_new_fn()(sz); }

void guest_free(void* p) {
    if (p) guest_delete_fn()(p);
}

namespace {

// Log-line budget for messages that can come once per call: the first 16, then the 32nd, 64th, ... (n = 1-based).
bool log_this_occurrence(uint64_t n) { return n <= 16 || (n & (n - 1)) == 0; }

// The bytes given to append / insert / replace may be part of the string itself (s.append(s)): they move or are freed
// when it grows. Then a copy of them is used.
class SourceBytes {
public:
    SourceBytes(const DarwinString* self, const char* s, size_t n) : p_(s) {
        const char* lo = self->data();
        if (s && n > 0 && s >= lo && s <= lo + self->size()) {
            copy_.assign(s, n);
            p_ = copy_.data();
        }
    }
    const char* get() const { return p_; }

private:
    std::string copy_;
    const char* p_;
};

void dstr_dtor(DarwinString* self) {
    if (self) self->destroy();
}

DarwinString* dstr_assign_cstr(DarwinString* self, const char* s) {
    self->assign_bytes(s, s ? std::strlen(s) : 0);
    return self;
}

DarwinString* dstr_assign_nc(DarwinString* self, size_t n, char c) {
    self->reserve(n);
    char* dst = self->mutable_data();
    std::memset(dst, c, n);
    dst[n] = '\0';
    if (self->is_long()) self->l.size = n;
    else self->set_short_size(n);
    return self;
}

DarwinString* dstr_assign_copy(DarwinString* self, const DarwinString* other) {
    if (self != other) {
        self->assign_bytes(other->data(), other->size());
    }
    return self;
}

DarwinString* dstr_assign_char(DarwinString* self, char c) {
    self->assign_bytes(&c, 1);
    return self;
}

DarwinString* dstr_append_n(DarwinString* self, const char* s, size_t n);
DarwinString* dstr_append_cstr(DarwinString* self, const char* s) {
    return dstr_append_n(self, s, s ? std::strlen(s) : 0);
}

DarwinString* dstr_append_n(DarwinString* self, const char* s, size_t n) {
    const SourceBytes src(self, s, n);
    size_t cur = self->size();
    self->reserve(cur + n);
    char* dst = self->mutable_data();
    if (n > 0 && s) std::memcpy(dst + cur, src.get(), n);
    dst[cur + n] = '\0';
    if (self->is_long()) self->l.size = cur + n;
    else self->set_short_size(cur + n);
    return self;
}

void dstr_push_back(DarwinString* self, char c) {
    dstr_append_n(self, &c, 1);
}

DarwinString* dstr_resize_c(DarwinString* self, size_t n, char c) {
    size_t cur = self->size();
    if (n > cur) {
        self->reserve(n);
        std::memset(self->mutable_data() + cur, c, n - cur);
    }
    self->mutable_data()[n] = '\0';
    if (self->is_long()) self->l.size = n;
    else self->set_short_size(n);
    return self;
}

void dstr_reserve(DarwinString* self, size_t cap) {
    self->reserve(cap);
}

DarwinString* dstr_erase(DarwinString* self, size_t pos, size_t n) {
    size_t cur = self->size();
    if (pos >= cur) return self;
    size_t rem = std::min(n, cur - pos);
    char* d = self->mutable_data();
    std::memmove(d + pos, d + pos + rem, cur - pos - rem + 1);
    size_t ns = cur - rem;
    if (self->is_long()) self->l.size = ns;
    else self->set_short_size(ns);
    return self;
}

DarwinString* dstr_insert_n(DarwinString* self, size_t pos, const char* s, size_t n) {
    size_t cur = self->size();
    if (pos > cur) pos = cur;
    const SourceBytes src(self, s, n);
    self->reserve(cur + n);
    char* d = self->mutable_data();
    std::memmove(d + pos + n, d + pos, cur - pos + 1);
    if (n > 0 && s) std::memcpy(d + pos, src.get(), n);
    size_t ns = cur + n;
    if (self->is_long()) self->l.size = ns;
    else self->set_short_size(ns);
    return self;
}

DarwinString* dstr_insert_cstr(DarwinString* self, size_t pos, const char* s) {
    return dstr_insert_n(self, pos, s, s ? std::strlen(s) : 0);
}

DarwinString* dstr_replace_n(DarwinString* self, size_t pos, size_t n1, const char* s, size_t n2) {
    const SourceBytes src(self, s, n2);
    dstr_erase(self, pos, n1);
    return dstr_insert_n(self, pos, src.get(), n2);
}

size_t dstr_find(const DarwinString* self, char c, size_t pos) {
    size_t sz = self->size();
    const char* d = self->data();
    for (size_t i = pos; i < sz; ++i) {
        if (d[i] == c) return i;
    }
    return size_t(-1);
}

size_t dstr_rfind(const DarwinString* self, char c, size_t pos) {
    size_t sz = self->size();
    if (sz == 0) return size_t(-1);
    size_t i = std::min(pos, sz - 1);
    const char* d = self->data();
    while (true) {
        if (d[i] == c) return i;
        if (i == 0) break;
        --i;
    }
    return size_t(-1);
}

int dstr_compare_cstr(const DarwinString* self, const char* s) {
    std::string_view a(self->data(), self->size());
    std::string_view b(s ? s : "");
    return a.compare(b);
}

int dstr_compare_sub(const DarwinString* self, size_t p1, size_t n1, const DarwinString* other, size_t p2, size_t n2) {
    std::string_view a(self->data(), self->size());
    std::string_view b(other->data(), other->size());
    return a.substr(p1, n1).compare(b.substr(p2, n2));
}

DarwinString dstr_concat_cstr_dstr(const char* lhs, const DarwinString* rhs) {
    DarwinString out;
    out.init_empty();
    dstr_append_cstr(&out, lhs);
    dstr_append_n(&out, rhs->data(), rhs->size());
    return out;
}

template <typename T>
DarwinString darwin_to_string_fmt(const char* fmt, T val) {
    char buf[400];  // %f of the largest double is 317 characters (64 until 0.3.8: the rest was read past the buffer)
    int n = std::min(std::snprintf(buf, sizeof(buf), fmt, val), static_cast<int>(sizeof(buf)) - 1);
    DarwinString out;
    out.init_empty();
    if (n > 0) out.assign_bytes(buf, static_cast<size_t>(n));
    return out;
}

DarwinString d_to_string_i(int v) { return darwin_to_string_fmt("%d", v); }
DarwinString d_to_string_u(unsigned v) { return darwin_to_string_fmt("%u", v); }
DarwinString d_to_string_l(long v) { return darwin_to_string_fmt("%ld", v); }
DarwinString d_to_string_ul(unsigned long v) { return darwin_to_string_fmt("%lu", v); }
DarwinString d_to_string_ll(long long v) { return darwin_to_string_fmt("%lld", v); }
DarwinString d_to_string_ull(unsigned long long v) { return darwin_to_string_fmt("%llu", v); }

long d_stol(const DarwinString* s, size_t* idx, int base) {
    const std::string tmp(s->data(), s->size());
    return std::stol(tmp, idx, base);
}
DarwinString d_to_string_f(float v) { return darwin_to_string_fmt("%f", v); }
// long double is the 64-bit double on Apple's arm64 (and 128 bits on Android's): the game passes a double.
DarwinString d_to_string_ld(double v) { return darwin_to_string_fmt("%f", v); }
void d_sort_long(long* first, long* last, void* /*less*/) { std::sort(first, last); }
unsigned long long d_stoull(const DarwinString* s, size_t* idx, int base) {
    std::string tmp(s->data(), s->size());
    return std::stoull(tmp, idx, base);
}

// Apple filesystem::path wraps a single 24-byte DarwinString
struct DarwinPath {
    DarwinString pn;
};

std::string_view dpath_filename(const DarwinPath* p) {
    if (!p) return {};
    const char* s = p->pn.data();
    size_t n = p->pn.size();
    std::filesystem::path fp(std::string_view(s, n));
    std::string r = fp.filename().string();
    if (r.empty() || r.size() > n || std::memcmp(s + (n - r.size()), r.data(), r.size()) != 0) return {};
    return std::string_view(s + (n - r.size()), r.size());
}

std::string_view dpath_parent(const DarwinPath* p) {
    if (!p) return {};
    const char* s = p->pn.data();
    size_t n = p->pn.size();
    std::filesystem::path fp(std::string_view(s, n));
    std::string r = fp.parent_path().string();
    if (r.empty() || r.size() > n || std::memcmp(s, r.data(), r.size()) != 0) return {};
    return std::string_view(s, r.size());
}

std::string_view dpath_stem(const DarwinPath* p) {
    std::string_view fn = dpath_filename(p);
    if (fn.empty()) return {};
    std::filesystem::path fp(fn);
    std::string r = fp.stem().string();
    if (r.empty() || r.size() > fn.size() || std::memcmp(fn.data(), r.data(), r.size()) != 0) return {};
    return std::string_view(fn.data(), r.size());
}

std::string_view dpath_extension(const DarwinPath* p) {
    const std::string_view fn = dpath_filename(p);
    const std::string_view stem = dpath_stem(p);
    return fn.empty() ? std::string_view{} : fn.substr(stem.size());
}

int dpath_compare(const DarwinPath* p, std::string_view sv) {
    std::filesystem::path fp(std::string_view(p->pn.data(), p->pn.size()));
    return fp.compare(std::filesystem::path(sv));
}

struct DarwinErrorCode {
    int val;
    const std::error_category* cat;
};

struct DarwinFileStatus {
    int type;
    unsigned perms;
};

void fs_write_ec(DarwinErrorCode* ec, const std::error_code& lec) {
    if (ec) {
        ec->val = lec.value();
        ec->cat = &lec.category();
    } else if (lec) {
        std::__throw_system_error(lec.value(), lec.message().c_str());
    }
}

std::filesystem::path dpath_to_host(const DarwinPath* p) {
    if (!p || !p->pn.size()) return {};
    return remap_darwin_path(std::string(p->pn.data(), p->pn.size()).c_str());
}

DarwinFileStatus d_fs_status(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    std::filesystem::path fp = dpath_to_host(p);
    auto st = std::filesystem::status(fp, lec);
    // The game asks this per file it opens: rate-limited (it was one line per call).
    static std::atomic<uint64_t> s_calls{0};
    const uint64_t n = s_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (log_this_occurrence(n)) {
        MLR_LOGI(kTag, "fs::status('%s') -> type=%d ec=%d (call %llu; logged: the first 16, then every power of two)",
                 p->pn.data(), static_cast<int>(st.type()), lec.value(), static_cast<unsigned long long>(n));
    }
    if (ec) {
        ec->val = lec.value();
        ec->cat = &lec.category();
    }
    return {static_cast<int>(st.type()), static_cast<unsigned>(st.permissions())};
}

DarwinPath d_fs_absolute(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path res = std::filesystem::absolute(dpath_to_host(p), lec);
    fs_write_ec(ec, lec);
    DarwinPath out;
    out.pn.init_empty();
    const std::string s = res.string();
    out.pn.assign_bytes(s.data(), s.size());
    return out;
}

bool d_fs_copy_file(const DarwinPath* from, const DarwinPath* to, unsigned opts, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path dst = dpath_to_host(to);
    const bool ok = std::filesystem::copy_file(dpath_to_host(from), dst,
                                               static_cast<std::filesystem::copy_options>(opts), lec);
    if (ok) note_host_path_changed(dst.string());
    fs_write_ec(ec, lec);
    return ok;
}

uint64_t d_fs_file_size(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const uint64_t sz = static_cast<uint64_t>(std::filesystem::file_size(dpath_to_host(p), lec));
    fs_write_ec(ec, lec);
    return sz;
}

// file_time_type counts nanoseconds in an __int128 from the Unix epoch in both libc++ builds (_FilesystemClock).
std::filesystem::file_time_type d_fs_last_write_time(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const auto t = std::filesystem::last_write_time(dpath_to_host(p), lec);
    fs_write_ec(ec, lec);
    return t;
}

std::filesystem::space_info d_fs_space(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::space_info info = std::filesystem::space(dpath_to_host(p), lec);
    fs_write_ec(ec, lec);
    return info;
}

bool d_fs_create_directories(const DarwinPath* p, DarwinErrorCode* ec) {
    std::error_code lec;
    const std::filesystem::path dir = dpath_to_host(p);
    const bool ok = std::filesystem::create_directories(dir, lec);
    if (ok) note_host_path_changed(dir.string());
    fs_write_ec(ec, lec);
    return ok;
}

struct DarwinDirEntry {
    DarwinPath p;
    uint64_t size = ~uint64_t{0};
    uint64_t nlink = ~uint64_t{0};
    std::filesystem::file_time_type write_time = std::filesystem::file_time_type::min();
    std::filesystem::perms sym_perms = std::filesystem::perms::unknown;
    std::filesystem::perms non_sym_perms = std::filesystem::perms::unknown;
    std::filesystem::file_type type = std::filesystem::file_type::none;
    uint8_t cache_type = 0;  // directory_entry::_Empty
};
static_assert(sizeof(DarwinDirEntry) == 72 || sizeof(DarwinDirEntry) == 80, "DarwinDirEntry layout");

struct DarwinDirStream {
    std::filesystem::directory_iterator it;
    std::string guest_dir;
    DarwinDirEntry entry{};

    DarwinDirStream() { entry.p.pn.init_empty(); }
    ~DarwinDirStream() { entry.p.pn.destroy(); }

    void sync_entry() {
        if (it == std::filesystem::directory_iterator()) return;
        const std::filesystem::directory_entry& e = *it;
        const std::string name = e.path().filename().string();
        std::string full = guest_dir;
        if (!full.empty() && full.back() != '/' && !name.empty()) full += '/';
        full += name;
        entry.p.pn.assign_bytes(full.data(), full.size());
        std::error_code lec;
        const auto st = e.symlink_status(lec);
        entry.type = lec ? std::filesystem::file_type::none : st.type();
        // _IterSymlink = 1, _IterNonSymlink = 2, _Empty = 0
        entry.cache_type = (entry.type == std::filesystem::file_type::none) ? 0
                         : (entry.type == std::filesystem::file_type::symlink ? 1 : 2);
        entry.sym_perms = lec ? std::filesystem::perms::unknown : st.permissions();
        entry.non_sym_perms = entry.sym_perms;
        entry.size = ~uint64_t{0};
        entry.nlink = ~uint64_t{0};
    }
};

void* d_fs_dir_iter_ctor(void* self, const DarwinPath* p, DarwinErrorCode* ec, unsigned opts) {
    std::error_code lec;
    std::filesystem::directory_iterator host_it(
        dpath_to_host(p), static_cast<std::filesystem::directory_options>(opts), lec);
    fs_write_ec(ec, lec);
    auto* sp = static_cast<std::shared_ptr<DarwinDirStream>*>(self);
    new (sp) std::shared_ptr<DarwinDirStream>();
    if (!lec && host_it != std::filesystem::directory_iterator()) {
        auto stream = std::make_shared<DarwinDirStream>();
        stream->it = std::move(host_it);
        if (p && p->pn.size()) stream->guest_dir.assign(p->pn.data(), p->pn.size());
        stream->sync_entry();
        *sp = std::move(stream);
    }
    return self;
}

void* d_fs_dir_iter_increment(void* self, DarwinErrorCode* ec) {
    auto* sp = static_cast<std::shared_ptr<DarwinDirStream>*>(self);
    if (sp && *sp) {
        std::error_code lec;
        (*sp)->it.increment(lec);
        fs_write_ec(ec, lec);
        if (lec || (*sp)->it == std::filesystem::directory_iterator()) {
            sp->reset();
        } else {
            (*sp)->sync_entry();
        }
    }
    return self;
}

const DarwinDirEntry* d_fs_dir_iter_deref(const void* self) {
    static const DarwinDirEntry kEmpty = [] {
        DarwinDirEntry e{};
        e.p.pn.init_empty();
        return e;
    }();
    const auto* sp = static_cast<const std::shared_ptr<DarwinDirStream>*>(self);
    return (sp && *sp) ? &(*sp)->entry : &kEmpty;
}

DarwinString d_error_code_message(const DarwinErrorCode* ec) {
    std::string msg = ec && ec->cat ? ec->cat->message(ec->val) : std::strerror(ec ? ec->val : 0);
    DarwinString out;
    out.init_empty();
    out.assign_bytes(msg.data(), msg.size());
    return out;
}

void d_logic_error_ctor_dstr(std::logic_error* self, const DarwinString* s) {
    new (self) std::logic_error(std::string(s->data(), s->size()));
}

void d_call_once(volatile unsigned long* flag, void* arg, void (*func)(void*)) {
    constexpr unsigned long kPending = 1UL;
    constexpr unsigned long kDone = ~0UL;
    if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == kDone) return;
    static std::mutex s_mtx;
    static std::condition_variable s_cv;
    std::unique_lock lock(s_mtx);
    while (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == kPending) {
        s_cv.wait(lock);
    }
    if (__atomic_load_n(flag, __ATOMIC_ACQUIRE) == kDone) return;
    __atomic_store_n(flag, kPending, __ATOMIC_RELAXED);
    lock.unlock();
    try {
        if (func) func(arg);
    } catch (...) {
        lock.lock();
        __atomic_store_n(flag, 0UL, __ATOMIC_RELEASE);
        s_cv.notify_all();
        throw;
    }
    lock.lock();
    __atomic_store_n(flag, kDone, __ATOMIC_RELEASE);
    s_cv.notify_all();
}

#if defined(__aarch64__)
extern "C" void mlr_verbose_abort_stk(const char* fmt, void* stk) {
    struct Aarch64VaList { void* stack; void* gr_top; void* vr_top; int gr_offs; int vr_offs; };
    Aarch64VaList v{stk, nullptr, nullptr, 0, 0};
    va_list ap;
    std::memcpy(&ap, &v, sizeof(ap));
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "libcpp verbose abort", ap);
    MLR_LOGE(kTag, "%s", buf);
    std::abort();
}
extern "C" void d_verbose_abort(const char* fmt, ...);
__asm__(
    ".text\n"
    ".align 2\n"
    ".global d_verbose_abort\n"
    "d_verbose_abort:\n"
    "  mov x1, sp\n"
    "  b mlr_verbose_abort_stk\n"
);
#else
void d_verbose_abort(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char buf[1024];
    std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "libcpp verbose abort", ap);
    va_end(ap);
    MLR_LOGE(kTag, "%s", buf);
    std::abort();
}
#endif

void d_random_device_ctor(void* self, const DarwinString* /*token*/) {
    if (self) std::memset(self, 0, 8);
}
unsigned int d_random_device_call(void* /*self*/) {
    return arc4random();
}
void d_random_device_dtor(void* /*self*/) {}

// --- Function-local statics of the game (__cxa_guard_acquire / release / abort) ---
// The game's code tests byte 0 of the 64-bit Itanium guard itself (load-acquire, bit 0 = initialized) and calls
// __cxa_guard_acquire only while that bit is clear. The other bytes belong to whoever implements the calls: here byte 1
// holds the state (kGuardPending / kGuardWaiting) and bytes 4..7 the tid of the thread that runs the initializer.
//
// Until 0.1.93 the NDK's libc++abi served these calls; it aborts when the thread that runs an initializer asks for the
// same guard again ("__cxa_guard_acquire detected recursive initialization", as Apple's libc++abi does). Unreal Engine 5
// reaches that from its busy waits: Palworld 0.1.90 (tombstone_14, 'Background Work'):
//   CreateStreamingRequest -> EnsureCanStreamBulkData: static FIgnoreInlineDataReloadEnsures (guard acquired)
//   -> FConfigCacheIni::LoadLocalIniFile("Engine") -> FPakCompressedReaderPolicy::Serialize
//   -> FAsyncTaskBase::SyncCompletion -> LowLevelTasks::FScheduler::BusyWaitInternal (runs another queued task)
//   -> FMipUpdateTask -> FTexture2DStreamIn_IO::SetIORequests -> CreateStreamingRequest -> the same guard -> abort.
// The busy wait runs a queued task only while the pak decompression it waits for is still running on another worker,
// which the first launch after a shader cache reset (every worker compiling pipelines) makes likely.
// A thread that asks again for a guard it is initializing now runs the initializer again (the pre-C++11 behaviour of a
// static without a guard) instead of aborting: the nested caller gets a constructed object, the guard stays pending
// for the other threads until the outermost initializer releases it, so they only ever see the final object. Logged.
namespace guard {

constexpr uint8_t kGuardPending = 0x2;
constexpr uint8_t kGuardWaiting = 0x4;

std::mutex g_mutex;
std::condition_variable g_cond;
std::atomic<uint32_t> g_reentries{0};

struct Nested {
    uint64_t* guard;
    uint32_t depth;  // nested acquisitions on this thread still to be released or aborted
};
constexpr int kMaxNested = 16;
thread_local Nested t_nested[kMaxNested];
thread_local int t_nested_count = 0;

std::atomic<uint8_t>* complete_byte(uint64_t* g) { return reinterpret_cast<std::atomic<uint8_t>*>(g); }
uint8_t& state_byte(uint64_t* g) { return reinterpret_cast<uint8_t*>(g)[1]; }
uint32_t& owner_tid(uint64_t* g) { return reinterpret_cast<uint32_t*>(g)[1]; }

// Returns true when this call ends a nested acquisition (the guard stays pending for the outer initializer).
bool leave_nested(uint64_t* g) {
    for (int i = 0; i < t_nested_count; ++i) {
        if (t_nested[i].guard != g) continue;
        if (--t_nested[i].depth == 0) t_nested[i] = t_nested[--t_nested_count];
        return true;
    }
    return false;
}

int acquire(uint64_t* g, const void* caller) {
    if (complete_byte(g)->load(std::memory_order_acquire) & 1) return 0;
    const uint32_t self = static_cast<uint32_t>(::gettid());
    std::unique_lock lock(g_mutex);
    for (;;) {
        if (complete_byte(g)->load(std::memory_order_relaxed) & 1) return 0;
        const uint8_t st = state_byte(g);
        if (!(st & kGuardPending)) {
            state_byte(g) = kGuardPending;
            owner_tid(g) = self;
            return 1;
        }
        if (owner_tid(g) == self) break;  // this thread is inside the initializer of this very static
        state_byte(g) = st | kGuardWaiting;
        g_cond.wait(lock);
    }
    bool tracked = false;
    for (int i = 0; i < t_nested_count; ++i) {
        if (t_nested[i].guard == g) {
            ++t_nested[i].depth;
            tracked = true;
            break;
        }
    }
    if (!tracked && t_nested_count < kMaxNested) {
        t_nested[t_nested_count++] = {g, 1};
        tracked = true;
    }
    lock.unlock();
    const uint32_t n = g_reentries.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 32 || (n & (n - 1)) == 0) {
        char tname[32] = "?";
        pthread_getname_np(pthread_self(), tname, sizeof(tname));
        MLR_LOGW(kTag,
                 "__cxa_guard_acquire: guard %p asked for again by the thread that runs its initializer (thread '%s', "
                 "caller game vm 0x%llx, #%u): the initializer runs again for the nested caller instead of the "
                 "abort of libc++abi%s", static_cast<void*>(g), tname,
                 static_cast<unsigned long long>(objc::game_vm_address(caller)), n,
                 tracked ? "" : "; more than 16 nested guards on this thread, its release completes the guard early");
    }
    return 1;
}

void release(uint64_t* g) {
    if (leave_nested(g)) return;
    std::lock_guard lock(g_mutex);
    const bool waiting = (state_byte(g) & kGuardWaiting) != 0;
    state_byte(g) = 0;
    owner_tid(g) = 0;
    complete_byte(g)->store(1, std::memory_order_release);
    if (waiting) g_cond.notify_all();
}

void abort(uint64_t* g) {
    if (leave_nested(g)) return;
    std::lock_guard lock(g_mutex);
    const bool waiting = (state_byte(g) & kGuardWaiting) != 0;
    state_byte(g) = 0;
    owner_tid(g) = 0;
    if (waiting) g_cond.notify_all();
}

}  // namespace guard

}  // namespace

extern "C" int mlr_cxa_guard_acquire(uint64_t* g) {
    return machlator::darwin::guard::acquire(g, __builtin_return_address(0));
}
extern "C" void mlr_cxa_guard_release(uint64_t* g) { machlator::darwin::guard::release(g); }
extern "C" void mlr_cxa_guard_abort(uint64_t* g) { machlator::darwin::guard::abort(g); }

// Darwin-ABI pthread primitives from darwin_threads.cpp (translate 0x32AAABA7 / 0x3CB0B1BB)
extern "C" {
int darwin_pthread_mutexattr_init(machlator::darwin::DarwinPthreadMutexAttr*);
int darwin_pthread_mutexattr_destroy(machlator::darwin::DarwinPthreadMutexAttr*);
int darwin_pthread_mutexattr_settype(machlator::darwin::DarwinPthreadMutexAttr*, int);
int darwin_pthread_mutex_init(machlator::darwin::DarwinPthreadMutex*, const machlator::darwin::DarwinPthreadMutexAttr*);
int darwin_pthread_mutex_destroy(machlator::darwin::DarwinPthreadMutex*);
int darwin_pthread_mutex_lock(machlator::darwin::DarwinPthreadMutex*);
int darwin_pthread_mutex_trylock(machlator::darwin::DarwinPthreadMutex*);
int darwin_pthread_mutex_unlock(machlator::darwin::DarwinPthreadMutex*);
int darwin_pthread_cond_destroy(machlator::darwin::DarwinPthreadCond*);
int darwin_pthread_cond_wait(machlator::darwin::DarwinPthreadCond*, machlator::darwin::DarwinPthreadMutex*);
int darwin_pthread_cond_timedwait(machlator::darwin::DarwinPthreadCond*, machlator::darwin::DarwinPthreadMutex*, const machlator::darwin::DarwinTimespec*);
int darwin_pthread_cond_signal(machlator::darwin::DarwinPthreadCond*);
int darwin_pthread_cond_broadcast(machlator::darwin::DarwinPthreadCond*);
}

namespace {

using machlator::darwin::DarwinPthreadCond;
using machlator::darwin::DarwinPthreadMutex;
using machlator::darwin::DarwinPthreadMutexAttr;
using machlator::darwin::DarwinTimespec;

// Apple std::__1::mutex is 64B wrapping Darwin pthread_mutex_t (sig = 0x32AAABA7).
// The autorelease checkpoint (objc_runtime.hpp) is keyed on this call's return address: one compare when it does not
// match. It runs before the lock is taken, so releasing objects never happens under the game's mutex.
void d_mutex_lock(DarwinPthreadMutex* m) {
    machlator::objc::autorelease_checkpoint(__builtin_return_address(0));
    if (!m) return;
    int rc = darwin_pthread_mutex_lock(m);
    if (rc != 0) std::__ndk1::__throw_system_error(rc, "mutex lock failed");
}
bool d_mutex_try_lock(DarwinPthreadMutex* m) {
    return m && darwin_pthread_mutex_trylock(m) == 0;
}
void d_mutex_unlock(DarwinPthreadMutex* m) {
    if (m) darwin_pthread_mutex_unlock(m);
}
void d_mutex_dtor(DarwinPthreadMutex* m) {
    if (m) darwin_pthread_mutex_destroy(m);
}

// Apple std::__1::recursive_mutex is also 64B wrapping Darwin pthread_mutex_t.
void d_rmutex_ctor(DarwinPthreadMutex* m) {
    if (!m) return;
    DarwinPthreadMutexAttr attr{};
    darwin_pthread_mutexattr_init(&attr);
    darwin_pthread_mutexattr_settype(&attr, 2 /*PTHREAD_MUTEX_RECURSIVE*/);
    darwin_pthread_mutex_init(m, &attr);
    darwin_pthread_mutexattr_destroy(&attr);
}
void d_rmutex_lock(DarwinPthreadMutex* m) {
    if (!m) return;
    if (m->sig != 0x4D324452LL) d_rmutex_ctor(m);
    int rc = darwin_pthread_mutex_lock(m);
    if (rc != 0) std::__ndk1::__throw_system_error(rc, "recursive_mutex lock failed");
}
void d_rmutex_unlock(DarwinPthreadMutex* m) {
    if (m) darwin_pthread_mutex_unlock(m);
}
void d_rmutex_dtor(DarwinPthreadMutex* m) {
    if (m) darwin_pthread_mutex_destroy(m);
}

// Apple std::__1::condition_variable is 48B wrapping Darwin pthread_cond_t (sig = 0x3CB0B1BB).
// unique_lock<mutex> stores { mutex* __m_; bool __owns_; }.
void d_cv_wait(DarwinPthreadCond* c, DarwinPthreadMutex** lk) {
    if (c && lk && *lk) darwin_pthread_cond_wait(c, *lk);
}
void d_cv_do_timed_wait(DarwinPthreadCond* c, DarwinPthreadMutex** lk, int64_t tp_ns) {
    if (!c || !lk || !*lk) return;
    DarwinTimespec ts{};
    if (tp_ns > 0) {
        ts.tv_sec = tp_ns / 1000000000LL;
        ts.tv_nsec = tp_ns % 1000000000LL;
    }
    darwin_pthread_cond_timedwait(c, *lk, &ts);
}
void d_cv_notify_one(DarwinPthreadCond* c) {
    if (c) darwin_pthread_cond_signal(c);
}
void d_cv_notify_all(DarwinPthreadCond* c) {
    if (c) darwin_pthread_cond_broadcast(c);
}
void d_cv_dtor(DarwinPthreadCond* c) {
    if (c) darwin_pthread_cond_destroy(c);
}

// Binary-identical layout to Apple std::__1::__shared_mutex_base (168 bytes) and
// std::__1::shared_timed_mutex so inline ~__shared_mutex_base() field dtors work safely.
struct DarwinSharedMutexBase {
    DarwinPthreadMutex mut;
    DarwinPthreadCond gate1;
    DarwinPthreadCond gate2;
    uint32_t state;
    uint32_t pad;
};
static_assert(sizeof(DarwinSharedMutexBase) == 168);

constexpr uint32_t kWriteEntered = 1U << 31;
constexpr uint32_t kReadersMask = ~kWriteEntered;

void d_shared_mutex_ctor(DarwinSharedMutexBase* sm) {
    if (sm) std::memset(sm, 0, sizeof(*sm));
}
void d_shared_mutex_lock(DarwinSharedMutexBase* sm) {
    if (!sm) return;
    darwin_pthread_mutex_lock(&sm->mut);
    while (sm->state & kWriteEntered) {
        darwin_pthread_cond_wait(&sm->gate1, &sm->mut);
    }
    sm->state |= kWriteEntered;
    while (sm->state & kReadersMask) {
        darwin_pthread_cond_wait(&sm->gate2, &sm->mut);
    }
    darwin_pthread_mutex_unlock(&sm->mut);
}
bool d_shared_mutex_try_lock(DarwinSharedMutexBase* sm) {
    if (!sm) return false;
    darwin_pthread_mutex_lock(&sm->mut);
    bool acquired = (sm->state == 0);
    if (acquired) sm->state = kWriteEntered;
    darwin_pthread_mutex_unlock(&sm->mut);
    return acquired;
}
void d_shared_mutex_unlock(DarwinSharedMutexBase* sm) {
    if (!sm) return;
    darwin_pthread_mutex_lock(&sm->mut);
    sm->state = 0;
    darwin_pthread_cond_broadcast(&sm->gate1);
    darwin_pthread_mutex_unlock(&sm->mut);
}
void d_shared_mutex_lock_shared(DarwinSharedMutexBase* sm) {
    if (!sm) return;
    darwin_pthread_mutex_lock(&sm->mut);
    while ((sm->state & kWriteEntered) || ((sm->state & kReadersMask) == kReadersMask)) {
        darwin_pthread_cond_wait(&sm->gate1, &sm->mut);
    }
    uint32_t num_readers = (sm->state & kReadersMask) + 1;
    sm->state = (sm->state & kWriteEntered) | num_readers;
    darwin_pthread_mutex_unlock(&sm->mut);
}
void d_shared_mutex_unlock_shared(DarwinSharedMutexBase* sm) {
    if (!sm) return;
    darwin_pthread_mutex_lock(&sm->mut);
    uint32_t num_readers = (sm->state & kReadersMask) - 1;
    sm->state = (sm->state & kWriteEntered) | num_readers;
    if (sm->state & kWriteEntered) {
        if (num_readers == 0) darwin_pthread_cond_signal(&sm->gate2);
    } else if (num_readers == kReadersMask - 1) {
        darwin_pthread_cond_signal(&sm->gate1);
    }
    darwin_pthread_mutex_unlock(&sm->mut);
}

}  // namespace

// Resolve NDK std::__ndk1 symbols directly via asm symbol labels so we can bind
// identical-ABI non-string symbols (chrono, thread, locale, exceptions, etc.)
extern "C" {

// std::thread's join and detach are not the NDK's: d_thread_join / d_thread_detach below (the game's pthread_t).
void ndk_thread_dtor(std::thread*) __asm__("_ZNSt6__ndk16threadD1Ev");

void ndk_shared_weak_dtor(void*) __asm__("_ZNSt6__ndk119__shared_weak_countD2Ev");
void ndk_shared_weak_release(void*) __asm__("_ZNSt6__ndk119__shared_weak_count14__release_weakEv");
void* ndk_shared_weak_lock(void*) __asm__("_ZNSt6__ndk119__shared_weak_count4lockEv");
const void* ndk_shared_weak_get_deleter(const void*, const std::type_info&) __asm__("_ZNKSt6__ndk119__shared_weak_count13__get_deleterERKSt9type_info");

void* ndk_get_sp_mut(const void*) __asm__("_ZNSt6__ndk112__get_sp_mutEPKv");
void ndk_sp_mut_lock(void*) __asm__("_ZNSt6__ndk18__sp_mut4lockEv");
void ndk_sp_mut_unlock(void*) __asm__("_ZNSt6__ndk18__sp_mut6unlockEv");

int64_t ndk_steady_now() __asm__("_ZNSt6__ndk16chrono12steady_clock3nowEv");
int64_t ndk_system_now() __asm__("_ZNSt6__ndk16chrono12system_clock3nowEv");
time_t ndk_system_to_time_t(const void*) __asm__("_ZNSt6__ndk16chrono12system_clock9to_time_tERKNS0_10time_pointIS1_NS0_8durationIxNS_5ratioILl1ELl1000000EEEEEEE");
int64_t ndk_system_from_time_t(time_t) __asm__("_ZNSt6__ndk16chrono12system_clock11from_time_tEl");

const void* ndk_system_category() __asm__("_ZNSt6__ndk115system_categoryEv");
const void* ndk_generic_category() __asm__("_ZNSt6__ndk116generic_categoryEv");
void ndk_throw_system_error(int, const char*) __asm__("_ZNSt6__ndk120__throw_system_errorEiPKc");

void ndk_next_prime(size_t) __asm__("_ZNSt6__ndk112__next_primeEm");
void* ndk_align(size_t, size_t, void*&, size_t&) __asm__("_ZNSt6__ndk15alignEmmRPvRm");

void ndk_throw_runtime_err(const char*) __asm__("_ZNSt6__ndk121__throw_runtime_errorEPKc");
void ndk_logic_err_c1(void*, const char*) __asm__("_ZNSt11logic_errorC1EPKc");
void ndk_logic_err_c2(void*, const char*) __asm__("_ZNSt11logic_errorC2EPKc");
void ndk_logic_err_copy(void*, const void*) __asm__("_ZNSt11logic_errorC1ERKS_");
void ndk_logic_err_d1(void*) __asm__("_ZNSt11logic_errorD1Ev");
void ndk_logic_err_d2(void*) __asm__("_ZNSt11logic_errorD2Ev");
const char* ndk_logic_err_what(const void*) __asm__("_ZNKSt11logic_error4whatEv");
void ndk_runtime_err_c1(void*, const char*) __asm__("_ZNSt13runtime_errorC1EPKc");
void ndk_runtime_err_c2(void*, const char*) __asm__("_ZNSt13runtime_errorC2EPKc");
void ndk_runtime_err_copy(void*, const void*) __asm__("_ZNSt13runtime_errorC2ERKS_");
void ndk_runtime_err_d1(void*) __asm__("_ZNSt13runtime_errorD1Ev");
void ndk_runtime_err_d2(void*) __asm__("_ZNSt13runtime_errorD2Ev");
const char* ndk_runtime_err_what(const void*) __asm__("_ZNKSt13runtime_error4whatEv");
void ndk_bad_alloc_c1(void*) __asm__("_ZNSt9bad_allocC1Ev");
void ndk_bad_alloc_d1(void*) __asm__("_ZNSt9bad_allocD1Ev");
void ndk_bad_cast_c1(void*) __asm__("_ZNSt8bad_castC1Ev");
void ndk_bad_cast_d1(void*) __asm__("_ZNSt8bad_castD1Ev");
void ndk_bad_arr_c1(void*) __asm__("_ZNSt20bad_array_new_lengthC1Ev");
void ndk_bad_arr_d1(void*) __asm__("_ZNSt20bad_array_new_lengthD1Ev");
void ndk_exc_d2(void*) __asm__("_ZNSt9exceptionD2Ev");
const char* ndk_exc_what(const void*) __asm__("_ZNKSt9exception4whatEv");
void ndk_len_err_d1(void*) __asm__("_ZNSt12length_errorD1Ev");
void ndk_oor_err_d1(void*) __asm__("_ZNSt12out_of_rangeD1Ev");
void ndk_dom_err_d1(void*) __asm__("_ZNSt12domain_errorD1Ev");
void ndk_bad_weak_d1(void*) __asm__("_ZNSt6__ndk112bad_weak_ptrD1Ev");
void ndk_bad_fn_d1(void*) __asm__("_ZNSt6__ndk117bad_function_callD1Ev");
extern void* ndk_vtv_class_ti[] __asm__("_ZTVN10__cxxabiv117__class_type_infoE");
extern void* ndk_vtv_si_ti[] __asm__("_ZTVN10__cxxabiv120__si_class_type_infoE");
extern void* ndk_vtv_vmi_ti[] __asm__("_ZTVN10__cxxabiv121__vmi_class_type_infoE");
extern void* ndk_vtv_ptr_ti[] __asm__("_ZTVN10__cxxabiv119__pointer_type_infoE");
extern void* ndk_vtv_fn_ti[] __asm__("_ZTVN10__cxxabiv120__function_type_infoE");
extern void* ndk_zti_runtime_err[] __asm__("_ZTISt13runtime_error");
extern void* ndk_zti_bad_alloc[] __asm__("_ZTISt9bad_alloc");
extern void* ndk_zti_bad_cast[] __asm__("_ZTISt8bad_cast");
extern void* ndk_zti_exc[] __asm__("_ZTISt9exception");
extern void* ndk_zti_len_err[] __asm__("_ZTISt12length_error");
extern void* ndk_zti_oor_err[] __asm__("_ZTISt12out_of_range");
extern void* ndk_zti_regex_err[] __asm__("_ZTINSt6__ndk111regex_errorE");
extern void* ndk_zti_bad_weak[] __asm__("_ZTINSt6__ndk112bad_weak_ptrE");
extern void* ndk_zti_err_cat[] __asm__("_ZTINSt6__ndk114error_categoryE");
extern void* ndk_zti_sw_cnt[] __asm__("_ZTINSt6__ndk119__shared_weak_countE");
extern void* ndk_zti_loc_facet[] __asm__("_ZTINSt6__ndk16locale5facetE");
extern void* ndk_zti_istream[] __asm__("_ZTINSt6__ndk113basic_istreamIcNS_11char_traitsIcEEEE");
extern void* ndk_zti_ostream[] __asm__("_ZTINSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEEE");
extern void* ndk_zti_iostream[] __asm__("_ZTINSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEEE");
extern void* ndk_zti_ios_fail[] __asm__("_ZTINSt6__ndk18ios_base7failureE");
extern void* ndk_ztv_istream[] __asm__("_ZTVNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEEE");
extern void* ndk_ztv_dom_err[] __asm__("_ZTVSt12domain_error");
extern void* ndk_ztv_len_err[] __asm__("_ZTVSt12length_error");
extern void* ndk_ztv_oor_err[] __asm__("_ZTVSt12out_of_range");
extern void* ndk_ztv_bad_weak[] __asm__("_ZTVNSt6__ndk112bad_weak_ptrE");
extern void* ndk_ztv_streambuf[] __asm__("_ZTVNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEEE");
extern void* ndk_ztt_sstream[] __asm__("_ZTTNSt6__ndk118basic_stringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_ztv_sstream[] __asm__("_ZTVNSt6__ndk118basic_stringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_cout[] __asm__("_ZNSt6__ndk14coutE");
extern void* ndk_cerr[] __asm__("_ZNSt6__ndk14cerrE");
extern void* ndk_nothrow[] __asm__("_ZSt7nothrow");

struct DarwinLocalePod {
    void* p;
};

void _ZNSt6__ndk18ios_base4initEPv(void*, void*);
void _ZNSt6__ndk18ios_base5clearEj(void*, unsigned int);
void _ZNSt6__ndk18ios_base33__set_badbit_and_consider_rethrowEv(void*);
DarwinLocalePod _ZNKSt6__ndk18ios_base6getlocEv(const void*);
void* _ZNSt6__ndk19basic_iosIcNS_11char_traitsIcEEED2Ev(void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE3putEc(void*, char);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE5flushEv(void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE5writeEPKcl(void*, const char*, long);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_(void*, void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev(void*);
void _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED0Ev(void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED1Ev(void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED2Ev(void*, void*);
void _ZTv0_n24_NSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED0Ev(void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEPNS_15basic_streambufIcS2_EE(void*, void*);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEb(void*, bool);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEd(void*, double);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEi(void*, int);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEj(void*, unsigned int);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEm(void*, unsigned long);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEt(void*, unsigned short);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEx(void*, long long);
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEy(void*, unsigned long long);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b(void*, void*, bool);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED2Ev(void*, void*);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED1Ev(void*);
void _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED0Ev(void*);
void _ZTv0_n24_NSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED0Ev(void*);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEv(void*);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getERc(void*, char&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEPcl(void*, char*, long);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEPclc(void*, char*, long, char);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE4readEPcl(void*, char*, long);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli(void*, long, int);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE7getlineEPcl(void*, char*, long);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE7getlineEPclc(void*, char*, long, char);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERd(void*, double&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERf(void*, float&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERj(void*, unsigned int&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERl(void*, long&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERt(void*, unsigned short&);
void* _ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERy(void*, unsigned long long&);
void* _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEEC2Ev(void*);
void* _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEED2Ev(void*);
int _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE4syncEv(void*);
void _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE5imbueERKNS_6localeE(void*, const void*);
int _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE5uflowEv(void*);
void* _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6setbufEPcl(void*, char*, long);
long _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6xsgetnEPcl(void*, char*, long);
long _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6xsputnEPKcl(void*, const char*, long);
int _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE8overflowEi(void*, int);
int _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9pbackfailEi(void*, int);
long _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9showmanycEv(void*);
int _ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9underflowEv(void*);
void _ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev(void*);
void* _ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED1Ev(void*);
void* _ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED2Ev(void*, void*);
void _ZThn16_NSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev(void*);
void _ZTv0_n24_NSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev(void*);
void* _ZNSt6__ndk16localeC1Ev(void*);
void* _ZNSt6__ndk16localeC1ERKS0_(void*, const void*);
void* _ZNSt6__ndk16localeD1Ev(void*);
void* _ZNSt6__ndk16localeaSERKS0_(void*, const void*);
bool _ZNKSt6__ndk16locale9has_facetERNS0_2idE(const void*, void*);
void _ZNSt6__ndk16locale5facet16__on_zero_sharedEv(void*);
void* _ZNSt6__ndk16locale5facetD2Ev(void*);
long _ZNSt6__ndk16locale2id5__getEv(void*);
const void* _ZNSt6__ndk16locale7classicEv();
bool _ZNKSt6__ndk16localeeqERKS0_(const void*, const void*);
extern void* _ZNSt6__ndk15ctypeIcE2idE[];
extern void* _ZNSt6__ndk15ctypeIwE2idE[];
extern void* _ZNSt6__ndk17collateIcE2idE[];
extern void* _ZNSt6__ndk18numpunctIcE2idE[];
extern void* _ZNSt6__ndk18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE[];
void _ZNKSt6__ndk18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE3getES4_S4_RNS_8ios_baseERjP2tmPKcSC_(
    const void*, void*, void*, void*, void*, unsigned int&, void*, const char*, const char*);
uint32_t _ZNKSt6__ndk123__match_any_but_newlineIcE6__execERNS_7__stateIcEE(const void*, void*);
void* _ZNSt6__ndk111regex_errorC1ENS_15regex_constants10error_typeE(void*, int);
void* _ZNSt6__ndk111regex_errorD1Ev(void*);
void* _ZNSt6__ndk112system_errorC1ENS_10error_codeE(void*, std::error_code);
void* _ZNSt6__ndk112system_errorC1ENS_10error_codeEPKc(void*, std::error_code, const char*);
void* _ZNSt6__ndk112system_errorD1Ev(void*);
void _ZNSt6__ndk114error_categoryD2Ev(void*);
struct DarwinErrCondPod {
    int val;
    const void* cat;
};
DarwinErrCondPod _ZNKSt6__ndk114error_category23default_error_conditionEi(const void*, int);
bool _ZNKSt6__ndk114error_category10equivalentEiRKNS_15error_conditionE(const void*, int, const std::error_condition&);
bool _ZNKSt6__ndk114error_category10equivalentERKNS_10error_codeEi(const void*, const std::error_code&, int);
void* _ZNSt11logic_errorC2ERKS_(void*, const void*);
void* _ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEEC1Ev(void*);
void* _ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEED1Ev(void*);
void* _ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj(void*, const char*, unsigned int);
}

// Darwin __thread_struct & __thread_local_data (used by libREDGalaxy64 / std::thread)
struct DarwinThreadStruct {
    void* imp;
};
pthread_key_t g_tls_struct_key;
pthread_once_t g_tls_struct_once = PTHREAD_ONCE_INIT;
uint64_t g_tls_struct_slot = 0;

void init_tls_struct_key() {
    pthread_key_create(&g_tls_struct_key, nullptr);
    g_tls_struct_slot = static_cast<uint64_t>(static_cast<uint32_t>(g_tls_struct_key));
}

void* d_thread_local_data() {
    pthread_once(&g_tls_struct_once, init_tls_struct_key);
    return &g_tls_struct_slot;
}

DarwinThreadStruct* d_thread_struct_ctor(DarwinThreadStruct* s) {
    if (s) s->imp = nullptr;
    return s;
}

DarwinThreadStruct* d_thread_struct_dtor(DarwinThreadStruct* s) {
    if (s) s->imp = nullptr;
    return s;
}

// std::thread::join / detach. The object holds one pthread_t (__t_), and the game's own inline constructor filled it
// through pthread_create: since 0.3.37 that is the game's handle (guest_pthread.hpp), not bionic's pthread_t. Up to
// 0.3.50 both calls went to the NDK's std::thread, which handed the handle to bionic's pthread_join / pthread_detach;
// bionic ends the process on a pthread_t it never made ("invalid pthread_t passed to pthread_join"). Seen as an
// abort() inside std::thread::join in GOG Galaxy's start (libGalaxy.dylib, Hollow Knight: Silksong, log 2026-12-13
// 013343); every game that joins a std::thread was hit. They go through the runtime's own join / detach, which know
// the handle, with libc++'s own rules: no thread (0) is EINVAL, a failure is a std::system_error.
void d_thread_join(std::thread* self) {
    auto* t = reinterpret_cast<pthread_t*>(self);
    int ec = EINVAL;
    if (t && *t != 0) {
        ec = darwin_pthread_join_handle(*t, nullptr);
        if (ec == 0) *t = 0;
    }
    if (ec) std::__throw_system_error(ec, "thread::join failed");
}

void d_thread_detach(std::thread* self) {
    auto* t = reinterpret_cast<pthread_t*>(self);
    int ec = EINVAL;
    if (t && *t != 0) {
        ec = darwin_pthread_detach_handle(*t);
        if (ec == 0) *t = 0;
    }
    if (ec) std::__throw_system_error(ec, "thread::detach failed");
}

// std::promise<void> / std::future<void> / std::__assoc_sub_state with Apple's layout (libc++ <future>, arm64):
//   __shared_count { vptr; long __shared_owners_; }   owners - 1 (0 = one owner)
//   exception_ptr __exception_;                         +16
//   mutex __mut_;                                       +24  (Darwin pthread_mutex_t, 64 bytes)
//   condition_variable __cv_;                           +88  (Darwin pthread_cond_t, 48 bytes)
//   unsigned __state_;                                  +136
// Inline code of the game reads and writes these fields and calls the virtual __on_zero_shared through the vtable
// (__release_shared is inline), and __assoc_state<T> of promise<T> derives from this class in the game's own code.
// Until 0.1.57 the bridge kept its own state object and returned get_future()'s future<void> in x0, while Apple's ABI
// returns that object (not trivially copyable) through x8: the game's future then held garbage, and its inline wait()
// called __assoc_sub_state::wait() on 0x1 (Palworld, Discord partner SDK: SIGSEGV addr=0x11 in mutex::lock).
struct AppleAssocSubState {
    void* const* vptr;
    long shared_owners;
    void* exception;
    DarwinPthreadMutex mut;
    DarwinPthreadCond cv;
    unsigned state;
};
static_assert(offsetof(AppleAssocSubState, exception) == 16);
static_assert(offsetof(AppleAssocSubState, mut) == 24);
static_assert(offsetof(AppleAssocSubState, cv) == 88);
static_assert(offsetof(AppleAssocSubState, state) == 136);
static_assert(sizeof(AppleAssocSubState) == 144);
constexpr unsigned kFutConstructed = 1, kFutAttached = 2, kFutReady = 4, kFutDeferred = 8;

struct DarwinPromiseVoid {
    AppleAssocSubState* state = nullptr;
};

std::exception_ptr& fut_exc(AppleAssocSubState* s) {
    static_assert(sizeof(std::exception_ptr) == sizeof(void*));
    return *reinterpret_cast<std::exception_ptr*>(&s->exception);
}
void fut_log_once(const char* what) {
    static std::atomic<uint32_t> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) < 16) MLR_LOGW(kTag, "std::future: %s", what);
}

// __assoc_sub_state's destructor (D1/D2): its members, as Apple's implicit one destroys them.
AppleAssocSubState* d_assoc_sub_state_dtor(AppleAssocSubState* s) {
    if (!s) return s;
    fut_exc(s).~exception_ptr();
    darwin_pthread_cond_destroy(&s->cv);
    darwin_pthread_mutex_destroy(&s->mut);
    return s;
}
void d_assoc_sub_state_deleting_dtor(AppleAssocSubState* s) {
    if (!s) return;
    d_assoc_sub_state_dtor(s);
    ::operator delete(s);
}
// __on_zero_shared: the last owner went away (virtual; derived states of the game override it).
void d_assoc_sub_state_on_zero_shared(AppleAssocSubState* s) {
    if (s) reinterpret_cast<void (*)(AppleAssocSubState*)>(s->vptr[1])(s);  // the deleting destructor (D0)
}
void d_assoc_sub_state_execute(AppleAssocSubState*) {
    fut_log_once("__assoc_sub_state::__execute called (a deferred std::async task); not supported, ignored");
}
// Apple's vtable of __assoc_sub_state: offset-to-top, typeinfo, then D1, D0, __on_zero_shared, __execute.
// Symbols bind to it with addend 16 (the address point).
void* g_assoc_sub_state_vtable[6] = {
    nullptr, nullptr, reinterpret_cast<void*>(&d_assoc_sub_state_dtor),
    reinterpret_cast<void*>(&d_assoc_sub_state_deleting_dtor), reinterpret_cast<void*>(&d_assoc_sub_state_on_zero_shared),
    reinterpret_cast<void*>(&d_assoc_sub_state_execute)};

AppleAssocSubState* new_assoc_sub_state() {
    auto* s = static_cast<AppleAssocSubState*>(::operator new(sizeof(AppleAssocSubState)));
    std::memset(s, 0, sizeof(*s));
    s->vptr = &g_assoc_sub_state_vtable[2];
    s->mut.sig = kDarwinMutexSigInit;  // as Apple's constexpr mutex() / condition_variable() leave them
    s->cv.sig = kDarwinCondSigInit;
    return s;
}
void fut_add_shared(AppleAssocSubState* s) { __atomic_fetch_add(&s->shared_owners, 1, __ATOMIC_RELAXED); }
void fut_release_shared(AppleAssocSubState* s) {
    if (__atomic_fetch_sub(&s->shared_owners, 1, __ATOMIC_ACQ_REL) == 0) {
        reinterpret_cast<void (*)(AppleAssocSubState*)>(s->vptr[2])(s);  // __on_zero_shared
    }
}
bool fut_has_value(const AppleAssocSubState* s) { return (s->state & kFutConstructed) || s->exception != nullptr; }

void d_assoc_sub_state_make_ready(AppleAssocSubState* s) {
    if (!s) return;
    darwin_pthread_mutex_lock(&s->mut);
    s->state |= kFutReady;
    darwin_pthread_mutex_unlock(&s->mut);
    darwin_pthread_cond_broadcast(&s->cv);
}
void d_assoc_sub_state_set_value(AppleAssocSubState* s) {
    if (!s) return;
    darwin_pthread_mutex_lock(&s->mut);
    if (fut_has_value(s)) fut_log_once("set_value on a state that has a value (promise_already_satisfied)");
    s->state |= kFutConstructed | kFutReady;
    darwin_pthread_mutex_unlock(&s->mut);
    darwin_pthread_cond_broadcast(&s->cv);
}
// set_exception(exception_ptr): the argument is not trivially copyable, so it arrives as a pointer to the caller's copy.
void d_assoc_sub_state_set_exception(AppleAssocSubState* s, std::exception_ptr* p) {
    if (!s) return;
    darwin_pthread_mutex_lock(&s->mut);
    if (fut_has_value(s)) fut_log_once("set_exception on a state that has a value (promise_already_satisfied)");
    if (p) fut_exc(s) = *p;
    s->state |= kFutReady;
    darwin_pthread_mutex_unlock(&s->mut);
    darwin_pthread_cond_broadcast(&s->cv);
}
// __sub_wait(unique_lock<mutex>&): the caller holds the state's mutex; unique_lock = { mutex*, bool }.
void d_assoc_sub_state_sub_wait(AppleAssocSubState* s, DarwinPthreadMutex** lk) {
    if (!s || !lk || !*lk) return;
    if (s->state & kFutReady) return;
    if (s->state & kFutDeferred) {
        s->state &= ~kFutDeferred;
        darwin_pthread_mutex_unlock(*lk);
        reinterpret_cast<void (*)(AppleAssocSubState*)>(s->vptr[3])(s);  // __execute
        darwin_pthread_mutex_lock(*lk);
        return;
    }
    while (!(s->state & kFutReady)) darwin_pthread_cond_wait(&s->cv, *lk);
}
void d_assoc_sub_state_wait(AppleAssocSubState* s) {
    if (!s) return;
    darwin_pthread_mutex_lock(&s->mut);
    DarwinPthreadMutex* m = &s->mut;
    d_assoc_sub_state_sub_wait(s, &m);
    darwin_pthread_mutex_unlock(&s->mut);
}
// copy(): waits, then rethrows the stored exception.
void d_assoc_sub_state_copy(AppleAssocSubState* s) {
    if (!s) return;
    d_assoc_sub_state_wait(s);
    if (s->exception) std::rethrow_exception(fut_exc(s));
}
bool d_assoc_sub_state_is_ready(AppleAssocSubState* s) {
    if (!s) return false;
    darwin_pthread_mutex_lock(&s->mut);
    const bool r = (s->state & kFutReady) != 0;
    darwin_pthread_mutex_unlock(&s->mut);
    return r;
}

DarwinPromiseVoid* d_promise_void_ctor(DarwinPromiseVoid* self) {
    if (self) self->state = new_assoc_sub_state();
    return self;
}
DarwinPromiseVoid* d_promise_void_dtor(DarwinPromiseVoid* self) {
    if (self && self->state) {
        AppleAssocSubState* s = self->state;
        if (!fut_has_value(s) && s->shared_owners > 0) {
            // Apple stores future_error(broken_promise); the waiting future is released without it.
            fut_log_once("promise<void> destroyed without a value while a future waits (broken_promise)");
            d_assoc_sub_state_make_ready(s);
        }
        fut_release_shared(s);
        self->state = nullptr;
    }
    return self;
}
// future<void> in Apple's ABI: { __assoc_sub_state* }, returned by value through x8 (not trivially copyable). This
// type has the same property, so clang returns it the same way.
struct AppleFutureVoidRet {
    AppleAssocSubState* state;
    explicit AppleFutureVoidRet(AppleAssocSubState* s) : state(s) {}
    AppleFutureVoidRet(const AppleFutureVoidRet&) = delete;
    ~AppleFutureVoidRet() {}  // NOLINT: non-trivial on purpose
};
// future<void>::future(__assoc_sub_state*): __attach_future.
void* d_future_void_ctor_state(DarwinPromiseVoid* self, AppleAssocSubState* s) {
    if (!self) return self;
    self->state = s;
    if (s) {
        darwin_pthread_mutex_lock(&s->mut);
        if (s->state & kFutAttached) fut_log_once("future already retrieved (future_already_retrieved)");
        fut_add_shared(s);
        s->state |= kFutAttached;
        darwin_pthread_mutex_unlock(&s->mut);
    }
    return self;
}
AppleFutureVoidRet d_promise_void_get_future(DarwinPromiseVoid* self) {
    if (!self || !self->state) {
        fut_log_once("get_future on a promise without a state (no_state)");
        return AppleFutureVoidRet(nullptr);
    }
    DarwinPromiseVoid tmp;
    d_future_void_ctor_state(&tmp, self->state);
    return AppleFutureVoidRet(tmp.state);
}
void d_promise_void_set_value(DarwinPromiseVoid* self) {
    if (self && self->state) d_assoc_sub_state_set_value(self->state);
}
void d_promise_void_set_exception(DarwinPromiseVoid* self, std::exception_ptr* p) {
    if (self && self->state) d_assoc_sub_state_set_exception(self->state, p);
}
void d_future_void_dtor(DarwinPromiseVoid* self) {
    if (self && self->state) {
        fut_release_shared(self->state);
        self->state = nullptr;
    }
}
// future<void>::get(): the future gives up its state, waits, rethrows a stored exception.
void d_future_void_get(DarwinPromiseVoid* self) {
    if (!self || !self->state) return;
    AppleAssocSubState* s = self->state;
    self->state = nullptr;
    struct Release {
        AppleAssocSubState* s;
        ~Release() { fut_release_shared(s); }
    } rel{s};
    d_assoc_sub_state_copy(s);
}
struct DarwinStrPod {
    union {
        struct {
            char* data;
            size_t size;
            size_t cap_is_long;
        } l;
        struct {
            char data[23];
            uint8_t size_and_flag;
        } s;
    };
    bool is_long() const noexcept { return (s.size_and_flag & 0x80u) != 0; }
    size_t length() const noexcept { return is_long() ? l.size : static_cast<size_t>(s.size_and_flag & 0x7Fu); }
    const char* c_str() const noexcept { return is_long() ? (l.data ? l.data : "") : s.data; }
    char* data_mut() noexcept { return is_long() ? l.data : s.data; }
};

std::string_view dpath_root_directory(const DarwinStrPod* p) {
    if (!p) return {};
    const char* s = p->c_str();
    size_t n = p->length();
    std::filesystem::path np(std::string_view(s, n));
    std::string r = np.root_directory().native();
    if (r.empty() || r.size() > n || std::memcmp(s, r.data(), r.size()) != 0) return {};
    return std::string_view(s, r.size());
}

template <typename S>
void dstr_grow_by_impl(void (*reserve_fn)(S*, size_t), S* self, size_t old_cap, size_t delta,
                       size_t old_sz, size_t n_copy, size_t n_del, size_t n_add) {
    if (!self) return;
    auto* pod = reinterpret_cast<DarwinStrPod*>(self);
    size_t cur_sz = std::min(old_sz, pod->length());
    std::string prefix(pod->c_str(), std::min(n_copy, cur_sz));
    std::string suffix;
    if (n_copy + n_del < cur_sz) {
        suffix.assign(pod->c_str() + n_copy + n_del, cur_sz - (n_copy + n_del));
    }
    size_t need = std::max(old_cap + delta, cur_sz + delta);
    reserve_fn(self, need);
    char* d = pod->data_mut();
    if (!prefix.empty()) std::memcpy(d, prefix.data(), prefix.size());
    if (!suffix.empty()) std::memcpy(d + n_copy + n_add, suffix.data(), suffix.size());
    size_t new_sz = (cur_sz >= n_del ? cur_sz - n_del : 0) + n_add;
    if (pod->is_long()) {
        pod->l.size = new_sz;
    } else {
        pod->s.size_and_flag = static_cast<uint8_t>(new_sz & 0x7Fu);
    }
    d[new_sz] = '\0';
}

// libc++'s __grow_by_and_replace: as __grow_by, with the gap filled from p_new and the size set here (the caller writes
// nothing afterwards). REDGalaxy64 of Cyberpunk 2077's Epic copy calls it while it starts (0.3.21 log): it was
// unresolved, so the string silently kept its old contents. p_new may lie in the string's own buffer, which is freed.
template <typename S>
void dstr_grow_by_and_replace_impl(void (*reserve_fn)(S*, size_t), S* self, size_t old_cap, size_t delta, size_t old_sz,
                                   size_t n_copy, size_t n_del, size_t n_add, const char* p_new) {
    if (!self) return;
    const std::string added = (p_new && n_add) ? std::string(p_new, n_add) : std::string(n_add, '\0');
    dstr_grow_by_impl(reserve_fn, self, old_cap, delta, old_sz, n_copy, n_del, n_add);
    if (n_add) std::memcpy(reinterpret_cast<DarwinStrPod*>(self)->data_mut() + n_copy, added.data(), n_add);
}

DarwinStrPod d_locale_name(const void* /*loc*/) {
    DarwinStrPod out{};
    out.s.data[0] = 'C';
    out.s.data[1] = '\0';
    out.s.size_and_flag = 1;
    return out;
}

// std::locale(const locale& other, const char* name, category cat) and std::locale::global (Civilization VI 1.4.6,
// right in main: unresolved up to 0.2.73, the locale stayed unconstructed and its destructor took SIGSEGV). Both
// libc++ builds keep one __locale_ pointer in std::locale, as the other bridged members above rely on. The category
// bits are the C library's LC_*_MASK values, which differ: Darwin collate 1, ctype 2, messages 4, monetary 8,
// numeric 16, time 32. A name Bionic has no locale for ("de_DE" ...) throws in libc++: the copy of other is used then
// (logged), as the categories it would have replaced stay what they were.
int darwin_locale_category_to_host(int c) {
    int h = 0;
    if (c & 1) h |= LC_COLLATE_MASK;
    if (c & 2) h |= LC_CTYPE_MASK;
    if (c & 4) h |= LC_MESSAGES_MASK;
    if (c & 8) h |= LC_MONETARY_MASK;
    if (c & 16) h |= LC_NUMERIC_MASK;
    if (c & 32) h |= LC_TIME_MASK;
    return h;
}
void* d_locale_ctor_named_category(void* self, const void* other, const char* name, int darwin_cat) {
    const auto& o = *static_cast<const std::locale*>(other);
    const int cat = darwin_locale_category_to_host(darwin_cat);
    try {
        new (self) std::locale(o, name ? name : "C", cat);
        MLR_LOGI(kTag, "std::locale(other, '%s', category 0x%x)", name ? name : "(null)", darwin_cat);
    } catch (const std::exception& e) {
        MLR_LOGW(kTag, "std::locale(other, '%s', category 0x%x): no such locale here (%s): the other locale is kept",
                 name ? name : "(null)", darwin_cat, e.what());
        new (self) std::locale(o);
    }
    return self;  // Apple's arm64 constructors return this
}
std::locale d_locale_global(const void* loc) {
    return std::locale::global(*static_cast<const std::locale*>(loc));
}

template <typename T>
void d_sort_less(T* first, T* last, void* /*comp*/) {
    if (first && last && first < last) {
        std::sort(first, last);
    }
}

template <void* (*DtorFn)(void*)>
void* d_thunk_n16(void* self) {
    return DtorFn(static_cast<uint8_t*>(self) - 16);
}

template <void* (*DtorFn)(void*)>
void* d_vthunk_n24(void* self) {
    uint8_t* base = static_cast<uint8_t*>(self);
    void** vtbl = *reinterpret_cast<void***>(base);
    intptr_t vbase_off = reinterpret_cast<intptr_t>(vtbl[-3]);
    return DtorFn(base + vbase_off);
}

// --- What libGalaxy.dylib and libGameServicesGOG.dylib import (GOG game services) -----------------------------
// None of this was called while the game dropped its services library at start (darwin_dlerror, up to 0.1.129).
// Objects whose layout is the same in Apple's and the NDK's libc++ (facets, exception classes, exception_ptr) are
// bound straight to the NDK's symbols; everything that carries a std::string / std::wstring is written against
// Apple's layout.
extern "C" {
void ndk_codecvt_w_c2() __asm__("_ZNSt6__ndk17codecvtIwc" MLR_MBSTATE "EC2Em");
void ndk_codecvt_w_d2() __asm__("_ZNSt6__ndk17codecvtIwc" MLR_MBSTATE "ED2Ev");
void ndk_cu8w_unshift() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE10do_unshiftER" MLR_MBSTATE "PcS4_RS4_");
void ndk_cu8w_encoding() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE11do_encodingEv");
void ndk_cu8w_max_length() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE13do_max_lengthEv");
void ndk_cu8w_noconv() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE16do_always_noconvEv");
void ndk_cu8w_in() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE5do_inER" MLR_MBSTATE "PKcS5_RS5_PwS7_RS7_");
void ndk_cu8w_out() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE6do_outER" MLR_MBSTATE "PKwS5_RS5_PcS7_RS7_");
void ndk_cu8w_length() __asm__("_ZNKSt6__ndk114__codecvt_utf8IwE9do_lengthER" MLR_MBSTATE "PKcS5_m");
void ndk_narrow_utf8_32_d1() __asm__("_ZNSt6__ndk116__narrow_to_utf8ILm32EED1Ev");
extern void* ndk_codecvt_c_id[] __asm__("_ZNSt6__ndk17codecvtIcc" MLR_MBSTATE "E2idE");
extern void* ndk_codecvt_w_id[] __asm__("_ZNSt6__ndk17codecvtIwc" MLR_MBSTATE "E2idE");
extern void* ndk_messages_c_id[] __asm__("_ZNSt6__ndk18messagesIcE2idE");
extern void* ndk_zti_codecvt_w[] __asm__("_ZTINSt6__ndk17codecvtIwc" MLR_MBSTATE "EE");
extern void* ndk_zti_cu8w[] __asm__("_ZTINSt6__ndk114__codecvt_utf8IwEE");
extern void* ndk_ztv_narrow_utf8_32[] __asm__("_ZTVNSt6__ndk116__narrow_to_utf8ILm32EEE");
// More of libc++ that a UE 5 game imports (Palworld, log 20261206_122839): each is the NDK's own function or object under
// its NDK name. Apple's and the NDK's libc++ agree on what these take: no std::mutex, std::string or long double.
void ndk_cu8u16w_unshift() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE10do_unshiftER" MLR_MBSTATE "PcS4_RS4_");
void ndk_cu8u16w_encoding() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE11do_encodingEv");
void ndk_cu8u16w_max_length() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE13do_max_lengthEv");
void ndk_cu8u16w_noconv() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE16do_always_noconvEv");
void ndk_cu8u16w_in() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE5do_inER" MLR_MBSTATE "PKcS5_RS5_PwS7_RS7_");
void ndk_cu8u16w_out() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE6do_outER" MLR_MBSTATE "PKwS5_RS5_PcS7_RS7_");
void ndk_cu8u16w_length() __asm__("_ZNKSt6__ndk120__codecvt_utf8_utf16IwE9do_lengthER" MLR_MBSTATE "PKcS5_m");
extern void* ndk_time_put_c_id[] __asm__("_ZNSt6__ndk18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE");
void ndk_time_put_c_put() __asm__("_ZNKSt6__ndk18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE3putES4_RNS_8ios_baseEcPK2tmPKcSC_");
extern void* ndk_ztv_ostream[] __asm__("_ZTVNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEEE");
void ndk_ostream_ls_ptr() __asm__("_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEPKv");
void ndk_ostream_ls_float() __asm__("_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEf");
void ndk_ostream_ls_short() __asm__("_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEs");
void ndk_istream_rs_int() __asm__("_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERi");
void ndk_istream_rs_ulong() __asm__("_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERm");
void ndk_shared_count_dtor() __asm__("_ZNSt6__ndk114__shared_countD2Ev");
void ndk_runtime_err_copy_c1(void*, const void*) __asm__("_ZNSt13runtime_errorC1ERKS_");
void ndk_bad_alloc_c2() __asm__("_ZNSt9bad_allocC2Ev");
void ndk_cxa_bad_cast() __asm__("__cxa_bad_cast");
extern void* ndk_zti_streambuf_c[] __asm__("_ZTINSt6__ndk115basic_streambufIcNS_11char_traitsIcEEEE");

void ndk_range_err_d1() __asm__("_ZNSt11range_errorD1Ev");
void ndk_len_err_d2() __asm__("_ZNSt12length_errorD2Ev");
void ndk_inv_arg_d1() __asm__("_ZNSt16invalid_argumentD1Ev");
void ndk_inv_arg_d2() __asm__("_ZNSt16invalid_argumentD2Ev");
void ndk_bad_cast_c2() __asm__("_ZNSt8bad_castC2Ev");
void ndk_bad_cast_d2() __asm__("_ZNSt8bad_castD2Ev");
void ndk_bad_alloc_d2() __asm__("_ZNSt9bad_allocD2Ev");
void ndk_bad_alloc_what() __asm__("_ZNKSt9bad_alloc4whatEv");
void ndk_runtime_err_assign() __asm__("_ZNSt13runtime_erroraSERKS_");
void ndk_exc_ptr_copy(void*, const void*) __asm__("_ZNSt13exception_ptrC1ERKS_");
void ndk_exc_ptr_dtor() __asm__("_ZNSt13exception_ptrD1Ev");
void ndk_exc_ptr_assign() __asm__("_ZNSt13exception_ptraSERKS_");
void ndk_current_exception() __asm__("_ZSt17current_exceptionv");
void ndk_rethrow_exception() __asm__("_ZSt17rethrow_exceptionSt13exception_ptr");
void ndk_cxa_call_unexpected() __asm__("__cxa_call_unexpected");
void ndk_cxa_demangle() __asm__("__cxa_demangle");
extern void* ndk_zti_logic_err[] __asm__("_ZTISt11logic_error");
extern void* ndk_zti_range_err[] __asm__("_ZTISt11range_error");
extern void* ndk_zti_dom_err[] __asm__("_ZTISt12domain_error");
extern void* ndk_zti_inv_arg[] __asm__("_ZTISt16invalid_argument");
extern void* ndk_zti_bad_variant[] __asm__("_ZTISt18bad_variant_access");
void ndk_bad_optional_d1() __asm__("_ZNSt19bad_optional_accessD1Ev");
extern void* ndk_zti_bad_optional[] __asm__("_ZTISt19bad_optional_access");
extern void* ndk_ztv_bad_optional[] __asm__("_ZTVSt19bad_optional_access");
extern void* ndk_zti_bad_arr[] __asm__("_ZTISt20bad_array_new_length");
extern void* ndk_ztv_range_err[] __asm__("_ZTVSt11range_error");
extern void* ndk_ztv_inv_arg[] __asm__("_ZTVSt16invalid_argument");
extern void* ndk_ztv_bad_variant[] __asm__("_ZTVSt18bad_variant_access");
extern void* ndk_ztv_bad_alloc[] __asm__("_ZTVSt9bad_alloc");
extern void* ndk_ztv_bad_fn[] __asm__("_ZTVNSt6__ndk117bad_function_callE");
extern void* ndk_zti_char[] __asm__("_ZTIc");
extern void* ndk_zti_float[] __asm__("_ZTIf");
extern void* ndk_zti_uchar[] __asm__("_ZTIh");
extern void* ndk_zti_uint[] __asm__("_ZTIj");
extern void* ndk_zti_ushort[] __asm__("_ZTIt");
extern void* ndk_zti_void[] __asm__("_ZTIv");
extern void* ndk_zti_ullong[] __asm__("_ZTIy");
extern void* ndk_zti_int[] __asm__("_ZTIi");
void* _ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEl(void*, long);
}

void d_runtime_error_ctor_dstr(std::runtime_error* self, const DarwinString* s) {
    new (self) std::runtime_error(std::string(s->data(), s->size()));
}

// std::string members beyond the ones the game itself calls.
size_t dstr_find_cstr_n(const DarwinString* self, const char* s, size_t pos, size_t n) {
    return std::string_view(self->data(), self->size()).find(std::string_view(s, n), pos);
}
int dstr_compare_pos_cstr_n(const DarwinString* self, size_t pos, size_t n1, const char* s, size_t n2) {
    const std::string_view a(self->data(), self->size());
    if (pos > a.size()) std::__throw_out_of_range("basic_string");
    return a.substr(pos, n1).compare(std::string_view(s, n2));
}
char* dstr_at(DarwinString* self, size_t i) {
    if (i >= self->size()) std::__throw_out_of_range("basic_string");
    return self->mutable_data() + i;
}
// Lies of P: the reserving and the fill constructors' helper (string + string, std::string(n, c)).
void dstr_init_reserve(DarwinString* self, const char* s, size_t n, size_t /*reserve*/) {
    self->init_empty();
    self->assign_bytes(s, n);
}
void dstr_init_fill(DarwinString* self, size_t n, char c) {
    self->init_empty();
    dstr_resize_c(self, n, c);
}
void dstr_init_n(DarwinString* self, const char* s, size_t n) {
    self->init_empty();
    self->assign_bytes(s, n);
}
DarwinString* dstr_assign_n(DarwinString* self, const char* s, size_t n) {
    self->assign_bytes(s, n);  // memmove inside the buffer, copy before the old buffer is freed: `s` may alias
    return self;
}
DarwinString* dstr_append_fill(DarwinString* self, size_t n, char c) {
    return dstr_resize_c(self, self->size() + n, c);
}
DarwinString* dstr_append_sub(DarwinString* self, const DarwinString* other, size_t pos, size_t n) {
    const size_t osz = other->size();
    if (pos > osz) std::__throw_out_of_range("basic_string");
    const std::string part(other->data() + pos, std::min(n, osz - pos));  // `other` may be `self`
    return dstr_append_n(self, part.data(), part.size());
}
DarwinString* dstr_insert_fill(DarwinString* self, size_t pos, size_t n, char c) {
    const std::string fill(n, c);
    return dstr_insert_n(self, pos, fill.data(), fill.size());
}
char* dstr_insert_iter_char(DarwinString* self, const char* where, char c) {
    const size_t idx = static_cast<size_t>(where - self->data());
    dstr_insert_n(self, idx, &c, 1);
    return self->mutable_data() + idx;
}
void dstr_ctor_copy(DarwinString* self, const DarwinString* other) {
    self->init_empty();
    self->assign_bytes(other->data(), other->size());
}
void dstr_ctor_sub(DarwinString* self, const DarwinString* other, size_t pos, size_t n, const void* /*alloc*/) {
    const size_t osz = other->size();
    if (pos > osz) std::__throw_out_of_range("basic_string");
    self->init_empty();
    self->assign_bytes(other->data() + pos, std::min(n, osz - pos));
}
DarwinString d_to_string_d(double v) { return darwin_to_string_fmt("%f", v); }
char g_placeholder_1 = 0;  // std::placeholders::_1: an empty object, only its address is used


// --- Streams with Apple's object layout (Control, 0.1.67 log 174258) ------------------------------------------------
// Game code builds std::stringstream / std::ofstream / std::ifstream objects inline, against Apple's headers, and only
// borrows vtables, VTTs and a few out-of-line members from libc++.dylib. Two things differ from the NDK's libc++:
//  * basic_stringbuf<char> keeps a std::string, and Apple's string is the 24-byte alternate layout (the game frees it
//    inline in the stream destructors: Control+0x3c8eb4). The bridge's own stringbuf (AppleStringbuf) is an NDK
//    streambuf (same 64-byte base) with Apple's members after it: string at +64, high mark at +88, mode at +96 (104
//    bytes, as Apple's). Its virtual functions use the NDK's calling conventions, like every NDK stream member the
//    bridge binds, so NDK istream / ostream code calling through the vtable sees what it expects.
//  * basic_filebuf<char> holds two mbstate_t, 128 bytes each on Darwin and 8 on Android: Apple's filebuf is 408 bytes,
//    the NDK's 168. The game puts basic_ios after Apple's filebuf (ofstream: +0x1a0, libRenoirCore+0x5485c; ifstream:
//    +0x1a8, Control+0x1e9b7c) and finds it again through the vbase offset of the VTT's construction vtable, so the
//    file streams get vtables and VTTs with Apple's offsets. The filebuf in them is the NDK's (its C1 / open / D1 are
//    bound to the NDK), which fits in Apple's larger space; the one field game code reads inline, __file_, is at +128
//    in both.
// The string streams' offsets agree (stringbuf is 104 bytes in both), so their VTTs are the NDK's; their vtables are
// the bridge's only for the destructors, which must destroy an Apple string.

class AppleStringbuf : public std::streambuf {
public:
    DarwinString str_;
    char* hm_ = nullptr;
    unsigned mode_ = std::ios_base::in | std::ios_base::out;

    AppleStringbuf() { str_.init_empty(); }
    ~AppleStringbuf() override { str_.destroy(); }

    // libc++'s __init_buf_ptrs (inline in Apple's header; the game runs its own copy after construction).
    void init_buf_ptrs() {
        hm_ = nullptr;
        char* data = str_.mutable_data();
        const size_t sz = str_.size();
        if (mode_ & std::ios_base::in) {
            hm_ = data + sz;
            setg(data, data, hm_);
        }
        if (mode_ & std::ios_base::out) {
            hm_ = data + sz;
            dstr_resize_c(&str_, str_.capacity(), '\0');
            data = str_.mutable_data();
            hm_ = data + sz;
            setp(data, data + str_.size());
            if (mode_ & (std::ios_base::app | std::ios_base::ate)) bump_put(static_cast<std::ptrdiff_t>(sz));
        }
    }
    DarwinString get_str() {
        DarwinString out;
        out.init_empty();
        if (mode_ & std::ios_base::out) {
            if (hm_ < pptr()) hm_ = pptr();
            out.assign_bytes(pbase(), static_cast<size_t>(hm_ - pbase()));
        } else if (mode_ & std::ios_base::in) {
            out.assign_bytes(eback(), static_cast<size_t>(egptr() - eback()));
        }
        return out;
    }
    void set_str(const DarwinString* s) {
        if (s != &str_) str_.assign_bytes(s->data(), s->size());
        init_buf_ptrs();
    }

protected:
    void bump_put(std::ptrdiff_t n) {
        while (n > INT32_MAX) {
            pbump(INT32_MAX);
            n -= INT32_MAX;
        }
        if (n > 0) pbump(static_cast<int>(n));
    }
    int_type underflow() override {
        if (hm_ < pptr()) hm_ = pptr();
        if (mode_ & std::ios_base::in) {
            if (egptr() < hm_) setg(eback(), gptr(), hm_);
            if (gptr() < egptr()) return traits_type::to_int_type(*gptr());
        }
        return traits_type::eof();
    }
    int_type pbackfail(int_type c) override {
        if (hm_ < pptr()) hm_ = pptr();
        if (eback() < gptr()) {
            if (traits_type::eq_int_type(c, traits_type::eof())) {
                setg(eback(), gptr() - 1, hm_);
                return traits_type::not_eof(c);
            }
            if ((mode_ & std::ios_base::out) || traits_type::eq(traits_type::to_char_type(c), gptr()[-1])) {
                setg(eback(), gptr() - 1, hm_);
                *gptr() = traits_type::to_char_type(c);
                return c;
            }
        }
        return traits_type::eof();
    }
    int_type overflow(int_type c) override {
        if (traits_type::eq_int_type(c, traits_type::eof())) return traits_type::not_eof(c);
        const std::ptrdiff_t ninp = gptr() - eback();
        if (pptr() == epptr()) {
            if (!(mode_ & std::ios_base::out)) return traits_type::eof();
            const std::ptrdiff_t nout = pptr() - pbase();
            const std::ptrdiff_t hm = hm_ - pbase();
            dstr_push_back(&str_, '\0');
            dstr_resize_c(&str_, str_.capacity(), '\0');
            char* p = str_.mutable_data();
            setp(p, p + str_.size());
            bump_put(nout);
            hm_ = pbase() + hm;
        }
        hm_ = std::max(pptr() + 1, hm_);
        if (mode_ & std::ios_base::in) {
            char* p = str_.mutable_data();
            setg(p, p + ninp, hm_);
        }
        return sputc(traits_type::to_char_type(c));
    }
    pos_type seekoff(off_type off, std::ios_base::seekdir way, std::ios_base::openmode wch) override {
        if (hm_ < pptr()) hm_ = pptr();
        const auto io = std::ios_base::in | std::ios_base::out;
        if ((wch & io) == 0) return pos_type(-1);
        if ((wch & io) == io && way == std::ios_base::cur) return pos_type(-1);
        const std::ptrdiff_t hm = hm_ == nullptr ? 0 : hm_ - str_.data();
        off_type noff;
        switch (way) {
            case std::ios_base::beg: noff = 0; break;
            case std::ios_base::cur: noff = (wch & std::ios_base::in) ? gptr() - eback() : pptr() - pbase(); break;
            case std::ios_base::end: noff = hm; break;
            default: return pos_type(-1);
        }
        noff += off;
        if (noff < 0 || hm < noff) return pos_type(-1);
        if (noff != 0) {
            if ((wch & std::ios_base::in) && gptr() == nullptr) return pos_type(-1);
            if ((wch & std::ios_base::out) && pptr() == nullptr) return pos_type(-1);
        }
        if (wch & std::ios_base::in) setg(eback(), eback() + noff, hm_);
        if (wch & std::ios_base::out) {
            setp(pbase(), epptr());
            bump_put(noff);
        }
        return pos_type(noff);
    }
    pos_type seekpos(pos_type sp, std::ios_base::openmode wch) override {
        return seekoff(off_type(sp), std::ios_base::beg, wch);
    }
};
static_assert(sizeof(AppleStringbuf) == 104, "Apple's basic_stringbuf<char> is 104 bytes");

DarwinString d_stringbuf_str_get(const AppleStringbuf* self) { return const_cast<AppleStringbuf*>(self)->get_str(); }
void d_stringbuf_str_set(AppleStringbuf* self, const DarwinString* s) { self->set_str(s); }

// The vtable of AppleStringbuf as the symbol __ZTV... names it: two slots (offset to top, type info) before the
// address point that the object's vptr holds.
void** apple_stringbuf_vtable() {
    static void** vt = [] {
        AppleStringbuf probe;
        return *reinterpret_cast<void***>(&probe) - 2;
    }();
    return vt;
}

extern "C" {
void* ndk_filebuf_d1(void*) __asm__("_ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEED1Ev");
void* ndk_filebuf_open(void*, const char*, unsigned) __asm__("_ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj");
void ndk_ios_d2(void*) __asm__("_ZNSt6__ndk19basic_iosIcNS_11char_traitsIcEEED2Ev");
void ndk_ios_clear(void*, unsigned) __asm__("_ZNSt6__ndk18ios_base5clearEj");
extern void* ndk_zti_ofstream[] __asm__("_ZTINSt6__ndk114basic_ofstreamIcNS_11char_traitsIcEEEE");
extern void* ndk_zti_ifstream[] __asm__("_ZTINSt6__ndk114basic_ifstreamIcNS_11char_traitsIcEEEE");
extern void* ndk_zti_ostringstream[] __asm__("_ZTINSt6__ndk119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_zti_istringstream[] __asm__("_ZTINSt6__ndk119basic_istringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_zti_stringstream[] __asm__("_ZTINSt6__ndk118basic_stringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_ztt_ostringstream[] __asm__("_ZTTNSt6__ndk119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_ztt_istringstream[] __asm__("_ZTTNSt6__ndk119basic_istringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE");
extern void* ndk_zti_shared_count[] __asm__("_ZTINSt6__ndk114__shared_countE");
extern void* ndk_zti_future_error[] __asm__("_ZTINSt6__ndk112future_errorE");
extern void* ndk_ztv_future_error[] __asm__("_ZTVNSt6__ndk112future_errorE");
extern void* ndk_zti_system_error[] __asm__("_ZTINSt6__ndk112system_errorE");
extern void* ndk_zti_cu8u16w[] __asm__("_ZTINSt6__ndk120__codecvt_utf8_utf16IwEE");
extern void* ndk_ztv_exception[] __asm__("_ZTVSt9exception");
void ndk_exception_d1(void*) __asm__("_ZNSt9exceptionD1Ev");
void ndk_future_error_c1(void*, std::error_code) __asm__("_ZNSt6__ndk112future_errorC1ENS_10error_codeE");
void ndk_future_error_d1(void*) __asm__("_ZNSt6__ndk112future_errorD1Ev");
const void* ndk_future_category() __asm__("_ZNSt6__ndk115future_categoryEv");
void ndk_sleep_for(const void*) __asm__("_ZNSt6__ndk111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE");
void* ndk_set_new_handler(void*) __asm__("_ZSt15set_new_handlerPFvvE");
void* ndk_cxa_get_exception_ptr(void*) __asm__("__cxa_get_exception_ptr");
int ndk_istream_peek(void*) __asm__("_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE4peekEv");
void* ndk_istream_unget(void*) __asm__("_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE5ungetEv");
void* ndk_istream_rs_llong(void*, long long&) __asm__("_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERx");
long darwin_sysconf(int);
}

// Where a stream's basic_ios lies: the vbase offset three slots before the address point of its vptr.
inline char* ios_of(void* stream) {
    const auto* vptr = *static_cast<const std::ptrdiff_t* const*>(stream);
    return static_cast<char*>(stream) + vptr[-3];
}

// Destructors of the stream classes for Apple's layouts. `Buf` is the offset of the buffer member, `Ios` of basic_ios.
template <std::ptrdiff_t Buf, std::ptrdiff_t Ios, bool File>
struct StreamDtors {
    static void* d1(void* self) {
        char* p = static_cast<char*>(self);
        if (File) ndk_filebuf_d1(p + Buf);
        else reinterpret_cast<AppleStringbuf*>(p + Buf)->~AppleStringbuf();
        ndk_ios_d2(p + Ios);
        return self;
    }
    static void d0(void* self) {
        d1(self);
        guest_free(self);
    }
    // Entered through the basic_ios subobject's vtable (the virtual thunks).
    static void* d1_from_ios(void* ios) { return d1(static_cast<char*>(ios) - Ios); }
    static void d0_from_ios(void* ios) { d0(static_cast<char*>(ios) - Ios); }
};

// A vtable group for a class with one non-virtual base part and basic_ios as virtual base:
//   [vbase][top 0][ti][D1][D0] [vcall -Ios][top -Ios][ti][D1 thunk][D0 thunk]  address points: slot 3 and slot 8.
template <typename D>
void fill_stream_vtable(void** vt, std::ptrdiff_t ios, void* ti) {
    vt[0] = reinterpret_cast<void*>(ios);
    vt[1] = nullptr;
    vt[2] = ti;
    vt[3] = reinterpret_cast<void*>(&D::d1);
    vt[4] = reinterpret_cast<void*>(&D::d0);
    vt[5] = reinterpret_cast<void*>(-ios);
    vt[6] = reinterpret_cast<void*>(-ios);
    vt[7] = ti;
    vt[8] = reinterpret_cast<void*>(&D::d1_from_ios);
    vt[9] = reinterpret_cast<void*>(&D::d0_from_ios);
}

using OfstreamDtors = StreamDtors<8, 0x1a0, true>;          // ostream (vptr) + filebuf 408
using IfstreamDtors = StreamDtors<16, 0x1a8, true>;         // istream (vptr, gcount) + filebuf 408
using OstringstreamDtors = StreamDtors<8, 0x70, false>;     // ostream + stringbuf 104
using IstringstreamDtors = StreamDtors<16, 0x78, false>;    // istream + stringbuf 104
using StringstreamDtors = StreamDtors<24, 0x80, false>;     // iostream (istream 16 + ostream 8) + stringbuf 104

void* g_ofstream_vt[10];
void* g_ofstream_ctor_vt[10];  // basic_ostream-in-basic_ofstream construction vtable
void* g_ofstream_vtt[4];
void* g_ifstream_vt[10];
void* g_ifstream_ctor_vt[10];
void* g_ifstream_vtt[4];
void* g_ostringstream_vt[10];
void* g_istringstream_vt[10];
// basic_stringstream: [vbase][0][ti][D1][D0] [vbase-16][-16][ti][D1 -16][D0 -16] [vcall][-Ios][ti][thunks]
void* g_stringstream_vt[15];

void* d_stringstream_d1_from_ostream(void* p) { return StringstreamDtors::d1(static_cast<char*>(p) - 16); }
void d_stringstream_d0_from_ostream(void* p) { StringstreamDtors::d0(static_cast<char*>(p) - 16); }

void init_apple_stream_vtables() {
    fill_stream_vtable<OfstreamDtors>(g_ofstream_vt, 0x1a0, ndk_zti_ofstream);
    fill_stream_vtable<OfstreamDtors>(g_ofstream_ctor_vt, 0x1a0, ndk_zti_ostream);
    g_ofstream_vtt[0] = &g_ofstream_vt[3];
    g_ofstream_vtt[1] = &g_ofstream_ctor_vt[3];
    g_ofstream_vtt[2] = &g_ofstream_ctor_vt[8];
    g_ofstream_vtt[3] = &g_ofstream_vt[8];
    fill_stream_vtable<IfstreamDtors>(g_ifstream_vt, 0x1a8, ndk_zti_ifstream);
    fill_stream_vtable<IfstreamDtors>(g_ifstream_ctor_vt, 0x1a8, ndk_zti_istream);
    g_ifstream_vtt[0] = &g_ifstream_vt[3];
    g_ifstream_vtt[1] = &g_ifstream_ctor_vt[3];
    g_ifstream_vtt[2] = &g_ifstream_ctor_vt[8];
    g_ifstream_vtt[3] = &g_ifstream_vt[8];
    fill_stream_vtable<OstringstreamDtors>(g_ostringstream_vt, 0x70, ndk_zti_ostringstream);
    fill_stream_vtable<IstringstreamDtors>(g_istringstream_vt, 0x78, ndk_zti_istringstream);
    void** s = g_stringstream_vt;
    s[0] = reinterpret_cast<void*>(std::ptrdiff_t{0x80});
    s[1] = nullptr;
    s[2] = ndk_zti_stringstream;
    s[3] = reinterpret_cast<void*>(&StringstreamDtors::d1);
    s[4] = reinterpret_cast<void*>(&StringstreamDtors::d0);
    s[5] = reinterpret_cast<void*>(std::ptrdiff_t{0x80 - 16});
    s[6] = reinterpret_cast<void*>(std::ptrdiff_t{-16});
    s[7] = ndk_zti_stringstream;
    s[8] = reinterpret_cast<void*>(&d_stringstream_d1_from_ostream);
    s[9] = reinterpret_cast<void*>(&d_stringstream_d0_from_ostream);
    s[10] = reinterpret_cast<void*>(std::ptrdiff_t{-0x80});
    s[11] = reinterpret_cast<void*>(std::ptrdiff_t{-0x80});
    s[12] = ndk_zti_stringstream;
    s[13] = reinterpret_cast<void*>(&StringstreamDtors::d1_from_ios);
    s[14] = reinterpret_cast<void*>(&StringstreamDtors::d0_from_ios);
}

// The path a file stream of the game opens: for a game run from a PC (runtime/vfs) a file of its folder is fetched
// whole first (the stream reads past the darwin layer), and one opened for writing is the overlay's copy. "" = refuse.
std::string stream_path(const char* path, unsigned mode) {
    if (!path) return "";
    if (!vfs::active()) {
        // As open(): the Mac's home and application folders, and names that differ in case only.
        const std::string host = remap_darwin_path(path);
        if (mode & (std::ios_base::out | std::ios_base::app | std::ios_base::trunc)) note_host_path_changed(host);
        return host;
    }
    const bool out = (mode & (std::ios_base::out | std::ios_base::app | std::ios_base::trunc)) != 0;
    const bool in = (mode & std::ios_base::in) != 0;
    int flags = out ? (in ? O_RDWR : O_WRONLY) : O_RDONLY;
    if (out && !in) flags |= O_CREAT;
    if (mode & std::ios_base::trunc) flags |= O_TRUNC;
    const vfs::OpenPlan plan = vfs::plan_open(vfs::map_path(path), flags, false);
    if (plan.err) {
        errno = plan.err;
        return "";
    }
    return plan.path;
}

void* d_filebuf_open(void* self, const char* path, unsigned mode) {
    const std::string p = stream_path(path, mode);
    if (path && p.empty()) return nullptr;
    return ndk_filebuf_open(self, path ? p.c_str() : nullptr, mode);
}

// basic_ofstream<char>::open(const char*, openmode): libc++'s, against Apple's layout.
void d_ofstream_open(void* self, const char* path, unsigned mode) {
    char* ios = ios_of(self);
    if (d_filebuf_open(static_cast<char*>(self) + 8, path, mode | std::ios_base::out)) {
        ndk_ios_clear(ios, 0);
    } else {
        const unsigned state = *reinterpret_cast<unsigned*>(ios + 0x20);
        ndk_ios_clear(ios, state | std::ios_base::failbit);
        MLR_LOGI(kTag, "ofstream::open('%s', mode 0x%x) failed: errno %d", path ? path : "(null)", mode, errno);
    }
}

// std::string pieces Control's shader compilers use.
const char* dstr_at_const(const DarwinString* self, size_t i) {
    if (i >= self->size()) std::__throw_out_of_range("basic_string");
    return self->data() + i;
}
int dstr_compare_pos_cstr(const DarwinString* self, size_t pos, size_t n1, const char* s) {
    return dstr_compare_pos_cstr_n(self, pos, n1, s, std::strlen(s));
}
DarwinString* dstr_replace_pos_cstr(DarwinString* self, size_t pos, size_t n1, const char* s) {
    if (pos > self->size()) std::__throw_out_of_range("basic_string");
    const std::string copy(s);  // `s` may point into `self`
    return dstr_replace_n(self, pos, n1, copy.data(), copy.size());
}
int d_stoi(const DarwinString* s, size_t* idx, int base) { return std::stoi(std::string(s->data(), s->size()), idx, base); }
float d_stof(const DarwinString* s, size_t* idx) { return std::stof(std::string(s->data(), s->size()), idx); }
double d_stod(const DarwinString* s, size_t* idx) { return std::stod(std::string(s->data(), s->size()), idx); }
size_t dstr_copy(const DarwinString* self, char* dst, size_t n, size_t pos) {
    const size_t len = self ? self->size() : 0;
    if (pos > len) std::__throw_out_of_range("basic_string::copy");
    const size_t rlen = std::min(n, len - pos);
    if (rlen > 0 && dst) std::memcpy(dst, self->data() + pos, rlen);
    return rlen;
}
long long d_stoll(const DarwinString* s, size_t* idx, int base) {
    return std::stoll(std::string(s->data(), s->size()), idx, base);
}
unsigned long d_stoul(const DarwinString* s, size_t* idx, int base) {
    return std::stoul(std::string(s->data(), s->size()), idx, base);
}
// std::filesystem::__current_path(error_code*): the working directory as Apple's path (returned through x8).
DarwinPath d_fs_current_path(DarwinErrorCode* ec) {
    DarwinPath out;
    out.pn.init_empty();
    char buf[4096];
    if (::getcwd(buf, sizeof(buf))) {
        out.pn.assign_bytes(buf, std::strlen(buf));
        if (ec) {
            ec->val = 0;
            ec->cat = &std::system_category();
        }
    } else {
        const int e = errno;
        if (ec) {
            ec->val = e;
            ec->cat = &std::generic_category();
        } else {
            std::__throw_system_error(e, "filesystem::current_path");
        }
    }
    return out;
}

bool d_rmutex_try_lock(DarwinPthreadMutex* m) {
    if (!m) return false;
    if (m->sig != 0x4D324452LL) d_rmutex_ctor(m);
    return darwin_pthread_mutex_trylock(m) == 0;
}

// What the game is told about cores goes through sysconf (_SC_NPROCESSORS_ONLN is 58 on Darwin), so the thread
// policy's CPU count applies here too.
unsigned d_hardware_concurrency() {
    const long n = darwin_sysconf(58);
    return n > 0 ? static_cast<unsigned>(n) : 0;
}

// Type information of __assoc_sub_state (the bridge's own class, above): __si_class_type_info over __shared_count.
// Types the game derives from it (__assoc_state<T>) name it as their base.
struct SiTypeInfo {
    const void* vptr;
    const char* name;
    const void* base;
};
SiTypeInfo g_assoc_sub_state_ti{nullptr, "NSt3__117__assoc_sub_stateE", nullptr};

extern "C" char** darwin_backtrace_symbols(void* const* addrs, int n);  // darwin_sysctl_env.cpp (C linkage)

// A managed exception of an IL2CPP game (Unity) travels as a C++ throw of Il2CppExceptionWrapper, whose only member
// is the Il2CppException*. The type alone says nothing (Disco Elysium, 0.1.92 log 001730: two throws before the
// crash, no type or message). The game's own IL2CPP exports (GameAssembly.dylib) format it: type, message and the
// managed stack. Only for that C++ type, looked up by the exported API names; the first 32 throws are described.
static void describe_managed_exception(void* thrown, void* tinfo) {
    if (!thrown || !tinfo || !g_resolver) return;
    const auto raw = reinterpret_cast<uintptr_t>(static_cast<const char* const*>(tinfo)[1]);
    const auto* type_name = reinterpret_cast<const char*>(raw & ~(uintptr_t{1} << 63));
    if (!type_name || std::strcmp(type_name, "22Il2CppExceptionWrapper") != 0) return;
    static std::atomic<uint32_t> s_described{0};
    const uint32_t idx = s_described.fetch_add(1, std::memory_order_relaxed);
    if (idx >= 32) return;
    using FormatFn = void (*)(const void* ex, char* out, int size);
    static const FormatFn s_format = reinterpret_cast<FormatFn>(g_resolver->resolve("", "_il2cpp_format_exception", true));
    static const FormatFn s_trace = reinterpret_cast<FormatFn>(g_resolver->resolve("", "_il2cpp_format_stack_trace", true));
    const void* ex = *static_cast<void* const*>(thrown);
    if (!ex || !s_format) {
        MLR_LOGW("MLR_CXX", "IL2CPP exception #%u: ex=%p, il2cpp_format_exception %s", idx + 1, ex,
                 s_format ? "present" : "not exported");
        return;
    }
    char msg[1024] = {};
    s_format(ex, msg, static_cast<int>(sizeof(msg)));
    msg[sizeof(msg) - 1] = '\0';
    MLR_LOGW("MLR_CXX", "IL2CPP exception #%u: %s", idx + 1, msg);
    if (s_trace) {
        char trace[2048] = {};
        s_trace(ex, trace, static_cast<int>(sizeof(trace)));
        trace[sizeof(trace) - 1] = '\0';
        if (trace[0]) MLR_LOGW("MLR_CXX", "IL2CPP exception #%u managed stack: %s", idx + 1, trace);
    }
    // The stack trace inside the exception is filled only once it is caught, so it is empty at the throw (Saleblazers,
    // 0.2.22 log 090633: ten "Unrecognized Guid format." with nothing saying who parsed what). At the first throw of
    // each message, the thrower's managed frames come from IL2CPP's own walker (it maps native return addresses to
    // methods) and the native return addresses from the frame-pointer chain, as image+offset.
    static std::mutex s_seen_mtx;
    static std::vector<std::string> s_seen;
    {
        std::lock_guard<std::mutex> lk(s_seen_mtx);
        if (s_seen.size() >= 16) return;
        for (const auto& s : s_seen) if (s == msg) return;
        s_seen.emplace_back(msg);
    }
    struct FrameInfo { const void* method; uintptr_t raw_ip; };
    using WalkFn = void (*)(void (*)(const FrameInfo*, void*), void*);
    using MethodNameFn = const char* (*)(const void*);
    using MethodClassFn = const void* (*)(const void*);
    using ClassNameFn = const char* (*)(const void*);
    static const auto s_walk = reinterpret_cast<WalkFn>(g_resolver->resolve("", "_il2cpp_current_thread_walk_frame_stack", true));
    static const auto s_mname = reinterpret_cast<MethodNameFn>(g_resolver->resolve("", "_il2cpp_method_get_name", true));
    static const auto s_mclass = reinterpret_cast<MethodClassFn>(g_resolver->resolve("", "_il2cpp_method_get_class", true));
    static const auto s_cname = reinterpret_cast<ClassNameFn>(g_resolver->resolve("", "_il2cpp_class_get_name", true));
    static const auto s_cns = reinterpret_cast<ClassNameFn>(g_resolver->resolve("", "_il2cpp_class_get_namespace", true));
    if (s_walk && s_mname && s_mclass && s_cname) {
        struct Acc { std::string text; int n = 0; };
        Acc acc;
        s_walk(+[](const FrameInfo* fi, void* user) {
            auto* a = static_cast<Acc*>(user);
            if (!fi || !fi->method || a->n >= 14) return;
            const void* k = s_mclass(fi->method);
            const char* ns = (k && s_cns) ? s_cns(k) : nullptr;
            const char* cn = k ? s_cname(k) : nullptr;
            const char* mn = s_mname(fi->method);
            if (!a->text.empty()) a->text += " < ";
            if (ns && ns[0]) { a->text += ns; a->text += '.'; }
            a->text += cn ? cn : "?";
            a->text += "::";
            a->text += mn ? mn : "?";
            ++a->n;
        }, &acc);
        MLR_LOGW("MLR_CXX", "IL2CPP exception #%u thrown from (managed, innermost first): %s", idx + 1,
                 acc.text.empty() ? "(IL2CPP's walker gave no frames)" : acc.text.c_str());
    } else {
        MLR_LOGW("MLR_CXX", "IL2CPP exception #%u: il2cpp_current_thread_walk_frame_stack or the method/class name "
                 "exports are missing; native frames only", idx + 1);
    }
    void* frames[16];
    int n = 0;
    auto fp = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    const uintptr_t lo = fp;
    while (n < 16 && fp >= lo && fp < lo + 1024 * 1024 && (fp & 0x7) == 0) {
        const auto* rec = reinterpret_cast<const uintptr_t*>(fp);
        const uintptr_t ret = rec[1] & 0x0000FFFFFFFFFFFFULL;
        if (ret == 0) break;
        frames[n++] = reinterpret_cast<void*>(ret);
        if (rec[0] <= fp) break;
        fp = rec[0];
    }
    if (char** sym = darwin_backtrace_symbols(frames, n)) {
        std::string line;
        for (int i = 0; i < n; ++i) {
            const char* s = std::strchr(sym[i], ' ');
            while (s && *s == ' ') ++s;
            // "<image> 0x<addr> <image> + <off>" -> "<image>+<off>"
            char img[64] = {};
            unsigned long off = 0;
            char addr[32] = {};
            if (s && std::sscanf(s, "%63s %31s %*s + %lu", img, addr, &off) == 3) {
                char part[96];
                std::snprintf(part, sizeof(part), "%s+0x%lx", img, off);
                if (!line.empty()) line += " < ";
                line += part;
            }
        }
        std::free(sym);
        MLR_LOGW("MLR_CXX", "IL2CPP exception #%u native frames: %s", idx + 1, line.c_str());
    }
}

void register_libcxx_symbols(loader::SymbolResolver& resolver) {
    g_resolver = &resolver;

    auto reg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("libc++.1.dylib", name, reinterpret_cast<void*>(ptr));
    };

    // C++ ABI / Exceptions / Unwind
    reg("___cxa_allocate_exception", &__cxa_allocate_exception);
    reg("___cxa_free_exception", &__cxa_free_exception);
    // One line per thrown type at its 1st, 2nd, 4th, 8th ... throw (it was one line per throw), with the type's name
    // from the type_info (Apple arm64 marks non-unique RTTI names with bit 63 of the name pointer).
    reg("___cxa_throw", +[](void* thrown, void* tinfo, void (*dest)(void*)) {
        static std::mutex s_mtx;
        static std::unordered_map<const void*, uint64_t> s_by_type;
        uint64_t n = 0;
        {
            std::lock_guard lock(s_mtx);
            n = ++s_by_type[tinfo];
        }
        if ((n & (n - 1)) == 0) {
            const char* name = "?";
            if (tinfo) {
                const auto raw = reinterpret_cast<uintptr_t>(static_cast<const char* const*>(tinfo)[1]);
                if (const auto masked = raw & ~(uintptr_t{1} << 63)) name = reinterpret_cast<const char*>(masked);
            }
            MLR_LOGW("MLR_CXX", "__cxa_throw(obj=%p, type %s, tinfo=%p): throw #%llu of this type", thrown, name, tinfo,
                     static_cast<unsigned long long>(n));
        }
        describe_managed_exception(thrown, tinfo);
        __cxa_throw(thrown, tinfo, dest);
    });
    reg("___cxa_begin_catch", &__cxa_begin_catch);
    reg("___cxa_end_catch", &__cxa_end_catch);
    reg("___cxa_rethrow", &__cxa_rethrow);
    reg("___cxa_bad_typeid", &__cxa_bad_typeid);
    reg("___cxa_pure_virtual", &__cxa_pure_virtual);
    reg("___cxa_atexit", &guest_cxa_atexit);  // the game's own list, not the host's (darwin_crt.hpp)
    // Own implementation (see guard:: above): the NDK's aborts on a nested acquisition that UE5 busy waits reach.
    reg("___cxa_guard_acquire", &mlr_cxa_guard_acquire);
    reg("___cxa_guard_release", &mlr_cxa_guard_release);
    reg("___cxa_guard_abort", &mlr_cxa_guard_abort);
    reg("___dynamic_cast", &__dynamic_cast);
    reg("___gxx_personality_v0", &__gxx_personality_v0);
    reg("__Unwind_Resume", &_Unwind_Resume);
    reg("__ZSt9terminatev", &std::terminate);

    // Weak fallback for global new/delete (overridden by guest executable exports if present)
    resolver.register_macho_export("libc++.1.dylib", "__Znwm", reinterpret_cast<void*>(static_cast<void* (*)(size_t)>(&::operator new)), true);
    resolver.register_macho_export("libc++.1.dylib", "__Znam", reinterpret_cast<void*>(static_cast<void* (*)(size_t)>(&::operator new[])), true);
    resolver.register_macho_export("libc++.1.dylib", "__ZdlPv", reinterpret_cast<void*>(static_cast<void (*)(void*)>(&::operator delete)), true);
    resolver.register_macho_export("libc++.1.dylib", "__ZdaPv", reinterpret_cast<void*>(static_cast<void (*)(void*)>(&::operator delete[])), true);
    resolver.register_macho_export("libc++.1.dylib", "__ZdlPvSt11align_val_t", reinterpret_cast<void*>(static_cast<void (*)(void*, std::align_val_t)>(&::operator delete)), true);
    resolver.register_macho_export("libc++.1.dylib", "__ZnwmRKSt9nothrow_t", reinterpret_cast<void*>(static_cast<void* (*)(size_t, const std::nothrow_t&)>(&::operator new)), true);
    // Aligned, sized and nothrow forms. Control's libmetalirconverter.dylib (0.1.58 log 150033) looked up
    // "__ZnwmSt11align_val_t" weakly, got null and crashed writing through it.
    {
        using std::align_val_t;
        using std::nothrow_t;
        resolver.register_macho_export("libc++.1.dylib", "__ZnwmSt11align_val_t", reinterpret_cast<void*>(static_cast<void* (*)(size_t, align_val_t)>(&::operator new)), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZnamSt11align_val_t", reinterpret_cast<void*>(static_cast<void* (*)(size_t, align_val_t)>(&::operator new[])), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZnwmSt11align_val_tRKSt9nothrow_t", reinterpret_cast<void*>(static_cast<void* (*)(size_t, align_val_t, const nothrow_t&)>(&::operator new)), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZnamSt11align_val_tRKSt9nothrow_t", reinterpret_cast<void*>(static_cast<void* (*)(size_t, align_val_t, const nothrow_t&)>(&::operator new[])), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdaPvSt11align_val_t", reinterpret_cast<void*>(static_cast<void (*)(void*, align_val_t)>(&::operator delete[])), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdlPvm", reinterpret_cast<void*>(static_cast<void (*)(void*, size_t)>(&::operator delete)), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdaPvm", reinterpret_cast<void*>(static_cast<void (*)(void*, size_t)>(&::operator delete[])), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdlPvmSt11align_val_t", reinterpret_cast<void*>(static_cast<void (*)(void*, size_t, align_val_t)>(&::operator delete)), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdaPvmSt11align_val_t", reinterpret_cast<void*>(static_cast<void (*)(void*, size_t, align_val_t)>(&::operator delete[])), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdlPvRKSt9nothrow_t", reinterpret_cast<void*>(static_cast<void (*)(void*, const nothrow_t&)>(&::operator delete)), true);
        resolver.register_macho_export("libc++.1.dylib", "__ZdaPvRKSt9nothrow_t", reinterpret_cast<void*>(static_cast<void (*)(void*, const nothrow_t&)>(&::operator delete[])), true);
    }

    // Apple 24-byte DarwinString methods
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEED1Ev", &ThisReturning<&dstr_dtor>::call);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKc", &dstr_assign_cstr);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEmc", &dstr_assign_nc);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEaSERKS5_", &dstr_assign_copy);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEaSEc", &dstr_assign_char);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKc", &dstr_append_cstr);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEPKcm", &dstr_append_n);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9push_backEc", &dstr_push_back);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6resizeEmc", &dstr_resize_c);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7reserveEm", &dstr_reserve);
    using ReserveFn = decltype(&dstr_reserve);
    using DStrPtr = decltype([]<typename S>(void(*)(S*, size_t)) -> S* { return nullptr; }(ReserveFn{}));
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE9__grow_byEmmmmmm",
        +[](DStrPtr self, size_t old_cap, size_t delta, size_t old_sz, size_t n_copy, size_t n_del, size_t n_add) {
            dstr_grow_by_impl(&dstr_reserve, self, old_cap, delta, old_sz, n_copy, n_del, n_add);
        });
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE21__grow_by_and_replaceEmmmmmmPKc",
        +[](DStrPtr self, size_t old_cap, size_t delta, size_t old_sz, size_t n_copy, size_t n_del, size_t n_add,
            const char* p_new) {
            dstr_grow_by_and_replace_impl(&dstr_reserve, self, old_cap, delta, old_sz, n_copy, n_del, n_add, p_new);
        });
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE5eraseEmm", &dstr_erase);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmPKc", &dstr_insert_cstr);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmPKcm", &dstr_insert_n);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7replaceEmmPKcm", &dstr_replace_n);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4findEcm", &dstr_find);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE5rfindEcm", &dstr_rfind);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEPKc", &dstr_compare_cstr);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEmmRKS5_mm", &dstr_compare_sub);
    reg("__ZNSt3__1plIcNS_11char_traitsIcEENS_9allocatorIcEEEENS_12basic_stringIT_T0_T1_EEPKS6_RKS9_", &dstr_concat_cstr_dstr);
    reg("__ZNSt3__19to_stringEi", &d_to_string_i);
    reg("__ZNSt3__19to_stringEj", &d_to_string_u);
    reg("__ZNSt3__19to_stringEl", &d_to_string_l);
    reg("__ZNSt3__19to_stringEm", &d_to_string_ul);
    reg("__ZNSt3__19to_stringEx", &d_to_string_ll);
    reg("__ZNSt3__19to_stringEy", &d_to_string_ull);
    reg("__ZNSt3__16stoullERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi", &d_stoull);

    // Filesystem::path (Apple 24-byte DarwinString wrapper)
    reg("__ZNKSt3__14__fs10filesystem4path10__filenameEv", &dpath_filename);
    reg("__ZNKSt3__14__fs10filesystem4path13__parent_pathEv", &dpath_parent);
    reg("__ZNKSt3__14__fs10filesystem4path6__stemEv", &dpath_stem);
    reg("__ZNKSt3__14__fs10filesystem4path11__extensionEv", &dpath_extension);
    reg("__ZNKSt3__14__fs10filesystem4path16__root_directoryEv", &dpath_root_directory);
    reg("__ZNKSt3__14__fs10filesystem4path9__compareENS_17basic_string_viewIcNS_11char_traitsIcEEEE", &dpath_compare);
    reg("__ZNSt3__14__fs10filesystem8__statusERKNS1_4pathEPNS_10error_codeE", &d_fs_status);
    reg("__ZNKSt3__110error_code7messageEv", &d_error_code_message);
    reg("__ZNSt11logic_errorC1ERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", &ThisReturning<&d_logic_error_ctor_dstr>::call);

    // Synchronization / Threads / Chrono / Memory / Utilities
    reg("__ZNSt3__15mutex4lockEv", &d_mutex_lock);
    reg("__ZNSt3__15mutex8try_lockEv", &d_mutex_try_lock);
    reg("__ZNSt3__15mutex6unlockEv", &d_mutex_unlock);
    reg("__ZNSt3__15mutexD1Ev", &ThisReturning<&d_mutex_dtor>::call);
    reg("__ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE", &d_cv_wait);
    reg("__ZNSt3__118condition_variable15__do_timed_waitERNS_11unique_lockINS_5mutexEEENS_6chrono10time_pointINS5_12system_clockENS5_8durationIxNS_5ratioILl1ELl1000000000EEEEEEE",
        &d_cv_do_timed_wait);
    reg("__ZNSt3__118condition_variable10notify_oneEv", &d_cv_notify_one);
    reg("__ZNSt3__118condition_variable10notify_allEv", &d_cv_notify_all);
    reg("__ZNSt3__118condition_variableD1Ev", &ThisReturning<&d_cv_dtor>::call);
    reg("__ZNSt3__119__shared_mutex_baseC1Ev", &ThisReturning<&d_shared_mutex_ctor>::call);
    reg("__ZNSt3__119__shared_mutex_base4lockEv", &d_shared_mutex_lock);
    reg("__ZNSt3__119__shared_mutex_base8try_lockEv", &d_shared_mutex_try_lock);
    reg("__ZNSt3__119__shared_mutex_base6unlockEv", &d_shared_mutex_unlock);
    reg("__ZNSt3__119__shared_mutex_base11lock_sharedEv", &d_shared_mutex_lock_shared);
    reg("__ZNSt3__119__shared_mutex_base13unlock_sharedEv", &d_shared_mutex_unlock_shared);
    reg("__ZNSt3__16thread4joinEv", &d_thread_join);
    reg("__ZNSt3__16thread6detachEv", &d_thread_detach);
    reg("__ZNSt3__16threadD1Ev", &ThisReturning<&ndk_thread_dtor>::call);
    reg("__ZNSt3__115__thread_structC1Ev", &ThisReturning<&d_thread_struct_ctor>::call);
    reg("__ZNSt3__115__thread_structD1Ev", &ThisReturning<&d_thread_struct_dtor>::call);
    reg("__ZNSt3__119__thread_local_dataEv", &d_thread_local_data);
    // std::promise<void> / future<void> / __assoc_sub_state on Apple's layout (see AppleAssocSubState).
    reg("__ZNSt3__17promiseIvEC1Ev", &ThisReturning<&d_promise_void_ctor>::call);
    reg("__ZNSt3__17promiseIvEC2Ev", &ThisReturning<&d_promise_void_ctor>::call);
    reg("__ZNSt3__17promiseIvED1Ev", &ThisReturning<&d_promise_void_dtor>::call);
    reg("__ZNSt3__17promiseIvED2Ev", &ThisReturning<&d_promise_void_dtor>::call);
    reg("__ZNSt3__17promiseIvE10get_futureEv", &d_promise_void_get_future);
    reg("__ZNSt3__17promiseIvE9set_valueEv", &d_promise_void_set_value);
    reg("__ZNSt3__17promiseIvE13set_exceptionESt13exception_ptr", &d_promise_void_set_exception);
    reg("__ZNSt3__16futureIvEC1EPNS_17__assoc_sub_stateE", &d_future_void_ctor_state);
    reg("__ZNSt3__16futureIvEC2EPNS_17__assoc_sub_stateE", &d_future_void_ctor_state);
    reg("__ZNSt3__16futureIvED1Ev", &ThisReturning<&d_future_void_dtor>::call);
    reg("__ZNSt3__16futureIvED2Ev", &ThisReturning<&d_future_void_dtor>::call);
    reg("__ZNSt3__16futureIvE3getEv", &d_future_void_get);
    reg("__ZNSt3__117__assoc_sub_state4waitEv", &d_assoc_sub_state_wait);
    reg("__ZNSt3__117__assoc_sub_state4copyEv", &d_assoc_sub_state_copy);
    reg("__ZNSt3__117__assoc_sub_state9set_valueEv", &d_assoc_sub_state_set_value);
    reg("__ZNSt3__117__assoc_sub_state24set_value_at_thread_exitEv", &d_assoc_sub_state_set_value);
    reg("__ZNSt3__117__assoc_sub_state13set_exceptionESt13exception_ptr", &d_assoc_sub_state_set_exception);
    reg("__ZNSt3__117__assoc_sub_state28set_exception_at_thread_exitESt13exception_ptr",
        &d_assoc_sub_state_set_exception);
    reg("__ZNSt3__117__assoc_sub_state12__make_readyEv", &d_assoc_sub_state_make_ready);
    reg("__ZNSt3__117__assoc_sub_state9__executeEv", &d_assoc_sub_state_execute);
    reg("__ZNSt3__117__assoc_sub_state16__on_zero_sharedEv", &d_assoc_sub_state_on_zero_shared);
    reg("__ZNSt3__117__assoc_sub_state10__sub_waitERNS_11unique_lockINS_5mutexEEE", &d_assoc_sub_state_sub_wait);
    reg("__ZNKSt3__117__assoc_sub_state8is_readyEv", &d_assoc_sub_state_is_ready);
    reg("__ZTVNSt3__117__assoc_sub_stateE", g_assoc_sub_state_vtable);

    // Streams, locales, facets, sort, error_category
    reg("__ZNSt3__14coutE", ndk_cout);
    reg("__ZNSt3__14cerrE", ndk_cerr);
    reg("__ZSt7nothrow", ndk_nothrow);
    reg("__ZNSt3__18ios_base4initEPv", &_ZNSt6__ndk18ios_base4initEPv);
    reg("__ZNSt3__18ios_base5clearEj", &_ZNSt6__ndk18ios_base5clearEj);
    reg("__ZNSt3__18ios_base33__set_badbit_and_consider_rethrowEv", &_ZNSt6__ndk18ios_base33__set_badbit_and_consider_rethrowEv);
    reg("__ZNKSt3__18ios_base6getlocEv", &_ZNKSt6__ndk18ios_base6getlocEv);
    reg("__ZNSt3__19basic_iosIcNS_11char_traitsIcEEED2Ev", &ThisReturning<&_ZNSt6__ndk19basic_iosIcNS_11char_traitsIcEEED2Ev>::call);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE3putEc", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE3putEc);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE5flushEv", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE5flushEv);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE5writeEPKcl", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE5writeEPKcl);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_", &ThisReturning<&_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE6sentryC1ERS3_>::call);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev", &ThisReturning<&_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEE6sentryD1Ev>::call);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED0Ev", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED1Ev", &ThisReturning<&_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED1Ev>::call);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEED2Ev", &ThisReturning<&_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED2Ev>::call);
    reg("__ZTv0_n24_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED0Ev", &_ZTv0_n24_NSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZTv0_n24_NSt3__113basic_ostreamIcNS_11char_traitsIcEEED1Ev", &d_vthunk_n24<_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEED1Ev>);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEPNS_15basic_streambufIcS2_EE", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEPNS_15basic_streambufIcS2_EE);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEb", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEb);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEd", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEd);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEi", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEi);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEj", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEj);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEm", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEm);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEt", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEt);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEx", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEx);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEy", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEy);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b", &ThisReturning<&_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE6sentryC1ERS3_b>::call);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED0Ev", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED1Ev", &ThisReturning<&_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED1Ev>::call);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEED2Ev", &ThisReturning<&_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED2Ev>::call);
    reg("__ZTv0_n24_NSt3__113basic_istreamIcNS_11char_traitsIcEEED0Ev", &_ZTv0_n24_NSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZTv0_n24_NSt3__113basic_istreamIcNS_11char_traitsIcEEED1Ev", &d_vthunk_n24<_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEED1Ev>);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEv", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEv);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getERc", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getERc);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEPcl", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEPcl);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE3getEPclc", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE3getEPclc);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4readEPcl", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE4readEPcl);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE6ignoreEli);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7getlineEPcl", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE7getlineEPcl);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE7getlineEPclc", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEE7getlineEPclc);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERd", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERd);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERf", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERf);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERj", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERj);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERl", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERl);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERt", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERt);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERy", &_ZNSt6__ndk113basic_istreamIcNS_11char_traitsIcEEErsERy);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEEC2Ev", &ThisReturning<&_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEEC2Ev>::call);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEED2Ev", &ThisReturning<&_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEED2Ev>::call);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE4syncEv", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE4syncEv);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE5imbueERKNS_6localeE", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE5imbueERKNS_6localeE);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE5uflowEv", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE5uflowEv);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6setbufEPcl", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6setbufEPcl);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6xsgetnEPcl", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6xsgetnEPcl);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE6xsputnEPKcl", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE6xsputnEPKcl);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE8overflowEi", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE8overflowEi);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9pbackfailEi", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9pbackfailEi);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9showmanycEv", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9showmanycEv);
    reg("__ZNSt3__115basic_streambufIcNS_11char_traitsIcEEE9underflowEv", &_ZNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEE9underflowEv);
    reg("__ZTVNSt3__113basic_istreamIcNS_11char_traitsIcEEEE", ndk_ztv_istream);
    reg("__ZTINSt3__113basic_istreamIcNS_11char_traitsIcEEEE", ndk_zti_istream);
    reg("__ZTINSt3__113basic_ostreamIcNS_11char_traitsIcEEEE", ndk_zti_ostream);
    reg("__ZTINSt3__114basic_iostreamIcNS_11char_traitsIcEEEE", ndk_zti_iostream);
    reg("__ZTINSt3__18ios_base7failureE", ndk_zti_ios_fail);
    reg("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", &_ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", &ThisReturning<&_ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED1Ev>::call);
    reg("__ZNSt3__114basic_iostreamIcNS_11char_traitsIcEEED2Ev", &ThisReturning<&_ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED2Ev>::call);
    reg("__ZThn16_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", &_ZThn16_NSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZThn16_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", &d_thunk_n16<_ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED1Ev>);
    reg("__ZTv0_n24_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED0Ev", &_ZTv0_n24_NSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED0Ev);
    reg("__ZTv0_n24_NSt3__114basic_iostreamIcNS_11char_traitsIcEEED1Ev", &d_vthunk_n24<_ZNSt6__ndk114basic_iostreamIcNS_11char_traitsIcEEED1Ev>);
    reg("__ZNKSt3__16locale4nameEv", &d_locale_name);
    reg("__ZNSt3__16localeC1Ev", &ThisReturning<&_ZNSt6__ndk16localeC1Ev>::call);
    reg("__ZNSt3__16localeC1ERKS0_", &ThisReturning<&_ZNSt6__ndk16localeC1ERKS0_>::call);
    reg("__ZNSt3__16localeC1ERKS0_PKci", &d_locale_ctor_named_category);
    reg("__ZNSt3__16localeC2ERKS0_PKci", &d_locale_ctor_named_category);
    reg("__ZNSt3__16locale6globalERKS0_", &d_locale_global);
    reg("__ZNSt3__16localeD1Ev", &ThisReturning<&_ZNSt6__ndk16localeD1Ev>::call);
    reg("__ZNSt3__16localeaSERKS0_", &_ZNSt6__ndk16localeaSERKS0_);
    reg("__ZNKSt3__16locale9has_facetERNS0_2idE", &_ZNKSt6__ndk16locale9has_facetERNS0_2idE);
    reg("__ZNSt3__16locale5facet16__on_zero_sharedEv", &_ZNSt6__ndk16locale5facet16__on_zero_sharedEv);
    reg("__ZNSt3__16locale5facetD2Ev", &ThisReturning<&_ZNSt6__ndk16locale5facetD2Ev>::call);
    reg("__ZNSt3__16locale2id5__getEv", &_ZNSt6__ndk16locale2id5__getEv);
    reg("__ZNSt3__16locale7classicEv", &_ZNSt6__ndk16locale7classicEv);
    reg("__ZNKSt3__16localeeqERKS0_", &_ZNKSt6__ndk16localeeqERKS0_);
    reg("__ZNSt3__15ctypeIcE2idE", _ZNSt6__ndk15ctypeIcE2idE);
    reg("__ZNSt3__15ctypeIwE2idE", _ZNSt6__ndk15ctypeIwE2idE);
    reg("__ZNSt3__17collateIcE2idE", _ZNSt6__ndk17collateIcE2idE);
    reg("__ZNSt3__18numpunctIcE2idE", _ZNSt6__ndk18numpunctIcE2idE);
    reg("__ZNSt3__18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE", _ZNSt6__ndk18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE);
    reg("__ZNKSt3__18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE3getES4_S4_RNS_8ios_baseERjP2tmPKcSC_", &_ZNKSt6__ndk18time_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE3getES4_S4_RNS_8ios_baseERjP2tmPKcSC_);
    reg("__ZNKSt3__123__match_any_but_newlineIcE6__execERNS_7__stateIcEE", &_ZNKSt6__ndk123__match_any_but_newlineIcE6__execERNS_7__stateIcEE);
    reg("__ZNSt3__111regex_errorC1ENS_15regex_constants10error_typeE", &ThisReturning<&_ZNSt6__ndk111regex_errorC1ENS_15regex_constants10error_typeE>::call);
    reg("__ZNSt3__111regex_errorD1Ev", &ThisReturning<&_ZNSt6__ndk111regex_errorD1Ev>::call);
    reg("__ZNSt3__112system_errorC1ENS_10error_codeE", &ThisReturning<&_ZNSt6__ndk112system_errorC1ENS_10error_codeE>::call);
    reg("__ZNSt3__112system_errorC1ENS_10error_codeEPKc", &ThisReturning<&_ZNSt6__ndk112system_errorC1ENS_10error_codeEPKc>::call);
    reg("__ZNSt3__112system_errorD1Ev", &ThisReturning<&_ZNSt6__ndk112system_errorD1Ev>::call);
    reg("__ZNSt3__114error_categoryD2Ev", &ThisReturning<&_ZNSt6__ndk114error_categoryD2Ev>::call);
    reg("__ZNKSt3__114error_category23default_error_conditionEi", &_ZNKSt6__ndk114error_category23default_error_conditionEi);
    reg("__ZNKSt3__114error_category10equivalentEiRKNS_15error_conditionE", &_ZNKSt6__ndk114error_category10equivalentEiRKNS_15error_conditionE);
    reg("__ZNKSt3__114error_category10equivalentERKNS_10error_codeEi", &_ZNKSt6__ndk114error_category10equivalentERKNS_10error_codeEi);
    reg("__ZNSt11logic_errorC2ERKS_", &ThisReturning<&_ZNSt11logic_errorC2ERKS_>::call);
    reg("__ZNSt3__113basic_filebufIcNS_11char_traitsIcEEEC1Ev", &ThisReturning<&_ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEEC1Ev>::call);
    reg("__ZNSt3__113basic_filebufIcNS_11char_traitsIcEEED1Ev", &ThisReturning<&_ZNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEED1Ev>::call);
    reg("__ZNSt3__113basic_filebufIcNS_11char_traitsIcEEE4openEPKcj", &d_filebuf_open);
    reg("__ZNSt3__16__sortIRNS_6__lessIaaEEPaEEvT0_S5_T_", &d_sort_less<signed char>);
    reg("__ZNSt3__16__sortIRNS_6__lessIddEEPdEEvT0_S5_T_", &d_sort_less<double>);
    reg("__ZNSt3__16__sortIRNS_6__lessIffEEPfEEvT0_S5_T_", &d_sort_less<float>);
    reg("__ZNSt3__16__sortIRNS_6__lessIhhEEPhEEvT0_S5_T_", &d_sort_less<unsigned char>);
    reg("__ZNSt3__16__sortIRNS_6__lessIiiEEPiEEvT0_S5_T_", &d_sort_less<int>);
    reg("__ZNSt3__16__sortIRNS_6__lessIjjEEPjEEvT0_S5_T_", &d_sort_less<unsigned int>);
    reg("__ZNSt3__16__sortIRNS_6__lessIssEEPsEEvT0_S5_T_", &d_sort_less<short>);
    reg("__ZNSt3__16__sortIRNS_6__lessIttEEPtEEvT0_S5_T_", &d_sort_less<unsigned short>);
    reg("__ZNSt3__16__sortIRNS_6__lessIxxEEPxEEvT0_S5_T_", &d_sort_less<long long>);
    reg("__ZNSt3__16__sortIRNS_6__lessIyyEEPyEEvT0_S5_T_", &d_sort_less<unsigned long long>);
    reg("__ZTINSt3__111regex_errorE", ndk_zti_regex_err);
    reg("__ZTINSt3__112bad_weak_ptrE", ndk_zti_bad_weak);
    reg("__ZTINSt3__114error_categoryE", ndk_zti_err_cat);
    reg("__ZTINSt3__119__shared_weak_countE", ndk_zti_sw_cnt);
    reg("__ZTINSt3__16locale5facetE", ndk_zti_loc_facet);
    reg("__ZTVSt12domain_error", ndk_ztv_dom_err);
    reg("__ZTVSt12length_error", ndk_ztv_len_err);
    reg("__ZTVSt12out_of_range", ndk_ztv_oor_err);
    reg("__ZTVNSt3__112bad_weak_ptrE", ndk_ztv_bad_weak);
    reg("__ZTVNSt3__115basic_streambufIcNS_11char_traitsIcEEEE", ndk_ztv_streambuf);
    reg("__ZTTNSt3__118basic_stringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", ndk_ztt_sstream);
    reg("__ZNSt3__119__shared_weak_countD2Ev", &ThisReturning<&ndk_shared_weak_dtor>::call);
    reg("__ZNSt3__119__shared_weak_count14__release_weakEv", &ndk_shared_weak_release);
    reg("__ZNSt3__119__shared_weak_count4lockEv", &ndk_shared_weak_lock);
    reg("__ZNKSt3__119__shared_weak_count13__get_deleterERKSt9type_info", &ndk_shared_weak_get_deleter);
    reg("__ZNSt3__112__get_sp_mutEPKv", &ndk_get_sp_mut);
    reg("__ZNSt3__18__sp_mut4lockEv", &ndk_sp_mut_lock);
    reg("__ZNSt3__18__sp_mut6unlockEv", &ndk_sp_mut_unlock);
    reg("__ZNSt3__111__call_onceERVmPvPFvS2_E", &d_call_once);
    reg("__ZNSt3__16chrono12steady_clock3nowEv", &ndk_steady_now);
    reg("__ZNSt3__16chrono12system_clock3nowEv", &ndk_system_now);
    reg("__ZNSt3__16chrono12system_clock9to_time_tERKNS0_10time_pointIS1_NS0_8durationIxNS_5ratioILl1ELl1000000EEEEEEE", &ndk_system_to_time_t);
    reg("__ZNSt3__16chrono12system_clock11from_time_tEl", &ndk_system_from_time_t);
    reg("__ZNSt3__115system_categoryEv", &ndk_system_category);
    reg("__ZNSt3__116generic_categoryEv", &ndk_generic_category);
    reg("__ZNSt3__120__throw_system_errorEiPKc", &ndk_throw_system_error);
    reg("__ZNSt3__112__next_primeEm", &ndk_next_prime);
    reg("__ZNSt3__15alignEmmRPvRm", &ndk_align);
    reg("__ZNSt3__122__libcpp_verbose_abortEPKcz", &d_verbose_abort);
    reg("__ZNSt3__113random_deviceC1ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE", &ThisReturning<&d_random_device_ctor>::call);
    reg("__ZNSt3__113random_deviceclEv", &d_random_device_call);
    reg("__ZNSt3__113random_deviceD1Ev", &ThisReturning<&d_random_device_dtor>::call);

    reg("__ZNSt3__115recursive_mutexC1Ev", &ThisReturning<&d_rmutex_ctor>::call);
    reg("__ZNSt3__115recursive_mutexD1Ev", &ThisReturning<&d_rmutex_dtor>::call);
    reg("__ZNSt3__115recursive_mutex4lockEv", &d_rmutex_lock);
    reg("__ZNSt3__115recursive_mutex6unlockEv", &d_rmutex_unlock);

    reg("__ZNSt3__118shared_timed_mutexC1Ev", &ThisReturning<&d_shared_mutex_ctor>::call);
    reg("__ZNSt3__118shared_timed_mutex4lockEv", &d_shared_mutex_lock);
    reg("__ZNSt3__118shared_timed_mutex8try_lockEv", &d_shared_mutex_try_lock);
    reg("__ZNSt3__118shared_timed_mutex6unlockEv", &d_shared_mutex_unlock);
    reg("__ZNSt3__118shared_timed_mutex11lock_sharedEv", &d_shared_mutex_lock_shared);
    reg("__ZNSt3__118shared_timed_mutex13unlock_sharedEv", &d_shared_mutex_unlock_shared);

    reg("__ZNSt3__121__throw_runtime_errorEPKc", &ndk_throw_runtime_err);
    reg("__ZNSt11logic_errorC1EPKc", &ThisReturning<&ndk_logic_err_c1>::call);
    reg("__ZNSt11logic_errorC2EPKc", &ThisReturning<&ndk_logic_err_c2>::call);
    reg("__ZNSt11logic_errorC1ERKS_", &ThisReturning<&ndk_logic_err_copy>::call);
    reg("__ZNSt11logic_errorD1Ev", &ThisReturning<&ndk_logic_err_d1>::call);
    reg("__ZNSt11logic_errorD2Ev", &ThisReturning<&ndk_logic_err_d2>::call);
    reg("__ZNKSt11logic_error4whatEv", &ndk_logic_err_what);
    reg("__ZNSt13runtime_errorC1EPKc", &ThisReturning<&ndk_runtime_err_c1>::call);
    reg("__ZNSt13runtime_errorC2EPKc", &ThisReturning<&ndk_runtime_err_c2>::call);
    reg("__ZNSt13runtime_errorC2ERKS_", &ThisReturning<&ndk_runtime_err_copy>::call);
    reg("__ZNSt13runtime_errorD1Ev", &ThisReturning<&ndk_runtime_err_d1>::call);
    reg("__ZNSt13runtime_errorD2Ev", &ThisReturning<&ndk_runtime_err_d2>::call);
    reg("__ZNKSt13runtime_error4whatEv", &ndk_runtime_err_what);
    reg("__ZNSt9bad_allocC1Ev", &ThisReturning<&ndk_bad_alloc_c1>::call);
    reg("__ZNSt9bad_allocD1Ev", &ThisReturning<&ndk_bad_alloc_d1>::call);
    reg("__ZNSt8bad_castC1Ev", &ThisReturning<&ndk_bad_cast_c1>::call);
    reg("__ZNSt8bad_castD1Ev", &ThisReturning<&ndk_bad_cast_d1>::call);
    reg("__ZNSt20bad_array_new_lengthC1Ev", &ThisReturning<&ndk_bad_arr_c1>::call);
    reg("__ZNSt20bad_array_new_lengthD1Ev", &ThisReturning<&ndk_bad_arr_d1>::call);
    reg("__ZNSt9exceptionD2Ev", &ThisReturning<&ndk_exc_d2>::call);
    reg("__ZNKSt9exception4whatEv", &ndk_exc_what);
    reg("__ZNSt12length_errorD1Ev", &ThisReturning<&ndk_len_err_d1>::call);
    reg("__ZNSt12out_of_rangeD1Ev", &ThisReturning<&ndk_oor_err_d1>::call);
    reg("__ZNSt12domain_errorD1Ev", &ThisReturning<&ndk_dom_err_d1>::call);
    reg("__ZNSt3__112bad_weak_ptrD1Ev", &ThisReturning<&ndk_bad_weak_d1>::call);
    reg("__ZNSt3__117bad_function_callD1Ev", &ThisReturning<&ndk_bad_fn_d1>::call);
    reg("__ZTVN10__cxxabiv117__class_type_infoE", ndk_vtv_class_ti);
    reg("__ZTVN10__cxxabiv120__si_class_type_infoE", ndk_vtv_si_ti);
    reg("__ZTVN10__cxxabiv121__vmi_class_type_infoE", ndk_vtv_vmi_ti);
    reg("__ZTVN10__cxxabiv119__pointer_type_infoE", ndk_vtv_ptr_ti);
    reg("__ZTVN10__cxxabiv120__function_type_infoE", ndk_vtv_fn_ti);
    reg("__ZTISt13runtime_error", ndk_zti_runtime_err);
    reg("__ZTISt9bad_alloc", ndk_zti_bad_alloc);
    reg("__ZTISt8bad_cast", ndk_zti_bad_cast);
    reg("__ZTISt9exception", ndk_zti_exc);
    reg("__ZTISt12length_error", ndk_zti_len_err);
    reg("__ZTISt12out_of_range", ndk_zti_oor_err);
    // Type information of the fundamental types (typeid(bool), catching an int, ...): the host's objects, same Itanium
    // layout (vtable, name). Control (0.1.60 log 155322) read typeid(bool).name() from a stub address and crashed
    // printing it.
    {
        auto ti = [&](const char* sym, const std::type_info& t) {
            reg(sym, const_cast<void*>(static_cast<const void*>(&t)));
        };
        ti("__ZTIv", typeid(void));
        ti("__ZTIb", typeid(bool));
        ti("__ZTIc", typeid(char));
        ti("__ZTIa", typeid(signed char));
        ti("__ZTIh", typeid(unsigned char));
        ti("__ZTIs", typeid(short));
        ti("__ZTIt", typeid(unsigned short));
        ti("__ZTIi", typeid(int));
        ti("__ZTIj", typeid(unsigned int));
        ti("__ZTIl", typeid(long));
        ti("__ZTIm", typeid(unsigned long));
        ti("__ZTIx", typeid(long long));
        ti("__ZTIy", typeid(unsigned long long));
        ti("__ZTIf", typeid(float));
        ti("__ZTId", typeid(double));
        ti("__ZTIw", typeid(wchar_t));
        ti("__ZTIDn", typeid(std::nullptr_t));
        ti("__ZTIPKc", typeid(const char*));
        ti("__ZTIPc", typeid(char*));
        ti("__ZTIPKv", typeid(const void*));
        ti("__ZTIPv", typeid(void*));
    }

    // GOG game services (libGalaxy.dylib, libGameServicesGOG.dylib): see the block above this function.
    reg("__ZNSt3__17codecvtIwc11__mbstate_tEC2Em", &ThisReturning<&ndk_codecvt_w_c2>::call);
    reg("__ZNSt3__17codecvtIwc11__mbstate_tED2Ev", &ThisReturning<&ndk_codecvt_w_d2>::call);
    reg("__ZNSt3__17codecvtIcc11__mbstate_tE2idE", ndk_codecvt_c_id);
    reg("__ZNSt3__17codecvtIwc11__mbstate_tE2idE", ndk_codecvt_w_id);
    reg("__ZNSt3__18messagesIcE2idE", ndk_messages_c_id);
    reg("__ZTINSt3__17codecvtIwc11__mbstate_tEE", ndk_zti_codecvt_w);
    reg("__ZTINSt3__114__codecvt_utf8IwEE", ndk_zti_cu8w);
    reg("__ZNKSt3__114__codecvt_utf8IwE10do_unshiftER11__mbstate_tPcS4_RS4_", &ndk_cu8w_unshift);
    reg("__ZNKSt3__114__codecvt_utf8IwE11do_encodingEv", &ndk_cu8w_encoding);
    reg("__ZNKSt3__114__codecvt_utf8IwE13do_max_lengthEv", &ndk_cu8w_max_length);
    reg("__ZNKSt3__114__codecvt_utf8IwE16do_always_noconvEv", &ndk_cu8w_noconv);
    reg("__ZNKSt3__114__codecvt_utf8IwE5do_inER11__mbstate_tPKcS5_RS5_PwS7_RS7_", &ndk_cu8w_in);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE10do_unshiftER11__mbstate_tPcS4_RS4_", &ndk_cu8u16w_unshift);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE11do_encodingEv", &ndk_cu8u16w_encoding);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE13do_max_lengthEv", &ndk_cu8u16w_max_length);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE16do_always_noconvEv", &ndk_cu8u16w_noconv);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE5do_inER11__mbstate_tPKcS5_RS5_PwS7_RS7_", &ndk_cu8u16w_in);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE6do_outER11__mbstate_tPKwS5_RS5_PcS7_RS7_", &ndk_cu8u16w_out);
    reg("__ZNKSt3__120__codecvt_utf8_utf16IwE9do_lengthER11__mbstate_tPKcS5_m", &ndk_cu8u16w_length);
    reg("__ZNSt3__18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE", ndk_time_put_c_id);
    reg("__ZNKSt3__18time_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE3putES4_RNS_8ios_baseEcPK2tmPKcSC_", &ndk_time_put_c_put);
    reg("__ZTVNSt3__113basic_ostreamIcNS_11char_traitsIcEEEE", ndk_ztv_ostream);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEPKv", &ndk_ostream_ls_ptr);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEf", &ndk_ostream_ls_float);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEs", &ndk_ostream_ls_short);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERi", &ndk_istream_rs_int);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERm", &ndk_istream_rs_ulong);
    reg("__ZNSt3__114__shared_countD2Ev", &ThisReturning<&ndk_shared_count_dtor>::call);
    // Without ThisReturning until 0.3.92: Path of Exile throws what this one returns, a null pointer (SIGSEGV in __cxa_throw).
    reg("__ZNSt13runtime_errorC1ERKS_", &ThisReturning<&ndk_runtime_err_copy_c1>::call);
    reg("__ZNSt9bad_allocC2Ev", &ThisReturning<&ndk_bad_alloc_c2>::call);
    reg("___cxa_bad_cast", &ndk_cxa_bad_cast);
    reg("__ZNSt11logic_errorC2ERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", &ThisReturning<&d_logic_error_ctor_dstr>::call);
    reg("__ZNSt3__14stolERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi", &d_stol);
    reg("__ZNSt3__19to_stringEf", &d_to_string_f);
    reg("__ZNSt3__19to_stringEe", &d_to_string_ld);
    reg("__ZNSt3__16__sortIRNS_6__lessIllEEPlEEvT0_S5_T_", &d_sort_long);
    reg("__ZNKSt3__114__codecvt_utf8IwE6do_outER11__mbstate_tPKwS5_RS5_PcS7_RS7_", &ndk_cu8w_out);
    reg("__ZNKSt3__114__codecvt_utf8IwE9do_lengthER11__mbstate_tPKcS5_m", &ndk_cu8w_length);
    reg("__ZTVNSt3__116__narrow_to_utf8ILm32EEE", ndk_ztv_narrow_utf8_32);
    reg("__ZNSt3__116__narrow_to_utf8ILm32EED1Ev", &ThisReturning<&ndk_narrow_utf8_32_d1>::call);
    reg("__ZTINSt3__115basic_streambufIcNS_11char_traitsIcEEEE", ndk_zti_streambuf_c);

    reg("__ZNSt13runtime_errorC1ERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", &ThisReturning<&d_runtime_error_ctor_dstr>::call);
    reg("__ZNSt13runtime_errorC2ERKNSt3__112basic_stringIcNS0_11char_traitsIcEENS0_9allocatorIcEEEE", &ThisReturning<&d_runtime_error_ctor_dstr>::call);
    reg("__ZNSt13runtime_erroraSERKS_", &ndk_runtime_err_assign);
    reg("__ZNSt11range_errorD1Ev", &ThisReturning<&ndk_range_err_d1>::call);
    reg("__ZNSt12length_errorD2Ev", &ThisReturning<&ndk_len_err_d2>::call);
    reg("__ZNSt16invalid_argumentD1Ev", &ThisReturning<&ndk_inv_arg_d1>::call);
    reg("__ZNSt16invalid_argumentD2Ev", &ThisReturning<&ndk_inv_arg_d2>::call);
    reg("__ZNSt8bad_castC2Ev", &ThisReturning<&ndk_bad_cast_c2>::call);
    reg("__ZNSt8bad_castD2Ev", &ThisReturning<&ndk_bad_cast_d2>::call);
    reg("__ZNSt9bad_allocD2Ev", &ThisReturning<&ndk_bad_alloc_d2>::call);
    reg("__ZNKSt9bad_alloc4whatEv", &ndk_bad_alloc_what);
    reg("__ZNSt13exception_ptrC1ERKS_", &ThisReturning<&ndk_exc_ptr_copy>::call);
    reg("__ZNSt13exception_ptrD1Ev", &ThisReturning<&ndk_exc_ptr_dtor>::call);
    reg("__ZNSt13exception_ptraSERKS_", &ndk_exc_ptr_assign);
    reg("__ZSt17current_exceptionv", &ndk_current_exception);
    reg("__ZSt17rethrow_exceptionSt13exception_ptr", &ndk_rethrow_exception);
    reg("___cxa_call_unexpected", &ndk_cxa_call_unexpected);
    reg("___cxa_demangle", &ndk_cxa_demangle);
    reg("__ZnamRKSt9nothrow_t", static_cast<void* (*)(size_t, const std::nothrow_t&)>(&::operator new[]));
    reg("__ZNSt3__16threadD2Ev", &ThisReturning<&ndk_thread_dtor>::call);
    reg("__ZTISt11logic_error", ndk_zti_logic_err);
    reg("__ZTISt11range_error", ndk_zti_range_err);
    reg("__ZTISt12domain_error", ndk_zti_dom_err);
    reg("__ZTISt16invalid_argument", ndk_zti_inv_arg);
    reg("__ZTISt18bad_variant_access", ndk_zti_bad_variant);
    reg("__ZNSt19bad_optional_accessD1Ev", &ThisReturning<&ndk_bad_optional_d1>::call);
    reg("__ZTISt19bad_optional_access", ndk_zti_bad_optional);
    reg("__ZTVSt19bad_optional_access", ndk_ztv_bad_optional);
    reg("__ZTISt20bad_array_new_length", ndk_zti_bad_arr);
    reg("__ZTVSt11range_error", ndk_ztv_range_err);
    reg("__ZTVSt16invalid_argument", ndk_ztv_inv_arg);
    reg("__ZTVSt18bad_variant_access", ndk_ztv_bad_variant);
    reg("__ZTVSt9bad_alloc", ndk_ztv_bad_alloc);
    reg("__ZTVNSt3__117bad_function_callE", ndk_ztv_bad_fn);
    reg("__ZTIc", ndk_zti_char);
    reg("__ZTIf", ndk_zti_float);
    reg("__ZTIh", ndk_zti_uchar);
    reg("__ZTIj", ndk_zti_uint);
    reg("__ZTIt", ndk_zti_ushort);
    reg("__ZTIv", ndk_zti_void);
    reg("__ZTIy", ndk_zti_ullong);

    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4findEPKcmm", &dstr_find_cstr_n);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEmmPKcm", &dstr_compare_pos_cstr_n);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE2atEm", &dstr_at);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6__initEPKcm", &dstr_init_n);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6__initEPKcmm", &dstr_init_reserve);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6__initEmc", &dstr_init_fill);
    reg("__ZNSt3__113basic_ostreamIcNS_11char_traitsIcEEElsEl", &_ZNSt6__ndk113basic_ostreamIcNS_11char_traitsIcEEElsEl);
    reg("__ZNSt3__15mutexD2Ev", &ThisReturning<&d_mutex_dtor>::call);
    reg("__ZTIi", ndk_zti_int);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6assignEPKcm", &dstr_assign_n);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendEmc", &dstr_append_fill);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6appendERKS5_mm", &dstr_append_sub);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertEmmc", &dstr_insert_fill);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE6insertENS_11__wrap_iterIPKcEEc",
        &dstr_insert_iter_char);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEC1ERKS5_", &ThisReturning<&dstr_ctor_copy>::call);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEC1ERKS5_mmRKS4_", &ThisReturning<&dstr_ctor_sub>::call);
    reg("__ZNKSt3__121__basic_string_commonILb1EE20__throw_length_errorEv",
        +[](const void*) { std::__throw_length_error("basic_string"); });
    reg("__ZNKSt3__121__basic_string_commonILb1EE20__throw_out_of_rangeEv",  // IL2CPP's GameAssembly.dylib
        +[](const void*) { std::__throw_out_of_range("basic_string"); });
    reg("__ZNKSt3__120__vector_base_commonILb1EE20__throw_length_errorEv",
        +[](const void*) { std::__throw_length_error("vector"); });
    reg("__ZNKSt3__120__vector_base_commonILb1EE20__throw_out_of_rangeEv",
        +[](const void*) { std::__throw_out_of_range("vector"); });
    reg("__ZNSt3__19to_stringEd", &d_to_string_d);
    reg("__ZNSt3__112placeholders2_1E", &g_placeholder_1);


    // Control (0.1.67 log 174258; the importing images in docs/control_unresolved_imports.txt).
    init_apple_stream_vtables();
    reg("__ZTVNSt3__115basic_stringbufIcNS_11char_traitsIcEENS_9allocatorIcEEEE", apple_stringbuf_vtable());
    reg("__ZNKSt3__115basic_stringbufIcNS_11char_traitsIcEENS_9allocatorIcEEE3strEv", &d_stringbuf_str_get);
    reg("__ZNSt3__115basic_stringbufIcNS_11char_traitsIcEENS_9allocatorIcEEE3strERKNS_12basic_stringIcS2_S4_EE",
        &d_stringbuf_str_set);
    reg("__ZTVNSt3__114basic_ofstreamIcNS_11char_traitsIcEEEE", g_ofstream_vt);
    reg("__ZTTNSt3__114basic_ofstreamIcNS_11char_traitsIcEEEE", g_ofstream_vtt);
    reg("__ZTVNSt3__114basic_ifstreamIcNS_11char_traitsIcEEEE", g_ifstream_vt);
    reg("__ZTTNSt3__114basic_ifstreamIcNS_11char_traitsIcEEEE", g_ifstream_vtt);
    reg("__ZNSt3__114basic_ofstreamIcNS_11char_traitsIcEEE4openEPKcj", &d_ofstream_open);
    reg("__ZTVNSt3__119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", g_ostringstream_vt);
    reg("__ZTTNSt3__119basic_ostringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", ndk_ztt_ostringstream);
    reg("__ZTVNSt3__119basic_istringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", g_istringstream_vt);
    reg("__ZTTNSt3__119basic_istringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", ndk_ztt_istringstream);
    reg("__ZTVNSt3__118basic_stringstreamIcNS_11char_traitsIcEENS_9allocatorIcEEEE", g_stringstream_vt);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE4peekEv", &ndk_istream_peek);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEE5ungetEv", &ndk_istream_unget);
    reg("__ZNSt3__113basic_istreamIcNS_11char_traitsIcEEErsERx", &ndk_istream_rs_llong);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE2atEm", &dstr_at_const);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7compareEmmPKc", &dstr_compare_pos_cstr);
    reg("__ZNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE7replaceEmmPKc", &dstr_replace_pos_cstr);
    reg("__ZNSt3__14stoiERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi", &d_stoi);
    // Civilization VI 1.4.6 reads floats of its config with std::stof (unresolved until 0.2.89: every value read 0).
    reg("__ZNSt3__14stofERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPm", &d_stof);
    reg("__ZNSt3__14stodERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPm", &d_stod);
    reg("__ZNSt3__15stoulERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi", &d_stoul);
    reg("__ZNSt3__15stollERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEEPmi", &d_stoll);
    reg("__ZNKSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEE4copyEPcmm", &dstr_copy);
    reg("__ZNSt3__14__fs10filesystem14__current_pathEPNS_10error_codeE", &d_fs_current_path);
    reg("__ZNSt3__14__fs10filesystem10__absoluteERKNS1_4pathEPNS_10error_codeE", &d_fs_absolute);
    reg("__ZNSt3__14__fs10filesystem11__copy_fileERKNS1_4pathES4_NS1_12copy_optionsEPNS_10error_codeE", &d_fs_copy_file);
    reg("__ZNSt3__14__fs10filesystem11__file_sizeERKNS1_4pathEPNS_10error_codeE", &d_fs_file_size);
    reg("__ZNSt3__14__fs10filesystem17__last_write_timeERKNS1_4pathEPNS_10error_codeE", &d_fs_last_write_time);
    reg("__ZNSt3__14__fs10filesystem7__spaceERKNS1_4pathEPNS_10error_codeE", &d_fs_space);
    reg("__ZNSt3__14__fs10filesystem20__create_directoriesERKNS1_4pathEPNS_10error_codeE", &d_fs_create_directories);
    reg("__ZNSt3__14__fs10filesystem18directory_iteratorC1ERKNS1_4pathEPNS_10error_codeENS1_17directory_optionsE",
        &d_fs_dir_iter_ctor);
    reg("__ZNSt3__14__fs10filesystem18directory_iterator11__incrementEPNS_10error_codeE", &d_fs_dir_iter_increment);
    reg("__ZNKSt3__14__fs10filesystem18directory_iterator13__dereferenceEv", &d_fs_dir_iter_deref);
    reg("__ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILl1ELl1000000000EEEEE", &ndk_sleep_for);
    reg("__ZNSt3__16__sortIRNS_6__lessImmEEPmEEvT0_S5_T_", &d_sort_less<unsigned long>);
    reg("__ZNSt3__16thread20hardware_concurrencyEv", &d_hardware_concurrency);
    reg("__ZNSt3__115recursive_mutex8try_lockEv", &d_rmutex_try_lock);
    reg("__ZNSt3__112future_errorC1ENS_10error_codeE", &ThisReturning<&ndk_future_error_c1>::call);
    reg("__ZNSt3__112future_errorD1Ev", &ThisReturning<&ndk_future_error_d1>::call);
    reg("__ZNSt3__115future_categoryEv", &ndk_future_category);
    reg("__ZTINSt3__112future_errorE", ndk_zti_future_error);
    reg("__ZTVNSt3__112future_errorE", ndk_ztv_future_error);
    reg("__ZTINSt3__112system_errorE", ndk_zti_system_error);
    reg("__ZTINSt3__120__codecvt_utf8_utf16IwEE", ndk_zti_cu8u16w);
    reg("__ZTVSt9exception", ndk_ztv_exception);
    reg("__ZNSt9exceptionD1Ev", &ThisReturning<&ndk_exception_d1>::call);
    reg("__ZSt15set_new_handlerPFvvE", &ndk_set_new_handler);
    reg("___cxa_get_exception_ptr", &ndk_cxa_get_exception_ptr);
    // std::wstring, the wchar_t streams, locales and facets, stream positions.
    add_host_streambuf_vtable(apple_stringbuf_vtable() + 2);
    register_libcxx_wide_symbols(resolver);
    g_assoc_sub_state_ti.vptr = &ndk_vtv_si_ti[2];
    g_assoc_sub_state_ti.base = ndk_zti_shared_count;
    g_assoc_sub_state_vtable[1] = &g_assoc_sub_state_ti;
    reg("__ZTINSt3__117__assoc_sub_stateE", &g_assoc_sub_state_ti);
}

}  // namespace machlator::darwin
