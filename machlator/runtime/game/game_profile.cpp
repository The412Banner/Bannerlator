#include "game_profile.hpp"
#include "engine_module.hpp"

#include <atomic>

namespace machlator::game {
namespace {

// Filled by static initializers of the profiles' source files: a function-local static, so it exists whichever
// file's initializers run first.
std::vector<GameProfile*>& registry() {
    static std::vector<GameProfile*> profiles;
    return profiles;
}

std::atomic<GameProfile*> g_active{nullptr};

}  // namespace

void register_profile(GameProfile* profile) {
    if (profile) registry().push_back(profile);
}

GameProfile* find_profile(const std::string& id_or_bundle_id) {
    if (id_or_bundle_id.empty()) return nullptr;
    for (GameProfile* p : registry()) {
        if (id_or_bundle_id == p->id() || p->is_bundle(id_or_bundle_id)) return p;
    }
    return nullptr;
}

std::string registered_profile_ids() {
    std::string out;
    for (GameProfile* p : registry()) {
        if (!out.empty()) out += ", ";
        out += p->id();
    }
    return out;
}

// --- engine modules (engine_module.hpp) ---------------------------------------------------------------------------

namespace {
std::vector<EngineModule*>& engines() {
    static std::vector<EngineModule*> list;
    return list;
}
std::vector<ImageHook>& image_hooks() {
    static std::vector<ImageHook> list;
    return list;
}
}  // namespace

void register_image_hook(ImageHook hook) {
    if (hook) image_hooks().push_back(hook);
}

void run_image_hooks(loader::LoadedImage& img, const RunnerConfig& cfg) {
    for (ImageHook h : image_hooks()) h(img, cfg);
}

void register_engine(EngineModule* engine) {
    if (engine) engines().push_back(engine);
}

EngineModule* find_engine_for(const std::string& app_bundle_dir) {
    for (EngineModule* e : engines()) {
        if (e->matches(app_bundle_dir)) return e;
    }
    return nullptr;
}

GameProfile* active_profile() { return g_active.load(std::memory_order_acquire); }

void set_active_profile(GameProfile* profile) { g_active.store(profile, std::memory_order_release); }

}  // namespace machlator::game
