#pragma once

// A game run from a PC over the local network (Machlator Host, tools/machlator_host.py). The launcher names the game
// with set_net_game() before run_game(); run_game() calls mount_net_game(), which mirrors the PC's game folder into
// files/games/<id>/netcache/tree (net_cache.hpp) and fetches the executable and its libraries. From then on:
//  - the game runs from the mirror: game_root, the .app and the executable are paths inside it, so stat, readdir,
//    access and realpath answer from local folders that look like the PC's;
//  - file contents arrive on demand: the darwin layer (darwin_errno_fs.cpp, darwin_memory.cpp) hands every read,
//    pread and mmap of a mirror file to this layer first, which fetches the missing blocks; code that reads game files
//    on its own (the Mach-O loader, metallib and shader cache readers) calls ensure_file() before it opens one;
//  - nothing is written into the mirror: every write, new file, folder, rename or deletion under the game folder goes
//    to the copy-on-write overlay files/games/<id>/overlay (a file is copied there before its first change; a deleted
//    PC file is hidden by a "whiteout" list in netcache/whiteouts.txt). The launcher writes the game's logs there too.
// Every function is a cheap no-op while no network game is mounted.

#include <sys/types.h>

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "net_cache.hpp"

namespace machlator::vfs {

struct NetGameConfig {
    PairedHost host;
    std::string root_name;
    std::string remote_base;  // the game folder (the one holding the .app) inside the root
    std::string game_dir;     // files/games/<id>
    uint64_t cache_limit = 0;  // bytes; 0 = automatic from the free space (net_cache_limit_for)
};

void set_net_game(const NetGameConfig& cfg);
// run_game: true when no network game was named or it is mounted; false (logged) when the PC cannot be reached.
bool mount_net_game(const std::string& app_bundle_dir);
bool active();
void flush();  // the cache index to disk (shutdown, app in background)

// --- Hooks of the darwin layer; paths as remap_darwin_path produced them -----------------------------------------
// A path inside the mirror -> the overlay's copy when there is one, the mirror file otherwise, and the overlay path
// for what exists nowhere (so a new file or folder is created there).
std::string map_path(const std::string& path);

struct OpenPlan {
    std::string path;
    NetCache::File* file = nullptr;  // register the descriptor with register_fd
    int err = 0;                     // Linux errno: the open must fail
};
// open(2) / fopen of a mapped path. Writes copy the file into the overlay first. Reads of a mirror file: `via_fd`
// (open) returns the file to register (blocks arrive per read); otherwise (fopen: stdio reads past this layer) the
// whole file is fetched first.
OpenPlan plan_open(const std::string& mapped, int linux_flags, bool via_fd);
void register_fd(int fd, NetCache::File* file);
void forget_fd(int fd);
void dup_fd(int old_fd, int new_fd);
// read / pread of a registered descriptor: true with `result` set; false = not a network file, do the plain call.
bool read_fd(int fd, void* buf, size_t n, ssize_t& result);
bool pread_fd(int fd, void* buf, size_t n, int64_t off, ssize_t& result);
// Before mmap of a registered descriptor: the range is fetched and the file kept for this run. 0 or a Linux errno.
int before_mmap(int fd, int64_t off, size_t len);
void advise_fd(int fd, int64_t off, int64_t len);
bool ensure_fd(int fd);  // the whole file of a registered descriptor (fdopen)
// The whole content of a mirror file is on the phone and stays this run (readers that bypass the darwin layer).
// True for any path that is not a mirror file; false when the PC could not deliver it.
bool ensure_file(const std::string& path);

void prepare_create(const std::string& mapped);  // the overlay folders a new file or folder needs
// unlink / rmdir / rename under the game folder; false = not under it (do the plain call). err: 0 or Linux errno.
bool remove_path(const std::string& mapped, bool dir, int& err);
bool rename_paths(const std::string& from, const std::string& to, int& err);
// truncate / chmod / utimes of a mirror file: the overlay copy (made now) to change.
std::string writable_path(const std::string& mapped);
// Overlay path -> the same path inside the mirror (what realpath and F_GETPATH show the game).
std::string virtualize(const std::string& path);

struct DirPlan {
    std::string primary;                                       // the folder to list
    std::vector<std::pair<std::string, unsigned char>> extras;  // overlay entries the primary lacks (name, d_type)
    std::vector<std::string> hidden;                            // names deleted by the game (whiteouts)
};
bool plan_dir(const std::string& mapped, DirPlan& out);

bool get_net_stats(NetCacheStats& s);

// --- The launcher (its own process, no game running) -------------------------------------------------------------
bool check_host(const PairedHost& host, std::string& err);
// "root\t<name>" and "app\t<root>\t<relative .app path>" lines.
bool browse_host(const PairedHost& host, std::string& out, std::string& err);
bool read_remote_file(const PairedHost& host, const std::string& root_name, const std::string& rel, size_t max_bytes,
                      std::vector<uint8_t>& out, std::string& err);
// Mirrors the game folder and fetches what the library reads of the bundle: every Info.plist, the executables in
// Contents/MacOS and the .icns files of Contents/Resources. `app_rel`: the .app inside the game folder.
bool sync_for_library(const NetGameConfig& cfg, const std::string& app_rel, std::string& err);
void sync_progress(uint64_t& done, uint64_t& total);

}  // namespace machlator::vfs
