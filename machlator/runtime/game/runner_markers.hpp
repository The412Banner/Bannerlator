#pragma once

// Start-up settings that do not come from the launcher. Since the 2026-12-08 clean-up no marker file is read: every
// field below keeps its default (the old marker that changed it is named next to it, for reading old logs), and
// read_marker_settings deletes those old marker files. What remains read: the configuration files in the log folder
// (machlator_game_args.txt, machlator_cvars.txt). Launcher Debug switches arrive in RunnerConfig.

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::game {

struct MarkerSettings {
    std::string marker_dir;  // the folder that holds the game folder: where the machlator_* markers are looked for

    // Forensic GPU breadcrumbs for one run after a lost device (<log dir>/machlator_breadcrumbs_next_run, left by the
    // runtime and deleted here). Always on: the launcher's Debug switch (RunnerConfig::gpu_breadcrumbs); the old
    // marker file machlator_gpu_breadcrumbs is only logged as ignored.
    bool breadcrumbs_next_run = false;

    // --- Markers next to the game folder ---
    bool no_autorelease = false;   // machlator_no_autorelease: -autorelease is a no-op again (before 0.1.96)
    bool no_qos = false;           // machlator_no_qos: Darwin QoS classes are not mapped to thread priorities
    bool gbuffer_null_fs = false;  // machlator_gbuffer_null_fs: G-buffer fragment shaders replaced (measurement)
    bool gbuffer_null_vs = false;  // machlator_gbuffer_null_vs: G-buffer vertex shaders replaced too (measurement)
    bool heap_placement = false;   // machlator_heap_placement: MTLHeap resources placed in the heap's blocks
    bool heap_placement_off = false;  // the word "off" in it: not even the low-memory default (0.1.287)
    bool heap_aliasing = false;    //   ... with the word "alias": makeAliasable gives memory back to the heap
    bool texture_pool = true;      // machlator_no_texture_pool = false: one allocation per texture (P10)
    bool linear_alias = true;      // machlator_no_linear_alias = false: textures over a buffer get their own image
    bool shader_modules_on_disk = true;  // machlator_keep_shader_modules = false: every function keeps its VkShaderModule
    bool pipeline_library = true;   // machlator_no_pipeline_library = false: no pipeline-library fast link (0.1.270)
    bool compute_precompile = true; // machlator_no_compute_precompile = false: compute pipelines only at first dispatch
    bool function_constants = true; // machlator_no_function_constants = false: A/B, MTLFunctionConstantValues dropped
    bool alpha_to_coverage = true;  // machlator_no_alpha_to_coverage = false: A/B, alphaToCoverageEnabled ignored (pre-0.1.93)
    bool depth_only_no_fs = true;   // machlator_keep_depth_fs = false: A/B, depth-only pipelines keep their fragment stage
    bool full_mip_chain = true;     // machlator_mipmapped_4 = false: A/B, "mipmapped:YES" descriptors get 4 levels (old)
    bool vis_all_visible = false;   // machlator_vis_all_visible: DIAGNOSTIC, every occlusion query answers "visible"
    // machlator_relaxed_precision: RelaxedPrecision experiment. Without the file the game profile's list
    // (GameProfile::relaxed_precision_shaders, off without one); with it, the file's words (empty = every fragment
    // and compute shader); "off" / "none" turns it off. Up to 0.1.71 the Cyberpunk list "fs:8b3c fs:9f78" was the
    // default here for every game, and its 4-digit tag prefixes matched shaders of Stray.
    bool relaxed_marker = false;   // the marker file exists
    bool relaxed_precision = false;
    std::string relaxed_shaders;
    uint32_t sync_test_sites = 0;   // machlator_sync_test words (MetalDebugOptions::sync_test_sites)
    bool sync_test_serial = false;  //   ... the word "serial"
    bool depth_clamp = true;        // machlator_no_depth_clamp = false: setDepthClipMode:Clamp ignored
    uint32_t shader_quirks = 0;     // machlator_shader_quirks: Qualcomm shader variants (MetalDebugOptions bits)
    uint32_t translator_ab = 0;     // machlator_translator_ab: translator fixes off (MetalDebugOptions::translator_ab)
    bool prerotate = true;          // machlator_no_prerotate = false: the compositor rotates every frame
    bool raw_galaxy = false;        // machlator_raw_galaxy: guest libGalaxy.dylib instead of the offline GOG shim
    bool turnip_gmem = false;       // machlator_turnip_gmem: Turnip chooses GMEM / sysmem itself (no TU_DEBUG sysmem)
    bool objc_lifecycle = true;     // machlator_no_objc_lifecycle = false: no guest -dealloc / .cxx_destruct (pre-0.1.74)
    bool thermal_guard = true;      // machlator_no_thermal_guard = false: no 30 fps cap when the phone runs hot
    bool rt_family = false;         // machlator_rt_family: supportsFamily Apple8 / Apple9 = yes while ray query is on
    bool hdr = true;                // machlator_no_hdr = false: NSScreen EDR 1.0, no HDR10 swapchain (SDR as before)
    uint32_t args_ring_delay = 0;   // machlator_args_ring_delay [N]: args ring chunks idle N presents before reuse (16)
    uint32_t slot_quarantine = 0;   // machlator_slot_quarantine [N]: freed texture slots reused N presents later (300)
    // machlator_vk_validation: Khronos validation layer (debug APK only) with synchronization validation; the word
    // "core" adds the core checks. Passed to the Vulkan context as MACHLATOR_VK_VALIDATION=sync|core.
    std::string vk_validation;
    // machlator_no_shader_pretranslate: no background translation of the game's whole shader caches (0.1.292).
    bool no_shader_pretranslate = false;
    // Retired marker machlator_split_indexed_draws (no marker file is read): split_indexed_draws stays 0 and the
    // launcher's Debug switch sets the mode (RunnerConfig::split_indexed_draws); the threshold stays the default 6144.
    uint32_t split_indexed_draws = 0;
    uint32_t split_indexed_threshold = 0;
    // machlator_wave64_pin (A/B, 2026-12-07, Adreno 840 without interface): words "off" / "nofs" / "nocs" = stages left
    // without the 64-lane pin (VkContext, MACHLATOR_WAVE64_PIN). Empty = no file (or no known word).
    std::string wave64_pin;
    // ARM Mali (PLAN "Mali support"; nothing changes on other GPUs):
    bool mali_rt = false;            // machlator_mali_rt: ray query enabled on Mali (off there by default)
    bool mali_draw_records = true;   // machlator_no_mali_draw_records = false: no per-draw records in forensic runs

    // --- Files in the log folder ---
    std::vector<std::string> game_args;  // machlator_game_args.txt: extra command-line arguments, one per line
    std::string cvar_commands;           // path of machlator_cvars.txt (the profile's config variables read it); empty without a log
};

// Reads every marker and start-up command file once and logs each one that is present. `game_root`: the game folder
// (the markers sit next to it); `log_dir`: the folder of the log file, empty when there is none.
MarkerSettings read_marker_settings(const std::string& game_root, const std::string& log_dir);

}  // namespace machlator::game
