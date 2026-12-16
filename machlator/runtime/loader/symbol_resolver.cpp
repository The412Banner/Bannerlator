#include "symbol_resolver.hpp"

#include <sys/mman.h>
#include <unistd.h>

#include "../core/logger.hpp"

namespace machlator::loader {
namespace {
constexpr const char* kTag = "MLR_SYM";

// CyPort MIT-inspired GOG Galaxy SignIn 1s timeout shim: avoids 15s stall waiting for absent desktop client.
using GalaxyUserFn = void* (*)();
using SignInGalaxyFn = void (*)(void*, bool, uint32_t, void*);
GalaxyUserFn g_real_galaxy_user = nullptr;
SignInGalaxyFn g_real_sign_in_galaxy = nullptr;

void mlr_sign_in_galaxy(void* self, bool require_online, uint32_t timeout, void* listener) {
    uint32_t t = timeout > 1u ? 1u : timeout;
    MLR_LOGI(kTag, "SignInGalaxy(timeout=%us -> %us)", timeout, t);
    g_real_sign_in_galaxy(self, require_online, t, listener);
}

void* mlr_galaxy_user() {
    void* user = g_real_galaxy_user ? g_real_galaxy_user() : nullptr;
    if (!user) return user;
    void** vtable = *reinterpret_cast<void***>(user);
    void** slot = &vtable[8];  // IUser::SignInGalaxy
    if (*slot == reinterpret_cast<void*>(&mlr_sign_in_galaxy)) return user;
    long page = sysconf(_SC_PAGESIZE);
    uintptr_t start = reinterpret_cast<uintptr_t>(slot) & ~(static_cast<uintptr_t>(page) - 1);
    if (mprotect(reinterpret_cast<void*>(start), static_cast<size_t>(page), PROT_READ | PROT_WRITE) == 0) {
        g_real_sign_in_galaxy = reinterpret_cast<SignInGalaxyFn>(*slot);
        *slot = reinterpret_cast<void*>(&mlr_sign_in_galaxy);
        MLR_LOGI(kTag, "Wrapped IUser(%p)::SignInGalaxy with 1s timeout", user);
    }
    return user;
}

// Scoped pthread_rwlock holders (the analysis does not follow these; the tables are private to SymbolResolver and
// every access below takes one of them).
class ReadLock {
public:
    explicit ReadLock(pthread_rwlock_t& l) : l_(l) { pthread_rwlock_rdlock(&l_); }
    ~ReadLock() { pthread_rwlock_unlock(&l_); }
    ReadLock(const ReadLock&) = delete;
    ReadLock& operator=(const ReadLock&) = delete;

private:
    pthread_rwlock_t& l_;
};

class WriteLock {
public:
    explicit WriteLock(pthread_rwlock_t& l) : l_(l) { pthread_rwlock_wrlock(&l_); }
    ~WriteLock() { pthread_rwlock_unlock(&l_); }
    WriteLock(const WriteLock&) = delete;
    WriteLock& operator=(const WriteLock&) = delete;

private:
    pthread_rwlock_t& l_;
};
}

std::string dylib_basename(const std::string& path) {
    if (path.empty()) return path;
    auto slash = path.find_last_of('/');
    return (slash == std::string::npos) ? path : path.substr(slash + 1);
}

SymbolResolver::~SymbolResolver() {
    pthread_rwlock_destroy(&tables_lock_);
}

void SymbolResolver::register_host_symbol(const std::string& name, void* addr) {
    WriteLock lock(tables_lock_);
    host_symbols_[name] = addr;
}

void SymbolResolver::register_host_library_symbol(
    const std::string& lib_basename,
    const std::string& name,
    void* addr) {
    WriteLock lock(tables_lock_);
    void*& slot = lib_symbols_[lib_basename][name];
    void* const replaced = slot;
    slot = addr;
    // The flat table (flat-namespace lookups, dlsym(RTLD_DEFAULT)): the first library to register a name keeps it, but
    // a later registration by the SAME library replaces its own earlier entry there too, as it does in the library
    // table. Without that, an image bound with -undefined dynamic_lookup got a library's first (fallback) version while
    // two-level imports of that library got the later, real one. Songs of Conquest (Unity Mono, 0.1.95):
    // libmonobdwgc-2.0.dylib resolves thread_suspend / thread_get_state flat and got the KERN_FAILURE fallbacks
    // of darwin_compat_shims instead of the Mach thread suspension of darwin_libsystem_ext that replaces them.
    auto [it, inserted] = host_symbols_.try_emplace(name, addr);
    if (!inserted && replaced != nullptr && it->second == replaced) it->second = addr;
}

bool SymbolResolver::has_library(const std::string& lib_basename) const {
    ReadLock lock(tables_lock_);
    auto it = lib_symbols_.find(lib_basename);
    return it != lib_symbols_.end() && !it->second.empty();
}

void SymbolResolver::reserve_macho_exports(size_t strong, size_t weak) {
    WriteLock lock(tables_lock_);
    if (strong) macho_strong_exports_.reserve(macho_strong_exports_.size() + strong);
    if (weak) macho_weak_exports_.reserve(macho_weak_exports_.size() + weak);
}

void SymbolResolver::forget_macho_exports(const std::vector<std::pair<uintptr_t, uintptr_t>>& ranges) {
    WriteLock lock(tables_lock_);
    macho_strong_exports_.clear();
    macho_weak_exports_.clear();
    for (auto& [lib, symbols] : lib_symbols_) {
        std::erase_if(symbols, [&ranges](const auto& entry) {
            const auto a = reinterpret_cast<uintptr_t>(entry.second);
            for (const auto& [start, end] : ranges) {
                if (a >= start && a < end) return true;
            }
            return false;
        });
    }
}

SymbolResolver::ExportNameStats SymbolResolver::export_name_stats() const {
    ReadLock lock(tables_lock_);
    return name_stats_;
}

std::string_view SymbolResolver::flat_key(std::string_view name, bool name_in_image,
                                          const std::unordered_map<std::string_view, void*>& other) {
    if (name_in_image) {
        ++name_stats_.in_image;
        name_stats_.in_image_bytes += name.size();
        return name;
    }
    if (auto it = other.find(name); it != other.end()) return it->first;
    ++name_stats_.copied;
    name_stats_.copied_bytes += name.size();
    return interned_names_.emplace_back(name);
}

void SymbolResolver::register_macho_export(
    const std::string& image_basename,
    std::string_view name,
    void* addr,
    bool weak,
    bool index_by_library,
    bool name_in_image) {
    if (image_basename == "libGalaxy.dylib" && name == "__ZN6galaxy3api4UserEv" && addr) {
        g_real_galaxy_user = reinterpret_cast<GalaxyUserFn>(addr);
        addr = reinterpret_cast<void*>(&mlr_galaxy_user);
    }
    if (export_interceptor_ && addr) addr = export_interceptor_(image_basename, std::string(name), addr);
    WriteLock lock(tables_lock_);
    if (index_by_library && !image_basename.empty()) {
        if (weak) {
            lib_symbols_[image_basename].try_emplace(std::string(name), addr);
        } else {
            lib_symbols_[image_basename][std::string(name)] = addr;
        }
    }
    // As before with string keys: a strong export replaces an earlier one of the same name, a weak one does not.
    auto& table = weak ? macho_weak_exports_ : macho_strong_exports_;
    if (auto it = table.find(name); it != table.end()) {
        if (!weak) it->second = addr;
        return;
    }
    table.emplace(flat_key(name, name_in_image, weak ? macho_strong_exports_ : macho_weak_exports_), addr);
}

bool SymbolResolver::lookup_tables(const std::string& base, const std::string& sym_name, void*& out) const {
    ReadLock lock(tables_lock_);
    // 1. Exact library match
    if (!base.empty() && base[0] != '<') {
        if (auto lit = lib_symbols_.find(base); lit != lib_symbols_.end()) {
            if (auto sit = lit->second.find(sym_name); sit != lit->second.end()) {
                out = sit->second;
                return true;
            }
        }
    }

    // 2. Host global table
    if (auto hit = host_symbols_.find(sym_name); hit != host_symbols_.end()) {
        out = hit->second;
        return true;
    }

    // 3. Mach-O strong then weak exports
    if (auto mit = macho_strong_exports_.find(sym_name); mit != macho_strong_exports_.end()) {
        out = mit->second;
        return true;
    }
    if (auto wit = macho_weak_exports_.find(sym_name); wit != macho_weak_exports_.end()) {
        out = wit->second;
        return true;
    }
    return false;
}

void* SymbolResolver::resolve(const std::string& lib_name, const std::string& sym_name, bool weak_import,
                              ImportUse use) {
    std::string base = dylib_basename(lib_name);
    if (void* found = nullptr; lookup_tables(base, sym_name, found)) return found;

    if (weak_import) {
        // Visible on purpose: a weak import nobody provides is null, and code that calls it unchecked jumps to 0.
        MLR_LOGW(kTag, "Weak import unresolved (null): %s (%s)", sym_name.c_str(), lib_name.c_str());
        return nullptr;
    }

    {
        std::lock_guard lock(unresolved_mtx_);
        unresolved_symbols_.push_back(base + ":" + sym_name);
    }
    if (unresolved_handler_) {
        void* fallback = unresolved_handler_(lib_name, sym_name, use);
        if (fallback != nullptr) {
            return fallback;
        }
    }
    MLR_LOGW(kTag, "Unresolved import: %s (from %s)", sym_name.c_str(), lib_name.c_str());
    return nullptr;
}

void* SymbolResolver::resolve_missing_weak_call(const std::string& lib_name, const std::string& sym_name) {
    {
        std::lock_guard lock(unresolved_mtx_);
        unresolved_symbols_.push_back(dylib_basename(lib_name) + ":" + sym_name);
    }
    void* stub = unresolved_handler_ ? unresolved_handler_(lib_name, sym_name, ImportUse::kCall) : nullptr;
    MLR_LOGW(kTag, "Weak call target unresolved: %s (%s) -> %s", sym_name.c_str(), lib_name.c_str(),
             stub ? "logging stub (returns 0)" : "null");
    return stub;
}

}  // namespace machlator::loader
