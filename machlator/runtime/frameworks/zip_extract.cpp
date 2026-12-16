#include "zip_extract.hpp"

#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace machlator::frameworks::zip {
namespace {

struct FileCloser {
    void operator()(std::FILE* f) const { std::fclose(f); }
};
using File = std::unique_ptr<std::FILE, FileCloser>;

// Android's libz.so, as for a game's own zlib calls (darwin_crt.cpp): nothing here links it.
struct Zlib {
    int (*inflate_init2)(z_streamp, int, const char*, int) = nullptr;
    int (*inflate)(z_streamp, int) = nullptr;
    int (*inflate_end)(z_streamp) = nullptr;
    uLong (*crc32)(uLong, const Bytef*, uInt) = nullptr;
    int (*deflate_init2)(z_streamp, int, int, int, int, int, const char*, int) = nullptr;
    int (*deflate)(z_streamp, int) = nullptr;
    int (*deflate_end)(z_streamp) = nullptr;
    bool ok() const { return inflate_init2 && inflate && inflate_end && crc32; }
    bool packs() const { return deflate_init2 && deflate && deflate_end; }
};
const Zlib& zlib() {
    static const Zlib z = [] {
        Zlib r;
#ifdef MLR_ZLIB_LINKED
        r = {&::inflateInit2_, &::inflate, &::inflateEnd, &::crc32, &::deflateInit2_, &::deflate, &::deflateEnd};
#else
        if (void* lib = ::dlopen("libz.so", RTLD_NOW)) {
            r.inflate_init2 = reinterpret_cast<decltype(r.inflate_init2)>(::dlsym(lib, "inflateInit2_"));
            r.inflate = reinterpret_cast<decltype(r.inflate)>(::dlsym(lib, "inflate"));
            r.inflate_end = reinterpret_cast<decltype(r.inflate_end)>(::dlsym(lib, "inflateEnd"));
            r.crc32 = reinterpret_cast<decltype(r.crc32)>(::dlsym(lib, "crc32"));
            r.deflate_init2 = reinterpret_cast<decltype(r.deflate_init2)>(::dlsym(lib, "deflateInit2_"));
            r.deflate = reinterpret_cast<decltype(r.deflate)>(::dlsym(lib, "deflate"));
            r.deflate_end = reinterpret_cast<decltype(r.deflate_end)>(::dlsym(lib, "deflateEnd"));
        }
#endif
        return r;
    }();
    return z;
}

uint16_t le16(const uint8_t* p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p)) | uint64_t(le32(p + 4)) << 32; }

bool read_at(std::FILE* f, uint64_t offset, void* to, size_t n) {
    return ::fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0 && std::fread(to, 1, n, f) == n;
}

struct Entry {
    std::string name;
    uint16_t method = 0, flags = 0;
    uint32_t crc = 0, mode = 0;
    uint64_t packed = 0, size = 0, header = 0;
    bool is_dir() const { return !name.empty() && name.back() == '/'; }
    bool is_link() const { return (mode & 0170000) == 0120000; }
};

// The central directory, the only complete list of an archive's contents.
bool read_entries(std::FILE* f, std::vector<Entry>* out, std::string* error) {
    if (::fseeko(f, 0, SEEK_END) != 0) return *error = "cannot read the archive", false;
    const auto size = static_cast<uint64_t>(::ftello(f));
    const size_t tail = static_cast<size_t>(std::min<uint64_t>(size, 65557));  // the record and the longest comment
    std::vector<uint8_t> b(tail);
    if (tail < 22 || !read_at(f, size - tail, b.data(), tail)) return *error = "not a zip archive", false;
    size_t at = tail - 22;
    while (le32(&b[at]) != 0x06054b50u) {
        if (at-- == 0) return *error = "not a zip archive", false;
    }
    const uint64_t end_record = size - tail + at;
    uint64_t count = le16(&b[at + 10]), length = le32(&b[at + 12]), start = le32(&b[at + 16]);
    if (count == 0xffff || length == 0xffffffffu || start == 0xffffffffu) {
        uint8_t loc[20], rec[56];
        if (end_record < 20 || !read_at(f, end_record - 20, loc, 20) || le32(loc) != 0x07064b50u ||
            !read_at(f, le64(loc + 8), rec, 56) || le32(rec) != 0x06064b50u) {
            return *error = "damaged zip64 archive", false;
        }
        count = le64(rec + 32);
        length = le64(rec + 40);
        start = le64(rec + 48);
    }
    if (start > size || length > size - start || length > (1u << 30)) return *error = "damaged list of files", false;
    std::vector<uint8_t> dir(static_cast<size_t>(length));
    if (length && !read_at(f, start, dir.data(), dir.size())) return *error = "cannot read the list of files", false;
    size_t p = 0;
    for (uint64_t i = 0; i < count; ++i) {
        if (dir.size() - p < 46 || le32(&dir[p]) != 0x02014b50u) return *error = "damaged list of files", false;
        const uint8_t* h = &dir[p];
        const size_t name = le16(h + 28), extra = le16(h + 30), comment = le16(h + 32);
        if (dir.size() - p - 46 < name + extra + comment) return *error = "damaged list of files", false;
        Entry e;
        e.flags = le16(h + 8);
        e.method = le16(h + 10);
        e.crc = le32(h + 16);
        e.packed = le32(h + 20);
        e.size = le32(h + 24);
        e.header = le32(h + 42);
        if (h[5] == 3 || h[5] == 19) e.mode = le32(h + 38) >> 16;  // made on Unix / macOS: the file mode
        e.name.assign(reinterpret_cast<const char*>(h + 46), name);
        for (const uint8_t *x = h + 46 + name, *end = x + extra; end - x >= 4;) {
            const size_t n = le16(x + 2);
            if (static_cast<size_t>(end - x - 4) < n) break;
            if (le16(x) == 1) {  // zip64: only the fields that did not fit, in this order
                const uint8_t* v = x + 4;
                size_t left = n;
                for (uint64_t* field : {&e.size, &e.packed, &e.header}) {
                    if (*field != 0xffffffffu || left < 8) continue;
                    *field = le64(v);
                    v += 8;
                    left -= 8;
                }
            }
            x += 4 + n;
        }
        out->push_back(std::move(e));
        p += 46 + name + extra + comment;
    }
    return true;
}

bool make_folders(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0 && !make_folders(path.substr(0, slash))) return false;
    return ::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
}

// The contents of an entry, handed on piece by piece; its size and CRC are checked.
template <typename Sink>
bool unpack(std::FILE* f, const Entry& e, std::string* error, const std::atomic<bool>* stop, Sink&& sink) {
    const Zlib& z = zlib();
    uint8_t h[30];
    if (!read_at(f, e.header, h, 30) || le32(h) != 0x04034b50u) return *error = "damaged entry", false;
    if (e.flags & 1) return *error = "the archive is encrypted", false;
    if (e.method != 0 && e.method != 8) return *error = "compression method " + std::to_string(e.method) + " is not known", false;
    if (::fseeko(f, static_cast<off_t>(e.header + 30 + le16(h + 26) + le16(h + 28)), SEEK_SET) != 0) return *error = "damaged entry", false;
    std::vector<uint8_t> in(256 * 1024), out(e.method == 8 ? 512 * 1024 : 0);
    z_stream s{};
    if (e.method == 8 && z.inflate_init2(&s, -15, ZLIB_VERSION, static_cast<int>(sizeof(s))) != Z_OK) return *error = "no memory", false;
    uLong crc = z.crc32(0, nullptr, 0);
    uint64_t left = e.packed, made = 0;
    bool ok = true, ended = e.method == 0;
    const auto give = [&](const uint8_t* p, size_t n) {
        crc = z.crc32(crc, p, static_cast<uInt>(n));
        made += n;
        if (made > e.size) return *error = "an entry is larger than it says", false;
        return sink(p, n);
    };
    while (ok && left > 0 && !(e.method == 8 && ended)) {
        if (stop && stop->load(std::memory_order_relaxed)) return *error = "stopped", e.method == 8 ? (z.inflate_end(&s), false) : false;
        const size_t n = static_cast<size_t>(std::min<uint64_t>(left, in.size()));
        if (std::fread(in.data(), 1, n, f) != n) {
            *error = "the archive is cut short";
            ok = false;
            break;
        }
        left -= n;
        if (e.method == 0) {
            ok = give(in.data(), n);
            continue;
        }
        s.next_in = in.data();
        s.avail_in = static_cast<uInt>(n);
        do {
            s.next_out = out.data();
            s.avail_out = static_cast<uInt>(out.size());
            const int r = z.inflate(&s, Z_NO_FLUSH);
            if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) {
                *error = "damaged data";
                ok = false;
                break;
            }
            ok = give(out.data(), out.size() - s.avail_out);
            ended = r == Z_STREAM_END;
        } while (ok && !ended && (s.avail_in > 0 || s.avail_out == 0));
    }
    if (e.method == 8) {
        // Nothing packed at all still has an end mark to it; an empty file is stored, not deflated.
        z.inflate_end(&s);
    }
    if (ok && (!ended || made != e.size || static_cast<uint32_t>(crc) != e.crc)) *error = "damaged data (checksum)", ok = false;
    return ok;
}

bool copy_file(const std::string& from, const std::string& to, mode_t mode) {
    File in(std::fopen(from.c_str(), "rb")), out(std::fopen(to.c_str(), "wb"));
    if (!in || !out) return false;
    std::vector<uint8_t> buf(256 * 1024);
    size_t n = 0;
    while ((n = std::fread(buf.data(), 1, buf.size(), in.get())) > 0) {
        if (std::fwrite(buf.data(), 1, n, out.get()) != n) return false;
    }
    const bool ok = std::ferror(in.get()) == 0 && std::fflush(out.get()) == 0;
    ::chmod(to.c_str(), mode & 0777);
    return ok;
}
bool copy_tree(const std::string& from, const std::string& to, int depth = 0) {
    struct stat st{};
    if (depth > 64 || ::stat(from.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode)) return copy_file(from, to, st.st_mode);
    if (!make_folders(to)) return false;
    DIR* d = ::opendir(from.c_str());
    if (!d) return false;
    bool ok = true;
    while (const dirent* e = ::readdir(d)) {
        const std::string n = e->d_name;
        if (n != "." && n != "..") ok = copy_tree(from + "/" + n, to + "/" + n, depth + 1) && ok;
    }
    ::closedir(d);
    return ok;
}

}  // namespace

std::string safe_name(const std::string& name) {
    std::string out;
    if (name.empty() || name[0] == '/' || name.find('\0') != std::string::npos) return {};
    for (size_t at = 0; at <= name.size();) {
        const size_t end = std::min(name.find('/', at), name.size());
        const std::string part = name.substr(at, end - at);
        if (part == "..") return {};
        if (!part.empty() && part != ".") out += (out.empty() ? "" : "/") + part;
        at = end + 1;
    }
    return out;
}
bool safe_link(const std::string& at, const std::string& target) {
    if (target.empty() || target[0] == '/' || target.find('\0') != std::string::npos) return false;
    int depth = static_cast<int>(std::count(at.begin(), at.end(), '/'));
    for (size_t p = 0; p <= target.size();) {
        const size_t end = std::min(target.find('/', p), target.size());
        const std::string part = target.substr(p, end - p);
        if (part == "..") {
            if (--depth < 0) return false;
        } else if (!part.empty() && part != ".") {
            ++depth;
        }
        p = end + 1;
    }
    return true;
}

Result extract(const std::string& archive, const std::string& dir, const std::function<void(uint64_t, uint64_t)>& progress,
               const std::atomic<bool>* stop) {
    Result r;
    if (!zlib().ok()) return r.error = "no zlib on this device", r;
    File f(std::fopen(archive.c_str(), "rb"));
    if (!f) return r.error = "cannot open " + archive + ": " + std::strerror(errno), r;
    std::vector<Entry> entries;
    if (!read_entries(f.get(), &entries, &r.error)) return r;
    if (!make_folders(dir)) return r.error = "cannot create " + dir, r;
    uint64_t total = 0;
    for (const Entry& e : entries) total += e.size;
    std::vector<std::pair<std::string, std::string>> links;  // place, target: made last, nothing is written through one
    for (const Entry& e : entries) {
        const std::string name = safe_name(e.name);
        if (name.empty()) {
            if (e.name == "./" || e.name == ".") continue;
            return r.error = "an entry that leaves the folder: " + e.name, r;
        }
        // What an archive made on a Mac keeps beside its files: their resource forks, which nothing here can hold.
        if (name.compare(0, 9, "__MACOSX/") == 0 || name == "__MACOSX") continue;
        const std::string to = dir + "/" + name;
        if (e.is_dir()) {
            if (!make_folders(to)) return r.error = "cannot create " + to, r;
            continue;
        }
        if (const size_t slash = to.rfind('/'); !make_folders(to.substr(0, slash))) return r.error = "cannot create the folder of " + to, r;
        std::string why;
        if (e.is_link()) {
            std::string target;
            if (e.size > 4096 || !unpack(f.get(), e, &why, stop, [&](const uint8_t* p, size_t n) {
                    target.append(reinterpret_cast<const char*>(p), n);
                    return true;
                })) {
                return r.error = name + ": " + (why.empty() ? "a link that is too long" : why), r;
            }
            if (!safe_link(name, target)) return r.error = "a link that leaves the folder: " + name + " -> " + target, r;
            links.emplace_back(name, target);
            continue;
        }
        ::unlink(to.c_str());  // a link left here by an earlier run is not followed
        File out(std::fopen(to.c_str(), "wb"));
        if (!out) return r.error = "cannot write " + to + ": " + std::strerror(errno), r;
        const bool ok = unpack(f.get(), e, &why, stop, [&](const uint8_t* p, size_t n) {
            if (std::fwrite(p, 1, n, out.get()) != n) return why = std::string("cannot write: ") + std::strerror(errno), false;
            r.bytes += n;
            if (progress) progress(r.bytes, total);
            return true;
        });
        if (!ok) return r.error = name + ": " + why, r;
        if (std::fflush(out.get()) != 0) return r.error = "cannot write " + to + ": " + std::strerror(errno), r;
        if (e.mode & 0777) ::chmod(to.c_str(), (e.mode & 0777) | 0600);
        ++r.files;
    }
    // A copy in a link's place needs what it points at, which may be another link: as many rounds as that takes.
    while (!links.empty()) {
        std::vector<std::pair<std::string, std::string>> later;
        for (const auto& [name, target] : links) {
            const std::string to = dir + "/" + name;
            ::unlink(to.c_str());
            if (::symlink(target.c_str(), to.c_str()) == 0) continue;
            const size_t slash = name.rfind('/');
            const std::string from = dir + "/" + (slash == std::string::npos ? std::string() : name.substr(0, slash + 1)) + target;
            if (!copy_tree(from, to)) later.emplace_back(name, target);
        }
        if (later.size() == links.size()) return r.error = "cannot make the link " + dir + "/" + later[0].first, r;
        links = std::move(later);
    }
    r.ok = true;
    return r;
}

bool deflate_raw(const uint8_t* data, size_t n, std::vector<uint8_t>* out) {
    const Zlib& z = zlib();
    out->clear();
    z_stream s{};
    if (!z.packs() || z.deflate_init2(&s, Z_DEFAULT_COMPRESSION, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY, ZLIB_VERSION,
                                      static_cast<int>(sizeof(s))) != Z_OK) {
        return false;
    }
    s.next_in = const_cast<Bytef*>(data);
    s.avail_in = static_cast<uInt>(n);
    std::vector<uint8_t> buf(1 << 16);
    int rc = Z_OK;
    while (rc == Z_OK) {
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        rc = z.deflate(&s, Z_FINISH);
        out->insert(out->end(), buf.data(), buf.data() + (buf.size() - s.avail_out));
    }
    z.deflate_end(&s);
    return rc == Z_STREAM_END;
}

bool inflate_raw(const uint8_t* data, size_t n, std::vector<uint8_t>* out) {
    const Zlib& z = zlib();
    out->clear();
    z_stream s{};
    if (!z.ok() || z.inflate_init2(&s, -15, ZLIB_VERSION, static_cast<int>(sizeof(s))) != Z_OK) return false;
    s.next_in = const_cast<Bytef*>(data);
    s.avail_in = static_cast<uInt>(n);
    std::vector<uint8_t> buf(1 << 16);
    int rc = Z_OK;
    while (rc == Z_OK) {
        s.next_out = buf.data();
        s.avail_out = static_cast<uInt>(buf.size());
        rc = z.inflate(&s, Z_NO_FLUSH);
        out->insert(out->end(), buf.data(), buf.data() + (buf.size() - s.avail_out));
        if (rc == Z_OK && s.avail_in == 0 && s.avail_out != 0) break;  // cut short
    }
    z.inflate_end(&s);
    return rc == Z_STREAM_END;
}

}  // namespace machlator::frameworks::zip
