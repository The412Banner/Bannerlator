#include "metal_api.hpp"
#include "metal_shaders.hpp"
#include "metal_tess.hpp"
#include "constexpr_sampler.hpp"
#include "indexed_draw_split.hpp"
#include "msl_to_air.hpp"
#include "compile_governor.hpp"
#include "metal_runtime_particles.hpp"
#include "metal_runtime_pso_wait.hpp"
#include "open_cmdbufs.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <dlfcn.h>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <climits>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <pthread.h>
#include <linux/futex.h>

#include "../../core/device_info.hpp"
#include "../../core/logger.hpp"
#include "../../core/thread_annotations.hpp"
#include "../../darwin/thread_placement.hpp"
#include "../../darwin/thread_policy.hpp"
#include "../../objc/objc_runtime.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../frameworks/vsync_pacer.hpp"
#include "../framegen/lsfg_host.hpp"
#include "../mvk/late_pipelines.hpp"
#include "../mvk/mvk_direct.hpp"
#include "../mvk/pipeline_book.hpp"
#include "../nn/nn_vk.hpp"
#include "../../vfs/net_vfs.hpp"
#include "../vulkan/perf_hint.hpp"
#include "../vulkan/gpu_allocator.hpp"
#include "../vulkan/gpu_turbo.hpp"
#include "../vulkan/mali_counters.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <sys/resource.h>
#ifdef __ANDROID__
#include <android/native_window.h>
#endif

// Apple Blocks runtime (darwin_dispatch.cpp): heap copy of a guest block (MTLCommandBuffer handlers,
// MTLSharedEvent listeners are kept past the call that hands them over).
extern "C" void* darwin_Block_copy(void* blk);
extern "C" void darwin_Block_release(void* blk);
extern "C" void* darwin_dispatch_queue_create(const char* label, void* attr);
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));
// Blocking dispatch_semaphore_wait calls and time (darwin_dispatch.cpp), for the frame pacing log.
extern "C" void darwin_dispatch_semaphore_stats(uint64_t* blocked_waits, uint64_t* blocked_ns);
extern "C" bool darwin_dispatch_data_get(void* data, const uint8_t** out_bytes, size_t* out_size);
// [0] semaphore_signal calls, [1] semaphore_wait calls, [2] semaphores created, [3] QoS requests, [4] applied, [5] failed.
extern "C" void darwin_thread_stats(uint64_t out[6]);

namespace machlator::gfx::metal {

// Pixel format audit (defined next to the kMtlFormats table).
void audit_format_use(uint64_t mtl_fmt, uint32_t use, const char* where);
void log_format_capabilities();

// The Metal runtime is one translation unit: this file holds the public functions (metal_api.hpp) and includes the
// parts below in a fixed order; each part sees everything before it. Split in 0.1.231 without changing the compiled
// code (docs/runtime-audit.md, phase 5, has the map from the old line numbers to the parts). Part names by module:
//   core_     object layouts, locks, shared state, formats and barriers, bindless
//   mem_      heaps, the texture pool, resource lifetime and the MTLBuffer / MTLTexture methods
//   shader_   libraries, functions, vertex input and pipeline descriptors (pso_library: the PSO library)
//   rec_      command buffers, render passes, encoders, draws and dispatches
//   submit_   completion tracking, command pools and the init batch, commit
//   present_  layer, surface, drawables (present, mtlfx: frame composite, upscalers, frame generation)
//   diag_     GPU forensics and timing, stage-0 measurements, the periodic log lines, draw statistics
//             (frame_probe, flash_probe: probes)
//   setup_    class registration and start-up
namespace {

constexpr const char* kTag = "MLR_MTL";

vk::VkContext* g_vk = nullptr;

// Metal ABI structs and the runtime's Metal objects: metal_runtime_core_objects.inl
#include "metal_runtime_core_objects.inl"

// GPU fault forensics and GPU timing: metal_runtime_diag_gpu.inl
#include "metal_runtime_diag_gpu.inl"

// Render and compute encoder objects, class pointers: metal_runtime_rec_encoder_types.inl
#include "metal_runtime_rec_encoder_types.inl"

// Per-thread statistics and the recording / submit locks: metal_runtime_core_locks.inl
#include "metal_runtime_core_locks.inl"

// Stage-0 measurements: metal_runtime_diag_stage0.inl
#include "metal_runtime_diag_stage0.inl"

// Recording guards and shared runtime state: metal_runtime_core_state.inl
#include "metal_runtime_core_state.inl"

// Texture write history (diagnostic a game profile turns on): metal_runtime_diag_texhist.inl
#include "metal_runtime_diag_texhist.inl"

// Vulkan format helpers, render target views, barriers: metal_runtime_core_formats_barriers.inl
#include "metal_runtime_core_formats_barriers.inl"

// Driver self-test, bindless infrastructure and the args ring: metal_runtime_core_bindless.inl
#include "metal_runtime_core_bindless.inl"

// MTLHeap placement and the texture memory pool: metal_runtime_mem_heaps.inl
#include "metal_runtime_mem_heaps.inl"

// Resource lifetime, MTLDevice / MTLBuffer / MTLTexture: metal_runtime_mem_resources.inl
#include "metal_runtime_mem_resources.inl"

// MTLLibrary and MTLFunction, shader diagnostics: metal_runtime_shader_library.inl
#include "metal_runtime_shader_library.inl"

// Vertex input and render pipeline descriptors: metal_runtime_shader_pipeline_desc.inl
#include "metal_runtime_shader_pipeline_desc.inl"

// PSO library: recording of pipeline states and the warm-up that rebuilds them: metal_runtime_pso_library.inl
#include "metal_runtime_pso_library.inl"

// CAMetalLayer, the Android surface and the game's frame generation state: metal_runtime_present_layer.inl
#include "metal_runtime_present_layer.inl"

// Present path: FSR 1 / SGSR 1 upscaler, drawable composite, frame generation: metal_runtime_present.inl
#include "metal_runtime_present.inl"

// Swapchain textures, frame pacing and -nextDrawable: metal_runtime_present_drawable.inl
#include "metal_runtime_present_drawable.inl"

// GPU completion tracking: metal_runtime_submit_completion.inl
#include "metal_runtime_submit_completion.inl"

// Vulkan call accounting and the frame pacing log: metal_runtime_diag_perf_log.inl
#include "metal_runtime_diag_perf_log.inl"

// Command pools, the init batch and retired command buffers: metal_runtime_submit_cmd_pools.inl
#include "metal_runtime_submit_cmd_pools.inl"

// MTLCommandQueue -> MTLCommandBuffer, pipeline state variants: metal_runtime_rec_cmd_buffer.inl
#include "metal_runtime_rec_cmd_buffer.inl"

// Frame probe (per-frame CPU / GPU pacing diagnostics): metal_runtime_frame_probe.inl
#include "metal_runtime_frame_probe.inl"

// Scheduled shader-input watch a game profile sets up (DIAGWATCH lines): metal_runtime_diag_watch.inl
#include "metal_runtime_diag_watch.inl"

// Interface audit (UIAUDIT lines; on by itself on Adreno 840, marker machlator_ui_audit): metal_runtime_diag_ui_audit.inl
#include "metal_runtime_diag_ui_audit.inl"

// Render passes and the render command encoder: metal_runtime_rec_render_encoder.inl
#include "metal_runtime_rec_render_encoder.inl"

// Skinning, LRZ stencil and compute threadgroup statistics: metal_runtime_diag_draw_stats.inl
#include "metal_runtime_diag_draw_stats.inl"

// Draws put off to the end of their render pass: metal_runtime_rec_postponed.inl
#include "metal_runtime_rec_postponed.inl"

// Draws, end of encoding, the compute encoder and dispatches: metal_runtime_rec_draw_dispatch.inl
#include "metal_runtime_rec_draw_dispatch.inl"

// Present brightness probe (performance diagnostics): metal_runtime_flash_probe.inl
#include "metal_runtime_flash_probe.inl"

// presentDrawable:, commit and present pacing: metal_runtime_submit_commit.inl
#include "metal_runtime_submit_commit.inl"

// Surface, swapchain and present of a game that calls Vulkan itself: metal_runtime_vk_direct.inl
#include "metal_runtime_vk_direct.inl"

}  // namespace

PFN_vkVoidFunction vk_direct_function(std::string_view name) { return vk_direct::function(name); }
void note_direct_pipelines(uint32_t n, int64_t ns) {
    g_pipelines_created.fetch_add(n, std::memory_order_relaxed);
    (ns < kHudCachedNs * n ? g_hud_done_cached : g_hud_done_compiled).fetch_add(n, std::memory_order_relaxed);
    maybe_save_pipeline_cache();
}
bool note_direct_pipeline(const std::string& name) { return !vk_direct::list_as_built(name); }
bool direct_pipeline_noted(const std::string& name) { return vk_direct::is_listed(name); }
std::string mtl_device_name() { return device_name_text(dev_supports_raytracing(nullptr, nullptr)); }

void surface_lost() {
    ANativeWindow* stale = nullptr;
    {
        std::lock_guard lock(g_surface_mtx);
        g_surface_epoch.fetch_add(1, std::memory_order_release);
        // A surface handed over but not yet swapped in is the one being destroyed (a quick round trip).
        stale = g_pending_window;
        g_pending_window = nullptr;
        g_surface_lost.store(true, std::memory_order_release);
    }
#ifdef __ANDROID__
    if (stale) ANativeWindow_release(stale);
#endif
    int64_t expected = 0;
    g_away_since_ns.compare_exchange_strong(expected, mono_now_ns(), std::memory_order_relaxed);
    MLR_LOGI(kTag, "Android surface destroyed: presenting paused%s", stale ? " (a surface not yet swapped in dropped)" : "");
    // Android: once surfaceDestroyed returns, no thread may touch the surface. Until 0.1.229 the swapchain stayed
    // until the game's next drawable request (docs/runtime-audit.md V1).
    std::lock_guard rel(g_surface_release_mtx);
    if (g_surface_closing || !g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    const int64_t t0 = mono_now_ns();
    const bool released = release_lost_swapchain();
    MLR_LOGI(kTag, "Surface lost (app in background): swapchain %s before surfaceDestroyed returned (%.1f ms on the "
             "activity's thread), rendering continues without presenting; drawable requests wait up to 1 s each",
             released ? "released" : "already gone", static_cast<double>(mono_now_ns() - t0) / 1e6);
}

void set_present_unlocked(bool on) {
    const bool prev = g_present_unlocked.exchange(on, std::memory_order_relaxed);
    if (prev == on) return;
    g_present_mode_dirty.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "Refresh-rate cap: %s (applied at the next drawable)",
             on ? "UNLOCKED - presents do not wait for the display's refresh (MAILBOX)" : "on (FIFO, vsync)");
}

bool present_unlocked_requested() { return g_present_unlocked.load(std::memory_order_relaxed); }

void add_present_observer(void (*fn)(uint64_t frame)) {
    for (std::atomic<void (*)(uint64_t)>& slot : g_present_observers) {
        void (*expected)(uint64_t) = nullptr;
        if (slot.compare_exchange_strong(expected, fn, std::memory_order_acq_rel)) return;
    }
    MLR_LOGE(kTag, "add_present_observer: every place is taken, the new one is not called");
}

void set_present_upscaler(uint32_t mode, float sharpness) {
    if (mode > 2) {
        MLR_LOGW(kTag, "set_present_upscaler: unknown mode %u: bilinear", mode);
        mode = 0;
    }
    sharpness = std::clamp(sharpness, 0.0f, 1.0f);
    const uint32_t prev = present_up::g_mode.exchange(mode, std::memory_order_relaxed);
    const float prev_sharp = present_up::g_sharp.exchange(sharpness, std::memory_order_relaxed);
    if (prev != mode || prev_sharp != sharpness) {
        static const char* const kNames[] = {"bilinear", "AMD FSR 1 (EASU + RCAS)", "Qualcomm SGSR 1"};
        MLR_LOGI(kTag, "Present upscaler: %s, sharpness %.0f%% (runs while the game's frame is smaller than the "
                 "swapchain)", kNames[mode], static_cast<double>(sharpness) * 100.0);
    }
}

PictureState picture_state() {
    const uint64_t frame = present_up::g_shown_frame.load(std::memory_order_relaxed);
    const uint64_t screen = present_up::g_shown_screen.load(std::memory_order_relaxed);
    const mvk::late::Size scene = mvk::late::scene();
    return {present_up::g_shown_by.load(std::memory_order_relaxed), static_cast<uint32_t>(frame >> 32),
            static_cast<uint32_t>(frame), static_cast<uint32_t>(screen >> 32), static_cast<uint32_t>(screen), scene.width,
            scene.height};
}

void surface_resized(uint32_t width, uint32_t height) {
    if (width == 0 || height == 0) return;
    g_surface_resized.store((static_cast<uint64_t>(width) << 32) | height, std::memory_order_release);
    MLR_LOGI(kTag, "Android surface resized to %ux%u: swapchain will be rebuilt at the next drawable", width, height);
}

void surface_available(ANativeWindow* window) {
    if (!window) return;
    ANativeWindow* stale = nullptr;
    {
        std::lock_guard lock(g_surface_mtx);
        stale = g_pending_window;
        g_pending_window = window;
    }
    g_surface_cv.notify_all();  // a drawable request waiting for it (wait_for_surface)
#ifdef __ANDROID__
    if (stale) ANativeWindow_release(stale);
#endif
    MLR_LOGI(kTag, "Android surface recreated: swapchain will be rebuilt at the next drawable");
}

void report_pipelines_in_flight(int crash_tid, const char* dump_dir, void (*emit)(const char*)) {
    char line[640];
    for (auto& s : g_inflight) {
        const int32_t tid = s.tid.load(std::memory_order_acquire);
        if (tid == 0) continue;
        const bool mine = tid == crash_tid;
        std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT tid=%d%s: %s\n", tid,
                      mine ? " (crashing thread)" : "", s.desc);
        emit(line);
        // Every thread's pipeline is dumped, not only the crashing one: when several threads are inside the
        // driver's compiler at once, the fault may come from the combination rather than from one shader.
        (void)mine;
        if (!dump_dir || !dump_dir[0]) continue;
        // <tag>.spv = what the driver was compiling; <tag>.air.bc = its source (tests/test_shaders/air_corpus).
        for (int i = 0; i < 2; ++i) {
            if (!s.spv_tag[i][0]) continue;
            if (s.spv_file[i][0] || s.air_file[i][0]) {
                // Not held in memory any more: the files below have them (the .spv cache entry starts with a 40-byte
                // header and the fallback reason; fn_*.bin is the PSO-library record of the AIR function).
                std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: %s SPIR-V in %s | AIR in %s\n", s.spv_tag[i],
                              s.spv_file[i][0] ? s.spv_file[i] : "(memory, dumped below)",
                              s.air_file[i][0] ? s.air_file[i] : "(memory, dumped below)");
                emit(line);
                // Those files are in the app's private folder, which nothing outside the app can read on a
                // non-debuggable build (Palworld 0.1.69 log 184638: the driver's crash could only be traced through
                // the game's own metallib). Copied next to the log, as they are (header included).
                const char* const src_files[2] = {s.spv_file[i], s.air_file[i]};
                const char* const dst_suffix[2] = {".cache.spv", ".fn.bin"};
                for (int k = 0; k < 2; ++k) {
                    if (!src_files[k][0]) continue;
                    const int in = ::open(src_files[k], O_RDONLY | O_CLOEXEC);
                    if (in < 0) continue;
                    char path[512];
                    ::mkdir(dump_dir, 0775);
                    std::snprintf(path, sizeof(path), "%s/crash_%s%s", dump_dir, s.spv_tag[i], dst_suffix[k]);
                    const int out = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                    size_t copied = 0;
                    if (out >= 0) {
                        char buf[4096];
                        for (;;) {
                            const ssize_t n = ::read(in, buf, sizeof(buf));
                            if (n <= 0) break;
                            if (::write(out, buf, static_cast<size_t>(n)) != n) break;
                            copied += static_cast<size_t>(n);
                        }
                        ::close(out);
                    }
                    ::close(in);
                    std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: copied %zu bytes -> %s\n", copied, path);
                    emit(line);
                }
            }
            const struct {
                const char* suffix;
                const void* data;
                size_t bytes;
                const char* what;
            } files[2] = {{".spv", s.spv[i], s.spv_words[i] * 4, "SPIR-V"}, {".air.bc", s.air[i], s.air_bytes[i], "AIR"}};
            for (const auto& fdesc : files) {
                if (!fdesc.data || fdesc.bytes == 0) continue;
                char path[512];
                ::mkdir(dump_dir, 0775);  // created lazily elsewhere; a crash in the PSO warm-up comes before that
                std::snprintf(path, sizeof(path), "%s/crash_%s%s", dump_dir, s.spv_tag[i], fdesc.suffix);
                const int fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
                if (fd < 0) continue;
                const auto* p = static_cast<const char*>(fdesc.data);
                size_t left = fdesc.bytes;
                while (left > 0) {
                    const ssize_t n = ::write(fd, p, left);
                    if (n <= 0) break;
                    p += n;
                    left -= static_cast<size_t>(n);
                }
                ::close(fd);
                std::snprintf(line, sizeof(line), "  PIPELINE IN FLIGHT: %s %zu bytes -> %s%s\n", fdesc.what,
                              fdesc.bytes, path, left ? " [short write]" : "");
                emit(line);
            }
        }
    }
}

void on_memory_trim(int level) {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) {
        MLR_LOGI(kTag, "onTrimMemory(%d): no GPU device yet, nothing to trim", level);
        return;
    }
    const vk::VkContext::MemoryStats ms = g_vk->memory_stats();
    g_vk->trim_memory();  // wakes the allocator's thread: it frees every empty block and the queued dedicated memory
    MLR_LOGI(kTag, "onTrimMemory(%d): GPU memory %llu MiB, of it %llu MiB free inside GPU allocator blocks: %s", level,
             static_cast<unsigned long long>(ms.device_total() >> 20),
             static_cast<unsigned long long>((ms.pool_blocks > ms.pool_used ? ms.pool_blocks - ms.pool_used : 0) >> 20),
             g_vk->suballocation_enabled()
                 ? "empty blocks freed on the allocator's thread (\"freed\" in the next GPU allocator line)"
                 : "GPU allocator off (legacy allocation), nothing to give back");
}

void on_app_background() {
    save_pipeline_cache_now(/*force=*/true, /*wait=*/false);
}

bool request_frame_probe(const std::string& label, const std::string& log_dir) {
    return frame_probe::request_on_demand(label, log_dir);
}

void shutdown_flush() {
    {
        // The runner's Vulkan context goes away after this: surface_lost() must not reach it (and one that is
        // releasing the swapchain right now finishes first).
        std::lock_guard rel(g_surface_release_mtx);
        g_surface_closing = true;
    }
    MLR_LOGI(kTag, "Shutdown requested: saving the pipeline cache and flushing the log");
    pso_pool_stop();  // no pool thread may be inside the driver once the device goes
    mvk::late::stop(std::chrono::seconds(5));
    bg_stop();        // nor a background pipeline compile (metal_runtime_pso_gpl.inl)
    particles::stop();
    save_pipeline_cache_now(/*force=*/true, /*wait=*/true);
    flush_log();
    const int fd = get_log_file_fd();
    if (fd >= 0) ::fsync(fd);
}

void get_perf_stats(MetalPerfStats& out) {
    out.total_frames = g_present_count.load(std::memory_order_relaxed);
    out.total_draws = g_total_draw_count.load(std::memory_order_relaxed);
    out.fps_x10 = g_fps_x10.load(std::memory_order_relaxed);
    out.draws_per_sec = g_draws_per_sec.load(std::memory_order_relaxed);
    out.last_present_ns = g_last_present_ns.load(std::memory_order_relaxed);
    out.surface_lost = g_surface_lost.load(std::memory_order_relaxed);
    if (out.surface_lost) {
        std::lock_guard lock(g_surface_mtx);
        out.surface_back = g_pending_window != nullptr;
    }
    out.compiling_pipeline = g_pipeline_compile_depth.load(std::memory_order_relaxed) > 0;
    out.gpu_busy_ns = g_gpu_busy_ns_total.load(std::memory_order_relaxed);
    out.gpu_queue_busy_ns = g_stat_gpu_busy_ns.load(std::memory_order_relaxed);
    out.generated_frames = framegen::stats().generated;
    out.gpu_fault_stubs = gpu_fault_stub_count();
}

void get_pipeline_hud_stats(PipelineHudStats& out) {
    constexpr auto r = std::memory_order_relaxed;
    out.building_gfx = std::max(0, g_hud_building_gfx.load(r));
    out.building_cs = std::max(0, g_hud_building_cs.load(r));
    const auto& pool = g_pso_pool.stats;
    const uint32_t pool_wanted = pool.wanted.load(r), pool_queued = pool.queued.load(r);
    out.queue_urgent = pool_wanted;
    out.queue_background = g_hud_q_background.load(r) + (pool_queued > pool_wanted ? pool_queued - pool_wanted : 0);
    out.done_cached = g_hud_done_cached.load(r);
    out.done_compiled = g_hud_done_compiled.load(r);
    uint64_t hits = 0, stores = 0;
    get_shader_disk_cache_stats(hits, stores);
    out.translated = stores;
    out.waits = pool.waits.load(r) + g_cs_dispatch_compiles.load(r);
    out.wait_ns = pool.wait_ns.load(r) + g_cs_dispatch_compile_ns.load(r);
    out.skips = g_gfx_skipped_draws.load(r);
    if (mvk::late::on()) {  // a game that calls Vulkan itself
        const mvk::late::Stats s = mvk::late::stats();
        out.building_gfx += static_cast<int32_t>(s.running);
        out.queue_urgent += s.wanted;
        out.queue_background += s.queued - std::min(s.queued, s.wanted);
        out.waits += s.waits;
        out.wait_ns += s.wait_ns;
        out.skips += s.draws_left_out;
    }
    // The name slot the writer flipped to last; a copy torn by a writer in the same instant is retried once.
    for (int attempt = 0; attempt < 2; ++attempt) {
        const uint64_t gen = g_hud_last_gen.load(std::memory_order_acquire);
        const uint32_t slot = g_hud_last_slot.load(std::memory_order_acquire) & 1;
        std::memcpy(out.last_name, g_hud_last_name[slot], sizeof(out.last_name));
        out.last_name[sizeof(out.last_name) - 1] = 0;
        out.last_ms_x10 = g_hud_last_ms_x10.load(r);
        if (g_hud_last_gen.load(std::memory_order_acquire) == gen) break;
    }
}

namespace bcn {
void set_force(bool on);  // metal_runtime_bcn.inl
}

void set_debug_options(const MetalDebugOptions& opts) {
    bcn::set_force(opts.bc_decode_force);
    {
        std::lock_guard lock(g_dump_mtx);
        g_debug_opts = opts;
        g_bc_forensic = opts.gpu_breadcrumbs;
        g_perf_diag = opts.perf_diagnostics;
        g_dump_dir_ready = false;
        g_dump_dir_failed = false;
    }
    fg_eco::g_on.store(opts.mtlfx_fg_eco, std::memory_order_relaxed);
    heapmem::g_on.store(opts.heap_placement, std::memory_order_relaxed);
    heapmem::g_alias.store(opts.heap_placement && opts.heap_aliasing, std::memory_order_relaxed);
    heapmem::g_small_chunks.store(opts.heap_placement && opts.heap_small_blocks, std::memory_order_relaxed);
    texmem::g_on.store(opts.texture_pool, std::memory_order_relaxed);
    g_linear_alias.store(opts.linear_alias, std::memory_order_relaxed);
    g_force_shader_quirks.store(opts.force_shader_quirks, std::memory_order_relaxed);
    set_translator_ab(opts.translator_ab);
    MLR_LOGI(kTag, "Translator A/B (machlator_translator_ab): D3D-semantic varyings %s, [[sample_mask]] input %s, "
             "clearUavInt %s, unguarded address offsets %s, dynamic root loads %s, texture-buffer entries %s%s",
             (opts.translator_ab & kTranslatorAbLegacyVaryings) ? "LEGACY (per-stage fallback Locations)"
                                                                : "fixed Locations 20..29",
             (opts.translator_ab & kTranslatorAbLegacySampleMaskIn) ? "LEGACY (reads 0)" : "BuiltIn SampleMask",
             (opts.translator_ab & kTranslatorAbNoClearUav) ? "LEGACY (not synthesized)" : "synthesized",
             (opts.translator_ab & kTranslatorAbLegacyAddr64)
                 ? "LEGACY (OpUConvert + 64-bit multiply)"
                 : "32-bit, widened by join where the u64 split self-test fails",
             (opts.translator_ab & kTranslatorAbLegacyRootLoad) ? "LEGACY (one pointer per word)"
                                                                 : "chained off the first word (vectorizable)",
             (opts.translator_ab & kTranslatorAbLegacyTexBufEntry) ? "LEGACY (three guarded loads)"
                                                                    : "one unguarded 16-byte load",
             (opts.translator_ab & kTranslatorAbCacheBits) ? " -- shader cache variant _a<mask>, shaders are translated anew"
                                                           : "");
    sync_test::g_sites.store(opts.sync_test_sites, std::memory_order_relaxed);
    sync_test::g_serial.store(opts.sync_test_serial, std::memory_order_relaxed);
    g_args_delay_frames.store(opts.args_ring_delay, std::memory_order_relaxed);
    if (g_draw_bounds_check.exchange(opts.draw_bounds_check, std::memory_order_relaxed) != opts.draw_bounds_check) {
        MLR_LOGW(kTag, "Draw bounds check: %s", opts.draw_bounds_check ? "ON (every draw's vertex, index and indirect "
                 "reads are checked against the buffer sizes; \"DRAW BOUNDS\" lines)" : "off");
    }
    g_slot_quarantine_frames.store(opts.slot_quarantine, std::memory_order_relaxed);
    if (g_uncached_buffers.exchange(opts.uncached_buffers, std::memory_order_relaxed) != opts.uncached_buffers) {
        MLR_LOGW(kTag, "Debug (launcher): Shared / Managed buffers in %s memory from now on",
                 opts.uncached_buffers ? "UNCACHED (write-combined)" : "cached, IO-coherent");
    }
    if (opts.slot_quarantine) {
        MLR_LOGW(kTag, "Texture slot quarantine: a freed bindless slot is reused only %u presents later (diagnostic)",
                 opts.slot_quarantine);
    }
    g_depth_clamp_allowed.store(opts.depth_clamp, std::memory_order_relaxed);
    {
        // Logged at start and whenever the value changes (set_debug_options may be called again).
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_recording_lock ? 1 : 0;
        g_legacy_recording_lock.store(opts.legacy_recording_lock, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Recording lock mode: %s (legacy_recording_lock=%d)",
                     mode ? "LEGACY - blit copies, uploads, mipmaps, command buffer and texture creation, buffer "
                            "zeroing, replaceRegion, every commit (with the reaping) and the present's semaphore retire "
                            "take the lock exclusively, as in 0.1.222"
                          : "shared commits - blits, uploads, mipmaps and commits without a present record in recording "
                            "mode; command buffer / texture creation, buffer zeroing and the reaping take no recording "
                            "lock (own locks: g_submit_mtx, g_init_mtx, g_cmd_book_mtx); exclusive: presenting / "
                            "swapchain commits, presentDrawable:, the swapchain, the frame probe",
                     mode);
        }
    }
    {
        // docs/runtime-audit.md R1 step 5: the implementation of the shared mode (fixed at the lock's first use).
        g_vk_cmd_mtx.set_legacy_rwlock(opts.legacy_rwlock);
        static std::atomic<int> s_logged{-1};
        const int mode = g_vk_cmd_mtx.legacy_rwlock() ? 1 : 0;
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Recording lock implementation: %s (legacy_rwlock=%d)",
                     mode ? "LEGACY - writer-preferring pthread rwlock, every shared acquisition an atomic on one "
                            "cache line shared by all recording threads, as up to 0.1.225"
                          : "per-thread readers - each thread counts its shared holds in its own cache line; an "
                            "exclusive locker raises the writer word and waits for the counts to drain",
                     mode);
        }
    }
    {
        // docs/runtime-audit.md R3-R6, R10: logged at start and whenever the value changes.
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_record_paths ? 1 : 0;
        g_legacy_record_paths.store(opts.legacy_record_paths, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Record paths mode: %s (legacy_record_paths=%d)",
                     mode ? "LEGACY - args ring allocations under g_bindless_mtx each, every dynamic state call per "
                            "draw, PSO / viewport / scissor and dispatch prologue under their own recording locks, "
                            "command pools freed, every fence polled, semaphores created per use, the global trace / "
                            "keep / compute variant maps, as in 0.1.224"
                          : "new - args ring blocks per command buffer, dynamic state diffed per field, PSO / viewport "
                            "/ scissor flushed under the draw's lock, one lock per dispatch, command pools reset and "
                            "reused, fences behind the completion thread not polled, semaphores recycled, per-command "
                            "buffer trace / keeps and per-pipeline compute variant slots",
                     mode);
        }
    }
    {
        // docs/runtime-audit.md M2: logged at start and whenever the value changes.
        static std::atomic<int> s_logged{-1};
        const int mode = opts.legacy_private_mapped ? 1 : 0;
        g_legacy_private_mapped.store(opts.legacy_private_mapped, std::memory_order_relaxed);
        if (s_logged.exchange(mode, std::memory_order_relaxed) != mode) {
            MLR_LOGI(kTag, "Private MTLBuffers: %s (legacy_private_mapped=%d)",
                     mode ? "LEGACY - host-visible mapped memory, memset zeroing below 1 MiB, -contents returns the "
                            "mapping, as up to 0.1.226"
                          : "device-local without a host mapping, zeroed on the GPU, -contents returns nil (Metal); "
                            "runtime CPU readers map on demand",
                     mode);
        }
    }
    if (!opts.depth_clamp) {
        MLR_LOGW(kTag, "DEPTH CLAMP TEST (machlator_no_depth_clamp): setDepthClipMode:Clamp is ignored, geometry "
                 "outside the depth range is clipped as on Qualcomm's driver -- diagnostic, remove the file afterwards");
    }
    if (opts.sync_test_sites != 0 || opts.sync_test_serial) {
        MLR_LOGW(kTag, "SYNC TEST (machlator_sync_test): %s%s%s%s -- diagnostic for the idle black silhouettes; "
                 "remove the file afterwards",
                 opts.sync_test_sites != 0 ? "extra barrier at: " : "",
                 sync_test::sites_text(opts.sync_test_sites).c_str(),
                 opts.sync_test_sites != 0 && opts.sync_test_serial ? "; " : "",
                 opts.sync_test_serial ? "recording into command buffers serialized by one lock" : "");
    }
    MLR_LOGI(kTag,
             "Metal debug options: dump_dir='%s' dump_all_fallback_air=%d swap_fullscreen_debug_vs=%d "
             "perf_diagnostics=%d",
             opts.dump_dir.c_str(), opts.dump_all_fallback_air ? 1 : 0, opts.swap_fullscreen_debug_vs ? 1 : 0,
             opts.perf_diagnostics ? 1 : 0);
    g_gbuffer_null_fs = opts.gbuffer_null_fs;
    if (g_gbuffer_null_fs) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_null_fs): G-buffer pipelines (depth + >= 3 colors, the first "
                 "A2R10G10B10_UNORM) use a constant fragment shader that only sums its varyings; textures, discard and depth "
                 "export are gone, the picture is wrong. Compare \"GPU rt\" us/draw of the G-buffer with a run without "
                 "the marker. Remove the file afterwards.");
    }
    g_gbuffer_null_vs = opts.gbuffer_null_vs;
    if (g_gbuffer_null_vs) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_null_vs): the same G-buffer pipelines use a vertex shader that "
                 "puts every vertex outside the clip volume (no attribute reads, nothing rasterized) and a fragment "
                 "shader without inputs: the G-buffer draws keep only their fixed cost, the world is not drawn. "
                 "Compare \"GPU rt\" us/draw with the other runs. Remove the file afterwards.");
    }
    g_gbuffer_raster_discard = opts.gbuffer_raster_discard && !g_gbuffer_null_fs && !g_gbuffer_null_vs;
    if (g_gbuffer_raster_discard) {
        MLR_LOGW(kTag, "EXPERIMENT (machlator_gbuffer_raster_discard): the same G-buffer pipelines keep the game's "
                 "shaders but rasterize nothing (rasterizerDiscardEnable): the G-buffer draws keep the vertex work and "
                 "the fixed draw cost, the world is not drawn. Compare \"GPU rt\" us/draw with the other runs. Remove "
                 "the file afterwards.");
    }
    g_clear_new_cubes = opts.clear_new_cubes;
    g_clear_new_textures = opts.clear_new_textures;
    if (g_clear_new_textures) {
        MLR_LOGW(kTag, "DEBUG \"Zero new textures\": every new colour texture (not block-compressed) is cleared to zero "
                 "when created (\"Cleared new textures\" counts in the perf log)");
    }
    if (g_clear_new_cubes) {
        MLR_LOGW(kTag, "A/B (machlator_clear_new_cubes): new colour cube textures are cleared to zero when created");
    }
}

void add_diag_watch(DiagWatch w) { diag_watch::add(std::move(w)); }

void set_diag_schedule(const DiagSchedule& s) { diag_watch::schedule(s); }

void request_diag_window(const char* why) { diag_watch::request(why); }

void set_fps_limit(uint32_t fps) {
    if (fps != 0 && fps < 5) fps = 5;
    if (fps > 240) fps = 240;
    g_fps_limit.store(fps, std::memory_order_relaxed);  // logged where it is applied (pace_next_drawable)
}

void set_thermal_guard(bool on) {
    thermal_guard::g_on.store(on, std::memory_order_relaxed);
    MLR_LOGI(kTag, "Thermal guard: %s (30 fps while the 10 s thermal headroom forecast is >= %.2f, released at <= %.2f)",
             on ? "on" : "off", thermal_guard::kEngage, thermal_guard::kRelease);
}

void set_rt_gpu_family(bool on) {
    g_rt_gpu_family.store(on, std::memory_order_relaxed);
    MLR_LOGW(kTag, "Ray tracing GPU family: %s (supportsFamily: Apple8 / Apple9 answer yes while ray query is enabled; "
             "the game may take its ray tracing path and compile shaders for Apple9)", on ? "on" : "off");
}

void set_hdr_output(bool allowed, float sdr_white_nits, float max_nits) {
    if (!(sdr_white_nits > 1.0f)) sdr_white_nits = 203.0f;
    if (!(max_nits > sdr_white_nits)) max_nits = sdr_white_nits;
    g_hdr_sdr_white_nits.store(sdr_white_nits, std::memory_order_relaxed);
    g_hdr_max_nits.store(max_nits, std::memory_order_relaxed);
    g_hdr_allowed.store(allowed, std::memory_order_release);
    g_hdr_reeval.store(true, std::memory_order_release);  // a change while the game runs: the layer is looked at again
    MLR_LOGI(kTag, "HDR output: %s (a layer with wantsExtendedDynamicRangeContent + RGBA16Float gets an HDR10 "
             "swapchain; scRGB 1.0 = %.0f nits, clipped at %.0f nits)", allowed ? "allowed" : "not allowed",
             static_cast<double>(sdr_white_nits), static_cast<double>(max_nits));
}

bool hdr_output_on() { return g_vk && g_vk->hdr_output_active(); }

bool render_pipelines_no_wait() { return gfx_no_wait(); }
void set_render_pipelines_no_wait(bool on) {
    const bool was = g_gfx_no_wait.exchange(on, std::memory_order_relaxed);
    if (was != on || on) {
        MLR_LOGI(kTag, "Render pipelines: %s", on ? "built in the background; a draw of a scene pass is left out until its "
                 "pipeline is ready, the others are put off to the end of their pass" : "every draw waits for its pipeline");
    }
}

void set_low_latency(bool on) {
    if (on) {
        // Switched on while the game runs: the learned delay starts from zero again (frame_start_delay treats a
        // missing previous call as the first frame).
        std::lock_guard lk(low_latency::g_mtx);
        low_latency::g_last_ns = 0;
    }
    const bool prev = low_latency::g_on.exchange(on, std::memory_order_relaxed);
    if (prev != on) MLR_LOGI(kTag, "Low latency (no frame generation): %s", on ? "on" : "off");
}

void set_external_frame_gen_query(ExternalFrameGenQuery query) {
    external_fg::g_query.store(query, std::memory_order_release);
}

void set_game_fg(uint32_t engine) {
    if (engine >= game_fg::kEngines) engine = game_fg::kEngineAuto;
    const uint32_t pe = game_fg::g_engine.exchange(engine, std::memory_order_relaxed);
    if (pe == engine) return;
    static const char* const kNames[game_fg::kEngines] = {"MetalFX (motion vectors, else camera)", "camera reprojection",
                                                          "motion vectors", "LSFG on the frame without the interface",
                                                          "FSR 3.1 (AMD: the game's vectors and optical flow)"};
    MLR_LOGI(kTag, "Game frame generation: generator %s -> %s (interpolation)", kNames[pe], kNames[engine]);
}


PipelineWarmupResult build_before_start(const std::vector<std::string>& shader_files, StartupBuild how, bool game_follows) {
    if (game_follows) {  // the switches are set before there is a log
        static constexpr const char* kHow[]{"only what it would stand still for", "that and the effects",
                                            "that and the effects, the rest while the game runs", "all"};
        MLR_LOGI(kTag, "Render pipelines: %s | built before the start: %s", gfx_no_wait()
                 ? "built in the background while the game runs" : "the game waits for each (background compiling is switched off)",
                 kHow[static_cast<size_t>(how)]);
    }
    if (g_vk && g_vk->game_vulkan()) return vk_direct::build_before_start(how, game_follows);
    if (!shader_files.empty()) particles::open();
    return warm_up_pipelines_impl(shader_files, how, game_follows);
}
bool skip_startup_compiling() {
    int stage = 0;
    uint32_t done = 0, total = 0;
    get_startup_progress(stage, done, total);
    const bool shaders = stage == static_cast<int>(StartupStage::WarmupShaders);
    if (!shaders && stage != static_cast<int>(StartupStage::WarmupPipelines)) return false;
    if (g_skip_compiling.exchange(true)) return false;
    MLR_LOGI(kTag, "Compiling before the start skipped by the player at %u of %u %s: what is in work is finished first", done, total,
             shaders ? "shaders" : "pipelines");
    return true;
}

uint32_t pipelines_holding_frame() {
    return g_pso_pool.stats.waiting.load(std::memory_order_relaxed) +
           static_cast<uint32_t>(std::max(0, g_cs_game_waits.load(std::memory_order_relaxed)));
}

void start_shader_pretranslation(std::vector<std::string> files) {
    if (files.empty()) return;
    // A network game (runtime/vfs): pre-translation would fetch every shader cache file whole and keep it in the
    // phone's cache for the run; the shaders are translated as the game asks for them instead.
    if (vfs::active()) {
        MLR_LOGI(kTag, "Shader pre-translation: off for a game run from a PC (%zu file(s)); shaders are translated "
                 "when the game uses them", files.size());
        return;
    }
    std::thread([files = std::move(files)] {
        pthread_setname_np(pthread_self(), "mlr-pretrans");
        // Lowest priority, on the slowest cores: the game's own threads and the pipeline compiles always go first.
        darwin::apply_compile_thread_policy(CompileCores::kSlow, "mlr-pretrans", 19);
        uint64_t hits0 = 0, stores0 = 0;
        get_shader_disk_cache_stats(hits0, stores0);
        MLR_LOGI(kTag, "Shader pre-translation: started on %zu file(s) in the background", files.size());
        const PretranslateStats st = pretranslate_metallib_files(files, nullptr);
        if (st.files_done == 0 && st.files_skipped > 0) {
            MLR_LOGI(kTag, "Shader pre-translation: nothing to do (%u file(s) done in an earlier run for this cache "
                     "variant)", st.files_skipped);
            return;
        }
        MLR_LOGI(kTag, "Shader pre-translation done in %.1f s: %u file(s) (+%u done before), %llu metallibs, %llu "
                 "functions: %llu already cached, %llu translated now (%.1f MiB SPIR-V), %llu as stubs (fallback), %llu "
                 "failed, %llu ray tracing parts left to their kernels",
                 st.seconds, st.files_done, st.files_skipped, static_cast<unsigned long long>(st.libs),
                 static_cast<unsigned long long>(st.functions), static_cast<unsigned long long>(st.cached),
                 static_cast<unsigned long long>(st.translated), st.spirv_bytes / 1048576.0,
                 static_cast<unsigned long long>(st.fallbacks), static_cast<unsigned long long>(st.failed),
                 static_cast<unsigned long long>(st.other_stages));
    }).detach();
}

namespace {
std::atomic<int> g_startup_stage{0};
std::atomic<uint32_t> g_startup_done{0};
std::atomic<uint32_t> g_startup_total{0};
}  // namespace

void set_startup_stage(StartupStage stage, uint32_t done, uint32_t total) {
    g_startup_total.store(total, std::memory_order_relaxed);
    g_startup_done.store(done, std::memory_order_relaxed);
    g_startup_stage.store(static_cast<int>(stage), std::memory_order_relaxed);
}

void get_startup_progress(int& stage, uint32_t& done, uint32_t& total) {
    stage = g_startup_stage.load(std::memory_order_relaxed);
    done = g_startup_done.load(std::memory_order_relaxed);
    total = g_startup_total.load(std::memory_order_relaxed);
}

// MTLPixelFormat -> VkFormat table: metal_runtime_pixel_formats.inl
#include "metal_runtime_pixel_formats.inl"
// BC textures decoded on the GPU where the driver has no BC: metal_runtime_bcn.inl
#include "metal_runtime_bcn.inl"
// MetalFX temporal / spatial scaler: metal_runtime_mtlfx.inl
#include "metal_runtime_mtlfx.inl"

// Metal acceleration structures on VK_KHR_acceleration_structure: metal_runtime_raytracing.inl
#include "metal_runtime_raytracing.inl"

// MTLArgumentEncoder (argument buffers filled by the CPU): metal_runtime_arg_encoder.inl
#include "metal_runtime_arg_encoder.inl"

// Asynchronous compiles, argument descriptors, counters, CALayer properties: metal_runtime_device_extra.inl
#include "metal_runtime_device_extra.inl"

// MetalFX classes, storage self-test, pipeline cache per driver: metal_runtime_setup_support.inl
#include "metal_runtime_setup_support.inl"

// register_metal_framework: metal_runtime_setup_register.inl
#include "metal_runtime_setup_register.inl"

}  // namespace machlator::gfx::metal
