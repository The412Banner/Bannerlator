// libarchive's tar.bz2 writer, the part macOS games use (darwin_libarchive.hpp). Written from the formats: POSIX
// ustar / pax (IEEE Std 1003.1, "pax Interchange Format") and bzip2 1.0's stream (block of BWT + MTF + zero-run
// coding + Huffman tables, its CRC); no code of libarchive or bzip2 is used.

#include "darwin_libarchive.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <queue>
#include <string>
#include <utility>

namespace machlator::darwin {
namespace {

// --- bzip2 ------------------------------------------------------------------------------------------------------------

// bzip2's CRC: CRC-32 (polynomial 0x04c11db7) shifted MSB first, init and final inversion.
const uint32_t* crc_table() {
    static uint32_t table[256];
    static const bool init = [] {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i << 24;
            for (int k = 0; k < 8; ++k) c = (c & 0x80000000u) ? (c << 1) ^ 0x04c11db7u : (c << 1);
            table[i] = c;
        }
        return true;
    }();
    (void)init;
    return table;
}

struct BitWriter {
    std::vector<uint8_t>& out;
    uint64_t buf = 0;
    int bits = 0;
    void put(uint32_t value, int n) {  // n <= 32, MSB first
        buf = (buf << n) | (value & (n == 32 ? 0xffffffffu : ((1u << n) - 1)));
        bits += n;
        while (bits >= 8) {
            out.push_back(static_cast<uint8_t>(buf >> (bits - 8)));
            bits -= 8;
        }
        buf &= (bits ? ((1ull << bits) - 1) : 0);
    }
    void flush() {
        if (bits > 0) out.push_back(static_cast<uint8_t>(buf << (8 - bits)));
        buf = 0;
        bits = 0;
    }
};

// Sorted cyclic rotations of `s` (suffix array of the rotations) by prefix doubling; equal rotations (a periodic
// block) stay in index order, which any bzip2 decoder undoes to the same text.
std::vector<uint32_t> sort_rotations(const std::vector<uint8_t>& s) {
    const size_t n = s.size();
    std::vector<uint32_t> sa(n), rank(n);
    for (size_t i = 0; i < n; ++i) {
        sa[i] = static_cast<uint32_t>(i);
        rank[i] = s[i];
    }
    std::vector<std::pair<uint64_t, uint32_t>> keys(n);
    std::vector<uint32_t> next(n);
    for (size_t k = 1; k < n; k <<= 1) {
        for (size_t i = 0; i < n; ++i) {
            keys[i] = {(static_cast<uint64_t>(rank[i]) << 32) | rank[(i + k) % n], static_cast<uint32_t>(i)};
        }
        std::sort(keys.begin(), keys.end());
        next[keys[0].second] = 0;
        for (size_t j = 1; j < n; ++j) {
            next[keys[j].second] = next[keys[j - 1].second] + (keys[j].first != keys[j - 1].first ? 1 : 0);
        }
        rank.swap(next);
        for (size_t j = 0; j < n; ++j) sa[j] = keys[j].second;
        if (rank[sa[n - 1]] == n - 1) break;  // all rotations told apart
    }
    return sa;
}

// Huffman code lengths of `freq`, none longer than `max_len` (frequencies halved until they fit, as bzip2 does).
std::vector<uint8_t> code_lengths(const std::vector<uint32_t>& freq, int max_len) {
    const size_t alpha = freq.size();
    std::vector<uint64_t> w(alpha);
    for (size_t i = 0; i < alpha; ++i) w[i] = freq[i] ? freq[i] : 1;
    std::vector<uint8_t> len(alpha);
    for (;;) {
        std::vector<int> parent(alpha * 2, -1);
        using Node = std::pair<uint64_t, int>;
        std::priority_queue<Node, std::vector<Node>, std::greater<Node>> pq;
        for (size_t i = 0; i < alpha; ++i) pq.push({w[i], static_cast<int>(i)});
        int next = static_cast<int>(alpha);
        while (pq.size() > 1) {
            Node a = pq.top();
            pq.pop();
            Node b = pq.top();
            pq.pop();
            parent[a.second] = next;
            parent[b.second] = next;
            pq.push({a.first + b.first, next++});
        }
        int longest = 0;
        for (size_t i = 0; i < alpha; ++i) {
            int d = 0;
            for (int p = static_cast<int>(i); parent[p] >= 0; p = parent[p]) ++d;
            len[i] = static_cast<uint8_t>(d ? d : 1);
            longest = std::max(longest, d);
        }
        if (longest <= max_len) return len;
        for (auto& x : w) x = 1 + x / 2;
    }
}

void write_block(BitWriter& bw, const std::vector<uint8_t>& block, uint32_t block_crc) {
    const size_t n = block.size();
    const std::vector<uint32_t> sa = sort_rotations(block);
    uint32_t orig_ptr = 0;
    bool in_use[256] = {};
    for (uint8_t c : block) in_use[c] = true;
    uint8_t to_seq[256] = {};
    int n_in_use = 0;
    for (int c = 0; c < 256; ++c) {
        if (in_use[c]) to_seq[c] = static_cast<uint8_t>(n_in_use++);
    }
    // Move-to-front of the last column, zero runs as RUNA (0) / RUNB (1), other values v as v + 1, then EOB.
    std::vector<uint16_t> mtf;
    mtf.reserve(n + 1);
    uint8_t order[256];
    for (int i = 0; i < 256; ++i) order[i] = static_cast<uint8_t>(i);
    uint32_t zrun = 0;
    auto flush_run = [&] {
        if (!zrun) return;
        uint32_t z = zrun - 1;
        for (;;) {
            mtf.push_back((z & 1) ? 1 : 0);
            if (z < 2) break;
            z = (z - 2) / 2;
        }
        zrun = 0;
    };
    for (size_t i = 0; i < n; ++i) {
        if (sa[i] == 0) orig_ptr = static_cast<uint32_t>(i);
        const uint8_t sym = to_seq[block[(sa[i] + n - 1) % n]];
        if (order[0] == sym) {
            ++zrun;
            continue;
        }
        flush_run();
        int j = 1;
        while (order[j] != sym) ++j;
        std::memmove(order + 1, order, static_cast<size_t>(j));
        order[0] = sym;
        mtf.push_back(static_cast<uint16_t>(j + 1));
    }
    flush_run();
    const int alpha = n_in_use + 2;
    mtf.push_back(static_cast<uint16_t>(n_in_use + 1));  // EOB

    std::vector<uint32_t> freq(static_cast<size_t>(alpha), 0);
    for (uint16_t s : mtf) ++freq[s];
    const std::vector<uint8_t> len = code_lengths(freq, 17);
    std::vector<uint32_t> code(static_cast<size_t>(alpha), 0);
    {
        const int min_len = *std::min_element(len.begin(), len.end());
        const int max_len = *std::max_element(len.begin(), len.end());
        uint32_t v = 0;
        for (int l = min_len; l <= max_len; ++l) {
            for (int i = 0; i < alpha; ++i) {
                if (len[static_cast<size_t>(i)] == l) code[static_cast<size_t>(i)] = v++;
            }
            v <<= 1;
        }
    }

    bw.put(0x314159, 24);
    bw.put(0x265359, 24);
    bw.put(block_crc, 32);
    bw.put(0, 1);  // not randomised
    bw.put(orig_ptr, 24);
    uint32_t used16 = 0;
    for (int i = 0; i < 16; ++i) {
        for (int j = 0; j < 16; ++j) {
            if (in_use[i * 16 + j]) used16 |= 1u << (15 - i);
        }
    }
    bw.put(used16, 16);
    for (int i = 0; i < 16; ++i) {
        if (!(used16 & (1u << (15 - i)))) continue;
        uint32_t bits = 0;
        for (int j = 0; j < 16; ++j) {
            if (in_use[i * 16 + j]) bits |= 1u << (15 - j);
        }
        bw.put(bits, 16);
    }
    // Two coding tables (the format's minimum), both the same; every group of 50 symbols uses table 0.
    constexpr int kGroups = 2;
    const uint32_t n_selectors = static_cast<uint32_t>((mtf.size() + 49) / 50);
    bw.put(kGroups, 3);
    bw.put(n_selectors, 15);
    for (uint32_t i = 0; i < n_selectors; ++i) bw.put(0, 1);  // selector 0, move-to-front coded
    for (int t = 0; t < kGroups; ++t) {
        int cur = len[0];
        bw.put(static_cast<uint32_t>(cur), 5);
        for (int i = 0; i < alpha; ++i) {
            while (cur < len[static_cast<size_t>(i)]) { bw.put(2, 2); ++cur; }
            while (cur > len[static_cast<size_t>(i)]) { bw.put(3, 2); --cur; }
            bw.put(0, 1);
        }
    }
    for (uint16_t s : mtf) bw.put(code[s], len[s]);
}

}  // namespace

std::vector<uint8_t> bzip2_compress(const uint8_t* data, size_t size) {
    std::vector<uint8_t> out;
    BitWriter bw{out};
    bw.put('B', 8);
    bw.put('Z', 8);
    bw.put('h', 8);
    bw.put('9', 8);
    const uint32_t* table = crc_table();
    constexpr size_t kBlockMax = 900000 - 19;  // run-length coded bytes per block at level 9
    std::vector<uint8_t> block;
    block.reserve(kBlockMax);
    uint32_t crc = 0xffffffffu, combined = 0;
    auto flush_block = [&] {
        if (block.empty()) return;
        const uint32_t bc = ~crc;
        combined = ((combined << 1) | (combined >> 31)) ^ bc;
        write_block(bw, block, bc);
        block.clear();
        crc = 0xffffffffu;
    };
    size_t i = 0;
    while (i < size) {
        const uint8_t c = data[i];
        size_t run = 1;
        while (i + run < size && data[i + run] == c && run < 255) ++run;
        if (block.size() + (run < 4 ? run : 5) > kBlockMax) flush_block();
        for (size_t r = 0; r < run; ++r) crc = (crc << 8) ^ table[(crc >> 24) ^ c];
        if (run < 4) {
            block.insert(block.end(), run, c);
        } else {
            block.insert(block.end(), 4, c);
            block.push_back(static_cast<uint8_t>(run - 4));
        }
        i += run;
    }
    flush_block();
    bw.put(0x177245, 24);
    bw.put(0x385090, 24);
    bw.put(combined, 32);
    bw.flush();
    return out;
}

}  // namespace machlator::darwin

// --- libarchive write API --------------------------------------------------------------------------------------------
namespace {

constexpr int kOk = 0, kFatal = -30, kFailed = -25;

struct Entry {
    std::string path;
    int64_t size = 0;
    unsigned type = 0100000;  // AE_IFREG
    unsigned perm = 0644;
};

struct Archive {
    bool bzip2 = false;
    bool format_set = false;
    bool opened = false, closed = false;
    std::vector<uint8_t> tar;
    int64_t entry_left = 0;  // bytes of the current entry not written yet
    // Output: a memory buffer or the caller's callbacks.
    uint8_t* mem = nullptr;
    size_t mem_size = 0;
    size_t* mem_used = nullptr;
    void* client = nullptr;
    int (*open_cb)(void*, void*) = nullptr;
    long (*write_cb)(void*, void*, const void*, size_t) = nullptr;
    int (*close_cb)(void*, void*) = nullptr;
    std::string error;
};

int fail(Archive* a, int code, const char* what) {
    a->error = what;
    return code;
}

// An octal field of `width` bytes (digits + NUL); false when the value does not fit.
bool put_octal(char* field, size_t width, uint64_t v) {
    char tmp[32];
    std::snprintf(tmp, sizeof(tmp), "%0*llo", static_cast<int>(width - 1), static_cast<unsigned long long>(v));
    if (std::strlen(tmp) > width - 1) return false;
    std::memcpy(field, tmp, width - 1);
    field[width - 1] = '\0';
    return true;
}

void append_header(Archive* a, const std::string& name, const std::string& prefix, char typeflag, unsigned mode,
                   uint64_t size, bool size_fits) {
    char h[512] = {};
    std::memcpy(h, name.data(), std::min<size_t>(name.size(), 100));
    put_octal(h + 100, 8, mode & 07777);
    put_octal(h + 108, 8, 0);
    put_octal(h + 116, 8, 0);
    if (!size_fits || !put_octal(h + 124, 12, size)) put_octal(h + 124, 12, 0);
    put_octal(h + 136, 12, 0);  // mtime: the entries carry none
    std::memset(h + 148, ' ', 8);
    h[156] = typeflag;
    std::memcpy(h + 257, "ustar", 6);
    std::memcpy(h + 263, "00", 2);
    put_octal(h + 329, 8, 0);
    put_octal(h + 337, 8, 0);
    std::memcpy(h + 345, prefix.data(), std::min<size_t>(prefix.size(), 155));
    unsigned sum = 0;
    for (unsigned char c : h) sum += c;
    std::snprintf(h + 148, 8, "%06o", sum);
    h[155] = ' ';
    a->tar.insert(a->tar.end(), h, h + 512);
}

void pad_entry(Archive* a) {
    if (a->entry_left > 0) a->tar.insert(a->tar.end(), static_cast<size_t>(a->entry_left), 0);  // promised but unwritten
    a->entry_left = 0;
    if (const size_t r = a->tar.size() % 512) a->tar.insert(a->tar.end(), 512 - r, 0);
}

// "len key=value\n", where len counts the whole record.
std::string pax_record(const std::string& key, const std::string& value) {
    const size_t body = key.size() + value.size() + 3;  // ' ', '=', '\n'
    size_t len = body + 1;
    while (std::to_string(len).size() + body != len) len = std::to_string(len).size() + body;
    return std::to_string(len) + " " + key + "=" + value + "\n";
}

int emit(Archive* a, const uint8_t* data, size_t n) {
    if (a->mem) {
        const size_t used = a->mem_used ? *a->mem_used : 0;
        if (n > a->mem_size - std::min(used, a->mem_size)) return fail(a, kFatal, "Buffer exhausted");
        std::memcpy(a->mem + used, data, n);
        if (a->mem_used) *a->mem_used = used + n;
        return kOk;
    }
    if (!a->write_cb) return fail(a, kFatal, "No write callback");
    while (n > 0) {
        const long w = a->write_cb(a, a->client, data, n);
        if (w <= 0) return fail(a, kFatal, "Write callback failed");
        data += w;
        n -= static_cast<size_t>(w);
    }
    return kOk;
}

}  // namespace

extern "C" {

void* mlr_archive_write_new() { return new Archive(); }

int mlr_archive_write_set_format_pax_restricted(void* p) {
    if (!p) return kFatal;
    static_cast<Archive*>(p)->format_set = true;
    return kOk;
}

int mlr_archive_write_add_filter_bzip2(void* p) {
    if (!p) return kFatal;
    static_cast<Archive*>(p)->bzip2 = true;
    return kOk;
}

int mlr_archive_write_open_memory(void* p, void* buf, size_t size, size_t* used) {
    auto* a = static_cast<Archive*>(p);
    if (!a) return kFatal;
    if (!buf) return fail(a, kFatal, "No buffer");
    a->mem = static_cast<uint8_t*>(buf);
    a->mem_size = size;
    a->mem_used = used;
    if (used) *used = 0;
    a->opened = true;
    return kOk;
}

int mlr_archive_write_open(void* p, void* client, int (*open_cb)(void*, void*),
                           long (*write_cb)(void*, void*, const void*, size_t), int (*close_cb)(void*, void*)) {
    auto* a = static_cast<Archive*>(p);
    if (!a) return kFatal;
    a->client = client;
    a->open_cb = open_cb;
    a->write_cb = write_cb;
    a->close_cb = close_cb;
    if (open_cb && open_cb(a, client) != kOk) return fail(a, kFatal, "Open callback failed");
    a->opened = true;
    return kOk;
}

int mlr_archive_write_header(void* p, void* ep) {
    auto* a = static_cast<Archive*>(p);
    auto* e = static_cast<Entry*>(ep);
    if (!a || !e) return kFatal;
    if (!a->opened || a->closed) return fail(a, kFatal, "Archive is not open");
    if (e->path.empty()) return fail(a, kFailed, "Can't record entry in tar file without pathname");
    pad_entry(a);
    char typeflag = '0';
    switch (e->type & 0170000) {
        case 0040000: typeflag = '5'; break;  // AE_IFDIR
        case 0100000: typeflag = '0'; break;  // AE_IFREG
        default: return fail(a, kFailed, "tar format cannot archive this file type");
    }
    std::string path = e->path;
    if (typeflag == '5' && path.back() != '/') path += '/';
    const uint64_t size = typeflag == '5' ? 0 : static_cast<uint64_t>(std::max<int64_t>(e->size, 0));
    // ustar: name (100) or prefix (155) / name (100); otherwise the pax "path" record carries it.
    std::string name, prefix;
    bool need_path = false;
    if (path.size() <= 100) {
        name = path;
    } else {
        size_t split = std::string::npos;
        for (size_t s = path.find('/'); s != std::string::npos && s <= 155; s = path.find('/', s + 1)) {
            if (s > 0 && path.size() - s - 1 <= 100 && path.size() - s - 1 > 0) {
                split = s;
                break;
            }
        }
        if (split != std::string::npos) {
            prefix = path.substr(0, split);
            name = path.substr(split + 1);
        } else {
            need_path = true;
            name = path.substr(path.size() - 100);
        }
    }
    const bool size_fits = size < (1ull << 33);  // 11 octal digits
    if (need_path || !size_fits) {
        std::string records;
        if (need_path) records += pax_record("path", path);
        if (!size_fits) records += pax_record("size", std::to_string(size));
        const size_t slash = path.find_last_of('/', path.size() - 2);
        std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
        std::string pax_name = "PaxHeader/" + base;
        if (pax_name.size() > 100) pax_name.resize(100);
        append_header(a, pax_name, "", 'x', 0644, records.size(), true);
        a->tar.insert(a->tar.end(), records.begin(), records.end());
        pad_entry(a);
    }
    append_header(a, name, prefix, typeflag, e->perm, size, size_fits);
    a->entry_left = static_cast<int64_t>(size);
    return kOk;
}

long mlr_archive_write_data(void* p, const void* buf, size_t size) {
    auto* a = static_cast<Archive*>(p);
    if (!a) return kFatal;
    if (!a->opened || a->closed) return fail(a, kFatal, "Archive is not open");
    const size_t n = std::min<size_t>(size, static_cast<size_t>(std::max<int64_t>(a->entry_left, 0)));
    const auto* b = static_cast<const uint8_t*>(buf);
    if (n && b) a->tar.insert(a->tar.end(), b, b + n);
    a->entry_left -= static_cast<int64_t>(n);
    return static_cast<long>(n);  // libarchive writes no more than the header's size
}

int mlr_archive_write_close(void* p) {
    auto* a = static_cast<Archive*>(p);
    if (!a) return kFatal;
    if (a->closed || !a->opened) return kOk;
    a->closed = true;
    pad_entry(a);
    a->tar.insert(a->tar.end(), 1024, 0);  // end of archive: two zero blocks
    if (const size_t r = a->tar.size() % 10240) a->tar.insert(a->tar.end(), 10240 - r, 0);  // 20-block records
    int rc;
    if (a->bzip2) {
        const std::vector<uint8_t> z = machlator::darwin::bzip2_compress(a->tar.data(), a->tar.size());
        rc = emit(a, z.data(), z.size());
    } else {
        rc = emit(a, a->tar.data(), a->tar.size());
    }
    std::vector<uint8_t>().swap(a->tar);
    if (a->close_cb && a->close_cb(a, a->client) != kOk && rc == kOk) rc = fail(a, kFatal, "Close callback failed");
    return rc;
}

int mlr_archive_write_free(void* p) {
    auto* a = static_cast<Archive*>(p);
    if (!a) return kOk;
    const int rc = mlr_archive_write_close(a);
    delete a;
    return rc;
}

const char* mlr_archive_error_string(void* p) {
    auto* a = static_cast<Archive*>(p);
    return (a && !a->error.empty()) ? a->error.c_str() : nullptr;
}

void* mlr_archive_entry_new() { return new Entry(); }
void mlr_archive_entry_free(void* e) { delete static_cast<Entry*>(e); }
void* mlr_archive_entry_clear(void* e) {
    if (e) *static_cast<Entry*>(e) = Entry();
    return e;
}
void mlr_archive_entry_set_pathname(void* e, const char* path) {
    if (e) static_cast<Entry*>(e)->path = path ? path : "";
}
void mlr_archive_entry_set_size(void* e, int64_t size) {
    if (e) static_cast<Entry*>(e)->size = size;
}
void mlr_archive_entry_set_filetype(void* e, unsigned type) {
    if (e) static_cast<Entry*>(e)->type = type;
}
void mlr_archive_entry_set_perm(void* e, unsigned perm) {
    if (e) static_cast<Entry*>(e)->perm = perm & 07777;
}

}  // extern "C"
