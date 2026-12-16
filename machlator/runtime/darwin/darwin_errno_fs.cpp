#include "darwin_abi.hpp"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#if defined(__ANDROID__)
#include <android/fdsan.h>
#endif
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <strings.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "../core/logger.hpp"
#include "../objc/objc_runtime.hpp"
#include "../vfs/net_vfs.hpp"

namespace machlator::darwin {
namespace {

constexpr const char* kTag = "MLR_FS";

thread_local int g_darwin_errno = 0;

// The path roots (set_path_mappings) and the game path aliases (add_game_path_alias): set at start, then read by every
// file call of the game. Up to 0.2.59 every remap_darwin_path took g_path_mutex twice and copied both root strings;
// now a set publishes an immutable PathRoots (the previous one is kept, a reader may still hold it), and readers take
// the pointer without a lock.
struct PathRoots {
    std::string bundle_dir;
    std::string user_dir;
    std::vector<std::string> aliases;  // macOS install paths of the game ("/Applications/<name>/") -> bundle_dir
};
std::mutex g_path_mutex;  // writers of g_roots and g_file_overrides
std::atomic<const PathRoots*> g_roots{nullptr};

const PathRoots& path_roots() {
    static const PathRoots kEmpty;
    const PathRoots* r = g_roots.load(std::memory_order_acquire);
    return r ? *r : kEmpty;
}

// --- The game's bundle, as a table ------------------------------------------------------------------------------------
// The bundle is read-only for the game, and on the phone it is on shared storage (FUSE), where every lookup, stat and
// folder listing is a round trip to another process. Civilization VI 1.4.6 lists its 925 folders 3,500 times and stats
// 27,000 files before its menu (0.2.96: 76 s without a frame), and while it loads a map it probes ~55,000 names that do
// not exist (every texture in every DLC folder); each miss read a whole folder of thousands of names in
// resolve_ci_path, so the loader threads did nothing else (the thread samples of 0.2.96). So:
//  - a folder is listed once; names are found in the table whatever their letter case, and a missing one is ENOENT;
//  - a file's stat is asked once, and after a game has asked for a few hundred, threads read the rest ahead.
// What the game itself changes in the bundle goes past the table (bundle_changed).
struct BundleEntry {
    std::string name;
    uint64_t ino = 0;
    unsigned char type = DT_UNKNOWN;
};

std::string lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

struct BundleFolder {
    std::vector<BundleEntry> entries;                     // as listed, "." and ".." included
    std::unordered_map<std::string, uint32_t> by_lower;   // lowercase name -> entries
    bool case_twins = false;                              // two names differ only in letter case

    const BundleEntry* find(std::string_view name) const {
        auto it = by_lower.find(lower_ascii(name));
        if (it == by_lower.end()) return nullptr;
        if (case_twins) {
            for (const BundleEntry& e : entries) {
                if (e.name == name) return &e;
            }
        }
        return &entries[it->second];
    }
};
using BundleFolderPtr = std::shared_ptr<const BundleFolder>;

struct BundleTable {
    std::shared_mutex mtx;
    std::unordered_map<std::string, BundleFolderPtr> folders;  // by the folder's host path
    std::unordered_map<std::string, struct stat> stats;        // by the file's host path
    std::unordered_set<std::string> written;                   // the game wrote these: never in `stats`
    std::unordered_map<std::string, int64_t> changed;          // folder -> when the game last changed its names
};
BundleTable& bundle_table() {
    static auto* t = new BundleTable();  // never destroyed: the read-ahead threads may outlive main
    return *t;
}
constexpr size_t kMaxBundleFolders = 20000;
constexpr size_t kMaxBundleStats = 120000;
constexpr int64_t kBundleSettleNs = 2'000'000'000LL;  // a folder the game just changed is not put in the table yet
std::atomic<uint64_t> g_absent_answers{0};

int64_t bundle_now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

bool in_bundle(const std::string& host) {
    const std::string& b = path_roots().bundle_dir;
    return !b.empty() && host.size() > b.size() && host.compare(0, b.size(), b) == 0 && host[b.size()] == '/';
}

// The folder's table; nullptr when it cannot be listed or is being changed (then nothing is assumed about it).
BundleFolderPtr bundle_folder(const std::string& dir) {
    BundleTable& t = bundle_table();
    {
        std::shared_lock lock(t.mtx);
        auto it = t.folders.find(dir);
        if (it != t.folders.end()) return it->second;
        auto ch = t.changed.find(dir);
        if (ch != t.changed.end() && bundle_now_ns() - ch->second < kBundleSettleNs) return nullptr;
    }
    const int64_t from = bundle_now_ns();
    DIR* d = ::opendir(dir.c_str());
    if (!d) return nullptr;
    auto folder = std::make_shared<BundleFolder>();
    int err = 0;
    for (;;) {
        errno = 0;
        dirent* e = ::readdir(d);
        if (!e) {
            err = errno;
            break;
        }
        const auto index = static_cast<uint32_t>(folder->entries.size());
        folder->entries.push_back({e->d_name, static_cast<uint64_t>(e->d_ino), e->d_type});
        if (!folder->by_lower.emplace(lower_ascii(e->d_name), index).second) folder->case_twins = true;
    }
    ::closedir(d);
    if (err != 0) return nullptr;  // cut short: a name that is not in it may still exist
    std::unique_lock lock(t.mtx);
    auto ch = t.changed.find(dir);
    if (ch != t.changed.end() && from - ch->second < kBundleSettleNs) return nullptr;  // changed while it was read
    if (t.folders.size() >= kMaxBundleFolders) t.folders.clear();  // a bound; a folder is read again when needed
    return t.folders.emplace(dir, std::move(folder)).first->second;
}

enum class InBundle { Unknown, Absent, Present };

// Looks a path up in the table. `real`: its host path, absolute, with the letter case of the files, without "." and
// "..". Unknown: outside the bundle, or only the file system can tell.
InBundle bundle_lookup(const std::string& asked, std::string* real) {
    if (asked.empty() || vfs::active()) return InBundle::Unknown;  // a network game: the PC has the files
    const std::string& b = path_roots().bundle_dir;
    if (b.empty()) return InBundle::Unknown;
    std::string absolute;
    if (asked[0] != '/') {  // Civilization VI names its files from its working folder ("../../../DLC/...")
        char cwd[4096];
        if (!::getcwd(cwd, sizeof(cwd))) return InBundle::Unknown;
        absolute.assign(cwd).append("/").append(asked);
    }
    const std::string& path = absolute.empty() ? asked : absolute;
    if (!in_bundle(path)) return InBundle::Unknown;
    std::string dir = b;
    size_t pos = b.size();
    while (pos < path.size()) {
        if (path[pos] == '/') {
            ++pos;
            continue;
        }
        const size_t start = pos;
        pos = std::min(path.find('/', start), path.size());
        const std::string_view name = std::string_view(path).substr(start, pos - start);
        // Non-ASCII names: case folding and Unicode normalization are the file system's to judge.
        if (std::any_of(name.begin(), name.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            return InBundle::Unknown;
        }
        const BundleFolderPtr folder = bundle_folder(dir);
        if (!folder) return InBundle::Unknown;  // not a folder, or not readable
        if (name == ".") continue;
        if (name == "..") {
            if (dir.size() <= b.size()) return InBundle::Unknown;  // out of the bundle
            dir.resize(dir.rfind('/'));
            continue;
        }
        const BundleEntry* e = folder->find(name);
        if (!e) {
            if (real) real->assign(dir).append("/").append(path, start, std::string::npos);
            return InBundle::Absent;
        }
        if (e->type == DT_LNK) return InBundle::Unknown;
        dir.append("/").append(e->name);
    }
    if (path.back() == '/') dir.push_back('/');
    if (real) *real = std::move(dir);
    return InBundle::Present;
}

bool bundle_cached_stat(const std::string& host, struct stat& st) {
    if (vfs::active() || !in_bundle(host)) return false;
    BundleTable& t = bundle_table();
    std::shared_lock lock(t.mtx);
    auto it = t.stats.find(host);
    if (it == t.stats.end()) return false;
    st = it->second;
    return true;
}

// Keeps a stat the file system gave. False when the table is full.
bool bundle_keep_stat(const std::string& host, const struct stat& st) {
    BundleTable& t = bundle_table();
    std::unique_lock lock(t.mtx);
    if (t.stats.size() >= kMaxBundleStats) return false;
    if (t.written.count(host) == 0) t.stats.emplace(host, st);
    return true;
}

// Lists the whole bundle and stats its files on three threads, so that the game's own walk finds them in the table.
void bundle_read_ahead() {
    struct Work {
        std::mutex mtx;
        std::vector<std::string> dirs;
        int busy = 0;
        bool full = false;
        int running = 3;
        uint64_t folders = 0, files = 0;
        int64_t from = bundle_now_ns();
    };
    auto w = std::make_shared<Work>();
    w->dirs.push_back(path_roots().bundle_dir);
    for (int i = 0; i < 3; ++i) {
        std::thread([w] {
            pthread_setname_np(pthread_self(), "mlr-fs-ahead");
            for (;;) {
                std::string dir;
                bool wait = false;
                {
                    std::lock_guard lock(w->mtx);
                    if (w->full || (w->dirs.empty() && w->busy == 0)) break;
                    if (w->dirs.empty()) {
                        wait = true;
                    } else {
                        dir = std::move(w->dirs.back());
                        w->dirs.pop_back();
                        ++w->busy;
                    }
                }
                if (wait) {
                    ::usleep(1000);
                    continue;
                }
                std::vector<std::string> below;
                uint64_t files = 0;
                bool full = false;
                if (const BundleFolderPtr folder = bundle_folder(dir)) {
                    for (const BundleEntry& e : folder->entries) {
                        if (e.name == "." || e.name == ".." || e.type == DT_LNK) continue;
                        std::string host = dir + "/" + e.name;
                        struct stat st {};
                        if (!bundle_cached_stat(host, st)) {
                            if (::lstat(host.c_str(), &st) != 0 || S_ISLNK(st.st_mode)) continue;
                            if (!bundle_keep_stat(host, st)) {
                                full = true;
                                break;
                            }
                        }
                        ++files;
                        if (S_ISDIR(st.st_mode)) below.push_back(std::move(host));
                    }
                }
                std::lock_guard lock(w->mtx);
                for (std::string& d : below) w->dirs.push_back(std::move(d));
                w->files += files;
                ++w->folders;
                --w->busy;
                if (full) w->full = true;
            }
            std::lock_guard lock(w->mtx);
            if (--w->running == 0) {
                MLR_LOGI(kTag, "Game folder read ahead: %llu entries in %llu folders, %.1f s on 3 threads%s",
                         static_cast<unsigned long long>(w->files), static_cast<unsigned long long>(w->folders),
                         static_cast<double>(bundle_now_ns() - w->from) * 1e-9, w->full ? " (the table is full)" : "");
            }
        }).detach();
    }
}

// A stat of the game that the table did not have: kept, and the 200th one starts the read-ahead.
void bundle_note_stat(const std::string& host, const struct stat& st) {
    if (vfs::active() || !in_bundle(host)) return;
    bundle_keep_stat(host, st);
    static std::atomic<uint32_t> s_asked{0};
    if (s_asked.fetch_add(1, std::memory_order_relaxed) + 1 == 200) bundle_read_ahead();
}

// Publishes a changed copy of the roots (caller holds g_path_mutex).
template <typename Fn>
void update_roots_locked(Fn&& change) {
    const PathRoots* old = g_roots.load(std::memory_order_relaxed);
    auto* next = new PathRoots(old ? *old : PathRoots{});
    change(*next);
    g_roots.store(next, std::memory_order_release);  // `old` is never freed: a few strings, set a handful of times
}

// The game is about to write, make, rename or remove something (call it before the operation). `names`: a name goes away
// or moves, so the folders' tables are dropped even though the path exists now.
void bundle_changed(const std::string& mapped, bool names = false) {
    if (!in_bundle(mapped)) return;
    std::string host = mapped;
    while (host.size() > 1 && host.back() == '/') host.pop_back();
    const bool present = bundle_lookup(host, nullptr) == InBundle::Present;
    const std::string parent = host.substr(0, host.rfind('/'));
    BundleTable& t = bundle_table();
    std::unique_lock lock(t.mtx);
    t.written.insert(host);
    t.stats.erase(host);
    if (present && !names) return;  // only its contents change
    const int64_t now = bundle_now_ns();
    t.changed[parent] = now;
    t.changed[host] = now;
    t.stats.erase(parent);
    if (names) {
        t.folders.clear();
        t.stats.clear();
    } else {
        t.folders.erase(parent);
        t.folders.erase(host);
    }
}

// A lookup of a missing file: the first 300 are logged, then one line per 10,000 (up to 0.2.89 each was a line of its
// own: 55,000 while Civilization VI loads a map).
std::atomic<uint64_t> g_quiet_misses{0};
void note_quiet_miss(const char* what, const char* path, const std::string& mapped) {
    const uint64_t n = g_quiet_misses.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 300) {
        MLR_LOGW(kTag, "%s failed: '%s' -> '%s' (errno=%d)%s", what, path ? path : "", mapped.c_str(), errno,
                 n == 300 ? " | further missing files: one line per 10000" : "");
    } else if (n % 10000 == 0) {
        MLR_LOGI(kTag, "Missing files looked up: %llu so far, %llu of them answered from the bundle's folder table",
                 static_cast<unsigned long long>(n),
                 static_cast<unsigned long long>(g_absent_answers.load(std::memory_order_relaxed)));
    }
}

// True when a host path inside the bundle certainly does not exist.
bool known_absent_in_bundle(const std::string& mapped) {
    if (bundle_lookup(mapped, nullptr) != InBundle::Absent) return false;
    g_absent_answers.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// set_game_file_override: game path suffix -> host file in the runtime's data folder.
struct GameFileOverride {
    std::string suffix;
    std::string host_path;
    bool logged = false;
};
std::vector<GameFileOverride> g_file_overrides;  // g_path_mutex
std::atomic<uint32_t> g_file_override_n{0};      // its size: 0 = no lock and no loop on the hot path

// add_virtual_dir_entry: a file a game folder's listing shows although only the runtime's data folder has it.
struct VirtualDirEntry {
    std::string dir_suffix;
    std::string name;
    std::string host_path;
};
std::vector<VirtualDirEntry> g_virtual_entries;  // g_path_mutex; written before the game starts
std::atomic<uint32_t> g_virtual_entry_n{0};

int open_flags_darwin_to_linux(int dflags) {
    int lflags = 0;
    int acc = dflags & kDarwinOAccmode;
    if (acc == kDarwinORdonly) lflags |= O_RDONLY;
    else if (acc == kDarwinOWronly) lflags |= O_WRONLY;
    else if (acc == kDarwinORdwr) lflags |= O_RDWR;

    if (dflags & kDarwinONonblock) lflags |= O_NONBLOCK;
    if (dflags & kDarwinOAppend) lflags |= O_APPEND;
    if (dflags & kDarwinOCreat) lflags |= O_CREAT;
    if (dflags & kDarwinOTrunc) lflags |= O_TRUNC;
    if (dflags & kDarwinOExcl) lflags |= O_EXCL;
    if (dflags & kDarwinONofollow) lflags |= O_NOFOLLOW;
    if (dflags & kDarwinODirectory) lflags |= O_DIRECTORY;
    if (dflags & kDarwinOCloexec) lflags |= O_CLOEXEC;
    return lflags;
}

void convert_stat(const struct stat& st, DarwinStat* out) {
    std::memset(out, 0, sizeof(*out));
    out->st_dev = static_cast<int32_t>(st.st_dev);
    out->st_mode = static_cast<uint16_t>(st.st_mode);
    out->st_nlink = static_cast<uint16_t>(st.st_nlink);
    out->st_ino = st.st_ino;
    out->st_uid = st.st_uid;
    out->st_gid = st.st_gid;
    out->st_rdev = static_cast<int32_t>(st.st_rdev);
    out->st_atimespec = {static_cast<int64_t>(st.st_atim.tv_sec), static_cast<int64_t>(st.st_atim.tv_nsec)};
    out->st_mtimespec = {static_cast<int64_t>(st.st_mtim.tv_sec), static_cast<int64_t>(st.st_mtim.tv_nsec)};
    out->st_ctimespec = {static_cast<int64_t>(st.st_ctim.tv_sec), static_cast<int64_t>(st.st_ctim.tv_nsec)};
    out->st_birthtimespec = out->st_ctimespec;
    out->st_size = st.st_size;
    out->st_blocks = st.st_blocks;
    out->st_blksize = static_cast<int32_t>(st.st_blksize);
}

struct DarwinDirWrapper {
    DIR* host_dir = nullptr;
    // A folder of the game's bundle: its entries come from the table; host_dir is opened only for dirfd().
    BundleFolderPtr table;
    size_t table_pos = 0;
    dirent table_entry{};
    std::string host_path;
    DarwinDirent current{};
    // Virtual entry listed after the host entries (add_virtual_dir_entry).
    std::string extra_name;
    bool saw_extra = false;
    // A network game's folder (vfs::plan_dir): entries only its overlay has, listed after the host entries, and
    // entries the game deleted (hidden).
    std::vector<std::pair<std::string, unsigned char>> overlay_extras;
    size_t overlay_pos = 0;
    std::vector<std::string> hidden;
    // Listing evidence for the game's archive folders (log_dir_listing): the folder and the names handed out.
    std::string path;
    bool record = false;
    bool read_error = false;
    std::vector<std::string> names;
};

// One line per archive folder listing the game reads, again only when the names change. The game finds its .archive
// files by listing archive/<platform>/content and ep1; a phone where it opened only some of them while the launcher's
// check (stat by name) found them all (nubia NX741J, log machlator_20261203_162116) needs to show what the listing held.
bool is_archive_listing(const std::string& dir) {
    std::string low(dir);
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("/archive") != std::string::npos;
}

void log_dir_listing(const DarwinDirWrapper& w) {
    static std::mutex s_mutex;
    static std::vector<std::pair<std::string, std::string>> s_seen;  // folder -> joined names last logged
    std::vector<std::string> sorted = w.names;
    std::sort(sorted.begin(), sorted.end());
    std::string joined;
    size_t archives = 0;
    for (const auto& n : sorted) {
        if (n == "." || n == "..") continue;
        if (!joined.empty()) joined += ' ';
        joined += n;
        if (n.size() > 8 && strcasecmp(n.c_str() + n.size() - 8, ".archive") == 0) ++archives;
    }
    {
        std::lock_guard lock(s_mutex);
        auto it = std::find_if(s_seen.begin(), s_seen.end(), [&](const auto& s) { return s.first == w.path; });
        if (it != s_seen.end()) {
            if (it->second == joined) return;
            it->second = joined;
        } else {
            if (s_seen.size() >= 32) return;
            s_seen.emplace_back(w.path, joined);
        }
    }
    const size_t entries = sorted.size() - static_cast<size_t>(std::count(sorted.begin(), sorted.end(), ".")) -
                           static_cast<size_t>(std::count(sorted.begin(), sorted.end(), ".."));
    MLR_LOGI(kTag, "Listing read by the game: '%s': %zu entries (%zu .archive)%s: %s", w.path.c_str(), entries,
             archives, w.read_error ? " - ENDED BY A READ ERROR" : "", joined.c_str());
}

// Host (bionic / Linux) errno <-> Darwin errno, matched by name. 1..34 share their numbers except 11 (Linux EAGAIN,
// Darwin EDEADLK). Linux has one value for EOPNOTSUPP and ENOTSUP (95); it maps to Darwin ENOTSUP (45), the value
// Apple's file and thread APIs return; Darwin EOPNOTSUPP (102, sockets) maps back to it in build_darwin_to_host().
struct ErrnoPair {
    int host;
    int darwin;
};

constexpr ErrnoPair kErrnoPairs[] = {
    {EPERM, kDarwinEPERM},
    {ENOENT, kDarwinENOENT},
    {ESRCH, kDarwinESRCH},
    {EINTR, kDarwinEINTR},
    {EIO, kDarwinEIO},
    {ENXIO, kDarwinENXIO},
    {E2BIG, kDarwinE2BIG},
    {ENOEXEC, kDarwinENOEXEC},
    {EBADF, kDarwinEBADF},
    {ECHILD, kDarwinECHILD},
    {EAGAIN, kDarwinEAGAIN},
    {ENOMEM, kDarwinENOMEM},
    {EACCES, kDarwinEACCES},
    {EFAULT, kDarwinEFAULT},
    {ENOTBLK, kDarwinENOTBLK},
    {EBUSY, kDarwinEBUSY},
    {EEXIST, kDarwinEEXIST},
    {EXDEV, kDarwinEXDEV},
    {ENODEV, kDarwinENODEV},
    {ENOTDIR, kDarwinENOTDIR},
    {EISDIR, kDarwinEISDIR},
    {EINVAL, kDarwinEINVAL},
    {ENFILE, kDarwinENFILE},
    {EMFILE, kDarwinEMFILE},
    {ENOTTY, kDarwinENOTTY},
    {ETXTBSY, kDarwinETXTBSY},
    {EFBIG, kDarwinEFBIG},
    {ENOSPC, kDarwinENOSPC},
    {ESPIPE, kDarwinESPIPE},
    {EROFS, kDarwinEROFS},
    {EMLINK, kDarwinEMLINK},
    {EPIPE, kDarwinEPIPE},
    {EDOM, kDarwinEDOM},
    {ERANGE, kDarwinERANGE},
    {EDEADLK, kDarwinEDEADLK},
    {ENAMETOOLONG, kDarwinENAMETOOLONG},
    {ENOLCK, kDarwinENOLCK},
    {ENOSYS, kDarwinENOSYS},
    {ENOTEMPTY, kDarwinENOTEMPTY},
    {ELOOP, kDarwinELOOP},
    {ENOMSG, kDarwinENOMSG},
    {EIDRM, kDarwinEIDRM},
    {ENOSTR, kDarwinENOSTR},
    {ENODATA, kDarwinENODATA},
    {ETIME, kDarwinETIME},
    {ENOSR, kDarwinENOSR},
    {EREMOTE, kDarwinEREMOTE},
    {ENOLINK, kDarwinENOLINK},
    {EPROTO, kDarwinEPROTO},
    {EMULTIHOP, kDarwinEMULTIHOP},
    {EBADMSG, kDarwinEBADMSG},
    {EOVERFLOW, kDarwinEOVERFLOW},
    {EILSEQ, kDarwinEILSEQ},
    {EUSERS, kDarwinEUSERS},
    {ENOTSOCK, kDarwinENOTSOCK},
    {EDESTADDRREQ, kDarwinEDESTADDRREQ},
    {EMSGSIZE, kDarwinEMSGSIZE},
    {EPROTOTYPE, kDarwinEPROTOTYPE},
    {ENOPROTOOPT, kDarwinENOPROTOOPT},
    {EPROTONOSUPPORT, kDarwinEPROTONOSUPPORT},
    {ESOCKTNOSUPPORT, kDarwinESOCKTNOSUPPORT},
    {EOPNOTSUPP, kDarwinENOTSUP},
    {EPFNOSUPPORT, kDarwinEPFNOSUPPORT},
    {EAFNOSUPPORT, kDarwinEAFNOSUPPORT},
    {EADDRINUSE, kDarwinEADDRINUSE},
    {EADDRNOTAVAIL, kDarwinEADDRNOTAVAIL},
    {ENETDOWN, kDarwinENETDOWN},
    {ENETUNREACH, kDarwinENETUNREACH},
    {ENETRESET, kDarwinENETRESET},
    {ECONNABORTED, kDarwinECONNABORTED},
    {ECONNRESET, kDarwinECONNRESET},
    {ENOBUFS, kDarwinENOBUFS},
    {EISCONN, kDarwinEISCONN},
    {ENOTCONN, kDarwinENOTCONN},
    {ESHUTDOWN, kDarwinESHUTDOWN},
    {ETOOMANYREFS, kDarwinETOOMANYREFS},
    {ETIMEDOUT, kDarwinETIMEDOUT},
    {ECONNREFUSED, kDarwinECONNREFUSED},
    {EHOSTDOWN, kDarwinEHOSTDOWN},
    {EHOSTUNREACH, kDarwinEHOSTUNREACH},
    {EALREADY, kDarwinEALREADY},
    {EINPROGRESS, kDarwinEINPROGRESS},
    {ESTALE, kDarwinESTALE},
    {EDQUOT, kDarwinEDQUOT},
    {ECANCELED, kDarwinECANCELED},
    {EOWNERDEAD, kDarwinEOWNERDEAD},
    {ENOTRECOVERABLE, kDarwinENOTRECOVERABLE},
};

constexpr int kHostErrnoLimit = 134;  // Linux errno values are 1..133 (EHWPOISON)

constexpr bool errno_pairs_valid() {
    for (size_t i = 0; i < std::size(kErrnoPairs); ++i) {
        const ErrnoPair& a = kErrnoPairs[i];
        if (a.host <= 0 || a.host >= kHostErrnoLimit || a.darwin <= 0 || a.darwin > kDarwinELAST) return false;
        for (size_t j = i + 1; j < std::size(kErrnoPairs); ++j) {
            if (a.host == kErrnoPairs[j].host || a.darwin == kErrnoPairs[j].darwin) return false;
        }
    }
    return true;
}
static_assert(errno_pairs_valid(), "errno table: value out of range or listed twice");

constexpr std::array<int16_t, kHostErrnoLimit> build_host_to_darwin() {
    std::array<int16_t, kHostErrnoLimit> t{};
    for (const ErrnoPair& p : kErrnoPairs) t[p.host] = static_cast<int16_t>(p.darwin);
    return t;
}

constexpr std::array<int16_t, kDarwinELAST + 1> build_darwin_to_host() {
    std::array<int16_t, kDarwinELAST + 1> t{};
    for (const ErrnoPair& p : kErrnoPairs) t[p.darwin] = static_cast<int16_t>(p.host);
    t[kDarwinEOPNOTSUPP] = EOPNOTSUPP;  // Linux has one value for both
    t[kDarwinENOATTR] = ENODATA;        // Linux xattr calls report a missing attribute as ENODATA
    return t;
}

constexpr auto kHostToDarwin = build_host_to_darwin();
constexpr auto kDarwinToHost = build_darwin_to_host();

// Darwin codes without a Linux counterpart: strerror() text as Apple's libc prints it.
const char* darwin_only_errno_message(int darwin_err) {
    switch (darwin_err) {
        case kDarwinEPROCLIM: return "Too many processes";
        case kDarwinEBADRPC: return "RPC struct is bad";
        case kDarwinERPCMISMATCH: return "RPC version wrong";
        case kDarwinEPROGUNAVAIL: return "RPC prog. not avail";
        case kDarwinEPROGMISMATCH: return "Program version wrong";
        case kDarwinEPROCUNAVAIL: return "Bad procedure for program";
        case kDarwinEFTYPE: return "Inappropriate file type or format";
        case kDarwinEAUTH: return "Authentication error";
        case kDarwinENEEDAUTH: return "Need authenticator";
        case kDarwinEPWROFF: return "Device power is off";
        case kDarwinEDEVERR: return "Device error";
        case kDarwinEBADEXEC: return "Bad executable (or shared library)";
        case kDarwinEBADARCH: return "Bad CPU type in executable";
        case kDarwinESHLIBVERS: return "Shared library version mismatch";
        case kDarwinEBADMACHO: return "Malformed Mach-o file";
        case kDarwinENOATTR: return "Attribute not found";
        case kDarwinEOPNOTSUPP: return "Operation not supported on socket";
        case kDarwinENOPOLICY: return "Policy not found";
        case kDarwinEQFULL: return "Interface output queue is full";
        default: return nullptr;
    }
}

// One bit per errno value and direction (values >= 191 share the last bit), so each unmapped value is logged once.
std::atomic<uint64_t> g_unmapped_errno_logged[2][3];

void log_unmapped_errno_once(int direction, int value) {
    const unsigned idx = (value >= 0 && value < 191) ? static_cast<unsigned>(value) : 191u;
    const uint64_t bit = 1ull << (idx & 63u);
    if (g_unmapped_errno_logged[direction][idx >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) return;
    const int saved = errno;
    if (direction == 0) {
        MLR_LOGW(kTag, "errno: host errno %d (%s) has no Darwin equivalent; the game sees EINVAL (logged once)",
                 value, ::strerror(value));
    } else {
        MLR_LOGW(kTag, "errno: Darwin errno %d has no host equivalent; using EINVAL (logged once)", value);
    }
    errno = saved;
}

}  // namespace

int linux_errno_to_darwin(int linux_err) {
    if (linux_err == 0) return 0;
    if (linux_err > 0 && linux_err < kHostErrnoLimit && kHostToDarwin[linux_err] != 0) {
        return kHostToDarwin[linux_err];
    }
    log_unmapped_errno_once(0, linux_err);
    return kDarwinEINVAL;
}

int darwin_errno_to_linux(int darwin_err) {
    if (darwin_err == 0) return 0;
    if (darwin_err > 0 && darwin_err <= kDarwinELAST && kDarwinToHost[darwin_err] != 0) {
        return kDarwinToHost[darwin_err];
    }
    log_unmapped_errno_once(1, darwin_err);
    return EINVAL;
}

int* darwin_errno_ptr() {
    return &g_darwin_errno;
}

void sync_darwin_errno_from_host() {
    g_darwin_errno = linux_errno_to_darwin(errno);
}

void set_path_mappings(const std::string& app_bundle_dir, const std::string& user_data_dir) {
    std::lock_guard lock(g_path_mutex);
    update_roots_locked([&](PathRoots& r) {
        r.bundle_dir = app_bundle_dir;
        r.user_dir = user_data_dir;
    });
}

void add_game_path_alias(const std::string& macos_dir) {
    if (macos_dir.empty()) return;
    std::string a = macos_dir;
    if (a.back() != '/') a.push_back('/');
    std::lock_guard lock(g_path_mutex);
    const PathRoots* cur = g_roots.load(std::memory_order_relaxed);
    if (cur && std::find(cur->aliases.begin(), cur->aliases.end(), a) != cur->aliases.end()) return;
    update_roots_locked([&](PathRoots& r) { r.aliases.push_back(a); });
    MLR_LOGI(kTag, "Game path alias: '%s' -> the game folder", a.c_str());
}

void add_virtual_dir_entry(const std::string& dir_suffix, const std::string& name, const std::string& host_path) {
    if (dir_suffix.empty() || name.empty() || host_path.empty()) return;
    std::lock_guard lock(g_path_mutex);
    g_virtual_entries.push_back({dir_suffix, name, host_path});
    g_virtual_entry_n.store(static_cast<uint32_t>(g_virtual_entries.size()), std::memory_order_release);
}

void set_game_file_override(const std::string& suffix, const std::string& host_path) {
    std::lock_guard lock(g_path_mutex);
    for (auto it = g_file_overrides.begin(); it != g_file_overrides.end(); ++it) {
        if (it->suffix == suffix) {
            g_file_overrides.erase(it);
            break;
        }
    }
    if (!suffix.empty() && !host_path.empty()) g_file_overrides.push_back({suffix, host_path, false});
    g_file_override_n.store(static_cast<uint32_t>(g_file_overrides.size()), std::memory_order_release);
}

namespace {

bool ascii_ieq(const char* a, const char* b) {
    while (*a && *b) {
        unsigned char ca = static_cast<unsigned char>(*a++);
        unsigned char cb = static_cast<unsigned char>(*b++);
        if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == *b;
}

// One line per folder entry whose letter case differed from the game's request (e.g. archive/mac -> archive/Mac).
void log_case_resolved_once(const std::string& dir, const std::string& asked, const std::string& found) {
    static std::mutex s_mutex;
    static std::vector<std::string> s_seen;
    const std::string key = dir + "/" + found;
    {
        std::lock_guard lock(s_mutex);
        if (std::find(s_seen.begin(), s_seen.end(), key) != s_seen.end()) return;
        if (s_seen.size() >= 64) return;
        s_seen.push_back(key);
    }
    MLR_LOGW(kTag, "Path case: '%s' found as '%s' in '%s' (this storage tells letter case apart; macOS does not, "
             "and the game relies on that)", asked.c_str(), found.c_str(), dir.c_str());
}

// macOS volumes are case-insensitive by default and the game relies on it: it opens archive/mac/... while the install
// copied from a PC or a GOG download has archive/Mac. Android shared storage is case-insensitive on most phones but not
// on all (friend's Xiaomi, Android 16, log machlator_20261202_213057: archive/Mac with all 61 files present, yet
// archive/mac/content -> ENOENT and the game stopped itself 0.8 s after start).
//
// A path that does not exist as written is resolved one component at a time. A component that exists as written is kept
// without listing its folder; only a missing one is looked up, case-insensitively, among its folder's entries. Until
// 0.1.256 every folder from "/" down was listed, and an app may not list /storage/emulated, so the walk gave up there,
// long before the game folder, and returned the path unchanged.
std::string resolve_ci_path(const std::string& path) {
    if (path.empty() || ::access(path.c_str(), F_OK) == 0) {
        return path;
    }
    std::string out;
    out.reserve(path.size());
    bool is_abs = (!path.empty() && path[0] == '/');
    if (is_abs) out = "/";
    bool still_exists = true;

    size_t i = 0;
    while (i < path.size()) {
        while (i < path.size() && path[i] == '/') ++i;
        if (i >= path.size()) break;
        size_t j = i;
        while (j < path.size() && path[j] != '/') ++j;
        std::string tok = path.substr(i, j - i);
        i = j;

        if (!out.empty() && out.back() != '/') out.push_back('/');
        std::string matched = tok;
        if (still_exists && tok != "." && tok != "..") {
            struct stat st {};
            if (::lstat((out + tok).c_str(), &st) != 0) {
                // Not there as written: the folder's entry with the same name in another letter case, if any.
                const std::string dir_path = out.empty() ? std::string(".") : out;
                bool found = false;
                if (DIR* dir = ::opendir(dir_path.c_str())) {
                    while (struct dirent* de = ::readdir(dir)) {
                        if (ascii_ieq(de->d_name, tok.c_str())) {
                            matched = de->d_name;
                            found = true;
                            break;
                        }
                    }
                    ::closedir(dir);
                }
                if (found) {
                    std::string shown = dir_path;
                    if (shown.size() > 1 && shown.back() == '/') shown.pop_back();
                    log_case_resolved_once(shown, tok, matched);
                } else {
                    still_exists = false;
                }
            }
        }
        out += matched;
    }
    return out.empty() ? path : out;
}

bool is_nonempty_path(const char* p) {
    return p != nullptr && p[0] != '\0';
}

void ensure_user_parent_dirs(const std::string& mapped) {
    if (mapped.empty()) return;
    const std::string& user_dir = path_roots().user_dir;
    if (user_dir.empty() || mapped.rfind(user_dir, 0) != 0) return;
    std::error_code ec;
    const auto parent = std::filesystem::path(mapped).parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
    }
}

}  // namespace

std::string remap_darwin_path(const char* path) {
    if (!path) return "";
    std::string p(path);
    const PathRoots& roots = path_roots();  // no lock, no copies (see PathRoots)
    const std::string& bundle_dir = roots.bundle_dir;
    const std::string& user_dir = roots.user_dir;
    if (!user_dir.empty()) {
        if (p == "~" || p.rfind("~/", 0) == 0) {
            p = user_dir + "/home" + (p.size() > 1 ? p.substr(1) : "");
        } else if (p.rfind("/Users/", 0) == 0) {
            auto slash = p.find('/', 7);
            if (slash != std::string::npos) {
                p = user_dir + "/home" + p.substr(slash);
            }
        } else if (p.rfind("/Library/", 0) == 0) {
            p = user_dir + "/home" + p;
        } else if (p == "/tmp" || p.rfind("/tmp/", 0) == 0) {
            p = user_dir + p;
        } else if (p.rfind("/var/tmp/", 0) == 0) {
            p = user_dir + p.substr(4);
        }
    }
    // The game's own macOS install path (a profile names it, add_game_path_alias): up to 0.2.59 Cyberpunk 2077's was
    // written here in the core.
    if (!bundle_dir.empty() && p.size() > 14 && p.compare(0, 14, "/Applications/") == 0) {
        for (const std::string& a : roots.aliases) {
            if (p.compare(0, a.size(), a) == 0) {
                p = bundle_dir + "/" + p.substr(a.size());
                break;
            }
        }
    }
    auto ends_with_ci = [&](const char* suffix) {
        const size_t n = std::strlen(suffix);
        return p.size() > n && ascii_ieq(p.c_str() + p.size() - n, suffix);
    };
    // Game files the runtime serves changed copies of (set_game_file_override), e.g. the platform options.json of the
    // launcher's FSR 3 test. Most games have none: no lock then.
    if (g_file_override_n.load(std::memory_order_acquire) != 0) {
        std::lock_guard lock(g_path_mutex);
        for (auto& o : g_file_overrides) {
            if (!ends_with_ci(o.suffix.c_str())) continue;
            if (!o.logged) {
                o.logged = true;
                MLR_LOGI(kTag, "Game file override: '%s' served from '%s'", p.c_str(), o.host_path.c_str());
            }
            return o.host_path;
        }
    }
    // The game's bundle: answered from its table, without the file system (a missing file too).
    if (std::string real; bundle_lookup(p, &real) != InBundle::Unknown) return real;
    // A network game (runtime/vfs): its overlay's copy of a file wins over the mirror of the PC's folder.
    return vfs::map_path(resolve_ci_path(p));
}

void note_host_path_changed(const std::string& host) {
    bundle_changed(host);
}

extern "C" void darwin_note_opened_file(FILE* f, const char* host_path, const char* mode);  // darwin_crt.cpp
extern "C" void darwin_note_opened_fd(int fd, const char* host_path, bool writing);           // darwin_crt.cpp
extern "C" void darwin_note_fd_written(int fd, const void* data, size_t n);                  // darwin_crt.cpp
extern "C" void darwin_note_fd_closed(int fd);                                                // darwin_crt.cpp

// --- Exported Darwin C ABI wrappers ---

extern "C" int* darwin___error() {
    return &g_darwin_errno;
}

extern "C" int darwin_open_mode(const char* path, int oflag, int mode_arg) {
    mode_t mode = (oflag & kDarwinOCreat) ? static_cast<mode_t>(mode_arg) : 0;
    std::string mapped = remap_darwin_path(path);
    const bool net = vfs::active();
    if (!(oflag & kDarwinOCreat) && known_absent_in_bundle(mapped)) {
        errno = ENOENT;
        sync_darwin_errno_from_host();
        note_quiet_miss("open", path, mapped);
        return -1;
    }
    if ((oflag & (kDarwinOCreat | kDarwinOTrunc)) || (oflag & kDarwinOAccmode) != kDarwinORdonly) bundle_changed(mapped);
    vfs::OpenPlan plan;
    if (net) {
        // A network game: writes go to the overlay; a PC file's blocks arrive per read (registered below).
        plan = vfs::plan_open(mapped, open_flags_darwin_to_linux(oflag), true);
        if (plan.err != 0) {
            errno = plan.err;
            sync_darwin_errno_from_host();
            MLR_LOGW(kTag, "open failed: '%s' -> '%s': the PC did not deliver it (errno=%d)", path ? path : "",
                     mapped.c_str(), plan.err);
            return -1;
        }
        mapped = plan.path;
    }
    if (oflag & kDarwinOCreat) {
        ensure_user_parent_dirs(mapped);
    }
    int fd = guest_fd_adopt(::open(mapped.c_str(), open_flags_darwin_to_linux(oflag), mode));
    if (net && fd >= 0) {
        if (plan.file) {
            vfs::register_fd(fd, plan.file);
        } else {
            vfs::forget_fd(fd);
        }
    }
    if (fd < 0) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(path)) {
            MLR_LOGW(kTag, "open failed: '%s' -> '%s' (errno=%d)", path, mapped.c_str(), errno);
        }
    } else {
        // Once per path: the pak reader opens the same chunk files ~35 times a second.
        if (log_first_time(("open:" + mapped).c_str())) {
            MLR_LOGI(kTag, "open ok(%d): '%s' (logged once per path)", fd, mapped.c_str());
        }
        journal_open(mapped.c_str());
        darwin_note_opened_fd(fd, mapped.c_str(), (oflag & 3) != 0);  // O_WRONLY / O_RDWR: a log of the game's?
    }
    return fd;
}

extern "C" FILE* darwin_fopen(const char* path, const char* mode) {
    std::string mapped = remap_darwin_path(path);
    if (mode && mode[0] == 'r' && known_absent_in_bundle(mapped)) {
        errno = ENOENT;
        sync_darwin_errno_from_host();
        note_quiet_miss("fopen", path, mapped);
        return nullptr;
    }
    if (mode && (mode[0] != 'r' || std::strchr(mode, '+'))) bundle_changed(mapped);
    if (vfs::active() && mode) {
        // stdio reads past the darwin layer: a PC file is fetched whole first; writes go to the overlay.
        const bool plus = std::strchr(mode, '+') != nullptr;
        int lf = plus ? O_RDWR : O_RDONLY;
        if (std::strchr(mode, 'w')) lf = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
        if (std::strchr(mode, 'a')) lf = (plus ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
        const vfs::OpenPlan plan = vfs::plan_open(mapped, lf, false);
        if (plan.err != 0) {
            errno = plan.err;
            sync_darwin_errno_from_host();
            MLR_LOGW(kTag, "fopen failed: '%s' -> '%s': the PC did not deliver it", path ? path : "", mapped.c_str());
            return nullptr;
        }
        mapped = plan.path;
    }
    if (mode && (std::strchr(mode, 'w') != nullptr || std::strchr(mode, 'a') != nullptr)) {
        ensure_user_parent_dirs(mapped);
    }
    FILE* f = std::fopen(mapped.c_str(), mode);
    if (!f) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(path)) {
            MLR_LOGW(kTag, "fopen failed: '%s' -> '%s' (mode=%s, errno=%d)",
                     path, mapped.c_str(), mode ? mode : "", errno);
        }
    } else {
        MLR_LOGI(kTag, "fopen ok: '%s' (%s)", mapped.c_str(), mode ? mode : "");
        guest_fd_stdio_seen(::fileno(f));  // the game's FILE: its descriptor is not a closed number of the game's
        darwin_note_opened_file(f, mapped.c_str(), mode);  // darwin_crt.cpp: the game's own log is copied
    }
    return f;
}

extern "C" int darwin_open(const char* path, int oflag, ...) {
    int mode = 0;
    if (oflag & kDarwinOCreat) {
        va_list ap;
        va_start(ap, oflag);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    return darwin_open_mode(path, oflag, mode);
}

// Diagnostic only (defined with the descriptor table below): a read/pread on a number the game already closed, or one
// that ends in EBADF. Frostpunk 2 0.1.92: SIGSEGV in 'IoDispatcher' (a request completed twice) next to refused
// closes from the engine's file-handle cache (vm 0x10075d1c0), which evicts handles from several threads; this shows
// whether a read in flight loses its descriptor. Behaviour is unchanged. Caller = game call site (_read/_pread are
// registered directly).
void guest_fd_note_io(const char* call, int fd, ssize_t r, int host_errno, const void* caller);

// Descriptor I/O as on Darwin (defined with the descriptor table below). guest_fd_io_begin: false (EBADF set, logged)
// for a number the game already closed -- since 0.1.95 the call no longer reaches the kernel, where the number may
// belong to another file by now. Otherwise the I/O is counted as in flight until guest_fd_io_end, and a close() of the
// number from another thread meanwhile is completed by the last guest_fd_io_end (XNU drains a descriptor's in-flight
// I/O before it releases the number). Frostpunk 2 0.1.95: the engine's file-handle cache closed descriptors that
// other threads were reading ("read(747) on a descriptor that is already closed by the game: result 772").
bool guest_fd_io_begin(int fd, const char* call, const void* caller);
void guest_fd_io_end(int fd);

namespace {
std::string fd_host_path(int fd);  // defined with the fcntl helpers below

// --- File I/O journal (write_file_io_report) ---
// What happened to the game's files, for the end of a run and for a crash report: failed reads (errno, offset, size),
// short reads of regular files, and the files opened last. Fixed arrays only: the crash handler reads them without
// allocating (a record being written meanwhile may show torn; it is a diagnostic). Nothing is logged on the usual path.
constexpr int kJournalPath = 200;
struct IoRec {
    char call[8];
    int err;          // errno, 0 for a short read
    long long off;    // -1: read() at the current position
    long long req;
    long long got;    // bytes the call returned (or after continuing a short read)
    char path[kJournalPath];
};
constexpr int kIoRecs = 12;
IoRec g_io_recs[kIoRecs];
std::atomic<uint32_t> g_io_errors{0};   // failed reads
std::atomic<uint32_t> g_io_shorts{0};   // short reads of regular files
constexpr int kErrFiles = 64;
std::atomic<uint64_t> g_err_file_hash[kErrFiles];  // distinct files with an error or a short read (FNV-1a of the path)
std::atomic<uint32_t> g_err_files{0};
constexpr int kOpens = 10;
char g_opens[kOpens][kJournalPath];
char g_last_err_path[kJournalPath];
std::atomic<uint32_t> g_open_seq{0};

uint64_t fnv1a(const char* s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; ++s) h = (h ^ static_cast<uint8_t>(*s)) * 1099511628211ULL;
    return h;
}

void copy_path(char* dst, const char* src) {
    // The tail of a long path is what names the file.
    const size_t len = std::strlen(src);
    const char* from = len >= kJournalPath ? src + (len - (kJournalPath - 4)) : src;
    std::snprintf(dst, kJournalPath, "%s%s", from != src ? "..." : "", from);
}

void journal_io(const char* call, int fd, int err, long long off, long long req, long long got) {
    const uint32_t n = (err != 0 ? g_io_errors : g_io_shorts).fetch_add(1, std::memory_order_relaxed) + 1;
    const std::string path = fd_host_path(fd);
    const uint64_t h = fnv1a(path.c_str());
    bool known = false;
    const uint32_t files = std::min<uint32_t>(g_err_files.load(std::memory_order_relaxed), kErrFiles);
    for (uint32_t i = 0; i < files && !known; ++i) known = g_err_file_hash[i].load(std::memory_order_relaxed) == h;
    if (!known) {
        const uint32_t slot = g_err_files.fetch_add(1, std::memory_order_relaxed);
        if (slot < kErrFiles) g_err_file_hash[slot].store(h, std::memory_order_relaxed);
    }
    static std::atomic<uint32_t> s_rec{0};
    IoRec& rec = g_io_recs[s_rec.fetch_add(1, std::memory_order_relaxed) % kIoRecs];
    std::snprintf(rec.call, sizeof(rec.call), "%s", call);
    rec.err = err;
    rec.off = off;
    rec.req = req;
    rec.got = got;
    copy_path(rec.path, path.empty() ? "?" : path.c_str());
    if (err != 0) copy_path(g_last_err_path, rec.path);
    // In the log as it happens too (first 16 of each kind, then every 1024th).
    if (n <= 16 || (n % 1024) == 0) {
        if (err != 0) {
            MLR_LOGW(kTag, "%s failed (#%u): errno %d (%s) on '%s', offset %lld, %lld bytes asked", call, n, err,
                     std::strerror(err), rec.path, off, req);
        } else {
            MLR_LOGW(kTag, "%s short read (#%u) on a regular file '%s': offset %lld, %lld bytes asked, %lld returned "
                     "at first; continued", call, n, rec.path, off, req, got);
        }
    }
}

}  // namespace

// Every successful open of a regular file the game makes (darwin_open_mode): the last kOpens paths for a crash report.
void journal_open(const char* path) {
    if (!path || !*path) return;
    const uint32_t last = g_open_seq.load(std::memory_order_relaxed);
    if (last > 0 && std::strncmp(g_opens[(last - 1) % kOpens], path, kJournalPath - 1) == 0) return;  // same file again
    const uint32_t i = g_open_seq.fetch_add(1, std::memory_order_relaxed);
    copy_path(g_opens[i % kOpens], path);
}

void write_file_io_report(void (*emit)(const char*), bool details) {
    if (!emit) return;
    char line[400];
    const uint32_t errs = g_io_errors.load(std::memory_order_relaxed);
    const uint32_t shorts = g_io_shorts.load(std::memory_order_relaxed);
    const uint32_t files = g_err_files.load(std::memory_order_relaxed);
    std::snprintf(line, sizeof(line), "File reads: %u failed, %u short (continued) in %u file(s)%s\n", errs, shorts,
                  files, errs + shorts == 0 ? " - no file read problem was seen" : "");
    emit(line);
    if (!details) return;
    const uint32_t recs = std::min<uint32_t>(errs + shorts, kIoRecs);
    if (recs > 0) {
        emit("  Last read problems (call, file, error, offset, requested, read):\n");
        for (uint32_t i = 0; i < recs; ++i) {
            const IoRec& r = g_io_recs[i];
            if (r.err) {
                std::snprintf(line, sizeof(line), "    %s '%s': errno %d (%s), offset %lld, %lld bytes asked, %lld read\n",
                              r.call, r.path, r.err, std::strerror(r.err), r.off, r.req, r.got);
            } else {
                std::snprintf(line, sizeof(line), "    %s '%s': short read, offset %lld, %lld bytes asked, %lld read\n",
                              r.call, r.path, r.off, r.req, r.got);
            }
            emit(line);
        }
    }
    const uint32_t opens = g_open_seq.load(std::memory_order_relaxed);
    if (opens > 0) {
        emit("  Files the game opened last (oldest first):\n");
        const uint32_t n = std::min<uint32_t>(opens, kOpens);
        for (uint32_t k = opens - n; k < opens; ++k) {
            std::snprintf(line, sizeof(line), "    %s\n", g_opens[k % kOpens]);
            emit(line);
        }
    }
    if (errs > 0) {
        // The most recent failed read names the file most likely at fault.
        std::snprintf(line, sizeof(line), "  Likely cause: a damaged or unreadable game file: %s. Copy this file "
                      "again.\n", g_last_err_path[0] ? g_last_err_path : "?");
        emit(line);
    } else if (shorts > 0) {
        emit("  Short reads were seen and continued (storage returned less than asked); no read failed.\n");
    } else {
        emit("  No file read errors were seen: the files the game read came back whole (not a sign of a damaged "
             "file, though a file with wrong contents reads without errors).\n");
    }
}

// A short read of a regular file, continued to the full count (or end of file / an error). XNU gives a read of a local
// regular file the whole count unless it hits the end; Android's shared storage (/storage/emulated, FUSE) may return
// less, and a game that reads its archives with one pread takes a short result as a damaged file (2026-12-07: several
// players with "Not all Gathered Resources were loaded!" in Cyberpunk 2077, archives on /storage/emulated). Pipes and
// sockets keep the short result (fstat; only after a short read, so the usual path costs nothing). `off` < 0: read().
ssize_t complete_short_read(int fd, void* buf, size_t n, ssize_t r, int64_t off, const void* caller) {
    if (r <= 0 || static_cast<size_t>(r) >= n) return r;
    struct stat st {};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) return r;
    const ssize_t first = r;
    int rounds = 0;
    while (static_cast<size_t>(r) < n && rounds < 64) {
        auto* p = static_cast<uint8_t*>(buf) + r;
        const ssize_t k = off >= 0 ? ::pread(fd, p, n - static_cast<size_t>(r), off + r)
                                   : ::read(fd, p, n - static_cast<size_t>(r));
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) break;  // end of file, or an error after some bytes: the bytes so far, as XNU returns them
        r += k;
        ++rounds;
    }
    // A short read that ends at the end of the file is the usual answer there, not a storage problem.
    long long start = off;
    if (start < 0) {  // read(): where it started, from the position after it
        const off_t cur = ::lseek(fd, 0, SEEK_CUR);
        start = cur >= 0 ? static_cast<long long>(cur) - r : static_cast<long long>(st.st_size);
    }
    if (start + first < static_cast<long long>(st.st_size)) {
        const int saved = errno;
        journal_io(off >= 0 ? "pread" : "read", fd, 0, static_cast<long long>(off), static_cast<long long>(n),
                   static_cast<long long>(first));
        errno = saved;
    }
    (void)caller;
    (void)rounds;
    return r;
}

// A failed read (not EBADF, which guest_fd_note_io names, nor EAGAIN / EINTR, which callers retry): into the journal.
void journal_failed_read(const char* call, int fd, ssize_t r, int host_errno, int64_t off, size_t n) {
    if (r >= 0 || host_errno == EBADF || host_errno == EAGAIN || host_errno == EINTR) return;
    journal_io(call, fd, host_errno, static_cast<long long>(off), static_cast<long long>(n), -1);
}

extern "C" ssize_t darwin_read(int fd, void* buf, size_t n) {
    const void* caller = __builtin_return_address(0);
    if (!guest_fd_io_begin(fd, "read", caller)) return -1;
    ssize_t r = 0;
    if (!vfs::active() || !vfs::read_fd(fd, buf, n, r)) r = complete_short_read(fd, buf, n, ::read(fd, buf, n), -1, caller);
    const int host_errno = r < 0 ? errno : 0;
    journal_failed_read("read", fd, r, host_errno, -1, n);
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
    }
    guest_fd_note_io("read", fd, r, host_errno, caller);
    return r;
}

extern "C" ssize_t darwin_write(int fd, const void* buf, size_t n) {
    if ((fd == 1 || fd == 2) && buf && n > 0) {
        MLR_LOGI(kTag, "write(fd=%d, len=%zu): %.*s", fd, n, static_cast<int>(n > 200 ? 200 : n), static_cast<const char*>(buf));
    }
    if (!guest_fd_io_begin(fd, "write", __builtin_return_address(0))) return -1;
    ssize_t r = ::write(fd, buf, n);
    const int host_errno = errno;
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
    } else if (r > 0) {
        darwin_note_fd_written(fd, buf, static_cast<size_t>(r));  // the game's own log: copied into ours
    }
    return r;
}

extern "C" ssize_t darwin_pread(int fd, void* buf, size_t n, off_t off) {
    const void* caller = __builtin_return_address(0);
    if (!guest_fd_io_begin(fd, "pread", caller)) return -1;
    ssize_t r = 0;
    if (!vfs::active() || !vfs::pread_fd(fd, buf, n, off, r)) {
        r = complete_short_read(fd, buf, n, ::pread(fd, buf, n, off), off, caller);
    }
    const int host_errno = r < 0 ? errno : 0;
    journal_failed_read("pread", fd, r, host_errno, off, n);
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
    }
    guest_fd_note_io("pread", fd, r, host_errno, caller);
    return r;
}

extern "C" ssize_t darwin_pwrite(int fd, const void* buf, size_t n, off_t off) {
    if (!guest_fd_io_begin(fd, "pwrite", __builtin_return_address(0))) return -1;
    ssize_t r = ::pwrite(fd, buf, n, off);
    const int host_errno = errno;
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
    } else if (r > 0) {
        darwin_note_fd_written(fd, buf, static_cast<size_t>(r));  // a log of the game's written at its end
    }
    return r;
}

extern "C" off_t darwin_lseek(int fd, off_t off, int whence) {
    if (!guest_fd_io_begin(fd, "lseek", __builtin_return_address(0))) return -1;
    off_t r = ::lseek(fd, off, whence);
    const int host_errno = errno;
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
    }
    return r;
}

extern "C" int darwin_stat(const char* path, DarwinStat* out) {
    if (!out) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    struct stat st{};
    std::string mapped = remap_darwin_path(path);
    if (known_absent_in_bundle(mapped)) {
        errno = ENOENT;
        sync_darwin_errno_from_host();
        note_quiet_miss("stat", path, mapped);
        return -1;
    }
    if (bundle_cached_stat(mapped, st)) {
        convert_stat(st, out);
        return 0;
    }
    int r = ::stat(mapped.c_str(), &st);
    if (r < 0) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(path)) note_quiet_miss("stat", path, mapped);
        return r;
    }
    bundle_note_stat(mapped, st);
    // Civilization VI stats 27,000 files before its menu: only the first ones are logged.
    static std::atomic<uint32_t> s_logged{0};
    if (s_logged.load(std::memory_order_relaxed) < 500 && log_first_time(("stat:" + mapped).c_str())) {
        const bool last = s_logged.fetch_add(1, std::memory_order_relaxed) + 1 >= 500;
        MLR_LOGI(kTag, "stat ok: '%s' (logged once per path)%s", mapped.c_str(), last ? " | further ones are not logged" : "");
    }
    convert_stat(st, out);
    return 0;
}

extern "C" int darwin_lstat(const char* path, DarwinStat* out) {
    if (!out) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    struct stat st{};
    std::string mapped = remap_darwin_path(path);
    if (known_absent_in_bundle(mapped)) {
        errno = ENOENT;
        sync_darwin_errno_from_host();
        note_quiet_miss("lstat", path, mapped);
        return -1;
    }
    int r = ::lstat(mapped.c_str(), &st);
    if (r < 0) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(path)) note_quiet_miss("lstat", path, mapped);
        return r;
    }
    if (log_first_time(("lstat:" + mapped).c_str())) MLR_LOGI(kTag, "lstat ok: '%s' (logged once per path)", mapped.c_str());
    convert_stat(st, out);
    return 0;
}

extern "C" int darwin_fstat(int fd, DarwinStat* out) {
    if (!out) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    struct stat st{};
    if (!guest_fd_io_begin(fd, "fstat", __builtin_return_address(0))) return -1;
    int r = ::fstat(fd, &st);
    const int host_errno = errno;
    guest_fd_io_end(fd);
    if (r < 0) {
        errno = host_errno;
        sync_darwin_errno_from_host();
        return r;
    }
    convert_stat(st, out);
    return 0;
}

extern "C" int darwin_fstatat(int dirfd, const char* path, DarwinStat* out, int flags) {
    if (!out || !path) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    // Darwin AT_FDCWD is -2; Linux AT_FDCWD is -100. Darwin AT_SYMLINK_NOFOLLOW is 0x20; Linux is 0x100.
    const int host_dirfd = (dirfd == -2) ? AT_FDCWD : dirfd;
    const int host_flags = (flags & 0x0020) ? AT_SYMLINK_NOFOLLOW : 0;
    std::string mapped;
    const char* target = path;
    if (host_dirfd == AT_FDCWD || path[0] == '/') {
        mapped = remap_darwin_path(path);
        target = mapped.c_str();
    }
    struct stat st {};
    const int r = ::fstatat(host_dirfd, target, &st, host_flags);
    if (r < 0) {
        sync_darwin_errno_from_host();
        return r;
    }
    convert_stat(st, out);
    return 0;
}

extern "C" int darwin_access(const char* path, int mode) {
    std::string mapped = remap_darwin_path(path);
    if (known_absent_in_bundle(mapped)) {
        errno = ENOENT;
        sync_darwin_errno_from_host();
        note_quiet_miss("access", path, mapped);
        return -1;
    }
    if (mode == F_OK && bundle_lookup(mapped, nullptr) == InBundle::Present) return 0;
    int r = ::access(mapped.c_str(), mode);
    if (r < 0) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(path)) note_quiet_miss("access", path, mapped);
    }
    return r;
}

extern "C" int darwin_mkdir(const char* path, mode_t mode) {
    std::string mapped = remap_darwin_path(path);
    ensure_user_parent_dirs(mapped);
    bundle_changed(mapped);
    if (vfs::active()) vfs::prepare_create(mapped);
    int r = ::mkdir(mapped.c_str(), mode);
    if (r < 0) {
        sync_darwin_errno_from_host();
        if (errno != EEXIST && is_nonempty_path(path)) {
            MLR_LOGW(kTag, "mkdir failed: '%s' -> '%s' (errno=%d)", path, mapped.c_str(), errno);
        }
    } else {
        MLR_LOGI(kTag, "mkdir ok: '%s'", mapped.c_str());
    }
    return r;
}

namespace {
// A network game's folder: the overlay takes the change (vfs::remove_path / rename_paths). True when handled.
bool net_fs_result(bool handled, int err, int& r) {
    if (!handled) return false;
    r = err == 0 ? 0 : -1;
    if (err != 0) {
        errno = err;
        sync_darwin_errno_from_host();
    }
    return true;
}
}  // namespace

extern "C" int darwin_unlink(const char* path) {
    std::string mapped = remap_darwin_path(path);
    int r = 0, err = 0;
    bundle_changed(mapped, true);
    if (vfs::active() && net_fs_result(vfs::remove_path(mapped, false, err), err, r)) return r;
    r = ::unlink(mapped.c_str());
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_rmdir(const char* path) {
    std::string mapped = remap_darwin_path(path);
    int r = 0, err = 0;
    bundle_changed(mapped, true);
    if (vfs::active() && net_fs_result(vfs::remove_path(mapped, true, err), err, r)) return r;
    r = ::rmdir(mapped.c_str());
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_rename(const char* oldp, const char* newp) {
    std::string m1 = remap_darwin_path(oldp);
    std::string m2 = remap_darwin_path(newp);
    bundle_changed(m1, true);
    bundle_changed(m2, true);
    int r = 0, err = 0;
    if (vfs::active() && net_fs_result(vfs::rename_paths(m1, m2, err), err, r)) return r;
    r = ::rename(m1.c_str(), m2.c_str());
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_chmod(const char* path, mode_t mode) {
    std::string mapped = remap_darwin_path(path);
    if (vfs::active()) mapped = vfs::writable_path(mapped);
    bundle_changed(mapped);
    int r = ::chmod(mapped.c_str(), mode);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

// fchmodat: the path remapped as chmod's; Darwin's AT_FDCWD (-2) and AT_SYMLINK_NOFOLLOW (0x20) converted as in
// darwin_fstatat. Imported by GOG Galaxy's libGalaxy.dylib (Hollow Knight: Silksong, log 2026-12-13 013343).
extern "C" int darwin_fchmodat(int dirfd, const char* path, mode_t mode, int flags) {
    if (!path) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    const int host_dirfd = (dirfd == -2) ? AT_FDCWD : dirfd;
    const int host_flags = (flags & 0x0020) ? AT_SYMLINK_NOFOLLOW : 0;
    std::string mapped;
    const char* target = path;
    if (host_dirfd == AT_FDCWD || path[0] == '/') {
        mapped = remap_darwin_path(path);
        if (vfs::active()) mapped = vfs::writable_path(mapped);
        bundle_changed(mapped);
        target = mapped.c_str();
    }
    const int r = ::fchmodat(host_dirfd, target, mode, host_flags);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_fsync(int fd) {
    int r = ::fsync(fd);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_ftruncate(int fd, off_t length) {
    int r = ::ftruncate(fd, length);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_truncate(const char* path, off_t length) {
    std::string mapped = remap_darwin_path(path);
    if (vfs::active()) mapped = vfs::writable_path(mapped);
    bundle_changed(mapped);
    int r = ::truncate(mapped.c_str(), length);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" char* darwin_realpath(const char* path, char* resolved) {
    std::string mapped = remap_darwin_path(path);
    char* r = ::realpath(mapped.c_str(), resolved);
    if (!r) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "realpath failed: '%s' -> '%s' (errno=%d)", path ? path : "", mapped.c_str(), errno);
    } else {
        // A network game: a file of its overlay is shown at its place in the game folder.
        if (vfs::active()) {
            const std::string v = vfs::virtualize(r);
            if (v != r) {
                if (resolved) {
                    if (v.size() < 1024) std::memcpy(resolved, v.c_str(), v.size() + 1);  // Darwin PATH_MAX
                } else {
                    std::free(r);
                    r = ::strdup(v.c_str());
                }
            }
        }
        MLR_LOGI(kTag, "realpath ok: '%s' -> '%s'", path ? path : "", r);
    }
    return r;
}

namespace {

// Darwin <sys/fcntl.h> commands that differ from Linux or do not exist there.
constexpr int kDarwinFRdAdvise = 44;
constexpr int kDarwinFRdAhead = 45;
constexpr int kDarwinFNoCache = 48;
constexpr int kDarwinFGetPath = 50;
constexpr int kDarwinFFullFsync = 51;
constexpr int kDarwinFDupFdCloexec = 67;
constexpr int kDarwinFBarrierFsync = 85;
constexpr size_t kDarwinMaxPathLen = 1024;  // MAXPATHLEN: F_GETPATH's buffer size

struct DarwinRadvisory {  // struct radvisory (F_RDADVISE)
    int64_t ra_offset;
    int32_t ra_count;
};

// One bit per fcntl command value (values >= 127 share the last bit): first use of a command is logged once.
std::atomic<uint64_t> g_fcntl_cmd_logged[2];

bool first_fcntl_use(int cmd) {
    const unsigned idx = (cmd >= 0 && cmd < 127) ? static_cast<unsigned>(cmd) : 127u;
    const uint64_t bit = 1ull << (idx & 63u);
    return (g_fcntl_cmd_logged[idx >> 6].fetch_or(bit, std::memory_order_relaxed) & bit) == 0;
}

std::string fd_host_path(int fd) {
    char link[32];
    std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
    char buf[4096];
    ssize_t n = ::readlink(link, buf, sizeof(buf) - 1);
    if (n < 0) return {};
    return std::string(buf, static_cast<size_t>(n));
}

std::atomic<uint64_t> g_fadvise_failure_logged;  // bit per fcntl command (all users are < 64)

// posix_fadvise() returns an error number instead of setting errno. A bad descriptor fails as on Darwin; anything
// else (a pipe, a file system without advice support) only loses the hint and is logged.
int apply_fadvise(int fd, int cmd, off_t offset, off_t len, int advice) {
    const int err = ::posix_fadvise(fd, offset, len, advice);
    if (err == 0) return 0;
    if (err == EBADF) {
        g_darwin_errno = kDarwinEBADF;
        return -1;
    }
    const uint64_t bit = 1ull << (static_cast<unsigned>(cmd) & 63u);
    if ((g_fadvise_failure_logged.fetch_or(bit, std::memory_order_relaxed) & bit) == 0) {
        MLR_LOGW(kTag, "fcntl cmd=%d: posix_fadvise(advice=%d) on fd=%d failed (%s); hint ignored (logged once)", cmd,
                 advice, fd, ::strerror(err));
    }
    return 0;
}

}  // namespace

// --- Descriptors the game owns ---
// The game shares one descriptor table with Android (binder, AAudio, Vulkan, files that libraries hold in a unique_fd).
// A game close() of a number it no longer holds (a double close, or a stale handle whose number has since been reused)
// would close Android's descriptor; fdsan aborts the process when that one has an owner. Frostpunk 2 0.1.86: close(1514)
// from the engine's file-handle cache (vm 0x10075d1bc, after flock(fd, LOCK_UN|LOCK_NB)) on a number owned by a
// unique_fd, SIGABRT in 'Background Work'. On Darwin closing a descriptor the process does not hold is EBADF. So every
// shim that hands the game a descriptor marks it here (guest_fd_adopt), and close() closes only those; for any other
// number it answers EBADF without touching the descriptor and logs the case.
namespace {

constexpr int kGuestFdSlots = 1 << 16;
enum : uint8_t {
    kFdNotGame = 0,   // never handed to the game by a shim
    kFdGame = 1,      // the game's: close() closes it
    kFdClosed = 2,    // the game closed it (g_fd_closed_by says where)
    kFdToStdio = 3,   // given to fdopen(): fclose() closes it, a close() would leave the FILE dangling
    kFdStale = 4,     // only in log lines: marked as the game's, but an Android owner holds the number now
};
std::atomic<uint8_t> g_fd_state[kGuestFdSlots];
std::atomic<uint64_t> g_fd_closed_by[kGuestFdSlots];  // game vm address of the close(), 0 = outside the executable
std::atomic<uint32_t> g_fd_refused{0};
std::atomic<bool> g_fd_high_logged{false};

// I/O in flight per descriptor (guest_fd_io_begin / guest_fd_io_end) and a close() waiting for it. On Darwin a close()
// while another thread reads the descriptor does not release the number before that read returns (XNU drains the
// file's I/O count first), and a read that starts after the close() fails with EBADF. Bionic releases the number at
// once: the next open(), the game's or Android's, gets it while the old read is still running, and a read that starts
// after the close() reads whatever file holds the number now. Frostpunk 2 0.1.95: the engine's file-handle cache
// (FFileHandleApple, a per-thread table of 192 open handles that evicts the oldest) closed descriptors other threads
// were reading: "read(747) on a descriptor that is already closed by the game (#1): result 772", followed by reads of
// 961 / 962 / 1695 that the kernel answered with EBADF only because the number happened to be free.
// Guarded by g_fd_io_mtx[fd % kFdIoStripes].
struct FdIo {
    uint16_t inflight = 0;
    bool close_pending = false;  // the game closed it while I/O was in flight: the last guest_fd_io_end releases it
};
constexpr int kFdIoStripes = 64;
FdIo g_fd_io[kGuestFdSlots];
std::mutex g_fd_io_mtx[kFdIoStripes];
std::atomic<uint32_t> g_fd_deferred_closes{0};

// A number the game closed is not handed out again at once: its file is released (dup3 of /dev/null over it, which
// closes the file as close() would), and the number itself is held for a while (kFdQuarantineNs, at most
// kFdQuarantineMax numbers). A stale handle of the game that reads it meanwhile gets EBADF from guest_fd_io_begin, as
// on Darwin, instead of the bytes of a file opened later under the same number. Guarded by g_fdq_mtx.
constexpr size_t kFdQuarantineMax = 256;
constexpr int64_t kFdQuarantineNs = 3'000'000'000LL;
std::mutex g_fdq_mtx;
std::array<std::pair<int, int64_t>, kFdQuarantineMax> g_fdq{};  // ring: number, time it was closed
size_t g_fdq_head = 0, g_fdq_size = 0;
int g_fd_null = -2;  // /dev/null, opened at the first close (-1: could not be opened, numbers are released at once)
std::atomic<uint64_t> g_fdq_held{0};
std::atomic<bool> g_fdq_fail_logged{false};

int64_t fd_now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

// Releases the game's descriptor `fd` (its close() was accepted and no I/O of it is in flight). Returns close()'s result.
int release_game_fd(int fd) {
    if (vfs::active()) vfs::forget_fd(fd);  // before the number can be reused
    if (fd >= 0 && fd < kGuestFdSlots) {
        std::vector<int> expired;
        bool held = false;
        {
            std::lock_guard lock(g_fdq_mtx);
            if (g_fd_null == -2) g_fd_null = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (g_fd_null >= 0 && ::dup3(g_fd_null, fd, O_CLOEXEC) == fd) {
                held = true;
                const int64_t now = fd_now_ns();
                while (g_fdq_size > 0 && (g_fdq_size == kFdQuarantineMax ||
                                          now - g_fdq[g_fdq_head].second >= kFdQuarantineNs)) {
                    expired.push_back(g_fdq[g_fdq_head].first);
                    g_fdq_head = (g_fdq_head + 1) % kFdQuarantineMax;
                    --g_fdq_size;
                }
                g_fdq[(g_fdq_head + g_fdq_size) % kFdQuarantineMax] = {fd, now};
                ++g_fdq_size;
            }
        }
        for (int old : expired) {
            if (old >= 0) ::close(old);  // still the /dev/null copy: nothing else could have taken the number
        }
        if (held) {
            g_fdq_held.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        if (!g_fdq_fail_logged.exchange(true)) {
            const int saved = errno;
            MLR_LOGW(kTag, "close(%d): the number cannot be held back (/dev/null fd %d, errno %d): numbers the game "
                     "closes are reused at once (logged once)", fd, g_fd_null, saved);
            errno = saved;
        }
    }
    return ::close(fd);
}

// Takes `fd` out of the quarantine (the game's dup2 onto it replaces the /dev/null copy). True if it was there.
bool fd_quarantine_take(int fd) {
    std::lock_guard lock(g_fdq_mtx);
    for (size_t i = 0; i < g_fdq_size; ++i) {
        auto& e = g_fdq[(g_fdq_head + i) % kFdQuarantineMax];
        if (e.first != fd) continue;
        e.first = -1;  // dropped from the ring when it expires (close(-1) is a harmless EBADF)
        return true;
    }
    return false;
}

uint64_t fd_owner_tag(int fd) {
#if defined(__ANDROID__)
    return android_fdsan_get_owner_tag(fd);
#else
    (void)fd;
    return 0;
#endif
}

const char* fd_owner_kind(uint64_t tag) {
#if defined(__ANDROID__)
    return tag ? android_fdsan_get_tag_type(tag) : "no fdsan owner";
#else
    (void)tag;
    return "no fdsan owner";
#endif
}

const char* fd_state_name(uint8_t st) {
    switch (st) {
        case kFdGame: return "the game's";
        case kFdClosed: return "already closed by the game";
        case kFdToStdio: return "given to fdopen (fclose closes it)";
        case kFdStale: return "marked as the game's, but was closed past close() and the number reused";
        default: return "never handed to the game by a shim";
    }
}

// EBADF as Darwin answers for a descriptor the process does not hold. Logged: the first 64, then every 256th.
int refuse_guest_fd(const char* call, int fd, uint8_t st, const void* caller) {
    const uint32_t n = g_fd_refused.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 64 || (n % 256) == 0) {
        const uint64_t tag = fd_owner_tag(fd);
        const uint64_t closed_at = (fd >= 0 && fd < kGuestFdSlots) ? g_fd_closed_by[fd].load() : 0;
        char tname[32] = "?";
        pthread_getname_np(pthread_self(), tname, sizeof(tname));
        const std::string path = fd >= 0 ? fd_host_path(fd) : std::string();
        MLR_LOGW(kTag,
                 "%s(%d) refused with EBADF (#%u): the descriptor is %s%s (previous close at game vm 0x%llx); now: %s "
                 "(%s, tag 0x%llx) '%s' | caller game vm 0x%llx (%p) thread '%s'",
                 call, fd, n, fd_state_name(st), st == kFdClosed ? ", a double close or a stale handle" : "",
                 static_cast<unsigned long long>(closed_at), path.empty() ? "not open" : "open",
                 fd_owner_kind(tag), static_cast<unsigned long long>(tag), path.c_str(),
                 static_cast<unsigned long long>(objc::game_vm_address(caller)), caller, tname);
    }
    g_darwin_errno = kDarwinEBADF;
    return -1;
}

}  // namespace

int guest_fd_adopt(int fd) {
    if (fd < 0) return fd;
    if (fd < kGuestFdSlots) {
        g_fd_closed_by[fd].store(0, std::memory_order_relaxed);
        g_fd_state[fd].store(kFdGame, std::memory_order_release);
    } else if (!g_fd_high_logged.exchange(true)) {
        const int saved = errno;
        MLR_LOGW(kTag, "descriptor %d is past the ownership table (%d): close() of such numbers is checked only "
                 "against fdsan (logged once)", fd, kGuestFdSlots);
        errno = saved;
    }
    return fd;
}

void guest_fd_to_stdio(int fd) {
    if (fd >= 0 && fd < kGuestFdSlots) g_fd_state[fd].store(kFdToStdio, std::memory_order_release);
}

void guest_fd_stdio_seen(int fd) {
    if (fd < 0 || fd >= kGuestFdSlots) return;
    uint8_t st = kFdClosed;
    g_fd_state[fd].compare_exchange_strong(st, kFdToStdio, std::memory_order_acq_rel);
}

bool guest_fd_io_begin(int fd, const char* call, const void* caller) {
    if (fd < 0 || fd >= kGuestFdSlots) return true;  // the kernel answers a negative number; no table above
    {
        std::lock_guard lock(g_fd_io_mtx[fd % kFdIoStripes]);
        const uint8_t st = g_fd_state[fd].load(std::memory_order_acquire);
        if (st != kFdClosed) {
            ++g_fd_io[fd].inflight;
            return true;
        }
    }
    // Closed by the game and not handed to it again: on Darwin EBADF. The number may be held back (/dev/null), free,
    // or Android's by now; none of them is the game's file.
    refuse_guest_fd(call, fd, kFdClosed, caller);
    return false;
}

void guest_fd_io_end(int fd) {
    if (fd < 0 || fd >= kGuestFdSlots) return;
    bool release = false;
    {
        std::lock_guard lock(g_fd_io_mtx[fd % kFdIoStripes]);
        FdIo& io = g_fd_io[fd];
        if (io.inflight > 0) --io.inflight;
        if (io.inflight == 0 && io.close_pending) {
            io.close_pending = false;
            release = true;
        }
    }
    if (release) {
        const int saved = errno;
        release_game_fd(fd);  // the game's close() returned already; an error of the real close has no one to go to
        errno = saved;
    }
}

namespace {
std::atomic<uint32_t> g_fd_io_noted{0};
}  // namespace

// Since 0.1.95 a closed number never reaches the kernel (guest_fd_io_begin), so what is left to report is the kernel
// answering EBADF for a number the table holds as open.
void guest_fd_note_io(const char* call, int fd, ssize_t r, int host_errno, const void* caller) {
    if (fd < 0 || fd >= kGuestFdSlots) return;
    const bool bad = r < 0 && host_errno == EBADF;
    if (!bad) return;  // the usual path
    const uint8_t st = g_fd_state[fd].load(std::memory_order_relaxed);
    const uint32_t n = g_fd_io_noted.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n > 64 && (n % 256) != 0) return;
    const int saved = errno;
    const uint64_t closed_at = g_fd_closed_by[fd].load(std::memory_order_relaxed);
    const uint64_t tag = fd_owner_tag(fd);
    char tname[32] = "?";
    pthread_getname_np(pthread_self(), tname, sizeof(tname));
    const std::string path = fd_host_path(fd);
    MLR_LOGW(kTag,
             "%s(%d) on a descriptor that is %s (#%u): result %zd errno %d, previous close at game vm 0x%llx; now: %s "
             "(%s, tag 0x%llx) '%s' | caller game vm 0x%llx thread '%s'",
             call, fd, fd_state_name(st), n, r, host_errno, static_cast<unsigned long long>(closed_at),
             path.empty() ? "not open" : "open", fd_owner_kind(tag), static_cast<unsigned long long>(tag),
             path.c_str(), static_cast<unsigned long long>(objc::game_vm_address(caller)), tname);
    errno = saved;
}

bool guest_fd_check_replace(int to, const void* caller) {
    if (to < 0) return true;  // dup2 itself answers EBADF
    if (to >= kGuestFdSlots) {
        if (fd_owner_tag(to) == 0) return true;
        refuse_guest_fd("dup2", to, kFdNotGame, caller);
        return false;
    }
    const uint8_t st = g_fd_state[to].load(std::memory_order_acquire);
    if (st == kFdGame) return true;
    // A number the game closed that is held back (release_game_fd): only the /dev/null copy is replaced, as dup2 onto a
    // free number on Darwin.
    if (st == kFdClosed && fd_quarantine_take(to)) return true;
    // A number the game does not hold that is open now belongs to Android: dup2 would close it silently.
    if (::fcntl(to, F_GETFD) == -1) return true;
    refuse_guest_fd("dup2", to, st, caller);
    return false;
}

namespace {
std::atomic<int16_t> g_socket_waits[kGuestFdSlots];
}  // namespace

void socket_wait_add(int fd, int delta) {
    if (fd >= 0 && fd < kGuestFdSlots) g_socket_waits[fd].fetch_add(static_cast<int16_t>(delta), std::memory_order_acq_rel);
}

// Registered directly (_close, _close$NOCANCEL), so the return address is the game's call site.
extern "C" int darwin_close(int fd) {
    const void* caller = __builtin_return_address(0);
    if (fd < 0) {
        g_darwin_errno = kDarwinEBADF;
        return -1;
    }
    if (fd >= kGuestFdSlots) {
        // Outside the table: only an fdsan owner tells Android's descriptors apart.
        if (fd_owner_tag(fd) != 0) return refuse_guest_fd("close", fd, kFdNotGame, caller);
    } else {
        uint8_t st = kFdGame;
        if (!g_fd_state[fd].compare_exchange_strong(st, kFdClosed, std::memory_order_acq_rel)) {
            return refuse_guest_fd("close", fd, st, caller);
        }
        if (fd_owner_tag(fd) != 0) {
            // Marked as the game's, yet an Android owner holds it: the game's descriptor was closed past close()
            // (by the runtime or a library) and the number reused.
            return refuse_guest_fd("close", fd, kFdStale, caller);
        }
        g_fd_closed_by[fd].store(objc::game_vm_address(caller), std::memory_order_relaxed);
        // Another thread blocked in recv / accept on it returns now, as on macOS (darwin_libsystem_ext.cpp).
        if (g_socket_waits[fd].load(std::memory_order_acquire) > 0) ::shutdown(fd, SHUT_RDWR);
        darwin_note_fd_closed(fd);  // a log of the game's: its last line copied, the number forgotten
        // I/O of another thread in flight on it: the last one releases the number (guest_fd_io_end). New I/O on it is
        // refused from here on (the state is kFdClosed).
        uint16_t inflight = 0;
        {
            std::lock_guard lock(g_fd_io_mtx[fd % kFdIoStripes]);
            inflight = g_fd_io[fd].inflight;
            if (inflight > 0) g_fd_io[fd].close_pending = true;
        }
        if (inflight > 0) {
            const uint32_t n = g_fd_deferred_closes.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 32 || (n % 256) == 0) {
                char tname[32] = "?";
                pthread_getname_np(pthread_self(), tname, sizeof(tname));
                MLR_LOGW(kTag, "close(%d) while %u read/write of another thread is in flight on it (#%u): released when "
                         "that returns, as on Darwin (the reader keeps its file, no other file gets the number) | caller "
                         "game vm 0x%llx thread '%s'", fd, static_cast<unsigned>(inflight), n,
                         static_cast<unsigned long long>(objc::game_vm_address(caller)), tname);
            }
            return 0;
        }
        const int r = release_game_fd(fd);
        if (r < 0) sync_darwin_errno_from_host();
        return r;
    }
    if (vfs::active()) vfs::forget_fd(fd);  // before the number can be reused
    int r = ::close(fd);
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

// Reached from mlr_darwin_fcntl (darwin_crt.cpp) by a tail branch, so the return address is the game's call site.
extern "C" int darwin_fcntl_arg(int fd, int cmd, intptr_t arg) {
    switch (cmd) {
        case 0: /* F_DUPFD */ {
            int r = guest_fd_adopt(::fcntl(fd, F_DUPFD, static_cast<int>(arg)));
            if (r < 0) sync_darwin_errno_from_host();
            if (r >= 0 && vfs::active()) vfs::dup_fd(fd, r);
            return r;
        }
        case 1: /* F_GETFD */ {
            int r = ::fcntl(fd, F_GETFD);
            if (r < 0) sync_darwin_errno_from_host();
            return r;
        }
        case 2: /* F_SETFD */ {
            int r = ::fcntl(fd, F_SETFD, static_cast<int>(arg));
            if (r < 0) sync_darwin_errno_from_host();
            return r;
        }
        case 3: /* F_GETFL */ {
            int lf = ::fcntl(fd, F_GETFL);
            if (lf < 0) {
                sync_darwin_errno_from_host();
                return -1;
            }
            int df = lf & O_ACCMODE;
            if (lf & O_NONBLOCK) df |= kDarwinONonblock;
            if (lf & O_APPEND) df |= kDarwinOAppend;
            return df;
        }
        case 4: /* F_SETFL */ {
            int lf = 0;
            if (arg & kDarwinONonblock) lf |= O_NONBLOCK;
            if (arg & kDarwinOAppend) lf |= O_APPEND;
            int r = ::fcntl(fd, F_SETFL, lf);
            if (r < 0) sync_darwin_errno_from_host();
            return r;
        }
        case kDarwinFRdAdvise: {
            const auto* ra = reinterpret_cast<const DarwinRadvisory*>(arg);
            if (!ra) {
                g_darwin_errno = kDarwinEFAULT;
                return -1;
            }
            if (first_fcntl_use(cmd)) {
                MLR_LOGI(kTag, "fcntl F_RDADVISE first use: fd=%d '%s' offset=%lld count=%d (posix_fadvise WILLNEED)",
                         fd, fd_host_path(fd).c_str(), static_cast<long long>(ra->ra_offset), ra->ra_count);
            }
            if (vfs::active()) vfs::advise_fd(fd, ra->ra_offset, ra->ra_count);  // a PC file: fetched ahead
            return apply_fadvise(fd, cmd, static_cast<off_t>(ra->ra_offset), static_cast<off_t>(ra->ra_count),
                                 POSIX_FADV_WILLNEED);
        }
        case kDarwinFRdAhead:
            if (first_fcntl_use(cmd)) {
                MLR_LOGI(kTag, "fcntl F_RDAHEAD first use: fd=%d '%s' on=%d", fd, fd_host_path(fd).c_str(),
                         static_cast<int>(arg != 0));
            }
            return apply_fadvise(fd, cmd, 0, 0, arg != 0 ? POSIX_FADV_NORMAL : POSIX_FADV_RANDOM);
        case kDarwinFNoCache:
            // Darwin turns the unified buffer cache off for this descriptor. Linux has no per-descriptor switch
            // short of O_DIRECT (aligned I/O only), so the reads stay cached; FADV_NOREUSE marks them as
            // use-once where the kernel supports it (Linux 6.3+). See docs/workarounds.md.
            if (first_fcntl_use(cmd)) {
                MLR_LOGI(kTag, "fcntl F_NOCACHE first use: fd=%d '%s' on=%d (page cache stays on; FADV_NOREUSE)", fd,
                         fd_host_path(fd).c_str(), static_cast<int>(arg != 0));
            }
            if (arg != 0) return apply_fadvise(fd, cmd, 0, 0, POSIX_FADV_NOREUSE);
            return 0;
        case kDarwinFGetPath: {
            char* out = reinterpret_cast<char*>(arg);
            if (!out) {
                g_darwin_errno = kDarwinEFAULT;
                return -1;
            }
            char link[32];
            std::snprintf(link, sizeof(link), "/proc/self/fd/%d", fd);
            char buf[kDarwinMaxPathLen + 1];
            ssize_t n = ::readlink(link, buf, sizeof(buf));
            if (n < 0) {
                // A closed descriptor makes the /proc link disappear: report it as Darwin does.
                if (errno == ENOENT) errno = EBADF;
                sync_darwin_errno_from_host();
                return -1;
            }
            std::string shown(buf, static_cast<size_t>(n));
            if (vfs::active()) shown = vfs::virtualize(shown);  // a network game's overlay file: its game path
            if (shown.size() >= kDarwinMaxPathLen) {
                g_darwin_errno = kDarwinENOSPC;  // XNU build_path() runs out of the MAXPATHLEN buffer with ENOSPC
                return -1;
            }
            std::memcpy(out, shown.data(), shown.size());
            out[shown.size()] = '\0';
            if (first_fcntl_use(cmd)) MLR_LOGI(kTag, "fcntl F_GETPATH first use: fd=%d -> '%s'", fd, out);
            return 0;
        }
        case kDarwinFFullFsync:
        case kDarwinFBarrierFsync: {
            if (first_fcntl_use(cmd)) {
                MLR_LOGI(kTag, "fcntl %s first use: fd=%d '%s' (fsync)",
                         cmd == kDarwinFFullFsync ? "F_FULLFSYNC" : "F_BARRIERFSYNC", fd, fd_host_path(fd).c_str());
            }
            int r = ::fsync(fd);
            if (r < 0) sync_darwin_errno_from_host();
            return r;
        }
        case kDarwinFDupFdCloexec: {
            int r = guest_fd_adopt(::fcntl(fd, F_DUPFD_CLOEXEC, static_cast<int>(arg)));
            if (r < 0) sync_darwin_errno_from_host();
            if (r >= 0 && vfs::active()) vfs::dup_fd(fd, r);
            return r;
        }
        default:
            // Not translated: still reported as success (the behaviour so far), but each command value is logged
            // once with its call site so the next step can be decided from the log.
            if (first_fcntl_use(cmd)) {
                MLR_LOGW(kTag, "Unhandled fcntl cmd=%d on fd=%d '%s' arg=0x%llx caller=%p: returning 0 (logged once "
                         "per cmd)", cmd, fd, fd_host_path(fd).c_str(), static_cast<unsigned long long>(arg),
                         __builtin_return_address(0));
            }
            return 0;
    }
}

extern "C" int darwin_fcntl(int fd, int cmd, ...) {
    va_list ap;
    va_start(ap, cmd);
    intptr_t arg = va_arg(ap, intptr_t);
    va_end(ap);
    return darwin_fcntl_arg(fd, cmd, arg);
}

extern "C" void* darwin_opendir(const char* name) {
    std::string mapped = remap_darwin_path(name);
    // A network game's folder: the mirror's listing, plus what only its overlay has, minus what the game deleted.
    vfs::DirPlan plan;
    const bool merged = vfs::active() && vfs::plan_dir(mapped, plan);
    if (merged) mapped = plan.primary;
    BundleFolderPtr table;
    if (!merged) {
        std::string folder = mapped;
        while (folder.size() > 1 && folder.back() == '/') folder.pop_back();
        if (bundle_lookup(folder, nullptr) == InBundle::Present) table = bundle_folder(folder);
    }
    DIR* d = table ? nullptr : ::opendir(mapped.c_str());
    if (!d && !table) {
        sync_darwin_errno_from_host();
        if (is_nonempty_path(name)) {
            MLR_LOGW(kTag, "opendir failed: '%s' -> '%s' (errno=%d)", name, mapped.c_str(), errno);
        }
        return nullptr;
    }
    if (log_first_time(("opendir:" + mapped).c_str())) {
        MLR_LOGI(kTag, "opendir ok: '%s' (logged once per path)", mapped.c_str());
    }
    auto* wrap = new DarwinDirWrapper();
    wrap->host_dir = d;
    wrap->table = std::move(table);
    wrap->host_path = mapped;
    if (merged) {
        wrap->overlay_extras = std::move(plan.extras);
        wrap->hidden = std::move(plan.hidden);
    }
    if (is_archive_listing(mapped)) {
        wrap->record = true;
        wrap->path = mapped;
    }
    if (g_virtual_entry_n.load(std::memory_order_acquire) != 0) {
        std::string dir = mapped;
        while (dir.size() > 1 && dir.back() == '/') dir.pop_back();
        std::lock_guard lock(g_path_mutex);
        for (const VirtualDirEntry& v : g_virtual_entries) {
            const size_t n = v.dir_suffix.size();
            struct stat st {};
            if (dir.size() <= n || !ascii_ieq(dir.c_str() + dir.size() - n, v.dir_suffix.c_str())) continue;
            if (::stat(v.host_path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
            wrap->extra_name = v.name;
            MLR_LOGI(kTag, "Virtual file listed: '%s/%s' (served from '%s')", dir.c_str(), v.name.c_str(),
                     v.host_path.c_str());
            break;
        }
    }
    return wrap;
}

namespace {
// The next entry of the folder itself: from the bundle's table, or from the file system.
dirent* next_host_entry(DarwinDirWrapper* wrap) {
    if (!wrap->table) return ::readdir(wrap->host_dir);
    if (wrap->table_pos >= wrap->table->entries.size()) return nullptr;
    const BundleEntry& e = wrap->table->entries[wrap->table_pos++];
    dirent& out = wrap->table_entry;
    out.d_ino = e.ino;
    out.d_off = static_cast<decltype(out.d_off)>(wrap->table_pos);
    out.d_type = e.type;
    const size_t len = std::min(e.name.size(), sizeof(out.d_name) - 1);
    std::memcpy(out.d_name, e.name.data(), len);
    out.d_name[len] = '\0';
    return &out;
}
}  // namespace

extern "C" DarwinDirent* darwin_readdir(void* raw_dir) {
    auto* wrap = static_cast<DarwinDirWrapper*>(raw_dir);
    if (!wrap || (!wrap->host_dir && !wrap->table)) return nullptr;
    errno = 0;
    struct dirent* e = next_host_entry(wrap);
    while (e && !wrap->hidden.empty() &&
           std::find(wrap->hidden.begin(), wrap->hidden.end(), e->d_name) != wrap->hidden.end()) {
        errno = 0;
        e = next_host_entry(wrap);
    }
    if (!e && errno == 0 && wrap->overlay_pos < wrap->overlay_extras.size()) {
        const auto& x = wrap->overlay_extras[wrap->overlay_pos++];
        if (wrap->record && wrap->names.size() < 4096) wrap->names.push_back(x.first);
        std::memset(&wrap->current, 0, sizeof(wrap->current));
        wrap->current.d_ino = 0x6d326500u + wrap->overlay_pos;  // non-zero: zero marks a deleted entry
        wrap->current.d_type = x.second;
        const size_t len = std::min(x.first.size(), sizeof(wrap->current.d_name) - 1);
        std::memcpy(wrap->current.d_name, x.first.data(), len);
        wrap->current.d_namlen = static_cast<uint16_t>(len);
        wrap->current.d_reclen = static_cast<uint16_t>(sizeof(DarwinDirent));
        return &wrap->current;
    }
    // A real file of that name in the folder wins over the virtual entry.
    if (e && !wrap->extra_name.empty() && ascii_ieq(e->d_name, wrap->extra_name.c_str())) wrap->saw_extra = true;
    if (!e) {
        if (errno != 0) {
            const int err = errno;
            MLR_LOGW(kTag, "readdir failed after %zu entries: '%s' (errno=%d): the listing the game gets is cut short",
                     wrap->names.size(), wrap->path.empty() ? "?" : wrap->path.c_str(), err);
            wrap->read_error = true;
            errno = err;
            sync_darwin_errno_from_host();
            return nullptr;
        }
        if (wrap->extra_name.empty() || wrap->saw_extra) return nullptr;
        wrap->saw_extra = true;
        std::memset(&wrap->current, 0, sizeof(wrap->current));
        wrap->current.d_ino = 0x6d326400u;  // any non-zero inode: zero marks a deleted entry
        wrap->current.d_type = DT_REG;
        const size_t len = std::min(wrap->extra_name.size(), sizeof(wrap->current.d_name) - 1);
        std::memcpy(wrap->current.d_name, wrap->extra_name.data(), len);
        wrap->current.d_namlen = static_cast<uint16_t>(len);
        wrap->current.d_reclen = static_cast<uint16_t>(sizeof(DarwinDirent));
        return &wrap->current;
    }
    if (wrap->record && wrap->names.size() < 4096) wrap->names.emplace_back(e->d_name);
    std::memset(&wrap->current, 0, sizeof(wrap->current));
    wrap->current.d_ino = e->d_ino;
    wrap->current.d_seekoff = static_cast<uint64_t>(e->d_off);
    wrap->current.d_type = e->d_type;
    size_t len = std::strlen(e->d_name);
    if (len >= sizeof(wrap->current.d_name)) len = sizeof(wrap->current.d_name) - 1;
    std::memcpy(wrap->current.d_name, e->d_name, len);
    wrap->current.d_name[len] = '\0';
    wrap->current.d_namlen = static_cast<uint16_t>(len);
    wrap->current.d_reclen = static_cast<uint16_t>(sizeof(DarwinDirent));
    return &wrap->current;
}

extern "C" int darwin_readdir_r(void* raw_dir, DarwinDirent* entry, DarwinDirent** result) {
    auto* d = darwin_readdir(raw_dir);
    if (!d) {
        *result = nullptr;
        return 0;
    }
    std::memcpy(entry, d, sizeof(DarwinDirent));
    *result = entry;
    return 0;
}

extern "C" int darwin_closedir(void* raw_dir) {
    auto* wrap = static_cast<DarwinDirWrapper*>(raw_dir);
    if (!wrap) return -1;
    if (wrap->record) log_dir_listing(*wrap);
    int r = wrap->host_dir ? ::closedir(wrap->host_dir) : 0;
    delete wrap;
    if (r < 0) sync_darwin_errno_from_host();
    return r;
}

extern "C" int darwin_dirfd(void* raw_dir) {
    auto* wrap = static_cast<DarwinDirWrapper*>(raw_dir);
    if (wrap && !wrap->host_dir && wrap->table) wrap->host_dir = ::opendir(wrap->host_path.c_str());
    if (!wrap || !wrap->host_dir) {
        g_darwin_errno = kDarwinEBADF;
        return -1;
    }
    const int fd = ::dirfd(wrap->host_dir);
    if (fd < 0) sync_darwin_errno_from_host();
    return fd;
}

// rewinddir: the listing starts again, the overlay entries and the virtual entry included.
extern "C" void darwin_rewinddir(void* raw_dir) {
    auto* wrap = static_cast<DarwinDirWrapper*>(raw_dir);
    if (!wrap || (!wrap->host_dir && !wrap->table)) return;
    if (wrap->host_dir) ::rewinddir(wrap->host_dir);
    wrap->table_pos = 0;
    wrap->overlay_pos = 0;
    wrap->saw_extra = false;
    wrap->names.clear();
}

namespace {
// The X's at the end of a template are replaced in the caller's buffer by the ones the host call chose (the host path
// may have another prefix after remap_darwin_path).
void copy_template_suffix(char* tmpl, const std::string& host) {
    const size_t n = std::strlen(tmpl);
    size_t xs = 0;
    while (xs < n && tmpl[n - 1 - xs] == 'X') ++xs;
    for (size_t i = 0; i < xs && i < host.size(); ++i) tmpl[n - 1 - i] = host[host.size() - 1 - i];
}
}  // namespace

// mkdtemp(template): the folder is created at the remapped path; the caller's template gets the generated name.
extern "C" char* darwin_mkdtemp(char* tmpl) {
    if (!tmpl) {
        g_darwin_errno = kDarwinEINVAL;
        return nullptr;
    }
    std::string host = remap_darwin_path(tmpl);
    vfs::prepare_create(host);
    bundle_changed(host, true);
    if (!::mkdtemp(host.data())) {
        sync_darwin_errno_from_host();
        MLR_LOGW(kTag, "mkdtemp('%s' -> '%s') failed (errno=%d)", tmpl, host.c_str(), errno);
        return nullptr;
    }
    copy_template_suffix(tmpl, host);
    MLR_LOGI(kTag, "mkdtemp: '%s' (host '%s')", tmpl, host.c_str());
    return tmpl;
}

// mktemp(template): a name that does not exist yet (nothing is created), checked at the remapped path.
extern "C" char* darwin_mktemp(char* tmpl) {
    if (!tmpl) {
        g_darwin_errno = kDarwinEINVAL;
        return nullptr;
    }
    std::string host = remap_darwin_path(tmpl);
    const size_t n = host.size();
    size_t xs = 0;
    while (xs < n && host[n - 1 - xs] == 'X') ++xs;
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789";
    for (int attempt = 0; attempt < 100; ++attempt) {
        for (size_t i = 0; i < xs; ++i) host[n - 1 - i] = kChars[arc4random_uniform(sizeof(kChars) - 1)];
        struct stat st {};
        if (::lstat(host.c_str(), &st) != 0 && errno == ENOENT) {
            copy_template_suffix(tmpl, host);
            return tmpl;
        }
    }
    g_darwin_errno = kDarwinEEXIST;
    tmpl[0] = '\0';
    return tmpl;
}

extern "C" int darwin_statvfs(const char* path, DarwinStatvfs* out) {
    if (!out) {
        g_darwin_errno = kDarwinEFAULT;
        return -1;
    }
    struct statvfs sv{};
    std::string mapped = remap_darwin_path(path);
    int r = ::statvfs(mapped.c_str(), &sv);
    if (r < 0) {
        sync_darwin_errno_from_host();
        return r;
    }
    out->f_bsize = sv.f_bsize;
    out->f_frsize = sv.f_frsize;
    out->f_blocks = static_cast<uint32_t>(sv.f_blocks);
    out->f_bfree = static_cast<uint32_t>(sv.f_bfree);
    out->f_bavail = static_cast<uint32_t>(sv.f_bavail);
    out->f_files = static_cast<uint32_t>(sv.f_files);
    out->f_ffree = static_cast<uint32_t>(sv.f_ffree);
    out->f_favail = static_cast<uint32_t>(sv.f_favail);
    out->f_fsid = sv.f_fsid;
    out->f_flag = sv.f_flag;
    out->f_namemax = sv.f_namemax;
    return 0;
}

namespace {

// Message for a Darwin errno value, or nullptr when the value is not a Darwin errno (Apple then prints
// "Unknown error: N"; 0 is "Undefined error: 0").
const char* darwin_errno_message(int darwin_err) {
    if (const char* msg = darwin_only_errno_message(darwin_err)) return msg;
    if (darwin_err > 0 && darwin_err <= kDarwinELAST && kDarwinToHost[darwin_err] != 0) {
        return ::strerror(kDarwinToHost[darwin_err]);
    }
    return nullptr;
}

thread_local char g_strerror_buf[64];

}  // namespace

extern "C" const char* darwin_strerror(int darwin_err) {
    if (const char* msg = darwin_errno_message(darwin_err)) return msg;
    std::snprintf(g_strerror_buf, sizeof(g_strerror_buf), "%s error: %d", darwin_err == 0 ? "Undefined" : "Unknown",
                  darwin_err);
    return g_strerror_buf;
}

// Apple: EINVAL for an unknown value (the "Unknown error: N" text is still written), ERANGE when truncated.
extern "C" int darwin_strerror_r(int darwin_err, char* buf, size_t len) {
    if (!buf || len == 0) return kDarwinERANGE;
    const char* msg = darwin_errno_message(darwin_err);
    int n = msg ? std::snprintf(buf, len, "%s", msg)
                : std::snprintf(buf, len, "%s error: %d", darwin_err == 0 ? "Undefined" : "Unknown", darwin_err);
    if (n < 0 || static_cast<size_t>(n) >= len) return kDarwinERANGE;
    return (msg || darwin_err == 0) ? 0 : kDarwinEINVAL;
}

}  // namespace machlator::darwin
