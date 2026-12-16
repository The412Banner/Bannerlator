#pragma once

// The phone's copy of a game that lives on a PC (Machlator Host): a local mirror of the game folder in which every
// folder and link exists and every file has its real size and time but holds only the 1 MiB blocks read so far
// (sparse files: an unread block takes no space). files/games/<id>/netcache/:
//   tree/          the mirror; the runtime runs the game from here (game_root, the .app, its executable)
//   index.bin      which blocks of which file are present (written after the blocks themselves)
//   evicted.log    blocks given back since the last index.bin (written before their space is freed)
// Blocks are fetched on demand (NetCache::ensure), ahead of sequential reads (prefetch) and, for the files the loader
// maps, all at once when the game starts. Several blocks travel on one connection at once (pipelined PREADs: the
// host answers in order), so a connection never waits a round trip between two blocks. The cache holds at most
// `limit` bytes (0 = chosen from the free space, see NetCache::open): the least recently used blocks of files nobody
// has mapped are given back (hole punched) first.

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "net_client.hpp"

namespace machlator::vfs {

constexpr uint64_t kBlock = kMaxRead;  // 1 MiB

struct NetCacheConfig {
    PairedHost host;
    std::string root_name;    // the PC's folder (Machlator Host root) the game is in
    std::string remote_base;  // the game folder inside it ("" = the root itself); mirrored as tree/
    std::string game_dir;     // files/games/<id>
    uint64_t limit = 0;       // bytes; 0 = automatic (half of what the cache and the free space give, 4..32 GiB)
    bool evict = true;        // false: nothing is given back (the library's short syncs; the game's run decides)
    int connections = 4;      // for the game's reads
    int prefetch_connections = 2;  // for reading ahead (apart, so a read of the game never queues behind them)
    int pipeline = 8;         // blocks in flight on one connection
};

struct NetCacheStats {
    uint64_t bytes_fetched = 0;
    uint64_t blocks_hit = 0;
    uint64_t blocks_missed = 0;
    uint64_t blocks_prefetched = 0;
    uint64_t used = 0;
    uint64_t limit = 0;
    uint64_t errors = 0;
};

// The cache's limits for a given free space: `want` (0 = automatic) capped so that kNetCacheReserve stays free.
constexpr uint64_t kNetCacheReserve = 3ull << 30;
constexpr uint64_t kNetCacheMin = 1ull << 30;
constexpr uint64_t kNetCacheAutoMin = 4ull << 30;
constexpr uint64_t kNetCacheAutoMax = 32ull << 30;
uint64_t net_cache_limit_for(uint64_t want, uint64_t used, uint64_t avail);

class NetCache {
public:
    struct File {
        std::string rel;
        uint64_t size = 0;
        int64_t mtime_ns = 0;
        uint32_t nblocks = 0;
        std::unique_ptr<std::atomic<uint8_t>[]> state;   // per block: 0 absent, 1 being fetched, 2 present
        std::unique_ptr<std::atomic<uint32_t>[]> stamp;  // per block: last use (LRU)
        std::atomic<bool> pinned{false};  // mapped or read past the cache's guard: never given back this run
        std::shared_mutex rw;             // readers and fetchers shared, eviction exclusive
        std::mutex fd_mu;
        int cache_fd = -1;  // read-write descriptor of the mirror file (fd_mu)
    };

    explicit NetCache(NetCacheConfig cfg);
    ~NetCache();
    NetCache(const NetCache&) = delete;
    NetCache& operator=(const NetCache&) = delete;

    // Connects, mirrors the PC's folder into tree/ (new, changed and removed entries), reads the index. `err` in
    // the "code: detail" form of NetConn::connect.
    bool open(std::string& err);
    void start_prefetcher();

    const std::string& tree_dir() const { return tree_; }
    const NetCacheConfig& config() const { return cfg_; }
    File* find(const std::string& rel) const;
    void for_each_file(const std::function<void(File&)>& fn);
    size_t file_count() const { return files_.size(); }
    uint64_t total_bytes() const { return total_bytes_; }

    // Every block of [off, off + len) present (fetched as needed). `pin`: the file is never given back this run.
    // False when the PC could not deliver (logged).
    bool ensure(File* f, uint64_t off, uint64_t len, bool pin);
    bool ensure_all(File* f, bool pin) { return ensure(f, 0, f->size, pin); }
    bool complete(const File* f) const;
    // Fetches the blocks of [off, off + len) in the background.
    void prefetch(File* f, uint64_t off, uint64_t len);
    // ensure() and then read() / pread() on `fd` (a descriptor of the mirror file) while no block can be given back.
    ssize_t read_guarded(File* f, int fd, void* buf, size_t n, int64_t off, bool positional);

    void save_index();
    void get_stats(NetCacheStats& s) const;
    uint64_t limit() const { return limit_.load(std::memory_order_relaxed); }

private:
    bool sync_tree(NetConn& conn, uint32_t root, std::string& err);
    void load_index();
    void choose_limit();
    // Every block of `blocks` (ascending, one file) present: the absent ones are fetched together on one connection
    // (pipelined), the ones another thread is fetching are waited for (unless `prefetch`). Callers hold f->rw shared.
    bool fetch_blocks(File* f, const std::vector<uint32_t>& blocks, bool prefetch);
    bool fetch_claimed(File* f, std::vector<uint32_t> blocks, bool prefetch);
    void ensure_room(uint64_t need, const File* fetching);
    int cache_fd(File* f);
    std::string remote_rel(const std::string& rel) const;
    void maybe_log_stats();

    struct Conn {
        NetConn c;
        uint32_t root = 0;
        std::unordered_map<std::string, uint32_t> handles;
        std::deque<std::string> order;
    };
    struct Pool {
        std::mutex mu;
        std::condition_variable cv;
        std::vector<std::unique_ptr<Conn>> idle;
        int count = 0;
        int max = 1;
    };
    Conn* acquire(Pool& p, std::string* err, bool fresh = false);
    void release(Pool& p, Conn* c, bool broken);
    int handle_for(Conn* c, File* f);

    NetCacheConfig cfg_;
    std::string dir_;   // game_dir/netcache
    std::string tree_;  // dir_/tree
    std::unordered_map<std::string, std::unique_ptr<File>> files_;
    // Mirror files this run's sync emptied (new, or changed on the PC): the index's blocks of them are stale.
    std::vector<std::string> reset_;
    uint64_t total_bytes_ = 0;

    Pool demand_pool_;
    Pool pf_pool_;

    std::mutex wait_mu_;
    std::condition_variable wait_cv_;  // a block left the "being fetched" state

    std::mutex evict_mu_;
    std::mutex index_mu_;
    std::atomic<uint32_t> clock_{1};
    std::atomic<uint64_t> used_{0};
    std::atomic<uint64_t> limit_{4ull << 30};
    std::atomic<bool> dirty_{false};
    std::atomic<bool> punch_failed_logged_{false};
    std::atomic<bool> over_limit_logged_{false};
    std::atomic<bool> nospace_logged_{false};

    std::atomic<uint64_t> bytes_fetched_{0}, hits_{0}, misses_{0}, prefetched_{0}, errors_{0};

    // For the periodic "Net 10 s" log line: where the time goes.
    std::atomic<uint64_t> refetched_{0};       // blocks fetched again after this run gave them back
    std::atomic<uint64_t> evicted_bytes_{0};
    std::atomic<uint64_t> wait_us_{0}, waits_{0}, wait_max_us_{0};  // the game's reads that had to fetch
    std::atomic<uint64_t> batch_us_{0}, batches_{0};                // connection time of pipelined batches
    std::atomic<uint64_t> first_us_{0};                             // request -> first reply of a batch
    std::mutex busy_mu_;
    int inflight_ = 0;          // batches on the wire (busy_mu_)
    int64_t busy_since_us_ = 0;
    uint64_t busy_us_ = 0;      // time with at least one batch on the wire (busy_mu_)
    std::mutex stats_mu_;
    int64_t stats_at_us_ = 0;
    NetCacheStats stats_prev_{};
    uint64_t prev_refetched_ = 0, prev_evicted_ = 0, prev_wait_us_ = 0, prev_waits_ = 0, prev_batch_us_ = 0,
             prev_batches_ = 0, prev_first_us_ = 0, prev_busy_us_ = 0;

    std::mutex pf_mu_;
    std::condition_variable pf_cv_;
    std::deque<std::pair<File*, uint32_t>> pf_queue_;
    std::vector<std::thread> pf_threads_;
    bool stop_ = false;
};

}  // namespace machlator::vfs
