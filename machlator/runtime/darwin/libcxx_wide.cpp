// The wchar_t half of Apple's libc++, and the locale facets as the game's own code expects them.
//
// A game whose text is std::wstring brings the wide stream buffers compiled into its binary and takes the rest
// (basic_istream<wchar_t>, basic_ostream<wchar_t>, the wstring members, the facets) from libc++.1.dylib. Path of Exile
// imports 140 such names (0.3.81 log 2026-12-14 075751) and ended in its static initialisers: a static std::wregex
// asks use_facet<collate<wchar_t>>, the facet's id was an unbound zeroed slot, and libc++ threw std::bad_cast.
//
// What is the same in Apple's and the NDK's libc++ is bound straight to the NDK (libcxx_wide_symbols.inl). Written here
// is what is not:
//  * std::wstring: Apple's alternate layout (24 bytes, 4 characters inline);
//  * std::fpos: 136 bytes on Darwin, 16 here, so every call of a stream buffer's seekoff / seekpos has two forms;
//  * the facets a game calls through their vtables: ctype's classification bits and table (below), and the strings
//    that collate and numpunct return.

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <istream>
#include <iostream>
#include <locale>
#include <map>
#include <mutex>
#include <ostream>
#include <regex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <typeinfo>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"
#include "../loader/symbol_resolver.hpp"
#include "darwin_crt.hpp"
#include "libcxx_layout.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_CXX";

// ---- std::wstring -----------------------------------------------------------------------------------------------

// Apple's std::wstring: the same 24-byte alternate layout as std::string with 4-byte characters. Short form: 5
// characters (4 + terminator), 3 bytes of padding, size in byte 23; long form: pointer, size, allocated count with
// the top bit set.
struct alignas(8) DarwinWString {
    static constexpr size_t kShortCap = 4;
    static constexpr uint64_t kLongFlag64 = 1ULL << 63;
    static constexpr size_t kMaxSize = (size_t{1} << 61) - 8;
    union {
        struct {
            wchar_t data[5];
            uint8_t pad[3];
            uint8_t size;
        } s;
        struct {
            wchar_t* data;
            size_t size;
            size_t cap;
        } l;
    };

    bool is_long() const { return (s.size & 0x80u) != 0; }
    size_t size() const { return is_long() ? l.size : static_cast<size_t>(s.size); }
    size_t capacity() const { return is_long() ? (l.cap & ~kLongFlag64) - 1 : kShortCap; }
    const wchar_t* data() const { return is_long() ? l.data : s.data; }
    wchar_t* ptr() { return is_long() ? l.data : s.data; }
    std::wstring_view view() const { return {data(), size()}; }

    void init_empty() { std::memset(static_cast<void*>(this), 0, sizeof(*this)); }
    void set_size(size_t n) {
        if (is_long()) l.size = n;
        else s.size = static_cast<uint8_t>(n);
    }
    void release() {
        if (is_long() && l.data) guest_free(l.data);
    }
    // A buffer for `n` characters and the terminator; the count is a multiple of four characters, as libc++ rounds.
    static size_t count_for(size_t n) { return (n + 1 + 3) & ~size_t{3}; }
    static wchar_t* new_buffer(size_t count) {
        return static_cast<wchar_t*>(guest_alloc(count * sizeof(wchar_t)));
    }
    void adopt(wchar_t* buf, size_t size, size_t count) {
        release();
        l.data = buf;
        l.size = size;
        l.cap = count | kLongFlag64;
    }

    // Removes n_del characters at pos and opens room for n_add there; the rest moves, the size and the terminator are
    // set. Returns the gap, which the caller fills. Growth doubles the buffer, so appending one by one stays linear.
    wchar_t* splice(size_t pos, size_t n_del, size_t n_add) {
        const size_t sz = size();
        const size_t kept = sz - n_del;
        if (n_add > kMaxSize - kept) std::__throw_length_error("basic_string");
        const size_t ns = kept + n_add;
        const size_t tail = kept - pos;
        if (ns <= capacity()) {
            wchar_t* d = ptr();
            if (tail && n_del != n_add) std::wmemmove(d + pos + n_add, d + pos + n_del, tail);
            d[ns] = L'\0';
            set_size(ns);
            return d + pos;
        }
        const size_t count = count_for(std::max(ns, capacity() * 2));
        wchar_t* buf = new_buffer(count);
        const wchar_t* old = data();
        if (pos) std::wmemcpy(buf, old, pos);
        if (tail) std::wmemcpy(buf + pos + n_add, old + pos + n_del, tail);
        buf[ns] = L'\0';
        adopt(buf, ns, count);
        return buf + pos;
    }
    // The same with the gap filled from src, which may be part of this very string.
    void put(size_t pos, size_t n_del, const wchar_t* src, size_t n_add) {
        std::wstring copy;
        if (n_add && src >= data() && src <= data() + size()) {
            copy.assign(src, n_add);
            src = copy.data();
        }
        wchar_t* gap = splice(pos, n_del, n_add);
        if (n_add) std::wmemcpy(gap, src, n_add);
    }
    void fill(size_t pos, size_t n_del, size_t n_add, wchar_t c) {
        wchar_t* gap = splice(pos, n_del, n_add);
        if (n_add) std::wmemset(gap, c, n_add);
    }
};
static_assert(sizeof(DarwinWString) == 24 && sizeof(wchar_t) == 4);

DarwinWString make_wide(std::wstring_view v) {
    DarwinWString out;
    out.init_empty();
    out.put(0, 0, v.data(), v.size());
    return out;
}

size_t checked_tail(size_t size, size_t pos, size_t n) {
    if (pos > size) std::__throw_out_of_range("basic_string");
    return std::min(n, size - pos);
}

void* w_ctor_copy(DarwinWString* self, const DarwinWString* o) {
    self->init_empty();
    self->put(0, 0, o->data(), o->size());
    return self;
}
void* w_ctor_sub(DarwinWString* self, const DarwinWString* o, size_t pos, size_t n, const void* /*alloc*/) {
    const size_t len = checked_tail(o->size(), pos, n);
    self->init_empty();
    self->put(0, 0, o->data() + pos, len);
    return self;
}
void w_init_n(DarwinWString* self, const wchar_t* p, size_t n) {
    self->init_empty();
    self->put(0, 0, p, n);
}
void w_reserve(DarwinWString* self, size_t n) {
    if (n <= self->capacity()) return;
    if (n > DarwinWString::kMaxSize) std::__throw_length_error("basic_string");
    const size_t size = self->size();
    const size_t count = DarwinWString::count_for(n);
    wchar_t* buf = DarwinWString::new_buffer(count);
    std::wmemcpy(buf, self->data(), size + 1);
    self->adopt(buf, size, count);
}
void w_init_n_reserve(DarwinWString* self, const wchar_t* p, size_t n, size_t reserve) {
    self->init_empty();
    w_reserve(self, std::max(n, reserve));
    self->put(0, 0, p, n);
}
void w_init_fill(DarwinWString* self, size_t n, wchar_t c) {
    self->init_empty();
    self->fill(0, 0, n, c);
}
void* w_dtor(DarwinWString* self) {
    if (self && self->is_long() && self->l.data) {
        guest_free(self->l.data);
        self->l.data = nullptr;
    }
    return self;
}

DarwinWString* w_assign_n(DarwinWString* self, const wchar_t* p, size_t n) {
    self->put(0, self->size(), p, n);
    return self;
}
DarwinWString* w_assign(DarwinWString* self, const wchar_t* p) { return w_assign_n(self, p, std::wcslen(p)); }
DarwinWString* w_assign_copy(DarwinWString* self, const DarwinWString* o) {
    return self == o ? self : w_assign_n(self, o->data(), o->size());
}
DarwinWString* w_assign_char(DarwinWString* self, wchar_t c) { return w_assign_n(self, &c, 1); }
DarwinWString* w_assign_fill(DarwinWString* self, size_t n, wchar_t c) {
    self->fill(0, self->size(), n, c);
    return self;
}
DarwinWString* w_assign_sub(DarwinWString* self, const DarwinWString* o, size_t pos, size_t n) {
    const size_t len = checked_tail(o->size(), pos, n);
    return w_assign_n(self, o->data() + pos, len);
}

DarwinWString* w_append_n(DarwinWString* self, const wchar_t* p, size_t n) {
    self->put(self->size(), 0, p, n);
    return self;
}
DarwinWString* w_append(DarwinWString* self, const wchar_t* p) { return w_append_n(self, p, std::wcslen(p)); }
DarwinWString* w_append_fill(DarwinWString* self, size_t n, wchar_t c) {
    self->fill(self->size(), 0, n, c);
    return self;
}
DarwinWString* w_append_sub(DarwinWString* self, const DarwinWString* o, size_t pos, size_t n) {
    const size_t len = checked_tail(o->size(), pos, n);
    return w_append_n(self, o->data() + pos, len);
}
void w_push_back(DarwinWString* self, wchar_t c) { self->fill(self->size(), 0, 1, c); }
void w_resize(DarwinWString* self, size_t n, wchar_t c) {
    const size_t size = self->size();
    if (n > size) {
        self->fill(size, 0, n - size, c);
    } else {
        self->ptr()[n] = L'\0';
        self->set_size(n);
    }
}
void w_shrink_to_fit(DarwinWString*) {}  // a request the standard lets an implementation ignore

DarwinWString* w_erase(DarwinWString* self, size_t pos, size_t n) {
    self->splice(pos, checked_tail(self->size(), pos, n), 0);
    return self;
}
DarwinWString* w_insert_n(DarwinWString* self, size_t pos, const wchar_t* p, size_t n) {
    checked_tail(self->size(), pos, 0);
    self->put(pos, 0, p, n);
    return self;
}
DarwinWString* w_insert(DarwinWString* self, size_t pos, const wchar_t* p) {
    return w_insert_n(self, pos, p, std::wcslen(p));
}
DarwinWString* w_insert_fill(DarwinWString* self, size_t pos, size_t n, wchar_t c) {
    checked_tail(self->size(), pos, 0);
    self->fill(pos, 0, n, c);
    return self;
}
DarwinWString* w_insert_sub(DarwinWString* self, size_t pos, const DarwinWString* o, size_t pos2, size_t n) {
    const size_t len = checked_tail(o->size(), pos2, n);
    return w_insert_n(self, pos, o->data() + pos2, len);
}
wchar_t* w_insert_iter(DarwinWString* self, const wchar_t* where, wchar_t c) {
    const size_t pos = static_cast<size_t>(where - self->data());
    self->fill(pos, 0, 1, c);
    return self->ptr() + pos;
}
DarwinWString* w_replace_n(DarwinWString* self, size_t pos, size_t n1, const wchar_t* p, size_t n2) {
    self->put(pos, checked_tail(self->size(), pos, n1), p, n2);
    return self;
}
DarwinWString* w_replace(DarwinWString* self, size_t pos, size_t n1, const wchar_t* p) {
    return w_replace_n(self, pos, n1, p, std::wcslen(p));
}
DarwinWString* w_replace_fill(DarwinWString* self, size_t pos, size_t n1, size_t n2, wchar_t c) {
    self->fill(pos, checked_tail(self->size(), pos, n1), n2, c);
    return self;
}
DarwinWString* w_replace_sub(DarwinWString* self, size_t pos, size_t n1, const DarwinWString* o, size_t pos2,
                             size_t n2) {
    const size_t len = checked_tail(o->size(), pos2, n2);
    return w_replace_n(self, pos, n1, o->data() + pos2, len);
}

size_t w_find_c(const DarwinWString* s, wchar_t c, size_t pos) { return s->view().find(c, pos); }
size_t w_rfind_c(const DarwinWString* s, wchar_t c, size_t pos) { return s->view().rfind(c, pos); }
size_t w_find(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) { return s->view().find(p, pos, n); }
size_t w_rfind(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) { return s->view().rfind(p, pos, n); }
size_t w_find_first_of(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) {
    return s->view().find_first_of(p, pos, n);
}
size_t w_find_last_of(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) {
    return s->view().find_last_of(p, pos, n);
}
size_t w_find_first_not_of(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) {
    return s->view().find_first_not_of(p, pos, n);
}
size_t w_find_last_not_of(const DarwinWString* s, const wchar_t* p, size_t pos, size_t n) {
    return s->view().find_last_not_of(p, pos, n);
}
// Wide characters are signed on Darwin and unsigned here: compared as the game's own headers would.
int compare_wide(std::wstring_view a, std::wstring_view b) {
    const size_t n = std::min(a.size(), b.size());
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i]) return static_cast<int32_t>(a[i]) < static_cast<int32_t>(b[i]) ? -1 : 1;
    }
    return a.size() == b.size() ? 0 : (a.size() < b.size() ? -1 : 1);
}
int w_compare(const DarwinWString* s, const wchar_t* p) { return compare_wide(s->view(), p); }
int w_compare_pos_n(const DarwinWString* s, size_t pos, size_t n1, const wchar_t* p, size_t n2) {
    return compare_wide(s->view().substr(pos, n1), {p, n2});
}
int w_compare_pos(const DarwinWString* s, size_t pos, size_t n1, const wchar_t* p) {
    return compare_wide(s->view().substr(pos, n1), p);
}
int w_compare_sub(const DarwinWString* s, size_t pos, size_t n1, const DarwinWString* o, size_t pos2, size_t n2) {
    return compare_wide(s->view().substr(pos, n1), o->view().substr(pos2, n2));
}
wchar_t* w_at(DarwinWString* self, size_t i) {
    if (i >= self->size()) std::__throw_out_of_range("basic_string");
    return self->ptr() + i;
}
size_t w_copy(const DarwinWString* self, wchar_t* dst, size_t n, size_t pos) {
    const size_t len = checked_tail(self->size(), pos, n);
    if (len) std::wmemcpy(dst, self->data() + pos, len);
    return len;
}
DarwinWString w_concat(const wchar_t* lhs, const DarwinWString* rhs) {
    DarwinWString out = make_wide(lhs);
    w_append_n(&out, rhs->data(), rhs->size());
    return out;
}

// libc++'s __grow_by: a larger buffer with the first n_copy characters kept, a gap of n_add, then the tail that
// followed the n_del removed ones. The caller writes the gap and the new size.
void w_grow_by(DarwinWString* self, size_t old_cap, size_t delta_cap, size_t old_sz, size_t n_copy, size_t n_del,
               size_t n_add) {
    if (delta_cap > DarwinWString::kMaxSize - old_cap) std::__throw_length_error("basic_string");
    const size_t count = DarwinWString::count_for(std::max(old_cap + delta_cap, 2 * old_cap));
    wchar_t* buf = DarwinWString::new_buffer(count);
    const wchar_t* old = self->data();
    if (n_copy) std::wmemcpy(buf, old, n_copy);
    const size_t tail = old_sz - n_del - n_copy;
    if (tail) std::wmemcpy(buf + n_copy + n_add, old + n_copy + n_del, tail);
    self->adopt(buf, self->size(), count);
}
// The later form, which also sets the size (the caller still writes the gap and the terminator).
void w_grow_by_without_replace(DarwinWString* self, size_t old_cap, size_t delta_cap, size_t old_sz, size_t n_copy,
                               size_t n_del, size_t n_add) {
    w_grow_by(self, old_cap, delta_cap, old_sz, n_copy, n_del, n_add);
    self->l.size = old_sz - n_del + n_add;
}
void w_grow_by_and_replace(DarwinWString* self, size_t old_cap, size_t delta_cap, size_t old_sz, size_t n_copy,
                           size_t n_del, size_t n_add, const wchar_t* p) {
    const std::wstring added(p ? p : L"", p ? n_add : 0);  // p may lie in the buffer that is freed
    w_grow_by(self, old_cap, delta_cap, old_sz, n_copy, n_del, n_add);
    if (!added.empty()) std::wmemcpy(self->l.data + n_copy, added.data(), added.size());
    self->l.size = old_sz - n_del + n_add;
    self->l.data[self->l.size] = L'\0';
}

template <typename T>
DarwinWString to_wide_number(T v) {
    return make_wide(std::to_wstring(v));
}
DarwinWString to_wide_double(double v) { return make_wide(std::to_wstring(v)); }  // Apple's long double is a double

std::wstring host_wide(const DarwinWString* s) { return std::wstring(s->data(), s->size()); }
int w_stoi(const DarwinWString* s, size_t* idx, int base) { return std::stoi(host_wide(s), idx, base); }
long w_stol(const DarwinWString* s, size_t* idx, int base) { return std::stol(host_wide(s), idx, base); }
long long w_stoll(const DarwinWString* s, size_t* idx, int base) { return std::stoll(host_wide(s), idx, base); }
unsigned long w_stoul(const DarwinWString* s, size_t* idx, int base) { return std::stoul(host_wide(s), idx, base); }
unsigned long long w_stoull(const DarwinWString* s, size_t* idx, int base) {
    return std::stoull(host_wide(s), idx, base);
}
float w_stof(const DarwinWString* s, size_t* idx) { return std::stof(host_wide(s), idx); }
double w_stod(const DarwinWString* s, size_t* idx) { return std::stod(host_wide(s), idx); }

// ---- Facets as the game sees them --------------------------------------------------------------------------------

extern "C" {
const void* ndk_locale_use_facet(const void*, void*) __asm__("_ZNKSt6__ndk16locale9use_facetERNS0_2idE");
void ndk_locale_install(void*, const void*, void*, long) __asm__("_ZNSt6__ndk16locale14__install_ctorERKS0_PNS0_5facetEl");
extern void* ndk_vt_ctype_c[] __asm__("_ZTVNSt6__ndk15ctypeIcEE");
extern void* ndk_vt_ctype_byname_c[] __asm__("_ZTVNSt6__ndk112ctype_bynameIcEE");
extern void* ndk_vt_ctype_w[] __asm__("_ZTVNSt6__ndk15ctypeIwEE");
extern void* ndk_vt_ctype_byname_w[] __asm__("_ZTVNSt6__ndk112ctype_bynameIwEE");
extern void* ndk_vt_collate_c[] __asm__("_ZTVNSt6__ndk17collateIcEE");
extern void* ndk_vt_collate_byname_c[] __asm__("_ZTVNSt6__ndk114collate_bynameIcEE");
extern void* ndk_vt_collate_w[] __asm__("_ZTVNSt6__ndk17collateIwEE");
extern void* ndk_vt_collate_byname_w[] __asm__("_ZTVNSt6__ndk114collate_bynameIwEE");
extern void* ndk_vt_numpunct_c[] __asm__("_ZTVNSt6__ndk18numpunctIcEE");
extern void* ndk_vt_numpunct_byname_c[] __asm__("_ZTVNSt6__ndk115numpunct_bynameIcEE");
extern void* ndk_vt_numpunct_w[] __asm__("_ZTVNSt6__ndk18numpunctIwEE");
extern void* ndk_vt_numpunct_byname_w[] __asm__("_ZTVNSt6__ndk115numpunct_bynameIwEE");
}

// std::ctype_base::mask: 32-bit <ctype.h> bits on Darwin, libc++'s own 64-bit set on Android. The game has Darwin's
// constants in its code, reads ctype<char>'s table itself (ctype<char>::is is inline) and passes them to ctype<wchar_t>.
// With Android's table behind those reads no character was a space, a digit or a letter: `stream >> std::string` ran to
// the end of the stream, and \d, \w, \s and [[:alpha:]] of std::regex matched nothing.
struct MaskPair {
    uint32_t darwin;
    std::ctype_base::mask host;
};
constexpr MaskPair kMasks[] = {
    {0x00000100u, std::ctype_base::alpha}, {0x00000200u, std::ctype_base::cntrl},
    {0x00000400u, std::ctype_base::digit}, {0x00001000u, std::ctype_base::lower},
    {0x00002000u, std::ctype_base::punct}, {0x00004000u, std::ctype_base::space},
    {0x00008000u, std::ctype_base::upper}, {0x00010000u, std::ctype_base::xdigit},
    {0x00020000u, std::ctype_base::blank}, {0x00040000u, std::ctype_base::print},
#ifdef __ANDROID__
    {0x00000080u, 0x8000ul},  // regex_traits::__regex_word, the "_" of \w
#else
    {0x00000080u, std::ctype_base::__regex_word},
#endif
};
std::ctype_base::mask mask_to_host(uint32_t m) {
    std::ctype_base::mask out = 0;
    for (const MaskPair& p : kMasks) if (m & p.darwin) out |= p.host;
    return out;
}
uint32_t mask_to_darwin(std::ctype_base::mask m) {
    uint32_t out = 0;
    for (const MaskPair& p : kMasks) if (m & p.host) out |= p.darwin;
    return out;
}

// The head of std::locale::facet: vptr (complete destructor, deleting destructor, __on_zero_shared) and the count. The
// classes below add the virtual functions in the order of libc++'s declarations. Small results are returned as int:
// Apple's callers rely on the callee having extended them, and char is signed there.
int apple_char(char c) { return static_cast<signed char>(c); }

struct FacetHead {
    virtual ~FacetHead() = default;
    virtual void on_zero_shared() noexcept {}
    long shared_owners = 0;
};

struct CtypeCharView : FacetHead {
    // ctype<char>'s own members, read by the game's inline code: the table and whether the facet owns it.
    const uint32_t* tab = darwin_rune_types();
    bool del = false;
    const std::ctype<char>* host;
    explicit CtypeCharView(const void* f) : host(static_cast<const std::ctype<char>*>(f)) {}
    virtual int do_toupper(char c) const { return apple_char(host->toupper(c)); }
    virtual const char* do_toupper(char* lo, const char* hi) const { return host->toupper(lo, hi); }
    virtual int do_tolower(char c) const { return apple_char(host->tolower(c)); }
    virtual const char* do_tolower(char* lo, const char* hi) const { return host->tolower(lo, hi); }
    virtual int do_widen(char c) const { return apple_char(host->widen(c)); }
    virtual const char* do_widen(const char* lo, const char* hi, char* to) const { return host->widen(lo, hi, to); }
    virtual int do_narrow(char c, char dflt) const { return apple_char(host->narrow(c, dflt)); }
    virtual const char* do_narrow(const char* lo, const char* hi, char dflt, char* to) const {
        return host->narrow(lo, hi, dflt, to);
    }
};

struct CtypeWideView : FacetHead {
    const std::ctype<wchar_t>* host;
    explicit CtypeWideView(const void* f) : host(static_cast<const std::ctype<wchar_t>*>(f)) {}
    virtual int do_is(uint32_t m, wchar_t c) const { return host->is(mask_to_host(m), c) ? 1 : 0; }
    virtual const wchar_t* do_is(const wchar_t* lo, const wchar_t* hi, uint32_t* vec) const {
        for (; lo != hi; ++lo, ++vec) {
            std::ctype_base::mask m = 0;
            host->is(lo, lo + 1, &m);
            *vec = mask_to_darwin(m);
        }
        return hi;
    }
    virtual const wchar_t* do_scan_is(uint32_t m, const wchar_t* lo, const wchar_t* hi) const {
        return host->scan_is(mask_to_host(m), lo, hi);
    }
    virtual const wchar_t* do_scan_not(uint32_t m, const wchar_t* lo, const wchar_t* hi) const {
        return host->scan_not(mask_to_host(m), lo, hi);
    }
    virtual wchar_t do_toupper(wchar_t c) const { return host->toupper(c); }
    virtual const wchar_t* do_toupper(wchar_t* lo, const wchar_t* hi) const { return host->toupper(lo, hi); }
    virtual wchar_t do_tolower(wchar_t c) const { return host->tolower(c); }
    virtual const wchar_t* do_tolower(wchar_t* lo, const wchar_t* hi) const { return host->tolower(lo, hi); }
    virtual wchar_t do_widen(char c) const { return host->widen(c); }
    virtual const char* do_widen(const char* lo, const char* hi, wchar_t* to) const { return host->widen(lo, hi, to); }
    virtual int do_narrow(wchar_t c, char dflt) const { return apple_char(host->narrow(c, dflt)); }
    virtual const wchar_t* do_narrow(const wchar_t* lo, const wchar_t* hi, char dflt, char* to) const {
        return host->narrow(lo, hi, dflt, to);
    }
};

DarwinString make_narrow(const std::string& v) {
    DarwinString out;
    out.init_empty();
    out.assign_bytes(v.data(), v.size());
    return out;
}
DarwinString apple_string(const std::string& v) { return make_narrow(v); }
DarwinWString apple_string(const std::wstring& v) { return make_wide(v); }
template <typename C>
using AppleString = std::conditional_t<std::is_same_v<C, char>, DarwinString, DarwinWString>;

template <typename C>
struct CollateView : FacetHead {
    const std::collate<C>* host;
    explicit CollateView(const void* f) : host(static_cast<const std::collate<C>*>(f)) {}
    virtual int do_compare(const C* lo1, const C* hi1, const C* lo2, const C* hi2) const {
        return host->compare(lo1, hi1, lo2, hi2);
    }
    virtual AppleString<C> do_transform(const C* lo, const C* hi) const { return apple_string(host->transform(lo, hi)); }
    virtual long do_hash(const C* lo, const C* hi) const { return host->hash(lo, hi); }
};

template <typename C>
struct NumpunctView : FacetHead {
    using Result = std::conditional_t<std::is_same_v<C, char>, int, wchar_t>;
    const std::numpunct<C>* host;
    explicit NumpunctView(const void* f) : host(static_cast<const std::numpunct<C>*>(f)) {}
    static Result small(C c) {
        if constexpr (std::is_same_v<C, char>) return apple_char(c);
        else return c;
    }
    virtual Result do_decimal_point() const { return small(host->decimal_point()); }
    virtual Result do_thousands_sep() const { return small(host->thousands_sep()); }
    virtual DarwinString do_grouping() const { return make_narrow(host->grouping()); }
    virtual AppleString<C> do_truename() const { return apple_string(host->truename()); }
    virtual AppleString<C> do_falsename() const { return apple_string(host->falsename()); }
};

struct FacetKind {
    void* id;                    // the id object the game's import is bound to
    const void* vtables[2];      // the NDK's own classes: anything else is the game's facet and goes back as it is
    const void* (*make)(const void* host);
};
template <typename V>
const void* make_view(const void* host) {
    return new V(host);
}
const FacetKind* facet_kind(const void* id) {
    static const FacetKind kKinds[] = {
        {&std::ctype<char>::id, {&ndk_vt_ctype_c[2], &ndk_vt_ctype_byname_c[2]}, &make_view<CtypeCharView>},
        {&std::ctype<wchar_t>::id, {&ndk_vt_ctype_w[2], &ndk_vt_ctype_byname_w[2]}, &make_view<CtypeWideView>},
        {&std::collate<char>::id, {&ndk_vt_collate_c[2], &ndk_vt_collate_byname_c[2]}, &make_view<CollateView<char>>},
        {&std::collate<wchar_t>::id, {&ndk_vt_collate_w[2], &ndk_vt_collate_byname_w[2]},
         &make_view<CollateView<wchar_t>>},
        {&std::numpunct<char>::id, {&ndk_vt_numpunct_c[2], &ndk_vt_numpunct_byname_c[2]},
         &make_view<NumpunctView<char>>},
        {&std::numpunct<wchar_t>::id, {&ndk_vt_numpunct_w[2], &ndk_vt_numpunct_byname_w[2]},
         &make_view<NumpunctView<wchar_t>>},
    };
    for (const FacetKind& k : kKinds) if (k.id == id) return &k;
    return nullptr;
}

// Views made so far. The classic locale's facets are nearly every call and live for ever: they have a slot of their own
// that is read without the lock. The views of other locales keep that locale, so a facet the game holds stays valid;
// a process names few locales.
struct ViewBook {
    std::mutex mtx;
    std::unordered_map<const void*, const void*> by_host;
    std::unordered_map<const void*, const void*> by_view;
    std::vector<std::locale> kept;
};
ViewBook& view_book() {
    static auto* book = new ViewBook;
    return *book;
}

const void* d_locale_use_facet(const std::locale* loc, void* id) {
    const void* host = ndk_locale_use_facet(loc, id);
    const FacetKind* kind = facet_kind(id);
    if (!kind) return host;
    const void* vptr = *static_cast<const void* const*>(host);
    if (vptr != kind->vtables[0] && vptr != kind->vtables[1]) return host;
    struct Last {
        const void* host = nullptr;
        const void* view = nullptr;
    };
    static thread_local Last t_last[4];
    Last& slot = t_last[(reinterpret_cast<uintptr_t>(host) >> 4) & 3];
    if (slot.host == host) return slot.view;
    ViewBook& book = view_book();
    std::lock_guard lock(book.mtx);
    const void*& view = book.by_host[host];
    if (!view) {
        view = kind->make(host);
        book.by_view[view] = host;
        book.kept.push_back(*loc);  // the facet's address is the key: it must not be freed and used again
    }
    slot = {host, view};
    return view;
}

// std::locale(other, facet) and locale::combine: a view the game got from use_facet goes back in as the NDK's facet.
void* d_locale_install(void* self, const void* other, void* facet, long id) {
    {
        ViewBook& book = view_book();
        std::lock_guard lock(book.mtx);
        if (const auto it = book.by_view.find(facet); it != book.by_view.end()) facet = const_cast<void*>(it->second);
    }
    ndk_locale_install(self, other, facet, id);
    return self;
}

int d_get_classname(const char* name, int icase) {
    return static_cast<int>(mask_to_darwin(std::__get_classname(name, (icase & 1) != 0)));
}
DarwinString d_get_collation_name(const char* name) { return make_narrow(std::__get_collation_name(name)); }

// std::locale("name"): Bionic knows "C", "POSIX", "C.UTF-8" and "en_US.UTF-8"; every other name macOS has ("en_US",
// "de_DE.UTF-8") throws here. A name of that form is UTF-8 text on a Mac, so it becomes C.UTF-8; a name of any other form is
// refused as libc++ refuses it.
std::locale named_locale(const char* name) {
    try {
        return std::locale(name);
    } catch (const std::runtime_error&) {
        const auto lower = [](char c) { return c >= 'a' && c <= 'z'; };
        const auto upper = [](char c) { return c >= 'A' && c <= 'Z'; };
        const std::string_view n(name);
        const bool mac_name = n.size() >= 5 && lower(n[0]) && lower(n[1]) && n[2] == '_' && upper(n[3]) && upper(n[4]) &&
                              (n.size() == 5 || n[5] == '.' || n[5] == '@');
        if (!mac_name) throw;
    }
    MLR_LOGI(kTag, "std::locale(\"%s\"): not one of Android's locales, C.UTF-8 is used", name);
    return std::locale("C.UTF-8");
}
// One locale per name: a game that makes the same one on every call would otherwise leave its facets' views behind.
void* d_locale_ctor_name(void* self, const char* name) {
    if (!name) std::__throw_runtime_error("locale constructed with null");
    static std::mutex mtx;
    static auto* made = new std::map<std::string, std::locale, std::less<>>;
    std::lock_guard lock(mtx);
    auto it = made->find(std::string_view(name));
    if (it == made->end()) it = made->emplace(name, named_locale(name)).first;
    new (self) std::locale(it->second);
    return self;
}
void* d_locale_ctor_string(void* self, const DarwinString* name) {
    return d_locale_ctor_name(self, std::string(name->data(), name->size()).c_str());
}

void* d_system_error_ctor(std::system_error* self, int val, const std::error_category* cat, const DarwinString* what) {
    new (self) std::system_error(std::error_code(val, *cat), std::string(what->data(), what->size()));
    return self;
}

// ---- Streams -----------------------------------------------------------------------------------------------------

// Stream buffers whose virtual functions are the runtime's: their seekoff / seekpos return the NDK's fpos in registers.
// Any other buffer is a class of the game, and returns Darwin's fpos through x8.
constexpr int kMaxHostBuffers = 12;
const void* g_host_streambuf_vptr[kMaxHostBuffers];
int g_host_streambufs = 0;

bool is_host_streambuf(const void* sb) {
    const void* vptr = *static_cast<const void* const*>(sb);
    for (int i = 0; i < g_host_streambufs; ++i) if (g_host_streambuf_vptr[i] == vptr) return true;
    return false;
}

DarwinFpos make_fpos(int64_t off) {
    DarwinFpos p{};
    p.off = off;
    return p;
}

// The slots of basic_streambuf's vtable: two destructors, imbue, setbuf, seekoff, seekpos, ...
template <typename C>
DarwinFpos buffer_seekoff(std::basic_streambuf<C>* sb, int64_t off, std::ios_base::seekdir way, unsigned which) {
    if (is_host_streambuf(sb)) return make_fpos(static_cast<int64_t>(std::streamoff(sb->pubseekoff(off, way, which))));
    using Fn = DarwinFpos (*)(void*, int64_t, int, unsigned);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(sb))[4])(sb, off, static_cast<int>(way), which);
}
template <typename C>
DarwinFpos buffer_seekpos(std::basic_streambuf<C>* sb, const DarwinFpos& pos, unsigned which) {
    if (is_host_streambuf(sb)) {
        return make_fpos(static_cast<int64_t>(std::streamoff(sb->pubseekpos(std::streampos(pos.off), which))));
    }
    using Fn = DarwinFpos (*)(void*, DarwinFpos, unsigned);
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(sb))[5])(sb, pos, which);
}

template <typename C>
DarwinFpos is_tellg(void* self) {
    auto& is = *static_cast<std::basic_istream<C>*>(self);
    DarwinFpos r = make_fpos(-1);
    const typename std::basic_istream<C>::sentry ok(is, true);
    if (!ok) return r;
    try {
        r = buffer_seekoff<C>(is.rdbuf(), 0, std::ios_base::cur, std::ios_base::in);
    } catch (...) {
        is.__set_badbit_and_consider_rethrow();
    }
    return r;
}
template <typename C, typename Seek>
void* is_seek(void* self, Seek seek) {
    auto& is = *static_cast<std::basic_istream<C>*>(self);
    is.clear(is.rdstate() & ~std::ios_base::eofbit);
    const typename std::basic_istream<C>::sentry ok(is, true);
    if (!ok) return self;
    bool failed = false;
    try {
        failed = seek(is.rdbuf()).off == -1;
    } catch (...) {
        is.__set_badbit_and_consider_rethrow();
    }
    if (failed) is.setstate(std::ios_base::failbit);
    return self;
}
template <typename C>
void* is_seekg_pos(void* self, DarwinFpos pos) {
    return is_seek<C>(self, [&](auto* sb) { return buffer_seekpos<C>(sb, pos, std::ios_base::in); });
}
template <typename C>
void* is_seekg_off(void* self, int64_t off, int way) {
    return is_seek<C>(self, [&](auto* sb) {
        return buffer_seekoff<C>(sb, off, static_cast<std::ios_base::seekdir>(way), std::ios_base::in);
    });
}
template <typename C>
DarwinFpos os_tellp(void* self) {
    auto& os = *static_cast<std::basic_ostream<C>*>(self);
    return os.fail() ? make_fpos(-1) : buffer_seekoff<C>(os.rdbuf(), 0, std::ios_base::cur, std::ios_base::out);
}
template <typename C, typename Seek>
void* os_seek(void* self, Seek seek) {
    auto& os = *static_cast<std::basic_ostream<C>*>(self);
    const typename std::basic_ostream<C>::sentry ok(os);
    if (!os.fail() && seek(os.rdbuf()).off == -1) os.setstate(std::ios_base::failbit);
    return self;
}
template <typename C>
void* os_seekp_pos(void* self, DarwinFpos pos) {
    return os_seek<C>(self, [&](auto* sb) { return buffer_seekpos<C>(sb, pos, std::ios_base::out); });
}
template <typename C>
void* os_seekp_off(void* self, int64_t off, int way) {
    return os_seek<C>(self, [&](auto* sb) {
        return buffer_seekoff<C>(sb, off, static_cast<std::ios_base::seekdir>(way), std::ios_base::out);
    });
}

// basic_streambuf's own seekoff / seekpos, which a game's buffer inherits: no seeking.
DarwinFpos sb_seekoff_default(void*, int64_t, int, unsigned) { return make_fpos(-1); }
DarwinFpos sb_seekpos_default(void*, DarwinFpos, unsigned) { return make_fpos(-1); }

// Apple's arm64 long double is a double; the NDK's is 128 bits.
template <typename C>
void* os_put_ldouble(void* self, double v) {
    *static_cast<std::basic_ostream<C>*>(self) << static_cast<long double>(v);
    return self;
}
template <typename C>
void* is_get_ldouble(void* self, double* v) {
    long double x = 0;
    *static_cast<std::basic_istream<C>*>(self) >> x;
    *v = static_cast<double>(x);
    return self;
}

extern "C" {
void ndk_wistream_d1(void*) __asm__("_ZNSt6__ndk113basic_istreamIwNS_11char_traitsIwEEED1Ev");
void ndk_wostream_d1(void*) __asm__("_ZNSt6__ndk113basic_ostreamIwNS_11char_traitsIwEEED1Ev");
extern void* ndk_vt_filebuf_c[] __asm__("_ZTVNSt6__ndk113basic_filebufIcNS_11char_traitsIcEEEE");
extern void* ndk_vt_streambuf_c[] __asm__("_ZTVNSt6__ndk115basic_streambufIcNS_11char_traitsIcEEEE");
extern void* ndk_vt_streambuf_w[] __asm__("_ZTVNSt6__ndk115basic_streambufIwNS_11char_traitsIwEEEE");
}
// Deleting destructors: the memory is the game's.
template <void (*D1)(void*)>
void stream_d0(void* self) {
    D1(self);
    guest_free(self);
}
template <void (*D1)(void*)>
void stream_d0_from_ios(void* ios) {
    const auto* vptr = *static_cast<const std::ptrdiff_t* const*>(ios);
    stream_d0<D1>(static_cast<char*>(ios) + vptr[-3]);
}

// Constructors and destructors of the symbol table: the NDK's return nothing, Apple's return `this`.
template <void (*F)(void*, void*, void*, void*)>
void* returning_this(void* self, void* a, void* b, void* c) {
    F(self, a, b, c);
    return self;
}

}  // namespace

void add_host_streambuf_vtable(const void* vptr) {
    if (g_host_streambufs < kMaxHostBuffers) g_host_streambuf_vptr[g_host_streambufs++] = vptr;
}

void register_libcxx_wide_symbols(loader::SymbolResolver& resolver) {
    const auto reg = [&](const char* name, auto ptr) {
        resolver.register_host_library_symbol("libc++.1.dylib", name, reinterpret_cast<void*>(ptr));
    };
    const auto data = [&](const char* name, const void* ptr) {
        resolver.register_host_library_symbol("libc++.1.dylib", name, const_cast<void*>(ptr));
    };

    // The NDK's own functions and objects. Each declaration names one symbol through its assembler label; the C++ name
    // only has to be its own.
#define MLR_CXX_CAT2(a, b) a##b
#define MLR_CXX_CAT(a, b) MLR_CXX_CAT2(a, b)
#define MLR_CXX_FN_(id, host, guest) \
    {                                \
        void id() __asm__(host);     \
        reg(guest, &id);             \
    }
#define MLR_CXX_THIS_(id, host, guest)                       \
    {                                                        \
        void id(void*, void*, void*, void*) __asm__(host);   \
        reg(guest, &returning_this<&id>);                    \
    }
#define MLR_CXX_DATA_(id, host, guest)           \
    {                                            \
        extern const char id[] __asm__(host);    \
        data(guest, id);                         \
    }
#define MLR_CXX_FN(host, guest) MLR_CXX_FN_(MLR_CXX_CAT(mlr_cxx_fn_, __LINE__), host, guest)
#define MLR_CXX_THIS(host, guest) MLR_CXX_THIS_(MLR_CXX_CAT(mlr_cxx_this_, __LINE__), host, guest)
#define MLR_CXX_DATA(host, guest) MLR_CXX_DATA_(MLR_CXX_CAT(mlr_cxx_data_, __LINE__), host, guest)
#include "libcxx_wide_symbols.inl"
#undef MLR_CXX_FN
#undef MLR_CXX_THIS
#undef MLR_CXX_DATA
#undef MLR_CXX_FN_
#undef MLR_CXX_THIS_
#undef MLR_CXX_DATA_
#undef MLR_CXX_CAT
#undef MLR_CXX_CAT2

    // std::wstring: every out-of-line member libc++.1.dylib has for it.
    const auto wstr = [&](const char* member, bool is_const, auto ptr) {
        const std::string name = std::string(is_const ? "__ZNKSt3__1" : "__ZNSt3__1") +
                                 "12basic_stringIwNS_11char_traitsIwEENS_9allocatorIwEEE" + member;
        reg(name.c_str(), ptr);
    };
    wstr("C1ERKS5_", false, &w_ctor_copy);
    wstr("C2ERKS5_", false, &w_ctor_copy);
    wstr("C1ERKS5_mmRKS4_", false, &w_ctor_sub);
    wstr("C2ERKS5_mmRKS4_", false, &w_ctor_sub);
    wstr("D1Ev", false, &w_dtor);
    wstr("D2Ev", false, &w_dtor);
    wstr("6__initEPKwm", false, &w_init_n);
    wstr("6__initEPKwmm", false, &w_init_n_reserve);
    wstr("6__initEmw", false, &w_init_fill);
    wstr("25__init_copy_ctor_externalEPKwm", false, &w_init_n);
    wstr("aSERKS5_", false, &w_assign_copy);
    wstr("aSEw", false, &w_assign_char);
    wstr("6assignEPKw", false, &w_assign);
    wstr("6assignEPKwm", false, &w_assign_n);
    wstr("6assignEmw", false, &w_assign_fill);
    wstr("6assignERKS5_mm", false, &w_assign_sub);
    wstr("17__assign_externalEPKw", false, &w_assign);
    wstr("17__assign_externalEPKwm", false, &w_assign_n);
    wstr("17__assign_no_aliasILb0EEERS5_PKwm", false, &w_assign_n);
    wstr("17__assign_no_aliasILb1EEERS5_PKwm", false, &w_assign_n);
    wstr("6appendEPKw", false, &w_append);
    wstr("6appendEPKwm", false, &w_append_n);
    wstr("6appendEmw", false, &w_append_fill);
    wstr("6appendERKS5_mm", false, &w_append_sub);
    wstr("9push_backEw", false, &w_push_back);
    wstr("6resizeEmw", false, &w_resize);
    wstr("7reserveEm", false, &w_reserve);
    wstr("13shrink_to_fitEv", false, &w_shrink_to_fit);
    wstr("5eraseEmm", false, &w_erase);
    wstr("26__erase_external_with_moveEmm", false, &w_erase);
    wstr("6insertEmPKw", false, &w_insert);
    wstr("6insertEmPKwm", false, &w_insert_n);
    wstr("6insertEmmw", false, &w_insert_fill);
    wstr("6insertEmRKS5_mm", false, &w_insert_sub);
    wstr("6insertENS_11__wrap_iterIPKwEEw", false, &w_insert_iter);
    wstr("7replaceEmmPKw", false, &w_replace);
    wstr("7replaceEmmPKwm", false, &w_replace_n);
    wstr("7replaceEmmmw", false, &w_replace_fill);
    wstr("7replaceEmmRKS5_mm", false, &w_replace_sub);
    wstr("9__grow_byEmmmmmm", false, &w_grow_by);
    wstr("25__grow_by_without_replaceEmmmmmm", false, &w_grow_by_without_replace);
    wstr("21__grow_by_and_replaceEmmmmmmPKw", false, &w_grow_by_and_replace);
    wstr("2atEm", false, &w_at);
    wstr("2atEm", true, &w_at);
    wstr("4findEwm", true, &w_find_c);
    wstr("5rfindEwm", true, &w_rfind_c);
    wstr("4findEPKwmm", true, &w_find);
    wstr("5rfindEPKwmm", true, &w_rfind);
    wstr("13find_first_ofEPKwmm", true, &w_find_first_of);
    wstr("12find_last_ofEPKwmm", true, &w_find_last_of);
    wstr("17find_first_not_ofEPKwmm", true, &w_find_first_not_of);
    wstr("16find_last_not_ofEPKwmm", true, &w_find_last_not_of);
    wstr("7compareEPKw", true, &w_compare);
    wstr("7compareEmmPKw", true, &w_compare_pos);
    wstr("7compareEmmPKwm", true, &w_compare_pos_n);
    wstr("7compareEmmRKS5_mm", true, &w_compare_sub);
    wstr("4copyEPwmm", true, &w_copy);
    reg("__ZNSt3__1plIwNS_11char_traitsIwEENS_9allocatorIwEEEENS_12basic_stringIT_T0_T1_EEPKS6_RKS9_", &w_concat);

    reg("__ZNSt3__110to_wstringEi", &to_wide_number<int>);
    reg("__ZNSt3__110to_wstringEj", &to_wide_number<unsigned>);
    reg("__ZNSt3__110to_wstringEl", &to_wide_number<long>);
    reg("__ZNSt3__110to_wstringEm", &to_wide_number<unsigned long>);
    reg("__ZNSt3__110to_wstringEx", &to_wide_number<long long>);
    reg("__ZNSt3__110to_wstringEy", &to_wide_number<unsigned long long>);
    reg("__ZNSt3__110to_wstringEf", &to_wide_number<float>);
    reg("__ZNSt3__110to_wstringEd", &to_wide_double);
    reg("__ZNSt3__110to_wstringEe", &to_wide_double);
    const auto parse = [&](const char* prefix, const char* suffix, auto ptr) {
        const std::string name = std::string("__ZNSt3__1") + prefix +
                                 "ERKNS_12basic_stringIwNS_11char_traitsIwEENS_9allocatorIwEEEE" + suffix;
        reg(name.c_str(), ptr);
    };
    parse("4stoi", "Pmi", &w_stoi);
    parse("4stol", "Pmi", &w_stol);
    parse("5stoll", "Pmi", &w_stoll);
    parse("5stoul", "Pmi", &w_stoul);
    parse("6stoull", "Pmi", &w_stoull);
    parse("4stof", "Pm", &w_stof);
    parse("4stod", "Pm", &w_stod);
    parse("5stold", "Pm", &w_stod);

    // Locales and facets.
    reg("__ZNKSt3__16locale9use_facetERNS0_2idE", &d_locale_use_facet);
    reg("__ZNSt3__16locale14__install_ctorERKS0_PNS0_5facetEl", &d_locale_install);
    reg("__ZNSt3__16localeC1EPKc", &d_locale_ctor_name);
    reg("__ZNSt3__16localeC2EPKc", &d_locale_ctor_name);
    reg("__ZNSt3__16localeC1ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE", &d_locale_ctor_string);
    reg("__ZNSt3__16localeC2ERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE", &d_locale_ctor_string);
    reg("__ZNSt3__15ctypeIcE13classic_tableEv", &darwin_rune_types);
    reg("__ZNSt3__115__get_classnameEPKcb", &d_get_classname);
    reg("__ZNSt3__120__get_collation_nameEPKc", &d_get_collation_name);
    for (const char* ctor : {"C1", "C2"}) {
        reg((std::string("__ZNSt3__112system_error") + ctor +
             "ENS_10error_codeERKNS_12basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE").c_str(),
            &d_system_error_ctor);
    }

    // Streams: positions, long double, deleting destructors.
    add_host_streambuf_vtable(&ndk_vt_filebuf_c[2]);
    add_host_streambuf_vtable(&ndk_vt_streambuf_c[2]);
    add_host_streambuf_vtable(&ndk_vt_streambuf_w[2]);
    for (const void* sb : {static_cast<const void*>(std::cin.rdbuf()), static_cast<const void*>(std::cout.rdbuf()),
                           static_cast<const void*>(std::wcin.rdbuf()), static_cast<const void*>(std::wcout.rdbuf())}) {
        if (sb && !is_host_streambuf(sb)) add_host_streambuf_vtable(*static_cast<const void* const*>(sb));
    }
    const auto streams = [&]<typename C>(C, const std::string& c) {
        const std::string is = "__ZNSt3__113basic_istreamI" + c + "NS_11char_traitsI" + c + "EEE";
        const std::string os = "__ZNSt3__113basic_ostreamI" + c + "NS_11char_traitsI" + c + "EEE";
        const std::string sb = "__ZNSt3__115basic_streambufI" + c + "NS_11char_traitsI" + c + "EEE";
        reg((is + "5tellgEv").c_str(), &is_tellg<C>);
        reg((is + "5seekgENS_4fposI11__mbstate_tEE").c_str(), &is_seekg_pos<C>);
        reg((is + "5seekgExNS_8ios_base7seekdirE").c_str(), &is_seekg_off<C>);
        reg((is + "rsERe").c_str(), &is_get_ldouble<C>);
        reg((os + "5tellpEv").c_str(), &os_tellp<C>);
        reg((os + "5seekpENS_4fposI11__mbstate_tEE").c_str(), &os_seekp_pos<C>);
        reg((os + "5seekpExNS_8ios_base7seekdirE").c_str(), &os_seekp_off<C>);
        reg((os + "lsEe").c_str(), &os_put_ldouble<C>);
        reg((sb + "7seekoffExNS_8ios_base7seekdirEj").c_str(), &sb_seekoff_default);
        reg((sb + "7seekposENS_4fposI11__mbstate_tEEj").c_str(), &sb_seekpos_default);
    };
    streams(char{}, "c");
    streams(wchar_t{}, "w");
    reg("__ZNSt3__113basic_istreamIwNS_11char_traitsIwEEED0Ev", &stream_d0<&ndk_wistream_d1>);
    reg("__ZNSt3__113basic_ostreamIwNS_11char_traitsIwEEED0Ev", &stream_d0<&ndk_wostream_d1>);
    reg("__ZTv0_n24_NSt3__113basic_istreamIwNS_11char_traitsIwEEED0Ev", &stream_d0_from_ios<&ndk_wistream_d1>);
    reg("__ZTv0_n24_NSt3__113basic_ostreamIwNS_11char_traitsIwEEED0Ev", &stream_d0_from_ios<&ndk_wostream_d1>);
}

}  // namespace machlator::darwin
