#include "net_cache.hpp"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/falloc.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

#include "../core/logger.hpp"

namespace machlator::vfs {
namespace {

constexpr const char* kTag = "MLR_NET";
constexpr uint32_t kMaxTreeEntries = 300000;
constexpr size_t kMaxHandlesPerConn = 48;
constexpr const char kIndexMagic[8] = {'M', 'L', 'R', 'N', 'C', '0', '0', '1'};
constexpr uint32_t kGivenBack = UINT32_MAX;  // stamp of a block this run gave back (counts refetches)

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

int64_t now_us() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000000 + ts.tv_nsec / 1000;
}

timespec ts_of(int64_t ns) {
    timespec t{};
    if (ns < 0) ns = 0;
    t.tv_sec = static_cast<time_t>(ns / 1000000000);
    t.tv_nsec = static_cast<long>(ns % 1000000000);
    return t;
}

bool mkdirs(const std::string& path) {
    if (path.empty()) return false;
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdirs(path.substr(0, slash));
    return ::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
}

void remove_all(const std::string& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        if (DIR* d = ::opendir(path.c_str())) {
            std::vector<std::string> names;
            while (dirent* e = ::readdir(d)) {
                if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) names.emplace_back(e->d_name);
            }
            ::closedir(d);
            for (const auto& n : names) remove_all(path + "/" + n);
        }
        ::rmdir(path.c_str());
    } else {
        ::unlink(path.c_str());
    }
}

// A relative path from the PC: '/'-separated, no empty, "." or ".." component, not absolute.
bool valid_rel(const std::string& rel) {
    if (rel.empty() || rel.size() > 4000 || rel[0] == '/') return false;
    size_t i = 0;
    while (i <= rel.size()) {
        size_t j = rel.find('/', i);
        if (j == std::string::npos) j = rel.size();
        const std::string c = rel.substr(i, j - i);
        if (c.empty() || c == "." || c == ".." || c.find('\0') != std::string::npos) return false;
        i = j + 1;
    }
    return true;
}

// A link's target must stay inside the mirror: relative, and never above its top folder.
bool valid_link_target(const std::string& rel, const std::string& target) {
    if (target.empty() || target[0] == '/') return false;
    int depth = static_cast<int>(std::count(rel.begin(), rel.end(), '/'));  // folders above the link
    size_t i = 0;
    while (i <= target.size()) {
        size_t j = target.find('/', i);
        if (j == std::string::npos) j = target.size();
        const std::string c = target.substr(i, j - i);
        if (c == "..") {
            if (--depth < 0) return false;
        } else if (!c.empty() && c != ".") {
            ++depth;
        }
        i = j + 1;
    }
    return true;
}

bool write_all_fd(int fd, const void* p, size_t n, int64_t off) {
    const auto* c = static_cast<const uint8_t*>(p);
    size_t done = 0;
    while (done < n) {
        const ssize_t w = off >= 0 ? ::pwrite(fd, c + done, n - done, off + static_cast<int64_t>(done))
                                   : ::write(fd, c + done, n - done);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return false;
        done += static_cast<size_t>(w);
    }
    return true;
}

}  // namespace

uint64_t net_cache_limit_for(uint64_t want, uint64_t used, uint64_t avail) {
    if (want == 0) want = std::clamp((used + avail) / 2, kNetCacheAutoMin, kNetCacheAutoMax);
    const uint64_t room = used + (avail > kNetCacheReserve ? avail - kNetCacheReserve : 0);
    return std::max(std::min(want, room), kNetCacheMin);
}

NetCache::NetCache(NetCacheConfig cfg) : cfg_(std::move(cfg)) {
    dir_ = cfg_.game_dir + "/netcache";
    tree_ = dir_ + "/tree";
    if (cfg_.connections < 1) cfg_.connections = 1;
    if (cfg_.prefetch_connections < 1) cfg_.prefetch_connections = 1;
    cfg_.pipeline = std::clamp(cfg_.pipeline, 1, 32);
    demand_pool_.max = cfg_.connections;
    pf_pool_.max = cfg_.prefetch_connections;
    limit_ = cfg_.limit ? std::max(cfg_.limit, kNetCacheMin) : kNetCacheAutoMin;
}

void NetCache::choose_limit() {
    struct statvfs sv {};
    const uint64_t used = used_.load();
    if (::statvfs(dir_.c_str(), &sv) != 0) {
        MLR_LOGW(kTag, "Cache: free space of %s unknown (%s); limit %.2f GB", dir_.c_str(), std::strerror(errno),
                 limit_.load() / 1e9);
        return;
    }
    const uint64_t avail = static_cast<uint64_t>(sv.f_bavail) * static_cast<uint64_t>(sv.f_frsize);
    const uint64_t lim = net_cache_limit_for(cfg_.limit, used, avail);
    limit_ = lim;
    char chosen[48];
    if (cfg_.limit) std::snprintf(chosen, sizeof(chosen), "set to %.1f GB", cfg_.limit / 1e9);
    else std::snprintf(chosen, sizeof(chosen), "automatic");
    MLR_LOGI(kTag, "Cache limit %.2f GB (%s; %.2f GB free on the phone, the cache holds %.2f GB; %.1f GB stay free)",
             lim / 1e9, chosen, avail / 1e9, used / 1e9, kNetCacheReserve / 1e9);
    if (cfg_.limit && lim < cfg_.limit) {
        MLR_LOGW(kTag, "Cache: the chosen %.1f GB do not fit the phone's free space; %.2f GB this run", cfg_.limit / 1e9,
                 lim / 1e9);
    }
}

NetCache::~NetCache() {
    {
        std::lock_guard lk(pf_mu_);
        stop_ = true;
    }
    pf_cv_.notify_all();
    for (auto& t : pf_threads_) t.join();
    if (!files_.empty()) save_index();
    for (auto& [rel, f] : files_) {
        if (f->cache_fd >= 0) ::close(f->cache_fd);
    }
}

std::string NetCache::remote_rel(const std::string& rel) const {
    return cfg_.remote_base.empty() ? rel : cfg_.remote_base + "/" + rel;
}

NetCache::File* NetCache::find(const std::string& rel) const {
    auto it = files_.find(rel);
    return it == files_.end() ? nullptr : it->second.get();
}

void NetCache::for_each_file(const std::function<void(File&)>& fn) {
    for (auto& [rel, f] : files_) fn(*f);
}

bool NetCache::open(std::string& err) {
    mkdirs(tree_);
    NetConn conn;
    if (!conn.connect(cfg_.host, 5000, err)) return false;
    std::vector<std::string> roots;
    if (conn.roots(roots) != 0) {
        err = "unreachable: the PC dropped the connection";
        return false;
    }
    uint32_t root = UINT32_MAX;
    for (uint32_t i = 0; i < roots.size(); ++i) {
        if (roots[i] == cfg_.root_name) root = i;
    }
    if (root == UINT32_MAX) {
        err = "no_root: the PC no longer offers the folder '" + cfg_.root_name + "'";
        return false;
    }
    const int64_t t0 = now_ms();
    if (!sync_tree(conn, root, err)) return false;
    load_index();
    save_index();
    if (cfg_.evict) choose_limit();
    MLR_LOGI(kTag, "Mirror of '%s' / '%s' on %s ready in %lld ms: %zu files, %.2f GB; cache %.2f of %.2f GB",
             cfg_.root_name.c_str(), cfg_.remote_base.c_str(), conn.server_name().c_str(),
             static_cast<long long>(now_ms() - t0), files_.size(), total_bytes_ / 1e9, used_.load() / 1e9,
             limit_.load() / 1e9);
    return true;
}

bool NetCache::sync_tree(NetConn& conn, uint32_t root, std::string& err) {
    std::vector<NetTreeItem> items;
    bool truncated = false;
    const int st = conn.tree(root, cfg_.remote_base, kMaxTreeEntries, items, truncated);
    if (st != 0) {
        err = st == kTransportError ? "unreachable: the PC dropped the connection"
                                    : "remote: the PC cannot list the game folder (errno " + std::to_string(st) + ")";
        return false;
    }
    if (truncated) {
        MLR_LOGW(kTag, "The game folder has more than %u entries: the mirror holds only the first ones", kMaxTreeEntries);
    }
    std::unordered_set<std::string> wanted;
    std::vector<std::string> links;
    size_t skipped = 0, created = 0, reset = 0;
    for (const NetTreeItem& it : items) {
        if (!valid_rel(it.rel)) {
            ++skipped;
            continue;
        }
        bool under_link = false;
        for (const auto& l : links) under_link = under_link || it.rel.compare(0, l.size() + 1, l + "/") == 0;
        if (under_link) {
            ++skipped;
            continue;
        }
        const std::string path = tree_ + "/" + it.rel;
        struct stat ls {};
        const bool exists = ::lstat(path.c_str(), &ls) == 0;
        if (it.e.type == kTypeDir) {
            if (exists && !S_ISDIR(ls.st_mode)) remove_all(path);
            if (!exists || !S_ISDIR(ls.st_mode)) mkdirs(path);
        } else if (it.e.type == kTypeFile) {
            if (exists && !S_ISREG(ls.st_mode)) remove_all(path);
            const bool same = exists && S_ISREG(ls.st_mode) && static_cast<uint64_t>(ls.st_size) == it.e.size &&
                              static_cast<int64_t>(ls.st_mtim.tv_sec) * 1000000000 + ls.st_mtim.tv_nsec == it.e.mtime_ns;
            if (!same) {
                const size_t slash = path.rfind('/');
                mkdirs(path.substr(0, slash));
                const int fd = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
                if (fd < 0) {
                    MLR_LOGW(kTag, "Mirror: cannot create '%s' (%s)", path.c_str(), std::strerror(errno));
                    continue;
                }
                // Changed on the PC (or new): no old block may survive.
                if (::ftruncate(fd, 0) != 0 || ::ftruncate(fd, static_cast<off_t>(it.e.size)) != 0) {
                    MLR_LOGW(kTag, "Mirror: cannot size '%s' to %llu bytes (%s)", path.c_str(),
                             static_cast<unsigned long long>(it.e.size), std::strerror(errno));
                }
                const timespec times[2] = {ts_of(it.e.mtime_ns), ts_of(it.e.mtime_ns)};
                ::futimens(fd, times);
                ::close(fd);
                ++(exists ? reset : created);
                reset_.push_back(it.rel);
            }
            auto f = std::make_unique<File>();
            f->rel = it.rel;
            f->size = it.e.size;
            f->mtime_ns = it.e.mtime_ns;
            f->nblocks = static_cast<uint32_t>((it.e.size + kBlock - 1) / kBlock);
            f->state.reset(new std::atomic<uint8_t>[f->nblocks ? f->nblocks : 1]);
            f->stamp.reset(new std::atomic<uint32_t>[f->nblocks ? f->nblocks : 1]);
            for (uint32_t b = 0; b < f->nblocks; ++b) {
                f->state[b].store(0, std::memory_order_relaxed);
                f->stamp[b].store(0, std::memory_order_relaxed);
            }
            total_bytes_ += it.e.size;
            files_[it.rel] = std::move(f);
        } else if (it.e.type == kTypeLink) {
            if (!valid_link_target(it.rel, it.target)) {
                MLR_LOGW(kTag, "Mirror: link '%s' -> '%s' leaves the game folder: left out", it.rel.c_str(),
                         it.target.c_str());
                ++skipped;
                continue;
            }
            links.push_back(it.rel);
            char cur[4096];
            const ssize_t n = exists && S_ISLNK(ls.st_mode) ? ::readlink(path.c_str(), cur, sizeof(cur) - 1) : -1;
            if (n < 0 || std::string(cur, static_cast<size_t>(n)) != it.target) {
                if (exists) remove_all(path);
                const size_t slash = path.rfind('/');
                mkdirs(path.substr(0, slash));
                if (::symlink(it.target.c_str(), path.c_str()) != 0) {
                    MLR_LOGW(kTag, "Mirror: cannot create link '%s' (%s)", path.c_str(), std::strerror(errno));
                }
            }
        } else {
            ++skipped;
            continue;
        }
        wanted.insert(it.rel);
    }
    // Entries the PC no longer has.
    size_t removed = 0;
    std::function<void(const std::string&, const std::string&)> prune = [&](const std::string& dir,
                                                                             const std::string& prefix) {
        DIR* d = ::opendir(dir.c_str());
        if (!d) return;
        std::vector<std::pair<std::string, bool>> entries;
        while (dirent* e = ::readdir(d)) {
            if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
            entries.emplace_back(e->d_name, e->d_type == DT_DIR);
        }
        ::closedir(d);
        for (const auto& [name, is_dir] : entries) {
            const std::string rel = prefix + name;
            const std::string full = dir + "/" + name;
            if (!wanted.count(rel)) {
                remove_all(full);
                ++removed;
            } else if (is_dir) {
                prune(full, rel + "/");
            }
        }
    };
    prune(tree_, "");
    MLR_LOGI(kTag, "Mirror synced: %zu entries from the PC, %zu files new, %zu changed, %zu removed, %zu left out",
             items.size(), created, reset, removed, skipped);
    return true;
}

void NetCache::load_index() {
    std::vector<uint8_t> buf;
    if (FILE* fp = std::fopen((dir_ + "/index.bin").c_str(), "rb")) {
        uint8_t tmp[65536];
        size_t n;
        while ((n = std::fread(tmp, 1, sizeof(tmp), fp)) > 0) buf.insert(buf.end(), tmp, tmp + n);
        std::fclose(fp);
    }
    size_t at = 0;
    auto take = [&](void* out, size_t n) {
        if (at + n > buf.size()) return false;
        std::memcpy(out, buf.data() + at, n);
        at += n;
        return true;
    };
    std::unordered_set<const File*> known;
    const std::unordered_set<std::string> reset_set(reset_.begin(), reset_.end());
    size_t stale_reset = 0;
    char magic[8];
    uint32_t count = 0;
    size_t restored = 0;
    if (take(magic, 8) && std::memcmp(magic, kIndexMagic, 8) == 0 && take(&count, 4)) {
        for (uint32_t i = 0; i < count; ++i) {
            uint16_t len = 0;
            if (!take(&len, 2) || at + len > buf.size()) break;
            std::string rel(reinterpret_cast<const char*>(buf.data() + at), len);
            at += len;
            uint64_t size = 0;
            int64_t mtime = 0;
            uint32_t nb = 0;
            if (!take(&size, 8) || !take(&mtime, 8) || !take(&nb, 4)) break;
            const size_t bytes = (static_cast<size_t>(nb) + 7) / 8;
            if (at + bytes > buf.size()) break;
            const uint8_t* bits = buf.data() + at;
            at += bytes;
            File* f = find(rel);
            if (!f || f->size != size || f->mtime_ns != mtime || f->nblocks != nb) continue;
            known.insert(f);
            // Emptied by this run's sync: whatever the index says, the file holds none of its blocks now.
            if (reset_set.count(rel)) {
                ++stale_reset;
                continue;
            }
            for (uint32_t b = 0; b < nb; ++b) {
                if (bits[b / 8] & (1u << (b % 8))) {
                    f->state[b].store(2, std::memory_order_relaxed);
                    used_ += std::min<uint64_t>(kBlock, f->size - static_cast<uint64_t>(b) * kBlock);
                    ++restored;
                }
            }
        }
    }
    // Blocks given back after that index was written.
    size_t journal = 0;
    if (FILE* fp = std::fopen((dir_ + "/evicted.log").c_str(), "r")) {
        char line[4200];
        while (std::fgets(line, sizeof(line), fp)) {
            char* tab = std::strrchr(line, '\t');
            if (!tab) continue;
            *tab = '\0';
            File* f = find(line);
            const unsigned long b = std::strtoul(tab + 1, nullptr, 10);
            if (f && b < f->nblocks && f->state[b].load() == 2) {
                f->state[b].store(0);
                used_ -= std::min<uint64_t>(kBlock, f->size - static_cast<uint64_t>(b) * kBlock);
                ++journal;
            }
        }
        std::fclose(fp);
    }
    // The index against the files themselves: a block it lists must be written data, not a hole. Caches of 0.1.93 to
    // 0.2.16 could list blocks of a file the sync had emptied (giving blocks back moved the file's time, so the next
    // sync took it for changed on the PC and emptied it, and the index then restored its old blocks): the game read
    // zeros there. Seen with Cyberpunk 2077: the archives' headers read as zeros, the game left those archives out and
    // stopped on "Failed to load cooked physics material library resource". A block in a hole is absent and is
    // fetched again.
    size_t holes = 0, files_holed = 0;
    for (auto& [rel, f] : files_) {
        if (!known.count(f.get()) || f->size == 0) continue;
        bool any = false;
        for (uint32_t b = 0; b < f->nblocks && !any; ++b) any = f->state[b].load(std::memory_order_relaxed) == 2;
        if (!any) continue;
        const int fd = ::open((tree_ + "/" + rel).c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) continue;
        const size_t before = holes;
        // The file's data extents (SEEK_DATA / SEEK_HOLE), touching ones merged.
        std::vector<std::pair<uint64_t, uint64_t>> extents;
        bool walk_ok = true;
        for (uint64_t pos = 0; pos < f->size;) {
            const off_t data = ::lseek(fd, static_cast<off_t>(pos), SEEK_DATA);
            if (data < 0) {
                walk_ok = errno == ENXIO;  // ENXIO: no data past pos; anything else: the file system cannot tell
                break;
            }
            const off_t hole = ::lseek(fd, data, SEEK_HOLE);
            if (hole < 0) {
                walk_ok = false;
                break;
            }
            const uint64_t s = static_cast<uint64_t>(data);
            const uint64_t e = std::min<uint64_t>(static_cast<uint64_t>(hole), f->size);
            if (e <= s) break;
            if (!extents.empty() && extents.back().second >= s) extents.back().second = std::max(extents.back().second, e);
            else extents.emplace_back(s, e);
            pos = e;
        }
        ::close(fd);
        if (!walk_ok) continue;  // cannot check: the index stands
        size_t x = 0;
        for (uint32_t b = 0; b < f->nblocks; ++b) {
            if (f->state[b].load(std::memory_order_relaxed) != 2) continue;
            const uint64_t off = static_cast<uint64_t>(b) * kBlock;
            const uint64_t end = std::min<uint64_t>(off + kBlock, f->size);
            while (x < extents.size() && extents[x].second <= off) ++x;
            if (x < extents.size() && extents[x].first <= off && end <= extents[x].second) continue;  // written data
            f->state[b].store(0, std::memory_order_relaxed);
            used_ -= end - off;
            ++holes;
        }
        if (holes > before) ++files_holed;
    }
    if (holes > 0 || stale_reset > 0) {
        MLR_LOGW(kTag, "Cache index: %zu block(s) of %zu file(s) were listed but the files do not hold them (holes), "
                 "%zu file(s) emptied by this sync had blocks listed: all of them are fetched again", holes,
                 files_holed, stale_reset);
        restored -= std::min(restored, holes);
        dirty_ = true;
    }
    // Mirror files no index speaks for may still hold blocks of an earlier run: their space is given back.
    size_t reclaimed = 0;
    for (auto& [rel, f] : files_) {
        if (known.count(f.get())) continue;
        const std::string path = tree_ + "/" + rel;
        struct stat st {};
        if (::stat(path.c_str(), &st) == 0 && st.st_blocks > 0 && f->size > 0) {
            if (::truncate(path.c_str(), 0) == 0 && ::truncate(path.c_str(), static_cast<off_t>(f->size)) == 0) {
                const timespec times[2] = {ts_of(f->mtime_ns), ts_of(f->mtime_ns)};
                ::utimensat(AT_FDCWD, path.c_str(), times, 0);
                ++reclaimed;
            }
        }
    }
    MLR_LOGI(kTag, "Cache index: %zu blocks present (%.2f GB), %zu given back after the last index, %zu files emptied",
             restored, used_.load() / 1e9, journal, reclaimed);
}

void NetCache::save_index() {
    std::lock_guard el(evict_mu_);  // no block is given back while the snapshot is taken and the journal emptied
    std::lock_guard il(index_mu_);
    std::vector<uint8_t> out(kIndexMagic, kIndexMagic + 8);
    auto put = [&out](const void* p, size_t n) {
        const auto* c = static_cast<const uint8_t*>(p);
        out.insert(out.end(), c, c + n);
    };
    const uint32_t count = static_cast<uint32_t>(files_.size());
    put(&count, 4);
    for (auto& [rel, f] : files_) {
        const uint16_t len = static_cast<uint16_t>(std::min<size_t>(rel.size(), 0xFFFF));
        put(&len, 2);
        put(rel.data(), len);
        put(&f->size, 8);
        put(&f->mtime_ns, 8);
        put(&f->nblocks, 4);
        std::vector<uint8_t> bits((f->nblocks + 7) / 8, 0);
        for (uint32_t b = 0; b < f->nblocks; ++b) {
            if (f->state[b].load(std::memory_order_acquire) == 2) bits[b / 8] |= static_cast<uint8_t>(1u << (b % 8));
        }
        put(bits.data(), bits.size());
    }
    const std::string tmp = dir_ + "/index.bin.tmp";
    const int fd = ::open(tmp.c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (fd < 0 || !write_all_fd(fd, out.data(), out.size(), -1) || ::fsync(fd) != 0) {
        MLR_LOGW(kTag, "Cache index: cannot write %s (%s)", tmp.c_str(), std::strerror(errno));
        if (fd >= 0) ::close(fd);
        return;
    }
    ::close(fd);
    if (::rename(tmp.c_str(), (dir_ + "/index.bin").c_str()) != 0) {
        MLR_LOGW(kTag, "Cache index: rename failed (%s)", std::strerror(errno));
        return;
    }
    const int j = ::open((dir_ + "/evicted.log").c_str(), O_CREAT | O_TRUNC | O_WRONLY | O_CLOEXEC, 0644);
    if (j >= 0) ::close(j);
    dirty_ = false;
}

int NetCache::cache_fd(File* f) {
    std::lock_guard lk(f->fd_mu);
    if (f->cache_fd < 0) f->cache_fd = ::open((tree_ + "/" + f->rel).c_str(), O_RDWR | O_CLOEXEC);
    return f->cache_fd;
}

// fresh: the caller's last connection broke. The idle ones were made over the same link (the phone changed its Wi-Fi, the
// PC slept) and are most likely dead too: until 0.3.8 each of the four attempts took another dead one and the read failed.
NetCache::Conn* NetCache::acquire(Pool& p, std::string* err, bool fresh) {
    std::unique_lock lk(p.mu);
    if (fresh) {
        p.count -= static_cast<decltype(p.count)>(p.idle.size());
        p.idle.clear();
        p.cv.notify_all();
    }
    for (;;) {
        if (!p.idle.empty()) {
            Conn* c = p.idle.back().release();
            p.idle.pop_back();
            return c;
        }
        if (p.count < p.max) {
            ++p.count;
            lk.unlock();
            auto c = std::make_unique<Conn>();
            std::string e;
            std::vector<std::string> roots;
            bool ok = c->c.connect(cfg_.host, 5000, e);
            if (ok) {
                ok = false;
                if (c->c.roots(roots) == 0) {
                    for (uint32_t i = 0; i < roots.size(); ++i) {
                        if (roots[i] == cfg_.root_name) {
                            c->root = i;
                            ok = true;
                        }
                    }
                    if (!ok) e = "no_root: '" + cfg_.root_name + "' is no longer offered";
                }
            }
            if (!ok) {
                lk.lock();
                --p.count;
                p.cv.notify_one();
                if (err) *err = e;
                return nullptr;
            }
            return c.release();
        }
        p.cv.wait(lk);
    }
}

void NetCache::release(Pool& p, Conn* c, bool broken) {
    std::lock_guard lk(p.mu);
    if (broken || !c->c.connected()) {
        delete c;
        --p.count;
    } else {
        p.idle.emplace_back(c);
    }
    p.cv.notify_one();
}

// The PC's handle of `f` on this connection: >= 0, -1 for a lost connection, -2 for a refusal (logged).
int NetCache::handle_for(Conn* c, File* f) {
    auto it = c->handles.find(f->rel);
    if (it != c->handles.end()) return static_cast<int>(it->second);
    uint32_t h = 0;
    uint64_t size = 0;
    int64_t mtime = 0;
    const int st = c->c.open(c->root, remote_rel(f->rel), h, size, mtime);
    if (st == kTransportError) return -1;
    if (st != 0) {
        MLR_LOGE(kTag, "The PC refused to open '%s' (errno %d)", f->rel.c_str(), st);
        return -2;
    }
    if (size != f->size || mtime != f->mtime_ns) {
        MLR_LOGE(kTag, "'%s' changed on the PC while the game runs (size %llu -> %llu): restart the game", f->rel.c_str(),
                 static_cast<unsigned long long>(f->size), static_cast<unsigned long long>(size));
        c->c.close_handle(h);
        return -2;
    }
    c->handles[f->rel] = h;
    c->order.push_back(f->rel);
    while (c->order.size() > kMaxHandlesPerConn) {
        auto old = c->handles.find(c->order.front());
        if (old != c->handles.end()) {
            c->c.close_handle(old->second);
            c->handles.erase(old);
        }
        c->order.pop_front();
    }
    return static_cast<int>(h);
}

bool NetCache::fetch_blocks(File* f, const std::vector<uint32_t>& blocks, bool prefetch) {
    std::vector<uint32_t> mine, others;
    for (const uint32_t b : blocks) {
        for (;;) {
            uint8_t s = f->state[b].load();
            if (s == 2) {
                f->stamp[b].store(clock_++, std::memory_order_relaxed);
                break;
            }
            if (s == 1) {
                others.push_back(b);
                break;
            }
            if (f->state[b].compare_exchange_strong(s, 1)) {
                mine.push_back(b);
                break;
            }
        }
    }
    bool ok = mine.empty() || fetch_claimed(f, std::move(mine), prefetch);
    if (prefetch) return ok;  // reading ahead never waits for another thread's fetch
    for (const uint32_t b : others) {
        while (f->state[b].load() == 1) {
            std::unique_lock lk(wait_mu_);
            wait_cv_.wait_for(lk, std::chrono::milliseconds(50), [&] { return f->state[b].load() != 1; });
        }
        // The other fetch failed: this read tries itself.
        if (f->state[b].load() != 2 && !fetch_blocks(f, {b}, false)) ok = false;
    }
    return ok;
}

bool NetCache::fetch_claimed(File* f, std::vector<uint32_t> left, bool prefetch) {
    auto len_of = [f](uint32_t b) {
        return static_cast<uint32_t>(std::min<uint64_t>(kBlock, f->size - static_cast<uint64_t>(b) * kBlock));
    };
    uint64_t total = 0;
    for (const uint32_t b : left) total += len_of(b);
    ensure_room(total, f);
    Pool& pool = prefetch ? pf_pool_ : demand_pool_;
    thread_local std::vector<uint8_t> body;
    std::string why;
    bool fatal = false, lost = false;
    static const int kBackoffMs[] = {250, 1000, 2000, 4000};
    for (int attempt = 0; attempt < 4 && !left.empty() && !fatal; ++attempt) {
        if (attempt > 0) std::this_thread::sleep_for(std::chrono::milliseconds(kBackoffMs[attempt - 1]));
        Conn* c = acquire(pool, &why, lost);
        lost = true;  // only a broken connection starts another attempt
        if (!c) continue;
        const int h = handle_for(c, f);
        if (h == -1) {
            release(pool, c, true);
            why = "connection lost";
            continue;
        }
        if (h < 0) {
            release(pool, c, false);
            why = "refused";
            fatal = true;
            break;
        }
        std::vector<NetConn::ReadRange> ranges;
        ranges.reserve(left.size());
        for (const uint32_t b : left) ranges.push_back({static_cast<uint64_t>(b) * kBlock, len_of(b)});
        std::vector<uint32_t> seqs;
        const int64_t t0 = now_us();
        {
            std::lock_guard lk(busy_mu_);
            if (inflight_++ == 0) busy_since_us_ = t0;
        }
        size_t done = 0;
        bool broken = false;
        if (!c->c.send_preads(static_cast<uint32_t>(h), ranges, seqs)) {
            broken = true;
            why = "connection lost";
        } else {
            for (size_t i = 0; i < left.size(); ++i) {
                const uint8_t* data = nullptr;
                uint32_t got = 0;
                const int st = c->c.recv_pread(seqs[i], ranges[i].len, body, data, got);
                if (i == 0 && st != kTransportError) first_us_ += static_cast<uint64_t>(now_us() - t0);
                if (st == kTransportError) {
                    broken = true;
                    why = "connection lost";
                    break;
                }
                if (st != 0 || got != ranges[i].len) {
                    why = st != 0 ? "read error " + std::to_string(st) : "short read (file changed on the PC?)";
                    fatal = true;
                    broken = i + 1 < left.size();  // later replies are still on their way: the connection goes
                    break;
                }
                const int fd = cache_fd(f);
                const int64_t off = static_cast<int64_t>(ranges[i].offset);
                bool wrote = fd >= 0 && write_all_fd(fd, data, got, off);
                if (!wrote && fd >= 0 && errno == ENOSPC && cfg_.evict) {  // fd < 0: no retry on a stale errno
                    // The phone's storage is full: the cache shrinks below what it holds now and tries once more.
                    const uint64_t u = used_.load();
                    const uint64_t lower = std::max<uint64_t>(kNetCacheMin, u > (512ull << 20) ? u - (512ull << 20) : 0);
                    if (lower < limit_.load()) limit_ = lower;
                    if (!nospace_logged_.exchange(true)) {
                        MLR_LOGW(kTag, "Cache: the phone's storage is full; the cache limit is lowered to %.2f GB for "
                                 "this run", limit_.load() / 1e9);
                    }
                    ensure_room(got, f);
                    wrote = write_all_fd(fd, data, got, off);
                }
                if (!wrote) {
                    why = std::string("cannot write the cache (") + std::strerror(errno) + ")";
                    fatal = true;
                    broken = i + 1 < left.size();
                    break;
                }
                // The fetch wrote into the mirror file: its time is the PC's again (the game may compare file times).
                const timespec times[2] = {ts_of(f->mtime_ns), ts_of(f->mtime_ns)};
                ::futimens(fd, times);
                const uint32_t b = left[i];
                used_ += got;
                bytes_fetched_ += got;
                (prefetch ? prefetched_ : misses_)++;
                if (f->stamp[b].load(std::memory_order_relaxed) == kGivenBack) ++refetched_;
                f->stamp[b].store(clock_++, std::memory_order_relaxed);
                f->state[b].store(2, std::memory_order_release);
                dirty_ = true;
                ++done;
                {
                    std::lock_guard lk(wait_mu_);
                }
                wait_cv_.notify_all();  // a reader waiting for this block goes on before the rest of the batch
            }
        }
        const int64_t t1 = now_us();
        {
            std::lock_guard lk(busy_mu_);
            if (--inflight_ == 0) busy_us_ += static_cast<uint64_t>(t1 - busy_since_us_);
        }
        batch_us_ += static_cast<uint64_t>(t1 - t0);
        ++batches_;
        release(pool, c, broken);
        left.erase(left.begin(), left.begin() + static_cast<std::ptrdiff_t>(done));
    }
    if (left.empty()) return true;
    for (const uint32_t b : left) f->state[b].store(0, std::memory_order_release);
    errors_ += left.size();
    MLR_LOGE(kTag, "%zu block(s) of '%s' from block %u (%llu bytes at %llu) not delivered: %s", left.size(),
             f->rel.c_str(), left[0], static_cast<unsigned long long>(len_of(left[0])),
             static_cast<unsigned long long>(left[0]) * kBlock, why.c_str());
    {
        std::lock_guard lk(wait_mu_);
    }
    wait_cv_.notify_all();
    return false;
}

// Least recently used first. Never given back: blocks of files the game has mapped or that must stay whole (pinned),
// blocks of the file being fetched, and blocks of files a reader or fetcher holds right now (f->rw). Every hit
// renews a block's stamp (ensure, read_guarded), so a block the game has just read is among the last to go.
void NetCache::ensure_room(uint64_t need, const File* fetching) {
    if (!cfg_.evict) return;
    const uint64_t limit = limit_.load();
    if (used_.load() + need <= limit) return;
    std::lock_guard el(evict_mu_);
    if (used_.load() + need <= limit) return;
    const uint64_t target = limit - limit / 10;
    const uint64_t want = used_.load() + need > target ? used_.load() + need - target : 0;
    struct Victim {
        uint32_t stamp;
        File* f;
        uint32_t b;
    };
    std::vector<Victim> cand;
    for (auto& [rel, f] : files_) {
        if (f.get() == fetching || f->pinned.load()) continue;
        for (uint32_t b = 0; b < f->nblocks; ++b) {
            if (f->state[b].load(std::memory_order_relaxed) == 2) cand.push_back({f->stamp[b].load(), f.get(), b});
        }
    }
    std::sort(cand.begin(), cand.end(), [](const Victim& a, const Victim& c) { return a.stamp < c.stamp; });
    std::vector<Victim> chosen;
    uint64_t freed = 0;
    for (const Victim& v : cand) {
        if (freed >= want) break;
        chosen.push_back(v);
        freed += std::min<uint64_t>(kBlock, v.f->size - static_cast<uint64_t>(v.b) * kBlock);
    }
    if (chosen.empty()) {
        if (!over_limit_logged_.exchange(true)) {
            MLR_LOGW(kTag, "Cache limit %.2f GB reached by files the game has mapped (they stay for this run): "
                     "%.2f GB used", limit / 1e9, used_.load() / 1e9);
        }
        return;
    }
    // Journal first: should the process die between freeing a block and the next index, the block is known absent.
    std::string journal;
    for (const Victim& v : chosen) journal += v.f->rel + "\t" + std::to_string(v.b) + "\n";
    const int jfd = ::open((dir_ + "/evicted.log").c_str(), O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC, 0644);
    if (jfd < 0 || !write_all_fd(jfd, journal.data(), journal.size(), -1) || ::fdatasync(jfd) != 0) {
        MLR_LOGW(kTag, "Cache: cannot write the eviction journal (%s); nothing given back", std::strerror(errno));
        if (jfd >= 0) ::close(jfd);
        return;
    }
    ::close(jfd);
    std::sort(chosen.begin(), chosen.end(), [](const Victim& a, const Victim& c) { return a.f < c.f; });
    uint64_t done = 0;
    size_t i = 0;
    while (i < chosen.size()) {
        File* f = chosen[i].f;
        size_t j = i;
        while (j < chosen.size() && chosen[j].f == f) ++j;
        std::unique_lock lk(f->rw, std::try_to_lock);  // a reader or fetcher of this file: not now
        if (lk.owns_lock() && !f->pinned.load()) {
            const int fd = cache_fd(f);
            for (size_t k = i; k < j; ++k) {
                const uint32_t b = chosen[k].b;
                uint8_t two = 2;
                if (!f->state[b].compare_exchange_strong(two, 0)) continue;
                // Mapped since the candidates were picked (before_mmap pins, then checks the blocks without the lock):
                // either it sees this block absent and fetches it again after this lock, or this sees the pin.
                if (f->pinned.load()) {
                    f->state[b].store(2);
                    continue;
                }
                const uint64_t off = static_cast<uint64_t>(b) * kBlock;
                const uint64_t len = std::min<uint64_t>(kBlock, f->size - off);
                if (fd >= 0 && ::fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(off),
                                           static_cast<off_t>(len)) != 0 &&
                    !punch_failed_logged_.exchange(true)) {
                    MLR_LOGW(kTag, "Cache: this storage cannot free parts of a file (%s): the cache may grow past "
                             "its limit", std::strerror(errno));
                }
                f->stamp[b].store(kGivenBack, std::memory_order_relaxed);
                used_ -= len;
                done += len;
            }
            // Freeing part of a file moves its modification time; the PC's goes back, or the next run's sync would
            // take the file for changed on the PC and empty it.
            if (fd >= 0) {
                const timespec times[2] = {ts_of(f->mtime_ns), ts_of(f->mtime_ns)};
                ::futimens(fd, times);
            }
        }
        i = j;
    }
    evicted_bytes_ += done;
    dirty_ = true;
    MLR_LOGI(kTag, "Cache: %.1f MB of least recently used blocks given back (%.2f of %.2f GB used)", done / 1e6,
             used_.load() / 1e9, limit / 1e9);
}

bool NetCache::complete(const File* f) const {
    for (uint32_t b = 0; b < f->nblocks; ++b) {
        if (f->state[b].load(std::memory_order_acquire) != 2) return false;
    }
    return true;
}

bool NetCache::ensure(File* f, uint64_t off, uint64_t len, bool pin) {
    if (pin) f->pinned = true;
    if (len == 0 || off >= f->size) return true;
    const uint64_t end = std::min(f->size, off + len);
    const uint32_t b0 = static_cast<uint32_t>(off / kBlock);
    const uint32_t b1 = static_cast<uint32_t>((end - 1) / kBlock);
    std::vector<uint32_t> missing;
    for (uint32_t b = b0; b <= b1; ++b) {
        if (f->state[b].load() == 2) {  // seq_cst: pairs with the pin check of ensure_room
            f->stamp[b].store(clock_++, std::memory_order_relaxed);
            ++hits_;
        } else {
            missing.push_back(b);
        }
    }
    if (missing.empty()) return true;
    const int64_t t0 = now_us();
    // Batches of up to `pipeline` blocks, spread over the connections; each batch travels pipelined on one.
    const size_t conns = static_cast<size_t>(cfg_.connections);
    const size_t per = std::clamp<size_t>((missing.size() + conns - 1) / conns, 1, static_cast<size_t>(cfg_.pipeline));
    std::vector<std::vector<uint32_t>> batches;
    for (size_t i = 0; i < missing.size(); i += per) {
        batches.emplace_back(missing.begin() + static_cast<std::ptrdiff_t>(i),
                             missing.begin() + static_cast<std::ptrdiff_t>(std::min(i + per, missing.size())));
    }
    // Each worker holds the file's shared lock: no block of it is given back until every fetch is done.
    std::atomic<size_t> next{0};
    std::atomic<bool> ok{true};
    auto work = [&] {
        std::shared_lock lk(f->rw);
        while (ok.load()) {
            const size_t i = next++;
            if (i >= batches.size()) break;
            if (!fetch_blocks(f, batches[i], false)) ok = false;
        }
    };
    const size_t workers = std::min(conns, batches.size());
    std::vector<std::thread> threads;
    for (size_t k = 1; k < workers; ++k) threads.emplace_back(work);
    work();
    for (auto& t : threads) t.join();
    const uint64_t us = static_cast<uint64_t>(now_us() - t0);
    wait_us_ += us;
    ++waits_;
    uint64_t prev = wait_max_us_.load();
    while (us > prev && !wait_max_us_.compare_exchange_weak(prev, us)) {
    }
    return ok.load();
}

ssize_t NetCache::read_guarded(File* f, int fd, void* buf, size_t n, int64_t off, bool positional) {
    for (;;) {
        {
            std::shared_lock lk(f->rw);
            bool all = true;
            if (n > 0 && off >= 0 && static_cast<uint64_t>(off) < f->size) {
                const uint64_t end = std::min<uint64_t>(f->size, static_cast<uint64_t>(off) + n);
                for (uint32_t b = static_cast<uint32_t>(off / kBlock); b <= (end - 1) / kBlock; ++b) {
                    if (f->state[b].load(std::memory_order_acquire) != 2) {
                        all = false;
                        break;
                    }
                    f->stamp[b].store(clock_++, std::memory_order_relaxed);
                }
            }
            if (all) {
                ++hits_;
                return positional ? ::pread(fd, buf, n, static_cast<off_t>(off)) : ::read(fd, buf, n);
            }
        }
        // Fetch outside the read lock (ensure takes it per worker), then read again under it.
        if (!ensure(f, static_cast<uint64_t>(off), n, false)) {
            errno = EIO;
            return -1;
        }
    }
}

void NetCache::prefetch(File* f, uint64_t off, uint64_t len) {
    if (len == 0 || off >= f->size) return;
    const uint64_t end = std::min(f->size, off + len);
    std::lock_guard lk(pf_mu_);
    for (uint32_t b = static_cast<uint32_t>(off / kBlock); b <= (end - 1) / kBlock; ++b) {
        if (pf_queue_.size() >= 256) break;
        if (f->state[b].load(std::memory_order_relaxed) != 0) continue;
        bool queued = false;
        for (const auto& q : pf_queue_) queued = queued || (q.first == f && q.second == b);
        if (!queued) pf_queue_.emplace_back(f, b);
    }
    pf_cv_.notify_all();
}

void NetCache::start_prefetcher() {
    if (!pf_threads_.empty()) return;
    for (int k = 0; k < cfg_.prefetch_connections; ++k) {
        pf_threads_.emplace_back([this, k] {
            int64_t last_save = now_ms();
            for (;;) {
                File* f = nullptr;
                std::vector<uint32_t> run;
                {
                    std::unique_lock lk(pf_mu_);
                    pf_cv_.wait_for(lk, std::chrono::seconds(5), [this] { return stop_ || !pf_queue_.empty(); });
                    if (stop_) return;
                    // The next blocks of one file in a row: one pipelined batch.
                    while (!pf_queue_.empty() && run.size() < static_cast<size_t>(cfg_.pipeline)) {
                        const auto [qf, qb] = pf_queue_.front();
                        if (f && (qf != f || qb != run.back() + 1)) break;
                        f = qf;
                        run.push_back(qb);
                        pf_queue_.pop_front();
                    }
                }
                if (f) {
                    std::shared_lock lk(f->rw);
                    fetch_blocks(f, run, true);
                }
                if (k == 0) {
                    if (dirty_.load() && now_ms() - last_save > 30000) {
                        save_index();
                        last_save = now_ms();
                    }
                    maybe_log_stats();
                }
            }
        });
    }
}

// Every 10 s while the PC is read: how much, how fast while something was on the wire, how long the game waited,
// what came back after eviction. "busy" near 100 % with several connections at work and still a low MB/s: the link
// (Wi-Fi) or the PC is the limit; "busy" low: the game asked for no more.
void NetCache::maybe_log_stats() {
    std::lock_guard lk(stats_mu_);
    const int64_t now = now_us();
    NetCacheStats s{};
    get_stats(s);
    uint64_t busy = 0;
    {
        std::lock_guard bl(busy_mu_);
        busy = busy_us_ + (inflight_ > 0 ? static_cast<uint64_t>(now - busy_since_us_) : 0);
    }
    const uint64_t refetched = refetched_.load(), evicted = evicted_bytes_.load(), wait_us = wait_us_.load(),
                   waits = waits_.load(), batch_us = batch_us_.load(), batches = batches_.load(),
                   first_us = first_us_.load();
    if (stats_at_us_ != 0 && now - stats_at_us_ < 10000000) return;
    if (stats_at_us_ != 0) {
        const double secs = (now - stats_at_us_) / 1e6;
        const uint64_t bytes = s.bytes_fetched - stats_prev_.bytes_fetched;
        const uint64_t dw = waits - prev_waits_;
        if (bytes > 0 || dw > 0) {
            const double busy_s = (busy - prev_busy_us_) / 1e6;
            const uint64_t db = batches - prev_batches_;
            MLR_LOGI(kTag, "Net %.1fs: %.1f MB from the PC (%.1f MB/s; something on the wire %.1f s = %.0f%% -> %.1f MB/s "
                     "while fetching; %.1f connections busy on average) | blocks: %llu for the game's reads, %llu read "
                     "ahead, %llu again after being given back | the game's reads waited %llu times, %.2f s in all, max "
                     "%.0f ms | first block of a batch after %.0f ms on average | cache %.2f / %.2f GB, %.1f MB given back",
                     secs, bytes / 1e6, bytes / 1e6 / secs, busy_s, busy_s * 100.0 / secs,
                     busy_s > 0 ? bytes / 1e6 / busy_s : 0.0, (batch_us - prev_batch_us_) / 1e6 / secs,
                     static_cast<unsigned long long>(s.blocks_missed - stats_prev_.blocks_missed),
                     static_cast<unsigned long long>(s.blocks_prefetched - stats_prev_.blocks_prefetched),
                     static_cast<unsigned long long>(refetched - prev_refetched_),
                     static_cast<unsigned long long>(dw), (wait_us - prev_wait_us_) / 1e6,
                     wait_max_us_.load() / 1e3, db ? (first_us - prev_first_us_) / 1e3 / db : 0.0, s.used / 1e9,
                     s.limit / 1e9, (evicted - prev_evicted_) / 1e6);
        }
    }
    stats_at_us_ = now;
    stats_prev_ = s;
    prev_refetched_ = refetched;
    prev_evicted_ = evicted;
    prev_wait_us_ = wait_us;
    prev_waits_ = waits;
    prev_batch_us_ = batch_us;
    prev_batches_ = batches;
    prev_first_us_ = first_us;
    prev_busy_us_ = busy;
    wait_max_us_ = 0;
}

void NetCache::get_stats(NetCacheStats& s) const {
    s.bytes_fetched = bytes_fetched_.load();
    s.blocks_hit = hits_.load();
    s.blocks_missed = misses_.load();
    s.blocks_prefetched = prefetched_.load();
    s.used = used_.load();
    s.limit = limit_.load();
    s.errors = errors_.load();
}

}  // namespace machlator::vfs
