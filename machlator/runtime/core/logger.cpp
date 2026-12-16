#include "logger.hpp"

#include <atomic>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unistd.h>
#include <unordered_set>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace machlator {
namespace {

std::mutex g_log_mutex;
LogSinkFn g_custom_sink = nullptr;
std::atomic<LogLevel> g_min_level{LogLevel::Info};  // read by every log_msg call, without a lock
std::atomic<int> g_log_fd{-1};
bool g_also_logcat = true;

// Small ring of recent lines for the on-screen overlay (independent of the file sink).
constexpr int kRecentLines = 16;
constexpr size_t kRecentLineLen = 192;
std::mutex g_recent_mutex;
char g_recent[kRecentLines][kRecentLineLen];
uint64_t g_recent_count = 0;

void push_recent_line(LogLevel level, const char* tag, const char* msg) {
    char line[kRecentLineLen];
    int n = std::snprintf(line, sizeof(line), "%c/%s: %s",
                          "DIWE"[static_cast<int>(level) & 3], tag ? tag : "MLR", msg ? msg : "");
    if (n < 0) return;
    for (char* p = line; *p; ++p) {
        if (*p == '\n' || *p == '\r' || *p == '\t') *p = ' ';
    }
    std::lock_guard lock(g_recent_mutex);
    std::memcpy(g_recent[g_recent_count % kRecentLines], line, sizeof(line));
    ++g_recent_count;
}

const char* level_str(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return "D";
        case LogLevel::Info: return "I";
        case LogLevel::Warn: return "W";
        case LogLevel::Error: return "E";
    }
    return "?";
}

void write_all_fd(int fd, const char* data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = ::write(fd, data + off, len - off);
        if (n < 0 && errno == EINTR) continue;  // the frame-stall sampler signals every thread
        if (n <= 0) break;
        off += static_cast<size_t>(n);
    }
}

// "YYYY-MM-DD HH:MM:SS" of the current second is cached per thread: localtime_r (time zone lookup) once a second
// instead of on every line.
void format_timestamp(char* out, size_t cap) {
    using namespace std::chrono;
    auto now = system_clock::now();
    auto ms = duration_cast<milliseconds>(now.time_since_epoch()) % 1000;
    std::time_t tt = system_clock::to_time_t(now);
    thread_local std::time_t t_sec = -1;
    thread_local char t_prefix[24];
    if (tt != t_sec) {
        std::tm tm_val{};
        localtime_r(&tt, &tm_val);
        std::snprintf(t_prefix, sizeof(t_prefix), "%04d-%02d-%02d %02d:%02d:%02d", tm_val.tm_year + 1900,
                      tm_val.tm_mon + 1, tm_val.tm_mday, tm_val.tm_hour, tm_val.tm_min, tm_val.tm_sec);
        t_sec = tt;
    }
    std::snprintf(out, cap, "%s.%03lld", t_prefix, static_cast<long long>(ms.count()));
}

#ifdef __ANDROID__
int logcat_prio(LogLevel level) {
    switch (level) {
        case LogLevel::Debug: return ANDROID_LOG_DEBUG;
        case LogLevel::Info: return ANDROID_LOG_INFO;
        case LogLevel::Warn: return ANDROID_LOG_WARN;
        case LogLevel::Error: return ANDROID_LOG_ERROR;
    }
    return ANDROID_LOG_INFO;
}
#endif

// --- Asynchronous output -------------------------------------------------------------------------
// log_msg used to write() every line to the file and __android_log_print it on the calling thread (render and
// encoder threads included). Lines are now appended to a queue that a writer thread empties in batches (one write()
// per batch). Error lines drain the queue on the calling thread before returning, so an error followed by a crash
// is on disk; the crash handler and exit paths call flush_log().
//
// Queue layout: g_q_file holds the finished file lines; g_q_logcat holds logcat records
// [level byte][tag]\0[message]\0. g_write_mtx serialises draining (batches reach the file in queue order).
std::mutex g_q_mtx;
std::condition_variable g_q_cv;
std::string g_q_file;    // guarded by g_q_mtx
std::string g_q_logcat;  // guarded by g_q_mtx
std::mutex g_write_mtx;
std::atomic<bool> g_writing{false};  // a drained batch is being written (flush_log_from_crash waits for it)
std::once_flag g_writer_once;
constexpr size_t kQueueWakeBytes = 64 * 1024;          // wake the writer early above this
constexpr size_t kQueueSyncBytes = 4 * 1024 * 1024;    // producers drain themselves above this (writer stalled)

void write_batch(const std::string& file, const std::string& logcat, int fd) {
    if (fd >= 0 && !file.empty()) write_all_fd(fd, file.data(), file.size());
#ifdef __ANDROID__
    for (size_t p = 0; p < logcat.size();) {
        const int prio = logcat_prio(static_cast<LogLevel>(logcat[p]));
        const char* tag = logcat.data() + p + 1;
        const char* msg = tag + std::strlen(tag) + 1;
        __android_log_print(prio, tag, "%s", msg);
        p = static_cast<size_t>(msg - logcat.data()) + std::strlen(msg) + 1;
    }
#else
    (void)logcat;
#endif
}

// Writes everything queued so far (caller must not hold g_q_mtx).
void drain_queue() {
    std::lock_guard wlock(g_write_mtx);
    std::string file, logcat;
    {
        std::lock_guard qlock(g_q_mtx);
        if (g_q_file.empty() && g_q_logcat.empty()) return;
        file.swap(g_q_file);
        logcat.swap(g_q_logcat);
    }
    g_writing.store(true, std::memory_order_release);
    write_batch(file, logcat, g_log_fd.load(std::memory_order_acquire));
    g_writing.store(false, std::memory_order_release);
}

void writer_main() {
    for (;;) {
        {
            std::unique_lock lock(g_q_mtx);
            g_q_cv.wait_for(lock, std::chrono::milliseconds(100),
                            [] { return g_q_file.size() + g_q_logcat.size() >= kQueueWakeBytes; });
        }
        drain_queue();
    }
}

void start_writer() {
    std::call_once(g_writer_once, [] {
        std::thread(writer_main).detach();
        std::atexit([] { flush_log(); });  // std::exit (guest exit()) skips nothing queued
    });
}

}  // namespace

void flush_log() { drain_queue(); }

void flush_log_from_crash() {
    // The crashed thread may hold a logger lock (fault inside the logger): never block on one. A batch the writer
    // thread already took is given a moment to reach the file.
    for (int i = 0; i < 200 && g_writing.load(std::memory_order_acquire); ++i) ::usleep(1000);
    if (!g_write_mtx.try_lock()) return;
    // The taken batch is never destroyed: free() is not async-signal-safe (the fault may be inside the allocator)
    // and the process is ending. Logcat records stay queued (the crash path writes the file only).
    alignas(std::string) static unsigned char batch_storage[sizeof(std::string)];
    auto* file = new (batch_storage) std::string();
    if (g_q_mtx.try_lock()) {
        file->swap(g_q_file);
        g_q_mtx.unlock();
    }
    if (const int fd = g_log_fd.load(std::memory_order_acquire); fd >= 0 && !file->empty()) {
        write_all_fd(fd, file->data(), file->size());
    }
    g_write_mtx.unlock();
}

void set_log_sink(LogSinkFn sink) {
    std::lock_guard lock(g_log_mutex);
    g_custom_sink = sink;
}

void set_min_log_level(LogLevel level) { g_min_level.store(level, std::memory_order_relaxed); }

LogLevel min_log_level() { return g_min_level.load(std::memory_order_relaxed); }

bool enable_file_logging(const char* file_path, bool also_logcat) {
    if (!file_path || !*file_path) return false;
    int fd = ::open(file_path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return false;
    drain_queue();  // queued lines belong to the previous file
    std::lock_guard wlock(g_write_mtx);  // no batch is being written to the fd closed below
    std::lock_guard lock(g_log_mutex);
    int old_fd = g_log_fd.exchange(fd, std::memory_order_acq_rel);
    if (old_fd >= 0) ::close(old_fd);
    g_also_logcat = also_logcat;
    return true;
}

void disable_file_logging() {
    drain_queue();
    std::lock_guard wlock(g_write_mtx);
    std::lock_guard lock(g_log_mutex);
    int old_fd = g_log_fd.exchange(-1, std::memory_order_acq_rel);
    if (old_fd >= 0) ::close(old_fd);
}

int get_log_file_fd() {
    return g_log_fd.load(std::memory_order_acquire);
}

void write_raw_log(const char* data, size_t len) {
    if (!data || len == 0) return;
    int fd = g_log_fd.load(std::memory_order_acquire);
    if (fd >= 0) {
        write_all_fd(fd, data, len);
    }
}

size_t get_recent_log_lines(char* out, size_t cap, int max_lines) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (max_lines <= 0) return 0;
    if (max_lines > kRecentLines) max_lines = kRecentLines;
    std::lock_guard lock(g_recent_mutex);
    uint64_t total = g_recent_count;
    uint64_t n = total < static_cast<uint64_t>(max_lines) ? total : static_cast<uint64_t>(max_lines);
    size_t off = 0;
    for (uint64_t i = total - n; i < total; ++i) {
        const char* src = g_recent[i % kRecentLines];
        size_t len = std::strlen(src);
        if (off + len + 2 > cap) break;
        if (off > 0) out[off++] = '\n';
        std::memcpy(out + off, src, len);
        off += len;
    }
    out[off] = '\0';
    return off;
}

bool log_first_time(const char* key) {
    if (!key) return false;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const char* p = key; *p; ++p) h = (h ^ static_cast<uint8_t>(*p)) * 0x100000001b3ULL;
    static std::mutex s_mtx;
    static std::unordered_set<uint64_t> s_seen;
    std::lock_guard lock(s_mtx);
    if (s_seen.size() >= 65536) return false;
    return s_seen.insert(h).second;
}

void log_msg(LogLevel level, const char* tag, const char* fmt, ...) {
    if (static_cast<int>(level) < static_cast<int>(g_min_level.load(std::memory_order_relaxed))) {
        return;
    }
    char buf[2048];
    buf[0] = '\0';  // a format error (vsnprintf < 0) logs an empty line, not stack bytes
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    push_recent_line(level, tag, buf);

    LogSinkFn sink = nullptr;
    int fd = -1;
    bool logcat = true;
    {
        std::lock_guard lock(g_log_mutex);
        sink = g_custom_sink;
        fd = g_log_fd.load(std::memory_order_relaxed);
        logcat = g_also_logcat;
    }

    char line[2304];
    size_t line_len = 0;
    if (fd >= 0) {
        char ts[32];
        format_timestamp(ts, sizeof(ts));
        int n = std::snprintf(line, sizeof(line), "[%s] [%s/%s] %s\n",
                              ts, level_str(level), tag ? tag : "MLR", buf);
        if (n > 0) {
            line_len = static_cast<size_t>(n < static_cast<int>(sizeof(line)) ? n : static_cast<int>(sizeof(line)) - 1);
            line[line_len - 1] = '\n';  // a truncated line still ends the line
        }
    }
#ifdef __ANDROID__
    const bool to_logcat = logcat && !sink;
#else
    const bool to_logcat = false;
    if (!sink) std::fprintf(stderr, "[%s/%s] %s\n", level_str(level), tag ? tag : "MLR", buf);
#endif

    if (line_len > 0 || to_logcat) {
        start_writer();
        size_t queued = 0;
        {
            std::lock_guard qlock(g_q_mtx);
            g_q_file.append(line, line_len);
            if (to_logcat) {
                g_q_logcat.push_back(static_cast<char>(level));
                g_q_logcat.append(tag ? tag : "MLR");
                g_q_logcat.push_back('\0');
                g_q_logcat.append(buf);
                g_q_logcat.push_back('\0');
            }
            queued = g_q_file.size() + g_q_logcat.size();
        }
        if (level == LogLevel::Error || queued >= kQueueSyncBytes) {
            drain_queue();
        } else if (queued >= kQueueWakeBytes) {
            g_q_cv.notify_one();
        }
    }

    if (sink) sink(level, tag, buf);
}

}  // namespace machlator
