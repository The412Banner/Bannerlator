// Palworld (Pocketpair, UE5, Mac App Store build): the game runs on the core and the UE engine module alone. This
// profile only sets up diagnostics that need no marker file (the user can only send logs):
//  - 2026-12-07 (0.1.104), "parts of the world are hidden as if occlusion were computed from somewhere other than the
//    camera": the camera fields of the View uniform buffer at the landscape's base pass, of Nanite's InViews at its
//    instance-culling dispatches and of the View at the HZB occlusion-test draws, compared frame by frame (DIAGWATCH
//    lines); the textures the HZB build and the culling bind; a texture dump of the landscape shader with the per-level
//    write history of its textures (TEXDUMP / TEXHIST lines).
// Shader tags and field offsets come from the game's shader corpus (stage:12 hex digits of the function hash; type_View
// and FPackedNaniteView member offsets from the translated shaders' struct layouts).
//  - 2026-12-07 (0.1.104 log 132711), "a third-person game shown as if from the first person; the player is not
//    visible": the camera boom's collision probe (SWEEP lines). Every UWorld::SweepSingleByChannel call of the spring
//    arms (USpringArmComponent::UpdateDesiredArmLocation and the two of UPalSpringArmComponent's) goes through a
//    wrapper that calls the game's function unchanged and logs the probe (start = the arm origin, end = the desired
//    camera location), its result (blocking hit, start penetrating, hit time and point) and the calling thread's FPCR.
//  - Log 190020 (0.2.11): the camera is NOT the cause. Only PalArm#2 probes; the arm is 264-400 units (2.6-4 m) and
//    unblocked most of the time (27 % blocking, mean hit time 0.58) -- a third-person camera, yet the player is drawn
//    only when the camera is pulled in to about 1 m (the player's screenshots). So the player and nearby objects are
//    dropped by rendering (culling or a material fade), not hidden by the camera. No setVisibilityResultMode in the run
//    (no "Occlusion queries" lines): UE's hardware occlusion queries are not used. Both DIAGWATCH windows missed play
//    (present 600 = menu, 30 s later = loading): now they open from the spring arm probe.
//  - Logs 204043 / 204354 / 205514 (0.2.12): the game calls setVisibilityResultMode only with Disabled; the frame dump
//    (rtdump f12313) has the player in no attachment, not even the depth prepass. 0.2.13: no SWEEP per-call lines, no
//    DIAGWATCH windows by default; the cull volume trace below (CULLVOL lines) and the core's per-draw sample counts of
//    a probed frame (PIXELS lines, machlator_probe / machlator_rtdump) instead.

#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "../../core/logger.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/runner_markers.hpp"
#include "../../game/verified_patch.hpp"
#include "../../graphics/metal/metal_api.hpp"
#include "../../loader/macho_mapper.hpp"

namespace machlator::profiles::palworld {
namespace {

using game::GameImage;
using game::GameProfile;
using game::ProfileRegistration;
namespace mtl = gfx::metal;
using mtl::DiagField;
using mtl::DiagKind;

constexpr const char* kTag = "MLR_PAL";

// --- Spring arm probe trace -------------------------------------------------------------------------------------------
// Palworld (Mac App Store build of log 132711, binary of 309224224 bytes): addresses from its symbol table. The BL
// words are verified before they are changed, so another build refuses the patch (logged) and runs unchanged.
constexpr uint64_t kSweepSingleByChannel = 0x105d910acULL;  // UWorld::SweepSingleByChannel(FHitResult&, Start, End,
                                                            // Rot, ECollisionChannel, FCollisionShape, Params, Resp)
struct SweepSite {
    const char* name;
    uint64_t vm;  // the BL to kSweepSingleByChannel
};
constexpr SweepSite kSweepSites[] = {
    {"SpringArm", 0x105fc1b34ULL},  // USpringArmComponent::UpdateDesiredArmLocation + 0x8a8
    {"PalArm#1", 0x103178df8ULL},   // UPalSpringArmComponent::UpdateDesiredArmLocation + 0x9b8
    {"PalArm#2", 0x103178e78ULL},   // UPalSpringArmComponent::UpdateDesiredArmLocation + 0xa38
};
constexpr int kSites = sizeof(kSweepSites) / sizeof(kSweepSites[0]);

using SweepFn = bool (*)(const void* world, void* hit, const double* start, const double* end, const double* rot,
                         uint32_t channel, const void* shape, const void* params, const void* response);
SweepFn g_sweep = nullptr;

struct SiteStats {
    uint64_t calls = 0, blocking = 0, start_pen = 0, lines = 0;
    double len_sum = 0, time_sum = 0;
    float time_min = 1.0f;
};
std::mutex g_sweep_mtx;
SiteStats g_stats[kSites];
std::chrono::steady_clock::time_point g_last_summary;
uint64_t g_lines_total = 0;

uint64_t read_fpcr() {
    uint64_t v = 0;
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, fpcr" : "=r"(v));
#endif
    return v;
}

// FHitResult (UE 5.1; the offsets the game's code uses: bBlockingHit is bit 0 of byte 173): Time @4, Distance @8,
// Location @16, ImpactPoint @40, Normal @64, ImpactNormal @88, TraceStart @112, TraceEnd @136, PenetrationDepth @160,
// Item @168, bits @173 (bBlockingHit 1, bStartPenetrating 2). FCollisionShape: type @0 (2 = sphere), radius @4.
void note_sweep(int site, bool result, const void* hit_v, const double* s, const double* e, uint32_t channel,
                const void* shape_v) {
    const auto* hit = static_cast<const uint8_t*>(hit_v);
    float time = 1, dist = 0, pen = 0, radius = 0;
    double loc[3] = {0, 0, 0}, nrm[3] = {0, 0, 0};
    uint8_t bits = 0;
    uint32_t shape_type = 0;
    std::memcpy(&time, hit + 4, 4);
    std::memcpy(&dist, hit + 8, 4);
    std::memcpy(loc, hit + 16, 24);
    std::memcpy(nrm, hit + 88, 24);
    std::memcpy(&pen, hit + 160, 4);
    std::memcpy(&bits, hit + 173, 1);
    if (shape_v) {
        std::memcpy(&shape_type, shape_v, 4);
        std::memcpy(&radius, static_cast<const uint8_t*>(shape_v) + 4, 4);
    }
    const bool blocking = bits & 1, start_pen = (bits & 2) != 0;
    const double len = std::sqrt((e[0] - s[0]) * (e[0] - s[0]) + (e[1] - s[1]) * (e[1] - s[1]) +
                                 (e[2] - s[2]) * (e[2] - s[2]));
    std::lock_guard lock(g_sweep_mtx);
    SiteStats& st = g_stats[site];
    ++st.calls;
    st.len_sum += len;
    if (blocking) {
        ++st.blocking;
        st.time_sum += time;
        st.time_min = std::min(st.time_min, time);
    }
    if (start_pen) ++st.start_pen;
    // Log 190020 settled the camera question: no per-call lines any more (0.2.13), the totals stay every 10 s.
    constexpr uint64_t kLinesPerSite = 0;
    const bool want = st.lines < kLinesPerSite;
    if (want && g_lines_total < 400) {
        ++st.lines;
        ++g_lines_total;
        MLR_LOGI(kTag, "SWEEP %s #%llu ch=%u shape %u r=%.1f start(%.1f %.1f %.1f) end(%.1f %.1f %.1f) len=%.1f -> "
                 "ret=%d blocking=%d startpen=%d time=%.4f dist=%.1f loc(%.1f %.1f %.1f) impactN(%.3f %.3f %.3f) "
                 "pen=%.2f | fpcr=0x%llx tid=%ld", kSweepSites[site].name, static_cast<unsigned long long>(st.calls),
                 channel & 0xFF, shape_type & 0xFF, radius, s[0], s[1], s[2], e[0], e[1], e[2], len, result ? 1 : 0,
                 blocking ? 1 : 0, start_pen ? 1 : 0, time, dist, loc[0], loc[1], loc[2], nrm[0], nrm[1], nrm[2], pen,
                 static_cast<unsigned long long>(read_fpcr()), static_cast<long>(syscall(SYS_gettid)));
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_last_summary >= std::chrono::seconds(10)) {
        g_last_summary = now;
        std::string line;
        char b[200];
        for (int i = 0; i < kSites; ++i) {
            const SiteStats& t = g_stats[i];
            if (!t.calls) continue;
            std::snprintf(b, sizeof(b), " | %s calls %llu blocking %llu (%.0f%%) startpen %llu mean len %.1f mean hit "
                          "time %.3f min %.3f", kSweepSites[i].name, static_cast<unsigned long long>(t.calls),
                          static_cast<unsigned long long>(t.blocking), 100.0 * static_cast<double>(t.blocking) /
                          static_cast<double>(t.calls), static_cast<unsigned long long>(t.start_pen),
                          t.len_sum / static_cast<double>(t.calls),
                          t.blocking ? t.time_sum / static_cast<double>(t.blocking) : 1.0, t.time_min);
            line += b;
        }
        MLR_LOGI(kTag, "SWEEP totals%s | fpcr=0x%llx", line.c_str(), static_cast<unsigned long long>(read_fpcr()));
    }
}

template <int K>
bool sweep_wrapper(const void* world, void* hit, const double* start, const double* end, const double* rot,
                   uint32_t channel, const void* shape, const void* params, const void* response) {
    const bool r = g_sweep(world, hit, start, end, rot, channel, shape, params, response);
    if (hit && start && end) note_sweep(K, r, hit, start, end, channel, shape);
    return r;
}
using WrapperFn = bool (*)(const void*, void*, const double*, const double*, const double*, uint32_t, const void*,
                           const void*, const void*);
constexpr WrapperFn kWrappers[kSites] = {&sweep_wrapper<0>, &sweep_wrapper<1>, &sweep_wrapper<2>};
static_assert(sizeof(kWrappers) / sizeof(kWrappers[0]) == kSites);

uint32_t bl_word(uint64_t from, uint64_t to) {
    return 0x94000000u | (static_cast<uint32_t>((static_cast<int64_t>(to) - static_cast<int64_t>(from)) >> 2) &
                          0x03FFFFFFu);
}

// Each site's BL goes to a 16-byte stub near the image ("ldr x16, #8; br x16; .quad wrapper"): x30 still points
// after the site, so the wrapper returns there. The stubs page is W^X: written, then read + execute.
void install_sweep_trace(loader::LoadedImage* img) {
#if defined(__aarch64__)
#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
    if (!img) return;
    const auto base = static_cast<uintptr_t>(img->base);
    auto* fn = img->vm_to_host(kSweepSingleByChannel);
    if (!fn) {
        MLR_LOGW(kTag, "SWEEP trace: 0x%llx is not in the image; not installed",
                 static_cast<unsigned long long>(kSweepSingleByChannel));
        return;
    }
    uintptr_t lo = ~uintptr_t{0}, hi = 0;
    uintptr_t host[kSites];
    for (int i = 0; i < kSites; ++i) {
        host[i] = reinterpret_cast<uintptr_t>(img->vm_to_host(kSweepSites[i].vm));
        if (!host[i]) {
            MLR_LOGW(kTag, "SWEEP trace: site 0x%llx is not in the image; not installed",
                     static_cast<unsigned long long>(kSweepSites[i].vm));
            return;
        }
        lo = std::min(lo, host[i]);
        hi = std::max(hi, host[i]);
    }
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);
    auto in_range = [&](uintptr_t p) {
        return static_cast<intptr_t>(hi - p) < kRange && static_cast<intptr_t>(p + page - lo) < kRange;
    };
    uint32_t* pool = nullptr;
    for (int k = 2; k <= 120 && !pool; ++k) {
        const uintptr_t want = (img->span_start - static_cast<uintptr_t>(k) * (1u << 20)) & ~(page - 1);
        if (!in_range(want)) break;
        void* p = mmap(reinterpret_cast<void*>(want), page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if (in_range(reinterpret_cast<uintptr_t>(p))) {
            pool = static_cast<uint32_t*>(p);
        } else {
            munmap(p, page);
        }
    }
    if (!pool) {
        MLR_LOGW(kTag, "SWEEP trace: no free page within branch range of the spring arm code; not installed");
        return;
    }
    std::vector<game::VerifiedInsnPatch> patches;
    for (int i = 0; i < kSites; ++i) {
        uint32_t* stub = pool + 4 * i;
        stub[0] = 0x58000050u;  // ldr x16, #8
        stub[1] = 0xD61F0200u;  // br x16
        const auto target = reinterpret_cast<uint64_t>(kWrappers[i]);
        std::memcpy(stub + 2, &target, 8);
        patches.push_back({kSweepSites[i].name, host[i] - base, bl_word(kSweepSites[i].vm, kSweepSingleByChannel),
                           bl_word(host[i], reinterpret_cast<uint64_t>(stub))});
    }
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(pool + 4 * kSites));
    if (mprotect(pool, page, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGW(kTag, "SWEEP trace: making the stubs executable failed (errno %d); not installed", errno);
        munmap(pool, page);
        return;
    }
    g_sweep = reinterpret_cast<SweepFn>(fn);
    g_last_summary = std::chrono::steady_clock::now();
    if (!game::apply_patch_group(base, patches.data(), patches.size(), "palworld_springarm_sweep_trace")) {
        MLR_LOGW(kTag, "SWEEP trace: the spring arm calls are not where this build has them (see above); not "
                 "installed, the game runs unchanged");
        return;
    }
    MLR_LOGI(kTag, "SWEEP trace: %d spring arm probe calls of UWorld::SweepSingleByChannel are logged (SWEEP lines; "
             "main thread fpcr=0x%llx)", kSites, static_cast<unsigned long long>(read_fpcr()));
#else
    (void)img;
#endif
}

// --- Cull volume trace (0.2.13) ---------------------------------------------------------------------------------------
// Palworld hides primitives per camera through its cull volumes (FPalCullViewExtension -> virtual
// APalCullVolumeBase::ShouldHidePrimitivesForCamera(const FVector& CameraLocation)). The base returns false; the only
// override, APalCullVolume_VisibleOnlyInside's, hides the volume's registered primitives unless the camera is strictly
// inside the volume's box (min @0x2d0, max @0x2e8, three doubles each; a NaN coordinate hides). The override is a leaf
// of 24 instructions without PC-relative ones: its first word becomes a branch to a stub, and the wrapper computes the
// same answer from the same fields (the game's code after the first word never runs) and logs it: the first calls of
// every volume, each change of a volume's answer, and the totals every 10 s.
constexpr uint64_t kVisibleOnlyInsideHide = 0x10337f174ULL;  // its first word: ldr d0, [x1]
constexpr uint32_t kVisibleOnlyInsideFirst = 0xFD400020u;
constexpr int kMaxVolumes = 64;
struct VolumeStats {
    const void* self = nullptr;
    uint64_t calls = 0, hides = 0, lines = 0;
    int last = -1;
};
std::mutex g_cull_mtx;
VolumeStats g_volumes[kMaxVolumes];
uint64_t g_cull_calls = 0, g_cull_hides = 0, g_cull_lines = 0, g_cull_untracked = 0;
std::chrono::steady_clock::time_point g_cull_summary;

bool visible_only_inside_hide(const void* self_v, const double* cam) {
    const auto* self = static_cast<const uint8_t*>(self_v);
    double mn[3], mx[3];
    std::memcpy(mn, self + 0x2d0, 24);
    std::memcpy(mx, self + 0x2e8, 24);
    const bool inside = cam[0] > mn[0] && cam[0] < mx[0] && cam[1] > mn[1] && cam[1] < mx[1] && cam[2] > mn[2] &&
                        cam[2] < mx[2];
    const bool hide = !inside;
    std::lock_guard lock(g_cull_mtx);
    ++g_cull_calls;
    if (hide) ++g_cull_hides;
    VolumeStats* v = nullptr;
    for (VolumeStats& s : g_volumes) {
        if (s.self == self_v || !s.self) {
            if (!s.self) s.self = self_v;
            v = &s;
            break;
        }
    }
    if (v) {
        ++v->calls;
        if (hide) ++v->hides;
        const bool changed = v->last != static_cast<int>(hide);
        if ((v->lines < 3 || changed) && g_cull_lines < 300) {
            ++v->lines;
            ++g_cull_lines;
            MLR_LOGI(kTag, "CULLVOL VisibleOnlyInside %p call %llu: camera (%.1f %.1f %.1f) box min (%.1f %.1f %.1f) max "
                     "(%.1f %.1f %.1f) -> %s%s", self_v, static_cast<unsigned long long>(v->calls), cam[0], cam[1],
                     cam[2], mn[0], mn[1], mn[2], mx[0], mx[1], mx[2], hide ? "HIDE its primitives" : "show",
                     changed && v->last >= 0 ? " (changed)" : "");
        }
        v->last = hide ? 1 : 0;
    } else {
        ++g_cull_untracked;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_cull_summary >= std::chrono::seconds(10)) {
        g_cull_summary = now;
        int n = 0, hiding = 0;
        for (const VolumeStats& s : g_volumes) {
            if (!s.self) continue;
            ++n;
            hiding += s.last == 1;
        }
        MLR_LOGI(kTag, "CULLVOL totals: %llu calls, %llu hide | %d volumes seen, %d hiding at their last call, %llu calls "
                 "of volumes past the first %d", static_cast<unsigned long long>(g_cull_calls),
                 static_cast<unsigned long long>(g_cull_hides), n, hiding,
                 static_cast<unsigned long long>(g_cull_untracked), kMaxVolumes);
    }
    return hide;
}

uint32_t b_word(uint64_t from, uint64_t to) {
    return 0x14000000u | (static_cast<uint32_t>((static_cast<int64_t>(to) - static_cast<int64_t>(from)) >> 2) &
                          0x03FFFFFFu);
}

void install_cull_trace(loader::LoadedImage* img) {
#if defined(__aarch64__)
    if (!img) return;
    const auto base = static_cast<uintptr_t>(img->base);
    const auto site = reinterpret_cast<uintptr_t>(img->vm_to_host(kVisibleOnlyInsideHide));
    if (!site) {
        MLR_LOGW(kTag, "CULLVOL trace: 0x%llx is not in the image; not installed",
                 static_cast<unsigned long long>(kVisibleOnlyInsideHide));
        return;
    }
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);
    auto in_range = [&](uintptr_t p) {
        const intptr_t d = static_cast<intptr_t>(p) - static_cast<intptr_t>(site);
        return d > -kRange && d < kRange;
    };
    uint32_t* pool = nullptr;
    for (int k = 2; k <= 120 && !pool; ++k) {
        const uintptr_t want = (img->span_start - static_cast<uintptr_t>(k) * (1u << 20)) & ~(page - 1);
        if (!in_range(want)) break;
        void* p = mmap(reinterpret_cast<void*>(want), page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if (in_range(reinterpret_cast<uintptr_t>(p))) {
            pool = static_cast<uint32_t*>(p);
        } else {
            munmap(p, page);
        }
    }
    if (!pool) {
        MLR_LOGW(kTag, "CULLVOL trace: no free page within branch range of the cull volume code; not installed");
        return;
    }
    pool[0] = 0x58000050u;  // ldr x16, #8
    pool[1] = 0xD61F0200u;  // br x16
    const auto target = reinterpret_cast<uint64_t>(&visible_only_inside_hide);
    std::memcpy(pool + 2, &target, 8);
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(pool + 4));
    if (mprotect(pool, page, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGW(kTag, "CULLVOL trace: making the stub executable failed (errno %d); not installed", errno);
        munmap(pool, page);
        return;
    }
    g_cull_summary = std::chrono::steady_clock::now();
    const game::VerifiedInsnPatch patch{"VisibleOnlyInside::ShouldHidePrimitivesForCamera", site - base,
                                        kVisibleOnlyInsideFirst, b_word(site, reinterpret_cast<uint64_t>(pool))};
    if (!game::apply_patch_group(base, &patch, 1, "palworld_cull_volume_trace")) {
        MLR_LOGW(kTag, "CULLVOL trace: the function is not where this build has it (see above); not installed");
        munmap(pool, page);
        return;
    }
    MLR_LOGI(kTag, "CULLVOL trace: APalCullVolume_VisibleOnlyInside::ShouldHidePrimitivesForCamera is logged (CULLVOL "
             "lines; same answer as the game's code)");
#else
    (void)img;
#endif
}

// --- Console command trace (0.2.66) -----------------------------------------------------------------------------------
// 2026-12-09: "the view distance setting does nothing, the far landscape is always drawn" (0.2.64; on Windows the same
// spot at Low shows grey sky past the near hills). What the game does with the setting (binary of log 213605):
// UPalUtility::ApplyMainWorld5HLODLoadingRange reads FPalOptionGraphicsSettings::ViewDistanceQuality (+0x34, clamped to
// 0..3) and sets the World Partition grids' ranges through console commands,
// "wp.Runtime.OverrideRuntimeSpatialHashLoadingRange -grid=%d -range=%d" and
// "wp.Runtime.OverrideUnloadingRangeOfHOLDCells -grid=%d -range=%d", sent with
// UKismetSystemLibrary::ExecuteConsoleCommand -> APlayerController::ConsoleCommand (or UEngine::Exec without a player
// controller). Every command the game sends that way is logged (CONCMD lines): the command, whether a player
// controller was given, the thread. Then the game's function runs unchanged: its first word (sub sp, sp, #0x40) is
// replaced by a branch to a stub; the wrapper logs and calls a trampoline that runs that word and jumps back.
constexpr uint64_t kExecuteConsoleCommand = 0x106127b8cULL;  // UKismetSystemLibrary::ExecuteConsoleCommand(
                                                             // const UObject*, const FString&, APlayerController*)
constexpr uint32_t kExecuteConsoleCommandFirst = 0xD10103FFu;  // sub sp, sp, #0x40
constexpr uint64_t kMaxConcmdLines = 2000;

using ExecCmdFn = void (*)(const void* ctx, const void* cmd, const void* pc);
ExecCmdFn g_exec_cmd_orig = nullptr;  // the trampoline
std::atomic<uint64_t> g_concmd_calls{0};

// FString on the Mac: TCHAR* data (UTF-16), int32 num (with the terminator), int32 max.
std::string fstring_utf8(const void* fs) {
    std::string out;
    if (!fs) return out;
    const char16_t* data = nullptr;
    int32_t num = 0;
    std::memcpy(&data, fs, sizeof(data));
    std::memcpy(&num, static_cast<const uint8_t*>(fs) + 8, 4);
    if (!data || num <= 0 || num > 4096) return out;
    for (int32_t i = 0; i < num && data[i]; ++i) {
        const char16_t c = data[i];
        if (c < 0x80) {
            out += static_cast<char>(c);
        } else if (c < 0x800) {
            out += static_cast<char>(0xC0 | (c >> 6));
            out += static_cast<char>(0x80 | (c & 0x3F));
        } else {
            out += static_cast<char>(0xE0 | (c >> 12));
            out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (c & 0x3F));
        }
    }
    return out;
}

// Far range test (0.3.3). The game keeps its HLOD grids loaded to 2-12 km whatever the view distance setting is
// (ApplyMainWorld5HLODLoadingRange: grids 5-8, 12, 13), so far rock and building proxies are always drawn; the player
// asked for them to go. <log dir>/machlator_pal_far_range.txt holds one number, the largest loading range in cm: a
// "wp.Runtime.OverrideRuntimeSpatialHashLoadingRange -grid=N -range=R" with R above it is sent with that number
// instead (logged). Without the file the game's commands pass unchanged.
std::atomic<int64_t> g_far_range_cap{0};

struct FakeFString {
    const char16_t* data;
    int32_t num;
    int32_t max;
};

// True when `cmd` is a loading range command above the cap; `out` gets the command with the capped range.
bool capped_range_command(const std::string& cmd, int64_t cap, std::u16string* out) {
    static const char kPrefix[] = "wp.Runtime.OverrideRuntimeSpatialHashLoadingRange ";
    if (cap <= 0 || cmd.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0) return false;
    const size_t at = cmd.find("-range=");
    if (at == std::string::npos) return false;
    char* end = nullptr;
    const long long range = std::strtoll(cmd.c_str() + at + 7, &end, 10);
    if (end == cmd.c_str() + at + 7 || range <= cap) return false;
    const std::string changed = cmd.substr(0, at + 7) + std::to_string(cap) + std::string(end);
    out->assign(changed.begin(), changed.end());  // ASCII only
    return true;
}

// --- Live settings (0.3.4): the launcher's in-game panel -> the engine's console ----------------------------------------
// The player asked for view distance and LOD sliders that work while the game runs. The panel calls
// GameProfile::var_set; the profile queues console commands, and the game thread sends them through the game's own
// UKismetSystemLibrary::ExecuteConsoleCommand (the trampoline, so they are not logged as the game's) from the sky
// creator's per-frame LerpWeatherSettings call, whose actor is the world context.
//   group "ue",  name = a console variable ("r.ViewDistanceScale"): "<name> <value>"
//   group "pal", name "far_range_cm": the cap of the HLOD loading ranges (0 = the game's own); the grids the game
//   has set are sent again with min(the game's range, the cap).
std::mutex g_live_mu;
std::vector<std::string> g_live_pending;        // commands for the game thread
std::vector<std::pair<int, int64_t>> g_game_ranges;  // grid -> the loading range the game last asked for
std::atomic<bool> g_live_ready{false};          // the game thread pump has run at least once

void note_game_range(const std::string& cmd) {
    static const char kPrefix[] = "wp.Runtime.OverrideRuntimeSpatialHashLoadingRange ";
    if (cmd.compare(0, sizeof(kPrefix) - 1, kPrefix) != 0) return;
    const size_t g = cmd.find("-grid="), r = cmd.find("-range=");
    if (g == std::string::npos || r == std::string::npos) return;
    const int grid = std::atoi(cmd.c_str() + g + 6);
    const int64_t range = std::strtoll(cmd.c_str() + r + 7, nullptr, 10);
    std::lock_guard<std::mutex> lock(g_live_mu);
    for (auto& e : g_game_ranges) {
        if (e.first == grid) {
            e.second = range;
            return;
        }
    }
    g_game_ranges.emplace_back(grid, range);
}

// Game thread, once a frame: sends the queued commands with `ctx` (an actor of the world) as the world context.
void pump_live_commands(const void* ctx) {
    g_live_ready.store(true, std::memory_order_relaxed);
    if (!g_exec_cmd_orig) return;
    std::vector<std::string> run;
    {
        std::lock_guard<std::mutex> lock(g_live_mu);
        run.swap(g_live_pending);
    }
    for (const std::string& c : run) {
        const std::u16string w(c.begin(), c.end());  // ASCII only
        const FakeFString fs{w.c_str(), static_cast<int32_t>(w.size() + 1), static_cast<int32_t>(w.size() + 1)};
        MLR_LOGI(kTag, "Live setting: '%s'", c.c_str());
        g_exec_cmd_orig(ctx, &fs, nullptr);
    }
}

bool live_set(const char* group, const char* name, float value) {
    if (!group || !name) return false;
    if (std::strcmp(group, "ue") == 0) {
        for (const char* p = name; *p; ++p) {
            if (!(std::isalnum(static_cast<unsigned char>(*p)) || *p == '.' || *p == '_')) return false;
        }
        char b[160];
        std::snprintf(b, sizeof b, "%s %g", name, static_cast<double>(value));
        std::lock_guard<std::mutex> lock(g_live_mu);
        g_live_pending.emplace_back(b);
        return true;
    }
    if (std::strcmp(group, "pal") == 0 && std::strcmp(name, "far_range_cm") == 0) {
        const int64_t cap = value >= 10000.f ? static_cast<int64_t>(value) : 0;
        g_far_range_cap.store(cap, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(g_live_mu);
        for (const auto& e : g_game_ranges) {
            const int64_t range = cap > 0 && e.second > cap ? cap : e.second;
            g_live_pending.push_back("wp.Runtime.OverrideRuntimeSpatialHashLoadingRange -grid=" +
                                     std::to_string(e.first) + " -range=" + std::to_string(range));
        }
        return true;
    }
    return false;
}

// Map object draw distance (0.3.5). With the far world pieces cut, small objects stay drawn in the sky where the far
// land was (the player's screenshot, red and grey dots): candidates are the imposter chunks, whose instances are culled
// at UPalOptionSubsystem::GetMapObjectDrawDistanceOptionValue(type) metres
// (APalStaticMeshImposterChunk::OnChangeGraphicsSettings -> SetCullDistances(v * 100, v * 100); 0 = never culled).
// The value the game gets is logged (MAPOBJ lines); live setting "pal" / "map_object_distance_m" replaces it (0 = the
// game's own). It takes effect when the game next applies its graphics settings (start, or a change in its menu).
constexpr uint64_t kMapObjectDistance = 0x1036f72f0ULL;
constexpr uint32_t kMapObjectDistanceFirst = 0xD103C3FFu;  // sub sp, sp, #0xf0
using MapObjectDistanceFn = int (*)(const void* self, uint32_t type);
MapObjectDistanceFn g_map_object_distance = nullptr;
std::atomic<int> g_map_object_override{0};
std::atomic<int> g_map_object_lines{0};

int map_object_distance_hook(const void* self, uint32_t type) {
    const int game = g_map_object_distance(self, type);
    const int ours = g_map_object_override.load(std::memory_order_relaxed);
    if (g_map_object_lines.fetch_add(1, std::memory_order_relaxed) < 40) {
        MLR_LOGI(kTag, "MAPOBJ draw distance: type %u -> %d m from the game%s", type & 0xFF, game,
                 ours > 0 ? " (replaced by the live setting)" : "");
    }
    return ours > 0 ? ours : game;
}

void execute_console_command_hook(const void* ctx, const void* cmd, const void* pc) {
    note_game_range(fstring_utf8(cmd));
    std::u16string capped;
    if (const int64_t cap = g_far_range_cap.load(std::memory_order_relaxed);
        cap > 0 && capped_range_command(fstring_utf8(cmd), cap, &capped)) {
        MLR_LOGI(kTag, "CONCMD far range cap: '%s' -> range %lld", fstring_utf8(cmd).c_str(),
                 static_cast<long long>(cap));
        const FakeFString fs{capped.c_str(), static_cast<int32_t>(capped.size() + 1),
                             static_cast<int32_t>(capped.size() + 1)};
        g_exec_cmd_orig(ctx, &fs, pc);
        return;
    }
    const uint64_t n = g_concmd_calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= kMaxConcmdLines) {
        MLR_LOGI(kTag, "CONCMD #%llu '%s' (player controller %s, tid %ld)", static_cast<unsigned long long>(n),
                 fstring_utf8(cmd).c_str(), pc ? "given" : "from the world", static_cast<long>(syscall(SYS_gettid)));
    } else if (n == kMaxConcmdLines + 1) {
        MLR_LOGI(kTag, "CONCMD: more than %llu commands; the rest are not logged",
                 static_cast<unsigned long long>(kMaxConcmdLines));
    }
    g_exec_cmd_orig(ctx, cmd, pc);
}

// Entry hook: the function's first word (position-independent, checked before the write) becomes a branch to a stub
// near the image; the stub jumps to `hook`. Returns the trampoline (the replaced word, then a jump to the second word),
// through which the hook calls the game's function unchanged; nullptr when not installed (logged).
void* install_entry_hook(loader::LoadedImage* img, uint64_t vm, uint32_t first_word, const void* hook,
                         const char* what, const char* group) {
#if defined(__aarch64__)
    if (!img) return nullptr;
    const auto base = static_cast<uintptr_t>(img->base);
    const auto site = reinterpret_cast<uintptr_t>(img->vm_to_host(vm));
    if (!site) {
        MLR_LOGW(kTag, "%s: 0x%llx is not in the image; not hooked", what, static_cast<unsigned long long>(vm));
        return nullptr;
    }
    const uintptr_t page = static_cast<uintptr_t>(getpagesize());
    constexpr intptr_t kRange = (128ll << 20) - (1 << 20);
    auto in_range = [&](uintptr_t p) {
        const intptr_t d = static_cast<intptr_t>(p) - static_cast<intptr_t>(site);
        return d > -kRange && d < kRange;
    };
    uint32_t* pool = nullptr;
    for (int k = 2; k <= 120 && !pool; ++k) {
        const uintptr_t want = (img->span_start - static_cast<uintptr_t>(k) * (1u << 20)) & ~(page - 1);
        if (!in_range(want)) break;
        void* p = mmap(reinterpret_cast<void*>(want), page, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (p == MAP_FAILED) continue;
        if (in_range(reinterpret_cast<uintptr_t>(p))) {
            pool = static_cast<uint32_t*>(p);
        } else {
            munmap(p, page);
        }
    }
    if (!pool) {
        MLR_LOGW(kTag, "%s: no free page within branch range; not hooked", what);
        return nullptr;
    }
    // pool[0..3]: the hook stub (ldr x16, #8; br x16; .quad hook).
    pool[0] = 0x58000050u;
    pool[1] = 0xD61F0200u;
    const auto target = reinterpret_cast<uint64_t>(hook);
    std::memcpy(pool + 2, &target, 8);
    // pool[4..8]: the trampoline (the replaced word; ldr x16, #8; br x16; .quad site + 4).
    pool[4] = first_word;
    pool[5] = 0x58000050u;
    pool[6] = 0xD61F0200u;
    const uint64_t back = site + 4;
    std::memcpy(pool + 7, &back, 8);
    __builtin___clear_cache(reinterpret_cast<char*>(pool), reinterpret_cast<char*>(pool + 9));
    if (mprotect(pool, page, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGW(kTag, "%s: making the stub executable failed (errno %d); not hooked", what, errno);
        munmap(pool, page);
        return nullptr;
    }
    const game::VerifiedInsnPatch patch{what, site - base, first_word, b_word(site, reinterpret_cast<uint64_t>(pool))};
    if (!game::apply_patch_group(base, &patch, 1, group)) {
        MLR_LOGW(kTag, "%s: the function is not where this build has it (see above); not hooked", what);
        munmap(pool, page);
        return nullptr;
    }
    return pool + 4;
#else
    (void)img, (void)vm, (void)first_word, (void)hook, (void)what, (void)group;
    return nullptr;
#endif
}

void install_concmd_trace(loader::LoadedImage* img) {
    void* t = install_entry_hook(img, kExecuteConsoleCommand, kExecuteConsoleCommandFirst,
                                 reinterpret_cast<const void*>(&execute_console_command_hook),
                                 "UKismetSystemLibrary::ExecuteConsoleCommand", "palworld_console_command_trace");
    if (void* m = install_entry_hook(img, kMapObjectDistance, kMapObjectDistanceFirst,
                                     reinterpret_cast<const void*>(&map_object_distance_hook),
                                     "UPalOptionSubsystem::GetMapObjectDrawDistanceOptionValue",
                                     "palworld_map_object_distance")) {
        g_map_object_distance = reinterpret_cast<MapObjectDistanceFn>(m);
    }
    if (!t) return;
    g_exec_cmd_orig = reinterpret_cast<ExecCmdFn>(t);
    MLR_LOGI(kTag, "CONCMD trace: console commands the game sends through UKismetSystemLibrary::ExecuteConsoleCommand "
             "are logged (CONCMD lines, first %llu)", static_cast<unsigned long long>(kMaxConcmdLines));
}

// --- Fog trace (0.2.70) -----------------------------------------------------------------------------------------------
// 2026-12-09: the Windows build of the same version, run on Android, shows thick haze at the eagle statue; ours is clear.
// The fog shader is right (PROBECB: the FogStruct the game uploads gives density ~1e-5 and the shader's result matches
// it), so the weak fog comes from the game's side. APPSkyCreator (Pocketpair's copy of the SkyCreator plugin) sets the
// UExponentialHeightFogComponent from its weather: LerpExponentialHeightFogSettings(A, B, alpha) blends two weather
// presets, SetExponentialHeightFogSettings(S) copies one; both write the component directly. Logged (FOG lines): the
// settings the game passes (density, falloff, max opacity, start distance, inscattering colour, volumetric extinction)
// and alpha, when they change; and every UExponentialHeightFogComponent::SetFogDensity value with its caller.
constexpr uint64_t kSkySetFog = 0x1018de734ULL;   // APPSkyCreator::SetExponentialHeightFogSettings(Settings) (x1 = &S)
constexpr uint64_t kSkyLerpFog = 0x1018dfef4ULL;  // APPSkyCreator::LerpExponentialHeightFogSettings(A, B, float)
constexpr uint32_t kSkyFogFirst = 0xF9416C08u;    // ldr x8, [x0, #0x2d8] (both)
constexpr uint64_t kSetFogDensity = 0x105df2b98ULL;  // UExponentialHeightFogComponent::SetFogDensity(float)
constexpr uint32_t kSetFogDensityFirst = 0xBD42A001u;  // ldr s1, [x0, #0x2a0]
constexpr int kMaxFogLines = 400;

using SkySetFogFn = void (*)(void* self, const float* s);
using SkyLerpFogFn = void (*)(void* self, const float* a, const float* b, float alpha);
using SetDensityFn = void (*)(void* comp, float v);
SkySetFogFn g_sky_set_fog = nullptr;
SkyLerpFogFn g_sky_lerp_fog = nullptr;
SetDensityFn g_set_density = nullptr;
std::mutex g_fog_mu;
int g_fog_lines = 0;
float g_last_set[25] = {};
float g_last_lerp[3] = {-1.f, -1.f, -1.f};  // A density, B density, alpha
uint64_t g_density_seen[32][2] = {};        // caller, value bits
int g_density_seen_n = 0;
intptr_t g_fog_slide = 0;
std::atomic<uint64_t> g_n_update{0}, g_n_lerp_weather{0}, g_n_set_fog{0}, g_n_lerp_fog{0}, g_n_density{0};
void fog_calls_summary();

// FPPSkyCreatorExponentialHeightFogSettings (0x64 bytes, from the copy in SetExponentialHeightFogSettings): 0 density,
// 1 height falloff, 2..5 inscattering colour, 6 start distance, 7 max opacity, 8 (component +0x2ac), 9 directional
// exponent, 10 directional start, 11..14 directional colour, 15 volumetric scattering distribution, 16..19 albedo,
// 20..23 emissive, 24 volumetric extinction scale.
std::string fog_settings_text(const float* s) {
    char b[320];
    std::snprintf(b, sizeof b, "density %.5g falloff %.5g maxop %.3g start %.6g inscat (%.3g %.3g %.3g %.3g) dir exp "
                  "%.3g start %.6g col (%.3g %.3g %.3g) vol extinction %.3g albedo (%.3g %.3g %.3g) +0x20 %.5g",
                  s[0], s[1], s[7], s[6], s[2], s[3], s[4], s[5], s[9], s[10], s[11], s[12], s[13], s[24], s[16],
                  s[17], s[18], s[8]);
    return b;
}

void sky_set_fog_hook(void* self, const float* s) {
    {
        std::lock_guard<std::mutex> lock(g_fog_mu);
        if (s && g_fog_lines < kMaxFogLines && std::memcmp(s, g_last_set, sizeof g_last_set) != 0) {
            std::memcpy(g_last_set, s, sizeof g_last_set);
            ++g_fog_lines;
            MLR_LOGI(kTag, "FOG set %p: %s", self, fog_settings_text(s).c_str());
        }
    }
    g_n_set_fog.fetch_add(1, std::memory_order_relaxed);
    fog_calls_summary();
    g_sky_set_fog(self, s);
}

void sky_lerp_fog_hook(void* self, const float* a, const float* b, float alpha) {
    {
        std::lock_guard<std::mutex> lock(g_fog_mu);
        if (a && b && g_fog_lines < kMaxFogLines &&
            (a[0] != g_last_lerp[0] || b[0] != g_last_lerp[1] || std::fabs(alpha - g_last_lerp[2]) >= 0.05f)) {
            g_last_lerp[0] = a[0];
            g_last_lerp[1] = b[0];
            g_last_lerp[2] = alpha;
            g_fog_lines += 3;
            MLR_LOGI(kTag, "FOG lerp %p alpha %.3f", self, alpha);
            MLR_LOGI(kTag, "FOG lerp   A: %s", fog_settings_text(a).c_str());
            MLR_LOGI(kTag, "FOG lerp   B: %s", fog_settings_text(b).c_str());
        }
    }
    g_n_lerp_fog.fetch_add(1, std::memory_order_relaxed);
    fog_calls_summary();
    g_sky_lerp_fog(self, a, b, alpha);
}

void set_fog_density_hook(void* comp, float v) {
    const auto caller = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
    {
        std::lock_guard<std::mutex> lock(g_fog_mu);
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        const uint64_t vm = static_cast<uint64_t>(caller - g_fog_slide);
        bool seen = false;
        for (int i = 0; i < g_density_seen_n && !seen; ++i) {
            seen = g_density_seen[i][0] == vm && g_density_seen[i][1] == bits;
        }
        if (!seen && g_fog_lines < kMaxFogLines) {
            if (g_density_seen_n < 32) {
                g_density_seen[g_density_seen_n][0] = vm;
                g_density_seen[g_density_seen_n][1] = bits;
                ++g_density_seen_n;
            }
            ++g_fog_lines;
            MLR_LOGI(kTag, "FOG SetFogDensity(%p, %.6g) from 0x%llx (was %.6g)", comp, v,
                     static_cast<unsigned long long>(vm),
                     comp ? *reinterpret_cast<const float*>(static_cast<const uint8_t*>(comp) + 0x2a0) : 0.f);
        }
    }
    g_n_density.fetch_add(1, std::memory_order_relaxed);
    fog_calls_summary();
    g_set_density(comp, v);
}

// "The fog is the same all day and night" (the user, 2026-12-09): is the sky creator's weather running at all?
// UpdateSettings (per tick, assumed) and LerpWeatherSettings(A, B, alpha) are counted; a FOG calls line every 10 s
// gives the counts of all hooked functions and the last weather alpha.
constexpr uint64_t kSkyUpdateSettings = 0x1018e2588ULL;  // APPSkyCreator::UpdateSettings()
constexpr uint32_t kSkyUpdateSettingsFirst = 0xA9BC5FF8u;  // stp x24, x23, [sp, #-0x40]!
constexpr uint64_t kSkyLerpWeather = 0x1018e04ecULL;  // APPSkyCreator::LerpWeatherSettings(A, B, float) (x1, x2 = &A, &B)
constexpr uint32_t kSkyLerpWeatherFirst = 0x6DBB23E9u;  // stp d9, d8, [sp, #-0x50]!
using SkyUpdateFn = void (*)(void* self);
using SkyLerpWeatherFn = void (*)(void* self, const void* a, const void* b, float alpha);
SkyUpdateFn g_sky_update = nullptr;
SkyLerpWeatherFn g_sky_lerp_weather = nullptr;
std::atomic<uint32_t> g_last_weather_alpha{0};
std::atomic<int64_t> g_fog_summary_ns{0};

void fog_calls_summary() {
    const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    int64_t last = g_fog_summary_ns.load(std::memory_order_relaxed);
    if (now - last < 10'000'000'000LL || !g_fog_summary_ns.compare_exchange_strong(last, now)) return;
    float alpha = 0.f;
    const uint32_t bits = g_last_weather_alpha.load(std::memory_order_relaxed);
    std::memcpy(&alpha, &bits, 4);
    MLR_LOGI(kTag, "FOG calls so far: UpdateSettings %llu, LerpWeatherSettings %llu (last alpha %.3f), "
             "SetExponentialHeightFogSettings %llu, LerpExponentialHeightFogSettings %llu, SetFogDensity %llu",
             static_cast<unsigned long long>(g_n_update.load()), static_cast<unsigned long long>(g_n_lerp_weather.load()),
             alpha, static_cast<unsigned long long>(g_n_set_fog.load()),
             static_cast<unsigned long long>(g_n_lerp_fog.load()), static_cast<unsigned long long>(g_n_density.load()));
}

void sky_update_hook(void* self) {
    if (g_n_update.fetch_add(1, std::memory_order_relaxed) == 0) {
        MLR_LOGI(kTag, "FOG first APPSkyCreator::UpdateSettings (%p)", self);
    }
    fog_calls_summary();
    g_sky_update(self);
}

void sky_lerp_weather_hook(void* self, const void* a, const void* b, float alpha) {
    uint32_t bits = 0;
    std::memcpy(&bits, &alpha, 4);
    const uint32_t prev = g_last_weather_alpha.exchange(bits, std::memory_order_relaxed);
    float pa = 0.f;
    std::memcpy(&pa, &prev, 4);
    static std::atomic<int> lines{0};
    if ((g_n_lerp_weather.fetch_add(1, std::memory_order_relaxed) == 0 || std::fabs(pa - alpha) >= 0.1f) &&
        lines.fetch_add(1, std::memory_order_relaxed) < 200) {
        MLR_LOGI(kTag, "FOG LerpWeatherSettings %p A %p B %p alpha %.3f", self, a, b, alpha);
    }
    fog_calls_summary();
    pump_live_commands(self);
    g_sky_lerp_weather(self, a, b, alpha);
}

// 0.2.75: frame probes show the FogStruct the renderer uses stays at density 0.01 / falloff 0.35 / start 10000 /
// max opacity 1 while the sky creator's component and the master fog actor's (set from
// UPalPostProcessHeightFogWorldSubsystem::BlendAndApplyFog, 0x1037a5fe8) get new values every frame. Which component
// is in the scene, and is it re-added after a change? FScene::AddExponentialHeightFog / RemoveExponentialHeightFog
// are logged with the component's values (FOG scene lines).
constexpr uint64_t kSceneAddFog = 0x104ed7e48ULL;     // FScene::AddExponentialHeightFog(UExponentialHeightFogComponent*)
constexpr uint32_t kSceneAddFogFirst = 0xD10703FFu;   // sub sp, sp, #0x1c0
constexpr uint64_t kSceneRemoveFog = 0x104ed8254ULL;  // FScene::RemoveExponentialHeightFog(...)
constexpr uint32_t kSceneRemoveFogFirst = 0xD10103FFu;  // sub sp, sp, #0x40
using SceneFogFn = void (*)(void* scene, void* comp);
SceneFogFn g_scene_add_fog = nullptr;
SceneFogFn g_scene_remove_fog = nullptr;
std::atomic<uint64_t> g_n_scene_add{0}, g_n_scene_remove{0};
std::atomic<int> g_scene_fog_lines{0};

float comp_float(const void* comp, size_t off) {
    float v = 0.f;
    std::memcpy(&v, static_cast<const uint8_t*>(comp) + off, 4);
    return v;
}

void scene_add_fog_hook(void* scene, void* comp) {
    const uint64_t n = g_n_scene_add.fetch_add(1, std::memory_order_relaxed) + 1;
    // The first 60 calls, then every 500th (a per-frame re-add would otherwise fill the log).
    if (comp && (n <= 60 || n % 500 == 0) && g_scene_fog_lines.fetch_add(1, std::memory_order_relaxed) < 300) {
        uint32_t name = 0;
        void* outer = nullptr;
        std::memcpy(&name, static_cast<const uint8_t*>(comp) + 0x18, 4);
        std::memcpy(&outer, static_cast<const uint8_t*>(comp) + 0x20, 8);
        MLR_LOGI(kTag, "FOG scene add #%llu: scene %p component %p (name index %u, outer %p): density %.5g falloff %.5g "
                 "second fog (%.5g %.5g %.5g) max opacity %.3g start %.6g (removes so far %llu)",
                 static_cast<unsigned long long>(n), scene, comp, name, outer, comp_float(comp, 0x2a0),
                 comp_float(comp, 0x2a4), comp_float(comp, 0x2a8), comp_float(comp, 0x2ac), comp_float(comp, 0x2b0),
                 comp_float(comp, 0x334), comp_float(comp, 0x338),
                 static_cast<unsigned long long>(g_n_scene_remove.load()));
    }
    g_scene_add_fog(scene, comp);
}

void scene_remove_fog_hook(void* scene, void* comp) {
    const uint64_t n = g_n_scene_remove.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n <= 60 || n % 500 == 0) && g_scene_fog_lines.fetch_add(1, std::memory_order_relaxed) < 300) {
        MLR_LOGI(kTag, "FOG scene remove #%llu: scene %p component %p", static_cast<unsigned long long>(n), scene,
                 comp);
    }
    g_scene_remove_fog(scene, comp);
}

void install_fog_trace(loader::LoadedImage* img) {
    if (!img) return;
    // LerpWeatherSettings also runs the live commands of the in-game panel on the game thread: always hooked. The
    // others only write FOG lines: a debug log.
    if (void* t = install_entry_hook(img, kSkyLerpWeather, kSkyLerpWeatherFirst,
                                     reinterpret_cast<const void*>(&sky_lerp_weather_hook),
                                     "APPSkyCreator::LerpWeatherSettings", "palworld_fog_trace_weather")) {
        g_sky_lerp_weather = reinterpret_cast<SkyLerpWeatherFn>(t);
    }
    if (min_log_level() != LogLevel::Debug) return;
    if (void* t = install_entry_hook(img, kSceneAddFog, kSceneAddFogFirst,
                                     reinterpret_cast<const void*>(&scene_add_fog_hook),
                                     "FScene::AddExponentialHeightFog", "palworld_fog_trace_scene_add")) {
        g_scene_add_fog = reinterpret_cast<SceneFogFn>(t);
    }
    if (void* t = install_entry_hook(img, kSceneRemoveFog, kSceneRemoveFogFirst,
                                     reinterpret_cast<const void*>(&scene_remove_fog_hook),
                                     "FScene::RemoveExponentialHeightFog", "palworld_fog_trace_scene_remove")) {
        g_scene_remove_fog = reinterpret_cast<SceneFogFn>(t);
    }
    if (void* t = install_entry_hook(img, kSkyUpdateSettings, kSkyUpdateSettingsFirst,
                                     reinterpret_cast<const void*>(&sky_update_hook), "APPSkyCreator::UpdateSettings",
                                     "palworld_fog_trace_update")) {
        g_sky_update = reinterpret_cast<SkyUpdateFn>(t);
    }
    g_fog_slide = static_cast<intptr_t>(img->span_start - img->min_vm);  // host = vm + this (vm_to_host)
    if (void* t = install_entry_hook(img, kSkySetFog, kSkyFogFirst, reinterpret_cast<const void*>(&sky_set_fog_hook),
                                     "APPSkyCreator::SetExponentialHeightFogSettings", "palworld_fog_trace_set")) {
        g_sky_set_fog = reinterpret_cast<SkySetFogFn>(t);
    }
    if (void* t = install_entry_hook(img, kSkyLerpFog, kSkyFogFirst, reinterpret_cast<const void*>(&sky_lerp_fog_hook),
                                     "APPSkyCreator::LerpExponentialHeightFogSettings", "palworld_fog_trace_lerp")) {
        g_sky_lerp_fog = reinterpret_cast<SkyLerpFogFn>(t);
    }
    if (void* t = install_entry_hook(img, kSetFogDensity, kSetFogDensityFirst,
                                     reinterpret_cast<const void*>(&set_fog_density_hook),
                                     "UExponentialHeightFogComponent::SetFogDensity", "palworld_fog_trace_density")) {
        g_set_density = reinterpret_cast<SetDensityFn>(t);
    }
    MLR_LOGI(kTag, "FOG trace: sky creator fog settings%s%s and SetFogDensity%s are logged (FOG lines, first %d)",
             g_sky_set_fog ? "" : " (set: not hooked)", g_sky_lerp_fog ? "" : " (lerp: not hooked)",
             g_set_density ? "" : " (not hooked)", kMaxFogLines);
}

std::vector<std::string> tags(const char* stage, std::initializer_list<const char*> hashes) {
    std::vector<std::string> out;
    for (const char* h : hashes) out.push_back(std::string(stage) + ":" + h);
    return out;
}

// type_View (FViewUniformShaderParameters) members the comparison needs.
std::vector<DiagField> view_fields() {
    return {
        {"TWtoClip", 0, DiagKind::Mat4},          // TranslatedWorldToClip
        {"ViewToClip", 512, DiagKind::Mat4},
        {"ClipToPrevClip", 1872, DiagKind::Mat4},
        {"Tile", 1024, DiagKind::F32, 3},         // ViewTilePosition
        {"PreViewT", 1216, DiagKind::F32, 3},     // RelativePreViewTranslation
        {"CamOrigin", 1168, DiagKind::F32, 3},    // RelativeWorldCameraOrigin
        {"PrevCamOrigin", 1696, DiagKind::F32, 3},  // PrevRelativeWorldCameraOrigin
        {"TCamOrigin", 1184, DiagKind::F32, 3},   // TranslatedWorldCameraOrigin
        {"Forward", 1056, DiagKind::F32, 3},
        {"ViewSize", 2064, DiagKind::F32, 4},     // ViewSizeAndInvSize
        {"Frame", 2316, DiagKind::U32, 1},        // FrameNumber
        {"StateFrame", 2324, DiagKind::U32, 1},   // StateFrameIndex
        {"CameraCut", 2332, DiagKind::F32, 1},
    };
}

// FPackedNaniteView (InViews element, 896 bytes).
std::vector<DiagField> nanite_view_fields() {
    return {
        {"TWtoClip", 192, DiagKind::Mat4},         // TranslatedWorldToClip
        {"ViewToClip", 320, DiagKind::Mat4},
        {"PrevTWtoClip", 512, DiagKind::Mat4},     // PrevTranslatedWorldToClip: against the reference's previous frame
        {"ViewRect", 704, DiagKind::I32, 4},
        {"ViewSize", 720, DiagKind::F32, 4},       // ViewSizeAndInvSize
        {"PreViewT", 752, DiagKind::F32, 3},       // PreViewTranslation
        {"PrevPreViewT", 768, DiagKind::F32, 3},   // PrevPreViewTranslation
        {"CamOrigin", 784, DiagKind::F32, 3},      // WorldCameraOrigin
        {"Forward", 800, DiagKind::F32, 3},        // ViewForwardAndNearPlane.xyz
        {"Tile", 816, DiagKind::F32, 3},           // ViewTilePosition
        {"LODScales", 848, DiagKind::F32, 2},
        {"TargetLayerMip", 864, DiagKind::I32, 4},
        {"HZBTestRect", 880, DiagKind::I32, 4},
    };
}

[[maybe_unused]] void add_diagnostics() {
    // The reference: the landscape's base pass (View at vertex buffer 3), its first draw of every frame.
    {
        mtl::DiagWatch w;
        w.label = "base";
        w.tags = {"vs:11eff5722f97"};
        w.stage = 'v';
        w.buffer = 3;
        w.fields = view_fields();
        w.reference = true;
        w.per_frame = 1;
        mtl::add_diag_watch(std::move(w));
    }
    // Non-Nanite HZB occlusion test (View at fragment buffer 0, _Globals at 1, HZBTexture at texture 0).
    {
        mtl::DiagWatch w;
        w.label = "hzbtest";
        w.tags = {"fs:619f75ea590e"};
        w.stage = 'f';
        w.buffer = 0;
        w.fields = view_fields();
        w.textures = true;
        w.per_frame = 2;
        mtl::add_diag_watch(std::move(w));
        mtl::DiagWatch g;
        g.label = "hzbtest_g";
        g.tags = {"fs:619f75ea590e"};
        g.stage = 'f';
        g.buffer = 1;
        g.fields = {{"HZBViewSize", 0, DiagKind::F32, 2}, {"HZBSize", 8, DiagKind::F32, 2},
                    {"InvTestTargetSize", 16, DiagKind::F32, 2}};
        g.per_frame = 2;
        mtl::add_diag_watch(std::move(g));
    }
    // HZB build (FurthestHZBOutput_0..3, ClosestHZBOutput_0..3 at textures 0-7, the depth input at 8): which texture
    // and which levels each dispatch writes and reads.
    {
        mtl::DiagWatch w;
        w.label = "hzbbuild";
        w.tags = tags("cs", {"a3c6843094f8", "31427b5b6e66", "38bc3e7e8382", "58ffe555f0c1", "698bc6858648",
                             "6d5bd8413322", "b3fa1f90a1c9", "b92aaa21e8ab", "36268129b1f9", "f02420da46a9",
                             "c7f3a8d6b909", "d8cd7b4d219e", "710cefdf1487", "d7319c705d08", "5b693c9ed554",
                             "d4a3f8aab69f", "5f88a3443078", "b48f31153f9a", "cbb106589cf5", "ef72aa4ab203",
                             "8bc5947fdb8d", "70597fc54b4e", "157a4d1e9e12", "764a8dc7218f", "d3d0985201df",
                             "6ea872e413e3", "4553bf0fa3fd", "a44d9b13bbac", "7405410afd64", "7e1b774fea69",
                             "fe88014539fa", "b8c9df676f1b", "5f4b62b3345f", "a1ba88b93f9d", "306511568b43",
                             "6d5499dedbd9", "58667b0726b2", "208318f81d09", "7b91113b88ca", "c4f5a95fcb48",
                             "446a95b53126", "5cc0c68e9bcd", "c4eb3804ce67", "8b7e51966338", "69b00c58f2d3",
                             "a03113d4f707", "bb62f9c5ed51", "28f118c1dec6"});
        w.stage = 'c';
        w.buffer = ~0u;
        w.textures = true;
        w.per_frame = 3;
        mtl::add_diag_watch(std::move(w));
    }
    // Nanite instance culling, by where its variants take InViews (buffer) and HZBTexture.
    struct Cull {
        const char* label;
        uint32_t buffer;
        std::vector<std::string> tags;
    };
    const Cull culls[] = {
        {"cull_b5", 5,
         tags("cs", {"3b6aff00c43e", "04ce47a1589f", "64bee7cbfcdf", "be5363ff57c7", "8c1283d07169", "74e3d9dae9b4",
                     "80fd3908a2d8", "a31e0a307b66", "b071a90e322e", "b490c7144db7", "8be992e435ea", "eca8b783c401",
                     "587e6ae9fa23", "e9e86af64362", "49b3f8b991e1", "6b0ebaca44e8"})},
        {"cull_b7", 7,
         tags("cs", {"96f9bdcf2945", "271e20f5899b", "81b4122eb5be", "ecd9925ccf1f", "c819a54d4655", "0df29a68b82e",
                     "318883247098", "448aa49ad362", "cc52e2446109", "d6078075b61d", "ff52dd474c79", "ba1ece272d81",
                     "ed0731524760", "7844e579d91b", "329c2735bbc8", "c5d5c65156b0"})},
        {"cull_b8", 8,
         tags("cs", {"62f3ea346c58", "0a7a95a0b2f5", "8ac830059a62", "c80f45028b77", "efcae359b20e", "b5b25b3dd426",
                     "83a55ca81f97", "9083b3bfa764", "8080ccf64f2d", "bfa6a1202765", "2d1f489743eb", "18120f2c9e5b",
                     "81305a9b597f", "4da0f8c0433f", "486e32caae7c", "1d1cff574eb7"})},
        {"cull_b10", 10,
         tags("cs", {"024b9981ff3a", "9bb6e6670ab5", "1c55e47b4dc9", "35e933a0be6f", "bc319563be38", "8994ef5e4727",
                     "66e3104bf7b6", "8c2aa646a2c7", "fab9e0d70163", "9b9d38af8096", "e5e4aabc2c84", "91694626fb15",
                     "7f6caed67932", "d711c9cf415a", "73d09b91c57d", "d24c021aa8af"})},
    };
    for (const Cull& c : culls) {
        mtl::DiagWatch w;
        w.label = c.label;
        w.tags = c.tags;
        w.stage = 'c';
        w.buffer = c.buffer;
        w.stride = 896;
        w.elements = 2;
        w.fields = nanite_view_fields();
        w.textures = true;
        w.per_frame = 3;
        mtl::add_diag_watch(std::move(w));
    }
    mtl::DiagSchedule s;
    s.first_frame = 0;  // opened from the spring arm probe (note_sweep): present 600 was still the menu in log 190020
    s.again_after_s = 30;
    s.frames = 6;  // camera motion over several consecutive frames (log 132711: 3 were too few to tell the arm length)
    s.tex_dump_tag = "vs:11eff5722f97";
    s.tex_history = true;
    mtl::set_diag_schedule(s);
}

class PalworldProfile final : public GameProfile {
public:
    const char* id() const override { return "palworld"; }
    const char* bundle_id() const override { return "com.pocketpair.palworld.mac"; }
    const char* display_name() const override { return "Palworld"; }
    const char* bundle_name() const override { return "Palworld.app"; }
    const char* executable_name() const override { return "Palworld"; }

    void patch_image(const GameImage& img) override {
        // The questions these two answered are closed: only in a debug log (they run in the game's hot paths).
        if (min_log_level() == LogLevel::Debug) {
            install_sweep_trace(img.image);
            install_cull_trace(img.image);
        }
        install_concmd_trace(img.image);
        install_fog_trace(img.image);
        if (img.markers) {
            const std::string& cv = img.markers->cvar_commands;  // <log dir>/machlator_cvars.txt
            if (const size_t slash = cv.rfind('/'); slash != std::string::npos) {
                const std::string path = cv.substr(0, slash) + "/machlator_pal_far_range.txt";
                if (FILE* f = std::fopen(path.c_str(), "r")) {
                    long long cap = 0;
                    if (std::fscanf(f, "%lld", &cap) == 1 && cap >= 10000) {
                        g_far_range_cap.store(cap, std::memory_order_relaxed);
                        MLR_LOGW(kTag, "Far range cap (test, %s): loading ranges above %lld cm are sent as %lld",
                                 path.c_str(), cap, cap);
                    } else {
                        MLR_LOGW(kTag, "Far range cap: %s has no number of at least 10000 (cm); ignored", path.c_str());
                    }
                    std::fclose(f);
                }
            }
        }
    }
    // Live settings of the in-game panel (see "Live settings" above). Ready once the game thread pump runs (in the
    // world); a set before that is queued all the same.
    bool vars_ready() override { return g_live_ready.load(std::memory_order_relaxed); }
    bool var_set(const char* group, const char* name, game::GameVarType, game::GameVarMode, float arg) override {
        if (group && name && std::strcmp(group, "pal") == 0 && std::strcmp(name, "map_object_distance_m") == 0) {
            g_map_object_override.store(arg >= 1.f ? static_cast<int>(arg) : 0, std::memory_order_relaxed);
            return true;
        }
        return live_set(group, name, arg);
    }
    // 0.2.13: the DIAGWATCH windows (HZB / Nanite culling views, landscape texture dump) are no longer set up by default:
    // log 205514 showed the game asks for no occlusion queries and the player is missing from every attachment of the
    // frame, so they answered nothing. add_diagnostics() stays for a later bisection.
};

PalworldProfile g_profile;
const ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::palworld
