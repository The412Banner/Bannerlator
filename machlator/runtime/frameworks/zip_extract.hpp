#pragma once

// Unpacks a zip archive into a folder, as the Mac's `ditto -x -k` does: an update a program downloads is such an
// archive, and there is no Mac tool here to start for it (NSTask, frameworks_app_extra.inl).

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace machlator::frameworks::zip {

struct Result {
    bool ok = false;
    std::string error;
    uint64_t files = 0, bytes = 0;
};

// Every entry is checked (its place stays inside `dir`, sizes, CRC). `dir` is a host path. `progress` may be empty,
// `stop` null. A file system without symbolic links gets copies of what they point at.
Result extract(const std::string& archive, const std::string& dir, const std::function<void(uint64_t done, uint64_t total)>& progress,
               const std::atomic<bool>* stop);

// A name from an archive as a path below the target folder; "" when it would leave it ("/x", "a/../../x").
std::string safe_name(const std::string& name);
// The same for a link at `at` (a safe name) to `target`: does it point inside the folder?
bool safe_link(const std::string& at, const std::string& target);

// A raw deflate stream (RFC 1951, no header), as NSData's NSDataCompressionAlgorithmZlib makes and reads one.
bool deflate_raw(const uint8_t* data, size_t n, std::vector<uint8_t>* out);
bool inflate_raw(const uint8_t* data, size_t n, std::vector<uint8_t>* out);

}  // namespace machlator::frameworks::zip
