// What the runtime needs to know about REDengine 4 as Cyberpunk 2077 uses it: its config folders, archives, threads, the
// Wwise sink, the frame-generation present thread and one compute shader. All of it lived in the core until 0.3.7.

#include "cp2077_engine.hpp"

#include <dirent.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../audio/audio_shim.hpp"
#include "../../core/logger.hpp"
#include "../../darwin/darwin_abi.hpp"
#include "../../graphics/metal/metal_api.hpp"
#include "../../loader/macho_mapper.hpp"
#include "../../objc/objc_runtime.hpp"
#include "cp2077_build.hpp"

namespace machlator::game {
namespace {
constexpr const char* kTag = "MLR_RUN";

// cs:53f4e96f7f11 (surfel GI): its scene-light constants (argument buffer entry 0 -> entry 6, +16 = numLights) were seen
// corrupted; a value >= 0x80000000 wraps the shader's `tid + 64 < numLights` and hangs the GPU, so that dispatch is
// skipped. Constants the CPU cannot read (Private memory) are logged at 1, 2, 4, 8 ... and the dispatch runs.
bool surfel_gi_guard(uint64_t args, gfx::metal::GpuReadFn read) {
    uint64_t table = 0, cbuf = 0, words = 0;
    if (!args || !read(args, &table) || !table || !read(table + 6 * 24, &cbuf) || !cbuf || !read(cbuf + 12, &words)) {
        static std::atomic<uint64_t> s_unreadable{0};
        const uint64_t n = s_unreadable.fetch_add(1, std::memory_order_relaxed) + 1;
        if ((n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Surfel GI guard (cs:53f4e96f7f11): the light count is not readable (#%llu)",
                     static_cast<unsigned long long>(n));
        }
        return true;
    }
    const uint32_t num_lights = static_cast<uint32_t>(words >> 32);
    if (num_lights < 0x80000000u) return true;
    MLR_LOGE(kTag, "cs:53f4e96f7f11 has corrupted numLights=%u (0x%x) at 0x%llx+16; skipping dispatch to avoid GPU hang",
             num_lights, num_lights, static_cast<unsigned long long>(cbuf));
    return false;
}
}  // namespace

// What <game_root>/archive holds as the host lists it: every folder with its exact letter case (archive/Mac and
// archive/mac can both exist where the storage tells case apart) and per archive folder the number of entries and .archive
// files, with their names. Evidence for runs where the game opens only some archives.
void log_game_archive_tree(const std::string& game_root) {
    auto list = [](const std::string& dir, std::vector<std::string>* names, int* err) -> bool {
        *err = 0;
        DIR* d = ::opendir(dir.c_str());
        if (!d) {
            *err = errno;
            return false;
        }
        errno = 0;
        while (struct dirent* e = ::readdir(d)) {
            if (std::strcmp(e->d_name, ".") != 0 && std::strcmp(e->d_name, "..") != 0) names->emplace_back(e->d_name);
            errno = 0;
        }
        *err = errno;
        ::closedir(d);
        std::sort(names->begin(), names->end());
        return true;
    };
    auto join = [](const std::vector<std::string>& v) {
        std::string s;
        for (const auto& n : v) {
            if (!s.empty()) s += ' ';
            s += n;
        }
        return s;
    };
    // The archive folder in whatever case it has.
    std::vector<std::string> top;
    int err = 0;
    if (!list(game_root, &top, &err)) {
        MLR_LOGW(kTag, "Game archives: cannot list '%s' (errno=%d)", game_root.c_str(), err);
        return;
    }
    std::vector<std::string> archive_dirs;
    for (const auto& n : top) {
        if (strcasecmp(n.c_str(), "archive") == 0) archive_dirs.push_back(n);
    }
    if (archive_dirs.empty()) {
        MLR_LOGW(kTag, "Game archives: '%s' has no archive folder (entries: %s)", game_root.c_str(), join(top).c_str());
        return;
    }
    for (const auto& a : archive_dirs) {
        const std::string adir = game_root + "/" + a;
        std::vector<std::string> platforms;
        list(adir, &platforms, &err);
        MLR_LOGI(kTag, "Game archives: '%s' holds: %s%s", adir.c_str(), join(platforms).c_str(),
                 err ? " - LISTING ENDED BY A READ ERROR" : "");
        for (const auto& p : platforms) {
            const std::string pdir = adir + "/" + p;
            std::vector<std::string> subs;
            if (!list(pdir, &subs, &err)) continue;
            for (const auto& s : subs) {
                const std::string sdir = pdir + "/" + s;
                std::vector<std::string> files;
                if (!list(sdir, &files, &err)) continue;
                std::vector<std::string> archives;
                long long bytes = 0;
                for (const auto& f : files) {
                    if (f.size() <= 8 || strcasecmp(f.c_str() + f.size() - 8, ".archive") != 0) continue;
                    archives.push_back(f);
                    struct stat st {};
                    if (::stat((sdir + "/" + f).c_str(), &st) == 0) bytes += st.st_size;
                }
                MLR_LOGI(kTag, "Game archives: '%s': %zu entries, %zu .archive (%.2f GB)%s: %s", sdir.c_str(),
                         files.size(), archives.size(), static_cast<double>(bytes) / 1e9,
                         err ? " - LISTING ENDED BY A READ ERROR" : "", join(archives).c_str());
            }
        }
    }
}

// <data>/config_overrides/user.ini (written by an old launcher page; the launcher offers to delete it) is served as
//  - <game>/engine/config/platform/mac/user.ini: the engine loads every .ini of that folder, which it lists with
//    opendir / readdir, hence the virtual entry; 0.1.78-0.1.80 served only the next path and the toggles had no effect;
//  - <game>/r6/config/user.ini, which the game also opens (after the config folders).
void serve_user_ini(const std::string& data_dir) {
    const std::string ini = data_dir + "/config_overrides/user.ini";
    struct stat st {};
    if (::stat(ini.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return;
    MLR_LOGI(kTag, "Engine config override: '%s' (%lld bytes)", ini.c_str(), static_cast<long long>(st.st_size));
    if (FILE* f = std::fopen(ini.c_str(), "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), f)) {
            size_t n = std::strlen(line);
            while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
            if (n) MLR_LOGI(kTag, "  user.ini: %s", line);
        }
        std::fclose(f);
    }
    darwin::set_game_file_override("/r6/config/user.ini", ini);
    darwin::set_game_file_override("/engine/config/platform/mac/user.ini", ini);
    darwin::add_virtual_dir_entry("/engine/config/platform/mac", "user.ini", ini);
}

void register_engine_hooks() {
    static constexpr uint8_t kSurfelGi[6] = {0x53, 0xf4, 0xe9, 0x6f, 0x7f, 0x11};
    gfx::metal::set_dispatch_guard(kSurfelGi, &surfel_gi_guard);
}

void apply_audio_output_mode(const loader::LoadedImage& main_img) {
    // AkAVAudioEngineSink spatial gate (function vm 0x100498f5c, called from Init at 0x10049865c), after it has read
    // [[engine outputNode] outputFormatForBus:0].channelCount into w23:
    //   ldr w9,[x20,#4]  (requested AkChannelConfig) ; ldr x8,[x19,#0x10] ; ldrb w10,[x8,#8] (Allow3DAudio)
    //   cmp w10,#1 ; ccmp w23,#2,#0,eq ; mov w10,#0x4101 (mono) ; ccmp w9,w10,#4,eq
    //   b.ne 0x100499034        <- all true: go ask the context for its panning rule (vtable +0x98), spatial if 1
    //   mov w9,#0 ; ...         <- spatial = 0: clears flag bits 1|2 at sink+0x93, then the non-spatial setup
    // The b.ne becomes a nop, so the sink always takes the non-spatial path. The words around it, the panning-rule
    // call included, are compared first; another build of the game is left as it is.
    constexpr uint64_t kGogWindowVm = 0x100498ff4ULL, kGogBranchVm = 0x100499010ULL;
    const uint64_t kWindowVm = 0x100000000ULL + build::at(kGogWindowVm - 0x100000000ULL);
    const uint64_t kBranchVm = kWindowVm + (kGogBranchVm - kGogWindowVm);
    constexpr uint32_t kNop = 0xd503201fu;
    static constexpr std::array<uint32_t, 20> kExpected = {
        0xb9400689u, 0xf9400a68u, 0x3940210au, 0x7100055fu, 0x7a420ae0u, 0x5288202au, 0x7a4a0124u,
        0x54000121u,  // vm 0x100499010: b.ne 0x100499034
        0x52800009u, 0x39424e6au, 0x121d754au, 0x2a09054au, 0x2a09014au, 0x39024e6au, 0x35000209u, 0x1400001cu,
        0xf9400660u, 0xf9400008u, 0xf9404d08u, 0xd63f0100u,
    };
    constexpr size_t kBranchIdx = (kGogBranchVm - kGogWindowVm) / 4;
    static_assert(kBranchIdx < kExpected.size());

    if (audio::legacy_spatial_output()) {
        audio::note_output_mode("Wwise spatial gate left as it is");
        MLR_LOGI(kTag, "Audio output mode: spatial (legacy) - the Wwise sink keeps its spatial gate (vm 0x%llx); with "
                 "headphones panning it renders a 36-channel ambisonic bed + object voices, folded to stereo here",
                 static_cast<unsigned long long>(kBranchVm));
        return;
    }

    auto* first = static_cast<uint32_t*>(main_img.vm_to_host(kWindowVm));
    const auto* last = static_cast<const uint8_t*>(main_img.vm_to_host(kWindowVm + kExpected.size() * 4 - 1));
    if (!first || last != reinterpret_cast<const uint8_t*>(first) + kExpected.size() * 4 - 1) {
        audio::note_output_mode("Wwise spatial gate NOT patched: unexpected code, see the load-time warning");
        MLR_LOGW(kTag, "Audio output mode: stereo requested, but vm 0x%llx..0x%llx is not inside the game image; "
                 "nothing patched (the game renders its spatial mix when it asks for headphones panning)",
                 static_cast<unsigned long long>(kWindowVm),
                 static_cast<unsigned long long>(kWindowVm + kExpected.size() * 4));
        return;
    }

    bool already = false;
    for (size_t i = 0; i < kExpected.size(); ++i) {
        if (i == kBranchIdx && first[i] == kNop) {
            already = true;
            continue;
        }
        if (first[i] == kExpected[i]) continue;
        audio::note_output_mode("Wwise spatial gate NOT patched: unexpected code, see the load-time warning");
        char found[20 * 9 + 1] = {};
        for (size_t j = 0; j < kExpected.size(); ++j) {
            std::snprintf(found + j * 9, sizeof(found) - j * 9, "%08x%s", first[j], j + 1 < kExpected.size() ? " " : "");
        }
        MLR_LOGW(kTag, "Audio output mode: stereo requested, but the Wwise sink code differs at vm 0x%llx (0x%08x, "
                 "expected 0x%08x; another game build?); nothing patched, the game renders its spatial mix when it "
                 "asks for headphones panning. Words at vm 0x%llx: %s",
                 static_cast<unsigned long long>(kWindowVm + i * 4), first[i], kExpected[i],
                 static_cast<unsigned long long>(kWindowVm), found);
        return;
    }
    if (already) {
        audio::note_output_mode("Wwise spatial gate already patched");
        MLR_LOGI(kTag, "Audio output mode: stereo - Wwise spatial gate at vm 0x%llx already a nop (20 words checked)",
                 static_cast<unsigned long long>(kBranchVm));
        return;
    }

    // Same sequence as game/verified_patch.cpp's apply_patch_group: RW, write, flush, back to R-X. The game's code has not run
    // yet, so no thread executes this page while it is not executable.
    uint32_t* insn = first + kBranchIdx;
    const auto page_sz = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    void* page = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(insn) & ~(page_sz - 1));
    if (mprotect(page, page_sz, PROT_READ | PROT_WRITE) != 0) {
        audio::note_output_mode("Wwise spatial gate NOT patched: unexpected code, see the load-time warning");
        MLR_LOGE(kTag, "Audio output mode: stereo requested, but mprotect(%p, RW) failed (errno %d); nothing patched",
                 page, errno);
        return;
    }
    *insn = kNop;
    __builtin___clear_cache(reinterpret_cast<char*>(insn), reinterpret_cast<char*>(insn + 1));
    if (mprotect(page, page_sz, PROT_READ | PROT_EXEC) != 0) {
        MLR_LOGE(kTag, "Audio output mode: restoring r-x on page %p failed (errno %d); running code there will fault",
                 page, errno);
    }
    audio::note_output_mode("Wwise spatial gate patched");
    MLR_LOGI(kTag, "Audio output mode: stereo - Wwise spatial gate patched (vm 0x%llx b.ne -> nop @ %p, 20 words "
             "verified): the sink takes its non-spatial path and renders the output node's stereo layout",
             static_cast<unsigned long long>(kBranchVm), static_cast<void*>(insn));
}

// Arms the autorelease checkpoint (objc_runtime.hpp) in the game's frame-generation present thread, vm 0x103a96518.
// Its loop (0x103a965d8..0x103a969dc) runs twice per queued frame: -nextDrawable, -commandBuffer, encodeWaitForEvent,
// -blitCommandEncoder + copy + endEncoding, encodeSignalEvent, presentDrawable[:afterMinimumDuration:], commit. All of
// it is plain objc_msgSend (metal-cpp style, no ARC) and no pool is ever pushed, so each presented frame left a
// drawable, a command buffer and a blit encoder in the thread's pool-less autorelease list for good (~5000 of each
// after a few minutes of frame generation, audit 2026-11-30). At 0x103a969bc the iteration has committed both
// command buffers and calls std::mutex::lock (the frames-in-flight counter): the checkpoint fires there. The words
// around the call are compared first; a different game build leaves it disarmed.
void arm_fg_present_checkpoint(const loader::LoadedImage& img) {
    constexpr uint64_t kGogWindow = 0x03a969a8;
    const uint64_t kWindowVm = 0x100000000ULL + build::at(kGogWindow);
    const uint64_t kReturnVm = kWindowVm + 0x18;  // after `bl std::mutex::lock` at 0x103a969bc
    static constexpr uint32_t kExpected[] = {
        0xf9401be0,  // ldr  x0, [sp, #0x30]
        0xb4000400,  // cbz  x0, 0x103a96a2c
        0x3940e3e8,  // ldrb w8, [sp, #0x38]
        0x7100051f,  // cmp  w8, #0x1
        0x540002a0,  // b.eq 0x103a96a0c
        0x94604762,  // bl   0x1052a8744 (stub: std::__1::mutex::lock)
        0x3900e3f9,  // strb w25, [sp, #0x38]
        0xb9411668,  // ldr  w8, [x19, #0x114]
        0x71000508,  // subs w8, w8, #0x1
        0xb9011668,  // str  w8, [x19, #0x114]
    };
    const auto* first = static_cast<const uint8_t*>(img.vm_to_host(kWindowVm));
    const auto* last = static_cast<const uint8_t*>(img.vm_to_host(kWindowVm + sizeof(kExpected) - 1));
    bool known = first && last;
    for (size_t i = 0; known && i < sizeof(kExpected) / 4; ++i) known = build::word_is(kGogWindow + 4 * i, kExpected[i]);
    if (!known) {
        MLR_LOGW(kTag, "Autorelease checkpoint NOT armed: the code at vm 0x%llx is not the frame-generation present "
                 "loop this runtime knows (different game build?). Its drawables / command buffers / blit encoders "
                 "will stay alive (the pool-less autorelease warning names that thread).",
                 static_cast<unsigned long long>(kWindowVm));
        return;
    }
    const auto ra = reinterpret_cast<uintptr_t>(img.vm_to_host(kReturnVm));
    objc::g_autorelease_checkpoint_ra.store(ra, std::memory_order_release);
    MLR_LOGI(kTag, "Autorelease checkpoint armed: frame-generation present thread, std::mutex::lock returning to vm "
             "0x%llx (host %p); its pool-less autoreleases are released once per loop iteration",
             static_cast<unsigned long long>(kReturnVm), reinterpret_cast<void*>(ra));
}

}  // namespace machlator::game
