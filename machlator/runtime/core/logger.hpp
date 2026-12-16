#pragma once

#include <cstdarg>
#include <cstdio>

namespace machlator {

enum class LogLevel {
    Debug = 0,
    Info = 1,
    Warn = 2,
    Error = 3,
};

using LogSinkFn = void (*)(LogLevel level, const char* tag, const char* msg);

void set_log_sink(LogSinkFn sink);
void set_min_log_level(LogLevel level);
// The level set_min_log_level set (Info until then): lines below it are dropped before they are formatted.
LogLevel min_log_level();
bool enable_file_logging(const char* file_path, bool also_logcat = true);
void disable_file_logging();
int get_log_file_fd();
// Info / Warn / Debug lines are written by a background thread in batches (Error lines drain synchronously).
// flush_log() writes everything queued so far; call it before fsync(get_log_file_fd()) or _exit().
void flush_log();
// Crash-handler variant: never blocks on a lock the faulting thread may hold (lines may be lost then).
void flush_log_from_crash();
// Unbuffered write to the log file (crash handlers); call flush_log_from_crash() first to keep the order.
void write_raw_log(const char* data, size_t len);
// Copies up to `max_lines` most recent log lines (oldest first, '\n'-separated,
// each already truncated to a short single-line form) into `out`.
// Returns the number of bytes written (excluding the terminating NUL).
size_t get_recent_log_lines(char* out, size_t cap, int max_lines);
// True the first time `key` is passed in this run (thread-safe; keys are kept as 64-bit hashes, at most 65536). For
// Info lines of calls the game repeats with the same arguments all game long: each distinct one is logged once. Up to
// 0.1.57 supportsFamily:, sysctlbyname and pak opens wrote ~110 lines per second of gameplay (log 162639).
bool log_first_time(const char* key);
void log_msg(LogLevel level, const char* tag, const char* fmt, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;

}  // namespace machlator

#define MLR_LOGD(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Debug, (tag), __VA_ARGS__)
#define MLR_LOGI(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Info, (tag), __VA_ARGS__)
#define MLR_LOGW(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Warn, (tag), __VA_ARGS__)
#define MLR_LOGE(tag, ...) ::machlator::log_msg(::machlator::LogLevel::Error, (tag), __VA_ARGS__)
