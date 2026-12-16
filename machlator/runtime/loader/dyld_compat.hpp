#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "macho_mapper.hpp"
#include "symbol_resolver.hpp"

namespace machlator::loader {

// Thread safety: load_image (also from the game's dlopen while it runs), the lookups and the image accessors take
// one recursive lock, as dyld's own API lock: a dependency or an initializer that calls dlopen on the same thread
// re-enters it. Loaded images are never unloaded, so LoadedImage pointers and image names stay valid without it.
// find_image_for_address reads a separate table without any lock (signal handlers).
class DyldRuntime {
public:
    explicit DyldRuntime(SymbolResolver& resolver);

    void set_executable_dir(const std::string& dir);

    // Called before the initializers of newly loaded images run (load_image with run_inits, run_all_initializers),
    // with the lock held: the runner makes the trampoline stubs bound into those images executable here.
    void set_before_initializers_hook(std::function<void()> hook);
    // Called for every dylib / bundle once it is mapped and bound, before its initializers (dyld's map_images): the
    // runner registers its ObjC metadata here. Not for the executable (the runner does that after its patches).
    void set_image_mapped_hook(std::function<void(LoadedImage&)> hook);
    // A bundled dylib (by file name, e.g. "libsteam_api.dylib") whose exports the runtime provides itself: it is
    // never mapped, and its imports bind to the host symbols registered under its install name.
    void add_host_provided_dylib(const std::string& basename);
    bool is_host_provided_dylib(const std::string& path_or_name) const;

    // Loads an image and recursively resolves its bundled @executable_path / @rpath dylibs.
    // Apple system frameworks/libs are satisfied by SymbolResolver host shims.
    LoadedImage* load_image(const std::string& path, std::string& out_error, bool run_inits = true);
    void run_all_initializers();

    // Another program takes this one's place (exec): the next load_image starts a new image list, with its executable
    // as image 0 and its own @executable_path and run paths. The old images stay mapped (threads of the old program may
    // still run in them, pointers of theirs may be registered with the runtime) but no lookup finds them any more;
    // crash reports still name their addresses.
    void begin_new_program();

    LoadedImage* find_loaded(const std::string& path_or_name) const;
    void* lookup_symbol(LoadedImage* image, const std::string& name) const;

    uint32_t image_count() const;
    const void* image_header(uint32_t idx) const;
    intptr_t image_vmaddr_slide(uint32_t idx) const;
    const char* image_name(uint32_t idx) const;
    size_t image_span(uint32_t idx) const;

    // Lock-free and async-signal-safe (crash handler, stall sampler): the image whose [header, header + span)
    // holds addr. Returns false when no loaded image does.
    bool find_image_for_address(uintptr_t addr, uintptr_t& image_base, const char*& image_name) const;

    std::string last_error() const;
    SymbolResolver& resolver() { return resolver_; }

private:
    LoadedImage* load_image_locked(const std::string& path, std::string& out_error, bool run_inits);
    std::string resolve_dylib_path(const std::string& dylib_ref, const ParsedImage& parent) const;
    // One line after load_image mapped new images: what was kept out of anonymous memory, and RssAnon / RssFile.
    void log_image_memory(const std::string& path, size_t first_new_image,
                          const SymbolResolver::ExportNameStats& names_before) const;

    struct ImageRange {
        uintptr_t start = 0;
        size_t span = 0;
        const char* name = nullptr;
    };
    static constexpr uint32_t kMaxImageRanges = 64;

    SymbolResolver& resolver_;
    mutable std::recursive_mutex mtx_;  // everything below except the range table
    std::string executable_dir_;
    // Expanded LC_RPATH entries of every image loaded so far (resolve_dylib_path).
    std::vector<std::string> extra_rpaths_;
    std::vector<std::unique_ptr<LoadedImage>> images_;
    std::vector<std::unique_ptr<LoadedImage>> retired_images_;  // of programs replaced by begin_new_program
    std::unordered_map<std::string, LoadedImage*> by_basename_;
    std::unordered_set<std::string> loading_;  // basenames whose dependencies are being loaded (cycle guard)
    uint64_t next_image_id_ = 1;
    mutable std::string last_error_;
    std::function<void()> before_initializers_;
    std::function<void(LoadedImage&)> image_mapped_;
    std::vector<std::string> host_provided_;  // basenames, see add_host_provided_dylib
    // Written under mtx_ (entry first, then the count with release), read without a lock.
    ImageRange ranges_[kMaxImageRanges];
    std::atomic<uint32_t> range_count_{0};
};

}  // namespace machlator::loader
