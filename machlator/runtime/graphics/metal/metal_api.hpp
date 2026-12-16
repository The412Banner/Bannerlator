#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "../../loader/symbol_resolver.hpp"
#include "../vulkan/vk_context.hpp"

namespace machlator::gfx::metal {

// Initializes the Metal->Vulkan translation layer against an initialized VkContext
// and registers MTLCreateSystemDefaultDevice, MTLCopyAllDevices, and all MTL*/CAMetalLayer
// Objective-C classes and selectors into objc_runtime and SymbolResolver.
void register_metal_framework(loader::SymbolResolver& resolver, vk::VkContext* vk_ctx);

// For a game that calls Vulkan itself (graphics/mvk/mvk_direct.hpp): the window's side of Vulkan by function name
// (surface, swapchain, acquire, present), null for any other name; and what -[MTLDevice name] says.
PFN_vkVoidFunction vk_direct_function(std::string_view name);
// Such a game had the driver make `n` pipelines into the runtime's VkPipelineCache, in `ns`: the cache file is written again
// when enough of them are new.
void note_direct_pipelines(uint32_t n, int64_t ns);
// The same for one of them, by its name in mvk/pipeline_book.hpp: a later start need not build it for this driver. True: the
// VkPipelineCache was to have it before.
bool note_direct_pipeline(const std::string& name);
bool direct_pipeline_noted(const std::string& name);  // only asks
std::string mtl_device_name();

struct MetalPerfStats {
    uint64_t total_frames = 0;
    uint64_t total_draws = 0;
    uint32_t fps_x10 = 0;
    uint32_t draws_per_sec = 0;
    int64_t last_present_ns = 0;       // steady_clock time of the last present (0 = none yet)
    bool surface_lost = false;         // app in the background: no presents expected
    bool surface_back = false;         // ... and back, the new surface waits for the game's next drawable request
    bool compiling_pipeline = false;   // some thread is inside vkCreate*Pipelines right now
    uint64_t gpu_busy_ns = 0;          // cumulative GPU execution time of our command buffers (timestamps)
    // Cumulative time the GPU had our work, from the CPU side (max(submit, previous completion) -> completion of each
    // command buffer). Always collected, unlike the timestamps (performance diagnostics only): the HUD's GPU load
    // when kgsl sysfs is closed to apps.
    uint64_t gpu_queue_busy_ns = 0;
    uint64_t generated_frames = 0;     // frames made by frame generation and presented in addition to total_frames
    uint32_t gpu_fault_stubs = 0;      // shaders running as stubs after GPU faults (gpu_faults.txt): picture incomplete
};

void get_perf_stats(MetalPerfStats& out);

// Full-HUD "Pipelines" row: totals since start (the launcher makes the 5 s rates). Atomics only, cheap to read.
struct PipelineHudStats {
    int32_t building_gfx = 0;      // threads inside a graphics pipeline / library compile now
    int32_t building_cs = 0;       // threads inside a compute pipeline compile now
    uint32_t queue_urgent = 0;     // render pipelines a draw has asked for already
    uint32_t queue_background = 0; // built ahead of use (compute ahead of first dispatch, full compiles, other render pipelines)
    uint64_t done_cached = 0;      // pipelines the driver had in its cache
    uint64_t done_compiled = 0;    // pipelines compiled from scratch
    uint64_t translated = 0;       // AIR -> SPIR-V translations done this run (new to the shader cache)
    uint64_t waits = 0;            // times a game thread waited for a pipeline (compiled at a dispatch, waited for the pool)
    uint64_t wait_ns = 0;          // their waiting time
    uint64_t skips = 0;            // draws left out while their pipeline was built in the background
    int64_t last_ms_x10 = 0;       // compile time of the last pipeline compiled from scratch, 0.1 ms
    char last_name[96] = {};       // its shader name ("gfx <fragment fn>" / "cs <kernel>")
};
void get_pipeline_hud_stats(PipelineHudStats& out);

// Android surface lifecycle (JNI). surface_lost(): the SurfaceView went away (app in the background); called from
// surfaceDestroyed, it releases the swapchain before it returns (GPU idle first). Until surface_available() hands over
// the new window (acquired by the caller, ownership passes to the Metal layer; it is swapped in on the render thread),
// nextDrawable waits up to 1 s for it and returns nil, as Metal does when no drawable comes.
void surface_lost();
void surface_available(ANativeWindow* window);
// The same window now has buffers of another size (the launcher switched between "render size, the phone scales" and
// "output size, the runtime upscales"): the swapchain is rebuilt at that size at the next drawable, and frames are
// composited into it whenever it differs from the game's own size.
void surface_resized(uint32_t width, uint32_t height);
// In-game setting (0.1.271): presents stop waiting for the display's refresh (swapchain MAILBOX instead of FIFO). FIFO
// caps the game's FSR 3 frame generation at half the refresh rate. Any thread, before or while the game runs; the
// swapchain is rebuilt at the next drawable.
void set_present_unlocked(bool on);
bool present_unlocked_requested();  // the last set_present_unlocked value (the runner seeds VkContext with it)
// In-game setting (2026-12-10): the present-time spatial upscaler for a game without a MetalFX upscaler. 0 = bilinear
// (blit), 1 = AMD FSR 1 (EASU + RCAS), 2 = Qualcomm SGSR 1. It runs when the game's frame is smaller than the swapchain
// (the launcher gives the surface the screen's own size while one is chosen). `sharpness` 0..1. Any thread, any time;
// read at every present.
void set_present_upscaler(uint32_t mode, float sharpness);
// What the last present really did: the game's frame, the size it has on the screen and what enlarged it (0 bilinear or
// nothing, 1 FSR 1, 2 SGSR 1). All 0 before the first one. `scene_*`: the size the game draws its 3D scene at, where that can
// be told (a game that calls Vulkan itself), else 0.
struct PictureState {
    uint32_t upscaler = 0;
    uint32_t frame_w = 0, frame_h = 0;
    uint32_t screen_w = 0, screen_h = 0;
    uint32_t scene_w = 0, scene_h = 0;
};
PictureState picture_state();

// Called after every present of the game with the number of frames presented so far, on the presenting thread and with
// no lock held. For what an engine module checks once a frame (at most four; more are refused).
void add_present_observer(void (*fn)(uint64_t frame));

// Shader bring-up diagnostics. Must be set before register_metal_framework().
struct MetalDebugOptions {
    // Directory for shader dumps (empty = no dumps). Vertex/fragment functions used in a
    // swapchain render pass are always dumped here as <seq>_<name>_<stage>_<hash>.{spv,air.bc}.
    std::string dump_dir;
    // Additionally dump AIR bitcode of every function whose AIR->SPIR-V lowering fell back to a stub.
    bool dump_all_fallback_air = false;
    // In swapchain passes, draws whose fragment shader is a fallback stub use a fullscreen-triangle
    // vertex stub instead of the real vertex shader. Expected result: magenta screen when the
    // swapchain/present path works (isolates "present broken" vs "vertex shader broken").
    bool swap_fullscreen_debug_vs = false;
    // Persistent VkPipelineCache file (empty = in-memory only). Loaded at register_metal_framework().
    std::string pipeline_cache_path;
    // Forensic GPU breadcrumbs: after every dispatch / render pass the GPU writes a sequence number (fill behind an
    // execution barrier), so a DEVICE_LOST report names the faulting unit; per-unit timestamps in every frame.
    // Costs GPU time (serializes the GPU at every unit). Off: timestamps only, sampled every 8th frame.
    bool gpu_breadcrumbs = false;
    // BC textures decoded on the GPU even though the driver samples BC: the path a driver without
    // textureCompressionBC (Mali) always takes. No launcher switch since 0.1.282 (developer use only); read when the
    // first texture is created.
    bool bc_decode_force = false;
    // Performance diagnostics (launcher switch): sampled GPU timestamps ("GPU profile" / "GPU top" log lines),
    // driver shader statistics and ir3 dumps of hot pipelines. Off removes their GPU and CPU cost.
    bool perf_diagnostics = false;  // launcher Debug tab (2026-12-08: off unless asked)

    // PSO library (empty = off): every pipeline state the game creates is recorded here, version independent,
    // so build_before_start() can rebuild them into the VkPipelineCache before the game starts.
    std::string pso_library_dir;
    // Measurement only (marker file machlator_gbuffer_null_fs): G-buffer pipelines (depth + >= 3 colors, the first
    // A2R10G10B10_UNORM)
    // get a constant fragment shader with the same varyings, to measure what the game's fragment shaders cost there.
    // The picture is wrong while it is on.
    bool gbuffer_null_fs = false;
    // Measurement only (marker file machlator_gbuffer_null_vs): the same pipelines get a vertex shader that puts every
    // vertex outside the clip volume and a fragment shader without inputs, so only the fixed cost of each draw is
    // left. Nothing of the G-buffer is drawn while it is on.
    bool gbuffer_null_vs = false;
    // Measurement only (marker file machlator_gbuffer_raster_discard): the same pipelines keep the game's shaders with
    // rasterizerDiscardEnable, so the vertex work and the fixed draw cost are left. Nothing of the G-buffer is drawn.
    bool gbuffer_raster_discard = false;
    // A/B (marker file machlator_clear_new_cubes, 0.1.69): new colour cube textures are cleared to zero when created.
    // Did not change LoP's reflection noise (run 235749); kept as an A/B switch.
    bool clear_new_cubes = false;
    // Launcher Debug "Zero new textures" (0.1.60, Lies of P wall artifacts): every new colour texture that is not
    // block-compressed is cleared to zero when created (cubes included). Tells uninitialized texture contents apart.
    bool clear_new_textures = false;
    // Experiment (marker file machlator_rbuf_views, 0.1.58): read-only buffer loads of render shaders through texel views
    // (metal_shaders.hpp rbuf_views). A shader cache variant of its own: the first run with it translates again.
    bool rbuf_views = false;
    // The game's MetalFX frame generation (docs/metalfx_frame_interpolation.md). Up to 0.1.197 the words of the marker
    // file machlator_metalfx_framegen changed these values; since 0.1.198 nothing does (the runner leaves the
    // defaults), the other paths stay for a later setting. (mtlfx_fg_timed, the extrapolation mode's real frames at the
    // game's clock, went with that mode in 0.1.235.)
    // Battery saver ("eco"): while the game's frame generation runs, game frames are limited to a whole number of
    // display refreshes per shown frame (on 120 Hz: 30 / 20 / 15 game fps = 60 / 40 / 30 shown), picked from the
    // measured GPU load so it stays below ~75%, and moved down / up as the phone heats up and cools down. Less GPU work
    // for about the picture rate the game had without frame generation.
    bool mtlfx_fg_eco = false;
    // Experimental (marker file machlator_heap_placement, docs/optimization-audit-4.md P6): resources the game makes
    // from an automatic MTLHeap are placed in memory blocks the heap owns; with the word "alias" in the file,
    // makeAliasable also lets later resources of the heap reuse their memory (as on a Mac). 0.1.177 / 0.1.178 had both
    // on by default and showed garbage on world textures in a run (log 212245). Off: every heap resource gets its own
    // allocation and makeAliasable does nothing, as up to 0.1.176.
    bool heap_placement = false;
    bool heap_aliasing = false;
    bool heap_small_blocks = false;  // 16 MiB heap blocks instead of 32 (the low-memory default, docs/memory-8gb.md)
    // Texture memory pool (docs/optimization-audit-5.md P10): textures up to 4 MiB the game streams in (no
    // RenderTarget / ShaderWrite usage, not from an MTLHeap) share 32 MiB memory blocks instead of one
    // vkAllocateMemory each; a freed range is zeroed on the GPU before reuse. false = the marker file
    // machlator_no_texture_pool (one allocation per texture, as up to 0.1.188).
    bool texture_pool = true;
    // machlator_no_linear_alias (A/B, 0.2.14): a 2D texture over a buffer gets its own image (as up to 0.2.13), not a
    // linear image over the buffer's memory.
    bool linear_alias = true;
    // A game function whose SPIR-V is in the shader disk cache does not keep its VkShaderModule: the driver's module
    // is a second copy of the SPIR-V (~90 MiB over 2600 functions). Pipelines are compiled from a module made from
    // the cache entry for that compile (fn_module_for_compile). false = the marker file machlator_keep_shader_modules
    // (every function keeps its module).
    bool shader_modules_on_disk = true;
    // 0.1.270 (metal_runtime_pso_gpl.inl): a render PSO whose full pipeline is not in the pipeline cache (asked with
    // FAIL_ON_PIPELINE_COMPILE_REQUIRED) is linked from per-stage pipeline libraries (VK_EXT_graphics_pipeline_library:
    // each shader compiled once, the link takes milliseconds) and the full, optimised pipeline is compiled by a
    // low-priority background thread and replaces it when ready. The game's call still returns a finished PSO.
    // false = the marker file machlator_no_pipeline_library (every PSO compiled in full inside the call, as before).
    bool pipeline_library = true;
    // 0.1.270: newComputePipelineState queues background compiles of the threadgroup sizes the PSO library recorded
    // for the function (or the most common size of this run), so the first dispatch finds them ready instead of
    // compiling on the render thread. false = the marker file machlator_no_compute_precompile.
    bool compute_precompile = true;
    // 0.1.105: newFunctionWithName:constantValues: specialises the function with the MTLFunctionConstantValues
    // (lib_new_function_with_constants). false = the marker file machlator_no_function_constants (A/B: the values are
    // dropped and the plain function is returned, every function constant undefined, as up to 0.1.104).
    bool function_constants = true;
    // 0.1.93: MTLRenderPipelineDescriptor.alphaToCoverageEnabled becomes VkPipelineMultisampleStateCreateInfo::
    // alphaToCoverageEnable (BlendStates::alpha_to_coverage). false = the marker file machlator_no_alpha_to_coverage
    // (A/B: the flag is ignored again, as up to 0.1.92).
    bool alpha_to_coverage = true;
    // 2026-12-07 (perf): render pipelines of passes without color attachments get no fragment stage when the game's
    // fragment shader cannot change anything there (no discard, no depth / stencil / sample-mask output, no memory
    // writes or atomics: MlrMTLFunction::frag_no_effects), and no stub fragment stage when the game gave none. The
    // depth-only passes (shadow maps, depth prepass) then run no fragment waves at all. false = the marker file
    // machlator_keep_depth_fs (A/B: the fragment stages stay, as before).
    bool depth_only_no_fs = true;
    // 2026-12-07 (mip audit): +[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:width:height:mipmapped:] and
    // textureCubeDescriptor...:mipmapped: with YES give the full mip chain, floor(log2(max side)) + 1 levels, as Metal
    // does; until now they gave 4. false = the marker file machlator_mipmapped_4 (A/B: 4 levels, as before). Games that
    // call setMipmapLevelCount: afterwards (Unreal does) are not affected.
    bool full_mip_chain = true;
    // 2026-12-07, DIAGNOSTIC (marker machlator_vis_all_visible): every occlusion query slot is written "visible"
    // (Boolean 1, Counting 65536) instead of the GPU's count. Not a fix.
    bool vis_all_visible = false;
    // DIAGNOSTIC (marker file machlator_sync_test, idle black silhouettes, docs/optimization-audit-4.md P6): sites of
    // an extra full barrier, bits 1 = before every render pass, 2 = after every render pass, 4 = before every
    // dispatch, 8 = before every blit copy (word "barriers" = all four); 16 = at every render pass start only what the
    // pass's external dependency lacks. sync_test_serial: recording into command buffers serialized by one lock.
    // Off by default.
    uint32_t sync_test_sites = 0;
    bool sync_test_serial = false;
    // DIAGNOSTIC (marker file machlator_args_ring_delay, 2026-12-05, Adreno 830 DEVICE_LOST hunt): an args ring chunk is
    // reused only this many presents after its retire ticket was made (0 = as soon as the GPU finished with it).
    uint32_t args_ring_delay = 0;
    // DIAGNOSTIC (launcher Debug "Draw bounds check", EXP 0x40000000, Adreno 830 DEVICE_LOST hunt, from CyPort 0.1.297):
    // the CPU checks every draw's vertex / index / indirect reads against the bound buffers' sizes and logs
    // "DRAW BOUNDS" lines. Off by default; costs CPU time while on.
    bool draw_bounds_check = false;
    // DIAGNOSTIC (marker file machlator_slot_quarantine [N], 0.1.75, texture garbage in Lies of P / Stray): a bindless
    // texture slot the GPU is done with is given to a new texture only N presents later (0 = at once, as before).
    uint32_t slot_quarantine = 0;
    // DIAGNOSTIC (marker file machlator_no_depth_clamp, 0.1.195, black strands over trees on Turnip only):
    // setDepthClipMode:Clamp is ignored and geometry outside the depth range is clipped, as on Qualcomm's driver
    // (it has no dynamic depth clamp). Pipelines stay the same (the state is still dynamic, only its value is off).
    bool depth_clamp = true;
    // DIAGNOSTIC (marker file machlator_shader_quirks): translate shaders as for Qualcomm's driver on any driver.
    // Bits as in the shader cache suffix "_q<mask>": 1 = SIMD-group reductions without clustered subgroup operations,
    // 2 = u64 split by OpUConvert + shift instead of OpBitcast, 8 = broadcasts never read a lane that is not running.
    // 512 / 1024 = texture-buffer reads / writes as before 0.3.87 (metal_shaders.hpp set_texel_buffer_level).
    // Fog and lighting are wrong on Turnip and right on Qualcomm (2026-11-26); this tells whether Turnip's variant of
    // the translation is the cause. 0 = what the driver needs (Turnip: none of them).
    uint32_t force_shader_quirks = 0;
    // A/B (marker file machlator_translator_ab, 0.1.96): kTranslatorAb* bits of metal_shaders.hpp; a set bit translates
    // as before the fix ("legacy_varyings" = 1, "legacy_sample_mask" = 2). 0 = every fix on.
    uint32_t translator_ab = 0;
    // Workaround for Mesa issue 17166 (Adreno 830 + Turnip: a large direct indexed draw hangs the GPU, "RBBM: GPC
    // error"): the launcher's Debug switch (RunnerConfig::split_indexed_draws; the marker file is retired). 0 = decided at
    // register_metal_framework by the GPU and driver (indexed_draw_split.hpp, draw_split::decide), 1 = off, 2 = forced
    // on with a barrier between chunks, 3 = forced on without it. Threshold in indices, 0 = 6144.
    uint32_t split_indexed_draws = 0;
    uint32_t split_indexed_threshold = 0;
    // ARM Mali only: forensic runs (GPU breadcrumbs) record each draw's buffer arguments on the CPU (Mali has no
    // VK_AMD_buffer_marker, so no per-draw GPU breadcrumbs), and a DEVICE_LOST fault address found in game memory is
    // traced to the draws that were given it. false = marker file machlator_no_mali_draw_records.
    bool mali_draw_records = true;
    // A/B switch for the recording lock (docs/runtime-audit.md, R1 step 2.1, 2026-11-30): blit encoder copies, buffer ->
    // texture uploads and mipmap generation record in recording mode (shared lock + their command buffer) and no
    // longer stop every other recording thread. true = they take the lock exclusively again, exactly as up to 0.1.214
    // (for comparing frame times, or if rendering breaks). The "Recording lock" log line names the mode.
    bool legacy_recording_lock = false;
    // A/B switch for the per-draw / per-dispatch recording paths (docs/runtime-audit.md, phase 2 item 4: R3 R4 R5 R6
    // R10, 2026-11-30). false = the args ring hands each command buffer blocks it fills without a lock, only changed
    // dynamic raster state is sent, pipeline / viewport / scissor go out with the next draw under its lock, a dispatch
    // takes the recording lock once, command pools are reset and their command buffers reused, fences the completion
    // thread passed are not polled again, present semaphores are recycled, and the per-encoder global mutexes (trace,
    // cbsync, compute variants) are skipped on the common path. true = all of these as in 0.1.224. The "Record paths"
    // log line names the mode.
    bool legacy_record_paths = false;
    // A/B switch for the implementation of the recording lock's shared mode (docs/runtime-audit.md, R1 step 5,
    // 2026-12-01). false = a per-thread reader count (no cache line shared by the recording threads); true = the
    // writer-preferring pthread rwlock as up to 0.1.225. Takes effect only before the lock's first use (set it before
    // the game starts). The "Recording lock" log line names it.
    bool legacy_rwlock = false;
    // A/B switch for Private MTLBuffers (docs/runtime-audit.md M2, 2026-12-01). false = a Private buffer gets
    // device-local memory without a host mapping, is zeroed on the GPU and -contents returns nil, as on a Mac; the rare
    // CPU reader inside the runtime maps it on demand (VkContext::map_lazily). true = mapped host-visible memory, zeroed
    // by memset below 1 MiB, -contents returns the mapping, as up to 0.1.226. Applies to buffers created afterwards.
    bool legacy_private_mapped = false;
    // A/B (launcher Debug "Buffers in uncached memory", 0.3.72): Shared / Managed MTLBuffers with the default CPU cache
    // mode go to write-combined memory, as up to 0.1.127, not to cached memory the GPU reads through the CPU's caches
    // (IO-coherent). Unity and others keep all their meshes in such buffers: whether the snooping costs vertex fetch
    // speed shows in the "GPU top" lines (ms against verts of the depth-only passes). Buffers created afterwards.
    bool uncached_buffers = false;
};
void set_debug_options(const MetalDebugOptions& opts);

// What build_before_start() did (metal_runtime_particles.hpp): it builds the pipelines recorded in the PSO library that
// the persisted VkPipelineCache does not contain yet, then saves the cache (so the game's own vkCreate*Pipelines calls are
// cache hits, not render-thread stalls). Call it after register_metal_framework() and before the game creates its first
// pipeline. Blocks; progress is logged ("PSO warm-up: ...") every 1.5 s.
struct PipelineWarmupResult {
    uint32_t recorded = 0;  // pipeline states in the PSO library
    uint32_t pending = 0;   // states not yet in the current VkPipelineCache
    uint32_t built = 0;
    uint32_t failed = 0;
    uint32_t skipped = 0;   // a shader of the state is missing from the library
    double seconds = 0.0;
};

// Ahead-of-time shader translation (0.1.292): one background thread (mlr-pretrans, nice 19) translates every function
// of the given metallib container files (the game's shader caches, read only) into the SPIR-V disk cache, so a shader
// the game meets for the first time costs only the driver's compile. Returns at once; each file is walked once per
// cache variant (pretranslated.txt in the cache). Logs "Shader pre-translation: ..." when done.
void start_shader_pretranslation(std::vector<std::string> files);

// What the runtime is busy with before the game's first frame, for the launcher's on-screen note (the screen is
// black until then, which looks like a hang during a long PSO warm-up). done / total are 0 for stages without a count.
enum class StartupStage : int {
    None = 0,
    WarmupShaders = 1,    // PSO warm-up: translating / loading the recorded shaders
    WarmupPipelines = 2,  // PSO warm-up: the driver compiles the recorded pipelines
    LoadingGame = 3,      // mapping the game image and running its static initializers
    GameStarting = 4,     // the game's own start-up, until it presents a frame
};
void set_startup_stage(StartupStage stage, uint32_t done = 0, uint32_t total = 0);
void get_startup_progress(int& stage, uint32_t& done, uint32_t& total);

// Frame rate limit of the game (0 = off, otherwise 5..240 fps): nextDrawable waits so that frames start at least
// 1/fps apart. Any thread, before or while the game runs; takes effect at the next frame.
void set_fps_limit(uint32_t fps);

// Thermal guard (on unless turned off): while the system's thermal headroom forecast says the phone is about to
// throttle, game frames are held to 30 fps (frame pacing in nextDrawable, as set_fps_limit); released with margin.
void set_thermal_guard(bool on);

// Marker machlator_rt_family (off by default): MTLDevice supportsFamily: answers yes for Apple8 / Apple9 (1008 / 1009)
// while Vulkan ray query is enabled, so games that gate ray tracing on the GPU family offer it. Before the game starts.
void set_rt_gpu_family(bool on);

// HDR output (before the game starts). `allowed`: the panel and the Vulkan surface take HDR10 and the marker
// machlator_no_hdr is absent. A layer the game then sets to wantsExtendedDynamicRangeContent + RGBA16Float (scRGB) gets
// an HDR10 swapchain (A2B10G10R10, ST 2084 PQ, BT.2020); its frame is encoded with scRGB 1.0 = `sdr_white_nits` and
// clipped at `max_nits`. Not allowed: every layer stays SDR as before.
void set_hdr_output(bool allowed, float sdr_white_nits, float max_nits);
// The current swapchain is HDR10 (the launcher puts its window into the HDR color mode while it is: without that
// some phones compose the HDR10 layer tone-mapped into SDR, and turning HDR on in the game changes nothing visible).
bool hdr_output_on();

// Low latency without frame generation (launcher / in-game panel; off by default since 0.1.198, before that on unless
// the marker file machlator_no_low_latency existed): the game's next frame starts only as early as the GPU can begin
// it (the committing thread sleeps after each present by a delay learned from how long the frame's first GPU work
// queued), so its input is not a GPU frame old when the GPU draws it. Costs fps when the GPU is the limit (logs
// 204159 / 204758: ~6 fps). Any thread, before or while the game runs; takes effect at the next frame.
void set_low_latency(bool on);

// "Do not wait for shader compiles" (on; a switch on the launcher's Debug tab; metal_runtime_pso_compile_pool.inl).
// On: render pipelines are built by background threads, newRenderPipelineState returns before its pipeline is there when
// a frame is waiting for it, and a draw whose pipeline is not ready is left out if its pass draws the same scene again in
// the next frame: the object shows up a moment later and the frame does not stop for the compile (20 ms to seconds each).
// The other draws are put off to the end of their pass, which waits there for all the pipelines it lacks at once. Compute
// dispatches wait. Any thread, before or while the game runs.
void set_render_pipelines_no_wait(bool on);
bool render_pipelines_no_wait();  // also asked by mvk/mvk_direct.cpp, for a game that calls Vulkan itself

// The game's own frame generation (its "MetalFX" Frame Generation setting; docs/metalfx_frame_interpolation.md,
// section 9), launcher / in-game panel, any thread, before or while the game runs; takes effect at the next frame.
// engine: what makes the generated frame -
//   0 = auto: by the game's motion vectors when the frame has them (MetalFX upscaler on), else by the camera;
//   1 = camera reprojection (the camera matrices and depth; objects that move by themselves stay where they are);
//   2 = the game's motion vectors (taken from the MetalFX upscaler; camera reprojection when there are none);
//   3 = LSFG (the player's Lossless.dll) on the game's frame without the interface; frames it cannot make (no DLL,
//       engine not ready) are made by motion vectors or the camera;
//   4 = AMD FSR 3.1 frame generation (built in: metal_runtime_mtlfx_fsrfg.inl) on the game's frame without the
//       interface, from the game's motion vectors and depth plus optical flow; frames it cannot make (no vectors,
//       unsupported formats) are made by motion vectors or the camera.
// Every generator interpolates: the frame between the previous and the real frame, shown before it (half a game frame
// of latency, no guessing). The extrapolation mode (0.1.162-0.1.234) was removed in 0.1.235.
void set_game_fg(uint32_t engine);
// For a game's profile, before the game runs (off by default): the game gives its frame interpolator no motion vectors
// when it runs without the MetalFX upscaler, but renders them into an RG16Float target next to the scene depth; the
// interpolator then gets that texture.
void set_velocity_pass_capture(bool on);

// For a game's profile, before the game runs: `fn` is asked before every dispatchThreadgroups of the compute shader
// whose hash starts with these 6 bytes; false skips that dispatch. `args` is the GPU address bound at buffer index 2 (the
// top-level argument buffer of a Metal Shader Converter shader), `read` reads 8 bytes at a GPU address (false: not
// readable by the CPU). One shader.
using GpuReadFn = bool (*)(uint64_t addr, uint64_t* out);
using DispatchGuardFn = bool (*)(uint64_t args, GpuReadFn read);
void set_dispatch_guard(const uint8_t hash[6], DispatchGuardFn fn);

// Frame generation at present (for games without a frame generation of their own): which engine makes the frames
// while framegen::set_live's multiplier is 2 or 3. Launcher / in-game panel, any thread, before or while the game runs.
//   0 = LSFG (graphics/framegen/lsfg_host.hpp; needs the player's Lossless.dll at launch);
//   1 = AMD FSR 3.1 frame generation (built in). One frame per game frame (x3 counts as x2). It needs the game's
//       motion vectors and depth, which the runtime sees only while the game runs the MetalFX temporal upscaler;
//       without them, or when the game is faster than half the display rate, no frame is made (the status line says
//       why). The final frame is interpolated with its interface, which AMD's passes cannot tell from the scene.
void set_present_fg_engine(uint32_t engine);
uint32_t present_fg_engine();
// Two independent UI stabilization switches for FSR 3.1 frame generation at present (both off by default; toggled live
// from the in-game overlay for A/B testing):
//   * hudless: captures the tone-mapped scene before the first UI Load render pass and enables AMD's HUDLess composition;
//   * shader_guard: shader-side UI stabilization (optical-flow disocclusion/reset trust + per-pixel static HUD mask).
void set_present_fg_fsr_ui(bool hudless, bool shader_guard);
// The engine was 1 the last time it was set: the runner then asks for two more swapchain images at the start (an
// engine switched on later works with what the swapchain has and may leave frames out).
bool present_fg_fsr_chosen();
// One line for the in-game panel about engine 1; "!" first marks a failure.
std::string present_fg_fsr_status_text();
// What the player should be told about engine 1 (the launcher's notice): 0 nothing, 1 the game gives no motion vectors
// and LSFG makes the frames meanwhile, 2 no motion vectors and no frames (no LSFG), 3 vectors arrive but no frame is
// made (a fault: the log says why). 0 while another engine is chosen.
int present_fg_fsr_hint();
// LSFG makes the generated frames in FSR 3.1's place (no motion vectors from the game).
bool present_fg_lsfg_standing_in();
// One line for the in-game panel: which generator made the recent generated frames, "" when the game's frame
// generation has not run in this session.
std::string game_fg_status_text();


// What runs the game's MetalFX temporal upscaler (its "MetalFX" resolution scaling): 2 = AMD FSR 3.1
// (runtime/third_party/fsr3, shaders/fsr3_*.spv.inc), the default and what any other value means; 1 = Snapdragon Game
// Super Resolution 2 (shaders/sgsr2_*.comp); 3 = FSR 4: FSR 3.1 followed by the port's INT8 network (graphics/nn/nn_vk.hpp;
// FSR 3.1 alone when it cannot run). Launcher / in-game panel, any thread, before or while the game runs; the next encode
// switches and starts the new implementation's history afresh.
void set_mtlfx_upscaler(uint32_t impl);
struct MtlfxUpscaleState {
    uint32_t chosen = 0;     // set_mtlfx_upscaler
    bool active = false;     // a temporal encode within the last 2 s (the game uses the MetalFX upscaler)
    uint32_t impl = 0;       // what ran at the last temporal encode: as set_mtlfx_upscaler, 0 = the port's basic passes
                             // (TAAU + RCAS). FSR 3.1 that cannot run (no depth, vectors at output resolution) gives
                             // way to SGSR 2; without motion vectors only the basic passes are left
    uint32_t in_w = 0, in_h = 0, out_w = 0, out_h = 0;  // its frame -> output size
};
void get_mtlfx_upscale_state(MtlfxUpscaleState& out);
// Called on the encoding thread at every encode of a MetalFX temporal scaler, before our implementation runs:
// tex_w / tex_h = its color input texture (the largest frame the scaler takes), content_w / content_h = the frame drawn
// in it this time (inputContentWidth / Height), out_w / out_h = the output. The runner fills the game's FSR 3 frame
// generation sizes from it when the MetalFX upscaler runs instead of FSR 3's (0.1.247). nullptr = none.
using MtlfxTemporalHook = void (*)(uint32_t tex_w, uint32_t tex_h, uint32_t content_w, uint32_t content_h,
                                   uint32_t out_w, uint32_t out_h);
void set_mtlfx_temporal_hook(MtlfxTemporalHook hook);

// Frame generation that runs outside this layer and presents two drawables per game frame: the game's own FSR 3 frame
// generation (the runner reads whether its GPU layer is on). The frame rate limit counts game frames, so while this
// answers true it allows two drawables per game frame, as it does for the game's MetalFX frame interpolation (0.1.249;
// before, a 30 fps limit held FSR 3 frame generation at 30 shown frames, 15 of the game). Asked from nextDrawable at
// most every 100 ms, only while a limit is set. nullptr = none.
using ExternalFrameGenQuery = bool (*)();
void set_external_frame_gen_query(ExternalFrameGenQuery query);

// The app went to the background (Android onPause): pipelines compiled since the last save are written to the
// VkPipelineCache file on a worker thread, because the process may be killed while it is not visible.
void on_app_background();
// Android onTrimMemory(level) (docs/runtime-audit.md V1): the GPU allocator frees its empty blocks at once and the
// dedicated memory queued for freeing; logged with the level and what was given back.
void on_memory_trim(int level);
// Orderly exit requested by the launcher (Back twice / the game returned): saves the pipeline cache if it has new
// entries and flushes the log. Blocks until both are on disk (bounded by the cache write); the caller then ends
// the process.
void shutdown_flush();
// The game panel's Debug "Frame probe" button: probes the next frame with draws (metal_runtime_frame_probe.inl: PROBE,
// PROBETEX and PIXELS lines in the log, the sampled texels in <log_dir>/machlator_probe_f<frame>_<label>.txt). Works
// without the Debug tab's diagnostics. False when a probe is already pending.
bool request_frame_probe(const std::string& label, const std::string& log_dir);

// --- Scheduled shader-input diagnostics (a game profile sets them up in image_ready; off otherwise) -----------------
// Selected fields of one buffer a shader is given, read at its draws / dispatches during short windows of frames and
// logged as "DIAGWATCH" lines, compared with the same-named fields of the reference watch's first hit of the same frame
// (and, for a field named "Prev<X>", with <X> of the reference in the frame before). Draws are read on the CPU at the
// draw (the buffer's host mapping); dispatches by a GPU copy right after the dispatch (CPU mapping for setBytes data).
enum class DiagKind : uint8_t { F32 = 0, U32 = 1, I32 = 2, Mat4 = 3 };
struct DiagField {
    const char* name = "";  // short; equal names are compared across watches ("TWtoClip")
    uint32_t offset = 0;    // bytes into the element
    DiagKind kind = DiagKind::F32;
    uint8_t count = 1;      // values (1..8; Mat4: 16 floats, count ignored)
};
struct DiagWatch {
    std::string label;              // log name, e.g. "cull5"
    std::vector<std::string> tags;  // shader tags as the log prints them: "cs:3b6aff00c43e"
    char stage = 'c';               // 'v' vertex, 'f' fragment, 'c' compute: whose buffer / textures are read
    uint32_t buffer = 0;            // buffer index of that stage; ~0u: no buffer
    uint32_t stride = 0;            // bytes between elements (0: one element)
    uint32_t elements = 1;          // elements read (at most 4, and what the buffer holds)
    std::vector<DiagField> fields;
    bool reference = false;         // the watch others are compared with (one)
    bool textures = false;          // also list the bound textures (slot, image, size, levels, view levels)
    uint32_t per_frame = 2;         // hits logged per frame (at most 8)
};
struct DiagSchedule {
    uint32_t first_frame = 600;   // the first window opens at this present (0: only when request_diag_window asks)
    uint32_t again_after_s = 30;  // the second window this many seconds after the first (0: no second one)
    uint32_t frames = 3;          // frames per window (at most 8)
    std::string tex_dump_tag;     // a texture dump (TEXDUMP lines) of this shader at the start of every window
    bool tex_history = true;      // per-level write history of textures (TEXHIST lines next to TEXDUMP)
};
// At most 16 watches; only before the first frame (later calls are logged and ignored).
void add_diag_watch(DiagWatch w);
void set_diag_schedule(const DiagSchedule& s);
// Opens a window at the next present (when none is open; at most 4 windows in a run), e.g. once the profile sees the
// game in play: a fixed present number can fall into a menu or a loading screen (Palworld log 190020). Any thread.
void request_diag_window(const char* why);

// Maps Apple MTLPixelFormat enum to VkFormat (unmapped formats log once and return RGBA8Unorm).
VkFormat mtl_pixel_format_to_vk(uint64_t mtl_fmt);
// Metal enum name without the "MTLPixelFormat" prefix ("?" when unknown).
const char* mtl_pixel_format_name(uint64_t mtl_fmt);

// Diagnostics: "MTLBuffer(len=..) +0x.." when `p` points into the CPU mapping (contents) of a live MTLBuffer,
// "not in an MTLBuffer" otherwise.
std::string describe_host_pointer(const void* p);

// Crash forensics (called from the SIGSEGV handler): prints every vkCreate*Pipelines call in flight
// ("PIPELINE IN FLIGHT ...": stages, shader tags, pipeline state) through `emit`, and writes the SPIR-V
// and source AIR of the crashing thread's pipeline to <dump_dir>/crash_<stage>_<hash>.spv / .air.bc
// (dump_dir may be null).
// Uses no locks or allocation.
void report_pipelines_in_flight(int crash_tid, const char* dump_dir, void (*emit)(const char*));

}  // namespace machlator::gfx::metal
