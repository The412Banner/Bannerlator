// The game profile of Cyberpunk 2077 (macOS ARM64): everything the runtime does for this game only. Addresses and words
// are the GOG 2.5.0 build's; cp2077_build.hpp finds the same code in another store's build.
// The core calls it through game/game_profile.hpp.

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../../audio/audio_shim.hpp"
#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../darwin/gog_services.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../game/runner_markers.hpp"
#include "../../game/verified_patch.hpp"
#include "../../graphics/metal/metal_api.hpp"
#include "../../loader/dyld_compat.hpp"
#include "../../vfs/net_vfs.hpp"
#include "bink_trace.hpp"
#include "cp2077_build.hpp"
#include "cp2077_cvars.hpp"
#include "cp2077_engine.hpp"
#include "cp2077_memory_budget.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_RUN";

// Set by prepare_fsr3_upscaler_option when the served options.json lists FSR 3 in Resolution Scaling.
std::atomic<bool> g_fsr3_upscaler_listed{false};
// The served options.json has the FSR 3 quality list Auto / NativeAA / Quality / Balanced / Performance / Dynamic
// (the first-run default "Quality" is position 2 of it).
std::atomic<bool> g_fsr3_quality_list_known{false};
constexpr char kMacOptionsSuffix[] = "/r6/config/settings/platform/mac/options.json";

// The quoted strings of the JSON array whose '[' is at `open` (the names in it have no escapes); *close = its ']'.
bool json_string_array(const std::string& s, size_t open, size_t* close, std::vector<std::string>* out) {
    out->clear();
    for (size_t i = open + 1; i < s.size();) {
        const char c = s[i];
        if (c == ']') {
            *close = i;
            return true;
        }
        if (c == '"') {
            const size_t e = s.find('"', i + 1);
            if (e == std::string::npos) return false;
            out->push_back(s.substr(i + 1, e - i - 1));
            i = e + 1;
        } else if (c == ',' || std::isspace(static_cast<unsigned char>(c))) {
            ++i;
        } else {
            return false;
        }
    }
    return false;
}

// AMD FSR 3 in Resolution Scaling (0.1.240 behind the launcher's FSR 3 test switch, always since 0.1.241 and the
// first-run default): this macOS build defines the Resolution Scaling setting in the game's
// r6/config/settings/platform/mac/options.json as "Off", "FSR2", "MetalFX" (is_dynamic false), so the menu never offers
// FSR 3, although the game has the FSR 3 upscaler (UpscalingType 3, the FSR manager's Upscale 0x104395adc) and the
// same file carries its sub-settings ("FSR3" quality with NativeAA, "FSR3_Sharpness"). The FSR 3 frame generator gets
// its render sizes only from that upscaler (0.1.239, log 232849: with the MetalFX upscaler one of its passes asks
// 67108864 x 67108864 groups every frame). A copy of the file with "FSR3" inserted before "MetalFX" (the order of the
// game's own GetAvailableResolutionScalingTechniques 0x1047bacf0) is written to <data>/config_overrides/ and served in
// its place; the game folder stays read-only. Both arrays are compared with the expected lists first; anything else
// leaves the game's file in use. apply_cp2077_patches then makes the position -> type formulas count FSR 3. Ran in
// 0.1.240 (logs 235115, 235340): upscaler set up, Performance 640x360 -> 1280x720, NativeAA at full size.
void prepare_fsr3_upscaler_option(const RunnerConfig& cfg) {
    const std::string src = darwin::remap_darwin_path((cfg.game_root + kMacOptionsSuffix).c_str());
    auto fail = [&](const char* why) {
        MLR_LOGW(kTag, "Resolution Scaling: AMD FSR 3 not added (%s, '%s'); the menu keeps Off / FSR 2 / MetalFX and the "
                 "first run keeps the game's defaults", why, src.c_str());
    };
    std::string text;
    vfs::ensure_file(src);  // a game run from a PC (runtime/vfs)
    if (FILE* f = std::fopen(src.c_str(), "rb")) {
        char buf[65536];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
        std::fclose(f);
    }
    if (text.empty()) return fail("file not read");
    const size_t name = text.find("\"name\": \"ResolutionScaling\"");
    if (name == std::string::npos) return fail("no ResolutionScaling setting");
    size_t block_end = text.find("\"name\"", name + 8);
    if (block_end == std::string::npos) block_end = text.size();
    const size_t values = text.find("\"values\"", name);
    const size_t display = text.find("\"display_values\"", name);
    if (values == std::string::npos || display == std::string::npos || values > block_end || display > block_end) {
        return fail("values not found in the setting");
    }
    const size_t v_open = text.find('[', values), d_open = text.find('[', display);
    size_t v_close = 0, d_close = 0;
    std::vector<std::string> v, d;
    if (v_open > block_end || d_open > block_end || !json_string_array(text, v_open, &v_close, &v) ||
        !json_string_array(text, d_open, &d_close, &d)) {
        return fail("values not readable");
    }
    const std::vector<std::string> want_v = {"Off", "FSR2", "MetalFX"};
    const std::vector<std::string> want_d = {"UI-Settings-Video-QualitySetting-Off", "UI-Settings-Video-Advanced-FSR2",
                                             "UI-Settings-Video-Advanced-MFX"};
    if (v != want_v || d != want_d) return fail("values are not Off / FSR2 / MetalFX");
    // The FSR 3 quality list, for the first-run default "Quality" (position 2; apply_cp2077_patches). Read before the
    // insertions below move the text.
    {
        const size_t q = text.find("\"name\": \"FSR3\"");
        size_t q_end = q == std::string::npos ? std::string::npos : text.find("\"name\"", q + 8);
        if (q_end == std::string::npos) q_end = text.size();
        const size_t q_values = q == std::string::npos ? std::string::npos : text.find("\"values\"", q);
        const size_t q_open = q_values == std::string::npos ? std::string::npos : text.find('[', q_values);
        size_t q_close = 0;
        std::vector<std::string> qv;
        const std::vector<std::string> want_q = {"Auto", "NativeAA", "Quality", "Balanced", "Performance", "Dynamic"};
        if (q_open != std::string::npos && q_open < q_end && json_string_array(text, q_open, &q_close, &qv) &&
            qv == want_q) {
            g_fsr3_quality_list_known.store(true, std::memory_order_relaxed);
        } else {
            MLR_LOGW(kTag, "Resolution Scaling: the FSR 3 quality list is not Auto / NativeAA / Quality / Balanced / "
                     "Performance / Dynamic; the first run keeps the game's FSR 3 quality");
        }
    }
    // display_values follow values in the file: insert there first so the earlier offset stays valid.
    const size_t d_mfx = text.find("\"UI-Settings-Video-Advanced-MFX\"", d_open);
    const size_t v_mfx = text.find("\"MetalFX\"", v_open);
    if (d_mfx > d_close || v_mfx > v_close || v_close > d_open) return fail("unexpected layout");
    text.insert(d_mfx, "\"UI-Settings-Video-Advanced-FSR3\", ");
    text.insert(v_mfx, "\"FSR3\", ");
    const std::string dir = cfg.data_dir + "/config_overrides";
    ensure_dir(dir);
    const std::string out = dir + "/mac_options_fsr3.json";
    FILE* f = std::fopen(out.c_str(), "wb");
    if (!f) return fail("copy not writable");
    const bool ok = std::fwrite(text.data(), 1, text.size(), f) == text.size();
    if (std::fclose(f) != 0 || !ok) return fail("copy not written");
    darwin::set_game_file_override(kMacOptionsSuffix, out);
    g_fsr3_upscaler_listed.store(true, std::memory_order_relaxed);
    // The game's first run (InGameConfig::IsFirstRun) picks its own graphics defaults; without a saved settings file
    // this start is one. Only for the log: the first-run defaults are a code patch (apply_cp2077_patches).
    const std::string user_settings =
        cfg.data_dir + "/home/Library/Application Support/CD Projekt Red/Cyberpunk 2077/UserSettings.json";
    const bool first_run = ::access(user_settings.c_str(), F_OK) != 0;
    MLR_LOGI(kTag, "Resolution Scaling lists Off / FSR2 / FSR3 / MetalFX (options.json served from '%s', %zu bytes); "
             "saved settings %s", out.c_str(), text.size(),
             first_run ? "absent: the game's first run, defaults AMD FSR 3 Quality without frame generation"
                       : "present: the game keeps the player's choice");
}

// apply_patch_group for patches written with the GOG build's offsets and words.
bool apply_game_patches(uintptr_t base, const VerifiedInsnPatch* patches, size_t count, const char* group) {
    std::vector<VerifiedInsnPatch> own(patches, patches + count);
    for (VerifiedInsnPatch& p : own) {
        p.expected = build::word(p.vm_off, p.expected);
        p.vm_off = build::at(p.vm_off);
    }
    return apply_patch_group(base, own.data(), own.size(), group);
}

// ray_tracing: the Vulkan device has ray queries (docs/raytracing.md). MetalFX Frame Interpolation is always reported
// as supported (docs/metalfx_frame_interpolation.md; the off marker of 0.1.182-0.1.197 is gone).
void apply_cp2077_patches(loader::LoadedImage* main_img, bool ray_tracing) {
    std::vector<VerifiedInsnPatch> patches = {
        {"pool_16gb_to_4gb", 0x0000ee28ULL, 0xd2c00088u, 0xd2c00028u},
        {"pool_64gb_to_4gb", 0x0000ee68ULL, 0xd2c00209u, 0xd2c00029u},
        {"pool_32gb_to_4gb", 0x0000eeacULL, 0xd2c00109u, 0xd2c00029u},
        {"watchdog_skip",    0x03c567ecULL, 0xf001cc61u, 0x14000018u},
    };
    if (ray_tracing) {
        // The game's device capability function (0x103a71c04..0x103a71d5c) allows ray tracing only when
        // recommendedMaxWorkingSetSize is above 0x1800FFFFF (about 6 GiB): `cmp x9, x25 ; ccmp w8, #0, #4, hi`. The
        // runtime reports 3 GiB on purpose (the same value sizes the game's heaps, and it marks the device as low
        // on memory below that threshold), so that one comparison becomes `cmp x9, #0`: any non-zero working set
        // passes, and the other conditions (supportsRaytracing, device name, OS version) stay.
        patches.push_back({"rt_working_set_gate", 0x03a71d20ULL, 0xeb19013fu, 0xf100013fu});
    }
    const auto base = static_cast<uintptr_t>(main_img->base);
    std::vector<VerifiedInsnPatch> fsr3_upscaler_group;  // FSR 3 in Resolution Scaling, one group after the single patches
    {
        // The same device capability function stores "MetalFX Frame Interpolation supported" (device data + 0x10,
        // read by GetHardwareMFXFrameInterpolationSupport 0x1045ff5e8) as (operatingSystemVersion.major > 26):
        // `cmp x8, #0x1a ; cset w8, gt ; ... ; strb w8, [x24, #0x10]` at 0x103a71dac..0x103a71db8. The runtime
        // reports macOS 15.5, so the game never offers MetalFX in its Frame Generation setting. Only the cset
        // becomes `mov w8, #1`; the denoiser flag next to it (+0xf, from the same version) stays 0, and the
        // reported OS version does not change (other paths depend on it). The neighbouring instructions are
        // compared first, so another build of the game is left alone.
        const auto* w = reinterpret_cast<const uint32_t*>(base + build::at(0x03a71dacULL));
        if (w[0] == 0xf100691fu && w[3] == 0x39004308u) {
            patches.push_back({"metalfx_frame_interpolation_supported", 0x03a71db0ULL, 0x1a9fd7e8u, 0x52800028u});
        } else {
            MLR_LOGW(kTag, "MetalFX frame generation: the capability code at 0x103a71dac is not the expected one "
                     "(0x%08x, 0x%08x); not patched", w[0], w[3]);
        }
    }
    {
        // FSR 3 frame generation is always offered (0.1.243, the player's wish; 0.1.238-0.1.242 behind a launcher test
        // switch, 0.1.182-0.1.237 hidden from the list by the 32-word group hide_fsr3, see docs/workarounds.md item 43).
        // GetAvailableFrameGenerationTechniques (0x1047bc3ac) lists "Off" and "FSR3" unconditionally and "MetalFX" when
        // supported (patch above). The renderer (0x10458c888..0x10458c89c, the only caller of the FSR 3 manager's Reset)
        // turns FSR 3 FG on only when the mode at start AND the requested type are both 2. The requested type is a
        // FrameGenerationType (FSR3 = 2), but the mode at start is the setting's POSITION in
        // GetAllFrameGenerationTechniques, which this macOS build fills with "Off", "FSR3", "MetalFX": FSR 3 is position
        // 1, so the two never match. It is also fixed at start-up: a player who starts with MetalFX (position 2) and
        // picks FSR 3 in the menu gets nothing (0.1.238, log 231713). The accessor FrameGenerationModeOnStart
        // (0x104606c68) has two callers, both here (== 2 and == 3); the stored byte (renderer + 0x7d74, written at
        // 0x1045fcf1c) is otherwise only copied into a settings snapshot. So the start-mode condition is dropped: the
        // `b.ne` after `bl 0x104606c68 ; cmp w0, #2` becomes a nop, and FSR 3 FG follows the requested type alone
        // (`cmp w21, #2`), like the MetalFX path does. MetalFX (5) and Off (0) still fail that check. The frame
        // generator gets its render sizes only from the FSR 3 upscaler (UpscalingType 3 runs the manager's Upscale).
        constexpr uint32_t kNop = 0xd503201fu;
        if (build::word_is(0x0458c88cULL, 0x9401e8f7u) &&
            build::word_is(0x0458c890ULL, 0x7100081fu) &&
            build::word_is(0x0458c898ULL, 0x71000abfu)) {
            patches.push_back({"fsr3_fg_ignore_mode_at_start", 0x0458c894ULL, 0x54000221u, kNop});
            MLR_LOGI(kTag, "FSR 3 frame generation: offered in the Frame Generation list and follows the menu without "
                     "the start-up mode; it needs Graphics -> Resolution Scaling = AMD FSR 3");
        } else {
            MLR_LOGW(kTag, "FSR 3 frame generation: the renderer's check at 0x10458c88c..0x10458c898 is not the "
                     "expected code; not patched (the game will not switch FSR 3 FG on)");
        }
    }
    // FSR 3 in Resolution Scaling (prepare_fsr3_upscaler_option served options.json with Off / FSR2 / FSR3 / MetalFX).
    // Two copies of the list position -> UpscalingType formula, in GetUpscalingType (0x1047bd45c) and
    // OnResolutionScalingChanged (0x1047c03dc): `csinc w8, wzr, wP, eq ; cmp w8, #2 ; cinc wT, w8, hi ; ...` count Off 0
    // and FSR2 2, then skip type 3 (FSR 3) and, without FSR 4, types 4..6, so position 2 is MetalFX (7). The `cinc` that
    // skips type 3 becomes `mov wT, w8`: position 2 -> 3 (FSR 3), position 3 -> 7 (MetalFX). The way back
    // (SetResolutionScaling 0x1047ba980) already gives 3 -> 2 and clamps MetalFX to the last position. The graphics
    // presets (SetResolutionScalingBasedOnPreset 0x1047ba3d8) set position 1 for a preset with FSR 2 and
    // SetResolutionScaling(7) - the last position - for one with MetalFX (no longer called with the FSR 3 upscaler
    // listed: presets_keep_upscaler below). FSR 4 (renderer vtable +0x60) is never
    // supported here (the runtime reports macOS 15); with it, position 3 would be FSR 4. The `cmp w8, #2` before each
    // word is compared as well; on any mismatch the game's options.json is served again, so the menu and the formula
    // never disagree.
    std::vector<VerifiedInsnPatch> first_run_group;  // first-run defaults, only together with the upscaler group
    std::vector<VerifiedInsnPatch> preset_group;     // quick presets leave the upscaler alone, same condition
    if (g_fsr3_upscaler_listed.load(std::memory_order_relaxed)) {
        if (build::word_is(0x047bd4d0ULL, 0x7100091fu) &&
            build::word_is(0x047c03e4ULL, 0x7100091fu)) {
            fsr3_upscaler_group = {
                {"upscaler_pos_to_type_fsr3_1", 0x047bd4d4ULL, 0x1a889513u, 0x2a0803f3u},
                {"upscaler_pos_to_type_fsr3_2", 0x047c03e8ULL, 0x1a889515u, 0x2a0803f5u},
            };
        } else {
            darwin::set_game_file_override(kMacOptionsSuffix, "");
            MLR_LOGW(kTag, "Resolution Scaling: the formulas at 0x1047bd4d0 / 0x1047c03e4 are not the expected code; "
                     "AMD FSR 3 not added (the game's options.json is used)");
        }
        // First-run defaults (the player's wish, 2026-12-02): AMD FSR 3, quality "Quality", no frame generation.
        // SelectQualityLevel (0x1047d487c) calls OnDetectCapabilitiesOnFreshStart_GraphicsTab (0x1047c2a2c) only when
        // InGameConfig::IsFirstRun; that function sets list settings to their LAST position (`ldr w8, [xV, #0x9c]`
        // = the value count ; `cmp w8, #1 ; csinc w8, w8, wzr, lt ; sub w8, w8, #1`): the FSR 2 and FSR 3 quality
        // lists (CNames from the globals 0x109665420 "FSR2" / 0x109665428 "FSR3", filled at 0x1047c7cdc / 0x1047c7d54)
        // to "Dynamic", Resolution Scaling to MetalFX, Frame Generation to MetalFX. The three `sub` become a fixed
        // position: FSR 3 quality 2 ("Quality" of Auto / NativeAA / Quality / ..., checked in options.json), Resolution
        // Scaling 2 (FSR 3 in the served list), Frame Generation 0 ("Off" heads the list in every variant). The
        // instruction that names each variable is compared too (ldr x1, [x22, #0x218] for FSR3; the top movk of the
        // ResolutionScaling / FrameGeneration CName).
        // The same start then applies the detected quick preset, and its preset-change listener (0x104609e80 ->
        // OnPresetChanged 0x1047bf7b0, the Apple Silicon preset: GetRenderSettings_AppleSilicon, upscaler type 7 at
        // +0x19c) writes Resolution Scaling TWICE, so MetalFX replaced the first-run FSR 3:
        //  1. MapRenderingSettingsToInGameSettings (0x1047d61f4, called only from OnPresetChanged at 0x1047bf864) ends
        //     with `ResolutionScaling = min(settings +0x19c, count - 1)` - the TYPE used as a list position, so 7 is
        //     clamped to the last position, MetalFX - through the list setter 0x1012d35dc (`bl` at 0x1047d7410), then
        //     the FSR 2 / MetalFX quality lists from +0x184 / +0x198;
        //  2. SetResolutionScalingBasedOnPreset (0x1047ba3d8; its only caller is the `bl` at 0x1047bf874) sets the
        //     upscaler again from the same +0x19c (2 -> FSR 2, 7 -> MetalFX, else Off).
        // Log 005937 (0.1.241): all three first_run_* patches applied, MetalFX temporal scaler 12 s later. 0.1.242 NOPed
        // only call 2 and log 081603 (0.1.243, first run) still had MetalFX from call 1 - which therefore is the LAST
        // write of the first run. 0.1.244 NOPed call 1 as well and log 082628 (first run) had NO upscaler (type 0,
        // "Off" in the menu) until the player picked FSR 3: something between the first-run function and the preset
        // leaves Off, and on the Mac only the preset's write covered it (the FSR 3 quality from first_run_fsr3_quality
        // did survive: "quality 1" = 1280x720 from 1080p). So call 1 now sets FSR 3 instead of the preset's type:
        // `ldrb w8, [x19, #0x19c]` -> `mov w8, #2` (presets_upscaler_fsr3; the following `min(w8, count - 1)`, the
        // empty-list -1 and the setter are kept), and call 2 stays a NOP (presets_keep_upscaler). A quick preset - on the
        // first run, on "restore defaults" or picked in the menu - selects AMD FSR 3 as the game's presets selected
        // MetalFX before. Normal launches do not apply a preset (logs 002942 / 003651 / 080326 / 080738 with saved
        // settings: FSR 3 from the start on 0.1.241-0.1.242). The words around each site are compared too: the
        // ResolutionScaling CName (movz/movk), the list lookup, the argument move and the setter call after the load;
        // the MapRenderingSettingsToInGameSettings call, argument moves and the notification around call 2.
        if (!fsr3_upscaler_group.empty()) {
            const bool map_site = build::word_is(0x047d73d4ULL, 0xd28b1308u) && build::word_is(0x047d73e0ULL, 0xf2f32248u) &&
                                  build::word_is(0x047d73e8ULL, 0xaa1503e0u) && build::word_is(0x047d73ecULL, 0x972bb6f4u) &&
                                  build::word_is(0x047d73f4ULL, 0xb9409c09u) && build::word_is(0x047d740cULL, 0xaa1403e2u) &&
                                  build::word_is(0x047d7410ULL, 0x972bf073u) && build::word_is(0x047d7414ULL, 0x3940a2e8u);
            const bool by_preset_site = build::word_is(0x047bf864ULL, 0x94005a64u) && build::word_is(0x047bf868ULL, 0x910843e0u) &&
                                        build::word_is(0x047bf86cULL, 0xaa1403e1u) && build::word_is(0x047bf870ULL, 0xaa1303e2u) &&
                                        build::word_is(0x047bf878ULL, 0xaa1503e0u) && build::word_is(0x047bf87cULL, 0x528000c1u);
            if (map_site && by_preset_site) {
                preset_group = {
                    {"presets_upscaler_fsr3", 0x047d73f0ULL, 0x39467268u, 0x52800048u},
                    {"presets_keep_upscaler", 0x047bf874ULL, 0x97ffead9u, 0xd503201fu},
                };
            } else {
                MLR_LOGW(kTag, "Quick presets: %s is not the expected code; presets keep setting the upscaler (MetalFX)",
                         map_site ? "OnPresetChanged at 0x1047bf864..0x1047bf87c"
                                  : "MapRenderingSettingsToInGameSettings at 0x1047d73d4..0x1047d7414");
            }
        }
        const bool rs_site = build::word_is(0x047c2be0ULL, 0xf2f32248u) && build::word_is(0x047c2c08ULL, 0xb9409e88u) &&
                             build::word_is(0x047c2c0cULL, 0x7100051fu) && build::word_is(0x047c2c10ULL, 0x1a9fb508u);
        const bool fg_site = build::word_is(0x047c2c6cULL, 0xf2e359c8u) && build::word_is(0x047c2c8cULL, 0xb9409e88u) &&
                             build::word_is(0x047c2c90ULL, 0x7100051fu) && build::word_is(0x047c2c94ULL, 0x1a9fb508u);
        const bool q_site = build::word_is(0x047c2b48ULL, 0xf9410ec1u) && build::word_is(0x047c2b68ULL, 0xf2e92828u) &&
                            build::word_is(0x047c2b7cULL, 0xb9409ea8u) && build::word_is(0x047c2b80ULL, 0x7100051fu) &&
                            build::word_is(0x047c2b84ULL, 0x1a9fb508u);
        if (!fsr3_upscaler_group.empty() && rs_site && fg_site) {
            first_run_group = {
                {"first_run_upscaler_fsr3", 0x047c2c14ULL, 0x51000508u, 0x52800048u},
                {"first_run_frame_generation_off", 0x047c2c98ULL, 0x51000508u, 0x52800008u},
            };
            if (q_site && g_fsr3_quality_list_known.load(std::memory_order_relaxed)) {
                first_run_group.push_back({"first_run_fsr3_quality", 0x047c2b88ULL, 0x51000508u, 0x52800048u});
            } else {
                MLR_LOGW(kTag, "First-run defaults: the FSR 3 quality site at 0x1047c2b48..0x1047c2b88 or the quality "
                         "list is not the expected one; the first run keeps the game's FSR 3 quality");
            }
        } else if (!fsr3_upscaler_group.empty()) {
            MLR_LOGW(kTag, "First-run defaults: OnDetectCapabilitiesOnFreshStart_GraphicsTab at 0x1047c2be0..0x1047c2c98 "
                     "is not the expected code; the first run keeps the game's defaults (MetalFX)");
        }
    }
    for (const auto& p : patches) {
        apply_game_patches(base, &p, 1, p.name);
    }
    // Telemetry removal result into a freed object (log 0.1.88, 2026-12-06, the game's first run from a PC folder):
    // REDGalaxy delivers ITelemetryRemovalListener failure (libREDGalaxy64 RequestTelemetryRemovalFailureFacadeEvent::Run
    // +0x3ea38 -> ... -> the game's UserCallback<bool> 0x10406e51c -> 0x104075c90, which calls the callback stored at
    // +0x600) to the lambda 0x10160b704. It loads the object it captured ([x0], x19) and calls its vtable +0x2d8; that
    // object had been freed and its memory cleared by then (vtable 0, 0x820 bytes of zeros, not page-aligned: the
    // allocator's, not a madvise), so `ldr x8, [x8, #0x2d8]` faulted at 0x2d8 on the main thread. The request comes
    // with a fresh profile; the answer is late when the telemetry server does not answer quickly. The lambda is
    // re-laid in its own 13 words: the success flag goes into x20 (callee-saved, free until 0x10160b74c) with cset, so
    // there is room for `cbz x8` on the vtable, which skips to the epilogue 0x10160b774 (the lock at +0x730 is taken
    // after the call, so nothing is left held). A live object takes exactly the old path (w1 = 0 on success, 1 on
    // failure). The epilogue words are compared too.
    {
        static const VerifiedInsnPatch telemetry_cb_group[] = {
            {"telemetry_cb_cset", 0x0160b71cULL, 0x540000e1u, 0x1a9f07f4u},     // b.ne +0x1c -> cset w20, ne
            {"telemetry_cb_bne", 0x0160b720ULL, 0xf9400400u, 0x540000a1u},      // -> b.ne 0x10160b734
            {"telemetry_cb_ok_1", 0x0160b724ULL, 0xf9400008u, 0xf9400400u},     // ldr x0, [x0, #8]
            {"telemetry_cb_ok_2", 0x0160b728ULL, 0xf9421508u, 0xf9400008u},     // ldr x8, [x0]
            {"telemetry_cb_ok_3", 0x0160b72cULL, 0xd63f0100u, 0xf9421508u},     // ldr x8, [x8, #0x428]
            {"telemetry_cb_ok_4", 0x0160b730ULL, 0x52800001u, 0xd63f0100u},     // blr x8
            {"telemetry_cb_vt", 0x0160b734ULL, 0x14000002u, 0xf9400268u},       // ldr x8, [x19]
            {"telemetry_cb_null", 0x0160b738ULL, 0x52800021u, 0xb40001e8u},     // cbz x8, 0x10160b774
            {"telemetry_cb_fn", 0x0160b73cULL, 0xf9400268u, 0xf9416d08u},       // ldr x8, [x8, #0x2d8]
            {"telemetry_cb_arg", 0x0160b740ULL, 0xf9416d08u, 0x2a1403e1u},      // mov w1, w20
            {"telemetry_cb_this", 0x0160b744ULL, 0xaa1303e0u, 0xaa1303e0u},     // mov x0, x19 (unchanged)
            {"telemetry_cb_call", 0x0160b748ULL, 0xd63f0100u, 0xd63f0100u},     // blr x8 (unchanged)
            {"telemetry_cb_head", 0x0160b718ULL, 0x7100051fu, 0x7100051fu},     // cmp w8, #1 (unchanged)
            {"telemetry_cb_epi_1", 0x0160b774ULL, 0xa9417bfdu, 0xa9417bfdu},    // ldp x29, x30, [sp, #0x10]
            {"telemetry_cb_epi_2", 0x0160b778ULL, 0xa8c24ff4u, 0xa8c24ff4u},    // ldp x20, x19, [sp], #0x20
            {"telemetry_cb_epi_3", 0x0160b77cULL, 0xd65f03c0u, 0xd65f03c0u},    // ret
        };
        if (apply_game_patches(base, telemetry_cb_group, sizeof(telemetry_cb_group) / sizeof(telemetry_cb_group[0]),
                              "telemetry_removal_callback")) {
            MLR_LOGI(kTag, "Telemetry removal callback 0x10160b704: a freed target (vtable 0) is skipped instead of "
                     "called (first-run crash at 0x10160b740)");
        }
    }
    bool fsr3_upscaler_ok = false;
    if (!fsr3_upscaler_group.empty()) {
        fsr3_upscaler_ok = apply_game_patches(base, fsr3_upscaler_group.data(), fsr3_upscaler_group.size(), "fsr3_upscaler");
        if (fsr3_upscaler_ok) {
            MLR_LOGI(kTag, "Resolution Scaling: AMD FSR 3 added (position 2 -> UpscalingType 3, MetalFX position 3 -> 7)");
        } else {
            darwin::set_game_file_override(kMacOptionsSuffix, "");
            MLR_LOGW(kTag, "Resolution Scaling: AMD FSR 3 not added (patch refused, see above); the game's options.json "
                     "is used");
        }
    }
    if (fsr3_upscaler_ok && !first_run_group.empty()) {
        if (apply_game_patches(base, first_run_group.data(), first_run_group.size(), "first_run_defaults")) {
            MLR_LOGI(kTag, "First-run defaults: Resolution Scaling = AMD FSR 3, %s, Frame Generation = Off (they apply "
                     "only when the game has no saved settings)",
                     first_run_group.size() == 3 ? "FSR 3 quality = Quality" : "FSR 3 quality = the game's");
        } else {
            MLR_LOGW(kTag, "First-run defaults: patch refused (see above); the first run keeps the game's defaults");
        }
    }
    if (fsr3_upscaler_ok && !preset_group.empty()) {
        if (apply_game_patches(base, preset_group.data(), preset_group.size(), "presets_keep_upscaler")) {
            MLR_LOGI(kTag, "Quick presets: Resolution Scaling from a preset is AMD FSR 3 (the Apple Silicon preset used to "
                     "set MetalFX twice, in MapRenderingSettingsToInGameSettings and SetResolutionScalingBasedOnPreset; "
                     "the first run applies a preset after its defaults)");
        } else {
            MLR_LOGW(kTag, "Quick presets: patch refused (see above); presets keep setting the upscaler (MetalFX)");
        }
    }
}

// The launcher's "Memory for the game" as a floor on the game's texture mip skip (cp2077_memory_budget.hpp). The game
// keeps one global, GlobalTextureSettings at 0x109d1cda0: +0x10 the number of top mips every texture it creates leaves
// out, +0x11 "console variants" (adds the texture's own console mip offset). Both texture creation paths read it
// (0x104589ac8 and 0x10458a198: skip = +0x10 [+ console offset], 0 for texture group 0xc) and clamp it themselves
// (0x10458a8d8: at most mips - 1; block-compressed formats step back until both dimensions stay multiples of 4), so a
// larger skip only drops more top mips. Its only writer is SelectTextureQualityLevel (0x1047d4660; called at start-up
// and when Texture Quality changes in the menu, level = the menu's position + 2): Console 0x100, ConsoleSafe 0x101,
// Low 2, Medium 1, High `strh wzr`, SafeMode 5, Auto by its memory figure (< 2 GiB 5, < 4 GiB 2, < 6 GiB 1, else 0).
// Each constant below the floor becomes the floor: `mov w9, #F` (High: `adrp x9` -> `mov w9, #F` and its `strh wzr`
// -> `b 0x1047d4750`, the store the other levels share; x9 is not read after it, x8 stays the global). The shared
// store (`adrp x10 ; strh w9, [x10, #0xdb0]`), the `b` after High's store, the level compare and the Auto result's
// store are compared as well. Applies only to textures created afterwards: before the first load at start-up.
bool apply_texture_mip_floor(loader::LoadedImage* main_img, int floor) {
    if (floor <= 0) return true;
    const auto base = static_cast<uintptr_t>(main_img->base);
    if (!build::word_is(0x047d46bcULL, 0x71000a7fu) || !build::word_is(0x047d46e4ULL, 0x1400001du) ||
        !build::word_is(0x047d4750ULL, 0x9002aa4au) || !build::word_is(0x047d4754ULL, 0x791b6149u) ||
        !build::word_is(0x047d4794ULL, 0x39004109u)) {
        MLR_LOGW(kTag, "Texture mip floor: SelectTextureQualityLevel at 0x1047d46bc..0x1047d4794 is not the expected "
                 "code; not patched (the game's Texture Quality alone decides)");
        return false;
    }
    const auto mov_w9 = [](uint32_t imm) { return 0x52800009u | (imm << 5); };
    const uint32_t f = static_cast<uint32_t>(std::min(floor, 4));
    std::vector<VerifiedInsnPatch> group = {
        {"tex_mip_floor_high", 0x047d46dcULL, 0x9002aa49u, mov_w9(f)},
        {"tex_mip_floor_high_store", 0x047d46e0ULL, 0x791b613fu, 0x1400001cu},  // b 0x1047d4750
        {"tex_mip_floor_console", 0x047d472cULL, 0x52802009u, mov_w9(0x100 + f)},
        {"tex_mip_floor_auto_6gib", 0x047d4784ULL, 0x1a9f27e9u, mov_w9(f)},     // was cset w9, lo (0 or 1)
    };
    if (f >= 2) {
        group.push_back({"tex_mip_floor_medium", 0x047d4734ULL, 0x52800029u, mov_w9(f)});
        group.push_back({"tex_mip_floor_console_safe", 0x047d474cULL, 0x52802029u, mov_w9(0x100 + f)});
    }
    if (f >= 3) {
        group.push_back({"tex_mip_floor_low", 0x047d46fcULL, 0x52800049u, mov_w9(f)});
        group.push_back({"tex_mip_floor_auto_4gib", 0x047d4778ULL, 0x52800049u, mov_w9(f)});
    }
    if (!apply_game_patches(base, group.data(), group.size(), "texture_mip_floor")) {
        MLR_LOGW(kTag, "Texture mip floor: patch refused (see above); the game's Texture Quality alone decides");
        return false;
    }
    MLR_LOGI(kTag, "Texture mip floor: every texture the game creates skips at least %u top mip(s) (%zu words in "
             "SelectTextureQualityLevel; menu Texture Quality High / Medium / Low = %u / %u / %u)", f, group.size(), f,
             std::max(1u, f), std::max(2u, f));
    return true;
}

// The game's own frame generation (FSR 3) as its GPU layer sees it, logged whenever it changes. Read-only.
// The state is an object inside the layer's device data: a pointer at vm 0x109a281a8, object at +0x10fea68. Its
// layout comes from the disassembly of SetFrameGenerationConfig (0x103a96c4c: +0x16b enabled, +0xe4 switch
// pending, +0x140 the dispatch callback), the present function (0x103a96d44: +0x16a "the game renders into the
// generator's textures", copied from +0x16b at every present; +0x114 presents in flight; +0x120 the minimum time
// per shown frame) and the present thread (0x103a96518: +0xe5 thread started, +0x10c frames queued for it; it
// takes two drawables per queued frame). The accessor IsFrameGenerationRedirectingBackBuffer at 0x103a73618
// (adrp + ldr of the pointer, mov + movk of +0x10febd2, ldrb, ret) is compared word by word first, so another
// build of the game leaves this off instead of reading somewhere else.
//
// Above that layer the renderer decides (0x10458c888..0x10458c8e8, the only caller of the FSR 3 manager's Reset
// 0x104395800): frame generation is on only when "the mode at start" equals the requested type, both 2 (FSR 3; or
// both 3). The requested type comes from the setting through a table (0x1047b96a4: entry 1 "FSR3" -> 2, entry 2
// "MetalFX" -> 5). The mode at start is a byte the renderer stores once at start-up (renderer + 0x7d74, written at
// 0x1045fcf1c from GetFrameGenerationTypeOnStart 0x1047c60a8) and that function returns the setting's position in
// the list of all techniques, which this build fills with "Off", "FSR3", "MetalFX": 1 for FSR 3. Read statically
// that never equals 2; the log line below shows what the running game really holds. The renderer is the pointer
// at vm 0x109d239a8, the FSR 3 manager at renderer + 0x7678 with its flags at +0x190000 (0x2c1 enabled, 0x2c2 off
// for now, 0x2c8 swapchain replaced, 0x2b1 set up); the code that defines these places is compared first.
//
// Setting that byte to 2 was tried (0.1.148..0.1.151, marker file machlator_game_framegen, since removed): FSR 3
// frame generation then switches on completely and hangs the GPU on its first frame, because its render sizes
// (+0x2e0..+0x2ec) are written only by the FSR 3 upscaler pass (Upscale, 0x104395adc), and that run used another
// upscaler. The upscaler list does offer FSR 3 (correction 2026-12-01); since 0.1.238 a verified code patch
// (fsr3_fg_ignore_mode_at_start, always on since 0.1.243) fixes the check instead of writing the byte. This function
// only reads. See "Исправлено (для истории)" in docs/workarounds.md.
// FSR 3 frame generation over the MetalFX upscaler (ours or SGSR 2), 0.1.247. The generator's prepare pass
// (PrepareFrameGeneration 0x1043977a4) takes four sizes from the FSR 3 manager (manager + 0x190000 + 0x2e0..0x2ec:
// ldr w23/w26 [x24, #0x2e8/#0x2ec], ldr d1 [x24, #0x2e0]) and the output size Reset stored at +0x2b8; jitter, camera and
// textures come from the frame. Only FSR 3's own upscaler pass (Upscale 0x104395adc) writes the four sizes: +0x2e0/+0x2e4
// = the frame's render size (its largest one when the dynamic-resolution flag +0x2a8 is set), +0x2e8/+0x2ec = the size
// rendered this frame (ldur d0 [frame, #0x2c]; str d0 [x24, #0x2e8]). With the MetalFX upscaler they stayed 0, the
// generator worked on an empty frame and every generated frame was a copy (logs 232849, 233835). The MetalFX encode is
// told the same two sizes (the scaler's input texture and its content size), so its hook stores them for the generator
// whenever FSR 3 frame generation is on and FSR 3's upscaler is not the one in use. Logs 080326 / 080738 (FSR 3
// upscaler): +0x2e0 = +0x2e8 = the render size without the flag; 235340 with it: 1280x720 / 640x360.
namespace fsr3_fg_sizes {

uintptr_t g_base = 0;
int g_probe[2] = {-1, -1};  // its own pipe: the hook runs on the game's render thread, the state log on its own
std::mutex g_mtx;
uint32_t g_last_written[4] = {};  // under g_mtx
uint64_t g_writes = 0;             // under g_mtx

// Reads game heap memory that may have been freed: through the pipe, a stale pointer fails instead of faulting.
bool peek(uintptr_t addr, void* out, size_t len) {
    const ssize_t w = ::write(g_probe[1], reinterpret_cast<const void*>(addr), len);
    if (w <= 0) return false;
    const ssize_t r = ::read(g_probe[0], out, static_cast<size_t>(w));
    return w == static_cast<ssize_t>(len) && r == w;
}

void on_mtlfx_temporal(uint32_t tex_w, uint32_t tex_h, uint32_t content_w, uint32_t content_h, uint32_t out_w,
                       uint32_t out_h) {
    std::lock_guard lk(g_mtx);
    const auto renderer = *reinterpret_cast<const uintptr_t*>(g_base + build::at(0x09d239a8ULL));
    uintptr_t mgr = 0;
    if (!renderer || !peek(renderer + 0x7678, &mgr, sizeof(mgr)) || !mgr) return;
    uint8_t f[0x50] = {};  // manager + 0x190000 + 0x2a0 .. 0x2ef
    const uintptr_t flags = mgr + 0x190000 + 0x2a0;
    if (!peek(flags, f, sizeof(f))) return;
    const bool fg_enabled = (f[0x2c1 - 0x2a0] & 1u) != 0;
    const uint8_t upscaler_in_use = f[0x2b3 - 0x2a0];  // 3 = FSR 3's own upscaler: its Upscale writes the sizes
    if (!fg_enabled || upscaler_in_use == 3 || content_w == 0 || content_h == 0) return;
    const bool dynamic_res = f[0x2a8 - 0x2a0] != 0;
    const uint32_t want[4] = {dynamic_res ? tex_w : content_w, dynamic_res ? tex_h : content_h, content_w, content_h};
    uint32_t now[4];
    std::memcpy(now, f + (0x2e0 - 0x2a0), sizeof(now));
    if (std::memcmp(now, want, sizeof(want)) == 0) return;
    std::memcpy(reinterpret_cast<void*>(flags + (0x2e0 - 0x2a0)), want, sizeof(want));
    ++g_writes;
    if (std::memcmp(g_last_written, want, sizeof(want)) != 0 || g_writes <= 3 || (g_writes & (g_writes - 1)) == 0) {
        std::memcpy(g_last_written, want, sizeof(want));
        MLR_LOGI(kTag, "FSR 3 frame generation over the MetalFX upscaler: generator sizes +0x2e0/+0x2e4 %ux%u, "
                 "+0x2e8/+0x2ec %ux%u written (were %ux%u / %ux%u; MetalFX %ux%u of %ux%u -> %ux%u, dynamic resolution "
                 "flag %u, upscaler in use %u; write #%llu)", want[0], want[1], want[2], want[3], now[0], now[1], now[2],
                 now[3], content_w, content_h, tex_w, tex_h, out_w, out_h, dynamic_res ? 1u : 0u,
                 static_cast<unsigned>(upscaler_in_use), static_cast<unsigned long long>(g_writes));
    }
}

// The code that defines the four fields, word by word: Upscale's stores and PrepareFrameGeneration's loads.
bool install(uintptr_t base) {
    struct Word {
        uint64_t off;
        uint32_t word;
    };
    static const Word kWords[] = {
        {0x04395b40ULL, 0x91464278u},  // Upscale: add x24, x19, #0x190, lsl #12
        {0x04395b84ULL, 0xb902e308u},  //   str w8, [x24, #0x2e0]
        {0x04395b8cULL, 0xb902e708u},  //   str w8, [x24, #0x2e4]
        {0x04395b90ULL, 0xfc42c120u},  //   ldur d0, [x9, #0x2c]
        {0x04395b94ULL, 0xfd017700u},  //   str d0, [x24, #0x2e8]
        {0x04397800ULL, 0x91464018u},  // PrepareFrameGeneration: add x24, x0, #0x190, lsl #12
        {0x04397830ULL, 0xb942eb17u},  //   ldr w23, [x24, #0x2e8]
        {0x04397834ULL, 0xb942ef1au},  //   ldr w26, [x24, #0x2ec]
        {0x04397858ULL, 0xfd417301u},  //   ldr d1, [x24, #0x2e0]
    };
    for (const Word& w : kWords) {
        uint32_t v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(base + build::at(w.off)), 4);
        if (v != build::word(w.off, w.word)) {
            MLR_LOGW(kTag, "FSR 3 frame generation over MetalFX: the code at 0x%llx is 0x%08x, expected 0x%08x; the "
                     "generator sizes are not filled (its frames stay copies with the MetalFX upscaler)",
                     static_cast<unsigned long long>(0x100000000ULL + w.off), v, w.word);
            return false;
        }
    }
    if (pipe2(g_probe, O_NONBLOCK | O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "FSR 3 frame generation over MetalFX: pipe2 failed (errno %d), sizes not filled", errno);
        return false;
    }
    g_base = base;
    gfx::metal::set_mtlfx_temporal_hook(&on_mtlfx_temporal);
    MLR_LOGI(kTag, "FSR 3 frame generation over the MetalFX upscaler (ours / SGSR 2): the generator's sizes are filled "
             "at every MetalFX encode while FSR 3 frame generation is on and FSR 3's upscaler is not in use");
    return true;
}

}  // namespace fsr3_fg_sizes

// The frame rate limit counts game frames (gfx::metal pace_next_drawable). The game's FSR 3 frame generation shows two
// drawables per game frame (the generated and the real one, each through its own nextDrawable); the Metal layer cannot
// see that by itself, so it asks here: the GPU layer's "enabled" byte (object + 0x16b, the "GPU layer: enabled" of the
// 2 s state log), read on demand through its own pipe. 0.1.249: before, a 30 fps limit held FSR 3
// frame generation at 30 shown frames (15 of the game).
namespace fsr3_fg_presenting {

uintptr_t g_dev_ptr_addr = 0;  // the device pointer's address in the image's __DATA
uint64_t g_object_off = 0;
int g_probe[2] = {-1, -1};
std::mutex g_mtx;

bool query() {
    std::lock_guard lk(g_mtx);
    const auto dev = *reinterpret_cast<const uintptr_t*>(g_dev_ptr_addr);
    if (!dev) return false;
    const uintptr_t addr = dev + g_object_off + 0x16b;
    uint8_t b = 0;
    if (::write(g_probe[1], reinterpret_cast<const void*>(addr), 1) != 1) return false;  // EFAULT: freed meanwhile
    return ::read(g_probe[0], &b, 1) == 1 && (b & 1u) != 0;
}

void install(uintptr_t dev_ptr_addr, uint64_t object_off) {
    if (pipe2(g_probe, O_NONBLOCK | O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "Frame rate limit: pipe2 failed (errno %d); with the game's FSR 3 frame generation the limit "
                 "counts shown frames, not game frames", errno);
        return;
    }
    g_dev_ptr_addr = dev_ptr_addr;
    g_object_off = object_off;
    gfx::metal::set_external_frame_gen_query(&query);
    MLR_LOGI(kTag, "Frame rate limit: counts game frames with the game's FSR 3 frame generation too (two drawables "
             "per game frame while its GPU layer is on)");
}

}  // namespace fsr3_fg_presenting

void start_frame_generation_state_log(loader::LoadedImage* main_img) {
    static const uint32_t kAccessor[6] = {0xb002fda8u, 0xf940d508u, 0x529d7a49u, 0x72a021e9u, 0x38696900u, 0xd65f03c0u};
    constexpr uint64_t kAccessorOff = 0x03a73618ULL, kDevicePtrOff = 0x09a281a8ULL, kObjectOff = 0x10fea68ULL;
    const auto base = static_cast<uintptr_t>(main_img->base);
    bool accessor_known = main_img->span_size >= build::at(0x09d239a8ULL) + 8 && build::at(kDevicePtrOff) != 0;
    for (size_t i = 0; accessor_known && i < 6; ++i) accessor_known = build::word_is(kAccessorOff + 4 * i, kAccessor[i]);
    if (!accessor_known) {
        MLR_LOGW(kTag, "Game frame generation state: the accessor at 0x103a73618 is not the expected code, the state "
                 "is not logged");
        return;
    }
    fsr3_fg_presenting::install(base + build::at(kDevicePtrOff), kObjectOff);  // the accessor above reads the same pointer
    // mov w8, #0x7d74 ; ldrb w0, [x0, x8] ; ret | adrp x23, 0x109d23000 ; add x23, x23, #0x9a8 |
    // ldr x20, [x0, #0x7678] | add x8, x0, #0x190000 ; ldrb w9, [x8, #0x2c1]
    struct Expect {
        uint64_t off;
        uint32_t words[3];
        uint32_t count;
    };
    static const Expect kUpper[] = {{0x04606c68ULL, {0x528fae88u, 0x38686800u, 0xd65f03c0u}, 3},
                                    {0x0458c6b4ULL, {0xf002bcb7u, 0x9126a2f7u, 0}, 2},
                                    {0x0458c880ULL, {0xf97b3c14u, 0, 0}, 1},
                                    {0x043959f8ULL, {0x91464008u, 0x394b0509u, 0}, 2}};
    bool upper_known = build::at(0x09d239a8ULL) != 0;
    for (const Expect& e : kUpper) {
        for (uint32_t i = 0; upper_known && i < e.count; ++i) upper_known = build::word_is(e.off + 4 * i, e.words[i]);
    }
    if (!upper_known) {
        MLR_LOGW(kTag, "Game frame generation state: the renderer's code is not the expected one, only the GPU layer's "
                 "state is logged");
    } else {
        fsr3_fg_sizes::install(base);  // the renderer -> FSR 3 manager path above is verified
    }
    // The two root pointers live in the image's __DATA (mapped for the whole run); everything behind them is game heap
    // that the game frees and re-creates (settings changes, shutdown). Those reads go through a pipe (write(2)
    // returns EFAULT for unmapped memory), so a stale pointer costs a skipped sample instead of the process.
    int probe[2] = {-1, -1};
    if (pipe2(probe, O_NONBLOCK | O_CLOEXEC) != 0) {
        MLR_LOGW(kTag, "Game frame generation state: pipe2 failed (errno %d), the state is not logged", errno);
        return;
    }
    std::thread([base, upper_known, probe] {
        auto peek = [&probe](uintptr_t addr, void* out, size_t len) {
            const ssize_t w = ::write(probe[1], reinterpret_cast<const void*>(addr), len);
            if (w <= 0) return false;
            const ssize_t r = ::read(probe[0], out, static_cast<size_t>(w));  // drains a partial write too
            return w == static_cast<ssize_t>(len) && r == w;
        };
        uint32_t last = ~0u;
        uint32_t last_sizes[7] = {};
        int32_t last_hudless = 0;
        uint32_t last_small = ~0u;  // the first sample is logged even when everything is zero
        for (uint32_t tick = 0;; ++tick) {
            // Fast at first: the game applies its settings in the first seconds.
            std::this_thread::sleep_for(std::chrono::milliseconds(tick < 600 ? 50 : 2000));
            uint32_t mode_on_start = 0xFF, mgr_state = 0;
            if (upper_known) {
                const auto renderer = *reinterpret_cast<const uintptr_t*>(base + build::at(0x09d239a8ULL));
                uint8_t mode = 0;
                uintptr_t mgr = 0;
                if (renderer && peek(renderer + 0x7d74, &mode, 1) && peek(renderer + 0x7678, &mgr, sizeof(mgr))) {
                    mode_on_start = mode;
                    // f[x] = manager + 0x190000 + x: only 0x2a0..0x2ef are read (one read), and the frame state at +0x40.
                    uint8_t f[0x2f0] = {};
                    uint8_t frame_state = 0;
                    if (mgr && peek(mgr + 0x190000 + 0x2a0, f + 0x2a0, 0x50) && peek(mgr + 0x40, &frame_state, 1)) {
                        mgr_state = 1u | (f[0x2c1] & 1u) << 1 | (f[0x2c2] & 1u) << 2 | (f[0x2c8] & 1u) << 3 |
                                    (f[0x2b1] & 1u) << 4 | static_cast<uint32_t>(f[0x2b4]) << 8;
                        // The sizes the generator's passes are dispatched with. Reset (0x104395800) stores its two
                        // size arguments at +0x2b8 / +0x2bc (FinalizeFrameGen 0x1043955d8 zeroes them), Upscale
                        // (0x104395adc) stores +0x2e0..+0x2ec. A run with the mode forced lost the GPU on a pass
                        // whose group count was computed from +0x2b8 / +0x2bc being zero.
                        uint32_t now[7] = {};
                        std::memcpy(&now[0], f + 0x2b8, 8);
                        std::memcpy(&now[2], f + 0x2e0, 16);
                        std::memcpy(&now[6], f + 0x2a4, 4);
                        int32_t hudless = 0;
                        std::memcpy(&hudless, f + 0x2c4, 4);
                        const uint32_t small = static_cast<uint32_t>(f[0x2a8]) | static_cast<uint32_t>(f[0x2b0]) << 8 |
                                               static_cast<uint32_t>(f[0x2b3]) << 16 | static_cast<uint32_t>(f[0x2c0]) << 24;
                        if (std::memcmp(now, last_sizes, sizeof(now)) != 0 || hudless != last_hudless || small != last_small) {
                            std::memcpy(last_sizes, now, sizeof(now));
                            last_hudless = hudless;
                            last_small = small;
                            MLR_LOGI(kTag, "Game frame generation sizes: +0x2b8/+0x2bc (from Reset) %ux%u | +0x2e0/+0x2e4 "
                                     "%ux%u, +0x2e8/+0x2ec %ux%u (from Upscale) | quality %u, flag +0x2a8 %u, upscaler "
                                     "set up %u, upscaler type in use %u, HDR mode %u, HUD-less texture id %d | enabled=%u "
                                     "set up=%u frame state %u",
                                     now[0], now[1], now[2], now[3], now[4], now[5], now[6], small & 0xFFu,
                                     (small >> 8) & 0xFFu, (small >> 16) & 0xFFu, small >> 24, hudless, f[0x2c1] & 1u,
                                     f[0x2b1] & 1u, static_cast<unsigned>(frame_state));
                        }
                    }
                }
            }
            const auto dev = *reinterpret_cast<const uintptr_t*>(base + build::at(kDevicePtrOff));
            // fg[x] = the GPU layer's object + x: only 0xe0..0x16f are read, in one read.
            uint8_t fg[0x170] = {};
            if (!dev || !peek(dev + kObjectOff + 0xe0, fg + 0xe0, 0x90)) continue;
            int32_t queued = 0, in_flight = 0;
            float min_duration = 0;
            uintptr_t callback = 0;
            std::memcpy(&queued, fg + 0x10c, 4);
            std::memcpy(&in_flight, fg + 0x114, 4);
            std::memcpy(&min_duration, fg + 0x120, 4);
            std::memcpy(&callback, fg + 0x140, sizeof(callback));
            const uint32_t gpu_state = (fg[0x16b] & 1u) | (fg[0x16a] & 1u) << 1 | (fg[0xe4] & 1u) << 2 |
                                       (fg[0xe5] & 1u) << 3 | (callback != 0 ? 16u : 0u);
            const uint32_t state = gpu_state | mode_on_start << 8 | mgr_state << 16;
            if (state == last) continue;
            last = state;
            MLR_LOGI(kTag, "Game frame generation state: mode at start %u (position in Off/FSR3/MetalFX; the renderer "
                     "wants 2 for FSR 3, ignored with the launcher's FSR 3 FG test) | FSR 3 "
                     "manager %s: enabled=%u, off for now=%u, swapchain replaced=%u, set up=%u, type in use %u | GPU "
                     "layer: enabled=%u, game renders into the generator's textures=%u, switch pending=%u, present "
                     "thread started=%u, dispatch callback %s, frames queued %d, presents in flight %d, minimum time "
                     "per shown frame %.1f ms",
                     mode_on_start, (mgr_state & 1u) ? "exists" : "absent", (mgr_state >> 1) & 1u, (mgr_state >> 2) & 1u,
                     (mgr_state >> 3) & 1u, (mgr_state >> 4) & 1u, mgr_state >> 8, gpu_state & 1u, (gpu_state >> 1) & 1u,
                     (gpu_state >> 2) & 1u, (gpu_state >> 3) & 1u, callback ? "set" : "not set", queued, in_flight,
                     static_cast<double>(min_duration) * 1000.0);
        }
    }).detach();
}

// --- The profile ---------------------------------------------------------------------------------------------------

GameVarValue to_var_value(const cvars::Value& v) {
    GameVarValue out;
    out.found = v.found;
    out.type = static_cast<GameVarType>(static_cast<int>(v.type));
    out.current = v.current;
    out.game = v.game;
    out.overridden = v.overridden;
    return out;
}

class Cp2077Profile final : public GameProfile {
public:
    const char* id() const override { return "cp2077"; }
    const char* bundle_id() const override { return "com.cdprojektred.cyberpunk.gog"; }
    // The Epic Games and Steam copies are the same game linked in another order (cp2077_build.hpp).
    bool is_bundle(const std::string& id) const override {
        return id == bundle_id() || id == "com.cdprojektred.cyberpunk.egs" || id == "com.cdprojektred.cyberpunk.steam";
    }
    // The Epic libraries (EOS SDK, GameServicesEpic) came up with the core's whole set in 0.3.21, where that copy ran
    // without a profile. The Steam copy takes the whole set too (pull request 20: its 2.51 reached the menus that way).
    bool whole_core_set(const RunnerConfig& cfg) const override { return !cfg.bundle_id.empty() && cfg.bundle_id != bundle_id(); }
    // The runtime has always told this game "com.cdprojektred.Cyberpunk2077": its cache folder under
    // ~/Library/Caches carries that name.
    const char* reported_bundle_id() const override { return "com.cdprojektred.Cyberpunk2077"; }
    const char* display_name() const override { return "Cyberpunk 2077"; }
    const char* bundle_name() const override { return "Cyberpunk2077.app"; }
    const char* executable_name() const override { return "Cyberpunk2077"; }

    void prepare(const RunnerConfig& cfg) override {
        // The macOS install path the game opens some files by (in the core until 0.2.59).
        darwin::add_game_path_alias("/Applications/Cyberpunk 2077/");
        // What archive/ holds as this process lists it (case, counts, names): runs where the game opened only some
        // archives although the launcher's check found them all (log machlator_20261203_162116).
        log_game_archive_tree(cfg.game_root);
        serve_user_ini(cfg.data_dir);
        register_engine_hooks();
        // Phantom Liberty (GOG product 1256837418) copied without Contents/Resources: its archives prove it.
        for (const char* f : {"archive/mac/ep1/ep1.addcont_keystone", "archive/pc/ep1/ep1.addcont_keystone",
                              "archive/mac/ep1/ep1_2_gamedata.archive", "archive/pc/ep1/ep1_2_gamedata.archive"}) {
            darwin::add_gog_dlc_file("1256837418", f);
        }
        prepare_fsr3_upscaler_option(cfg);
    }

    bool low_memory_mode() override { return membudget::compute().low_memory_mode; }

    // The hottest register-bound G-buffer material fragment shaders (0.1.219 of CyPort; checked against the Turnip
    // compiler in docs/optimization-audit-9.md, section 6). Core default until Machlator 0.1.71.
    const char* relaxed_precision_shaders() const override { return "fs:8b3c fs:9f78"; }

    // Every shader of the game's two shader caches goes into the SPIR-V cache, once per cache variant.
    std::vector<std::string> shader_caches(const RunnerConfig& cfg) override {
        return {cfg.game_root + "/engine/staticshadermetal_final.cache",
                cfg.game_root + "/engine/shadermetal_final.cache"};
    }

    void* intercept_export(const std::string& image_basename, const std::string& name, void* addr) override {
        return bink_trace_intercept(image_basename, name, addr);
    }

    void patch_image(const GameImage& img) override {
        size_t text = 0;
        for (const loader::MappedSegment& s : img.image->mapped_segments) {
            if (s.segname == "__TEXT") text = s.size;
        }
        const auto t0 = std::chrono::steady_clock::now();
        build::detect(static_cast<uintptr_t>(img.image->base), text, img.image->span_size);
        if (build::is_gog()) {
            MLR_LOGI(kTag, "Game build: the one this profile was written for (GOG 2.5.0)");
        } else {
            MLR_LOGW(kTag, "Game build: another one than GOG 2.5.0; its code was searched in %.2f s: %s",
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(), build::summary().c_str());
        }
        apply_cp2077_patches(img.image, img.ray_tracing);
        // The launcher's "Memory for the game" as budgets (cp2077_memory_budget.hpp): the texture floor is a code
        // patch, before the entry point; the rest is a config variable, applied once the game registers it.
        mem_budget_ = membudget::compute();
        mip_floor_ok_ = apply_texture_mip_floor(img.image, mem_budget_.texture_mip_floor);
        // docs/runtime-audit.md O2: Wwise renders stereo instead of 36-channel ambisonics (verified one-word patch of
        // its spatial gate; A/B bit "old spatial audio" leaves the binary as it is). Before the entry point.
        apply_audio_output_mode(*img.image);
        arm_fg_present_checkpoint(*img.image);
    }

    void image_ready(const GameImage& img) override {
        // In-game graphics presets: the game's config variables are found in this image (build checked there).
        cvars::attach(static_cast<uintptr_t>(img.image->base), img.image->span_size,
                      img.markers->cvar_commands.c_str());
        membudget::apply(mem_budget_, mip_floor_ok_);
        // With FSR 2.1 / XeSS / TAA instead of the MetalFX upscaler, ApplyMetalFXFrameInterpolation (0x10439c34c) passes
        // the depth texture for both depth and motion; the G-buffer and velocity passes (0x10451f2b0, 0x104520380,
        // 0x104520f40) still render the RG16Float motion-vector texture (0x15eab19c) next to the scene depth (0x61f178d4).
        gfx::metal::set_velocity_pass_capture(true);
        start_frame_generation_state_log(img.image);
    }

    bool vars_ready() override { return cvars::ready(); }
    GameVarValue var_get(const char* group, const char* name, GameVarType hint) override {
        return to_var_value(cvars::get(group, name, static_cast<cvars::Type>(static_cast<int>(hint))));
    }
    bool var_set(const char* group, const char* name, GameVarType hint, GameVarMode mode, float arg) override {
        return cvars::set(group, name, static_cast<cvars::Type>(static_cast<int>(hint)),
                          mode == GameVarMode::Scale ? cvars::Mode::Scale : cvars::Mode::Absolute, arg);
    }
    bool var_reset(const char* group, const char* name) override { return cvars::reset(group, name); }

private:
    membudget::Budget mem_budget_{};
    bool mip_floor_ok_ = false;
};

Cp2077Profile g_profile;
const ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::game
