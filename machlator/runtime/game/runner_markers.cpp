#include "runner_markers.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

#include "../core/logger.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

bool file_exists(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }

std::vector<std::string> read_game_args(const std::string& path) {
    std::vector<std::string> args;
    FILE* f = std::fopen(path.c_str(), "r");
    if (!f) return args;
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
        std::string a(line);
        while (!a.empty() && (a.back() == '\n' || a.back() == '\r' || a.back() == ' ' || a.back() == '\t')) {
            a.pop_back();
        }
        size_t b = 0;
        while (b < a.size() && (a[b] == ' ' || a[b] == '\t')) ++b;
        a.erase(0, b);
        if (a.empty() || a[0] == '#') continue;
        MLR_LOGW(kTag, "Game argument from %s: %s", path.c_str(), a.c_str());
        args.push_back(std::move(a));
    }
    std::fclose(f);
    return args;
}

// The developer marker files of 0.1.x - 0.2.22, next to the game folder (2026-12-08 clean-up, the user's request: no
// marker files; what is still useful is a launcher Debug switch). They are no longer read. A copy left on the phone
// would only confuse the next person reading a log, so each one is deleted at launch and the deletion logged. Only
// these exact names, and only in the folder that holds the game folder; nothing else there is touched.
constexpr const char* kRetiredMarkers[] = {
    "machlator_gpu_breadcrumbs",     "machlator_no_autorelease",       "machlator_no_qos",
    "machlator_gbuffer_null_fs",     "machlator_gbuffer_null_vs",      "machlator_heap_placement",
    "machlator_no_texture_pool",     "machlator_no_linear_alias",      "machlator_keep_shader_modules",
    "machlator_async_pso_compile",   "machlator_no_pipeline_library",  "machlator_no_compute_precompile",
    "machlator_no_function_constants", "machlator_compute_skip",       "machlator_no_alpha_to_coverage",
    "machlator_keep_depth_fs",       "machlator_vis_all_visible",      "machlator_mipmapped_4",
    "machlator_relaxed_precision",   "machlator_sync_test",            "machlator_no_depth_clamp",
    "machlator_shader_quirks",       "machlator_translator_ab",        "machlator_no_prerotate",
    "machlator_raw_galaxy",          "machlator_turnip_gmem",          "machlator_no_thermal_guard",
    "machlator_rt_family",           "machlator_no_hdr",               "machlator_no_objc_lifecycle",
    "machlator_args_ring_delay",     "machlator_slot_quarantine",      "machlator_vk_validation",
    "machlator_split_indexed_draws", "machlator_wave64_pin",           "machlator_no_shader_pretranslate",
    "machlator_mali_rt",             "machlator_no_mali_draw_records",
};

void remove_retired_file(const std::string& path) {
    if (!file_exists(path)) return;
    if (::unlink(path.c_str()) == 0) {
        MLR_LOGW(kTag, "Removed the old marker file %s: marker files are no longer read (launcher Debug tab instead)",
                 path.c_str());
    } else {
        MLR_LOGW(kTag, "Old marker file %s is ignored (could not delete it: %s)", path.c_str(), std::strerror(errno));
    }
}

}  // namespace

MarkerSettings read_marker_settings(const std::string& game_root, const std::string& log_dir) {
    MarkerSettings m;  // every field keeps its default: no marker file is read any more
    {
        std::string root = game_root;
        while (!root.empty() && root.back() == '/') root.pop_back();
        const size_t slash = root.rfind('/');
        m.marker_dir = (slash == std::string::npos) ? std::string(".") : root.substr(0, slash);
    }
    for (const char* name : kRetiredMarkers) remove_retired_file(m.marker_dir + "/" + name);
    if (!log_dir.empty()) {
        // Left by 0.2.22 and older after a lost GPU device to make the next run forensic.
        remove_retired_file(log_dir + "/machlator_breadcrumbs_next_run");
        // Configuration files a person writes on purpose (not debugging switches): extra game arguments, and the
        // config variables the game profile / engine module apply.
        m.game_args = read_game_args(log_dir + "/machlator_game_args.txt");
        m.cvar_commands = log_dir + "/machlator_cvars.txt";
    }
    return m;
}

}  // namespace machlator::game
