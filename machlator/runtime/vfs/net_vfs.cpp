#include "net_vfs.hpp"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <unordered_map>

#include "../core/logger.hpp"

namespace machlator::vfs {
namespace {

constexpr const char* kTag = "MLR_NET";
constexpr uint64_t kSmallFile = 4ull << 20;  // opened files up to this size are fetched whole at once

int64_t now_ms() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

bool mkdirs(const std::string& path) {
    if (path.empty()) return false;
    struct stat st {};
    if (::stat(path.c_str(), &st) == 0) return S_ISDIR(st.st_mode);
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdirs(path.substr(0, slash));
    return ::mkdir(path.c_str(), 0755) == 0 || errno == EEXIST;
}

void mkdir_parent(const std::string& path) {
    const size_t slash = path.rfind('/');
    if (slash != std::string::npos && slash > 0) mkdirs(path.substr(0, slash));
}

bool starts_with_dir(const std::string& p, const std::string& dir) {
    return p.size() > dir.size() && p.compare(0, dir.size(), dir) == 0 && p[dir.size()] == '/';
}

// Absolute and without "." / ".." components (lexically: the mirror's own links are left to the kernel).
std::string absolute_normal(const std::string& p) {
    std::string in = p;
    if (in.empty() || in[0] != '/') {
        char cwd[PATH_MAX];
        if (!::getcwd(cwd, sizeof(cwd))) return p;
        in = std::string(cwd) + "/" + in;
    } else if (in.find("/.") == std::string::npos && in.find("//") == std::string::npos &&
               (in.size() == 1 || in.back() != '/')) {
        return in;  // the common case: nothing to normalise
    }
    std::vector<std::string> parts;
    size_t i = 0;
    while (i <= in.size()) {
        size_t j = in.find('/', i);
        if (j == std::string::npos) j = in.size();
        const std::string c = in.substr(i, j - i);
        if (c == "..") {
            if (!parts.empty()) parts.pop_back();
        } else if (!c.empty() && c != ".") {
            parts.push_back(c);
        }
        i = j + 1;
    }
    std::string out;
    for (const auto& c : parts) out += "/" + c;
    return out.empty() ? "/" : out;
}

struct FdInfo {
    NetCache::File* file = nullptr;
    dev_t dev = 0;
    ino_t ino = 0;
    std::atomic<int64_t> next{-1};
    std::atomic<uint32_t> run{0};
};

struct Mount {
    std::unique_ptr<NetCache> cache;
    std::string tree;
    std::string overlay;
    // The same folders as the kernel names them. On Android /data/user/0 is another name of /data/data: realpath(),
    // getcwd() and F_GETPATH give the second form while game_root has the first (0.1.86, CP2077 from a PC: every
    // file_of() missed, so no read was fetched and the game read zeros from the sparse mirror files).
    std::string tree_real;
    std::string overlay_real;
    std::string whiteout_file;

    // An absolute, normalised path with the kernel's name of the mirror or the overlay replaced by ours.
    std::string norm(const std::string& p) const {
        std::string abs = absolute_normal(p);
        auto swap = [&abs](const std::string& real, const std::string& ours) {
            if (real.empty() || real == ours) return false;
            if (abs == real) {
                abs = ours;
                return true;
            }
            if (starts_with_dir(abs, real)) {
                abs = ours + abs.substr(real.size());
                return true;
            }
            return false;
        };
        if (!swap(tree_real, tree)) swap(overlay_real, overlay);
        return abs;
    }

    std::mutex wo_mu;
    std::set<std::string> whiteouts;
    std::atomic<size_t> wo_count{0};

    std::shared_mutex fd_mu;
    std::mutex copy_mu;  // copy_up
    std::unordered_map<int, std::shared_ptr<FdInfo>> fds;

    // Relative path of an absolute path inside the mirror or the overlay; false otherwise. The folders themselves
    // give "".
    bool rel_of(const std::string& abs, std::string& rel) const {
        if (abs == tree || abs == overlay) {
            rel.clear();
            return true;
        }
        if (starts_with_dir(abs, tree)) {
            rel = abs.substr(tree.size() + 1);
            return true;
        }
        if (starts_with_dir(abs, overlay)) {
            rel = abs.substr(overlay.size() + 1);
            return true;
        }
        return false;
    }
    std::string skel(const std::string& rel) const { return rel.empty() ? tree : tree + "/" + rel; }
    std::string ov(const std::string& rel) const { return rel.empty() ? overlay : overlay + "/" + rel; }

    bool whited(const std::string& rel) {
        if (wo_count.load(std::memory_order_acquire) == 0 || rel.empty()) return false;
        std::lock_guard lk(wo_mu);
        if (whiteouts.count(rel)) return true;
        for (size_t s = rel.find('/'); s != std::string::npos; s = rel.find('/', s + 1)) {
            if (whiteouts.count(rel.substr(0, s))) return true;
        }
        return false;
    }

    void add_whiteout(const std::string& rel) {
        std::lock_guard lk(wo_mu);
        if (!whiteouts.insert(rel).second) return;
        wo_count = whiteouts.size();
        if (FILE* f = std::fopen(whiteout_file.c_str(), "a")) {
            std::fprintf(f, "%s\n", rel.c_str());
            std::fclose(f);
        }
        MLR_LOGI(kTag, "Overlay: '%s' deleted by the game (hidden; the PC's file is not touched)", rel.c_str());
    }

    void load_whiteouts() {
        std::lock_guard lk(wo_mu);
        if (FILE* f = std::fopen(whiteout_file.c_str(), "r")) {
            char line[4200];
            while (std::fgets(line, sizeof(line), f)) {
                size_t n = std::strlen(line);
                while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = '\0';
                if (n) whiteouts.insert(line);
            }
            std::fclose(f);
        }
        // A whiteout with an overlay copy at the same place: the copy is what the game sees; the line stays (it keeps
        // hiding the PC's file should the copy be deleted again).
        wo_count = whiteouts.size();
    }

    // The mirror file behind a path (links in the mirror followed); nullptr for anything else.
    NetCache::File* file_of(const std::string& abs) {
        char real[PATH_MAX];
        if (!::realpath(abs.c_str(), real)) return nullptr;
        const std::string r = norm(real);  // the kernel's name of the mirror -> ours
        if (!starts_with_dir(r, tree)) return nullptr;
        return cache->find(r.substr(tree.size() + 1));
    }

    std::shared_ptr<FdInfo> lookup(int fd) {
        std::shared_ptr<FdInfo> info;
        {
            std::shared_lock lk(fd_mu);
            auto it = fds.find(fd);
            if (it == fds.end()) return nullptr;
            info = it->second;
        }
        struct stat st {};
        if (::fstat(fd, &st) != 0 || st.st_dev != info->dev || st.st_ino != info->ino) {
            // The number now names another file (closed past this layer and reused).
            std::unique_lock lk(fd_mu);
            auto it = fds.find(fd);
            if (it != fds.end() && it->second == info) fds.erase(it);
            return nullptr;
        }
        return info;
    }

    // Copies the mirror file into the overlay before its first change; "" when it cannot.
    std::string copy_up(const std::string& rel, bool truncate) {
        const std::string dst = ov(rel);
        struct stat st {};
        if (::lstat(dst.c_str(), &st) == 0) return dst;
        // One copy at a time: two threads opening the same file for writing both wrote the fixed "<dst>.mlr_copy"
        // (O_TRUNC) and renamed it, a corrupt copy or a failed second rename (until 2026-12-09). Copies happen once per
        // file the game changes, so one lock for all is enough; the second thread finds the first one's copy.
        std::lock_guard copy_lock(copy_mu);
        if (::lstat(dst.c_str(), &st) == 0) return dst;
        mkdir_parent(dst);
        if (truncate) {
            const int fd = ::open(dst.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
            if (fd < 0) return "";
            ::close(fd);
            MLR_LOGI(kTag, "Overlay: '%s' replaced by the game (new copy in the overlay)", rel.c_str());
            return dst;
        }
        NetCache::File* f = file_of(skel(rel));
        const std::string tmp = dst + ".mlr_copy";
        const int out = ::open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_CLOEXEC, 0644);
        if (out < 0) return "";
        bool ok = true;
        uint64_t copied = 0;
        {
            const int in = ::open(skel(rel).c_str(), O_RDONLY | O_CLOEXEC);
            struct stat ist {};
            const uint64_t size = f ? f->size : (in >= 0 && ::fstat(in, &ist) == 0 ? static_cast<uint64_t>(ist.st_size) : 0);
            std::vector<uint8_t> buf(1 << 20);
            for (uint64_t off = 0; ok && in >= 0 && off < size;) {
                const ssize_t n = f ? cache->read_guarded(f, in, buf.data(), buf.size(), static_cast<int64_t>(off), true)
                                    : ::pread(in, buf.data(), buf.size(), static_cast<off_t>(off));
                if (n <= 0) {
                    ok = false;
                    break;
                }
                for (ssize_t w = 0; w < n;) {
                    const ssize_t k = ::write(out, buf.data() + w, static_cast<size_t>(n - w));
                    if (k <= 0) {
                        ok = false;
                        break;
                    }
                    w += k;
                }
                off += static_cast<uint64_t>(n);
                copied = off;
            }
            if (in < 0) ok = false;
            if (in >= 0) ::close(in);
        }
        ::close(out);
        if (!ok || ::rename(tmp.c_str(), dst.c_str()) != 0) {
            ::unlink(tmp.c_str());
            MLR_LOGE(kTag, "Overlay: '%s' could not be copied for writing", rel.c_str());
            return "";
        }
        MLR_LOGI(kTag, "Overlay: '%s' copied for writing (%llu bytes; the PC's file is not touched)", rel.c_str(),
                 static_cast<unsigned long long>(copied));
        return dst;
    }
};

std::atomic<Mount*> g_mount{nullptr};
std::mutex g_cfg_mu;
NetGameConfig g_cfg;
bool g_configured = false;

std::atomic<uint64_t> g_sync_done{0}, g_sync_total{0};

Mount* mount() { return g_mount.load(std::memory_order_acquire); }

void track_sequential(Mount* m, FdInfo& info, int64_t off, ssize_t got) {
    if (got <= 0) return;
    const int64_t prev = info.next.exchange(off + got);
    const uint32_t run = prev == off ? info.run.fetch_add(1) + 1 : (info.run.store(0), 0u);
    if (run >= 2) {
        // Up to two pipelined batches (2 x 8 MiB) ahead of a sequential reader.
        const uint64_t ahead = std::min<uint64_t>(16ull << 20, static_cast<uint64_t>(run) * (2ull << 20));
        m->cache->prefetch(info.file, static_cast<uint64_t>(off + got), ahead);
    }
}

}  // namespace

void set_net_game(const NetGameConfig& cfg) {
    std::lock_guard lk(g_cfg_mu);
    g_cfg = cfg;
    g_configured = !cfg.host.addr.empty() && !cfg.game_dir.empty();
}

bool active() { return mount() != nullptr; }

bool mount_net_game(const std::string& app_bundle_dir) {
    NetGameConfig cfg;
    {
        std::lock_guard lk(g_cfg_mu);
        if (!g_configured) return true;
        cfg = g_cfg;
    }
    char limit_text[40];
    if (cfg.cache_limit) std::snprintf(limit_text, sizeof(limit_text), "%.1f GB", cfg.cache_limit / 1e9);
    else std::snprintf(limit_text, sizeof(limit_text), "automatic");
    MLR_LOGI(kTag, "Network game: PC %s:%u, folder '%s', game folder '%s', cache limit %s", cfg.host.addr.c_str(),
             cfg.host.port, cfg.root_name.c_str(), cfg.remote_base.c_str(), limit_text);
    auto* m = new Mount();
    NetCacheConfig cc;
    cc.host = cfg.host;
    cc.root_name = cfg.root_name;
    cc.remote_base = cfg.remote_base;
    cc.game_dir = cfg.game_dir;
    cc.limit = cfg.cache_limit;
    m->cache = std::make_unique<NetCache>(cc);
    m->tree = m->cache->tree_dir();
    m->overlay = cfg.game_dir + "/overlay";
    m->whiteout_file = cfg.game_dir + "/netcache/whiteouts.txt";
    mkdirs(m->overlay);
    mkdirs(m->tree);
    {
        char real[PATH_MAX];
        if (::realpath(m->tree.c_str(), real)) m->tree_real = real;
        if (::realpath(m->overlay.c_str(), real)) m->overlay_real = real;
        if (m->tree_real != m->tree) {
            MLR_LOGI(kTag, "Network game: the mirror is also named %s by the kernel (both names are mapped)",
                     m->tree_real.c_str());
        }
    }
    std::string err;
    if (!m->cache->open(err)) {
        MLR_LOGE(kTag, "Network game: the PC cannot be used (%s). Is Machlator Host running on it, and are the phone "
                 "and the PC on the same Wi-Fi network?", err.c_str());
        delete m;
        return false;
    }
    m->load_whiteouts();

    // Everything the loader maps, now: the executable, the frameworks and every dylib of the bundle.
    std::string app_rel;
    const std::string app_abs = m->norm(app_bundle_dir);
    if (!starts_with_dir(app_abs, m->tree) || !m->rel_of(app_abs, app_rel)) {
        MLR_LOGW(kTag, "Network game: the bundle '%s' is not inside the mirror '%s'", app_abs.c_str(), m->tree.c_str());
        app_rel.clear();
    }
    std::vector<NetCache::File*> images;
    uint64_t bytes = 0;
    m->cache->for_each_file([&](NetCache::File& f) {
        const std::string& r = f.rel;
        auto ends = [&r](const char* s) {
            const size_t n = std::strlen(s);
            return r.size() >= n && r.compare(r.size() - n, n, s) == 0;
        };
        const bool in_app = app_rel.empty() || starts_with_dir(r, app_rel);
        const std::string sub = app_rel.empty() ? r : (in_app ? r.substr(app_rel.size() + 1) : std::string());
        if ((in_app && (sub.rfind("Contents/MacOS/", 0) == 0 || sub.rfind("Contents/Frameworks/", 0) == 0)) ||
            ends(".dylib") || ends(".so")) {
            images.push_back(&f);
            bytes += f.size;
        }
    });
    std::sort(images.begin(), images.end(), [](auto* a, auto* b) { return a->rel < b->rel; });
    const int64_t t0 = now_ms();
    NetCacheStats before{};
    m->cache->get_stats(before);
    for (NetCache::File* f : images) {
        if (!m->cache->ensure_all(f, true)) {
            MLR_LOGE(kTag, "Network game: '%s' could not be fetched from the PC; the game cannot start", f->rel.c_str());
            delete m;
            return false;
        }
    }
    NetCacheStats after{};
    m->cache->get_stats(after);
    const int64_t ms = std::max<int64_t>(1, now_ms() - t0);
    const uint64_t got = after.bytes_fetched - before.bytes_fetched;
    MLR_LOGI(kTag, "Network game: %zu files the loader maps (%.1f MB), %.1f MB fetched now in %.1f s (%.1f MB/s)",
             images.size(), bytes / 1e6, got / 1e6, ms / 1000.0, got / 1e3 / ms);
    m->cache->start_prefetcher();
    g_mount.store(m, std::memory_order_release);
    MLR_LOGI(kTag, "Network game mounted: mirror %s, overlay %s (every write of the game goes there)", m->tree.c_str(),
             m->overlay.c_str());
    return true;
}

void flush() {
    if (Mount* m = mount()) m->cache->save_index();
}

std::string map_path(const std::string& path) {
    Mount* m = mount();
    if (!m || path.empty()) return path;
    const std::string abs = m->norm(path);
    if (!starts_with_dir(abs, m->tree)) return path;
    const std::string rel = abs.substr(m->tree.size() + 1);
    const std::string ov = m->ov(rel);
    struct stat st {}, sst {};
    const bool whited = m->whited(rel);
    if (::lstat(ov.c_str(), &st) == 0) {
        // A folder present in both (the overlay holds the game's new files of a PC folder): the mirror's path, so
        // the folder keeps its PC entries (opendir merges the overlay's, plan_dir) and relative paths stay in it.
        if (S_ISDIR(st.st_mode) && !whited && ::lstat(abs.c_str(), &sst) == 0 && S_ISDIR(sst.st_mode)) return abs;
        return ov;
    }
    if (whited) return ov;
    if (::lstat(abs.c_str(), &st) == 0) return abs;
    return ov;
}

OpenPlan plan_open(const std::string& mapped, int linux_flags, bool via_fd) {
    OpenPlan plan;
    plan.path = mapped;
    Mount* m = mount();
    if (!m) return plan;
    const std::string abs = m->norm(mapped);
    const bool create = (linux_flags & O_CREAT) != 0;
    const bool write = (linux_flags & O_ACCMODE) != O_RDONLY || (linux_flags & O_TRUNC);
    if (starts_with_dir(abs, m->overlay)) {
        if (create) mkdir_parent(abs);
        return plan;
    }
    if (!starts_with_dir(abs, m->tree)) return plan;
    const std::string rel = abs.substr(m->tree.size() + 1);
    struct stat st {};
    if (::stat(abs.c_str(), &st) != 0) {
        if (create || write) {
            plan.path = m->ov(rel);
            mkdir_parent(plan.path);
        }
        return plan;
    }
    if (S_ISDIR(st.st_mode)) return plan;
    if (write) {
        plan.path = m->copy_up(rel, (linux_flags & O_TRUNC) != 0);
        if (plan.path.empty()) plan.err = EIO;
        return plan;
    }
    NetCache::File* f = m->file_of(abs);
    if (!f) return plan;
    if ((!via_fd || f->size <= kSmallFile) && !m->cache->ensure_all(f, !via_fd)) {
        plan.err = EIO;
        return plan;
    }
    if (via_fd) plan.file = f;
    return plan;
}

void register_fd(int fd, NetCache::File* file) {
    Mount* m = mount();
    if (!m || fd < 0 || !file) return;
    auto info = std::make_shared<FdInfo>();
    info->file = file;
    struct stat st {};
    if (::fstat(fd, &st) != 0) return;
    info->dev = st.st_dev;
    info->ino = st.st_ino;
    std::unique_lock lk(m->fd_mu);
    m->fds[fd] = std::move(info);
}

void forget_fd(int fd) {
    Mount* m = mount();
    if (!m) return;
    std::unique_lock lk(m->fd_mu);
    m->fds.erase(fd);
}

void dup_fd(int old_fd, int new_fd) {
    Mount* m = mount();
    if (!m || new_fd < 0) return;
    std::unique_lock lk(m->fd_mu);
    auto it = m->fds.find(old_fd);
    if (it == m->fds.end()) {
        m->fds.erase(new_fd);
        return;
    }
    auto info = std::make_shared<FdInfo>();
    info->file = it->second->file;
    info->dev = it->second->dev;
    info->ino = it->second->ino;
    m->fds[new_fd] = std::move(info);
}

bool read_fd(int fd, void* buf, size_t n, ssize_t& result) {
    Mount* m = mount();
    if (!m) return false;
    auto info = m->lookup(fd);
    if (!info) return false;
    const off_t off = ::lseek(fd, 0, SEEK_CUR);
    if (off < 0) return false;
    // Read exactly the range whose blocks were checked (pread at `off`), then move the file position past it. A plain
    // read() there followed the fd's position, which another thread reading the same fd could move in between, onto
    // blocks not downloaded yet (zeros from the sparse cache file); until 2026-12-09.
    result = m->cache->read_guarded(info->file, fd, buf, n, off, true);
    if (result > 0) ::lseek(fd, off + static_cast<off_t>(result), SEEK_SET);
    track_sequential(m, *info, off, result);
    return true;
}

bool pread_fd(int fd, void* buf, size_t n, int64_t off, ssize_t& result) {
    Mount* m = mount();
    if (!m) return false;
    auto info = m->lookup(fd);
    if (!info) return false;
    result = m->cache->read_guarded(info->file, fd, buf, n, off, true);
    track_sequential(m, *info, off, result);
    return true;
}

int before_mmap(int fd, int64_t off, size_t len) {
    Mount* m = mount();
    if (!m || fd < 0) return 0;
    auto info = m->lookup(fd);
    if (!info) return 0;
    if (!info->file->pinned.load() && log_first_time(("netmmap:" + info->file->rel).c_str())) {
        MLR_LOGI(kTag, "mmap of '%s' (%zu bytes at %lld): fetched first, kept for this run", info->file->rel.c_str(),
                 len, static_cast<long long>(off));
    }
    return m->cache->ensure(info->file, off < 0 ? 0 : static_cast<uint64_t>(off), len, true) ? 0 : EIO;
}

void advise_fd(int fd, int64_t off, int64_t len) {
    Mount* m = mount();
    if (!m) return;
    auto info = m->lookup(fd);
    if (!info) return;
    m->cache->prefetch(info->file, off < 0 ? 0 : static_cast<uint64_t>(off),
                       len > 0 ? static_cast<uint64_t>(len) : info->file->size);
}

bool ensure_fd(int fd) {
    Mount* m = mount();
    if (!m) return true;
    auto info = m->lookup(fd);
    return !info || m->cache->ensure_all(info->file, true);
}

bool ensure_file(const std::string& path) {
    Mount* m = mount();
    if (!m || path.empty()) return true;
    const std::string abs = m->norm(path);
    if (!starts_with_dir(abs, m->tree)) return true;
    NetCache::File* f = m->file_of(abs);
    if (!f) return true;
    if (m->cache->ensure_all(f, true)) return true;
    MLR_LOGE(kTag, "'%s' could not be fetched from the PC", f->rel.c_str());
    return false;
}

void prepare_create(const std::string& mapped) {
    Mount* m = mount();
    if (!m) return;
    const std::string abs = m->norm(mapped);
    if (starts_with_dir(abs, m->overlay)) mkdir_parent(abs);
}

bool remove_path(const std::string& mapped, bool dir, int& err) {
    Mount* m = mount();
    if (!m) return false;
    const std::string abs = m->norm(mapped);
    std::string rel;
    if (!m->rel_of(abs, rel)) return false;
    if (rel.empty()) {
        err = EBUSY;
        return true;
    }
    const std::string ov = m->ov(rel), sk = m->skel(rel);
    struct stat ost {}, sst {};
    const bool in_ov = ::lstat(ov.c_str(), &ost) == 0;
    const bool in_skel = !m->whited(rel) && ::lstat(sk.c_str(), &sst) == 0;
    if (!in_ov && !in_skel) {
        err = ENOENT;
        return true;
    }
    if (in_skel) {
        if (dir && !S_ISDIR(sst.st_mode)) {
            err = ENOTDIR;
            return true;
        }
        if (!dir && S_ISDIR(sst.st_mode)) {
            err = EISDIR;
            return true;
        }
        if (dir) {
            bool empty = true;
            if (DIR* d = ::opendir(sk.c_str())) {
                while (dirent* e = ::readdir(d)) {
                    if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                    if (!m->whited(rel + "/" + e->d_name)) {
                        empty = false;
                        break;
                    }
                }
                ::closedir(d);
            }
            if (!empty) {
                err = ENOTEMPTY;
                return true;
            }
        }
    }
    if (in_ov && (dir ? ::rmdir(ov.c_str()) : ::unlink(ov.c_str())) != 0) {
        err = errno;
        return true;
    }
    if (in_skel) m->add_whiteout(rel);
    err = 0;
    return true;
}

bool rename_paths(const std::string& from, const std::string& to, int& err) {
    Mount* m = mount();
    if (!m) return false;
    const std::string a = m->norm(from), b = m->norm(to);
    std::string ra, rb;
    const bool in_a = m->rel_of(a, ra) && !ra.empty();
    const bool in_b = m->rel_of(b, rb) && !rb.empty();
    if (!in_a && !in_b) return false;
    std::string src = a;
    bool src_in_skel = false;
    if (in_a) {
        const std::string ov = m->ov(ra), sk = m->skel(ra);
        struct stat st {};
        src_in_skel = !m->whited(ra) && ::lstat(sk.c_str(), &st) == 0;
        if (::lstat(ov.c_str(), &st) == 0) {
            src = ov;
        } else if (src_in_skel) {
            if (S_ISDIR(st.st_mode)) {
                MLR_LOGW(kTag, "rename of the PC's folder '%s' refused (EXDEV): folders of the PC are not copied", ra.c_str());
                err = EXDEV;
                return true;
            }
            src = m->copy_up(ra, false);
            if (src.empty()) {
                err = EIO;
                return true;
            }
        } else {
            err = ENOENT;
            return true;
        }
    }
    std::string dst = b;
    if (in_b) {
        dst = m->ov(rb);
        mkdir_parent(dst);
    }
    if (::rename(src.c_str(), dst.c_str()) != 0) {
        err = errno;
        return true;
    }
    if (src_in_skel) m->add_whiteout(ra);
    err = 0;
    return true;
}

std::string writable_path(const std::string& mapped) {
    Mount* m = mount();
    if (!m) return mapped;
    const std::string abs = m->norm(mapped);
    if (!starts_with_dir(abs, m->tree)) return mapped;
    struct stat st {};
    if (::stat(abs.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return mapped;
    const std::string ov = m->copy_up(abs.substr(m->tree.size() + 1), false);
    return ov.empty() ? mapped : ov;
}

std::string virtualize(const std::string& path) {
    Mount* m = mount();
    if (!m) return path;
    if (path.empty() || path[0] != '/') return path;
    const std::string abs = m->norm(path);  // the kernel's names of the mirror and the overlay -> ours
    if (abs == m->overlay) return m->tree;
    if (starts_with_dir(abs, m->overlay)) return m->tree + abs.substr(m->overlay.size());
    if (abs == m->tree || starts_with_dir(abs, m->tree)) return abs;
    return path;
}

bool plan_dir(const std::string& mapped, DirPlan& out) {
    Mount* m = mount();
    if (!m) return false;
    const std::string abs = m->norm(mapped);
    std::string rel;
    if (!m->rel_of(abs, rel)) return false;
    const std::string sk = m->skel(rel), ov = m->ov(rel);
    struct stat st {};
    const bool skel_dir = !m->whited(rel) && ::stat(sk.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    const bool ov_dir = ::stat(ov.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    out = DirPlan{};
    if (!skel_dir) {
        out.primary = ov;
        return true;
    }
    out.primary = sk;
    if (ov_dir) {
        if (DIR* d = ::opendir(ov.c_str())) {
            while (dirent* e = ::readdir(d)) {
                if (std::strcmp(e->d_name, ".") == 0 || std::strcmp(e->d_name, "..") == 0) continue;
                const std::string name = e->d_name;
                if (name.size() > 9 && name.compare(name.size() - 9, 9, ".mlr_copy") == 0) continue;
                struct stat s2 {};
                if (::lstat((sk + "/" + name).c_str(), &s2) != 0 || m->whited(rel.empty() ? name : rel + "/" + name)) {
                    out.extras.emplace_back(name, e->d_type);
                }
            }
            ::closedir(d);
        }
    }
    if (m->wo_count.load() > 0) {
        std::lock_guard lk(m->wo_mu);
        const std::string prefix = rel.empty() ? std::string() : rel + "/";
        for (const auto& w : m->whiteouts) {
            if (w.compare(0, prefix.size(), prefix) != 0 || w.size() == prefix.size()) continue;
            const std::string name = w.substr(prefix.size());
            if (name.find('/') != std::string::npos) continue;
            struct stat s2 {};
            if (::lstat((ov + "/" + name).c_str(), &s2) != 0) out.hidden.push_back(name);
        }
    }
    // A name both deleted from the PC's side and re-created in the overlay is listed once, as an extra.
    for (const auto& e : out.extras) {
        if (std::find(out.hidden.begin(), out.hidden.end(), e.first) == out.hidden.end() &&
            ::lstat((sk + "/" + e.first).c_str(), &st) == 0) {
            out.hidden.push_back(e.first);
        }
    }
    return true;
}

bool get_net_stats(NetCacheStats& s) {
    Mount* m = mount();
    if (!m) return false;
    m->cache->get_stats(s);
    return true;
}

// --- Launcher ---------------------------------------------------------------------------------------------------------
bool check_host(const PairedHost& host, std::string& err) {
    NetConn c;
    if (!c.connect(host, 4000, err)) return false;
    if (c.ping() != 0) {
        err = "unreachable: the PC dropped the connection";
        return false;
    }
    return true;
}

bool browse_host(const PairedHost& host, std::string& out, std::string& err) {
    NetConn c;
    if (!c.connect(host, 5000, err)) return false;
    std::vector<std::string> roots;
    if (c.roots(roots) != 0) {
        err = "unreachable: the PC dropped the connection";
        return false;
    }
    out.clear();
    for (uint32_t i = 0; i < roots.size(); ++i) {
        out += "root\t" + roots[i] + "\n";
        std::vector<std::string> apps;
        const int st = c.find_apps(i, 4, apps);
        if (st == kTransportError) {
            err = "unreachable: the PC dropped the connection";
            return false;
        }
        for (const auto& a : apps) out += "app\t" + roots[i] + "\t" + a + "\n";
    }
    return true;
}

bool read_remote_file(const PairedHost& host, const std::string& root_name, const std::string& rel, size_t max_bytes,
                      std::vector<uint8_t>& out, std::string& err) {
    NetConn c;
    if (!c.connect(host, 5000, err)) return false;
    std::vector<std::string> roots;
    if (c.roots(roots) != 0) {
        err = "unreachable: the PC dropped the connection";
        return false;
    }
    const auto it = std::find(roots.begin(), roots.end(), root_name);
    if (it == roots.end()) {
        err = "no_root: '" + root_name + "'";
        return false;
    }
    uint32_t h = 0;
    uint64_t size = 0;
    int64_t mtime = 0;
    const int st = c.open(static_cast<uint32_t>(it - roots.begin()), rel, h, size, mtime);
    if (st != 0) {
        err = "remote: cannot open '" + rel + "' (errno " + std::to_string(st) + ")";
        return false;
    }
    const size_t want = static_cast<size_t>(std::min<uint64_t>(size, max_bytes));
    out.assign(want, 0);
    size_t done = 0;
    while (done < want) {
        uint32_t got = 0;
        const uint32_t len = static_cast<uint32_t>(std::min<size_t>(kMaxRead, want - done));
        if (c.pread(h, done, len, out.data() + done, got) != 0 || got == 0) {
            err = "unreachable: reading '" + rel + "' failed";
            return false;
        }
        done += got;
    }
    c.close_handle(h);
    return true;
}

bool sync_for_library(const NetGameConfig& cfg, const std::string& app_rel, std::string& err) {
    g_sync_done = 0;
    g_sync_total = 0;
    NetCacheConfig cc;
    cc.host = cfg.host;
    cc.root_name = cfg.root_name;
    cc.remote_base = cfg.remote_base;
    cc.game_dir = cfg.game_dir;
    cc.limit = cfg.cache_limit;
    cc.evict = false;  // a few small files: the game's run, with the player's limit, decides what is given back
    NetCache cache(cc);
    if (!cache.open(err)) return false;
    std::vector<NetCache::File*> want;
    uint64_t total = 0;
    cache.for_each_file([&](NetCache::File& f) {
        const std::string& r = f.rel;
        if (!app_rel.empty() && !starts_with_dir(r, app_rel)) return;
        const std::string sub = app_rel.empty() ? r : r.substr(app_rel.size() + 1);
        const size_t slash = sub.rfind('/');
        const std::string name = slash == std::string::npos ? sub : sub.substr(slash + 1);
        const std::string dir = slash == std::string::npos ? std::string() : sub.substr(0, slash);
        const bool plist = name == "Info.plist";
        const bool exe = dir == "Contents/MacOS" || (dir.size() > 15 && dir.compare(dir.size() - 15, 15, "/Contents/MacOS") == 0);
        const bool icon = dir == "Contents/Resources" && name.size() > 5 && name.compare(name.size() - 5, 5, ".icns") == 0;
        if (plist || exe || icon) {
            want.push_back(&f);
            total += f.size;
        }
    });
    g_sync_total = total;
    for (NetCache::File* f : want) {
        if (!cache.ensure_all(f, false)) {
            err = "unreachable: '" + f->rel + "' could not be fetched";
            return false;
        }
        g_sync_done += f->size;
    }
    MLR_LOGI(kTag, "Library: %zu bundle files (%.1f MB) of '%s' fetched", want.size(), total / 1e6, app_rel.c_str());
    return true;
}

void sync_progress(uint64_t& done, uint64_t& total) {
    done = g_sync_done.load();
    total = g_sync_total.load();
}

}  // namespace machlator::vfs
