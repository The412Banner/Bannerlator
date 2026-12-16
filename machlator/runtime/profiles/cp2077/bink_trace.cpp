#include "bink_trace.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include "../../core/logger.hpp"
#include "../../graphics/metal/metal_api.hpp"

namespace machlator::game {
namespace {

constexpr const char* kTag = "MLR_BINK";

// Bink 2 SDK ABI (bink.h): every entry point takes integers / pointers only, so the Darwin and Android
// AArch64 calling conventions agree. HBINK starts with
//   U32 Width, Height, Frames, FrameNum, LastFrameNum, FrameRate, FrameRateDiv, ReadError, OpenFlags, ...
struct BinkHead {
    uint32_t width, height, frames, frame_num, last_frame_num, frame_rate, frame_rate_div, read_error, open_flags;
};
// BINKFRAMEBUFFERS as observed in the 0.1.27 log (the libBink2MacArm64 build the game ships): a 32-byte head
// (S32 TotalFrames; U32 YABufferWidth, YABufferHeight, cRcBBufferWidth, cRcBBufferHeight, FrameNum, 2 more words),
// then BINKFRAMEPLANESET Frames[] = {BINKPLANE Y, cR, cB, A, H} with BINKPLANE = {S32 Allocate; U32 BufferPitch;
// void* Buffer} (16 bytes). Reading it as {S32; void*; U32} (24 bytes) took "Allocate | Pitch << 32" for the Y
// pointer and crashed the 0.1.27 digest.
struct BinkPlane {
    int32_t allocate;
    uint32_t pitch;
    void* buffer;
};
struct BinkFrameBuffersHead {
    int32_t total_frames;
    uint32_t ya_w, ya_h, crcb_w, crcb_h, frame_num;
    uint32_t reserved[2];
    BinkPlane planes[2][5];
};
static_assert(sizeof(BinkPlane) == 16, "BINKPLANE layout");
static_assert(offsetof(BinkFrameBuffersHead, planes) == 32, "BINKFRAMEBUFFERS layout");

using OpenFn = void* (*)(const char*, const void*, uint32_t);
using CloseFn = void (*)(void*);
using DoFrameAsyncMultiFn = int32_t (*)(void*, const uint32_t*, int32_t);
using DoFrameAsyncWaitFn = int32_t (*)(void*, int32_t);
using NextFrameFn = void (*)(void*);
using WaitFn = int32_t (*)(void*);
using FrameBuffersFn = void (*)(void*, void*);
using StartAsyncThreadFn = int32_t (*)(int32_t, const void*);
using SoundOnOffFn = int32_t (*)(void*, int32_t);
using PauseFn = int32_t (*)(void*, int32_t);
using GotoFn = void (*)(void*, uint32_t, int32_t);

OpenFn g_open = nullptr;
CloseFn g_close = nullptr;
DoFrameAsyncMultiFn g_do_multi = nullptr;
DoFrameAsyncWaitFn g_do_wait = nullptr;
NextFrameFn g_next = nullptr;
WaitFn g_wait = nullptr;
WaitFn g_should_skip = nullptr;
FrameBuffersFn g_get_fb = nullptr;
FrameBuffersFn g_reg_fb = nullptr;
StartAsyncThreadFn g_start_async = nullptr;
SoundOnOffFn g_sound = nullptr;
PauseFn g_pause = nullptr;
GotoFn g_goto = nullptr;

std::atomic<uint32_t> g_lines{0};
constexpr uint32_t kMaxLines = 300;
bool may_log() { return g_lines.fetch_add(1, std::memory_order_relaxed) < kMaxLines; }

std::mutex g_fb_mtx;
BinkFrameBuffersHead g_fb{};
bool g_fb_valid = false;

BinkHead head_of(void* b) {
    BinkHead h{};
    if (b) std::memcpy(&h, b, sizeof(h));
    return h;
}

// FNV-1a over the first rows of a decoded plane: tells "never written" (0 / constant) from real picture data.
uint32_t plane_digest(const BinkPlane& p, uint32_t w, uint32_t rows) {
    const auto addr = reinterpret_cast<uintptr_t>(p.buffer);
    // Only digest a plane that looks like one (user-space pointer, pitch covering the row): the layout above is
    // inferred, and a diagnostic must never fault the game.
    if (addr < 0x10000 || addr >= (1ULL << 40) || (addr & 0xF) || p.pitch < w || p.pitch > 65536 || !w) return 0;
    uint32_t h = 2166136261u;
    const auto* base = static_cast<const uint8_t*>(p.buffer);
    for (uint32_t r = 0; r < rows; ++r) {
        for (uint32_t x = 0; x < w; x += 7) h = (h ^ base[r * p.pitch + x]) * 16777619u;
    }
    return h;
}

// BINKIOPROCESS (0x00800000) and BINKFROMMEMORY (0x01000000) pass a custom I/O struct or memory buffer pointer
// in the `name` parameter instead of a NUL-terminated path string. Validate that `name` is printable ASCII
// before logging it as text so binary bytes and embedded newlines never corrupt the log stream.
std::string format_bink_name(const char* name, uint32_t flags) {
    if (!name) return "(null)";
    constexpr uint32_t kBinkIoOrMemFlags = 0x01800000u;
    bool printable_str = (flags & kBinkIoOrMemFlags) == 0;
    size_t len = 0;
    if (printable_str) {
        constexpr size_t kMaxPathLen = 256;
        while (len < kMaxPathLen && name[len] != '\0') {
            const auto ch = static_cast<unsigned char>(name[len]);
            if (ch < 0x20 || ch >= 0x7F) {
                printable_str = false;
                break;
            }
            ++len;
        }
        if (len == 0 || len == kMaxPathLen) printable_str = false;
    }
    if (!printable_str) {
        char buf[48];
        std::snprintf(buf, sizeof(buf), "<mem:%p>", static_cast<const void*>(name));
        return buf;
    }
    std::string out;
    out.reserve(len + 2);
    out.push_back('"');
    out.append(name, len);
    out.push_back('"');
    return out;
}

void* w_open(const char* name, const void* opts, uint32_t flags) {
    void* b = g_open(name, opts, flags);
    const BinkHead h = head_of(b);
    const std::string name_desc = format_bink_name(name, flags);
    MLR_LOGI(kTag, "BinkOpenWithOptions(%s, opts=%p, flags=0x%x) -> %p  %ux%u frames=%u rate=%u/%u read_error=%u",
             name_desc.c_str(), opts, flags, b, h.width, h.height, h.frames, h.frame_rate, h.frame_rate_div,
             h.read_error);
    return b;
}
void w_close(void* b) {
    const BinkHead h = head_of(b);
    MLR_LOGI(kTag, "BinkClose(%p) at frame %u/%u", b, h.frame_num, h.frames);
    g_close(b);
}
int32_t w_do_multi(void* b, const uint32_t* idx, int32_t n) {
    const int32_t r = g_do_multi(b, idx, n);
    if (may_log()) {
        MLR_LOGI(kTag, "BinkDoFrameAsyncMulti(%p, threads=[%u,%u], n=%d) -> %d frame=%u", b, idx && n > 0 ? idx[0] : 0,
                 idx && n > 1 ? idx[1] : 0, n, r, head_of(b).frame_num);
    }
    return r;
}
int32_t w_do_wait(void* b, int32_t us) {
    const int32_t r = g_do_wait(b, us);
    if (r && g_lines.load(std::memory_order_relaxed) < kMaxLines) {
        const BinkHead h = head_of(b);
        uint32_t d0 = 0, d1 = 0;
        {
            std::lock_guard lock(g_fb_mtx);
            if (g_fb_valid) {
                d0 = plane_digest(g_fb.planes[0][0], g_fb.ya_w, 8);
                d1 = plane_digest(g_fb.planes[1][0], g_fb.ya_w, 8);
            }
        }
        if (may_log()) {
            MLR_LOGI(kTag, "BinkDoFrameAsyncWait(%p, %d) -> %d frame=%u/%u read_error=%u Y digests fb0=%08x fb1=%08x", b,
                     us, r, h.frame_num, h.frames, h.read_error, d0, d1);
        }
    }
    return r;
}
void w_next(void* b) {
    g_next(b);
    if (may_log()) MLR_LOGI(kTag, "BinkNextFrame(%p) -> frame %u", b, head_of(b).frame_num);
}
int32_t w_wait(void* b) {
    const int32_t r = g_wait(b);
    static std::atomic<uint32_t> s_calls{0};
    const uint32_t c = s_calls.fetch_add(1, std::memory_order_relaxed);
    if ((c < 20 || c % 500 == 0) && may_log()) MLR_LOGI(kTag, "BinkWait(%p) -> %d (call %u)", b, r, c);
    return r;
}
int32_t w_should_skip(void* b) {
    const int32_t r = g_should_skip(b);
    static std::atomic<uint32_t> s_calls{0};
    const uint32_t c = s_calls.fetch_add(1, std::memory_order_relaxed);
    if ((c < 10 || (r && c % 50 == 0)) && may_log()) MLR_LOGI(kTag, "BinkShouldSkip(%p) -> %d (call %u)", b, r, c);
    return r;
}
void log_fb(const char* what, void* b, const void* fbp) {
    BinkFrameBuffersHead fb{};
    std::memcpy(&fb, fbp, sizeof(fb));
    MLR_LOGI(kTag, "%s(%p): total=%d YA %ux%u cRcB %ux%u frame=%u | fb0 Y=%p/%u cR=%p/%u cB=%p/%u A=%p/%u | fb1 Y=%p/%u",
             what, b, fb.total_frames, fb.ya_w, fb.ya_h, fb.crcb_w, fb.crcb_h, fb.frame_num, fb.planes[0][0].buffer,
             fb.planes[0][0].pitch, fb.planes[0][1].buffer, fb.planes[0][1].pitch, fb.planes[0][2].buffer,
             fb.planes[0][2].pitch, fb.planes[0][3].buffer, fb.planes[0][3].pitch, fb.planes[1][0].buffer,
             fb.planes[1][0].pitch);
}
void w_get_fb(void* b, void* fbp) {
    g_get_fb(b, fbp);
    if (fbp && may_log()) log_fb("BinkGetFrameBuffersInfo", b, fbp);
}
void w_reg_fb(void* b, void* fbp) {
    if (fbp) {
        if (may_log()) {
            log_fb("BinkRegisterFrameBuffers", b, fbp);
            BinkFrameBuffersHead fb{};
            std::memcpy(&fb, fbp, sizeof(fb));
            for (int f = 0; f < 2; ++f) {
                MLR_LOGI(kTag, "  fb%d planes: Y %s | cR %s | cB %s", f,
                         gfx::metal::describe_host_pointer(fb.planes[f][0].buffer).c_str(),
                         gfx::metal::describe_host_pointer(fb.planes[f][1].buffer).c_str(),
                         gfx::metal::describe_host_pointer(fb.planes[f][2].buffer).c_str());
            }
        }
        std::lock_guard lock(g_fb_mtx);
        std::memcpy(&g_fb, fbp, sizeof(g_fb));
        g_fb_valid = true;
    }
    g_reg_fb(b, fbp);
}
int32_t w_start_async(int32_t thread_num, const void* param) {
    const int32_t r = g_start_async(thread_num, param);
    MLR_LOGI(kTag, "BinkStartAsyncThread(%d, %p) -> %d", thread_num, param, r);
    return r;
}
int32_t w_sound(void* b, int32_t on) {
    const int32_t r = g_sound(b, on);
    MLR_LOGI(kTag, "BinkSetSoundOnOff(%p, %d) -> %d", b, on, r);
    return r;
}
int32_t w_pause(void* b, int32_t p) {
    const int32_t r = g_pause(b, p);
    if (may_log()) MLR_LOGI(kTag, "BinkPause(%p, %d) -> %d", b, p, r);
    return r;
}
void w_goto(void* b, uint32_t frame, int32_t flags) {
    if (may_log()) MLR_LOGI(kTag, "BinkGoto(%p, %u, 0x%x)", b, frame, flags);
    g_goto(b, frame, flags);
}

template <typename Fn>
void* wrap(Fn& slot, void* real, Fn wrapper) {
    slot = reinterpret_cast<Fn>(real);
    return reinterpret_cast<void*>(wrapper);
}

}  // namespace

void* bink_trace_intercept(const std::string& image_basename, const std::string& name, void* addr) {
    if (!addr || image_basename != "libBink2MacArm64.dylib") return addr;
    if (name == "_BinkOpenWithOptions") return wrap(g_open, addr, &w_open);
    if (name == "_BinkClose") return wrap(g_close, addr, &w_close);
    if (name == "_BinkDoFrameAsyncMulti") return wrap(g_do_multi, addr, &w_do_multi);
    if (name == "_BinkDoFrameAsyncWait") return wrap(g_do_wait, addr, &w_do_wait);
    if (name == "_BinkNextFrame") return wrap(g_next, addr, &w_next);
    if (name == "_BinkWait") return wrap(g_wait, addr, &w_wait);
    if (name == "_BinkShouldSkip") return wrap(g_should_skip, addr, &w_should_skip);
    if (name == "_BinkGetFrameBuffersInfo") return wrap(g_get_fb, addr, &w_get_fb);
    if (name == "_BinkRegisterFrameBuffers") return wrap(g_reg_fb, addr, &w_reg_fb);
    if (name == "_BinkStartAsyncThread") return wrap(g_start_async, addr, &w_start_async);
    if (name == "_BinkSetSoundOnOff") return wrap(g_sound, addr, &w_sound);
    if (name == "_BinkPause") return wrap(g_pause, addr, &w_pause);
    if (name == "_BinkGoto") return wrap(g_goto, addr, &w_goto);
    return addr;
}

}  // namespace machlator::game
