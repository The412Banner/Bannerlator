// Path of Exile (Grinding Gear Games, the Mac build from Steam): the game runs on the core alone. This profile holds the
// game's own controller support, which the player turns on in the panel (off by default), and one thing known of its program
// (goes_on_without_pipelines).
//
// The game has full controller support - an interface of its own for it, the skills on the buttons - and its Mac program
// contains all of that. What the Mac build lacks is the way in: the driver under its device manager is an empty one ("no
// devices", "not connected"), and the settings refuse the choice "Gamepad". Here the four questions the manager asks its
// driver are answered from the runtime's virtual controller (the connected one or the one on the screen, as for
// GameController.framework), and the choice is allowed. The game then does the rest itself: every frame it asks for the
// devices, goes over to its controller interface at the first press and back at the first use of the mouse (its option
// "automatic switching"). So the switch works while the game runs as well.
//
// Where the places are is found in the program when the support is turned on (poe_gamepad_find.hpp); when one of them looks
// different, nothing is changed and the launcher's "controller as a mouse and keys" is there instead. Only the program in
// memory is changed, no file. Turned off while the game runs, the driver answers again as the empty one did; the program
// is as it was from the next start on.

#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <string>

#include "../../core/logger.hpp"
#include "../../frameworks/frameworks_core.hpp"
#include "../../game/game_profile.hpp"
#include "../../game/game_runner.hpp"
#include "../../game/verified_patch.hpp"
#include "../../loader/dyld_compat.hpp"
#include "poe_gamepad_find.hpp"
#include "poe_gamepad_state.hpp"

namespace machlator::profiles::pathofexile {
namespace {

constexpr const char* kTag = "MLR_PAD";

std::atomic<bool> g_on{false};  // the answers are the controller's; otherwise those of the empty driver

// ---------------------------------------------------------------- the driver's answers

using AllocateFn = void* (*)(uint32_t tag, uint64_t bytes, uint64_t alignment, uint32_t, uint32_t);
AllocateFn g_allocate = nullptr;
uint32_t g_allocate_tag = 0;

// std::vector<uint32_t> of the game's C++ library. It has a destructor, so it is returned through x8; the game frees the
// memory with the pair of `g_allocate`.
struct DeviceList {
    uint32_t* first;
    uint32_t* last;
    uint32_t* end;
    explicit DeviceList(uint32_t* one) : first(one), last(one ? one + 1 : nullptr), end(last) {}
    DeviceList(const DeviceList&) = delete;
    DeviceList& operator=(const DeviceList&) = delete;
    ~DeviceList() {}  // NOLINT: not trivial on purpose
};

DeviceList devices(void* /*driver*/) {
    uint32_t* one = nullptr;
    if (g_on.load(std::memory_order_acquire)) {
        one = static_cast<uint32_t*>(g_allocate(g_allocate_tag, 16, 16, 0, 1));
        if (one) *one = kDeviceId;
    }
    return DeviceList(one);
}

bool connected(void* /*driver*/, const uint32_t* id) { return g_on.load(std::memory_order_acquire) && id && *id == kDeviceId; }

// std::optional<uint32_t>: the kind of controller for the pictures of its buttons. Not told: the game then shows those of
// an Xbox controller, which is what the buttons here are called.
uint64_t device_type(void* /*driver*/, const uint32_t* /*id*/) { return 0; }

PadState state(void* /*driver*/, const uint32_t* id) {
    if (!connected(nullptr, id)) return {};
    const frameworks::VirtualGamepadState s = frameworks::current_virtual_gamepad_state();
    const PadState out = pad_state(s.buttons, s.lx, s.ly, s.rx, s.ry, s.lt, s.rt);
    if (out.any_button()) {
        static std::atomic<bool> s_said{false};
        if (!s_said.exchange(true, std::memory_order_relaxed)) MLR_LOGI(kTag, "The game reads the controller: first press given to it");
    }
    return out;
}

// ---------------------------------------------------------------- the places in the program

struct ImageReader {
    const loader::LoadedImage* img;

    static const uint8_t* bytes(void* ctx, uint64_t at, size_t n) {
        const loader::LoadedImage& img = *static_cast<ImageReader*>(ctx)->img;
        for (const loader::ParsedSegment& seg : img.parsed.segments) {
            const auto* host = static_cast<const uint8_t*>(img.vm_to_host(seg.vmaddr));
            const auto start = reinterpret_cast<uint64_t>(host);
            if (host && at >= start && n <= seg.vmsize && at - start <= seg.vmsize - n) return reinterpret_cast<const uint8_t*>(at);
        }
        return nullptr;
    }
    static uint64_t pointer(void* ctx, uint64_t at) {
        uint64_t v = 0;
        if (const uint8_t* p = bytes(ctx, at, 8)) std::memcpy(&v, p, 8);
        return v;
    }
    static std::u32string wide(void* ctx, uint64_t at, size_t n) {
        std::u32string out;
        for (size_t i = 0; i < n; ++i) {
            char32_t c = 0;
            if (const uint8_t* p = bytes(ctx, at + 4 * i, 4)) std::memcpy(&c, p, 4);
            if (c == 0) break;
            out.push_back(c);
        }
        return out;
    }
};

// Four pointers of the driver's table. The table lies among the program's constants, which are read-only once mapped; it
// stays readable all the time and a pointer changes in one step, so the game may be reading it.
bool replace_methods(const loader::LoadedImage& img, uint64_t table) {
    int prot = PROT_READ | PROT_WRITE;
    for (const loader::ParsedSegment& seg : img.parsed.segments) {
        const auto start = reinterpret_cast<uint64_t>(img.vm_to_host(seg.vmaddr));
        constexpr uint32_t kReadOnlyAfterFixups = 0x10;  // SG_READ_ONLY
        if (start && table >= start && table - start < seg.vmsize && (seg.flags & kReadOnlyAfterFixups)) prot = PROT_READ;
    }
    const auto page = static_cast<uintptr_t>(getpagesize());
    const uintptr_t first = table & ~(page - 1), last = (table + 8 * (kState + 1) + page - 1) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(first), last - first, PROT_READ | PROT_WRITE) != 0) {
        MLR_LOGE(kTag, "mprotect(0x%llx, RW) failed (errno %d): the game keeps its empty controller driver",
                 static_cast<unsigned long long>(first), errno);
        return false;
    }
    auto* slot = reinterpret_cast<void**>(table);
    const auto put = [&](uint32_t which, void* method) { __atomic_store_n(&slot[which], method, __ATOMIC_RELEASE); };
    put(kState, reinterpret_cast<void*>(&state));
    put(kType, reinterpret_cast<void*>(&device_type));
    put(kConnected, reinterpret_cast<void*>(&connected));
    put(kDevices, reinterpret_cast<void*>(&devices));
    if (prot == PROT_READ && mprotect(reinterpret_cast<void*>(first), last - first, prot) != 0) {
        MLR_LOGW(kTag, "mprotect(0x%llx, R) failed (errno %d): the page stays writable", static_cast<unsigned long long>(first), errno);
    }
    return true;
}

bool connect_driver(const loader::LoadedImage& img, bool running) {
    const loader::ParsedSection* text = img.parsed.find_section("__TEXT", "__text");
    const auto* code = text ? static_cast<const uint32_t*>(img.vm_to_host(text->addr)) : nullptr;
    if (!code) return false;
    ImageReader reader{&img};
    Program p;
    p.text_at = reinterpret_cast<uint64_t>(code);
    p.text = code;
    p.text_words = text->size / 4;
    p.pointer = &ImageReader::pointer;
    p.wide = &ImageReader::wide;
    p.ctx = &reader;
    const Places places = find_places(p);
    if (!places.missing.empty()) {
        MLR_LOGW(kTag, "This build of the game keeps its controller support elsewhere (not found: %s): the program stays as it is, "
                 "the controller works as a mouse and keys", places.missing.c_str());
        return false;
    }
    g_allocate = reinterpret_cast<AllocateFn>(places.allocate);
    g_allocate_tag = places.allocate_tag;
    std::array<game::VerifiedInsnPatch, std::tuple_size_v<decltype(places.code)>> words;
    for (size_t i = 0; i < words.size(); ++i) {
        const CodeWrite& w = places.code[i];
        words[i] = {i < 3 ? "a controller can be chosen" : "the chosen input mode is kept", w.at - img.base, w.expected, w.replacement};
    }
    // The words first: they are compared before anything is written, so a refusal leaves the whole program as it was.
    // Without a device behind it, the choice they allow is not taken by the game itself.
    if (!(running ? game::apply_patch_group_live : game::apply_patch_group)(img.base, words.data(), words.size(), "controller support")) {
        return false;
    }
    if (!replace_methods(img, places.driver_table)) return false;
    MLR_LOGI(kTag, "The game's device manager asks the runtime for controllers now (driver's table +0x%llx, allocator +0x%llx)",
             static_cast<unsigned long long>(places.driver_table - img.base),
             static_cast<unsigned long long>(places.allocate - img.base));
    return true;
}

// ---------------------------------------------------------------- the profile

class PathOfExileProfile final : public game::GameProfile {
public:
    const char* id() const override { return "pathofexile"; }
    const char* bundle_id() const override { return "com.GGG.PathOfExile"; }
    const char* display_name() const override { return "Path of Exile"; }
    const char* bundle_name() const override { return "PathOfExileClient.app"; }
    const char* executable_name() const override { return "Path of Exile"; }
    // The game ran without a profile before this one: the core gives it the same as then.
    bool whole_core_set(const game::RunnerConfig&) const override { return true; }
    // Its function that binds a pipeline returns without a call when the VkPipeline is still null, and the draws after it are
    // skipped; the two threads that make them store it when their call has returned.
    bool goes_on_without_pipelines() const override { return true; }

    void patch_image(const game::GameImage& img) override {
        const std::lock_guard lock(mutex_);
        program_ = img.image;
        if (!wanted_ && !(img.cfg && img.cfg->game_gamepad)) {
            MLR_LOGI(kTag, "The game's own controller support is off (the panel's Profile page): the program stays as it is");
            return;
        }
        turn_on(/*running=*/false);
    }

    int reads_controllers() const override { return g_on.load(std::memory_order_acquire) ? 1 : 0; }

    bool set_own_gamepad(bool on) override {
        const std::lock_guard lock(mutex_);
        wanted_ = on;
        if (!on) {
            if (g_on.exchange(false, std::memory_order_acq_rel)) {
                MLR_LOGI(kTag, "The game's own controller support turned off: no controller for the game any more");
            }
            return true;
        }
        return !program_ || turn_on(/*running=*/true);  // not mapped yet: patch_image looks at wanted_
    }

private:
    bool turn_on(bool running) {
        if (g_on.load(std::memory_order_relaxed)) return true;
        // A second try after a failure would find its own changes and take them for another build.
        if (!tried_) connected_ = connect_driver(*program_, running);
        tried_ = true;
        if (!connected_) return false;
        g_on.store(true, std::memory_order_release);
        MLR_LOGI(kTag, "The game's own controller support is on%s", running ? ", turned on while the game runs" : "");
        return true;
    }

    std::mutex mutex_;
    const loader::LoadedImage* program_ = nullptr;
    bool tried_ = false;
    bool connected_ = false;  // our driver is in the place of the empty one
    bool wanted_ = false;
};

PathOfExileProfile g_profile;
const game::ProfileRegistration g_registration{&g_profile};

}  // namespace
}  // namespace machlator::profiles::pathofexile
