#include "game_runner.hpp"
#include "cpu_compat.hpp"
#include "cpu_profiler.hpp"
#include "engine_module.hpp"
#include "game_profile.hpp"
#include "program_image.hpp"
#include "runner_markers.hpp"
#include "verified_patch.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csetjmp>
#include <csignal>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <iterator>
#include <link.h>
#include <malloc.h>
#include <map>
#include <memory>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <time.h>
#include <unordered_map>
#include <sys/mman.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <thread>
#include <ucontext.h>
#include <unistd.h>
#include <unordered_set>
#include <vector>

#include "../audio/audio_shim.hpp"
#include "../core/device_info.hpp"
#include "../core/logger.hpp"
#include "../core/trampoline_pool.hpp"
#include "../darwin/darwin_abi.hpp"
#include "../darwin/gog_services.hpp"
#include "../darwin/playfab_party_stub.hpp"
#include "../darwin/darwin_crt.hpp"
#include "../darwin/darwin_libsystem_ext.hpp"
#include "../darwin/darwin_sync.hpp"
#include "../darwin/libcxx_bridge.hpp"
#include "../darwin/thread_placement.hpp"
#include "../darwin/thread_policy.hpp"
#include "../frameworks/darwin_compat_shims.hpp"
#include "../frameworks/discord_stub.hpp"
#include "../frameworks/frameworks_core.hpp"
#include "../frameworks/frameworks_ext.hpp"
#include "../frameworks/host_net.hpp"
#include "../graphics/metal/metal_api.hpp"
#include "../graphics/metal/metal_runtime_particles.hpp"
#include "../graphics/metal/metal_shaders.hpp"
#include "../graphics/framegen/lsfg_host.hpp"
#include "../graphics/mvk/mvk_direct.hpp"
#include "../graphics/vulkan/gpu_turbo.hpp"
#include "../graphics/vulkan/perf_hint.hpp"
#include "../graphics/metal/spirv_relaxed.hpp"
#include "../graphics/vulkan/vk_context.hpp"
#include "../loader/dyld_compat.hpp"
#include "../loader/macho_functions.hpp"
#include "../loader/symbol_resolver.hpp"
#include "../objc/objc_runtime.hpp"
#include "../vfs/net_vfs.hpp"

extern "C" void darwin_set_reported_memory(uint64_t bytes);  // darwin_sysctl_env.cpp
extern "C" uint64_t darwin_reported_memory_override();       // darwin_sysctl_env.cpp: 0 = the device's RAM

extern "C" void darwin_set_qos_mapping_enabled(bool enabled);  // darwin_threads.cpp
extern "C" void darwin_set_epic_exchange_code(const char* code);  // darwin_sysctl_env.cpp (eos_login)
extern "C" void darwin_set_program_args(int argc, char** argv, char** envp);  // darwin_sysctl_env.cpp

// Calls fn(arg) with the stack pointer at stack_top (16-byte aligned) and returns on the caller's stack. An ordinary
// out-of-line call for the compiler (every caller-saved register, v0-v31 included, is clobbered as by any call;
// x19 / x29 / x30 are saved here), with CFI through the frame pointer so unwinders (C++ exceptions, debuggerd)
// get from the new stack back to the caller's. It replaced inline asm whose register inputs and clobber list the
// compiler could not fully see (x4 / x5 inputs left as if unchanged, v-registers undeclared).
extern "C" void mlr_call_on_stack(void* arg, void (*fn)(void*), void* stack_top);
#if defined(__aarch64__)
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".global mlr_call_on_stack\n"
    ".hidden mlr_call_on_stack\n"
    ".type mlr_call_on_stack, %function\n"
    "mlr_call_on_stack:\n"
    "  .cfi_startproc\n"
    "  stp x29, x30, [sp, #-32]!\n"
    "  .cfi_def_cfa_offset 32\n"
    "  .cfi_offset w30, -24\n"
    "  .cfi_offset w29, -32\n"
    "  str x19, [sp, #16]\n"
    "  .cfi_offset w19, -16\n"
    "  mov x29, sp\n"
    "  .cfi_def_cfa w29, 32\n"
    "  mov x19, sp\n"
    "  mov sp, x2\n"
    "  blr x1\n"
    "  mov sp, x19\n"
    "  ldr x19, [sp, #16]\n"
    "  ldp x29, x30, [sp], #32\n"
    "  .cfi_def_cfa wsp, 0\n"
    "  .cfi_restore w19\n"
    "  .cfi_restore w29\n"
    "  .cfi_restore w30\n"
    "  ret\n"
    "  .cfi_endproc\n"
    ".size mlr_call_on_stack, .-mlr_call_on_stack\n");
#else
extern "C" void mlr_call_on_stack(void* arg, void (*fn)(void*), void*) { fn(arg); }
#endif

namespace machlator::darwin {
void init_darwin_sys_context(loader::DyldRuntime* dyld, const std::string& exe_path);  // darwin_sysctl_env.cpp
}

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

std::mutex g_store_args_mtx;
std::vector<std::string> g_store_args;  // set_store_args: for the next start only

std::vector<std::string> take_store_args() {
    std::lock_guard lk(g_store_args_mtx);
    std::vector<std::string> out;
    out.swap(g_store_args);
    return out;
}
// set_launch_script (0.2.17): what the bundle's launch script (launcher.sh / Launch.sh) asks for, as the launcher read
// it (LaunchScript.kt: parsed as data, never run). For the next start only.
struct LaunchScriptSettings {
    std::vector<std::string> args;
    std::vector<std::pair<std::string, std::string>> env;
    std::string cwd;
};
LaunchScriptSettings g_launch_script;  // guarded by g_store_args_mtx
std::vector<std::string> g_script_args;  // this start's launch-script arguments (set before main, read once)
// This start's log file (RunnerConfig::log_file_path): Unity players get their own log next to it (run_game_main).
std::string g_run_log_path;
LaunchScriptSettings take_launch_script() {
    std::lock_guard lk(g_store_args_mtx);
    LaunchScriptSettings out;
    std::swap(out, g_launch_script);
    return out;
}
loader::DyldRuntime* g_dyld_for_crash = nullptr;
char g_crash_dump_dir[512] = {};  // folder of the log file: crash_*.spv go there (set before handlers)

// Return addresses of PAC-enabled host libraries (e.g. vulkan.adreno.so) carry the signature in the bits
// above the virtual address size. Android arm64 kernels use 39- or 48-bit user VAs; set at install time.
uintptr_t g_va_mask = ~static_cast<uintptr_t>(0);

void init_va_mask() {
    int probe = 0;
    const auto stack_addr = reinterpret_cast<uintptr_t>(&probe);
    g_va_mask = (stack_addr < (1ULL << 39)) ? ((1ULL << 39) - 1) : ((1ULL << 48) - 1);
}

void emit_crash_line(const char* line) {
    if (!line) return;
    size_t len = std::strlen(line);
    // stderr is redirected into the log file when file logging is on: write once.
    if (get_log_file_fd() >= 0) {
        write_raw_log(line, len);
    } else {
        std::fwrite(line, 1, len, stderr);
    }
}

// Host libraries (address range and file name), copied with dl_iterate_phdr when the crash handlers are installed.
// The crash handler names host addresses from this table: dladdr takes the dynamic linker's lock, and a fault while
// another thread holds it (dlopen of a Vulkan driver, of a shader compiler library) would hang the handler and lose
// both our report and debuggerd's tombstone. Libraries loaded later show as bare addresses in our report; the
// tombstone that follows it names them.
struct HostModule {
    uintptr_t start;
    uintptr_t end;
    char name[80];
};
constexpr int kMaxHostModules = 512;
HostModule g_host_modules[kMaxHostModules];
std::atomic<int> g_host_module_count{0};

int collect_host_module(dl_phdr_info* info, size_t, void* data) {
    auto* n = static_cast<int*>(data);
    if (*n >= kMaxHostModules) return 1;
    uintptr_t lo = UINTPTR_MAX, hi = 0;
    for (int i = 0; i < info->dlpi_phnum; ++i) {
        const ElfW(Phdr)& ph = info->dlpi_phdr[i];
        if (ph.p_type != PT_LOAD) continue;
        lo = std::min<uintptr_t>(lo, info->dlpi_addr + ph.p_vaddr);
        hi = std::max<uintptr_t>(hi, info->dlpi_addr + ph.p_vaddr + ph.p_memsz);
    }
    if (lo >= hi) return 0;
    HostModule& m = g_host_modules[*n];
    m.start = lo;
    m.end = hi;
    const char* path = (info->dlpi_name && info->dlpi_name[0]) ? info->dlpi_name : "<main program>";
    const char* slash = std::strrchr(path, '/');
    std::snprintf(m.name, sizeof(m.name), "%s", slash ? slash + 1 : path);
    ++*n;
    return 0;
}

void snapshot_host_modules() {
    g_host_module_count.store(0, std::memory_order_release);  // a crash meanwhile sees no host names, not torn ones
    int n = 0;
    dl_iterate_phdr(&collect_host_module, &n);
    g_host_module_count.store(n, std::memory_order_release);
}

// Async-signal-safe: the runtime's image table (lock-free) and the host module snapshot; no dladdr.
void describe_addr(uintptr_t addr, const char* prefix) {
    char buf[256];
    uintptr_t base = 0;
    const char* img_name = nullptr;
    if (g_dyld_for_crash && g_dyld_for_crash->find_image_for_address(addr, base, img_name)) {
        std::snprintf(buf, sizeof(buf), "  %s0x%llx (%s + 0x%llx)\n", prefix, static_cast<unsigned long long>(addr),
                      img_name ? img_name : "<macho>", static_cast<unsigned long long>(addr - base));
        emit_crash_line(buf);
        return;
    }
    const int n = g_host_module_count.load(std::memory_order_acquire);
    for (int i = 0; i < n; ++i) {
        const HostModule& m = g_host_modules[i];
        if (addr >= m.start && addr < m.end) {
            std::snprintf(buf, sizeof(buf), "  %s0x%llx (%s + 0x%llx)\n", prefix, static_cast<unsigned long long>(addr),
                          m.name, static_cast<unsigned long long>(addr - m.start));
            emit_crash_line(buf);
            return;
        }
    }
    std::snprintf(buf, sizeof(buf), "  %s0x%llx (<unknown>)\n",
                  prefix, static_cast<unsigned long long>(addr));
    emit_crash_line(buf);
}

// Reads 16 bytes for the crash handler's frame walk without faulting (write(2) on a pipe returns EFAULT for
// unmapped memory): a second fault inside the handler would be fatal at once, without any report or tombstone.
// Its own pipe: the stall sampler's may be in use on another thread.
int g_crash_probe_pipe[2] = {-1, -1};

bool crash_probe_read16(uintptr_t addr, uintptr_t out[2]) {
    if (g_crash_probe_pipe[1] < 0) return false;
    const ssize_t w = ::write(g_crash_probe_pipe[1], reinterpret_cast<const void*>(addr), 16);
    if (w <= 0) return false;
    const ssize_t r = ::read(g_crash_probe_pipe[0], out, static_cast<size_t>(w));  // drains a partial write too
    return w == 16 && r == 16;
}

// A short text at `p` for the crash report: 8-bit, UTF-16 or UTF-32 (a Mac build's wchar_t; Unreal's TCHAR is one
// of the two wide forms), at least 4 printable characters. Names of the engine's objects (render graph resources and
// passes, uobjects) are reached this way from the registers. Async-signal-safe: reads through the probe pipe.
bool crash_probe_text(uintptr_t p, char* out, size_t out_size) {
    uint8_t b[64];
    for (int i = 0; i < 4; ++i) {
        if (!crash_probe_read16(p + 16 * i, reinterpret_cast<uintptr_t*>(b + 16 * i))) {
            if (i == 0) return false;
            std::memset(b + 16 * i, 0, sizeof(b) - 16 * static_cast<size_t>(i));
            break;
        }
    }
    auto printable = [](uint32_t c) { return c >= 0x20 && c < 0x7f; };
    for (int width : {1, 2, 4}) {
        size_t n = 0;
        bool ok = true;
        for (size_t i = 0; i + static_cast<size_t>(width) <= sizeof(b) && n + 1 < out_size; i += static_cast<size_t>(width)) {
            uint32_t c = b[i];
            for (int k = 1; k < width; ++k) c |= static_cast<uint32_t>(b[i + static_cast<size_t>(k)]) << (8 * k);
            if (c == 0) break;
            if (!printable(c)) {
                ok = false;
                break;
            }
            out[n++] = static_cast<char>(c);
        }
        if (ok && n >= 4) {
            out[n] = '\0';
            return true;
        }
    }
    return false;
}

// Memory behind the general registers that hold readable pointers: 8 words each, and for every word that points into
// a Mach-O image (a vtable: the object's class) or at a text (an object's name) what it points at. A null field
// dereferenced by the game (Frostpunk 2, 0.1.78: SIGSEGV at 0x58 reading [x2 + 0x58] with x2 = [x1 + 0x30] in the
// render graph's pass parameter walk) then shows whose field it was. Data faults only (SEGV, BUS); bounded output.
void dump_register_memory(const ucontext_t* uc) {
#if defined(__aarch64__)
    uintptr_t seen[29];
    int n_seen = 0, dumped = 0;
    emit_crash_line("  Memory at the registers (8 words; '-> image+off' = vtable or code, \"..\" = text):\n");
    for (int r = 0; r <= 28 && dumped < 14; ++r) {
        const uintptr_t v = (static_cast<uintptr_t>(uc->uc_mcontext.regs[r]) & g_va_mask) & ~uintptr_t{7};
        if (v < 0x10000) continue;
        bool dup = false;
        for (int i = 0; i < n_seen; ++i) dup = dup || seen[i] == v;
        if (dup) continue;
        seen[n_seen++] = v;
        uintptr_t q[8];
        int words = 0;
        for (int i = 0; i < 4; ++i) {
            if (!crash_probe_read16(v + 16 * i, q + 2 * i)) break;
            words += 2;
        }
        if (words == 0) continue;
        ++dumped;
        char line[320];
        {
            char own[64];
            if (crash_probe_text(v, own, sizeof(own)) && std::strstr(own, "PASSWORD=")) {
                std::snprintf(line, sizeof(line), "  [x%d] 0x%llx: (a text with a secret, not shown)\n", r,
                              static_cast<unsigned long long>(v));
                emit_crash_line(line);
                continue;
            }
        }
        int n = std::snprintf(line, sizeof(line), "  [x%d] 0x%llx:", r, static_cast<unsigned long long>(v));
        for (int i = 0; i < words && n > 0 && static_cast<size_t>(n) < sizeof(line); ++i) {
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), " %llx",
                               static_cast<unsigned long long>(q[i]));
        }
        if (n > 0 && static_cast<size_t>(n) < sizeof(line)) std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "\n");
        emit_crash_line(line);
        for (int i = 0; i < words; ++i) {
            const uintptr_t w = q[i] & g_va_mask;
            if (w < 0x10000) continue;
            uintptr_t base = 0;
            const char* img = nullptr;
            if (g_dyld_for_crash && g_dyld_for_crash->find_image_for_address(w, base, img)) {
                const char* slash = img ? std::strrchr(img, '/') : nullptr;
                std::snprintf(line, sizeof(line), "      +0x%02x -> %s+0x%llx\n", i * 8,
                              slash ? slash + 1 : (img ? img : "<macho>"), static_cast<unsigned long long>(w - base));
                emit_crash_line(line);
                continue;
            }
            char text[64];
            if (crash_probe_text(w, text, sizeof(text))) {
                // Secrets among the game's arguments (the store's one-time sign-in code, -AUTH_PASSWORD=...: the
                // 0.1.87 crash report showed it through argv) stay out of the log.
                if (const char* eq = std::strstr(text, "PASSWORD=")) {
                    const size_t at = static_cast<size_t>(eq - text) + 9;
                    std::snprintf(text + at, sizeof(text) - at, "<hidden>");
                }
                std::snprintf(line, sizeof(line), "      +0x%02x -> \"%s\"\n", i * 8, text);
                emit_crash_line(line);
            }
        }
    }
#else
    (void)uc;
#endif
}

// A trap or abort is usually the game's own assert: its message was just formatted into a buffer and a register
// still points into it (Cyberpunk 2077 2026-12-07, vivo I2405: brk in baseEngineInit.cpp, x4 = 0x107eb7ef1 inside
// the assert reporter's 1 KiB buffer at 0x107eb7ec8, "Not all Gathered Resources were loaded!\r\n%hs" with the list
// of resources). For each register pointing at 8-bit text: the whole text around it (back to its start, up to 1 KiB
// before; up to 900 characters), control characters shown as \r \n \t. Async-signal-safe: probe pipe reads only.
void dump_register_texts(const ucontext_t* uc) {
#if defined(__aarch64__)
    uintptr_t seen[29];
    int n_seen = 0, shown = 0;
    bool header = false;
    for (int r = 0; r <= 28 && shown < 6; ++r) {
        const uintptr_t v = static_cast<uintptr_t>(uc->uc_mcontext.regs[r]) & g_va_mask;
        if (v < 0x10000) continue;
        auto text_byte = [](uint8_t c) { return (c >= 0x20 && c < 0x7f) || c == '\r' || c == '\n' || c == '\t'; };
        // The register's own byte must be text (or the NUL ending one).
        uintptr_t blk[2];
        if (!crash_probe_read16(v & ~uintptr_t{15}, blk)) continue;
        const uint8_t own = reinterpret_cast<const uint8_t*>(blk)[v & 15];
        if (!text_byte(own)) continue;
        // Back to the start: 16-byte blocks, up to 1 KiB.
        uintptr_t start = v;
        for (uintptr_t blk_at = v & ~uintptr_t{15}; blk_at + 1024 > v && blk_at >= 0x10000; blk_at -= 16) {
            uintptr_t q[2];
            if (!crash_probe_read16(blk_at, q)) break;
            const auto* b = reinterpret_cast<const uint8_t*>(q);
            int i = blk_at == (v & ~uintptr_t{15}) ? static_cast<int>(v & 15) : 15;
            bool stop = false;
            for (; i >= 0; --i) {
                if (!text_byte(b[i])) {
                    stop = true;
                    break;
                }
                start = blk_at + static_cast<uintptr_t>(i);
            }
            if (stop) break;
        }
        bool dup = false;
        for (int i = 0; i < n_seen; ++i) dup = dup || seen[i] == start;
        if (dup) continue;
        seen[n_seen++] = start;
        // Forward from the start: up to 900 characters, escaped.
        char line[1100];
        int n = std::snprintf(line, sizeof(line), "  [x%d] text at 0x%llx: \"", r, static_cast<unsigned long long>(start));
        int chars = 0;
        bool done = false;
        for (uintptr_t at = start & ~uintptr_t{15}; !done && chars < 900; at += 16) {
            uintptr_t q[2];
            if (!crash_probe_read16(at, q)) break;
            const auto* b = reinterpret_cast<const uint8_t*>(q);
            for (int i = at < start ? static_cast<int>(start & 15) : 0; i < 16 && chars < 900; ++i) {
                const uint8_t c = b[i];
                if (!text_byte(c)) {
                    done = true;
                    break;
                }
                if (static_cast<size_t>(n) + 4 >= sizeof(line)) {
                    done = true;
                    break;
                }
                if (c == '\r' || c == '\n' || c == '\t') {
                    line[n++] = '\\';
                    line[n++] = c == '\r' ? 'r' : c == '\n' ? 'n' : 't';
                } else {
                    line[n++] = static_cast<char>(c);
                }
                ++chars;
            }
        }
        if (chars < 8) continue;  // a few bytes that happen to be printable
        line[n] = '\0';
        if (std::strstr(line, "PASSWORD=")) continue;  // the store's sign-in secret stays out of the log
        if (!header) {
            emit_crash_line("  Texts at the registers (a game's assert message is usually among them):\n");
            header = true;
        }
        std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n), "\"%s\n", chars >= 900 ? " (cut)" : "");
        emit_crash_line(line);
        ++shown;
    }
#else
    (void)uc;
#endif
}

// The fatal signals we report on. Their previous actions (debuggerd's handler as bionic and ART's sigchain hand
// them back) are kept: after our report the signal goes on to that handler, which writes the tombstone and ends the
// process with the original signal, as without us.
constexpr int kCrashSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGABRT, SIGFPE, SIGTRAP, SIGSYS};
struct sigaction g_prev_actions[NSIG];
bool g_prev_saved[NSIG] = {};
std::atomic<pid_t> g_crash_tid{0};      // thread writing the report; 0 = none yet
std::atomic<bool> g_crash_report_done{false};

bool is_real_handler(const struct sigaction& sa) {
    return (sa.sa_flags & SA_SIGINFO) ? sa.sa_sigaction != nullptr
                                      : (sa.sa_handler != SIG_DFL && sa.sa_handler != SIG_IGN);
}

// Hands a fatal signal on to the action before ours. Without one, the default action is restored and the signal
// raised again for software signals (abort, kill); a hardware fault simply happens again when the handler returns.
void chain_to_previous(int sig, siginfo_t* info, void* uctx) {
    if (sig > 0 && sig < NSIG && g_prev_saved[sig] && is_real_handler(g_prev_actions[sig])) {
        const struct sigaction& prev = g_prev_actions[sig];
        if (prev.sa_flags & SA_SIGINFO) {
            prev.sa_sigaction(sig, info, uctx);
        } else {
            prev.sa_handler(sig);
        }
        return;
    }
    struct sigaction dfl{};
    dfl.sa_handler = SIG_DFL;
    sigemptyset(&dfl.sa_mask);
    sigaction(sig, &dfl, nullptr);
    if (!info || info->si_code <= 0) {
        syscall(SYS_rt_tgsigqueueinfo, getpid(), gettid(), sig, info);
    }
}

void crash_handler(int sig, siginfo_t* info, void* uctx_raw) {
    const int saved_errno = errno;
    auto* uc = static_cast<ucontext_t*>(uctx_raw);
#if defined(__aarch64__)
    // A call into the zeroed data slot of an unresolved import (a function the image only took the address of): not
    // a crash, the call goes to the logging trampoline ("CALL UNRESOLVED ...", returns 0) with its own return address.
    if (uc && (sig == SIGSEGV || sig == SIGILL || sig == SIGBUS)) {
        uint64_t x16 = 0, new_pc = 0;
        if (redirect_data_slot_call(static_cast<uintptr_t>(uc->uc_mcontext.pc), &x16, &new_pc)) {
            uc->uc_mcontext.regs[16] = x16;
            uc->uc_mcontext.pc = new_pc;
            errno = saved_errno;
            return;
        }
    }
#endif
    // A fault in the guest's JIT code that the guest's own handler turns into an exception (Mono: a managed
    // NullReferenceException): not a crash either.
    if (darwin::guest_fault_dispatch(sig, info, uctx_raw)) {
        errno = saved_errno;
        return;
    }
    const auto self = static_cast<pid_t>(gettid());
    // The KGSL power setting outlives the process: put it back first, whatever happens below.
    gfx::vk::restore_gpu_power_signal_safe();
    // One report at a time. A fault inside our own report (same thread) goes straight on to the previous handler;
    // another thread that faults meanwhile waits for the report (up to 2 s, so debuggerd does not stop the process
    // in the middle of it), adds one line and then goes on as well.
    pid_t expected = 0;
    if (!g_crash_tid.compare_exchange_strong(expected, self, std::memory_order_acq_rel)) {
        if (expected != self) {
            for (int i = 0; i < 200 && !g_crash_report_done.load(std::memory_order_acquire); ++i) {
                const timespec ts{0, 10'000'000};
                nanosleep(&ts, nullptr);
            }
            char line[160];
            std::snprintf(line, sizeof(line), "[CRASH SIGNAL %d on thread %d as well, during the report of thread %d] "
                          "addr=%p\n", sig, static_cast<int>(self), static_cast<int>(expected),
                          info ? info->si_addr : nullptr);
            emit_crash_line(line);
#if defined(__aarch64__)
            if (uc) describe_addr(static_cast<uintptr_t>(uc->uc_mcontext.pc) & g_va_mask, "PC: ");
#endif
        }
        errno = saved_errno;
        chain_to_previous(sig, info, uctx_raw);
        return;
    }
#if defined(__aarch64__)
    uintptr_t pc = uc ? static_cast<uintptr_t>(uc->uc_mcontext.pc) : 0;
    uintptr_t lr = uc ? static_cast<uintptr_t>(uc->uc_mcontext.regs[30]) : 0;
    uintptr_t fp = uc ? static_cast<uintptr_t>(uc->uc_mcontext.regs[29]) : 0;
    uintptr_t sp = uc ? static_cast<uintptr_t>(uc->uc_mcontext.sp) : 0;
    uintptr_t x0 = uc ? static_cast<uintptr_t>(uc->uc_mcontext.regs[0]) : 0;
    uintptr_t x1 = uc ? static_cast<uintptr_t>(uc->uc_mcontext.regs[1]) : 0;
#else
    uintptr_t pc = 0, lr = 0, fp = 0, sp = 0, x0 = 0, x1 = 0;
#endif
    flush_log_from_crash();  // queued log lines go before the crash report
    char thread_name[17] = {};
    prctl(PR_GET_NAME, thread_name, 0, 0, 0);
    char hdr[320];
    // SIGALRM is the launcher's test timer ("alarm" setting), not a fault: say so in the header.
    if (sig == SIGALRM) {
        std::snprintf(hdr, sizeof(hdr),
                      "\n[TEST TIMER EXPIRED: launcher alarm, signal %d - not a crash] addr=%p SP=0x%llx "
                      "x0=0x%llx x1=0x%llx\n",
                      sig, info ? info->si_addr : nullptr, static_cast<unsigned long long>(sp),
                      static_cast<unsigned long long>(x0), static_cast<unsigned long long>(x1));
    } else {
        // si_code tells a fault (SEGV_MAPERR 1, SEGV_ACCERR 2, BUS_ADRALN 1, TRAP_BRKPT 1, SYS_SECCOMP 1, ...) from a
        // signal sent by a thread (negative: abort, tgkill); for SIGSYS the refused system call is named.
        int n = std::snprintf(hdr, sizeof(hdr), "\n[CRASH SIGNAL %d code %d] thread %d '%s' addr=%p SP=0x%llx "
                              "x0=0x%llx x1=0x%llx", sig, info ? info->si_code : 0, static_cast<int>(self),
                              thread_name, info ? info->si_addr : nullptr, static_cast<unsigned long long>(sp),
                              static_cast<unsigned long long>(x0), static_cast<unsigned long long>(x1));
        if (sig == SIGSYS && info && n > 0 && static_cast<size_t>(n) < sizeof(hdr)) {
            n += std::snprintf(hdr + n, sizeof(hdr) - static_cast<size_t>(n), " syscall=%d (refused by seccomp)",
                               info->si_syscall);
        }
        if (n > 0 && static_cast<size_t>(n) < sizeof(hdr)) {
            std::snprintf(hdr + n, sizeof(hdr) - static_cast<size_t>(n), "\n");
        }
    }
    emit_crash_line(hdr);
#if defined(__aarch64__)
    // Every general register: a bad pointer usually sits in a callee-saved one (table base, loop cursor), and x0/x1
    // alone did not say which slot of the game's registry was garbage in the 0.1.106 benchmark crash.
    if (uc && sig != SIGALRM) {
        char regs[160];
        for (int r = 2; r <= 28; r += 4) {
            int n = 0;
            for (int k = r; k < r + 4 && k <= 28; ++k) {
                n += std::snprintf(regs + n, sizeof(regs) - static_cast<size_t>(n), "  x%d=0x%llx", k,
                                   static_cast<unsigned long long>(uc->uc_mcontext.regs[k]));
            }
            std::snprintf(regs + n, sizeof(regs) - static_cast<size_t>(n), "\n");
            emit_crash_line(regs);
        }
    }
#endif
    describe_addr(pc & g_va_mask, "PC: ");
    describe_addr(lr & g_va_mask, "LR: ");
    for (int depth = 0; depth < 24 && fp >= sp && fp < sp + 8ULL * 1024 * 1024 && (fp & 0x7) == 0; ++depth) {
        uintptr_t frame[2];
        if (!crash_probe_read16(fp, frame)) break;
        uintptr_t next_fp = frame[0];
        uintptr_t ret_lr = frame[1] & g_va_mask;
        if (ret_lr == 0) break;
        char tag[16];
        std::snprintf(tag, sizeof(tag), "#%02d ", depth);
        describe_addr(ret_lr, tag);
        if (next_fp <= fp) break;
        fp = next_fp;
    }
    if (uc && (sig == SIGSEGV || sig == SIGBUS)) dump_register_memory(uc);
    if (sig == SIGTRAP || sig == SIGABRT) {
        // In plain words for whoever reads the log: the game ended itself; its message and what happened to its files.
        emit_crash_line(sig == SIGTRAP
                            ? "\n  The game stopped on its own check (a breakpoint in its code, usually a failed assert). "
                              "Its message is among the texts below.\n"
                            : "\n  The game aborted itself (abort(): a failed check or an unhandled error). Its message "
                              "is among the texts below, if it left one.\n");
        if (uc) dump_register_texts(uc);
        darwin::write_file_io_report(&emit_crash_line, true);
    } else if (sig != SIGALRM) {
        darwin::write_file_io_report(&emit_crash_line, false);
    }
    // A fault inside the Vulkan driver's shader compiler: name the pipeline(s) and dump the SPIR-V.
    gfx::metal::report_pipelines_in_flight(static_cast<int>(self), g_crash_dump_dir, emit_crash_line);
    if (sig != SIGALRM) {
        emit_crash_line("  (the signal goes on to the system's crash handler: the tombstone has every thread)\n");
    }
    int fd = get_log_file_fd();
    if (fd >= 0) ::fsync(fd);
    g_crash_report_done.store(true, std::memory_order_release);
    if (sig == SIGALRM) _exit(128 + sig);  // the test timer ends the run quietly, as before
    errno = saved_errno;
    chain_to_previous(sig, info, uctx_raw);
}

// SIGTERM (the system or a debugger stopping the process; the low-memory killer and force-stop use SIGKILL, which
// nothing can catch): GPU power management back, the queued log lines out, then the previous action.
void term_handler(int sig, siginfo_t* info, void* uctx) {
    const int saved_errno = errno;
    gfx::vk::restore_gpu_power_signal_safe();
    flush_log_from_crash();
    emit_crash_line("\n[SIGTERM: the process is being stopped; GPU power management restored]\n");
    errno = saved_errno;
    chain_to_previous(sig, info, uctx);
}

// bionic gives the main thread and every thread it creates (pthread_create, which the game's threads also go
// through, and the Java-created runner thread) an alternate signal stack (32 KiB on 64-bit), and SA_ONSTACK runs
// the handlers on it, so a stack overflow is reported too. This checks the runner thread (the size is logged) and
// adds a stack where none is set.
void ensure_alt_signal_stack() {
    stack_t cur{};
    if (sigaltstack(nullptr, &cur) == 0 && !(cur.ss_flags & SS_DISABLE) && cur.ss_size >= 16 * 1024) {
        MLR_LOGI(kTag, "Crash handlers run on the thread's alternate signal stack (%zu KiB)", cur.ss_size / 1024);
        return;
    }
    constexpr size_t kAltStack = 64 * 1024;
    void* mem = mmap(nullptr, kAltStack, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED) {
        MLR_LOGW(kTag, "No alternate signal stack on this thread and mmap for one failed (errno %d)", errno);
        return;
    }
    stack_t ss{};
    ss.ss_sp = mem;
    ss.ss_size = kAltStack;
    if (sigaltstack(&ss, nullptr) != 0) {
        MLR_LOGW(kTag, "sigaltstack failed (errno %d): crash handlers run on the faulting stack", errno);
        munmap(mem, kAltStack);
        return;
    }
    MLR_LOGW(kTag, "This thread had no alternate signal stack (flags 0x%x, %zu bytes); a %zu KiB one was added",
             cur.ss_flags, cur.ss_size, kAltStack / 1024);
}

// --- Frame-stall sampler ---------------------------------------------------------------------------
// When no frame has been presented for kStallNs, every thread is interrupted once with kSampleSig and its
// frame-pointer chain is captured; threads with guest (the game's images) or runtime frames are logged. This
// shows what the game waits on during multi-second stalls (e.g. the 5 s cadence seen in the intro).
constexpr int64_t kStallNs = 2'500'000'000LL;
constexpr int kMaxStallDumps = 3;
constexpr int kMaxSampleFrames = 24;

struct ThreadSample {
    std::atomic<int> state{0};  // 0 idle, 1 requested, 2 captured
    std::atomic<pid_t> tid{0};
    int count = 0;
    uintptr_t frames[kMaxSampleFrames]{};
};
ThreadSample g_sample;
int g_probe_pipe[2] = {-1, -1};

int sample_signal() { return SIGRTMIN + 7; }

// Reads 16 bytes at `addr` without faulting: write(2) on a pipe returns EFAULT for unmapped memory.
bool probe_read16(uintptr_t addr, uintptr_t out[2]) {
    if (g_probe_pipe[1] < 0) return false;
    if (::write(g_probe_pipe[1], reinterpret_cast<const void*>(addr), 16) != 16) return false;
    return ::read(g_probe_pipe[0], out, 16) == 16;
}

void sample_handler(int, siginfo_t*, void* uctx_raw) {
    const int saved_errno = errno;
    if (g_sample.state.load(std::memory_order_acquire) == 1 &&
        g_sample.tid.load(std::memory_order_acquire) == static_cast<pid_t>(syscall(SYS_gettid))) {
#if defined(__aarch64__)
        auto* uc = static_cast<ucontext_t*>(uctx_raw);
        int n = 0;
        g_sample.frames[n++] = static_cast<uintptr_t>(uc->uc_mcontext.pc) & g_va_mask;
        g_sample.frames[n++] = static_cast<uintptr_t>(uc->uc_mcontext.regs[30]) & g_va_mask;
        uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
        const uintptr_t sp = static_cast<uintptr_t>(uc->uc_mcontext.sp);
        while (n < kMaxSampleFrames && fp >= sp && fp < sp + 16ULL * 1024 * 1024 && (fp & 0x7) == 0) {
            uintptr_t rec[2];
            if (!probe_read16(fp, rec)) break;
            const uintptr_t ret = rec[1] & g_va_mask;
            if (ret == 0) break;
            g_sample.frames[n++] = ret;
            if (rec[0] <= fp) break;
            fp = rec[0];
        }
        g_sample.count = n;
#else
        (void)uctx_raw;
        g_sample.count = 0;
#endif
        g_sample.state.store(2, std::memory_order_release);
    }
    errno = saved_errno;
}

// "<game image>+0x3a89f8c" / "libmachlator.so+0x1234" / "0x...". Sampler thread only (not signal safe).
std::string short_addr(uintptr_t addr, bool* is_guest, bool* is_runtime) {
    char buf[160];
    uintptr_t base = 0;
    const char* name = nullptr;
    if (g_dyld_for_crash && g_dyld_for_crash->find_image_for_address(addr, base, name)) {
        const char* slash = name ? std::strrchr(name, '/') : nullptr;
        std::snprintf(buf, sizeof(buf), "%s+0x%llx", slash ? slash + 1 : (name ? name : "macho"),
                      static_cast<unsigned long long>(addr - base));
        if (is_guest) *is_guest = true;
        return buf;
    }
    Dl_info dli{};
    if (dladdr(reinterpret_cast<const void*>(addr), &dli) && dli.dli_fname) {
        const char* slash = std::strrchr(dli.dli_fname, '/');
        const char* base_name = slash ? slash + 1 : dli.dli_fname;
        if (is_runtime && std::strstr(base_name, "machlator")) *is_runtime = true;
        std::snprintf(buf, sizeof(buf), "%s+0x%llx", base_name,
                      static_cast<unsigned long long>(addr - reinterpret_cast<uintptr_t>(dli.dli_fbase)));
        return buf;
    }
    std::snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(addr));
    return buf;
}

std::string thread_name(pid_t tid) {
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/task/%d/comm", static_cast<int>(tid));
    char name[32] = {};
    if (FILE* f = std::fopen(path, "re")) {
        if (std::fgets(name, sizeof(name), f)) {
            name[std::strcspn(name, "\n")] = '\0';
        }
        std::fclose(f);
    }
    return name;
}

void dump_all_thread_stacks(double stall_s, uint64_t frame, bool compiling) {
    std::vector<pid_t> tids;
    if (DIR* d = opendir("/proc/self/task")) {
        while (dirent* e = readdir(d)) {
            if (e->d_name[0] >= '0' && e->d_name[0] <= '9') tids.push_back(static_cast<pid_t>(std::atoi(e->d_name)));
        }
        closedir(d);
    }
    const auto self = static_cast<pid_t>(syscall(SYS_gettid));
    MLR_LOGW(kTag, "Frame stall: no present for %.1f s after frame %llu%s -- sampling %zu threads "
             "(PC, LR, then return addresses)",
             stall_s, static_cast<unsigned long long>(frame), compiling ? " (a pipeline compile is in progress)" : "",
             tids.size());
    std::string others;
    uint32_t shown = 0, silent = 0;
    for (pid_t tid : tids) {
        if (tid == self) continue;
        // ART's own threads (garbage collector, JIT, finalizers) are left alone: they never run game code, and a
        // signal into the collector mid-mark is not worth the risk (0.1.59, after an ART GC abort in Stray, 151412).
        {
            const std::string n = thread_name(tid);
            if (n.rfind("HeapTaskDaemon", 0) == 0 || n.rfind("Finalizer", 0) == 0 ||
                n.rfind("ReferenceQueueD", 0) == 0 || n.rfind("Jit thread pool", 0) == 0 ||
                n.rfind("Signal Catcher", 0) == 0 || n.rfind("Profile Saver", 0) == 0 ||
                n.rfind("Runtime worker", 0) == 0 || n.rfind("ADB-JDWP", 0) == 0 || n.rfind("perfetto", 0) == 0) {
                continue;
            }
        }
        // Drain stale bytes a late handler might have left in the probe pipe.
        uintptr_t junk[2];
        while (::read(g_probe_pipe[0], junk, sizeof(junk)) > 0) {}
        g_sample.count = 0;
        g_sample.tid.store(tid, std::memory_order_release);
        g_sample.state.store(1, std::memory_order_release);
        if (syscall(SYS_tgkill, getpid(), tid, sample_signal()) != 0) {
            g_sample.state.store(0, std::memory_order_release);
            continue;
        }
        bool captured = false;
        for (int i = 0; i < 100; ++i) {  // up to ~100 ms
            if (g_sample.state.load(std::memory_order_acquire) == 2) {
                captured = true;
                break;
            }
            usleep(1000);
        }
        g_sample.state.store(0, std::memory_order_release);
        const std::string name = thread_name(tid);
        if (!captured) {
            ++silent;
            others += name + "(no reply) ";
            continue;
        }
        bool guest = false, runtime = false;
        std::string line;
        for (int i = 0; i < g_sample.count; ++i) {
            if (i) line += i == 1 ? " | " : " < ";
            line += short_addr(g_sample.frames[i], &guest, &runtime);
        }
        if (guest || runtime) {
            ++shown;
            MLR_LOGW(kTag, "  [tid %d '%s'] %s", static_cast<int>(tid), name.c_str(), line.c_str());
        } else {
            others += name + " ";
        }
    }
    MLR_LOGW(kTag, "Frame stall: %u threads with game/runtime frames shown, %u silent; other threads: %s", shown,
             silent, others.c_str());
}

void stall_sampler_main() {
    int dumps = 0;
    bool in_stall = false;
    int64_t stall_from = 0;  // last_present_ns when the stall was detected
    // A slow stretch is sampled too: frames still come, but at 3 a second or fewer for 30 s (Civilization VI 1.4.6
    // loads a map for many minutes at an even 2 fps while one thread spins in TBB, 0.2.90). Up to 3 such samples.
    constexpr int64_t kSlowWindowNs = 30'000'000'000LL;
    constexpr uint64_t kSlowMaxFrames = 90;
    int slow_dumps = 0;
    int64_t window_from = 0;
    uint64_t window_frames = 0;
    int64_t next_slow_ok = 0;
    // A game that never shows a first frame is sampled as well (Cyberpunk 2077's Epic copy, 0.3.21: black screen for
    // 12 minutes, the log stopped 3 s after the start and did not say what the threads waited for).
    constexpr int64_t kNoFrameAtNs[] = {20'000'000'000LL, 60'000'000'000LL, 180'000'000'000LL};
    constexpr int kNoFrameDumps = 3;
    int no_frame_dumps = 0;
    const int64_t started = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
    while (dumps < kMaxStallDumps || in_stall || slow_dumps < 3) {
        usleep(250 * 1000);
        gfx::metal::MetalPerfStats ps;
        gfx::metal::get_perf_stats(ps);
        const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count();
        if (ps.total_frames == 0 || ps.last_present_ns == 0) {
            // Back from the background counts as in front: only a drawable request, which such a game never makes, ends
            // surface_lost (Path of Exile, 0.3.89: the player left for 5 s at second 18, and no sample was ever taken).
            if (no_frame_dumps < kNoFrameDumps && now - started >= kNoFrameAtNs[no_frame_dumps] &&
                (!ps.surface_lost || ps.surface_back)) {
                ++no_frame_dumps;
                MLR_LOGW(kTag, "No first frame yet, %.0f s after the start -- what the threads are doing (sample %d of %d):",
                         static_cast<double>(now - started) * 1e-9, no_frame_dumps, kNoFrameDumps);
                dump_all_thread_stacks(static_cast<double>(now - started) * 1e-9, 0, ps.compiling_pipeline);
            }
            continue;
        }
        if (no_frame_dumps > 0) {
            MLR_LOGI(kTag, "First frame shown about %.0f s after the start", static_cast<double>(ps.last_present_ns - started) * 1e-9);
            no_frame_dumps = 0;
        }
        if (window_from == 0) {
            window_from = now;
            window_frames = ps.total_frames;
        } else if (now - window_from >= kSlowWindowNs) {
            const uint64_t made = ps.total_frames - window_frames;
            if (made > 0 && made <= kSlowMaxFrames && slow_dumps < 3 && now >= next_slow_ok && !ps.surface_lost) {
                ++slow_dumps;
                MLR_LOGW(kTag, "Slow frames: %llu frames in %.0f s -- what the threads are doing (sample %d of 3):",
                         static_cast<unsigned long long>(made), static_cast<double>(now - window_from) * 1e-9, slow_dumps);
                dump_all_thread_stacks(0.0, ps.total_frames, ps.compiling_pipeline);
                next_slow_ok = now + 60'000'000'000LL;  // a long slow stretch: the next sample a minute later
            }
            window_from = now;
            window_frames = ps.total_frames;
        }
        const int64_t gap = now - ps.last_present_ns;
        if (!in_stall && gap >= kStallNs && !ps.surface_lost) {
            in_stall = true;
            stall_from = ps.last_present_ns;
            ++dumps;
            dump_all_thread_stacks(static_cast<double>(gap) * 1e-9, ps.total_frames, ps.compiling_pipeline);
        } else if (in_stall && ps.last_present_ns != stall_from) {
            in_stall = false;
            MLR_LOGW(kTag, "Frame stall ended: %.2f s between frames %llu and %llu",
                     static_cast<double>(ps.last_present_ns - stall_from) * 1e-9,
                     static_cast<unsigned long long>(ps.total_frames - 1),
                     static_cast<unsigned long long>(ps.total_frames));
        }
    }
    MLR_LOGI(kTag, "Frame-stall sampler finished (%d dumps)", dumps);
}

void start_stall_sampler() {
    if (pipe2(g_probe_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "Frame-stall sampler disabled: pipe2 failed (errno=%d)", errno);
        return;
    }
    struct sigaction sa{};
    sa.sa_sigaction = &sample_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&sa.sa_mask);
    if (sigaction(sample_signal(), &sa, nullptr) != 0) {
        MLR_LOGW(kTag, "Frame-stall sampler disabled: sigaction(%d) failed (errno=%d)", sample_signal(), errno);
        return;
    }
    std::thread(stall_sampler_main).detach();
    MLR_LOGI(kTag, "Frame-stall sampler armed (signal %d, threshold %.1f s, up to %d dumps)", sample_signal(),
             static_cast<double>(kStallNs) * 1e-9, kMaxStallDumps);
}

// The function profiler's knowledge of an image of the game (launcher Debug, kExpCpuProfile).
void profile_image(const RunnerConfig& cfg, const loader::LoadedImage& img) {
    if (!(cfg.ab_flags & RunnerConfig::kExpCpuProfile)) return;
    cpu_profiler::Image p;
    const size_t slash = img.parsed.path.rfind('/');
    p.name = slash == std::string::npos ? img.parsed.path : img.parsed.path.substr(slash + 1);
    p.base = img.base;
    p.span = img.span_start + img.span_size - img.base;
    p.starts = loader::function_starts(img);
    p.names = loader::function_names(img, p.starts);
    MLR_LOGI(kTag, "CPU profiler: %s has %zu functions, %zu of them with a name", p.name.c_str(), p.starts.size(),
             p.names.size());
    cpu_profiler::add_image(std::move(p));
}

// Called twice (before the PSO warm-up and again where the game starts, with the test timer): the actions found the
// first time are the ones chained to; the host module table is refreshed each time (the Vulkan driver is loaded in
// between).
void install_crash_handlers(uint32_t alarm_seconds) {
    init_va_mask();
    if (g_crash_probe_pipe[0] < 0 && pipe2(g_crash_probe_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "Crash report: pipe2 failed (errno %d), the frame walk is skipped", errno);
    }
    snapshot_host_modules();
    ensure_alt_signal_stack();
    auto install = [](int sig, void (*fn)(int, siginfo_t*, void*)) {
        struct sigaction sa{};
        sa.sa_sigaction = fn;
        sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
        sigemptyset(&sa.sa_mask);
        struct sigaction old{};
        if (sigaction(sig, &sa, &old) != 0) {
            MLR_LOGW(kTag, "sigaction(%d) failed (errno %d): no crash report for this signal", sig, errno);
            return;
        }
        const bool ours = (old.sa_flags & SA_SIGINFO) && old.sa_sigaction == fn;
        if (!ours && !g_prev_saved[sig]) {
            g_prev_actions[sig] = old;
            g_prev_saved[sig] = true;
        }
    };
    int chained = 0;
    for (int sig : kCrashSignals) {
        install(sig, &crash_handler);
        chained += g_prev_saved[sig] && is_real_handler(g_prev_actions[sig]);
    }
    install(SIGALRM, &crash_handler);
    install(SIGTERM, &term_handler);
    MLR_LOGI(kTag, "Crash handlers: %zu fatal signals (SEGV BUS ILL ABRT FPE TRAP SYS), %d of them hand on to the "
             "system's handler afterwards (tombstone); SIGTERM restores GPU power management; %d host libraries known",
             std::size(kCrashSignals), chained, g_host_module_count.load(std::memory_order_relaxed));
    if (alarm_seconds > 0) {
        alarm(alarm_seconds);
    }
}

// Mesa's own output into this log, through pipes of ours named as files (/proc/self/fd/N): nothing reaches the disk.
//  - MESA_LOG_FILE (src/util/log.c: fopen(path, "w"), fflush per message; by default Mesa logs only to logcat, which
//    nobody reads): Turnip's TU_DEBUG=perf warnings, driver errors. Label "Driver messages".
//  - MESA_GPU_TRACEFILE with MESA_GPU_TRACES=print (src/util/perf/u_trace.c), only with TU_DEBUG=perf: Turnip's GPU
//    tracepoints, among them end_render_pass with the reason a pass was forced to sysmem / GMEM and why LRZ was
//    disabled (tu_cmd_buffer.cc trace_end_render_pass). They cost a GPU timestamp each. Label "GPU trace".
// A reader thread per pipe groups the lines by kind (digit runs and 0x numbers blanked: one kind per message site and
// argument set) because they repeat for every draw or pass; each new kind is logged once with its first full text
// (up to 300 kinds), and every 10 s a summary lists the 12 kinds seen most often in that window.
void start_mesa_capture(const char* label, const char* file_var) {
    int fds[2];
    if (::pipe2(fds, O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "%s capture off: pipe2 failed (errno %d)", label, errno);
        return;
    }
#ifdef F_SETPIPE_SZ
    ::fcntl(fds[1], F_SETPIPE_SZ, 1 << 20);  // room for bursts (a full pipe makes the driver wait for the reader)
#endif
    char path[64];
    std::snprintf(path, sizeof(path), "/proc/self/fd/%d", fds[1]);
    ::setenv(file_var, path, 1);
    MLR_LOGI(kTag, "%s capture: %s=%s (Mesa drivers only; summary lines tagged MLR_MESA)", label, file_var, path);
    const int rfd = fds[0];  // fds[1] stays open: Mesa opens it again through the /proc path
    std::thread([rfd, label]() {
        struct Kind {
            uint64_t total = 0, window = 0;
            std::string example;
        };
        std::unordered_map<std::string, Kind> kinds;
        constexpr size_t kMaxKinds = 2000, kLogNewKinds = 300;
        std::string buf;
        char chunk[8192];
        uint64_t window_lines = 0, total_lines = 0;
        auto now_ns = [] {
            return std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::steady_clock::now().time_since_epoch()).count();
        };
        int64_t window_start = now_ns();
        // GPU trace: render passes summed by kind (start_render_pass + end_render_pass of u_trace's print format,
        // "<16-digit GPU ns> <delta>: <tracepoint> name=value, ..."). The kind is what decides the pass's cost on the
        // tiler: size, attachments, loads / stores, GMEM or sysmem and why, LRZ and why not.
        const bool rp_mode = std::strcmp(label, "GPU trace") == 0;
        struct PassKind {
            uint64_t count = 0, draws = 0;
            int64_t gpu_ns = 0;
        };
        std::unordered_map<std::string, PassKind> passes;
        std::string rp_start_key;
        int64_t rp_start_ns = -1;
        uint64_t rp_window_passes = 0;
        int64_t rp_window_ns = 0, rp_window_gmem_ns = 0;
        auto field = [](const std::string& s, const char* name) -> std::string {
            const std::string pat = std::string(name) + "=";
            size_t b = s.find(pat);
            if (b == std::string::npos) return {};
            b += pat.size();
            size_t e = s.find(',', b);
            return s.substr(b, e == std::string::npos ? std::string::npos : e - b);
        };
        auto line_ns = [](const std::string& s) -> int64_t {
            size_t i = 0;
            while (i < s.size() && s[i] == ' ') ++i;
            int64_t v = 0;
            size_t d = 0;
            for (; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])); ++i, ++d) v = v * 10 + (s[i] - '0');
            return d >= 10 ? v : -1;
        };
        // Returns true when the line was a render pass record (not counted as a message kind).
        auto take_render_pass = [&](const std::string& line) -> bool {
            if (line.find(": start_render_pass ") != std::string::npos) {
                rp_start_ns = line_ns(line);
                rp_start_key = field(line, "width") + "x" + field(line, "height") + " att=" +
                               field(line, "attachment_count") + " depth=" + field(line, "hasDepth") +
                               " clear/load/store B/px=" + field(line, "clearCPP") + "/" + field(line, "loadCPP") + "/" +
                               field(line, "storeCPP") + " ubwc=" + field(line, "ubwc");
                return true;
            }
            if (line.find(": end_render_pass ") == std::string::npos) return false;
            const int64_t end_ns = line_ns(line);
            const bool tiled = field(line, "tiledRender") == "true";
            std::string reason = field(line, "forceRenderModeReason");
            std::string lrz_off = field(line, "lrzDisableReason");
            std::string lrz_w_off = field(line, "lrzWriteDisableReason");
            const std::string key = (rp_start_key.empty() ? std::string("?") : rp_start_key) + " | " +
                                    (tiled ? "GMEM" : "sysmem") + (reason.empty() ? "" : " (" + reason + ")") +
                                    " | LRZ " + field(line, "lrz") +
                                    (lrz_off.empty() ? "" : ", off: " + lrz_off) +
                                    (lrz_w_off.empty() ? "" : ", write off: " + lrz_w_off);
            PassKind& pk = passes.size() < kMaxKinds || passes.count(key) ? passes[key] : passes["(other passes)"];
            ++pk.count;
            pk.draws += std::strtoull(field(line, "drawCount").c_str(), nullptr, 10);
            if (rp_start_ns >= 0 && end_ns > rp_start_ns && end_ns - rp_start_ns < 1'000'000'000LL) {
                pk.gpu_ns += end_ns - rp_start_ns;
                rp_window_ns += end_ns - rp_start_ns;
                if (tiled) rp_window_gmem_ns += end_ns - rp_start_ns;
            }
            ++rp_window_passes;
            rp_start_ns = -1;
            rp_start_key.clear();
            return true;
        };
        for (;;) {
            pollfd p{rfd, POLLIN, 0};
            const int r = ::poll(&p, 1, 1000);
            if (r < 0 && errno != EINTR) break;
            if (r > 0) {
                const ssize_t n = ::read(rfd, chunk, sizeof(chunk));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) break;
                buf.append(chunk, static_cast<size_t>(n));
                size_t pos;
                while ((pos = buf.find('\n')) != std::string::npos) {
                    std::string line = buf.substr(0, pos);
                    buf.erase(0, pos + 1);
                    if (line.empty()) continue;
                    ++window_lines;
                    ++total_lines;
                    if (rp_mode && take_render_pass(line)) continue;
                    std::string key;
                    key.reserve(line.size());
                    for (size_t i = 0; i < line.size() && key.size() < 200;) {
                        if (line[i] == '0' && i + 1 < line.size() && (line[i + 1] == 'x' || line[i + 1] == 'X')) {
                            i += 2;
                            while (i < line.size() && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
                            key += '#';
                        } else if (std::isdigit(static_cast<unsigned char>(line[i]))) {
                            while (i < line.size() && std::isdigit(static_cast<unsigned char>(line[i]))) ++i;
                            key += '#';
                        } else {
                            key += line[i++];
                        }
                    }
                    if (kinds.size() >= kMaxKinds && kinds.find(key) == kinds.end()) key = "(other kinds)";
                    Kind& k = kinds[key];
                    if (k.total == 0) {
                        k.example = line.substr(0, 400);
                        if (kinds.size() <= kLogNewKinds) {
                            MLR_LOGI("MLR_MESA", "%s, new kind #%zu: %s", label, kinds.size(), k.example.c_str());
                        }
                    }
                    ++k.total;
                    ++k.window;
                }
                if (buf.size() > 65536) buf.clear();  // a line without an end: drop it
            }
            const int64_t t = now_ns();
            if (t - window_start >= 10'000'000'000LL) {
                if (rp_window_passes > 0) {
                    std::vector<std::pair<int64_t, const std::string*>> top;
                    for (auto& [key, pk] : passes) {
                        if (pk.count) top.emplace_back(pk.gpu_ns, &key);
                    }
                    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                    const double secs = static_cast<double>(t - window_start) / 1e9;
                    MLR_LOGI("MLR_MESA", "GPU trace %.1fs: %llu render passes, %.1f ms GPU per second in them (%.0f %% "
                             "of it in GMEM passes); pass kinds by GPU time (count, draws, ms per second):", secs,
                             static_cast<unsigned long long>(rp_window_passes),
                             static_cast<double>(rp_window_ns) / 1e6 / secs,
                             rp_window_ns ? 100.0 * static_cast<double>(rp_window_gmem_ns) /
                                                static_cast<double>(rp_window_ns)
                                          : 0.0);
                    for (size_t i = 0; i < top.size() && i < 15; ++i) {
                        const PassKind& pk = passes[*top[i].second];
                        MLR_LOGI("MLR_MESA", "  rp %zu: %llu x, %llu draws, %.2f ms/s | %s", i + 1,
                                 static_cast<unsigned long long>(pk.count), static_cast<unsigned long long>(pk.draws),
                                 static_cast<double>(pk.gpu_ns) / 1e6 / secs, top[i].second->c_str());
                    }
                    for (auto& [key, pk] : passes) pk = PassKind{};
                    rp_window_passes = 0;
                    rp_window_ns = rp_window_gmem_ns = 0;
                }
                if (window_lines > 0) {
                    std::vector<std::pair<uint64_t, const std::string*>> top;
                    for (auto& [key, k] : kinds) {
                        if (k.window) top.emplace_back(k.window, &key);
                    }
                    std::sort(top.begin(), top.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
                    MLR_LOGI("MLR_MESA", "%s %.1fs: %llu lines in %zu kinds (%llu lines, %zu kinds since "
                             "start); most frequent:", label, static_cast<double>(t - window_start) / 1e9,
                             static_cast<unsigned long long>(window_lines), top.size(),
                             static_cast<unsigned long long>(total_lines), kinds.size());
                    for (size_t i = 0; i < top.size() && i < 12; ++i) {
                        MLR_LOGI("MLR_MESA", "  %llu x %s", static_cast<unsigned long long>(top[i].first),
                                 kinds[*top[i].second].example.c_str());
                    }
                    for (auto& [key, k] : kinds) k.window = 0;
                }
                window_lines = 0;
                window_start = t;
            }
        }
        MLR_LOGW("MLR_MESA", "%s capture stopped (errno %d)", label, errno);
    }).detach();
}

// The static initializers and main() of the game, run on the game's own stack through mlr_call_on_stack.
struct GameStart {
    loader::DyldRuntime* dyld;
    TrampolinePool* trampolines;
    int (*entry)(int, char**, char**, char**);
    int argc;
    char** argv;
    char** envp;
    char** apple;
    int ret;
};

// --- The Unity player's own log, copied into this one ----------------------------------------------------------------
// <log>_unity.log is the file that says why a Unity game stands still (a C# exception, a library that refused to start),
// and a player sends this log without it (Valheim, logs 20261210_212527 and 214431). Every different line goes here
// once, up to a limit: an exception thrown every frame repeats the same lines.
class UnityLogCopy {
public:
    void start(const std::string& path) {
        {
            std::lock_guard lock(mtx_);
            if (!path_.empty()) return;
            path_ = path;
        }
        std::thread([this] {
            pthread_setname_np(pthread_self(), "mlr-unity-log");
            while (copy_new(false)) std::this_thread::sleep_for(std::chrono::seconds(1));
        }).detach();
    }
    // The end of the process: what the player wrote last, without waiting for a copy in progress.
    void finish() {
        if (mtx_.try_lock()) {
            mtx_.unlock();
            copy_new(true);
        }
    }

private:
    static constexpr size_t kMaxLines = 1500;

    bool copy_new(bool last) {
        std::lock_guard lock(mtx_);
        if (path_.empty() || lines_ >= kMaxLines) return false;
        const int fd = ::open(path_.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return true;  // not created yet
        char buf[16384];
        ssize_t n = 0;
        while (lines_ < kMaxLines && (n = ::pread(fd, buf, sizeof(buf), pos_)) > 0) {
            pos_ += n;
            for (ssize_t i = 0; i < n; ++i) {
                if (buf[i] == '\n') {
                    put_line();
                } else if (buf[i] != '\r' && line_.size() < 600) {
                    line_ += buf[i];
                }
            }
        }
        ::close(fd);
        if (last) put_line();
        return lines_ < kMaxLines;
    }
    void put_line() {
        if (line_.find_first_not_of(" \t") != std::string::npos && lines_ < kMaxLines &&
            seen_.insert(std::hash<std::string>{}(line_)).second) {
            MLR_LOGI("MLR_UNITY", "%s", line_.c_str());
            if (++lines_ == kMaxLines) MLR_LOGI("MLR_UNITY", "(%zu lines copied, the rest is in %s)", lines_, path_.c_str());
        }
        line_.clear();
    }

    std::mutex mtx_;
    std::string path_;
    std::string line_;
    std::unordered_set<size_t> seen_;
    off_t pos_ = 0;
    size_t lines_ = 0;
};
UnityLogCopy& unity_log_copy() {
    static auto* c = new UnityLogCopy;  // its thread runs until the process ends
    return *c;
}

std::atomic<void (*)(const char*)> g_relaunch_sink{nullptr};
std::atomic<bool> g_relaunch_requested{false};  // spawn_prepare wrote <log folder>/machlator_relaunch

std::atomic<void (*)()> g_game_end_hook{nullptr};

void on_process_end() {
    if (auto* hook = g_game_end_hook.load()) hook();
    unity_log_copy().finish();
    gfx::vk::restore_gpu_power_signal_safe();
    if (g_relaunch_requested.load()) {
        const std::string file = std::string(g_crash_dump_dir) + "/machlator_relaunch";
        if (auto* sink = g_relaunch_sink.load()) {
            MLR_LOGI(kTag, "Game ended: the launcher starts the app it asked for (%s)", file.c_str());
            sink(file.c_str());
        } else {
            MLR_LOGW(kTag, "Game ended after asking for another app, but no launcher takes the request (%s)", file.c_str());
        }
    }
}

// --- exec: a program of the game starts another one in its place ------------------------------------------------------
// Some Mac builds put a small program in front of the game: Valheim's Contents/MacOS/load (0.3.12 log 20261210_205458)
// clears the quarantine flags of Contents/Game and execl()s Contents/Game/valheim.app/Contents/MacOS/Valheim. On a Mac
// the process goes on with the new program's image; here the runner leaves the old program's main() (exec_commit jumps
// back to run_game_on_stack) and run_game loads the new one, with the Vulkan context, the host symbols and the log
// as they are. The old images stay mapped; threads the old program left behind are not stopped.
struct ExecRequest {
    std::string path;
    std::vector<std::string> argv;
    std::vector<std::string> env;
};
struct ExecState {
    std::atomic<pid_t> tid{0};  // the thread inside the program's main(), 0 = none
    jmp_buf back;        // run_game_on_stack's frame
    bool requested = false;
    int count = 0;       // programs started this way in this run
    ExecRequest request;
};
ExecState g_exec;  // only the game's main thread touches it; others read tid
constexpr int kMaxExecs = 8;  // a program that starts itself again and again ends as an error, not as a hang

int exec_prepare(const std::string& asked, std::vector<std::string> argv, std::vector<std::string> envp, bool has_env) {
    if (g_exec.tid != gettid()) {
        MLR_LOGW(kTag, "exec('%s') from thread %d, not from the game's main thread: refused (ENOTSUP)", asked.c_str(),
                 gettid());
        return darwin::kDarwinENOTSUP;
    }
    char cwd[4096];
    const std::string path = normalize_program_path(asked, getcwd(cwd, sizeof(cwd)) ? cwd : "");
    vfs::ensure_file(path);  // a network game: the file may not be on the phone yet
    const ProgramKind kind = probe_program(path);
    if (kind != ProgramKind::kArm64) {
        MLR_LOGW(kTag, "exec('%s'): %s, the calling program gets an error", path.c_str(), program_kind_text(kind));
        switch (kind) {
            case ProgramKind::kMissing: return darwin::kDarwinENOENT;
            case ProgramKind::kNotAFile: return darwin::kDarwinEACCES;
            case ProgramKind::kOtherCpu: return darwin::kDarwinEBADARCH;
            default: return darwin::kDarwinENOEXEC;
        }
    }
    if (g_exec.count >= kMaxExecs) {
        MLR_LOGE(kTag, "exec('%s'): %d programs were already started one from another, refused", path.c_str(), kMaxExecs);
        return darwin::kDarwinENOEXEC;
    }
    ++g_exec.count;
    g_exec.request.path = path;
    g_exec.request.argv = std::move(argv);
    g_exec.request.env = has_env ? std::move(envp) : std::vector<std::string>();
    g_exec.requested = true;
    return 0;
}

void exec_commit() {
    darwin::forget_guest_exit_handlers();
    longjmp(g_exec.back, 1);
}

// --- spawn: a program of the game starts another app beside it -------------------------------------------------------
// The Long Dark 2.56 (tld_dlc/episode5/tld.app, 0.3.42 log 20261212_232301): choosing a WINTERMUTE episode 1-4 quits and
// starts the other build, tld_dlc/wintermute/tld.app, with the episode in its arguments (Utils.QuitAndRunApplication ->
// ExternalProcess.RunCommand). A second Mac program cannot run in this process beside the first, so the request is kept
// in <log folder>/machlator_relaunch (the program's path, then one argument per line) and the launcher starts that
// program once this one has ended (GameActivity). Only the main program of an .app bundle is taken: a helper tool the
// game expects to run beside it still gets macOS's error for a program that cannot run.
std::string bundle_main_program(const std::string& app) {
    std::string name;
    if (FILE* f = std::fopen((app + "/Contents/Info.plist").c_str(), "rb")) {
        std::string text(64 * 1024, '\0');
        text.resize(std::fread(text.data(), 1, text.size(), f));
        std::fclose(f);
        name = xml_plist_string(text, "CFBundleExecutable");
    }
    if (name.empty() || name.find('/') != std::string::npos) {
        // A binary Info.plist, or none: the only program in Contents/MacOS, if there is just one.
        if (DIR* d = ::opendir((app + "/Contents/MacOS").c_str())) {
            int count = 0;
            while (dirent* e = ::readdir(d)) {
                if (e->d_name[0] == '.') continue;
                name = e->d_name;
                ++count;
            }
            ::closedir(d);
            if (count != 1) name.clear();
        }
    }
    return name.empty() ? std::string() : app + "/Contents/MacOS/" + name;
}

int spawn_prepare(const std::string& host, const std::vector<std::string>& argv) {
    char cwd[4096];
    const std::string here = getcwd(cwd, sizeof(cwd)) ? cwd : "";
    std::string target;
    std::vector<std::string> args;
    if (host == "open") {
        // open [-n] [-g] [-F] [-W] [-a <app>] [<file or app>] [--args <arguments>...]: the app named by -a, else the
        // first path, gets the arguments after --args.
        std::string app, file;
        for (size_t i = 1; i < argv.size(); ++i) {
            const std::string& a = argv[i];
            if (a == "--args") {
                args.assign(argv.begin() + static_cast<ptrdiff_t>(i) + 1, argv.end());
                break;
            }
            if (a == "-a" || a == "-b") {
                if (i + 1 < argv.size()) {
                    if (a == "-b") {
                        MLR_LOGW(kTag, "open -b %s: apps are not looked up by bundle id here (ENOENT)", argv[i + 1].c_str());
                        return darwin::kDarwinENOENT;
                    }
                    app = argv[i + 1];
                }
                ++i;
                continue;
            }
            if (!a.empty() && a[0] == '-') continue;
            if (file.empty()) file = a;
        }
        const std::string& named = app.empty() ? file : app;
        if (named.empty() || (named.find('/') == std::string::npos && !app.empty())) {
            MLR_LOGW(kTag, "open: no app path among its arguments ('%s'), nothing to start (ENOENT)", named.c_str());
            return darwin::kDarwinENOENT;
        }
        target = normalize_program_path(darwin::remap_darwin_path(named.c_str()), here);
    } else {
        target = normalize_program_path(host, here);
        if (argv.size() > 1) args.assign(argv.begin() + 1, argv.end());
    }
    struct stat st {};
    if (::stat(target.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) target = bundle_main_program(target);
    if (target.empty() || bundle_of_executable(target).empty()) {
        MLR_LOGW(kTag, "spawn: '%s' is not the program of an .app bundle: not started (ENOEXEC)", target.c_str());
        return darwin::kDarwinENOEXEC;
    }
    vfs::ensure_file(target);
    const ProgramKind kind = probe_program(target);
    if (kind != ProgramKind::kArm64) {
        MLR_LOGW(kTag, "spawn('%s'): %s, not started", target.c_str(), program_kind_text(kind));
        return kind == ProgramKind::kMissing ? darwin::kDarwinENOENT
               : kind == ProgramKind::kOtherCpu ? darwin::kDarwinEBADARCH
                                                : darwin::kDarwinENOEXEC;
    }
    if (g_crash_dump_dir[0] == '\0') {
        MLR_LOGW(kTag, "spawn('%s'): no log folder to hand the request to the launcher (ENOEXEC)", target.c_str());
        return darwin::kDarwinENOEXEC;
    }
    std::string text = target + "\n";
    for (std::string a : args) {
        std::replace(a.begin(), a.end(), '\n', ' ');
        text += a + "\n";
    }
    const std::string file = std::string(g_crash_dump_dir) + "/machlator_relaunch";
    const std::string tmp = file + ".tmp";
    FILE* f = std::fopen(tmp.c_str(), "wb");
    const bool ok = f && std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (f) std::fclose(f);
    if (!ok || std::rename(tmp.c_str(), file.c_str()) != 0) {
        MLR_LOGE(kTag, "spawn('%s'): %s could not be written (errno %d)", target.c_str(), file.c_str(), errno);
        return darwin::kDarwinEIO;
    }
    std::string shown;
    for (const std::string& a : args) shown += " '" + a + "'";
    MLR_LOGI(kTag, "spawn: %s starts once this game has ended (the launcher reads %s); arguments:%s", target.c_str(),
             file.c_str(), shown.empty() ? " none" : shown.c_str());
    g_relaunch_requested = true;
    return 0;
}

void run_game_on_stack(void* p) {
    auto* g = static_cast<GameStart*>(p);
    MLR_LOGI(kTag, "Running static initializers...");
    g->dyld->run_all_initializers();
    MLR_LOGI(kTag, "Static initializers completed! Trampoline stubs: %zu", g->trampolines->stub_count());
    gfx::metal::set_startup_stage(gfx::metal::StartupStage::GameStarting);
    MLR_LOGI(kTag, "Calling LC_MAIN entry @ %p (64 MiB stack)...", reinterpret_cast<void*>(g->entry));
    if (setjmp(g_exec.back) == 0) {
        g_exec.tid = gettid();
        g->ret = g->entry(g->argc, g->argv, g->envp, g->apple);
    }
    g_exec.tid = 0;  // main() returned, or exec_commit came back here
}

// --- Start-up steps of run_game, in the order it calls them -----------------------------------------------------

// The log file, with stdout / stderr redirected into it. Returns the log folder, which is also kept in
// g_crash_dump_dir for the crash handlers; empty without a log file.
std::string start_logging(const RunnerConfig& cfg) {
    set_min_log_level(cfg.min_log_level);
    if (cfg.log_file_path.empty()) return {};
    const auto slash = cfg.log_file_path.rfind('/');
    if (slash != std::string::npos) {
        ensure_dir(cfg.log_file_path.substr(0, slash));
        const size_t n = std::min(slash, sizeof(g_crash_dump_dir) - 1);
        std::memcpy(g_crash_dump_dir, cfg.log_file_path.data(), n);
        g_crash_dump_dir[n] = '\0';
        // A request of an earlier run that no launcher read: never acted on now (spawn_prepare).
        std::remove((std::string(g_crash_dump_dir) + "/machlator_relaunch").c_str());
    }
    if (enable_file_logging(cfg.log_file_path.c_str(), true)) {
        if (cfg.redirect_stdio_to_log && get_log_file_fd() >= 0) {
            dup2(get_log_file_fd(), STDOUT_FILENO);
            dup2(get_log_file_fd(), STDERR_FILENO);
        }
    }
    return std::string(g_crash_dump_dir);
}

#define MLR_STR_IMPL(x) #x
#define MLR_STR(x) MLR_STR_IMPL(x)
#ifdef MLR_BUILD_VERSION_RAW
#define MLR_BUILD_VERSION MLR_STR(MLR_BUILD_VERSION_RAW)
#else
#define MLR_BUILD_VERSION "dev"
#endif

struct GamePaths {
    std::string bundle_dir;
    std::string exe_path;
};

// The program the game is told it is: its bundle (NSBundle mainBundle), bundle id and executable. A program of a bundle
// nested in the one the launcher named (Valheim: Contents/Game/valheim.app) is that bundle's, as on a Mac; `paths`
// then names the nested one.
void set_program_identity(GamePaths& paths, const RunnerConfig& cfg, GameProfile* profile) {
    std::string bundle_id = profile ? profile->reported_bundle_id() : cfg.bundle_id;
    const std::string own = bundle_of_executable(paths.exe_path);
    if (!own.empty() && path_inside(own, paths.bundle_dir)) {
        MLR_LOGI(kTag, "The program belongs to a bundle inside %s: that one is the game's main bundle", paths.bundle_dir.c_str());
        paths.bundle_dir = own;
    }
    if (!profile && path_inside(paths.bundle_dir, cfg.app_bundle_dir)) {
        const std::string plist_path = paths.bundle_dir + "/Contents/Info.plist";
        vfs::ensure_file(plist_path);
        std::ifstream f(plist_path, std::ios::binary);
        std::stringstream text;
        text << f.rdbuf();
        const std::string id = xml_plist_string(text.str(), "CFBundleIdentifier");
        if (!id.empty()) bundle_id = id;
    }
    frameworks::set_app_paths(paths.bundle_dir, cfg.data_dir);
    const size_t slash = paths.exe_path.rfind('/');
    const std::string exe_name = slash == std::string::npos ? paths.exe_path : paths.exe_path.substr(slash + 1);
    frameworks::set_app_identity(bundle_id, exe_name);
    MLR_LOGI(kTag, "bundle=%s id=%s executable=%s", paths.bundle_dir.c_str(), bundle_id.c_str(), exe_name.c_str());
}

// Logs the start banner. Sets up what the game expects of its process: HOME, TMPDIR, the working directory, the
// macOS paths mapped to Android ones, and the screen it sees.
// The bundle and the executable come from the launcher (cfg.app_bundle_dir / cfg.exe_path) or, when it left them
// empty, from the profile's names inside the game folder.
GamePaths prepare_process(const RunnerConfig& cfg, GameProfile* profile) {
    GamePaths paths;
    paths.bundle_dir = cfg.app_bundle_dir;
    if (paths.bundle_dir.empty() && profile) paths.bundle_dir = cfg.game_root + "/" + profile->bundle_name();
    paths.exe_path = cfg.exe_path;
    if (paths.exe_path.empty() && profile && !paths.bundle_dir.empty()) {
        paths.exe_path = paths.bundle_dir + "/Contents/MacOS/" + profile->executable_name();
    }
    const std::string home_dir = cfg.data_dir + "/home";
    const std::string tmp_dir = cfg.data_dir + "/tmp";
    ensure_dir(cfg.data_dir);
    ensure_dir(home_dir);
    ensure_dir(tmp_dir);

    MLR_LOGI(kTag, "=== Machlator " MLR_BUILD_VERSION " launching %s ===",
             profile ? profile->display_name() : paths.exe_path.c_str());
    if (profile) {
        MLR_LOGI(kTag, "Game profile: %s (%s)", profile->id(), profile->bundle_id());
    } else if (cfg.profile_id.empty()) {
        MLR_LOGW(kTag, "Game profile: none (the launcher named none); the game runs on the core alone");
    } else {
        MLR_LOGW(kTag, "Game profile: '%s' is not built into this runtime (known: %s); the game runs on the core alone",
                 cfg.profile_id.c_str(), registered_profile_ids().c_str());
    }
    // Which phone this log comes from (testers run other phones): model, SoC, RAM, Android, cores, CPU features.
    device::log_device_banner();
    MLR_LOGI(kTag, "game_root=%s", cfg.game_root.c_str());
    MLR_LOGI(kTag, "exe_path=%s", paths.exe_path.c_str());
    MLR_LOGI(kTag, "data_dir=%s", cfg.data_dir.c_str());
    MLR_LOGI(kTag, "window=%p (%ux%u), alarm=%us, run_loop_max=%ums", static_cast<void*>(cfg.window), cfg.width,
             cfg.height, cfg.alarm_seconds, cfg.run_loop_max_ms);

    setenv("HOME", home_dir.c_str(), 1);
    setenv("TMPDIR", tmp_dir.c_str(), 1);
    if (::chdir(cfg.game_root.c_str()) != 0) {
        MLR_LOGW(kTag, "chdir('%s') failed (errno=%d)", cfg.game_root.c_str(), errno);
    }
    {
        // The bundle's launch script (launcher.sh, Launch.sh), read by the launcher as data: its variables, working
        // folder and arguments. Variables are set in this process (the game's own); DYLD_* ones are logged only: the
        // runtime's loader finds a game's libraries next to its executable and in its bundle by itself.
        LaunchScriptSettings ls = take_launch_script();
        for (const auto& [k, v] : ls.env) {
            if (k.rfind("DYLD_", 0) == 0) {
                MLR_LOGI(kTag, "Launch script: %s=%s (handled by the runtime's loader, not set)", k.c_str(), v.c_str());
                continue;
            }
            setenv(k.c_str(), v.c_str(), 1);
            MLR_LOGI(kTag, "Launch script: %s=%s", k.c_str(), v.c_str());
        }
        if (!ls.cwd.empty()) {
            if (::chdir(ls.cwd.c_str()) != 0) {
                MLR_LOGW(kTag, "Launch script: chdir('%s') failed (errno=%d)", ls.cwd.c_str(), errno);
            } else {
                MLR_LOGI(kTag, "Launch script: working folder %s", ls.cwd.c_str());
            }
        }
        g_script_args = std::move(ls.args);
    }

    darwin::set_path_mappings(cfg.game_root, cfg.data_dir);
    set_program_identity(paths, cfg, profile);
    frameworks::set_run_loop_max_ms(cfg.run_loop_max_ms);
    // The game has no UserSettings.json resolution of its own here and renders at the size of the screen it sees
    // (NSScreen / NSWindow / CGDisplay modes); CAMetalLayer drawables start at that size. The launcher's resolution
    // choice arrives as cfg.width x cfg.height (the Android surface is fixed to the same size).
    frameworks::DisplayConfig dc = frameworks::get_display_config();
    dc.width = cfg.width;
    dc.height = cfg.height;
    frameworks::set_display_config(dc);
    MLR_LOGI(kTag, "Render resolution (game screen): %ux%u, the game is told %.0f Hz (the phone's screen: %.0f Hz)",
             dc.width, dc.height, static_cast<double>(dc.refresh_hz), static_cast<double>(cfg.display_hz));
    return paths;
}

// Markers that switch something outside the Metal layer: autorelease pools, QoS mapping. Before the
// ObjC runtime and the Darwin layer are registered.
void apply_marker_switches(const MarkerSettings& m) {
    if (m.no_autorelease) objc::set_autorelease_enabled(false);
    if (!m.objc_lifecycle) {
        MLR_LOGW(kTag, "machlator_no_objc_lifecycle exists: no effect since 0.1.77 (the object life cycle is off unless "
                 "the launcher's Debug switch turns it on)");
    }
    if (m.no_qos) darwin_set_qos_mapping_enabled(false);
}

// A/B switches of the runtime audit (launcher debug mode, "Runtime A/B"; docs/runtime-audit.md): set before any game
// thread exists, the device or the ObjC runtime. The Metal layer's go into `mdo`. Logs the "Runtime A/B" line.
void apply_ab_switches(const RunnerConfig& cfg, gfx::metal::MetalDebugOptions& mdo) {
    const uint32_t f = cfg.ab_flags;
    auto bit = [f](uint32_t b) { return (f & b) != 0; };
    mdo.legacy_recording_lock = bit(RunnerConfig::kAbLegacyRecordingLock);
    mdo.legacy_record_paths = bit(RunnerConfig::kAbLegacyRecordPaths);
    mdo.legacy_rwlock = bit(RunnerConfig::kAbLegacyRwlock);
    mdo.legacy_private_mapped = bit(RunnerConfig::kAbLegacyPrivateMapped);  // M2
    mdo.uncached_buffers = bit(RunnerConfig::kExpUncachedBuffers);
    darwin::set_legacy_sync(bit(RunnerConfig::kAbLegacyDarwinSync));
    // Thread policy matrix (docs/runtime-audit.md D4, D2, V2): logged by the darwin layer ("Thread policy" line) and by
    // ADPF ("ADPF (P1): ... measure").
    darwin::set_runtime_thread_policy(!bit(RunnerConfig::kAbLegacyRuntimeThreads));
    darwin::set_staged_yield(false);  // D2: retired, the switch is gone
    // 0.3.72: frame threads on the fastest cores at a clock that keeps the frame rate, background work on the others;
    // and a semaphore's sleepers woken by one another.
    darwin::placement::set_enabled(!bit(RunnerConfig::kExpOldThreadPlacement));
    darwin::placement::set_thermal_source(&gfx::vk::perf_hint::thermal_headroom);
    darwin::placement::set_frame_tick_ns(static_cast<int64_t>(1e9 / std::clamp(frameworks::get_display_config().refresh_hz,
                                                                              20.0f, 480.0f)));
    darwin::set_wake_chain(!bit(RunnerConfig::kExpOldWakes));
    darwin::set_reported_cpu_count(static_cast<int>(RunnerConfig::exp_cpu_count(f)));
    gfx::vk::perf_hint::set_legacy_measure(bit(RunnerConfig::kAbLegacyAdpfMeasure));
    audio::set_legacy_spatial_output(bit(RunnerConfig::kAbLegacySpatialAudio));  // O2
    // R11: device-level entry points from vkGetDeviceProcAddr (old = loader trampolines); read when the device is made.
    gfx::vk::set_device_dispatch(!bit(RunnerConfig::kAbLegacyVkDispatch));
    // O4/O10: the old ObjC paths; read when the ObjC runtime is registered.
    objc::set_legacy_paths(bit(RunnerConfig::kAbLegacyObjc));
    // The guest object life cycle (-dealloc / .cxx_construct / .cxx_destruct) and the UE frame autorelease pools stay
    // off (they crashed Palworld in 0.1.74-0.1.76: a guest -dealloc freed memory of ours through the game's allocator);
    // their Debug bit went in 0.3.75.
    // M1/M3 (old = own allocations + P10) is set on the VkContext in init_vulkan.
    // 0.3.69: the display link's ticks follow the panel's refreshes; the switch brings back its own timer.
    frameworks::set_free_display_link(bit(RunnerConfig::kExpFreeDisplayLink));

    if (f == 0) return;  // a normal run: nothing to say
    auto on_off = [&bit](uint32_t b) { return bit(b) ? "ON" : "off"; };
    const uint32_t cpus = RunnerConfig::exp_cpu_count(f);
    char cpu_text[24];
    if (cpus != 0) {
        std::snprintf(cpu_text, sizeof(cpu_text), "%u", cpus);
    } else {
        std::snprintf(cpu_text, sizeof(cpu_text), "system");
    }
    MLR_LOGW("MLR_RUN", "Debug switches (launcher, flags 0x%x): 8 GB phone simulation %s, robustBufferAccess %s, "
             "draw bounds check %s, ray tracing GPU family %s, free-running frame timer %s, old thread scheduling %s, "
             "old thread wake-ups %s, buffers in uncached memory %s, 16-bit maths in pixel shaders %s, function profiler "
             "%s, Unity's draw order as on an Apple GPU %s, Vulkan games through their MoltenVK %s, CPU count told to the "
             "game %s",
             f, on_off(RunnerConfig::kExpRam8Gb), on_off(RunnerConfig::kExpRobustBuffer),
             on_off(RunnerConfig::kExpDrawBounds), on_off(RunnerConfig::kExpRtGpuFamily),
             on_off(RunnerConfig::kExpFreeDisplayLink), on_off(RunnerConfig::kExpOldThreadPlacement),
             on_off(RunnerConfig::kExpOldWakes), on_off(RunnerConfig::kExpUncachedBuffers),
             on_off(RunnerConfig::kExpRelaxedMath), on_off(RunnerConfig::kExpCpuProfile),
             on_off(RunnerConfig::kExpAppleDrawOrder), on_off(RunnerConfig::kExpGameMoltenVk), cpu_text);
}

// Options of the Metal layer: shader dump folder, launcher switches, A/B switches, markers, the RelaxedPrecision
// experiment and the shader / pipeline cache folders.
void configure_metal(const RunnerConfig& cfg, const MarkerSettings& m, GameProfile* profile) {
    gfx::metal::MetalDebugOptions mdo;
    mdo.dump_dir = cfg.shader_dump_dir;
    if (mdo.dump_dir.empty() && !cfg.log_file_path.empty()) {
        std::string stem = cfg.log_file_path;
        if (stem.size() > 4 && stem.compare(stem.size() - 4, 4, ".log") == 0) stem.resize(stem.size() - 4);
        mdo.dump_dir = stem + "_shaders";
    }
    mdo.dump_all_fallback_air = cfg.shader_debug;
    mdo.swap_fullscreen_debug_vs = cfg.shader_debug;
    mdo.perf_diagnostics = cfg.perf_diagnostics;
    apply_ab_switches(cfg, mdo);

    mdo.gpu_breadcrumbs = cfg.gpu_breadcrumbs;
    if (cfg.gpu_breadcrumbs) MLR_LOGW(kTag, "GPU breadcrumbs: forensic, every run (launcher Debug switch; slower)");
    mdo.gbuffer_null_fs = m.gbuffer_null_fs;
    mdo.gbuffer_null_vs = m.gbuffer_null_vs;
    mdo.heap_placement = m.heap_placement;
    mdo.heap_aliasing = m.heap_aliasing;
    // docs/memory-8gb.md: below 10 GiB of game memory (an 8 GB phone on Auto, the 8/6/4 GB settings, the 8 GB phone
    // simulation) MTLHeap placement + aliasing is on by default: -85..-170 MiB in the world, -343 MiB in the menu
    // (log 140155). Known risk: one short black flash on a wall in that run, not explained (docs/workarounds.md).
    if (!m.heap_placement && !m.heap_placement_off && profile && profile->low_memory_mode()) {
        mdo.heap_placement = true;
        mdo.heap_aliasing = true;
        mdo.heap_small_blocks = true;
        MLR_LOGI(kTag, "Low-memory mode: MTLHeap placement + aliasing on, 16 MiB heap blocks");
    }
    mdo.texture_pool = m.texture_pool;
    mdo.linear_alias = m.linear_alias;
    mdo.shader_modules_on_disk = m.shader_modules_on_disk;
    mdo.pipeline_library = m.pipeline_library;
    mdo.compute_precompile = m.compute_precompile;
    mdo.function_constants = m.function_constants;
    mdo.alpha_to_coverage = m.alpha_to_coverage;
    mdo.depth_only_no_fs = m.depth_only_no_fs;
    mdo.full_mip_chain = m.full_mip_chain;
    mdo.vis_all_visible = m.vis_all_visible;

    mdo.sync_test_sites = m.sync_test_sites;
    mdo.sync_test_serial = m.sync_test_serial;
    // Launcher Debug switches for texture artifacts (0.1.60, Lies of P walls): a full barrier at every blit / copy and
    // render pass start, and zeroed new textures. Both are diagnostics; they cost frame time.
    if (cfg.ab_flags & RunnerConfig::kExpSyncFullBlit) mdo.sync_test_sites |= 1u /*kRpBegin*/ | 8u /*kBlit*/;
    mdo.clear_new_textures = (cfg.ab_flags & RunnerConfig::kExpZeroNewTextures) != 0;
    if (cfg.ab_flags & (RunnerConfig::kExpSyncFullBlit | RunnerConfig::kExpZeroNewTextures)) {
        MLR_LOGW(kTag, "Debug (launcher): full barrier at blits and render pass starts %s, zero new textures %s",
                 (cfg.ab_flags & RunnerConfig::kExpSyncFullBlit) ? "ON" : "off",
                 (cfg.ab_flags & RunnerConfig::kExpZeroNewTextures) ? "ON" : "off");
    }
    mdo.args_ring_delay = m.args_ring_delay;
    // Launcher Debug "Draw bounds check" (Adreno 830 DEVICE_LOST hunt): logged by the Metal layer when it turns on.
    mdo.draw_bounds_check = (cfg.ab_flags & RunnerConfig::kExpDrawBounds) != 0;
    mdo.slot_quarantine = m.slot_quarantine;
    // 0.1.76 launcher Debug switch of the texture garbage hunt (Lies of P / Stray).
    if (cfg.ab_flags & RunnerConfig::kExpBarriersAll) mdo.sync_test_sites |= 15u;  // rpbegin, rpend, dispatch, blit
    if (cfg.ab_flags & RunnerConfig::kExpBarriersAll) {
        MLR_LOGW(kTag, "Debug (launcher): full barriers at every render pass start / end, dispatch and blit");
    }
    mdo.depth_clamp = m.depth_clamp;
    mdo.force_shader_quirks = m.shader_quirks;
    mdo.translator_ab = m.translator_ab;
    // The launcher's Debug switch (Auto / Off / On); logged by the Metal layer once the GPU is known.
    mdo.split_indexed_draws = cfg.split_indexed_draws <= 2 ? cfg.split_indexed_draws : 0;
    mdo.split_indexed_threshold = m.split_indexed_threshold;
    mdo.mali_draw_records = m.mali_draw_records;  // ARM Mali only (ensure_bindless_infra)
    const char* relaxed_list = profile ? profile->relaxed_precision_shaders() : nullptr;
    if (m.relaxed_marker) {
        gfx::metal::set_relaxed_precision(m.relaxed_precision, m.relaxed_shaders.c_str());
    } else if (cfg.ab_flags & RunnerConfig::kExpRelaxedMath) {  // launcher Debug: every pixel shader
        gfx::metal::set_relaxed_precision(true, (std::string("fs ") + (relaxed_list ? relaxed_list : "")).c_str());
    } else if (relaxed_list && *relaxed_list) {
        gfx::metal::set_relaxed_precision(true, relaxed_list);
    }  // otherwise off (the translator's default), and nothing is logged
    // The launcher sets the guard from the game's settings; the debugging marker turns it off over that.
    if (!m.thermal_guard) {
        MLR_LOGW(kTag, "machlator_no_thermal_guard exists: the thermal guard is off whatever the game's settings say");
        gfx::metal::set_thermal_guard(false);
    }
    if (cfg.ab_flags & RunnerConfig::kExpRtGpuFamily) gfx::metal::set_rt_gpu_family(true);
    MLR_LOGI("MLR_RUN", "MetalFX Frame Interpolation is reported as supported; the generator is a launcher / in-game "
             "setting (\"Game frame generation\" lines), every generator interpolates");

    // SPIR-V modules and the VkPipelineCache share one versioned folder
    // (<data_dir>/shader_cache/v<kShaderCacheVersion>/); see metal_shaders.hpp.
    const std::string cache_dir = gfx::metal::init_shader_disk_cache(
        cfg.data_dir + "/shader_cache", cfg.vk_driver_lib.empty() ? std::string("system") : cfg.vk_driver_lib);
    if (!cache_dir.empty()) {
        // IR3_SHADER_DEBUG changes the code ir3 generates, but nothing guarantees it is part of Turnip's pipeline
        // cache key: a cache filled without the flag would hand back the old binaries and hide its effect.
        std::string suffix;
        for (char c : cfg.ir3_shader_debug) {
            const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
            suffix.push_back(alnum ? c : '-');
        }
        mdo.pipeline_cache_path = cache_dir + (suffix.empty() ? "/vk_pipeline_cache.bin"
                                                              : "/vk_pipeline_cache_ir3-" + suffix + ".bin");
    }
    // Version independent (init_shader_disk_cache only prunes v<N> folders): survives translator bumps.
    mdo.pso_library_dir = cfg.data_dir + "/shader_cache/pso_library";
    ::unlink((cfg.data_dir + "/vk_pipeline_cache.bin").c_str());  // pre-versioning location
    gfx::metal::set_debug_options(mdo);
}

// The Vulkan driver and what it reads when it loads: GPU turbo, Mesa's log capture, TU_DEBUG (sysmem on Turnip),
// GPU traces, TU_AUTOTUNE_ALGO, IR3_SHADER_DEBUG. Before the driver library is loaded.
gfx::vk::VkDriverConfig configure_driver(const RunnerConfig& cfg, const MarkerSettings& m) {
    // KEEP AWAKE of a killed earlier run is still in force unless this run wants it again.
    if (cfg.gpu_turbo != gfx::vk::kGpuTurboKeepAwake) gfx::vk::reset_stale_gpu_power();
    if (cfg.gpu_turbo != gfx::vk::kGpuTurboOff) gfx::vk::set_gpu_turbo(cfg.gpu_turbo);
    gfx::vk::VkDriverConfig vk_driver;
    vk_driver.driver_dir = cfg.vk_driver_dir;
    vk_driver.driver_lib = cfg.vk_driver_lib;
    // Before the driver library is loaded (Mesa reads these on its first message / first traced command buffer).
    ::setenv("MESA_LOG", "file", 1);  // file only: not into logcat as well
    start_mesa_capture("Driver messages", "MESA_LOG_FILE");
    bool tu_perf = false;  // the flag "perf" itself ("perfc" / "perfcraw" are counters)
    bool tu_mode = false;  // "gmem" / "sysmem": the user picked how Turnip renders passes
    for (size_t b = 0; b <= cfg.tu_debug.size();) {
        size_t e = cfg.tu_debug.find_first_of(",: ", b);
        if (e == std::string::npos) e = cfg.tu_debug.size();
        tu_perf = tu_perf || cfg.tu_debug.compare(b, e - b, "perf") == 0;
        tu_mode = tu_mode || cfg.tu_debug.compare(b, e - b, "gmem") == 0 ||
                  cfg.tu_debug.compare(b, e - b, "sysmem") == 0;
        b = e + 1;
    }
    // Turnip draws a render pass either straight into memory (sysmem) or tile by tile in on-chip memory (GMEM), chosen
    // per pass. On Mesa_Turnip_v27.0.0-20261123-A8xx some GMEM passes (depth-only clear + store, e.g. 1024x1024 D16)
    // leave wrong content for single frames: distant buildings, the banner and palms at the Dogtown border go dark /
    // dotted as if in shadow, more often at higher frame rates; Qualcomm's driver is clean. TU_DEBUG=sysmem alone
    // removes it (user, 2026-11-27); none of our passes does anything GMEM-only (no vertex-shader side effects, no
    // layered rendering, full render area; docs/workarounds.md). sysmem costs no frame time here: render passes were
    // ~3 ms faster with it (docs/optimization-audit-2.md, 0.1.142). So a Turnip run gets "sysmem" unless TU_DEBUG already
    // names gmem / sysmem or the marker file machlator_turnip_gmem (next to the game folder) gives the choice back to
    // Turnip, e.g. to retest a newer driver. The driver is recognised by its folder / library name like the launcher
    // does (DriverStore.isMesa); TU_DEBUG is ignored by other drivers anyway.
    std::string tu_debug = cfg.tu_debug;
    {
        std::string drv = cfg.vk_driver_dir + "/" + cfg.vk_driver_lib;
        for (char& c : drv) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const bool turnip = !cfg.vk_driver_lib.empty() &&
                            (drv.find("freedreno") != std::string::npos || drv.find("turnip") != std::string::npos);
        if (turnip && !tu_mode) {
            if (m.turnip_gmem) {
                MLR_LOGW(kTag, "%s/machlator_turnip_gmem exists: Turnip picks GMEM or sysmem per render pass itself "
                         "(single-frame dark objects in GMEM on v27 A8xx, docs/workarounds.md)", m.marker_dir.c_str());
            } else {
                tu_debug += tu_debug.empty() ? "sysmem" : ",sysmem";
                MLR_LOGI(kTag, "Turnip: render passes in sysmem (TU_DEBUG +sysmem): its GMEM path leaves single-frame "
                         "dark objects on v27 A8xx; Debug -> Turnip flag gmem or TU_AUTOTUNE gives the choice back");
            }
        }
    }
    if (tu_perf) {
        ::setenv("MESA_GPU_TRACES", "print", 1);
        // Only the render pass tracepoints (u_trace toggle of tu_tracepoints.py, env TU_GPU_TRACEPOINT): with all of
        // them on, log 154338 got 24 000 records a second (every draw IB, copy, clear, dispatch), which loaded the CPU
        // enough to halve the frame rate. Mesa parses the value with parse_enable_string (util/u_debug.c) on top of
        // the defaults: a plain name only ADDS a tracepoint, so 0.1.173's "render_pass" still traced everything (log
        // 184010: 48 000 lines a second). "-all" clears the defaults first.
        ::setenv("TU_GPU_TRACEPOINT", "-all,render_pass", 1);
        start_mesa_capture("GPU trace", "MESA_GPU_TRACEFILE");
    }
    if (!m.vk_validation.empty()) {
        ::setenv("MACHLATOR_VK_VALIDATION", m.vk_validation.c_str(), 1);  // read by VkContext::create_instance
    }
    if (!m.wave64_pin.empty()) {
        ::setenv("MACHLATOR_WAVE64_PIN", m.wave64_pin.c_str(), 1);  // read by VkContext (wave size)
    }
    if (const size_t slash = m.cvar_commands.rfind('/'); slash != std::string::npos) {
        // <log dir>/machlator_ue_cvars.txt: console variables an engine module may apply (UE: saved Engine.ini).
        ::setenv("MACHLATOR_UE_CVARS", (m.cvar_commands.substr(0, slash) + "/machlator_ue_cvars.txt").c_str(), 1);
    }
    if (!tu_debug.empty()) {
        ::setenv("TU_DEBUG", tu_debug.c_str(), 1);
        MLR_LOGI(kTag, "TU_DEBUG=%s (read only by Mesa Turnip drivers)", tu_debug.c_str());
    }
    if (!cfg.tu_autotune_algo.empty()) {
        // Read once by tu_autotune::get_env_config() when the first device is created; unknown values make
        // Turnip warn and keep its default.
        ::setenv("TU_AUTOTUNE_ALGO", cfg.tu_autotune_algo.c_str(), 1);
        MLR_LOGI(kTag, "TU_AUTOTUNE_ALGO=%s (read only by Mesa Turnip drivers)", cfg.tu_autotune_algo.c_str());
    }
    if (!cfg.ir3_shader_debug.empty()) {
        // Read once when the ir3 compiler is created (first device); unknown flag names are ignored by Mesa.
        // "nopreamble" keeps uniform loads / guards in the shader body instead of the once-per-draw preamble
        // (test of the per-draw cost of the G-buffer, docs/performance.md 0.1.90). Check "pic=" in the driver stats.
        ::setenv("IR3_SHADER_DEBUG", cfg.ir3_shader_debug.c_str(), 1);
        MLR_LOGI(kTag, "IR3_SHADER_DEBUG=%s (read only by Mesa Turnip drivers; own vk_pipeline_cache_ir3-*.bin)",
                 cfg.ir3_shader_debug.c_str());
    }
    MLR_LOGI(kTag, "Vulkan driver: %s", vk_driver.driver_lib.empty()
                                            ? "system"
                                            : (vk_driver.driver_dir + "/" + vk_driver.driver_lib).c_str());
    return vk_driver;
}

// Frame generation: values first (the present path reads them), then the library (LSFG's shader translation starts
// there). The PSO compile run presents nothing. Without the player's Lossless.dll frame generation is unavailable in
// the run (the launcher and the in-game panel say so).
void configure_frame_generation(const RunnerConfig& cfg) {
    gfx::framegen::set_live(cfg.frame_gen, cfg.fg_flow_percent, cfg.fg_performance);
    gfx::framegen::Config fgc;
    if (!cfg.pso_warmup_only) fgc.dll_path = cfg.lsfg_dll;
    fgc.display_hz = cfg.display_hz;
    gfx::framegen::configure(fgc);
}

// HDR output: possible when the game setting "HDR output" is on (RunnerConfig::hdr_output at start, the overlay's switch
// while the game runs: set_hdr_output_setting), the phone panel reports HDR10 with a peak above SDR white, the Vulkan
// surface offers A2B10G10R10 + HDR10_ST2084 (known after the first swapchain) and the marker machlator_no_hdr is absent.
// Then the game is told an EDR headroom of peak / SDR white (NSScreen), and a layer it sets to EDR + RGBA16Float gets an
// HDR10 swapchain. Otherwise EDR stays 1.0 and a PQ frame the game still makes is tone-mapped to SDR. SDR white: 203 nits
// (ITU-R BT.2408 reference white; Android gives no SDR white level to an app without a SurfaceControl).
// What the phone can do is found once at start; the setting can change later (g_hdr_mtx guards both).
constexpr float kSdrWhiteNits = 203.0f;
std::mutex g_hdr_mtx;
bool g_hdr_probed = false;            // configure_hdr_output ran (the Vulkan surface is known)
const char* g_hdr_cannot = nullptr;   // why the phone cannot show HDR10 (nullptr = it can)
float g_hdr_peak_nits = 0, g_hdr_avg_nits = 0, g_hdr_min_nits = 0;
bool g_hdr_setting = false;           // the game setting, as last set

void apply_hdr_output_locked() {
    const char* why = !g_hdr_setting ? "the game setting \"HDR output\" is off (PQ frames are tone-mapped to SDR)"
                                     : g_hdr_cannot;
    const bool allowed = why == nullptr;
    const float edr = allowed ? g_hdr_peak_nits / kSdrWhiteNits : 1.0f;
    gfx::metal::set_hdr_output(allowed, kSdrWhiteNits, allowed ? g_hdr_peak_nits : kSdrWhiteNits);
    frameworks::set_screen_edr(edr);
    if (allowed) {
        MLR_LOGI(kTag, "HDR output: available (NSScreen EDR %.2f = peak %.0f nits / SDR white %.0f nits; max average "
                 "%.0f, min %.3f nits); used when the game's layer asks for EDR with RGBA16Float: swapchain VkFormat 64 "
                 "(A2B10G10R10), color space 1000104008 (HDR10 ST2084)", static_cast<double>(edr),
                 static_cast<double>(g_hdr_peak_nits), static_cast<double>(kSdrWhiteNits),
                 static_cast<double>(g_hdr_avg_nits), static_cast<double>(g_hdr_min_nits));
    } else {
        MLR_LOGI(kTag, "HDR output: off (%s); NSScreen EDR 1.0, SDR swapchain", why);
    }
}

void configure_hdr_output(const MarkerSettings& m, bool setting_on, gfx::vk::VkContext& vk_ctx) {
    uint32_t types = 0;
    float max_nits = 0, max_avg = 0, min_nits = 0;
    const bool known = frameworks::get_display_hdr(types, max_nits, max_avg, min_nits);
    const bool panel_hdr10 = known && (types & 2u) != 0;
    const bool panel_bright = max_nits > kSdrWhiteNits * 1.05f;
    const bool surface_hdr10 = vk_ctx.hdr10_surface();
    vk_ctx.set_hdr_luminance(max_nits, max_avg, min_nits);
    std::lock_guard lock(g_hdr_mtx);
    g_hdr_cannot = !m.hdr               ? "HDR off"
                   : !known             ? "the launcher sent no display HDR capabilities"
                   : !panel_hdr10       ? "the panel does not report HDR10"
                   : !panel_bright      ? "the panel's peak luminance is not above SDR white"
                   : !surface_hdr10     ? "the Vulkan surface offers no A2B10G10R10 + HDR10_ST2084"
                                        : nullptr;
    g_hdr_peak_nits = max_nits;
    g_hdr_avg_nits = max_avg;
    g_hdr_min_nits = min_nits;
    g_hdr_setting = setting_on;
    g_hdr_probed = true;
    apply_hdr_output_locked();
}
// Creates the Vulkan device and the swapchain on the window.
bool init_vulkan(const RunnerConfig& cfg, const MarkerSettings& m, const gfx::vk::VkDriverConfig& vk_driver,
                 const GamePaths& paths, gfx::vk::VkContext& vk_ctx) {
    // Ray tracing: requested from every driver (0.1.199, user's decision): no self-test, no driver exclusions. The
    // device gets ray query wherever the driver exposes the extensions and features (VkContext::init logs "Ray query:
    // ... enabled="), and whether the game traces is its own graphics setting, left to the player. Known risk: Turnip
    // v27.0.0-20261123-A8xx hangs in its sort when the game builds large structures (measured 2026-11-25,
    // docs/workarounds.md item 23).
    const bool ray_query_requested = !cfg.pso_warmup_only;
    if (ray_query_requested) {
        MLR_LOGI(kTag, "Ray tracing: requested from the driver unconditionally (no self-test); the game's setting decides");
    }
    // Two or three presents per game frame, each image held until the display took it: LSFG with its library loaded,
    // or the built-in FSR 3.1 frame generation when it is the engine chosen at the start (it needs no library; chosen
    // later in the game, it works with the swapchain as it is and may leave frames out).
    if (gfx::framegen::armed() || (!cfg.pso_warmup_only && gfx::metal::present_fg_fsr_chosen())) {
        vk_ctx.set_extra_swapchain_images(2);
    }
    vk_ctx.set_ray_query_requested(ray_query_requested);
    vk_ctx.set_mali_ray_query(m.mali_rt);  // ARM Mali: ray query stays off without machlator_mali_rt (VkContext::init)
    vk_ctx.set_prerotate(m.prerotate);
    vk_ctx.set_present_unlocked(gfx::metal::present_unlocked_requested());  // in-game setting, sent before the start
    // docs/runtime-audit.md M1/M3: buffers and images in the GPU allocator's blocks (A/B bit: own allocations + P10).
    vk_ctx.set_suballocation((cfg.ab_flags & RunnerConfig::kAbLegacyAllocation) == 0);
    // DXVK / vkd3d-proton review item 1: pipelines named by module identifier (A/B bit: always from SPIR-V).
    vk_ctx.set_module_identifiers_requested((cfg.ab_flags & RunnerConfig::kAbLegacyModuleIds) == 0);
    vk_ctx.set_robust_image_off(false);  // its Debug bit went in 0.3.75
    vk_ctx.set_robust_buffer_on((cfg.ab_flags & RunnerConfig::kExpRobustBuffer) != 0);
    vk_ctx.set_ubo_cbuffers_requested((cfg.ab_flags & RunnerConfig::kExpNoUboCbuffers) == 0);
    if ((cfg.ab_flags & RunnerConfig::kExpNoUboCbuffers) != 0) {
        MLR_LOGW(kTag, "Debug switch: constant buffers through device addresses, no push-descriptor UBOs (A/B)");
    }
    // A game that draws with Vulkan through MoltenVK: its calls go straight to this device (mvk_direct.hpp), so it is made
    // with what the game expects. robustBufferAccess: such games ask for it, and Apple's GPUs never fault on a bad read.
    // Also for a run that only compiles: its pipelines are for this very device.
    if (const std::string mvk = gfx::mvk::find_in_bundle(paths.exe_path, paths.bundle_dir); !mvk.empty()) {
        if ((cfg.ab_flags & RunnerConfig::kExpGameMoltenVk) != 0) {
            MLR_LOGW(kTag, "Vulkan functions of the game's own found in %s; Debug switch: the game draws through them, that is "
                     "through Metal", mvk.c_str());
        } else {
            MLR_LOGI(kTag, "Vulkan functions of the game's own found in %s: they will lead to the phone's driver", mvk.c_str());
            vk_ctx.set_game_vulkan(true);
            vk_ctx.set_robust_buffer_on(true);
        }
    }
    if (!vk_ctx.init(cfg.window, cfg.width, cfg.height, &vk_driver)) {
        MLR_LOGE(kTag, "VkContext init failed (window=%p)", static_cast<void*>(cfg.window));
        return false;
    }
    configure_hdr_output(m, cfg.hdr_output, vk_ctx);
    if (vk_ctx.game_vulkan()) {
        const GameProfile* const profile = active_profile();
        gfx::mvk::start(&vk_ctx, profile && profile->goes_on_without_pipelines());
    }
    return true;
}

// Host implementations of what the game imports: Darwin libc, libc++, the ObjC runtime, frameworks, audio, Metal.
void register_host_symbols(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld, const std::string& exe_path,
                           gfx::vk::VkContext& vk_ctx, bool discord_stub) {
    darwin::register_darwin_symbols(resolver, &dyld, exe_path.c_str());
    darwin::register_libcxx_symbols(resolver);
    objc::register_objc_runtime(resolver);
    frameworks::register_framework_shims(resolver);
    frameworks::register_extended_framework_shims(resolver);
    frameworks::register_discord_stub(resolver, dyld, discord_stub);
    audio::register_audio_shims(resolver);
    gfx::metal::register_metal_framework(resolver, &vk_ctx);
}

// Android (targetSdk 30+) gives every malloc() pointer a tag in the top byte (0xb4..., "tagged pointers", TBI); on
// macOS heap pointers have a zero top byte, and code that keeps pointers NaN-boxed in 64-bit values depends on it.
// JavaScriptCore does (JSVALUE64: a cell is a value with no bit of 0xffff000000000002 set; anything with top bits
// set is a double). 0.1.84: Control's UI (Coherent GT) evaluated its scripts with every JS cell at 0xb4000075...
// (Scudo), and died in WebCore::scriptExecutionContextFromExecState (libCoherentGTCore + 0xab2ac, [x0 + 0x588] with
// x0 = the callee's Structure->globalObject = null) right after JSC::profiledEvaluate. Bionic lets a process lower
// the level to NONE at any time; blocks tagged before stay valid and can still be freed. Everything the game
// allocates from here on has a zero top byte, as on a Mac.
void disable_heap_pointer_tags() {
    constexpr int kSetHeapTaggingLevel = -204;  // M_BIONIC_SET_HEAP_TAGGING_LEVEL
    constexpr int kHeapTaggingNone = 0;         // M_HEAP_TAGGING_LEVEL_NONE
    void* before = std::malloc(64);
    const int rc = mallopt(kSetHeapTaggingLevel, kHeapTaggingNone);
    void* after = std::malloc(64);
    MLR_LOGI(kTag, "Heap pointer tags off (macOS heap pointers have a zero top byte; JavaScriptCore and other NaN-boxing "
             "code need it): mallopt rc=%d, malloc before %p, after %p (top byte 0x%02x)", rc, before, after,
             static_cast<unsigned>(reinterpret_cast<uintptr_t>(after) >> 56));
    if ((reinterpret_cast<uintptr_t>(after) >> 56) != 0) {
        MLR_LOGW(kTag, "Heap pointers still carry a tag after mallopt: NaN-boxing code in the game (JavaScriptCore) "
                 "will misread them");
    }
    std::free(before);
    std::free(after);
}

// Pipelines recorded by earlier runs go into the VkPipelineCache before the game starts: the game's own
// vkCreate*Pipelines calls then hit the cache instead of stalling its render thread. Returns true when the run ends
// here (the launcher's "compile PSO" run). `shader_libraries`: the game's .metallib files that lie in its bundle.
bool warm_up_pso_library(const RunnerConfig& cfg, const std::vector<std::string>& shader_libraries) {
    // The fault handlers go in before the warm-up: a driver whose shader compiler faults on a recorded pipeline
    // (Qualcomm's libllvm-qgl.so did, 0.1.106) otherwise dies without the "pipelines in flight" report and the
    // SPIR-V dump that name the pipeline. The launcher's test timer is armed later, where the game starts.
    install_crash_handlers(0);
    using gfx::metal::StartupBuild;
    const auto how = cfg.pso_warmup_only ? StartupBuild::kAll : static_cast<StartupBuild>(std::clamp(cfg.startup_build, 0, 3));
    const gfx::metal::PipelineWarmupResult warm =
        gfx::metal::build_before_start(shader_libraries, how, /*game_follows=*/!cfg.pso_warmup_only);
    if (!cfg.pso_warmup_only) return false;
    MLR_LOGI(kTag, "PSO warm-up only: %u recorded, %u built now, %u failed, %u skipped (%.1f s). Game not started.",
             warm.recorded, warm.built, warm.failed, warm.skipped, warm.seconds);
    if (warm.recorded == 0) {
        MLR_LOGW(kTag, "The PSO library is empty: it is filled while the game runs. Play once, then compile.");
    }
    return true;
}

// Every import without a host implementation is logged when it is bound (once per symbol), not only when it is
// called: data symbols (class refs, constants such as AVFoundation keys) are read, never called, so a call-only log
// missed them. They get a trampoline address, which is wrong data for them.
//
// placeholder_classes (on when an engine module is active; from the Lies of P port): an Objective-C class nobody
// provides (AVPlayer, NSUserDefaults, ...) becomes a placeholder subclass of NSObject under that name instead of a
// stub address. Messages to it then go through objc_msgSend, which logs the selector and answers nil, instead of
// jumping through a class pointer that is really code. Cyberpunk 2077 runs without it, as it was tested.
// Unresolved imports per library (the first binding of each name), for one summary line per image that brought new
// ones: a run's log shows how many are left, library by library.
std::mutex g_unres_mtx;
std::map<std::string, std::pair<uint32_t, uint32_t>> g_unres_by_lib;  // lib -> (functions, data)
uint32_t g_unres_total = 0;
uint32_t g_unres_logged = 0;

void count_unresolved(const std::string& lib, bool data) {
    std::lock_guard lock(g_unres_mtx);
    auto& c = g_unres_by_lib[lib.substr(lib.find_last_of('/') + 1)];
    (data ? c.second : c.first)++;
    ++g_unres_total;
}

void log_unresolved_summary() {
    std::lock_guard lock(g_unres_mtx);
    if (g_unres_total == g_unres_logged) return;
    g_unres_logged = g_unres_total;
    std::string s;
    for (const auto& [lib, c] : g_unres_by_lib) {
        s += (s.empty() ? "" : ", ") + lib + " " + std::to_string(c.first + c.second);
        if (c.second) s += " (" + std::to_string(c.second) + " data)";
    }
    MLR_LOGI(kTag, "Unresolved imports so far: %u | %s", g_unres_total, s.c_str());
}

void log_unresolved_imports(loader::SymbolResolver& resolver, TrampolinePool& trampolines, bool placeholder_classes) {
    resolver.set_unresolved_handler([&trampolines, placeholder_classes](const std::string& lib, const std::string& sym,
                                                                        loader::ImportUse use) -> void* {
        static std::mutex s_mtx;
        static std::unordered_set<std::string> s_seen;
        bool first = false;
        {
            std::lock_guard lock(s_mtx);
            first = s_seen.insert(lib + "|" + sym).second;
        }
        if (placeholder_classes) {
            const bool is_cls = sym.rfind("_OBJC_CLASS_$_", 0) == 0;
            const bool is_meta = sym.rfind("_OBJC_METACLASS_$_", 0) == 0;
            if (is_cls || is_meta) {
                const std::string name = sym.substr(is_cls ? 14 : 18);
                objc::ObjcClass* cls = objc::lookup_class(name.c_str());
                if (!cls) {
                    cls = objc::register_class(strdup(name.c_str()), objc::lookup_class("NSObject"));
                    MLR_LOGW(kTag, "UNRESOLVED ObjC class [%s] %s: placeholder NSObject subclass (methods log, answer nil)",
                             lib.c_str(), name.c_str());
                }
                if (first && is_cls) count_unresolved(lib, true);
                if (cls) return is_cls ? static_cast<void*>(cls) : static_cast<void*>(cls->isa);
            }
            // The image's own tables say the name is never called through a stub (__got / data only): a zeroed data
            // slot, which also takes a call (a function pointer) to the logging trampoline. Disco Elysium's
            // UnityPlayer.dylib (0.1.80 log 224030) had AVCaptureSessionPreset*, AVAudioTimePitchAlgorithm*,
            // CGSizeZero, __dispatch_source_type_timer ... bound to stub addresses, and objc_retain of the first one
            // in a static initializer faulted.
            if (use == loader::ImportUse::kAddress) {
                if (void* slot = trampolines.allocate_data_slot(lib, sym)) {
                    if (first) {
                        MLR_LOGW(kTag, "UNRESOLVED import (data, used only as an address) [%s] %s: bound to a zeroed "
                                 "slot of its own (reads nil / 0; a call through it is logged and returns 0)",
                                 lib.c_str(), sym.c_str());
                        count_unresolved(lib, true);
                    }
                    return slot;
                }
            }
            // An Apple constant (an NSString / CFString pointer, a number, a struct): a zeroed slot of its own, so
            // the game reads nil / 0 instead of the first bytes of a stub's code. Only names that are surely data:
            // a function bound here would jump into zeroes.
            const bool ends_notification = sym.size() > 12 && sym.compare(sym.size() - 12, 12, "Notification") == 0;
            const bool ends_key = sym.size() > 3 && sym.compare(sym.size() - 3, 3, "Key") == 0;
            const bool k_const = sym.size() > 2 && sym[0] == '_' && sym[1] == 'k' &&
                                 std::isupper(static_cast<unsigned char>(sym[2]));
            if (use != loader::ImportUse::kCall && (ends_notification || ends_key || k_const)) {
                if (first) {
                    MLR_LOGW(kTag, "UNRESOLVED import (data) [%s] %s: bound to a zeroed slot of its own (reads nil / 0)",
                             lib.c_str(), sym.c_str());
                    count_unresolved(lib, true);
                }
                return std::calloc(1, 64);
            }
        }
        if (first) {
            // C++ typeinfo/vtables/VTT (__ZTI/__ZTV/__ZTT/__ZTS), facet ids (...2idE), ObjC classes and Apple
            // constants (kFoo, FooKey, FooNotification, GCProductCategory...) are data, not functions.
            auto starts = [&](const char* p) { return sym.rfind(p, 0) == 0; };
            const bool data_like = use != loader::ImportUse::kCall && (starts("_OBJC_CLASS_$_") || starts("_OBJC_METACLASS_$_") || starts("__ZTI") ||
                                   starts("__ZTV") || starts("__ZTT") || starts("__ZTS") ||
                                   sym.find("2idE") != std::string::npos ||
                                   (sym.size() > 2 && sym[1] == 'k' && std::isupper(static_cast<unsigned char>(sym[2]))) ||
                                   sym.find("Key") != std::string::npos || sym.find("Notification") != std::string::npos ||
                                   starts("_GCProductCategory"));
            count_unresolved(lib, data_like);
            if (data_like) {
                MLR_LOGW(kTag, "UNRESOLVED import (data/class, bound to a stub address) [%s] %s", lib.c_str(),
                         sym.c_str());
            } else {
                MLR_LOGI(kTag, "UNRESOLVED import [%s] %s", lib.c_str(), sym.c_str());
            }
        }
        return trampolines.allocate_stub(lib, sym);
    });
}

// Launcher A/B experiment "Simulate an 8 GB phone" (kExpRam8Gb), for memory tests on a phone with more RAM:
//  - the RAM above an 8 GB phone's (MemTotal ~7.4 GiB) is taken as Vulkan device memory, every page written, and kept
//    for the life of the process. GPU memory on this SoC is ordinary RAM that cannot be swapped, so the system then
//    has about the memory an 8 GB phone has, and the low-memory killer weighs this process with it;
//  - when "Memory for the game" is Auto, the game is told 7.4 GiB: the budgets an 8 GB phone gets on Auto.
constexpr uint64_t kSim8GbPhoneBytes = 7580ULL << 20;  // MemTotal of an 8 GB phone, roughly
int64_t mono_now_ns_runner() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
void simulate_8gb_phone(gfx::vk::VkContext& vk_ctx) {
    struct sysinfo si{};
    const uint64_t total = sysinfo(&si) == 0 ? static_cast<uint64_t>(si.totalram) * si.mem_unit : 0;
    if (total <= kSim8GbPhoneBytes + (256ULL << 20)) {
        MLR_LOGI(kTag, "8 GB phone simulation: this device has %llu MiB, no balloon needed",
                 static_cast<unsigned long long>(total >> 20));
        return;
    }
    // Not simply total - 7.4 GiB: a 12 GB phone keeps far more in memory besides the game (log 182222: ~4.2 GiB of
    // system, other apps and kernel against ~2.5-3 GiB on an 8 GB phone), so that balloon left the game ~1 GiB less than
    // an 8 GB phone gives it. The balloon now leaves what an 8 GB phone typically has available when a game starts
    // (MemAvailable ~3.3 GiB), and never more than the RAM difference.
    constexpr uint64_t kSim8GbAvailableBytes = 3300ULL << 20;
    uint64_t avail = 0;
    if (FILE* mf = std::fopen("/proc/meminfo", "re")) {
        char line[128];
        while (std::fgets(line, sizeof(line), mf)) {
            unsigned long long kb = 0;
            if (std::sscanf(line, "MemAvailable: %llu kB", &kb) == 1) {
                avail = kb << 10;
                break;
            }
        }
        std::fclose(mf);
    }
    uint64_t want = total - kSim8GbPhoneBytes;
    if (avail > kSim8GbAvailableBytes) want = std::min(want, avail - kSim8GbAvailableBytes);
    else want = 0;
    MLR_LOGI(kTag, "8 GB phone simulation: MemAvailable now %llu MiB, balloon %llu MiB (leaves ~%llu MiB, an 8 GB "
             "phone's usual), at most the RAM difference %llu MiB",
             static_cast<unsigned long long>(avail >> 20), static_cast<unsigned long long>(want >> 20),
             static_cast<unsigned long long>(kSim8GbAvailableBytes >> 20),
             static_cast<unsigned long long>((total - kSim8GbPhoneBytes) >> 20));
    constexpr VkDeviceSize kChunk = 256ULL << 20;
    VkDevice dev = vk_ctx.device();
    const uint32_t type = vk_ctx.find_memory_type(
        ~0u, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT | VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    const int64_t t0 = mono_now_ns_runner();
    uint64_t got = 0;
    const long page = sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096;
    while (type != UINT32_MAX && got < want) {
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = std::min<VkDeviceSize>(kChunk, want - got);
        ai.memoryTypeIndex = type;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS) break;
        void* p = nullptr;
        if (vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, &p) == VK_SUCCESS && p) {
            // Written, not left to the driver: memory it might commit on first touch is committed now. Kept mapped.
            auto* bytes = static_cast<volatile uint8_t*>(p);
            for (VkDeviceSize o = 0; o < ai.allocationSize; o += static_cast<VkDeviceSize>(page)) bytes[o] = 0xA5;
        }
        got += ai.allocationSize;  // never freed: the process keeps it to its end
    }
    MLR_LOGI(kTag, "8 GB phone simulation: device %llu MiB, %llu of %llu MiB taken as GPU memory in %.0f ms%s; the "
             "game is told %llu MiB",
             static_cast<unsigned long long>(total >> 20), static_cast<unsigned long long>(got >> 20),
             static_cast<unsigned long long>(want >> 20), static_cast<double>(mono_now_ns_runner() - t0) / 1e6,
             type == UINT32_MAX ? " (no host-visible device-local memory type)" : "",
             static_cast<unsigned long long>(darwin_reported_memory_override() >> 20));
}

// Loads the game executable and applies everything that works on its image: the CPU compatibility patches, the
// profile's verified patches, ObjC metadata, then the profile's config variables and state logs. Null when it cannot
// be loaded.
loader::LoadedImage* load_game_image(const std::string& exe_path, loader::DyldRuntime& dyld,
                                     const gfx::vk::VkContext& vk_ctx, const RunnerConfig& cfg, const MarkerSettings& m,
                                     GameProfile* profile) {
    MLR_LOGI(kTag, "Loading Mach-O images...");
    gfx::metal::set_startup_stage(gfx::metal::StartupStage::LoadingGame);
    std::string err;
    auto* main_img = dyld.load_image(exe_path.c_str(), err, false);
    if (!main_img) {
        MLR_LOGE(kTag, "FAIL load_image: %s", err.c_str());
        return nullptr;
    }
    frameworks::report_discord_stub_unknown(dyld.resolver());
    apply_cpu_compat_patches(main_img);
    gfx::mvk::patch_image(*main_img);
    profile_image(cfg, *main_img);
    GameImage gi;
    gi.image = main_img;
    gi.cfg = &cfg;
    gi.markers = &m;
    gi.ray_tracing = vk_ctx.supports_ray_query();
    if (profile) profile->patch_image(gi);
    objc::register_macho_objc_metadata(*main_img);
    if (profile) profile->image_ready(gi);
    return main_img;
}

// Runs the game's static initializers and main() on a 64 MiB stack of their own: the Java thread that calls
// in has about 1 MiB, the main thread on macOS 8 MiB. False when the stack cannot be mapped; else `ret` = main()'s.
// argv: the executable, then the lines of <log dir>/machlator_game_args.txt (MarkerSettings::game_args). Cyberpunk 2077's
// red::CommandLine (built in main from argv[1..]) takes "-key", "-key=value", "-key:value" or "-key" followed by a
// value argument; e.g. -meshQualityLevel=Console_XboxSeriesS (Config::MeshQualityLevel: Default / Console /
// Console_XboxSeriesS), -texQualityLevel=..., -renderPreset=...
// `exec`: the program was started by another one through exec, with those arguments; null for the launcher's start.
bool run_game_main(loader::LoadedImage* main_img, const std::string& exe_path, const MarkerSettings& m,
                   const ExecRequest* exec, loader::DyldRuntime& dyld, TrampolinePool& trampolines, int& ret) {
    auto* entry = reinterpret_cast<int (*)(int, char**, char**, char**)>(main_img->entry_point());
    const size_t stack_sz = 64ULL * 1024 * 1024;
    void* stack_mem = mmap(nullptr, stack_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (stack_mem == MAP_FAILED) {
        MLR_LOGE(kTag, "Failed to mmap 64 MiB stack");
        return false;
    }
    const size_t stack_pg = static_cast<size_t>(getpagesize());
    mprotect(stack_mem, stack_pg, PROT_NONE);
    const uintptr_t stack_top = (reinterpret_cast<uintptr_t>(stack_mem) + stack_sz) & ~0xFULL;

    std::string exe_copy = exe_path;
    std::string argv0 = exe_path;
    std::vector<std::string> args = m.game_args;
    if (exec) {
        args = exec_arguments(exec->argv, exe_path, m.game_args);
        argv0 = args.front();
        args.erase(args.begin());
    }
    for (std::string& a : g_script_args) {
        MLR_LOGI(kTag, "Game argument from the launch script: %s", a.c_str());
        args.push_back(std::move(a));
    }
    g_script_args.clear();
    {
        std::vector<std::string> store_args = take_store_args();
        const bool exchange = std::find(store_args.begin(), store_args.end(), "-AUTH_TYPE=exchangecode") != store_args.end();
        for (std::string& a : store_args) {
            // The one-time sign-in code is a secret for a few minutes: not in the log.
            const bool secret = a.rfind("-AUTH_PASSWORD=", 0) == 0;
            MLR_LOGI(kTag, "Game argument from the store: %s", secret ? "-AUTH_PASSWORD=<hidden>" : a.c_str());
            // Also for EOS games that do not read the argument themselves (darwin_sysctl_env.cpp, eos_login).
            if (secret && exchange) darwin_set_epic_exchange_code(a.c_str() + std::strlen("-AUTH_PASSWORD="));
            args.push_back(std::move(a));
        }
    }
    // A Unity player (Contents/Frameworks/UnityPlayer.dylib) writes its own log, the one that says why a scene did not
    // load or a shader was rejected, to ~/Library/Logs/<company>/<product>/Player.log: inside the app's private data,
    // out of the player's reach (DREDGE / Road Redemption / Death Must Die black screens, 0.2.17). Unity's documented
    // -logFile <path> puts it next to this log instead, as <log>_unity.log, unless the game was given its own -logFile.
    if (!g_run_log_path.empty()) {
        const size_t macos = exe_path.rfind("/MacOS/");
        const bool unity = macos != std::string::npos &&
                           access((exe_path.substr(0, macos) + "/Frameworks/UnityPlayer.dylib").c_str(), F_OK) == 0;
        bool has_log_arg = false;
        for (const std::string& a : args) has_log_arg |= a == "-logFile" || a == "-logfile";
        if (unity && !has_log_arg) {
            std::string unity_log = g_run_log_path;
            if (unity_log.size() > 4 && unity_log.compare(unity_log.size() - 4, 4, ".log") == 0) unity_log.resize(unity_log.size() - 4);
            unity_log += "_unity.log";
            MLR_LOGI(kTag, "Unity player: its own log goes to %s (-logFile)", unity_log.c_str());
            unity_log_copy().start(unity_log);
            args.push_back("-logFile");
            args.push_back(std::move(unity_log));
        }
        // An Unreal Engine game (Contents/UE or Contents/UE4) writes its log (LogOnline, LogEOS, LogNet: why a sign-in
        // or a session failed) to Saved/Logs inside the app's private data. Unreal's -ABSLOG=<path> puts it next to
        // this log, as <log>_ue.log (0.2.20: Palworld's EOS multiplayer), unless the game was given its own -ABSLOG.
        const std::string contents = macos == std::string::npos ? std::string() : exe_path.substr(0, macos);
        const bool unreal = !contents.empty() && (access((contents + "/UE").c_str(), F_OK) == 0 ||
                                                  access((contents + "/UE4").c_str(), F_OK) == 0);
        bool has_abslog = false;
        for (const std::string& a : args) has_abslog |= a.rfind("-ABSLOG=", 0) == 0 || a.rfind("-abslog=", 0) == 0;
        if (unreal && !has_abslog) {
            std::string ue_log = g_run_log_path;
            if (ue_log.size() > 4 && ue_log.compare(ue_log.size() - 4, 4, ".log") == 0) ue_log.resize(ue_log.size() - 4);
            ue_log += "_ue.log";
            MLR_LOGI(kTag, "Unreal Engine: asked to write its own log to %s (-ABSLOG); checked again in 60 s",
                     ue_log.c_str());
            args.push_back("-ABSLOG=" + ue_log);
            // A Shipping build has file logging compiled out and never creates the file (Palworld, 0.2.21 log 074652:
            // the line above named a _ue.log that did not exist). Say so once the engine has had time to open it.
            std::thread([path = ue_log] {
                std::this_thread::sleep_for(std::chrono::seconds(60));
                if (access(path.c_str(), F_OK) == 0) {
                    MLR_LOGI(kTag, "Unreal Engine log: %s is being written", path.c_str());
                } else {
                    MLR_LOGI(kTag, "Unreal Engine log: none after 60 s; this build writes no log of its own "
                             "(a Shipping build has file logging compiled out), so there is no _ue.log for it");
                }
            }).detach();
        }
    }
    std::vector<char*> game_argv;
    game_argv.push_back(argv0.data());
    for (std::string& a : args) game_argv.push_back(a.data());
    game_argv.push_back(nullptr);
    const int game_argc = static_cast<int>(game_argv.size()) - 1;
    char* envp[] = {nullptr};
    char* apple[] = {exe_copy.data(), nullptr};

    darwin_set_program_args(game_argc, game_argv.data(), envp);  // for _NSGetArgc / _NSGetArgv, read before main()
    GameStart start{&dyld, &trampolines, entry, game_argc, game_argv.data(), envp, apple, -1};
    // The game asks for its stack's bounds (IL2CPP's Boehm GC scans the main thread from sp up to
    // pthread_get_stackaddr_np): they are this mapping's, not the thread's original stack.
    uint8_t* const stack_lo = static_cast<uint8_t*>(stack_mem) + stack_pg;
    darwin::set_thread_stack_override(stack_lo, static_cast<size_t>(stack_top - reinterpret_cast<uintptr_t>(stack_lo)));
    mlr_call_on_stack(&start, &run_game_on_stack, reinterpret_cast<void*>(stack_top));
    darwin::set_thread_stack_override(nullptr, 0);
    ret = start.ret;
    return true;
}

// The program exec asked for takes the place of the one that ran: its variables, its bundle and executable for
// everything that asks, an empty image list, and the engine module of its bundle.
void enter_exec_program(const ExecRequest& request, const RunnerConfig& cfg, GameProfile* profile, GamePaths& paths,
                        loader::SymbolResolver& resolver, loader::DyldRuntime& dyld, EngineModule*& engine) {
    MLR_LOGI(kTag, "=== exec: %s takes the place of %s (%zu arguments) ===", request.path.c_str(),
             paths.exe_path.c_str(), request.argv.empty() ? 0 : request.argv.size() - 1);
    for (const std::string& kv : request.env) {
        const size_t eq = kv.find('=');
        // DYLD_*: the runtime's loader finds a game's libraries by itself. HOME and TMPDIR stay the app's folders.
        if (eq == std::string::npos || eq == 0 || kv.rfind("DYLD_", 0) == 0 || kv.rfind("HOME=", 0) == 0 ||
            kv.rfind("TMPDIR=", 0) == 0) {
            continue;
        }
        setenv(kv.substr(0, eq).c_str(), kv.c_str() + eq + 1, 1);
    }
    paths.exe_path = request.path;
    if (const std::string own = bundle_of_executable(request.path); !own.empty()) paths.bundle_dir = own;
    set_program_identity(paths, cfg, profile);
    darwin::init_darwin_sys_context(&dyld, paths.exe_path);
    dyld.begin_new_program();
    EngineModule* const own_engine = find_engine_for(paths.bundle_dir);
    if (own_engine && own_engine != engine) {
        MLR_LOGI(kTag, "Engine module: %s (%s)", own_engine->id(), own_engine->display_name());
        own_engine->register_host_symbols(resolver, dyld);
        frameworks::register_host_net_shims(resolver);  // last, as at the start
        engine = own_engine;
    }
}

}  // namespace

void set_relaunch_sink(void (*sink)(const char* request_file)) { g_relaunch_sink = sink; }
void set_game_end_hook(void (*hook)()) { g_game_end_hook = hook; }

void set_store_args(std::vector<std::string> args) {
    std::lock_guard lk(g_store_args_mtx);
    g_store_args = std::move(args);
}

void set_launch_script(std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> env,
                       std::string cwd) {
    std::lock_guard lk(g_store_args_mtx);
    g_launch_script.args = std::move(args);
    g_launch_script.env = std::move(env);
    g_launch_script.cwd = std::move(cwd);
}

void set_hdr_output_setting(bool on) {
    std::lock_guard lock(g_hdr_mtx);
    if (on == g_hdr_setting) return;
    g_hdr_setting = on;
    if (!g_hdr_probed) return;  // before the swapchain: configure_hdr_output reads RunnerConfig::hdr_output
    MLR_LOGI(kTag, "HDR output: the game setting was turned %s while the game runs", on ? "on" : "off");
    apply_hdr_output_locked();
}

int run_game(const RunnerConfig& cfg) {
    const std::string log_dir = start_logging(cfg);
    g_run_log_path = cfg.log_file_path;
    GameProfile* const profile = find_profile(cfg.profile_id);
    set_active_profile(profile);
    GamePaths paths = prepare_process(cfg, profile);
    if (paths.exe_path.empty()) {
        MLR_LOGE(kTag, "No executable to start: the launcher passed neither a path nor a known game profile");
        return 1;
    }
    // A game run from a PC (the launcher named it with vfs::set_net_game): its folder is mirrored and the executable
    // and libraries fetched before anything reads them; a PC that cannot be reached stops the start here (logged).
    if (!vfs::mount_net_game(paths.bundle_dir)) return 1;
    if (profile) profile->prepare(cfg);
    const MarkerSettings markers = read_marker_settings(cfg.game_root, log_dir);
    apply_marker_switches(markers);
    if (!markers.raw_galaxy) darwin::install_offline_gog_services(cfg.game_root, paths.bundle_dir);
    // A game that bundles Microsoft's PlayFab Party (crossplay) is kept offline: its PartyInitialize crashed the runtime.
    darwin::install_offline_playfab_party();
    // 8 GB phone simulation: the game is told an 8 GB phone's RAM (when the setting is Auto) before anything sizes
    // itself from it (configure_metal's low-memory defaults, the memory budget); the balloon comes after Vulkan.
    if ((cfg.ab_flags & RunnerConfig::kExpRam8Gb) && darwin_reported_memory_override() == 0) {
        darwin_set_reported_memory(kSim8GbPhoneBytes);
    }
    configure_metal(cfg, markers, profile);
    // Here: the switch is known, and the threads that exist now are Android's and the launcher's. This thread becomes
    // the game's main thread.
    darwin::placement::start();
    const gfx::vk::VkDriverConfig vk_driver = configure_driver(cfg, markers);
    configure_frame_generation(cfg);

    // The game's world: the Vulkan context the Metal runtime draws with, the loaded images, their stubs and the
    // symbol tables. Until the game's main() runs it is torn down with this function (start-up failures, the PSO
    // warm-up). Once main() ran it is kept for the rest of the process, like a Darwin process keeps its executable and
    // frameworks until it ends: code of the game still runs after main() returns (thread-local destructors of the
    // game when this thread exits, threads of the game parked in its code) and must find it mapped (friend's log
    // 2026-12-02: SIGSEGV at a game-code PC from the TLV destructors once the image had been unmapped).
    struct GameWorld {
        gfx::vk::VkContext vk_ctx;
        TrampolinePool trampolines;
        loader::SymbolResolver resolver;
        loader::DyldRuntime dyld{resolver};
    };
    auto world = std::make_unique<GameWorld>();
    gfx::vk::VkContext& vk_ctx = world->vk_ctx;
    if (!init_vulkan(cfg, markers, vk_driver, paths, vk_ctx)) return 1;

    TrampolinePool& trampolines = world->trampolines;
    loader::SymbolResolver& resolver = world->resolver;
    loader::DyldRuntime& dyld = world->dyld;
    g_dyld_for_crash = &dyld;
    // When the world ends with this function, a late crash report must not read it.
    struct ClearDyld {
        const std::unique_ptr<GameWorld>& world;
        ~ClearDyld() {
            if (world) g_dyld_for_crash = nullptr;
        }
    } clear_dyld{world};
    // Stubs bound into an image become executable before its initializers run (TrampolinePool::seal).
    dyld.set_before_initializers_hook([&trampolines] {
        trampolines.seal();
        log_unresolved_summary();  // before the image's initializers: also in a log that ends in one of them
        objc::run_pending_loads();
    });
    // ObjC classes, categories, selrefs and class refs of every bundled dylib (until 0.1.67 only the executable's:
    // Palworld's libEOSSDK allocated one of its own classes, read as a host class with a garbage instance size and
    // aborted, log 173257). Dependencies are mapped first, so their classes are known to the images that use them.
    // The CPU compatibility patches too, for every dylib and bundle (until 0.1.88 only the executable's: Unity's code
    // is all in UnityPlayer.dylib, whose 87 TPIDRRO_EL0 reads stayed unpatched and the first one ended Disco Elysium
    // right after LC_MAIN, 0.1.87 log). Before the image's initializers, as for the executable.
    dyld.set_image_mapped_hook([cfg](loader::LoadedImage& img) {  // a copy: a library may load after run_game returned
        apply_cpu_compat_patches(&img);
        gfx::mvk::patch_image(img);
        run_image_hooks(img, cfg);
        profile_image(cfg, img);
        objc::register_macho_objc_metadata(img);
        MLR_LOGI(kTag, "ObjC metadata of %s registered", img.parsed.path.c_str());
    });
    // The Mac's en0 address for a Mac App Store game's receipt check (game setting; empty = no en0).
    frameworks::set_mac_address(cfg.mac_address);
    // Steam DRM-free: the offline Steam API shim pretends init succeeded (game setting; before register_host_symbols).
    frameworks::set_steam_drm_free(cfg.steam_drm_free);
    register_host_symbols(resolver, dyld, paths.exe_path, vk_ctx, cfg.discord_stub);
    // The engine module of this game, if its bundle is recognised: after the core's shims, it fills only the names
    // nobody else provides.
    EngineModule* engine = find_engine_for(paths.bundle_dir);
    if (engine) {
        MLR_LOGI(kTag, "Engine module: %s (%s)", engine->id(), engine->display_name());
        engine->register_host_symbols(resolver, dyld);
    } else {
        MLR_LOGI(kTag, "Engine module: none for this bundle");
        if (!profile || profile->whole_core_set(cfg)) {
            // A game the runtime knows nothing about (Control, 0.1.67 log 174258): the core's whole set, the one the
            // UE module registers for its games, so it does not start with a smaller one than the engines get.
            objc::register_block_classes();
            frameworks::register_foundation_extras(resolver);
            frameworks::register_darwin_compat_shims(resolver, dyld);
            MLR_LOGI(kTag, "No engine module: the core's full Foundation / libSystem set registered");
        }
    }
    // HTTP, certificate checks and the keychain on the host's network (frameworks_net.inl): last, so they replace the
    // offline fallbacks of the same names above.
    frameworks::register_host_net_shims(resolver);
    if (warm_up_pso_library(cfg, engine ? engine->shader_libraries(paths.bundle_dir) : std::vector<std::string>{})) return 0;
    if (!markers.no_shader_pretranslate) {
        // After the warm-up (which needs the cores) and in parallel with the game's start: every shader of the shader
        // caches the profile names goes into the SPIR-V cache, once per cache variant.
        std::vector<std::string> caches;
        if (profile) caches = profile->shader_caches(cfg);
        if (!caches.empty()) gfx::metal::start_shader_pretranslation(std::move(caches));
    }

    if (cfg.ab_flags & RunnerConfig::kExpRam8Gb) simulate_8gb_phone(vk_ctx);
    // Placeholder classes and zeroed data slots for an engine module's game and for any game without a profile
    // (Control, 0.1.67 log 174258: no profile, no module, crashed on a constant bound to a stub address); Cyberpunk
    // keeps the binding it was tested with.
    log_unresolved_imports(resolver, trampolines, engine != nullptr || profile == nullptr || profile->whole_core_set(cfg));
    if (profile) {
        resolver.set_export_interceptor(
            [profile](const std::string& image_basename, const std::string& name, void* addr) {
                return profile->intercept_export(image_basename, name, addr);
            });
    }
    disable_heap_pointer_tags();
    install_crash_handlers(cfg.alarm_seconds);
    start_stall_sampler();
    // SIGRTMIN + 7: the stall sampler; + 9, + 10: darwin_libsystem_ext.cpp.
    if (cfg.ab_flags & RunnerConfig::kExpCpuProfile) cpu_profiler::start(SIGRTMIN + 8, g_va_mask);

    darwin::set_exec_handler(&exec_prepare, &exec_commit);
    darwin::set_spawn_handler(&spawn_prepare);
    darwin::set_process_end_hook(&on_process_end);
    int ret = -1;
    ExecRequest exec;
    for (bool by_exec = false;; by_exec = true) {
        loader::LoadedImage* main_img = load_game_image(paths.exe_path, dyld, vk_ctx, cfg, markers, profile);
        if (!main_img || !run_game_main(main_img, paths.exe_path, markers, by_exec ? &exec : nullptr, dyld, trampolines, ret)) {
            // Code of a program that already ran may still be reached (see GameWorld): its world stays.
            if (by_exec) (void)world.release();
            return 1;
        }
        if (!g_exec.requested) break;
        g_exec.requested = false;
        exec = std::move(g_exec.request);
        enter_exec_program(exec, cfg, profile, paths, resolver, dyld, engine);
    }

    MLR_LOGI(kTag, "Game main() returned %d (trampoline stubs: %zu); the game's images, stubs and the Vulkan context "
             "stay until the process ends", ret, trampolines.stub_count());
    // A game that asked for another app and then returned from main() (Path of Exile's updater starts its new copy
    // with openApplicationAtURL, 0.4.2 log 20261215_074948): the request goes to the launcher now, as it does at exit().
    // Left to the launcher's screen after nativeRunGame, it was lost when the process ended first (that run ended with
    // SIGABRT 1.3 s after main() returned, the new copy never started and the next start downloaded the update again).
    if (g_relaunch_requested.load()) darwin::run_process_end_hook();
    darwin::write_file_io_report(+[](const char* s) {
        const size_t n = std::strlen(s);
        MLR_LOGI(kTag, "%.*s", static_cast<int>(n > 0 && s[n - 1] == '\n' ? n - 1 : n), s);
    }, false);
    // Deliberately never freed: see GameWorld above. The launcher ends the process right after this returns.
    (void)world.release();
    gfx::metal::shutdown_flush();  // pipeline cache + log
    gfx::vk::restore_gpu_power();
    std::fflush(stdout);
    std::fflush(stderr);
    return ret;
}

}  // namespace machlator::game

