#pragma once
// Object layouts of Apple's libc++ (arm64, namespace std::__1) and the helpers the bridge is written with. Shared by
// libcxx_bridge.cpp (char, threads, exceptions, file system) and libcxx_wide.cpp (wchar_t, facets).

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

// The host C library's mbstate_t as it appears in a mangled name: Bionic names the struct itself, glibc names it
// through the typedef of an anonymous struct, __mbstate_t.
#ifdef __ANDROID__
#define MLR_MBSTATE "9mbstate_t"
#else
#define MLR_MBSTATE "11__mbstate_t"
#endif

namespace machlator::loader {
class SymbolResolver;
}

namespace machlator::darwin {

// The game's operator new / delete: a buffer the bridge allocates is freed by the game, and the other way round.
void* guest_alloc(size_t sz);
void guest_free(void* p);

// Exact Apple ARM64 std::__1::basic_string<char> layout (_LIBCPP_ABI_ALTERNATE_STRING_LAYOUT, 24 bytes)
struct alignas(8) DarwinString {
    static constexpr size_t kShortCap = 22;
    static constexpr uint64_t kLongFlag64 = 1ULL << 63;
    static constexpr uint8_t kLongFlagByte = 0x80u;

    union {
        struct {
            char data[23];
            uint8_t size;
        } s;
        struct {
            char* data;
            size_t size;
            size_t cap;  // MSB = 1 when long
        } l;
    };

    bool is_long() const { return (s.size & kLongFlagByte) != 0; }
    size_t size() const { return is_long() ? l.size : static_cast<size_t>(s.size); }
    // libc++ keeps the allocated element count in the long form's cap field, so the usable capacity is one less
    // (the terminator). Up to 0.1.132 this returned the count itself: a string the game had allocated and a bridge
    // call then filled to exactly that many characters got its terminator written one byte past the allocation.
    size_t capacity() const { return is_long() ? (l.cap & ~kLongFlag64) - 1 : kShortCap; }
    const char* data() const { return is_long() ? l.data : s.data; }
    char* mutable_data() { return is_long() ? l.data : s.data; }

    void set_short_size(size_t n) { s.size = static_cast<uint8_t>(n); }

    void init_empty() {
        std::memset(this, 0, sizeof(*this));
    }

    void assign_bytes(const char* src, size_t n) {
        if (n <= capacity()) {
            char* dst = mutable_data();
            if (n > 0 && src) std::memmove(dst, src, n);
            dst[n] = '\0';
            if (is_long()) l.size = n;
            else set_short_size(n);
            return;
        }
        size_t new_cap = std::max(n, capacity() * 2);
        new_cap = (new_cap + 15) & ~size_t{15};
        char* buf = static_cast<char*>(guest_alloc(new_cap + 1));
        if (n > 0 && src) std::memcpy(buf, src, n);
        buf[n] = '\0';
        if (is_long() && l.data) guest_free(l.data);
        l.data = buf;
        l.size = n;
        l.cap = (new_cap + 1) | kLongFlag64;
    }

    void reserve(size_t req) {
        if (req <= capacity()) return;
        size_t new_cap = std::max(req, capacity() * 2);
        new_cap = (new_cap + 15) & ~size_t{15};
        char* buf = static_cast<char*>(guest_alloc(new_cap + 1));
        size_t cur_sz = size();
        if (cur_sz > 0) std::memcpy(buf, data(), cur_sz);
        buf[cur_sz] = '\0';
        if (is_long() && l.data) guest_free(l.data);
        l.data = buf;
        l.size = cur_sz;
        l.cap = (new_cap + 1) | kLongFlag64;
    }

    void destroy() {
        if (is_long() && l.data) {
            guest_free(l.data);
            l.data = nullptr;
        }
    }
};
static_assert(sizeof(DarwinString) == 24);


// std::fpos<mbstate_t>: Darwin's mbstate_t is 128 bytes (Android's is 8), so it is returned through x8 and passed by
// reference, where the NDK's 16-byte fpos travels in registers.
struct DarwinFpos {
    uint8_t st[128];
    int64_t off;
};
static_assert(sizeof(DarwinFpos) == 136, "Darwin fpos<__mbstate_t> must be 136 bytes");

// Apple's arm64 C++ ABI (clang's AppleARM64 ABI, an ARM C++ ABI variant) makes constructors and non-deleting
// destructors (C1 / C2 / D1 / D2) return `this` in x0, and Mach-O callers use it: libGalaxy's inlined
// basic_filebuf<char>::basic_filebuf() stores its vtable through the x0 that basic_streambuf<char>'s C2 returns
// (libGalaxy+0xeac24..0xeac34). The NDK's functions follow the generic AArch64 C++ ABI and return nothing, so x0
// held garbage (SIGSEGV addr=0x10 in log 20261125_101111, GOG services on). Every constructor / destructor the
// bridge registers goes through this wrapper, which calls the native function and hands `this` back.
template <auto F>
struct ThisReturning;
template <typename R, typename Self, typename... A, R (*F)(Self, A...)>
struct ThisReturning<F> {
    static void* call(Self self, A... args) {
        F(self, args...);
        return (void*)self;  // NOLINT: Self is the object pointer, possibly const-qualified
    }
};
template <typename R, R (*F)()>
struct ThisReturning<F> {  // declared without parameters (the object pointer still arrives in x0)
    static void* call(void* self) {
        reinterpret_cast<void (*)(void*)>(F)(self);
        return self;
    }
};

// A stream buffer class of the runtime's own (the address its objects' vptr holds), whose seekoff / seekpos follow the
// NDK's calling convention. Every other buffer is taken for a class of the game.
void add_host_streambuf_vtable(const void* vptr);

// The wide half (libcxx_wide.cpp): std::wstring, the wchar_t streams, locales, and the facets as the game's headers
// expect them. Called by register_libcxx_symbols.
void register_libcxx_wide_symbols(loader::SymbolResolver& resolver);

}  // namespace machlator::darwin
