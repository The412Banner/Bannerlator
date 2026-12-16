#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../loader/macho_mapper.hpp"
#include "../loader/symbol_resolver.hpp"

namespace machlator::objc {

using SEL = const char*;
using IMP = void*;
struct ObjcClass;

struct ObjcObject {
    ObjcClass* isa = nullptr;
    // Host-managed objects carry refcount/magic; guest subclasses follow isa layout.
};

// Selector-name hash for the method tables: heterogeneous lookup (find(const char*) / find(string_view)) without
// building a std::string per lookup, which allocated for every selector longer than 22 characters.
struct SelNameHash {
    using is_transparent = void;
    size_t operator()(std::string_view s) const noexcept { return std::hash<std::string_view>{}(s); }
};
using MethodTable = std::unordered_map<std::string, IMP, SelNameHash, std::equal_to<>>;

struct ObjcClass {
    ObjcClass* isa = nullptr;         // metaclass
    ObjcClass* superclass = nullptr;
    void* cache_buckets = nullptr;
    uint64_t cache_mask = 0;
    const char* name = nullptr;
    size_t instance_size = sizeof(ObjcObject);
    MethodTable methods;
    bool is_metaclass = false;
    // Index of this class in the per-thread object counters (objc_runtime.cpp, ThreadStats; 0 = none, the shared
    // atomics below are used). Set once when the class is created.
    uint32_t stats_index = 0;
    // Host-allocated instances (alloc_object): alive now, created so far, and -autorelease / objc_autorelease calls
    // that were NOT honoured because the class is not pool-managed (see set_pool_managed). Logged by
    // log_object_stats. Since the runtime audit O4 these shared atomics are only written on the legacy paths (see
    // set_legacy_paths) or for a class without a stats_index; otherwise each thread counts into its own block and
    // log_object_stats adds both up.
    std::atomic<int64_t> live{0};
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> autorelease_ignored{0};
    // true: an autoreleased instance is released when the thread's autorelease pool is popped (Cocoa semantics).
    // false: autorelease is a counted no-op, as before 0.1.96 -- the object keeps that reference for ever. Only
    // classes whose host code holds its references correctly (retains what it stores) are switched to true.
    std::atomic<bool> pool_managed{false};
    // For a class that is not pool-managed: an instance the game autoreleases becomes owed to the pool, as one a
    // convenience constructor made (autorelease_owed): released with the pool once a use that keeps no pointer vouched
    // for it, left as before otherwise. NSString and NSMutableString (set_owed_on_autorelease).
    std::atomic<bool> owed_on_autorelease{false};
    // Classes of the game's images (register_macho_objc_metadata): their own .cxx_construct / .cxx_destruct and
    // -dealloc (the compiler's C++ / ARC ivar constructors and destructors, the class's own clean-up), and whether
    // this class or one above it has any of them. Set once at registration, before any instance exists.
    IMP own_cxx_construct = nullptr;
    IMP own_cxx_destruct = nullptr;
    IMP own_dealloc = nullptr;
    // Its own +initialize, sent before the first message (run_initialize). `initializing` is under g_initialize_mtx.
    IMP own_initialize = nullptr;
    std::atomic<bool> needs_initialize{false};
    bool initializing = false;
    bool lifecycle_in_chain = false;
    // This class or one above it has its own .cxx_construct: run at every +alloc, life cycle switch or not.
    bool cxx_construct_in_chain = false;
    // A class of the game's images from this one up overrides +alloc / +allocWithZone: (Unreal's FApplePlatformObject
    // classes take their memory from the engine's allocator and free it in their own -dealloc). With the object life
    // cycle on, objc_alloc / +alloc / +new send them as objc4 does.
    bool custom_alloc = false;
    bool custom_alloc_with_zone = false;
    bool from_game = false;  // registered from a game image (register_macho_objc_metadata)
};

// Method cache statistics of objc_msgSend (slow-path lookups = cache misses, entries = cached (isa, SEL) pairs).
struct ImpCacheStats {
    uint64_t slow_lookups = 0;
    uint64_t entries = 0;
    uint64_t capacity = 0;
    uint64_t invalidations = 0;
};
ImpCacheStats imp_cache_stats();

struct ObjcSuper {
    ObjcObject* receiver = nullptr;
    ObjcClass* super_class = nullptr;
};

// Registers a host shim Objective-C class and its metaclass (e.g. NSObject, NSString, NSWindow, MTLDevice).
ObjcClass* register_class(
    const char* name,
    ObjcClass* superclass,
    size_t instance_size = sizeof(ObjcObject));

void register_method(ObjcClass* cls, const char* sel_name, IMP imp);
void register_class_method(ObjcClass* cls, const char* sel_name, IMP imp);

ObjcClass* lookup_class(const char* name);
// Classes of the game's images whose own instance methods include `sel` (not inherited), in name order.
std::vector<ObjcClass*> game_classes_implementing(const char* sel);
SEL register_selector(const char* name);

// Allocates a host ObjC object backed by an arbitrary C++ subclass of ObjcObject.
ObjcObject* alloc_object(ObjcClass* cls, size_t size_bytes);
void retain_object(ObjcObject* obj);
// Retains a host object only while it still has a reference (the count is above 0); false once its last release has
// begun. For a side table that holds an object unretained: look it up under the table's lock (the dtor removes it
// under the same lock before the memory goes), then try_retain_object there.
bool try_retain_object(ObjcObject* obj);
void release_object(ObjcObject* obj);
// A __weak variable of the host's own (objc_storeWeak / objc_loadWeakRetained): `slot` starts as nullptr, stays at one
// address while it holds an object, and is set back to nullptr before its memory goes.
void* weak_store(void** slot, void* value);
void* weak_load_retained(void** slot);  // +1, or nullptr once the object's last reference is gone
int64_t retain_count(const ObjcObject* obj);
// Host objects only: `dtor` runs when the last reference is released, just before the memory is freed.
void set_object_dtor(ObjcObject* obj, void (*dtor)(ObjcObject*));
// objc_setAssociatedObject for host code (policy as in objc/runtime.h): a retained value is released when `obj` goes,
// before its destructor runs.
void set_associated_object(void* obj, const void* key, void* value, uintptr_t policy);

// A host object whose C++ part is really constructed and destroyed: alloc_object() returns calloc'ed memory, so
// without this the default member initializers never run and std::vector / std::string members are never freed.
// T's destructor runs when the last reference is released (it replaces set_object_dtor for the object).
template <typename T, typename... Args>
T* make_object(ObjcClass* cls, Args&&... args) {
    static_assert(std::is_base_of_v<ObjcObject, T>, "make_object<T>: T must derive from ObjcObject");
    ObjcObject* raw = alloc_object(cls, sizeof(T));
    ObjcClass* isa = raw->isa;
    T* obj = new (raw) T(std::forward<Args>(args)...);
    obj->isa = isa;
    set_object_dtor(obj, +[](ObjcObject* o) { static_cast<T*>(o)->~T(); });
    return obj;
}

// --- Autorelease pools --------------------------------------------------------------------------------------------
// Per-thread pool stack with objc4 semantics: objc_autoreleasePoolPush / Pop, NSAutoreleasePool (init = push,
// release / drain = pop) and -autorelease. An object autoreleased on a thread with no pool is released when the
// thread exits (objc4 does the same). Only instances of pool-managed classes take part (ObjcClass::pool_managed).
void* autorelease_pool_push();
void autorelease_pool_pop(void* token);
ObjcObject* autorelease_object(ObjcObject* obj);  // returns obj
// objc_retainAutorelease of the game: the pool gives back the very reference this call takes, so the pair changes
// nothing for whoever else holds the object, also where an autorelease alone is not honoured. Clang writes it in front
// of every use of an inner pointer (-UTF8String): Unity 6 did 4400 of them a second on its debug group names, and each
// left one reference for good (0.3.75). On a thread with no pool open it is as before. `ra`: see autorelease_object.
ObjcObject* retain_autorelease(ObjcObject* obj, const void* ra);
// An object of a class that is not pool-managed, handed to the game at +0 by a convenience constructor: its one
// reference is released when the pool that is innermost now closes, but only if a use that keeps no pointer to it
// vouched for it in the meantime (vouch_unkept). Otherwise it stays, as every such object did before 0.3.65. Nothing
// happens on a thread with no pool open, with autorelease off or on the legacy paths. Returns obj.
ObjcObject* autorelease_owed(ObjcObject* obj);
// Called by a host method that reads `obj` and keeps no pointer to it (-setLabel: on a Metal object). Any pointer.
void vouch_unkept(void* obj);
// Called where host code stores `obj` by plain pointer, without a reference of its own: it is not released by its pool.
void keep_owed(void* obj);
// For a getter of ours that builds its answer with such a constructor: on macOS that answer lives as long as the
// object it was asked of, so it is not for a pool to release.
inline void* kept(void* obj) {
    keep_owed(obj);
    return obj;
}
// A number, array or dictionary a literal of the game made (@(1.0f), @[...], @{...}): its factory method hands it out
// with one reference too many, because much of the host code that such objects are given to keeps them by plain pointer
// and nothing says when the last use is over. mark_factory_ref notes that the reference is there; a host method that has
// read the object, keeps nothing of it and knows its caller holds a reference of its own gives it back with
// drop_factory_ref (nothing happens without the mark, or when the mark's reference is the only one).
void mark_factory_ref(ObjcObject* obj);
void drop_factory_ref(void* obj);
// A method body for -setX:(id) methods that do nothing but may be given such an object: vouch_unkept(arg).
void unkept_arg_method(void* self, SEL op, void* arg);
class AutoreleasePoolScope {
public:
    AutoreleasePoolScope() : token_(autorelease_pool_push()) {}
    ~AutoreleasePoolScope() { autorelease_pool_pop(token_); }
    AutoreleasePoolScope(const AutoreleasePoolScope&) = delete;
    AutoreleasePoolScope& operator=(const AutoreleasePoolScope&) = delete;

private:
    void* token_;
};
// --- Object life cycle of the game's classes (0.1.74) -------------------------------------------------------------
// Instances of classes from the game's images get what objc4 gives them: their classes' .cxx_construct (root first)
// at +alloc, and at the last release -dealloc (the game's own; NSObject's is empty here) followed by .cxx_destruct
// (leaf first), which releases ARC ivars and destroys C++ ivars. Before 0.1.74 none of it ran: every ivar such an
// object held (UE's CommandBufferFenceImpl -> NSCondition, ~15 per frame in Stray) lived for ever.
// The switch (off by default since 0.1.77) covers -dealloc and .cxx_destruct. The constructors run whatever it says
// (0.3.30): a C++ ivar left all zero breaks the object at its first use (Unity's movie resource loader signals a
// semaphore its constructor makes: Paralives crashed on a null one). What they make is not destroyed with the switch off.
void set_object_lifecycle(bool on);
bool object_lifecycle();

// --- Frame autorelease pool (0.1.74; switched on by an engine module) ----------------------------------------------
// A thread that presents frames gets a pool of the runtime's own, nested in the game's pools and renewed after each
// frame it presents, at the first moment no pool of the game is open above it. It releases what the game's outer
// pool of that thread would only release at thread exit (Metal objects returned at +0 that the runtime autoreleases:
// encoders, descriptors, dates; Stray kept ~140 more of them a second). Never a pool of the game is popped.
void set_frame_pools(bool on);
void autorelease_frame_presented();  // the calling thread presented a frame

// --- Autorelease checkpoint (workaround for a game bug, docs/workarounds.md) -------------------------------------
// The game's frame-generation present thread (vm 0x103a96518) sends -nextDrawable, -commandBuffer and
// -blitCommandEncoder in a loop without ever opening an autorelease pool, so on a pool-less thread every one of those
// +0 objects stayed alive until the thread exits (never). The Cyberpunk 2077 profile arms a checkpoint at the
// loop's end-of-iteration std::mutex::lock call (return address vm 0x103a969c0) after checking the instruction bytes
// there; the libc++ bridge's mutex lock calls autorelease_checkpoint with its return address. On a hit with no pool
// open, the objects that thread autoreleased since the previous hit are released, like an @autoreleasepool around
// each iteration would.
extern std::atomic<uintptr_t> g_autorelease_checkpoint_ra;  // 0 = not armed
void autorelease_checkpoint_hit();
inline void autorelease_checkpoint(const void* return_address) {
    const uintptr_t ra = g_autorelease_checkpoint_ra.load(std::memory_order_relaxed);
    if (ra != 0 && reinterpret_cast<uintptr_t>(return_address) == ra) autorelease_checkpoint_hit();
}

// --- A/B switch for the runtime audit items O4 and O10 (docs/runtime-audit.md) ----------------------------------
// false (the default) = the new paths: lock-free raw-class map in normalize_class, per-thread object / autorelease
// counters, a per-thread free list of NSAutoreleasePool objects, -isKindOfClass: / objc_opt_isKindOfClass without
// g_objc_mtx, a lookup cache for objc_msgSendSuper2, and the objc_autoreleaseReturnValue ->
// objc_retainAutoreleasedReturnValue hand-off (the `mov x29, x29` return-value handshake).
// true = the paths as they were before (shared_mutex, shared atomics, calloc'ed pools, mutex, no handshake).
// Call it once at startup, before the game runs; it logs one "ObjC runtime paths" line with the mode. Without a
// call, register_objc_runtime logs the default.
void set_legacy_paths(bool legacy);
bool legacy_paths();

// Diagnostic switch (marker file machlator_no_autorelease): false = every autorelease is a no-op again.
void set_autorelease_enabled(bool enabled);
bool autorelease_enabled();
void set_pool_managed(ObjcClass* cls, bool managed);
void set_owed_on_autorelease(ObjcClass* cls, bool on);  // see ObjcClass::owed_on_autorelease
// Marks every registered class whose name starts with one of `prefixes`; returns how many were marked.
size_t set_pool_managed_by_prefix(std::initializer_list<const char*> prefixes);
// One "ObjC objects" log line: live / created-per-frame counts of the busiest classes, autorelease pool activity,
// and the classes whose autoreleases were ignored; then one "ObjC paths" line: the O4 / O10 fast paths
// (NSAutoreleasePool objects reused, objc_msgSendSuper2 cache, isKindOfClass, return-value handshake).
// `frames` = frames presented in the window.
void log_object_stats(double secs, uint64_t frames);

// Context for log lines elsewhere in the runtime. game_vm_address: the game vm address of a host address inside the
// main executable, 0 outside it (or before register_macho_objc_metadata). object_class: the host class of an object
// (guest classes mapped to their host ObjcClass), nullptr for nil or a pointer that cannot be an object.
uint64_t game_vm_address(const void* host_addr);
const ObjcClass* object_class(const void* obj);

// Parses __objc_classlist and patches __objc_selrefs / __objc_imageinfo on a loaded Mach-O image. For the main
// executable it also records the image range (call sites in log lines are given as game vm addresses) and arms the
// autorelease checkpoint above.
void register_macho_objc_metadata(const loader::LoadedImage& img);
// Called with the array literals (@[...] of constants) of every image registered from then on: the objects of its
// __objc_arrayobj section, 24 bytes each {isa = NSConstantArray, count, objects}.
void set_constant_array_hook(void (*fn)(void* first, size_t count));
// The same for dictionary literals (@{...} of constants): __objc_dictobj, 40 bytes each {isa = NSConstantDictionary,
// options, count, keys, objects}.
void set_constant_dictionary_hook(void (*fn)(void* first, size_t count));
// Sends the +load of the classes and categories registered since the last call. Once the images' import stubs are
// executable, before their static initializers.
void run_pending_loads();

// Registers all 32 libobjc.A.dylib symbols (and NSObject class/metaclass) into SymbolResolver.
void register_objc_runtime(loader::SymbolResolver& resolver);

// Native ARM64 dispatchers
extern "C" void* mlr_objc_msgSend(void* self, SEL op, ...);
extern "C" void* mlr_objc_msgSendSuper2(ObjcSuper* sup, SEL op, ...);
extern "C" void* mlr_objc_msgSendSuper(ObjcSuper* sup, SEL op, ...);  // search starts at sup->super_class itself

// Gives the three block isa words (_NSConcreteStackBlock, ...) Objective-C classes with -retain / -release / -copy,
// so a block answers messages and class_getMethodImplementation like an object. Called by an engine module whose
// games treat blocks as objects (Unreal Engine 4); other games keep the behaviour they were tested with.
void register_block_classes();

}  // namespace machlator::objc
