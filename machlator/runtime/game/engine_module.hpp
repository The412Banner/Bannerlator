#pragma once

// An engine module: what the runtime does for every game built on one engine family (Unreal Engine 4, later 5),
// between the core (all games) and a game profile (one game). It lives in runtime/engines/<id>/ and registers itself
// (EngineRegistration at namespace scope of its own source file), so the core holds no reference to any engine and
// builds without them.
//
// The runner picks the module whose matches() recognises the game's bundle; at most one is active.

#include <string>
#include <vector>

namespace machlator::loader {
class SymbolResolver;
class DyldRuntime;
struct LoadedImage;
}

namespace machlator::game {

struct RunnerConfig;

class EngineModule {
public:
    virtual ~EngineModule() = default;

    virtual const char* id() const = 0;            // "ue4"
    virtual const char* display_name() const = 0;  // for the log

    // True when the bundle (the .app folder, absolute path) is a game of this engine. Looks at the bundle's layout
    // only (the same evidence the launcher shows on the game's card).
    virtual bool matches(const std::string& app_bundle_dir) const = 0;

    // Host implementations of what games of this engine import beyond the core's. Called after every core shim is
    // registered: a module only fills names nobody else provides.
    virtual void register_host_symbols(loader::SymbolResolver& resolver, loader::DyldRuntime& dyld) = 0;

    // The game's shader libraries (.metallib) that lie in the bundle as files of their own, for what the runtime builds
    // before the game starts. Read only.
    virtual std::vector<std::string> shader_libraries(const std::string& /*app_bundle_dir*/) const { return {}; }
};

void register_engine(EngineModule* engine);

struct EngineRegistration {
    explicit EngineRegistration(EngineModule* engine) { register_engine(engine); }
};

// The registered module that recognises the bundle; null when none does.
EngineModule* find_engine_for(const std::string& app_bundle_dir);

// What an engine family needs done to one of its own libraries, whatever the bundle looks like (Unity's player): called
// for every dylib and bundle of the game once it is mapped and bound, before its initializers. The hook recognises its
// library by itself. Registered like a module, so the core builds without any.
using ImageHook = void (*)(loader::LoadedImage& img, const RunnerConfig& cfg);
void register_image_hook(ImageHook hook);
void run_image_hooks(loader::LoadedImage& img, const RunnerConfig& cfg);

struct ImageHookRegistration {
    explicit ImageHookRegistration(ImageHook hook) { register_image_hook(hook); }
};

}  // namespace machlator::game
