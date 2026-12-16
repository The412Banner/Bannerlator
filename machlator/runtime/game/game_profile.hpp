#pragma once

// A game profile: everything the runtime knows about one particular game. The core (loader, Darwin layer, ObjC
// runtime, frameworks, Metal -> Vulkan, the runner in game_runner.cpp) knows no game; what one game needs on top of it
// (verified binary patches, served config files, config variables, memory budgets, traces of its middleware) lives in
// runtime/profiles/<id>/ behind this interface. A profile is optional: without one the runner starts the executable
// with the core alone.
//
// A profile registers itself (ProfileRegistration at namespace scope of its own source file), so the core holds no
// reference to any profile and builds without them.

#include <cstdint>
#include <string>
#include <vector>

namespace machlator::loader {
struct LoadedImage;
}

namespace machlator::game {

struct RunnerConfig;
struct MarkerSettings;

// A config variable of the game ("cvar"), as the launcher's in-game panel reads and changes it through the profile.
enum class GameVarType : int { Unknown = 0, Bool = 1, Int = 2, Float = 3 };

enum class GameVarMode : int {
    Absolute = 0,  // the value itself
    Scale = 1,     // the game's own value multiplied by the argument
};

struct GameVarValue {
    bool found = false;
    GameVarType type = GameVarType::Unknown;
    float current = 0.0f;   // what the variable holds now
    float game = 0.0f;      // what the game set (the value an override replaced; == current without one)
    bool overridden = false;
};

// The main executable once it is mapped, with what a profile needs to decide its patches.
struct GameImage {
    loader::LoadedImage* image = nullptr;
    const RunnerConfig* cfg = nullptr;
    const MarkerSettings* markers = nullptr;
    bool ray_tracing = false;  // the Vulkan device has ray queries
};

class GameProfile {
public:
    virtual ~GameProfile() = default;

    // --- Identity -------------------------------------------------------------------------------------------------
    virtual const char* id() const = 0;               // short name the launcher passes, e.g. "cp2077"
    virtual const char* bundle_id() const = 0;        // CFBundleIdentifier of the game's .app
    // Every CFBundleIdentifier the profile is for: a game's copies from different stores may differ in it.
    virtual bool is_bundle(const std::string& id) const { return id == bundle_id(); }
    // The core registers its whole Foundation / libSystem set and placeholder classes, as for a game without a profile.
    virtual bool whole_core_set(const RunnerConfig& cfg) const {
        (void)cfg;
        return false;
    }
    // What -[NSBundle bundleIdentifier] answers to the game. The real id by default; a profile whose game was brought
    // up with another one (its caches and settings folders are named after it) keeps that.
    virtual const char* reported_bundle_id() const { return bundle_id(); }
    virtual const char* display_name() const = 0;     // for the log banner
    virtual const char* bundle_name() const = 0;      // "<Name>.app" inside the game folder
    virtual const char* executable_name() const = 0;  // file in <bundle>/Contents/MacOS/

    // --- Start-up hooks, in the order the runner calls them ---------------------------------------------------------
    // The process is set up (HOME, TMPDIR, working directory, path mappings) and nothing of the runtime is created
    // yet: served copies of game files, checks of the game folder.
    virtual void prepare(const RunnerConfig& cfg) { (void)cfg; }

    // A game that calls Vulkan itself (graphics/mvk): its program was read, and it leaves out a draw whose pipeline has not
    // been made yet instead of waiting. The runtime then builds its pipelines in the order the picture needs them from the
    // first one on (mvk/late_pipelines.hpp); of other games it finds that out while they run.
    virtual bool goes_on_without_pipelines() const { return false; }

    // The game runs in its own low-memory mode with the memory it is told it has. The Metal layer then places MTLHeap
    // resources in the heap's blocks by default.
    virtual bool low_memory_mode() { return false; }

    // Shaders that get RelaxedPrecision (fp16 math, experiment P3) when no machlator_relaxed_precision marker says
    // otherwise: words "fs", "cs" or tag prefixes such as "fs:8b3c". nullptr / empty = off. The tags are this game's
    // shaders: a 4-digit prefix also matches unrelated shaders of other games.
    virtual const char* relaxed_precision_shaders() const { return nullptr; }

    // Shader cache files of the game that are translated to SPIR-V in the background while it starts.
    virtual std::vector<std::string> shader_caches(const RunnerConfig& cfg) {
        (void)cfg;
        return {};
    }

    // Called for every export a guest image binds: a wrapper for it, or `addr` unchanged.
    virtual void* intercept_export(const std::string& image_basename, const std::string& name, void* addr) {
        (void)image_basename;
        (void)name;
        return addr;
    }

    // The main executable is mapped and the CPU compatibility patches of the core are applied; its ObjC metadata is
    // not registered yet. Verified binary patches go here.
    virtual void patch_image(const GameImage& img) { (void)img; }

    // ... and after the ObjC metadata is registered, before the static initializers run: config variables, state
    // logs, hooks into the Metal layer.
    virtual void image_ready(const GameImage& img) { (void)img; }

    // --- The player's controller --------------------------------------------------------------------------------------
    // Whether the game reads controllers by itself at the moment: 1 yes, 0 no, -1 the profile does not say (then what the
    // game's code names decides: core/controller_use.hpp). When it does not, the launcher can make a controller a mouse
    // and keys.
    virtual int reads_controllers() const { return -1; }
    // The panel's switch "The game's own controller support", for a game whose program contains it although its Mac build
    // does not offer it. Before the start and while the game runs. False: this copy of the game does not allow it.
    virtual bool set_own_gamepad(bool on) {
        (void)on;
        return false;
    }

    // --- Config variables (the launcher's in-game graphics panel) ------------------------------------------------------
    virtual bool vars_ready() { return false; }
    virtual GameVarValue var_get(const char* group, const char* name, GameVarType hint) {
        (void)group;
        (void)name;
        (void)hint;
        return {};
    }
    virtual bool var_set(const char* group, const char* name, GameVarType hint, GameVarMode mode, float arg) {
        (void)group;
        (void)name;
        (void)hint;
        (void)mode;
        (void)arg;
        return false;
    }
    virtual bool var_reset(const char* group, const char* name) {
        (void)group;
        (void)name;
        return false;
    }
};

// Adds a profile to the registry. The object must live for the whole process.
void register_profile(GameProfile* profile);

struct ProfileRegistration {
    explicit ProfileRegistration(GameProfile* profile) { register_profile(profile); }
};

// By id() or by a bundle id the profile is for (is_bundle); null when no such profile is built in.
GameProfile* find_profile(const std::string& id_or_bundle_id);

// Ids of the registered profiles, comma separated (for the log).
std::string registered_profile_ids();

// The profile of the game that run_game is starting or running; null before the start and for a game without one.
GameProfile* active_profile();
void set_active_profile(GameProfile* profile);

}  // namespace machlator::game
