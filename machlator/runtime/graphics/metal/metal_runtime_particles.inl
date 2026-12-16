// Unreal Engine's particle kernels, built before the game dispatches them: which and why, metal_runtime_particles.hpp.
// Included by metal_runtime_pso_library.inl before create_compute_pipeline, which looks into the file of built pipelines.
//
// Before the game starts, the kernels of the .metallib files in its bundle that are not built yet are built on all the
// compile threads, with a count on the start screen. After kMaxWaitNs the game starts all the same: one thread then goes
// on at the lowest priority, and only while nothing the game waits for is being built.

VkPipeline create_compute_pipeline(MlrMTLFunction* fn, uint32_t x, uint32_t y, uint32_t z,
                                   const uint32_t* stage_in = nullptr, VkPipelineCache into = VK_NULL_HANDLE);

namespace particles {

constexpr size_t kMaxKernels = 3000;                    // of one start; a game can have twice as many (Lies of P: 6300)
constexpr int64_t kMaxWaitNs = 300'000'000'000;         // a start with a game waits for them no longer than that
constexpr size_t kMaxInGame = 500;                      // of those, once the game runs: they wait in memory, 20 KiB each
constexpr uint64_t kMaxPackBytes = 400ull << 20;        // about 100 KiB each
constexpr uint64_t kMinFreeBytes = 2ull << 30;          // the disk has to have that much left
constexpr size_t kMinCacheData = 256;                   // less is a cache without a pipeline in it (its header is 32)

PipelinePack g_pack;
std::atomic<uint64_t> g_used{0}, g_used_ns{0}, g_missed{0};  // pipelines a dispatch had from the file / did not find in it

// What a kernel is known by in the file of built pipelines: the function as it lies in the game's shader file. Unreal
// Engine asks for every function with constant values (tessellationEnabled, vertex_shader_output_size_fc), also for those
// that read none, and such a function has bytes, and a key in the PSO library, of its own. 0.3.82 and 0.3.84 looked for
// that key here, so the game found none of what was built (Oceanhorn 3). Should the values matter to a kernel, the
// pipeline in the file is of another shader, and the driver does not give it out (from_pack).
uint64_t key_of(const MetallibFunction& f) {
    MetallibFunction plain;
    return psolib_fn_key_of(split_specialized_function(f, nullptr, &plain) ? plain : f);
}

// What the game's function `fn` is, told from `f` while its bytes are there.
void recognise(MlrMTLFunction* fn, const MetallibFunction& f) {
    if (f.stage != ShaderStage::Compute) return;
    fn->kind = kernel_kind(f.bitcode.data(), f.bitcode.size());
    if (fn->kind != KernelKind::None) {
        fn->pack_key = key_of(f);
    } else if (fn->spirv_words >= 3000) {
        fn->arg_text = argument_text(f.bitcode.data(), f.bitcode.size(), 240);
    }
}

// For the log, after the kind of a kernel a dispatch had to wait for.
const char* where_it_was(const MlrMTLFunction* fn) {
    return !fn->pack_key ? "" : g_pack.settled(fn->pack_key) ? " (built ahead, but not this way)" : " (not built ahead)";
}

// --- The file, for create_compute_pipeline ---
VkPipelineCache make_cache(const std::vector<uint8_t>& data) {
    VkPipelineCacheCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO};
    ci.initialDataSize = data.size();
    ci.pInitialData = data.empty() ? nullptr : data.data();
    VkPipelineCache cache = VK_NULL_HANDLE;
    return vkCreatePipelineCache(g_vk->device(), &ci, nullptr, &cache) == VK_SUCCESS ? cache : VK_NULL_HANDLE;
}

// The pipeline `made` describes, when an earlier build left it in the file and the driver still knows it by that.
VkPipeline from_pack(const VkComputePipelineCreateInfo& made, uint64_t fn, PipelinePack::Size size) {
    if (!fn || !g_pack.has(fn, size)) return VK_NULL_HANDLE;
    const int64_t t0 = steady_now_ns();
    const std::vector<uint8_t> data = g_pack.read(fn, size);
    const VkPipelineCache cache = data.empty() ? VK_NULL_HANDLE : make_cache(data);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (cache != VK_NULL_HANDLE) {
        VkComputePipelineCreateInfo ci = made;
        ci.flags &= ~static_cast<VkPipelineCreateFlags>(VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR);  // Mesa then reads no cache
        if (g_vk->supports_cache_control()) ci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        if (vkCreateComputePipelines(g_vk->device(), cache, 1, &ci, nullptr, &pipe) != VK_SUCCESS) pipe = VK_NULL_HANDLE;
        vkDestroyPipelineCache(g_vk->device(), cache, nullptr);
    }
    g_used_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
    if (pipe != VK_NULL_HANDLE) {
        g_used.fetch_add(1, std::memory_order_relaxed);
    } else if (g_missed.fetch_add(1, std::memory_order_relaxed) < 16) {
        MLR_LOGW(kTag, "Particle kernels: the pipeline built ahead for %016llx (%ux%ux%u) is not one the driver knows again "
                 "(%zu bytes read)", static_cast<unsigned long long>(fn), size.x, size.y, size.z, data.size());
    }
    return pipe;
}

// --- Finding the kernels ---
struct Kernel {
    uint64_t key = 0;
    KernelKind kind = KernelKind::None;
    MetallibFunction meta;
};
// First the few that many effects share, then the simulations, thousands in a large game: those the game has already made
// a function of before the others.
int build_rank(const Kernel& k, bool made_before) {
    return k.kind != KernelKind::Particles ? 0 : made_before ? 1 : 2;
}

struct Work {
    std::mutex mtx;
    std::condition_variable cv;
    std::vector<Kernel> kernels;
    std::vector<uint64_t> files;  // whose kernels these are
    size_t next = 0;
    uint32_t done = 0, threads = 0;
    bool in_game = false;         // the game starts: one thread goes on
    bool stop = false;            // nobody does
    bool all_listed = true;       // kMaxKernels left none out
    uint32_t assumed = 0;         // group size of a kernel that does not tell its own; 0 = not known yet
    uint32_t states = 0;          // compute states the PSO library had
    int64_t t0 = 0;
    std::atomic<uint32_t> built{0}, failed{0}, no_size{0};
    std::atomic<uint64_t> build_ns{0};
    std::atomic<bool> checked{false};
    std::atomic<bool> no_use{false};  // the driver gives nothing back that could be used later
};
std::mutex g_work_mtx;
std::shared_ptr<Work> g_work;  // guarded by g_work_mtx

struct MappedFile {
    const uint8_t* data = nullptr;
    size_t size = 0;
    explicit MappedFile(const std::string& path) {
        const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
        if (fd < 0) return;
        struct stat st{};
        if (::fstat(fd, &st) == 0 && st.st_size > 0) {
            void* m = ::mmap(nullptr, static_cast<size_t>(st.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
            if (m != MAP_FAILED) {
                data = static_cast<const uint8_t*>(m);
                size = static_cast<size_t>(st.st_size);
            }
        }
        ::close(fd);
    }
    ~MappedFile() {
        if (data) ::munmap(const_cast<uint8_t*>(data), size);
    }
    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;
};

uint64_t file_id(const std::string& path) {
    struct stat st{};
    if (::stat(path.c_str(), &st) != 0) return 0;
    // The number: which kinds of kernels are looked for. With another one a file that was done is read again.
    const std::string id = "3 " + path.substr(path.find_last_of('/') + 1) + " " + std::to_string(st.st_size) + " " + std::to_string(st.st_mtime);
    return PipelinePack::hash(id.data(), id.size());
}

// The kernels of the PSO library by key_of(): which the game has made, and the group sizes it has dispatched them with.
struct Known {
    std::unordered_set<uint64_t> made;
    std::unordered_map<uint64_t, std::vector<std::array<uint32_t, 3>>> sizes;
};
Known known_kernels() {
    Known out;
    const std::string& dir = g_debug_opts.pso_library_dir;
    std::unordered_set<uint64_t> keys;
    std::unordered_map<uint64_t, std::vector<std::array<uint32_t, 3>>> sizes;
    {
        std::lock_guard lock(g_psolib_mtx);
        keys = g_psolib_fns;
        sizes = g_psolib_cs_sizes;
    }
    for (const uint64_t key : keys) {
        PsoLibFnHeader h{};  // first, for most are no kernels
        if (FILE* f = std::fopen(psolib_fn_path(dir, key).c_str(), "rb")) {
            if (std::fread(&h, sizeof(h), 1, f) != 1) h = {};
            std::fclose(f);
        }
        MetallibFunction fn;
        if (h.stage != static_cast<uint32_t>(ShaderStage::Compute) || !psolib_load_fn(dir, key, fn)) continue;
        if (kernel_kind(fn.bitcode.data(), fn.bitcode.size()) == KernelKind::None) continue;
        const uint64_t file_key = key_of(fn);
        out.made.insert(file_key);
        if (const auto s = sizes.find(key); s != sizes.end()) out.sizes[file_key] = s->second;
    }
    return out;
}

// The kernels still to build, in the order of build_rank().
std::shared_ptr<Work> find_kernels(const std::vector<std::string>& files) {
    auto work = std::make_shared<Work>();
    work->t0 = steady_now_ns();
    {
        std::lock_guard lock(g_psolib_mtx);
        if (!psolib_load_locked()) return work;
        for (const auto& [key, sizes] : g_psolib_cs_sizes) work->states += static_cast<uint32_t>(sizes.size());
    }
    std::optional<Known> known;
    std::unordered_set<uint64_t> listed;
    std::map<uint32_t, uint32_t> sizes_used;
    uint32_t files_settled = 0, found = 0, settled = 0, used = 0, shared = 0;
    for (const std::string& path : files) {
        const uint64_t id = file_id(path);
        if (!id) continue;
        uint32_t unknown = 0, states = 0;
        if (g_pack.file_is_done(id, &unknown, &states) && (unknown == 0 || states == work->states)) {
            ++files_settled;
            continue;
        }
        set_startup_stage(static_cast<StartupStage>(kStartupStageParticles));  // seconds for files of 100 MB
        const MappedFile file(path);
        ParsedMetallib lib;
        std::string err;
        if (!file.data || !parse_metallib(file.data, file.size, lib, err)) {
            MLR_LOGW(kTag, "Particle kernels: %s cannot be read (%s)", path.c_str(), err.empty() ? "open failed" : err.c_str());
            continue;
        }
        work->files.push_back(id);
        if (!known) known = known_kernels();
        for (MetallibFunction& f : lib.functions) {
            if (f.stage != ShaderStage::Compute) continue;
            const KernelKind kind = kernel_kind(f.bitcode.data(), f.bitcode.size());
            if (kind == KernelKind::None) continue;
            const uint64_t key = psolib_fn_key_of(f);
            if (!listed.insert(key).second) continue;
            ++found;
            shared += kind != KernelKind::Particles;
            if (const auto u = known->sizes.find(key); u != known->sizes.end()) {
                // A dispatch of an earlier run had it: it is in the driver's cache, or the warm-up has put it there.
                ++used;
                for (const auto& s : u->second) {
                    if (kind == KernelKind::Particles && s[1] == 1 && s[2] == 1) ++sizes_used[s[0]];
                }
            } else if (g_pack.settled(key)) {
                ++settled;
            } else {
                work->kernels.push_back({key, kind, std::move(f)});
            }
        }
    }
    uint32_t most = 0;
    for (const auto& [size, n] : sizes_used) {
        if (n > most) most = n, work->assumed = size;
    }
    std::stable_sort(work->kernels.begin(), work->kernels.end(), [&known](const Kernel& a, const Kernel& b) {
        return build_rank(a, known->made.count(a.key) != 0) < build_rank(b, known->made.count(b.key) != 0);
    });
    const size_t left = work->kernels.size();
    if (left > kMaxKernels) {
        work->kernels.resize(kMaxKernels);
        work->all_listed = false;
    }
    MLR_LOGI(kTag, "Particle kernels: %zu shader file(s) in the bundle, %u settled in an earlier run; %u kernels in the others "
             "(%u shared by many effects): %u used by the game before, %u settled, %zu to build, %zu of them in this run "
             "(found in %.0f ms; the file of built ones has %zu, %.1f MiB)",
             files.size(), files_settled, found, shared, used, settled, left, work->kernels.size(),
             static_cast<double>(steady_now_ns() - work->t0) * 1e-6, g_pack.pipelines(),
             static_cast<double>(g_pack.bytes()) / 1048576.0);
    return work;
}

// --- Building them ---
// The first pipeline of a run is asked for again from the file: a driver that does not find it there would make all of
// this useless work.
bool driver_knows_it_again(MlrMTLFunction* fn, PipelinePack::Size size, int64_t compile_ns) {
    const uint64_t used = g_used.load(), used_ns = g_used_ns.load();
    const int64_t t0 = steady_now_ns();
    const VkPipeline p = create_compute_pipeline(fn, size.x, size.y, size.z);
    const int64_t ns = steady_now_ns() - t0;
    if (p != VK_NULL_HANDLE) vkDestroyPipeline(g_vk->device(), p, nullptr);
    const bool ok = g_used.load() != used && (g_vk->supports_cache_control() || ns < compile_ns / 2);
    g_used.store(used);
    g_used_ns.store(used_ns);
    MLR_LOGI(kTag, "Particle kernels: the first one took %.0f ms to build (%zu words, %ux%ux%u) and %.1f ms from the file%s",
             static_cast<double>(compile_ns) * 1e-6, fn_words(fn), size.x, size.y, size.z, static_cast<double>(ns) * 1e-6,
             ok ? "" : ": the driver does not find it there, the rest is left alone");
    return ok;
}

// False = no more of them: the driver keeps nothing that could be used later.
bool build(Work& w, Kernel&& k) {
    auto fn = std::make_unique<MlrMTLFunction>();
    fn->isa = g_cls_function;
    fn->meta = std::move(k.meta);
    std::string err;
    ShaderTranslateInfo info;
    bool ok = false;
    try {
        ok = translate_air_to_spirv(fn->meta, fn->spirv, err, &info) && !info.fallback;
    } catch (const std::exception& ex) {
        err = ex.what();
    }
    auto give_up = [&w, &k](const char* why) {
        g_pack.unusable(k.key);
        if (w.failed.fetch_add(1) < 8) {
            MLR_LOGW(kTag, "Particle kernels: %016llx is not built ahead: %s", static_cast<unsigned long long>(k.key), why);
        }
        return true;
    };
    if (!ok) return give_up(err.empty() ? "not translated" : err.c_str());
    realize_constexpr_samplers();
    uint32_t threads = kernel_kind_threads(k.kind);
    if (!threads) threads = threadgroup_array_length(fn->spirv);
    if (!threads) threads = w.assumed;
    if (!threads) {
        w.no_size.fetch_add(1);
        return true;
    }
    const ComputeLimits& lim = compute_limits();
    if (threads > lim.max_size[0] || threads > lim.max_invocations) return give_up("its group is larger than the device allows");
    const PipelinePack::Size size{threads, 1, 1};
    fn->pack_key = k.key;
    fn->spirv_words = static_cast<uint32_t>(fn->spirv.size());
    fn->kind = k.kind;
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = fn->spirv.size() * sizeof(uint32_t);
    smci.pCode = fn->spirv.data();
    if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &fn->module) != VK_SUCCESS) return give_up("no shader module");
    const VkPipelineCache cache = make_cache({});
    if (cache == VK_NULL_HANDLE) return give_up("no pipeline cache");
    g_pack.begin(k.key);
    const int64_t t0 = steady_now_ns();
    const VkPipeline pipe = create_compute_pipeline(fn.get(), size.x, size.y, size.z, nullptr, cache);
    const int64_t ns = steady_now_ns() - t0;
    std::vector<uint8_t> data;
    size_t n = 0;
    if (pipe != VK_NULL_HANDLE && vkGetPipelineCacheData(g_vk->device(), cache, &n, nullptr) == VK_SUCCESS && n) {
        data.resize(n);
        if (vkGetPipelineCacheData(g_vk->device(), cache, &n, data.data()) != VK_SUCCESS) n = 0;
        data.resize(n);
    }
    vkDestroyPipelineCache(g_vk->device(), cache, nullptr);
    if (pipe == VK_NULL_HANDLE) return give_up("the driver does not build it");
    vkDestroyPipeline(g_vk->device(), pipe, nullptr);
    if (data.size() < kMinCacheData) {
        if (!w.no_use.exchange(true)) {
            MLR_LOGW(kTag, "Particle kernels: the driver's cache data of a pipeline is %zu bytes: nothing is built ahead", data.size());
        }
        return false;
    }
    if (!g_pack.add(k.key, size, data)) {
        MLR_LOGW(kTag, "Particle kernels: the file of built pipelines cannot be written (%s)", std::strerror(errno));
        return false;
    }
    w.built.fetch_add(1);
    w.build_ns.fetch_add(static_cast<uint64_t>(ns));
    if (w.checked.exchange(true) || driver_knows_it_again(fn.get(), size, ns)) return true;
    w.no_use = true;
    return false;
}

void finished(Work& w) {
    const bool complete = !w.stop && w.next == w.kernels.size() && w.all_listed;
    if (w.no_use) {  // nor at the next start
        for (const uint64_t f : w.files) g_pack.file_done(f, 0, w.states);
    } else if (complete) {
        for (const uint64_t f : w.files) g_pack.file_done(f, w.no_size.load(), w.states);
    }
    const uint32_t built = w.built.load();
    MLR_LOGI(kTag, "Particle kernels: %s%s: %u built in %.1f s (%.0f ms each on one thread), %u cannot be, %u without a known "
             "group size, %zu left; the file of built ones has %zu, %.1f MiB",
             complete ? "done" : w.stop ? "stopped" : "done for this run", w.in_game ? " while the game runs" : "", built,
             static_cast<double>(steady_now_ns() - w.t0) * 1e-9,
             built ? static_cast<double>(w.build_ns.load()) * 1e-6 / built : 0.0, w.failed.load(), w.no_size.load(),
             w.kernels.size() - w.next, g_pack.pipelines(), static_cast<double>(g_pack.bytes()) / 1048576.0);
    compile_gov::log_summary("the particle kernels");
}

void worker(std::shared_ptr<Work> work, uint32_t index) {
    Work& w = *work;
    char name[16];
    std::snprintf(name, sizeof(name), "mlr-ptcl-%u", index);
    pthread_setname_np(pthread_self(), name);
    darwin::apply_compile_thread_policy(CompileCores::kBulk, name, 5);
    t_psolib_warmup = true;  // nothing it makes is a state of the game
    bool in_game = false;
    std::unique_lock lock(w.mtx);
    while (!w.stop && w.next < w.kernels.size() && (!w.in_game || index == 0)) {
        if (w.in_game) {
            if (!in_game) {
                in_game = true;
                darwin::apply_compile_thread_policy(CompileCores::kSlow, name, 19);
            }
            if (pso_pool_busy() || bg_queued() != 0) {  // what the game has asked for goes first
                w.cv.wait_for(lock, std::chrono::milliseconds(50));
                continue;
            }
        }
        Kernel k = std::move(w.kernels[w.next++]);
        lock.unlock();
        const int64_t t0 = steady_now_ns();
        bool go_on = false;
        {
            compile_gov::Slot slot;
            go_on = build(w, std::move(k));
        }
        const int64_t ns = steady_now_ns() - t0;
        go_on = go_on && g_pack.bytes() < kMaxPackBytes;
        lock.lock();
        ++w.done;
        if (!go_on) w.stop = true;
        w.cv.notify_all();
        // At most half of one core's time while the game runs.
        if (in_game) w.cv.wait_for(lock, std::chrono::nanoseconds(ns), [&w] { return w.stop; });
    }
    if (--w.threads == 0) finished(w);
    w.cv.notify_all();
}

// The file of what earlier runs built, for from_pack() and prepare().
void open() {
    const std::string& cache_path = g_debug_opts.pipeline_cache_path;
    if (cache_path.empty() || g_debug_opts.pso_library_dir.empty() || vfs::active() || !g_vk ||
        g_vk->device() == VK_NULL_HANDLE || !ensure_bindless_infra()) {
        return;
    }
    const std::string path = std::filesystem::path(cache_path).replace_extension(".particles.pack").string();
    if (!g_pack.open(path)) {
        MLR_LOGW(kTag, "Particle kernels: %s cannot be opened (%s): none are built ahead", path.c_str(), std::strerror(errno));
    }
}

void prepare(const std::vector<std::string>& files, bool game_follows) {
    if (files.empty() || !g_pack.is_open()) return;
    std::error_code ec;
    const auto space = std::filesystem::space(std::filesystem::path(g_debug_opts.pipeline_cache_path).parent_path(), ec);
    if (ec || space.available < kMinFreeBytes || g_pack.bytes() >= kMaxPackBytes) {
        MLR_LOGI(kTag, "Particle kernels: no more are built ahead: %.1f GiB free on the disk, %.0f MiB of them there",
                 ec ? 0.0 : static_cast<double>(space.available) / 1073741824.0, static_cast<double>(g_pack.bytes()) / 1048576.0);
        return;
    }
    const std::shared_ptr<Work> work = find_kernels(files);
    if (work->kernels.empty()) {
        set_startup_stage(StartupStage::LoadingGame);
        for (const uint64_t f : work->files) g_pack.file_done(f, 0, work->states);
        return;
    }
    {
        std::lock_guard lock(g_work_mtx);
        g_work = work;
    }
    const auto total = static_cast<uint32_t>(work->kernels.size());
    const uint32_t threads = std::min(total, compile_gov::pool_threads());
    work->threads = threads;
    set_startup_stage(static_cast<StartupStage>(kStartupStageParticles), 0, total);
    for (uint32_t i = 0; i < threads; ++i) std::thread(worker, work, i).detach();
    std::unique_lock lock(work->mtx);
    const int64_t began = steady_now_ns();
    int64_t last_log = began;
    while (work->threads != 0 && !work->in_game) {
        work->cv.wait_for(lock, std::chrono::milliseconds(200));
        if (game_follows && steady_now_ns() - began > kMaxWaitNs) work->in_game = true;
        set_startup_stage(static_cast<StartupStage>(kStartupStageParticles), work->done, total);
        if (steady_now_ns() - last_log > 5'000'000'000) {
            last_log = steady_now_ns();
            MLR_LOGI(kTag, "Particle kernels: %u/%u", work->done, total);
        }
    }
    if (work->threads != 0) {
        if (work->kernels.size() - work->next > kMaxInGame) {
            work->kernels.resize(work->next + kMaxInGame);
            work->all_listed = false;
        }
        MLR_LOGI(kTag, "Particle kernels: the game starts with %u of %u built; one thread goes on with the rest", work->done, total);
    }
    set_startup_stage(StartupStage::LoadingGame);
}

// shutdown_flush: no thread may be inside the driver once the device goes.
void stop() {
    std::shared_ptr<Work> work;
    {
        std::lock_guard lock(g_work_mtx);
        work = g_work;
    }
    if (work) {
        std::unique_lock lock(work->mtx);
        work->stop = true;
        work->cv.notify_all();
        work->cv.wait_for(lock, std::chrono::seconds(5), [&work] { return work->threads == 0; });
    }
}

}  // namespace particles
