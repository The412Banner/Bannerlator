// Part of metal_runtime.cpp: PSO library: recording of pipeline states and the warm-up that rebuilds them.
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- PSO library -------------------------------------------------------------------------------------------
// Every pipeline the game creates is recorded in <data_dir>/shader_cache/pso_library/ (version independent, so a
// translator bump does not lose it): fn_<key>.bin holds the function (stage, name, AIR bitcode) and states.txt
// one line per pipeline state:
//   C <fn> <x> <y> <z>                                     compute, specialised for threadsPerThreadgroup
//   G <vs> <fs> <raster> <vkfmt> <blend> <sc> <dc> <oc> <sa> <da> <oa> <mask>   graphics (0 = stub stage)
// build_before_start() rebuilds the states before the game starts so that vkCreate*Pipelines in the game hits the
// VkPipelineCache instead of compiling on the render thread (the stalls seen as freezes).
constexpr uint32_t kPsoLibFnMagic = 0x464C5350;  // "PSLF"
constexpr uint32_t kPsoLibFnVersion = 1;
struct PsoLibFnHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t stage;
    uint32_t name_len;
    uint32_t bitcode_len;
    uint8_t hash[32];
};

std::mutex g_psolib_mtx;
bool g_psolib_loaded = false;                       // guarded by g_psolib_mtx
std::unordered_set<std::string> g_psolib_states;    // lines of states.txt
std::unordered_set<uint64_t> g_psolib_fns;          // fn_<key>.bin files present
// Threadgroup sizes recorded for each compute function ("C" lines), for the background compiles that build them ahead
// of the first dispatch (dev_new_compute_pso, 0.1.270). Guarded by g_psolib_mtx.
std::unordered_map<uint64_t, std::vector<std::array<uint32_t, 3>>> g_psolib_cs_sizes;
thread_local bool t_psolib_warmup = false;          // set while recorded states are built: nothing is recorded

void psolib_index_compute_line(const std::string& s) {
    unsigned long long k = 0;
    unsigned x = 0, y = 0, z = 0;
    if (s.size() < 3 || s[0] != 'U' || std::sscanf(s.c_str(), "U %llx %u %u %u", &k, &x, &y, &z) != 4) return;
    auto& v = g_psolib_cs_sizes[k];
    const std::array<uint32_t, 3> tg{x, y, z};
    if (std::find(v.begin(), v.end(), tg) == v.end()) v.push_back(tg);
}

uint64_t psolib_fn_key_of(const MetallibFunction& f) {
    uint64_t h = 0xcbf29ce484222325ULL;
    auto mix = [&h](const void* d, size_t n) {
        const auto* p = static_cast<const uint8_t*>(d);
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 0x100000001b3ULL;
        }
    };
    const uint8_t st = static_cast<uint8_t>(f.stage);
    mix(&st, 1);
    mix(f.name.data(), f.name.size());
    mix(f.bitcode.data(), f.bitcode.size());
    return h ? h : 1;
}

std::string psolib_fn_path(const std::string& dir, uint64_t key) {
    char name[40];
    std::snprintf(name, sizeof(name), "/fn_%016llx.bin", static_cast<unsigned long long>(key));
    return dir + name;
}

// The states whose pipeline is in the saved VkPipelineCache, one line each next to the cache file of this driver and
// translation variant (key_pipeline_cache_by_driver): vk_pipeline_cache.<uuid><variant>.warmed.v2.txt. The warm-up
// leaves them out. Up to 0.3.80 only the warm-up itself added to it, so what the game had built while it ran was gone
// through again before the next start: every pipeline found in the cache, but each with the rest the compile governor
// asks for after a job. g_psolib_listed: in the file, or in g_psolib_built and waiting for the next save of the cache.
std::unordered_set<std::string> g_psolib_listed;  // guarded by g_psolib_mtx
std::vector<std::string> g_psolib_built;         // guarded by g_psolib_mtx
std::string psolib_list_path() {
    const std::string& cache_path = g_debug_opts.pipeline_cache_path;
    return cache_path.empty() ? std::string()
                              : std::filesystem::path(cache_path).replace_extension(".warmed.v2.txt").string();
}

// Loads the existing library index once. Returns false when the library is disabled or unusable.
bool psolib_load_locked() {
    const std::string& dir = g_debug_opts.pso_library_dir;
    if (dir.empty()) return false;
    if (g_psolib_loaded) return true;
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        MLR_LOGW(kTag, "PSO library disabled: cannot create %s (%s)", dir.c_str(), ec.message().c_str());
        return false;
    }
    if (FILE* f = std::fopen((dir + "/states.txt").c_str(), "r")) {
        char line[2048];  // G lines carry a vertex-input token
        while (std::fgets(line, sizeof(line), f)) {
            std::string s(line, std::strcspn(line, "\r\n"));
            if (s.size() > 2) {
                psolib_index_compute_line(s);
                g_psolib_states.insert(std::move(s));
            }
        }
        std::fclose(f);
    }
    for (const auto& ent : std::filesystem::directory_iterator(dir, ec)) {
        const std::string n = ent.path().filename().string();
        if (n.size() == 23 && n.rfind("fn_", 0) == 0 && n.compare(19, 4, ".bin") == 0) {
            g_psolib_fns.insert(std::strtoull(n.c_str() + 3, nullptr, 16));
        }
    }
    if (const std::string list = psolib_list_path(); !list.empty()) {
        if (!g_pipeline_cache_loaded.load()) {
            std::remove(list.c_str());  // the cache starts empty
        } else if (FILE* f = std::fopen(list.c_str(), "r")) {
            char line[2048];
            while (std::fgets(line, sizeof(line), f)) g_psolib_listed.emplace(line, std::strcspn(line, "\r\n"));
            std::fclose(f);
        }
    }
    g_psolib_loaded = true;
    MLR_LOGI(kTag, "PSO library: %zu pipeline states, %zu functions (%s)", g_psolib_states.size(),
             g_psolib_fns.size(), dir.c_str());
    return true;
}

// Key of `fn` in the library (0 = stub stage), writing fn_<key>.bin on first use.
uint64_t psolib_store_fn_locked(MlrMTLFunction* fn) {
    if (!fn || fn->isa != g_cls_function) return 0;
    // A vertex function translated with its stage-in function has no AIR of its own to rebuild it from: its pipelines
    // are not kept for the warm-up (the SPIR-V disk cache and the driver's pipeline cache still have them).
    if (fn->stage_in_linked) return 0;
    if (!fn->lib_key) fn->lib_key = psolib_fn_key_of(fn->meta);
    const uint64_t key = fn->lib_key;
    if (g_psolib_fns.count(key)) return key;
    const std::string path = psolib_fn_path(g_debug_opts.pso_library_dir, key);
    const std::string tmp = path + ".tmp";
    PsoLibFnHeader h{};
    h.magic = kPsoLibFnMagic;
    h.version = kPsoLibFnVersion;
    h.stage = static_cast<uint32_t>(fn->meta.stage);
    h.name_len = static_cast<uint32_t>(fn->meta.name.size());
    h.bitcode_len = static_cast<uint32_t>(fn->meta.bitcode.size());
    std::memcpy(h.hash, fn->meta.hash.data(), sizeof(h.hash));
    FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return 0;
    bool ok = std::fwrite(&h, sizeof(h), 1, f) == 1 &&
              std::fwrite(fn->meta.name.data(), 1, h.name_len, f) == h.name_len &&
              std::fwrite(fn->meta.bitcode.data(), 1, h.bitcode_len, f) == h.bitcode_len;
    ok = (std::fclose(f) == 0) && ok;
    if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
        std::remove(tmp.c_str());
        MLR_LOGW(kTag, "PSO library: cannot write %s", path.c_str());
        return 0;
    }
    g_psolib_fns.insert(key);
    return key;
}

bool psolib_load_fn(const std::string& dir, uint64_t key, MetallibFunction& out) {
    FILE* f = std::fopen(psolib_fn_path(dir, key).c_str(), "rb");
    if (!f) return false;
    PsoLibFnHeader h{};
    bool ok = std::fread(&h, sizeof(h), 1, f) == 1 && h.magic == kPsoLibFnMagic && h.version == kPsoLibFnVersion &&
              h.name_len < 4096 && h.bitcode_len < (256u << 20);
    if (ok) {
        out.name.resize(h.name_len);
        out.bitcode.resize(h.bitcode_len);
        ok = std::fread(out.name.data(), 1, h.name_len, f) == h.name_len &&
             std::fread(out.bitcode.data(), 1, h.bitcode_len, f) == h.bitcode_len;
        out.stage = static_cast<ShaderStage>(h.stage);
        std::memcpy(out.hash.data(), h.hash, sizeof(h.hash));
    }
    std::fclose(f);
    return ok && psolib_fn_key_of(out) == key;
}

// A game function keeps its AIR bitcode (~13 KiB average) and translated SPIR-V (~35 KiB) only while nothing else
// holds them: the pipeline needs just the VkShaderModule. The SPIR-V stays on disk in the shader cache, the bitcode
// in the PSO library (written here, at creation, instead of at the function's first pipeline); dumps read them back
// (dump_function_locked). Shader debugging keeps both in memory.
//
// The VkShaderModule goes as well (2026-12-03) when the cache entry holds exactly its SPIR-V: the driver's module is
// one more copy of the same words (Mesa keeps them in vk_shader_module::data for the module's whole life). A pipeline of
// such a function is compiled from a module made for that compile alone (fn_module_for_compile); the module's hash,
// which keys the driver's pipeline cache, depends only on the words, so cache hits are unchanged. Marker file
// machlator_keep_shader_modules = every function keeps its module, as before.
std::atomic<uint64_t> g_stat_fn_spv_dropped{0}, g_stat_fn_air_dropped{0}, g_stat_fn_src_bytes_dropped{0};
// Modules destroyed at creation (and their SPIR-V bytes), modules made again for one compile, and such compiles that
// found no usable cache entry and translated the PSO library's AIR again / failed.
std::atomic<uint64_t> g_stat_fn_modules_dropped{0}, g_stat_fn_module_bytes_dropped{0};
std::atomic<uint64_t> g_stat_fn_module_rebuilds{0}, g_stat_fn_module_retranslated{0}, g_stat_fn_module_failed{0};
// Shader debugging (launcher Debug switch, dump_all_fallback_air) keeps the sources of fallback functions only: until
// 0.1.64 it kept every function's SPIR-V, AIR and module (~2.3 GiB more after loading, log 212649: RSS 5.4 GiB, then
// the low memory killer), though dump_function_locked reads dropped sources back from disk anyway.
void drop_fn_sources(MlrMTLFunction* fn) {
    if (!fn || fn->module == VK_NULL_HANDLE || t_psolib_warmup) return;
    if (fn->is_fallback && g_debug_opts.dump_all_fallback_air) return;
    if (!fn->spirv.empty() && !fn->spv_cache_path.empty()) {
        const uint64_t spv_bytes = fn->spirv.size() * sizeof(uint32_t);
        g_stat_fn_src_bytes_dropped.fetch_add(spv_bytes, std::memory_order_relaxed);
        std::vector<uint32_t>().swap(fn->spirv);
        g_stat_fn_spv_dropped.fetch_add(1, std::memory_order_relaxed);
        // The function is not published yet (make_function_object): nothing else can be using the module.
        if (fn->spv_cache_exact && g_debug_opts.shader_modules_on_disk && g_vk && g_vk->device() != VK_NULL_HANDLE) {
            if (g_vk->supports_module_identifiers()) {
                VkShaderModuleIdentifierEXT id{VK_STRUCTURE_TYPE_SHADER_MODULE_IDENTIFIER_EXT};
                g_vk->get_module_identifier()(g_vk->device(), fn->module, &id);
                if (id.identifierSize > 0 && id.identifierSize <= sizeof(fn->module_id)) {
                    std::memcpy(fn->module_id, id.identifier, id.identifierSize);
                    fn->module_id_size = static_cast<uint8_t>(id.identifierSize);
                }
            }
            vkDestroyShaderModule(g_vk->device(), fn->module, nullptr);
            fn->module = VK_NULL_HANDLE;
            fn->module_on_disk = true;
            g_stat_fn_modules_dropped.fetch_add(1, std::memory_order_relaxed);
            g_stat_fn_module_bytes_dropped.fetch_add(spv_bytes, std::memory_order_relaxed);
        }
    }
    if (!fn->meta.bitcode.empty() && !g_debug_opts.pso_library_dir.empty()) {
        uint64_t key = 0;
        {
            std::lock_guard lock(g_psolib_mtx);
            if (psolib_load_locked()) key = psolib_store_fn_locked(fn);
        }
        if (key) {
            g_stat_fn_src_bytes_dropped.fetch_add(fn->meta.bitcode.size(), std::memory_order_relaxed);
            std::vector<uint8_t>().swap(fn->meta.bitcode);
            g_stat_fn_air_dropped.fetch_add(1, std::memory_order_relaxed);
        }
    }
}

// The module to compile one pipeline stage from. A function that kept its module gives that one. A function whose
// module lives on disk (module_on_disk) gets a module made from its SPIR-V cache entry; it is added to `temp`, and the
// caller destroys those after the pipeline is created. If the entry cannot be read back (deleted or damaged while the
// game runs), the AIR the PSO library keeps is translated again, which also rewrites the entry. VK_NULL_HANDLE = no
// module (the caller's existing "no shader" path). Any thread; touches nothing shared but the statistics.
VkShaderModule fn_module_for_compile(MlrMTLFunction* fn, std::vector<VkShaderModule>& temp) {
    if (!fn) return VK_NULL_HANDLE;
    if (fn->module != VK_NULL_HANDLE || !fn->module_on_disk) return fn->module;
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    std::vector<uint32_t> words;
    bool ok = read_cached_spirv(fn->spv_cache_path, words);
    if (!ok && fn->lib_key && !g_debug_opts.pso_library_dir.empty()) {
        MetallibFunction air;
        std::string err;
        ShaderTranslateInfo info;
        ok = psolib_load_fn(g_debug_opts.pso_library_dir, fn->lib_key, air) &&
             translate_air_to_spirv(air, words, err, &info) && info.fallback == fn->is_fallback;
        if (ok) g_stat_fn_module_retranslated.fetch_add(1, std::memory_order_relaxed);
    }
    VkShaderModule m = VK_NULL_HANDLE;
    if (ok && !words.empty()) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = words.size() * sizeof(uint32_t);
        smci.pCode = words.data();
        if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &m) != VK_SUCCESS) m = VK_NULL_HANDLE;
    }
    if (m == VK_NULL_HANDLE) {
        if (g_stat_fn_module_failed.fetch_add(1, std::memory_order_relaxed) < 32) {
            MLR_LOGE(kTag, "Shader module of %s (%s) cannot be made again: SPIR-V cache entry %s %s; its pipeline is "
                     "not built (marker machlator_keep_shader_modules keeps every module in memory)",
                     trace_fn_tag(fn).c_str(), fn_name_or(fn, "?"), fn->spv_cache_path.c_str(),
                     ok ? "was read, vkCreateShaderModule failed" : "is unreadable and the PSO library has no AIR");
        }
        return VK_NULL_HANDLE;
    }
    temp.push_back(m);
    g_stat_fn_module_rebuilds.fetch_add(1, std::memory_order_relaxed);
    return m;
}

// Varying Locations the fragment function reads and the vertex function does not write (0 = none, or not known). Vulkan
// wants an output for every fragment input (VUID-RuntimeSpirv-OpEntryPoint-08743). Turnip reads such an input as some
// value; Qualcomm's compiler may fail on the pair: RoboCop on driver 891.17 (0.4.2, and 0.4.4 log 090310) died in
// mlr-pso-* on its assertion "TFDataMap[PreRasOutputEntries[i]].first != MAX_VPC_LIMIT" (a vertex output with no slot in
// the varying map), in 0.4.4 inside a call the crash report did not list (pipeline-library parts and links were not
// registered in g_inflight until 0.4.5).
uint32_t varying_gap(const MlrMTLFunction* vs, const MlrMTLFunction* fs) {
    if (!vs || !fs || vs->is_fallback || fs->is_fallback || !vs->varyings_scanned || !fs->varyings_scanned ||
        vs->meta.stage != ShaderStage::Vertex || fs->meta.stage != ShaderStage::Fragment) {
        return 0;
    }
    return fs->frag_input_mask & ~vs->vert_output_mask;
}
// The same, logged for pairs 1, 2, 4, 8... that have a gap.
uint32_t note_varying_gap(MlrMTLFunction* vs, MlrMTLFunction* fs) {
    const uint32_t gap = varying_gap(vs, fs);
    if (gap == 0) return 0;
    static std::atomic<uint64_t> s_n{0};
    const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((n & (n - 1)) == 0) {
        MLR_LOGW(kTag, "Varyings, pair #%llu: fragment function %s (%s) reads Locations 0x%08x, vertex function %s (%s) "
                 "writes 0x%08x: 0x%08x come from no output",
                 static_cast<unsigned long long>(n), fn_name_or(fs, "?"), trace_fn_tag(fs).c_str(), fs->frag_input_mask,
                 fn_name_or(vs, "?"), trace_fn_tag(vs).c_str(), vs->vert_output_mask, gap);
    }
    return gap;
}

// VK_EXT_shader_module_identifier (DXVK / vkd3d-proton): a function whose module lives on disk names its stage by the
// identifier the driver gave the module before it was destroyed (drop_fn_sources). Such a create call carries
// FAIL_ON_PIPELINE_COMPILE_REQUIRED: a pipeline-cache hit needs no SPIR-V, a miss returns VK_PIPELINE_COMPILE_REQUIRED
// and the caller compiles again from the module (fn_module_for_compile). A/B bit kAbLegacyModuleIds = always modules.
std::atomic<uint64_t> g_stat_fn_id_hits{0}, g_stat_fn_id_misses{0};
bool fn_has_identifier(const MlrMTLFunction* fn) {
    return fn && fn->module == VK_NULL_HANDLE && fn->module_on_disk && fn->module_id_size != 0 && g_vk &&
           g_vk->supports_module_identifiers();
}
// Points `s` at fn's identifier: s.module = null, `idci` chained in front of s.pNext. `idci` must outlive the call.
void fn_stage_by_identifier(const MlrMTLFunction* fn, VkPipelineShaderStageCreateInfo& s,
                            VkPipelineShaderStageModuleIdentifierCreateInfoEXT& idci) {
    idci = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_MODULE_IDENTIFIER_CREATE_INFO_EXT};
    idci.pNext = s.pNext;
    idci.identifierSize = fn->module_id_size;
    idci.pIdentifier = fn->module_id;
    s.module = VK_NULL_HANDLE;
    s.pNext = &idci;
}

// states.txt stays open for appending (guarded by g_psolib_mtx): one write per new state. Until 2026-12-08 every new
// state opened and closed the file under that lock, on the thread creating the pipeline (thousands of times on a cold
// start). Each line is flushed at once, so a killed process loses at most the line being written; a file whose last
// line was cut that way gets a line break first, or the next state would be glued to the cut one.
FILE* g_psolib_states_file = nullptr;

bool save_pipeline_cache_and_list(const std::string& path) {
    // Taken first: a state comes here after its pipeline was made, so the cache saved below has all of these.
    std::vector<std::string> built;
    {
        std::lock_guard lock(g_psolib_mtx);
        built.swap(g_psolib_built);
    }
    bool ok = g_vk->save_pipeline_cache(path);
    if (ok && !built.empty()) {
        FILE* f = std::fopen(psolib_list_path().c_str(), "a");
        ok = f != nullptr;
        if (f) {
            for (const std::string& l : built) std::fprintf(f, "%s\n", l.c_str());
            std::fclose(f);
        }
    }
    if (!ok && !built.empty()) {  // with the next save
        std::lock_guard lock(g_psolib_mtx);
        g_psolib_built.insert(g_psolib_built.end(), std::make_move_iterator(built.begin()), std::make_move_iterator(built.end()));
    }
    return ok;
}

// `in_cache`: the full pipeline was made just now, so the driver's cache has it.
void psolib_add_state_locked(const std::string& line, bool in_cache) {
    if (in_cache && g_vk->pipeline_cache() != VK_NULL_HANDLE && g_psolib_listed.insert(line).second) g_psolib_built.push_back(line);
    if (!g_psolib_states.insert(line).second) return;
    psolib_index_compute_line(line);
    if (!g_psolib_states_file) {
        const std::string path = g_debug_opts.pso_library_dir + "/states.txt";
        bool cut = false;
        if (FILE* r = std::fopen(path.c_str(), "rb")) {
            if (std::fseek(r, -1, SEEK_END) == 0) {
                const int last = std::fgetc(r);
                cut = last != EOF && last != '\n';
            }
            std::fclose(r);
        }
        g_psolib_states_file = std::fopen(path.c_str(), "a");
        if (g_psolib_states_file && cut) std::fputc('\n', g_psolib_states_file);
    }
    if (g_psolib_states_file) {
        std::fprintf(g_psolib_states_file, "%s\n", line.c_str());
        std::fflush(g_psolib_states_file);
    }
}

void psolib_record_compute(MlrMTLFunction* fn, uint32_t x, uint32_t y, uint32_t z) {
    if (t_psolib_warmup || g_debug_opts.pso_library_dir.empty()) return;
    std::lock_guard lock(g_psolib_mtx);
    if (!psolib_load_locked()) return;
    const uint64_t k = psolib_store_fn_locked(fn);
    if (!k) return;
    char line[96];
    std::snprintf(line, sizeof(line), "U %016llx %u %u %u", static_cast<unsigned long long>(k), x, y, z);
    psolib_add_state_locked(line, /*in_cache=*/true);
}

// PSO library graphics state, line format "R" (0.1.23+; MRT + depth/stencil):
//   R <vs> <fs> <raster> <ds_fmt> <n> {<fmt> <blendEnable> <srcC> <dstC> <opC> <srcA> <dstA> <opA> <mask>} x n [DC] [V2:...]
// DC (0.1.234+): the static depth-clamp variant (g_static_depth_clamp); older builds reject such a line.
// AC (Machlator 0.1.93+): alphaToCoverage on (BlendStates::alpha_to_coverage); likewise rejected by older builds.
// Older "G" lines (single color attachment, no depth) are still read by the warm-up.
// `in_cache`: the full pipeline was made just now (false: linked from libraries, the full compile is still to come).
void psolib_record_graphics(MlrMTLFunction* vs, MlrMTLFunction* fs, bool raster, const RtSignature& sig,
                            const BlendStates& blend, const VertexInputState* vin, bool depth_clamp, bool in_cache) {
    if (t_psolib_warmup || g_debug_opts.pso_library_dir.empty()) return;
    std::lock_guard lock(g_psolib_mtx);
    if (!psolib_load_locked()) return;
    const uint64_t kv = psolib_store_fn_locked(vs);
    const uint64_t kf = psolib_store_fn_locked(fs);
    if ((vs && !kv) || (fs && !kf)) return;
    const uint32_t n = sig.color_count();
    char buf[128];
    std::snprintf(buf, sizeof(buf), "R %016llx %016llx %d %d %u", static_cast<unsigned long long>(kv),
                  static_cast<unsigned long long>(kf), raster ? 1 : 0, static_cast<int>(sig.ds), n);
    std::string state = buf;
    for (uint32_t i = 0; i < n; ++i) {
        const auto& c = blend[i];
        std::snprintf(buf, sizeof(buf), " %d %u %d %d %d %d %d %d %u", static_cast<int>(sig.color[i]), c.blendEnable,
                      static_cast<int>(c.srcColorBlendFactor), static_cast<int>(c.dstColorBlendFactor),
                      static_cast<int>(c.colorBlendOp), static_cast<int>(c.srcAlphaBlendFactor),
                      static_cast<int>(c.dstAlphaBlendFactor), static_cast<int>(c.alphaBlendOp), c.colorWriteMask);
        state += buf;
    }
    if (depth_clamp) state += " DC";
    if (blend.alpha_to_coverage) state += " AC";
    if (vin) state += " " + vin->key;
    psolib_add_state_locked(state, in_cache);
}

// Render pass used to create pipelines for a signature (render-pass compatibility only looks at formats and
// sample counts, so it also serves every real pass with the same signature). Cached for the process lifetime.
std::mutex g_compat_rp_mtx;
std::map<std::array<uint32_t, kMaxColorAttachments + 1>, VkRenderPass> g_compat_rps;
VkRenderPass compat_render_pass(const RtSignature& sig) {
    const auto key = sig.key();
    std::lock_guard lock(g_compat_rp_mtx);
    if (auto it = g_compat_rps.find(key); it != g_compat_rps.end()) return it->second;
    std::vector<VkAttachmentDescription> atts;
    VkAttachmentReference crefs[kMaxColorAttachments];
    const uint32_t n = sig.color_count();
    // Framebuffer fetch subpass: the color attachments are also its input attachments (same index), all GENERAL.
    const VkImageLayout color_layout = sig.fetch ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    for (uint32_t i = 0; i < n; ++i) {
        crefs[i] = {VK_ATTACHMENT_UNUSED, color_layout};
        if (sig.color[i] == VK_FORMAT_UNDEFINED) continue;
        VkAttachmentDescription a{};
        a.format = sig.color[i];
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        crefs[i].attachment = static_cast<uint32_t>(atts.size());
        atts.push_back(a);
    }
    VkAttachmentReference dref{VK_ATTACHMENT_UNUSED, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
    if (sig.ds != VK_FORMAT_UNDEFINED) {
        VkAttachmentDescription a{};
        a.format = sig.ds;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        a.finalLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        dref.attachment = static_cast<uint32_t>(atts.size());
        atts.push_back(a);
    }
    VkSubpassDescription sub{};
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = n;
    sub.pColorAttachments = n ? crefs : nullptr;
    sub.pDepthStencilAttachment = sig.ds != VK_FORMAT_UNDEFINED ? &dref : nullptr;
    if (sig.fetch && n) {
        sub.inputAttachmentCount = n;
        sub.pInputAttachments = crefs;
        if (g_fetch_raster_order) sub.flags |= VK_SUBPASS_DESCRIPTION_RASTERIZATION_ORDER_ATTACHMENT_COLOR_ACCESS_BIT_EXT;
    }
    VkRenderPassCreateInfo rpci{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
    rpci.attachmentCount = static_cast<uint32_t>(atts.size());
    rpci.pAttachments = atts.data();
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    // The same self-dependencies as the game's render passes: indexed draw chunks separated by barriers
    // (g_split_wait), framebuffer fetch.
    VkSubpassDependency self_deps[2];
    uint32_t n_deps = 0;
    if (g_split_wait) self_deps[n_deps++] = kSplitSelfDep;
    if (sig.fetch && n) self_deps[n_deps++] = kFetchSelfDep;
    rpci.dependencyCount = n_deps;
    rpci.pDependencies = n_deps ? self_deps : nullptr;
    VkRenderPass rp = VK_NULL_HANDLE;
    if (vkCreateRenderPass(g_vk->device(), &rpci, nullptr, &rp) != VK_SUCCESS) rp = VK_NULL_HANDLE;
    g_compat_rps.emplace(key, rp);
    return rp;
}

// Fixed-function state of a graphics pipeline: everything but the stages, the layout and the render pass. One
// definition for the full compile and for the pipeline-library parts (metal_runtime_pso_gpl.inl), so a linked pipeline
// and the full one replacing it carry the same state. Holds pointers into itself: not copyable.
// The topology a point or line variant is built for (resolve_pso_variant sets it around its compile); the game's
// pipelines themselves are triangles.
thread_local VkPrimitiveTopology t_variant_topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
struct GfxFixedState {
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
    VkPipelineViewportStateCreateInfo vps{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
    VkDynamicState dyn_states[24]{};
    VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
    VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
    VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
    BlendStates cbas{};
    VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
    VkPipelineDepthStencilStateCreateInfo dss{VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO};
    uint32_t n_color = 0;

    GfxFixedState(bool rasterization_enabled, const RtSignature& sig, const BlendStates& blend,
                  const VertexInputState* vin, bool depth_clamp) {
        if (vin) {  // extra attributes are fine for stub / debug vertex shaders that read none
            vi.vertexBindingDescriptionCount = static_cast<uint32_t>(vin->bindings.size());
            vi.pVertexBindingDescriptions = vin->bindings.data();
            vi.vertexAttributeDescriptionCount = static_cast<uint32_t>(vin->attrs.size());
            vi.pVertexAttributeDescriptions = vin->attrs.data();
        }
        // Rasterization disabled: vertex-only buffer writers; point list = one invocation per vertex.
        ia.topology = rasterization_enabled ? t_variant_topology : VK_PRIMITIVE_TOPOLOGY_POINT_LIST;
        if (ia.topology == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP) ia.primitiveRestartEnable = VK_TRUE;  // dynamic where it can be
        vps.viewportCount = 1;
        vps.scissorCount = 1;

        uint32_t n_dyn = 0;
        dyn_states[n_dyn++] = VK_DYNAMIC_STATE_VIEWPORT;
        dyn_states[n_dyn++] = VK_DYNAMIC_STATE_SCISSOR;
        if (g_dyn_topology) {
            dyn_states[n_dyn++] = VK_DYNAMIC_STATE_PRIMITIVE_TOPOLOGY;
            dyn_states[n_dyn++] = VK_DYNAMIC_STATE_PRIMITIVE_RESTART_ENABLE;
        }
        if (vin && vin->dyn_stride_mask) dyn_states[n_dyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
        if (g_dyn_ds.ok) {
            // Every pipeline takes the same set, so the encoder's state survives pipeline switches.
            for (VkDynamicState d : {VK_DYNAMIC_STATE_CULL_MODE, VK_DYNAMIC_STATE_FRONT_FACE,
                                     VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE, VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
                                     VK_DYNAMIC_STATE_DEPTH_COMPARE_OP, VK_DYNAMIC_STATE_DEPTH_BOUNDS_TEST_ENABLE,
                                     VK_DYNAMIC_STATE_STENCIL_TEST_ENABLE, VK_DYNAMIC_STATE_STENCIL_OP,
                                     VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK,
                                     VK_DYNAMIC_STATE_STENCIL_REFERENCE, VK_DYNAMIC_STATE_DEPTH_BIAS,
                                     VK_DYNAMIC_STATE_DEPTH_BIAS_ENABLE, VK_DYNAMIC_STATE_BLEND_CONSTANTS}) {
                dyn_states[n_dyn++] = d;
            }
            if (g_dyn_ds.depth_clamp_enable) {
                dyn_states[n_dyn++] = VK_DYNAMIC_STATE_DEPTH_CLAMP_ENABLE_EXT;
            }
        }
        dyn.dynamicStateCount = n_dyn;
        dyn.pDynamicStates = dyn_states;

        rs.rasterizerDiscardEnable = rasterization_enabled ? VK_FALSE : VK_TRUE;
        rs.depthClampEnable = depth_clamp ? VK_TRUE : VK_FALSE;  // ignored when the dynamic state is on
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;

        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        ms.alphaToCoverageEnable = (blend.alpha_to_coverage && rasterization_enabled) ? VK_TRUE : VK_FALSE;

        // One blend state per subpass color slot. Blending is dropped where the format cannot blend (integer
        // targets: Metal ignores blending there, Vulkan forbids it).
        n_color = sig.color_count();
        cbas = blend;
        for (uint32_t i = 0; i < n_color; ++i) {
            if (cbas[i].blendEnable &&
                !(vk_format_features(sig.color[i]) & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
                cbas[i].blendEnable = VK_FALSE;
            }
        }
        cb.attachmentCount = n_color;
        cb.pAttachments = n_color ? cbas.data() : nullptr;
        // Framebuffer fetch pass with rasterization order access (the subpass has the matching flag): input
        // attachment reads see the writes of earlier fragments at the same sample, as on Apple GPUs.
        if (sig.fetch && n_color && g_fetch_raster_order) {
            cb.flags |= VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT;
        }

        // Depth/stencil values are dynamic (see dyn_states); these are the Metal defaults for the no-dynamic case.
        dss.depthTestEnable = VK_FALSE;
        dss.depthWriteEnable = VK_FALSE;
        dss.depthCompareOp = VK_COMPARE_OP_ALWAYS;
        dss.front = {VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_STENCIL_OP_KEEP, VK_COMPARE_OP_ALWAYS, 0xFFu, 0xFFu, 0};
        dss.back = dss.front;
        dss.minDepthBounds = 0.0f;
        dss.maxDepthBounds = 1.0f;
    }
    GfxFixedState(const GfxFixedState&) = delete;
    GfxFixedState& operator=(const GfxFixedState&) = delete;

    void apply_all(VkGraphicsPipelineCreateInfo& g) const {
        g.pVertexInputState = &vi;
        g.pInputAssemblyState = &ia;
        g.pViewportState = &vps;
        g.pRasterizationState = &rs;
        g.pMultisampleState = &ms;
        g.pColorBlendState = &cb;
        g.pDepthStencilState = &dss;
        g.pDynamicState = &dyn;
    }
};

// Tessellation pipeline (metal_tess.hpp): generated VS + TCS, the post-tessellation vertex function as the TES,
// the fragment function, a patch list. No pipeline library, no PSO-library record, no stub retry: a failure leaves
// the PSO without a pipeline and its drawPatches are dropped (logged).
VkPipeline compile_tess_pipeline(MlrMTLFunction* tes_fn, MlrMTLFunction* fs_fn, const RtSignature& sig,
                                 const BlendStates& blend, VkPipelineLayout layout, VkRenderPass rp,
                                 const VertexInputState* vin, bool depth_clamp, const TessPipelineConfig& cfg) {
    VkDevice dev = g_vk->device();
    if (!g_vk->tessellation_enabled()) {
        MLR_LOGW(kTag, "Tessellation PSO (tes=%s): no tessellationShader feature on this device, draws dropped",
                 fn_name_or(tes_fn, "none"));
        return VK_NULL_HANDLE;
    }
    if (!tes_fn || tes_fn->is_fallback || tes_fn->tess_domain == 0) {
        MLR_LOGW(kTag, "Tessellation PSO: post-tessellation vertex function %s was not translated, draws dropped",
                 fn_name_or(tes_fn, "none"));
        return VK_NULL_HANDLE;
    }
    std::vector<VkShaderModule> temp_modules;
    auto make = [&](const std::vector<uint32_t>& words) {
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = words.size() * sizeof(uint32_t);
        smci.pCode = words.data();
        VkShaderModule m = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &smci, nullptr, &m) != VK_SUCCESS) return VkShaderModule(VK_NULL_HANDLE);
        temp_modules.push_back(m);
        return m;
    };
    const VkShaderModule vs = make(build_tess_vertex_spirv(cfg));
    const VkShaderModule tcs = make(build_tess_control_spirv(cfg));
    const VkShaderModule tes = fn_module_for_compile(tes_fn, temp_modules);
    const VkShaderModule fs = (fs_fn && !fs_fn->is_fallback) ? fn_module_for_compile(fs_fn, temp_modules) : VK_NULL_HANDLE;
    VkPipeline out = VK_NULL_HANDLE;
    if (vs != VK_NULL_HANDLE && tcs != VK_NULL_HANDLE && tes != VK_NULL_HANDLE) {
        std::vector<VkPipelineShaderStageCreateInfo> stages;
        auto add = [&](VkShaderStageFlagBits st, VkShaderModule m) {
            VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            s.stage = st;
            s.module = m;
            s.pName = "main";
            stages.push_back(s);
        };
        add(VK_SHADER_STAGE_VERTEX_BIT, vs);
        add(VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, tcs);
        add(VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, tes);
        if (fs != VK_NULL_HANDLE) add(VK_SHADER_STAGE_FRAGMENT_BIT, fs);
        GfxFixedState fx(true, sig, blend, vin, depth_clamp && g_vk->depth_clamp_enabled());
        fx.ia.topology = VK_PRIMITIVE_TOPOLOGY_PATCH_LIST;
        // Metal's tessellator: (0,0) of the domain at the lower left, as in OpenGL (unverified on a device; MoltenVK
        // makes the same choice in the other direction).
        VkPipelineTessellationDomainOriginStateCreateInfo origin{
            VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_DOMAIN_ORIGIN_STATE_CREATE_INFO};
        origin.domainOrigin = VK_TESSELLATION_DOMAIN_ORIGIN_LOWER_LEFT;
        VkPipelineTessellationStateCreateInfo ts{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO};
        ts.pNext = &origin;
        ts.patchControlPoints = cfg.cps;
        VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpci.stageCount = static_cast<uint32_t>(stages.size());
        gpci.pStages = stages.data();
        fx.apply_all(gpci);
        gpci.pTessellationState = &ts;
        gpci.layout = layout;
        gpci.renderPass = rp;
        const int64_t t0 = steady_now_ns();
        const VkResult res = vkCreateGraphicsPipelines(dev, g_vk->pipeline_cache(), 1, &gpci, nullptr, &out);
        g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(steady_now_ns() - t0), std::memory_order_relaxed);
        if (res != VK_SUCCESS) {
            out = VK_NULL_HANDLE;
            MLR_LOGW(kTag, "Tessellation PSO: vkCreateGraphicsPipelines failed (%d) tes=%s fs=%s, draws dropped",
                     static_cast<int>(res), fn_name_or(tes_fn, "none"), fn_name_or(fs_fn, "none"));
        } else {
            g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
            static std::atomic<uint32_t> s_log{0};
            if (s_log.fetch_add(1, std::memory_order_relaxed) < 20) {
                MLR_LOGI(kTag, "Tessellation PSO: tes=%s fs=%s domain=%s cps=%u partition=%u winding=%u step=%u "
                         "maxFactor=%u fields=0x%x", fn_name_or(tes_fn, "none"), fn_name_or(fs_fn, "none"),
                         cfg.domain == 2 ? "quad" : "triangle", cfg.cps, cfg.partition, cfg.winding, cfg.factor_step,
                         cfg.max_factor, cfg.input_mask);
            }
        }
    } else {
        MLR_LOGW(kTag, "Tessellation PSO: shader modules could not be made (tes=%s), draws dropped",
                 fn_name_or(tes_fn, "none"));
    }
    for (VkShaderModule m : temp_modules) vkDestroyShaderModule(dev, m, nullptr);
    return out;
}

VkPipeline compile_graphics_pipeline_for_rp(
    MlrMTLFunction* vs_fn,
    MlrMTLFunction* fs_fn,
    bool rasterization_enabled,
    const RtSignature& sig,
    const BlendStates& blend,
    VkPipelineLayout layout,
    VkRenderPass rp,
    const VertexInputState* vin,
    bool debug_fullscreen_vs = false,
    bool depth_clamp = false,  // static depthClampEnable (g_static_depth_clamp drivers only)
    bool cache_only = false,     // only a pipeline-cache hit, never a compile (null = not cached); no stub retry
    bool no_stub_retry = false) {  // a failed compile returns null instead of a pipeline with stub stages
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE || rp == VK_NULL_HANDLE || layout == VK_NULL_HANDLE) {
        return VK_NULL_HANDLE;
    }
    if (cache_only && !g_vk->supports_cache_control()) return VK_NULL_HANDLE;
    depth_clamp = depth_clamp && rasterization_enabled && g_vk->depth_clamp_enabled();
    if (vs_fn && vs_fn->isa != g_cls_function) vs_fn = nullptr;
    if (fs_fn && fs_fn->isa != g_cls_function) fs_fn = nullptr;
    // Depth-only pipelines (no color attachment; MetalDebugOptions::depth_only_no_fs, marker machlator_keep_depth_fs):
    // a fragment shader that can only write colors (frag_no_effects) has nothing to write here, so the stage is left
    // out, and no stub fragment stage is added when the game gave none (Vulkan allows a pipeline without one; depth and
    // stencil tests, depth writes and occlusion counts do not need it). Stray 0.1.94 (log logs095): shadow atlas
    // 6144x2048 19 ms and depth prepass 17 ms of a 108 ms frame, 15 M depth-only vertices a frame. Kept: any shader
    // that discards, writes depth / stencil / sample mask or memory, alpha to coverage, the debug stages.
    const bool depth_only_pipeline = g_debug_opts.depth_only_no_fs && rasterization_enabled && sig.color_count() == 0 &&
                                     !blend.alpha_to_coverage && !debug_fullscreen_vs;
    if (depth_only_pipeline && fs_fn && !cache_only) {
        static std::atomic<uint64_t> s_dropped{0}, s_kept{0};
        const bool drop = fs_fn->frag_no_effects;
        const uint64_t n = (drop ? s_dropped : s_kept).fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Depth-only pipeline #%llu %s: vs=%s fs=%s (%s)", static_cast<unsigned long long>(n),
                     drop ? "without its fragment stage" : "keeps its fragment stage", trace_fn_tag(vs_fn).c_str(),
                     trace_fn_tag(fs_fn).c_str(),
                     drop ? "the shader writes only colors, the pass has none"
                          : "the shader discards or writes depth / stencil / sample mask / memory");
        }
    }
    if (depth_only_pipeline && fs_fn && fs_fn->frag_no_effects) fs_fn = nullptr;
    VkDevice dev = g_vk->device();
    // G-buffer null-FS experiment (build_null_fs_spirv). Not during the PSO warm-up: the cache keeps the real
    // pipelines, and a run without the marker finds them there. The G-buffer: depth + 3 or 4 color attachments, the
    // first A2R10G10B10_UNORM. The world's passes have 3 colors, dynamic objects (characters, vehicles) a 4th one;
    // 0.1.140 took only >= 4 and so replaced the dynamic objects alone. The HDR target (B10G11R11, 3 colors) is not
    // a G-buffer pass.
    // The null-VS experiment (build_null_vs_spirv) takes the same pipelines and replaces both stages; its FS has no
    // inputs, since the null VS writes no varyings.
    const bool gbuffer_experiment =
        (g_gbuffer_null_fs || g_gbuffer_null_vs || g_gbuffer_raster_discard) && !t_psolib_warmup &&
        !debug_fullscreen_vs && rasterization_enabled && fn_has_module(fs_fn) && !fs_fn->is_fallback &&
        sig.color_count() >= 3 && sig.ds != VK_FORMAT_UNDEFINED &&
        (sig.color[0] == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ||
         // Lies of P (UE4 4.27 base pass): scene color B10G11R11 + GBufferA..E, depth-stencil.
         (sig.color[0] == VK_FORMAT_B10G11R11_UFLOAT_PACK32 && sig.color_count() >= 5));
    const bool null_fs = gbuffer_experiment && (g_gbuffer_null_fs || g_gbuffer_null_vs);
    const bool null_vs = null_fs && g_gbuffer_null_vs;
    // Raster-discard experiment: the game's stages unchanged, nothing rasterized. What the G-buffer draws keep is the
    // vertex work (attribute fetch, vertex shader, primitive assembly) plus the fixed cost of a draw.
    const bool raster_discard = gbuffer_experiment && !null_fs && g_gbuffer_raster_discard;
    if (raster_discard && !cache_only) g_null_fs_pipelines.fetch_add(1, std::memory_order_relaxed);
    // by_id: the game's stages are named by module identifier (fn_stage_by_identifier) with
    // FAIL_ON_PIPELINE_COMPILE_REQUIRED; *id_miss = the cache did not have the pipeline (the caller compiles again
    // without by_id). Not used for stub stages and the experiments.
    bool id_miss = false;
    auto build_with_stages = [&](bool force_stub, bool by_id = false) -> VkPipeline {
        std::vector<VkShaderModule> temp_modules;
        VkPipelineShaderStageModuleIdentifierCreateInfoEXT vs_idci{}, fs_idci{};
        std::vector<VkPipelineShaderStageCreateInfo> stages;
        bool has_vs = false;
        if (!force_stub && debug_fullscreen_vs) {
            const std::vector<uint32_t> dbg_vs = build_debug_fullscreen_vs_spirv();
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = dbg_vs.size() * sizeof(uint32_t);
            smci.pCode = dbg_vs.data();
            VkShaderModule vs_mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &smci, nullptr, &vs_mod) == VK_SUCCESS && vs_mod != VK_NULL_HANDLE) {
                temp_modules.push_back(vs_mod);
                VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                s.stage = VK_SHADER_STAGE_VERTEX_BIT;
                s.module = vs_mod;
                s.pName = "main";
                stages.push_back(s);
                has_vs = true;
            } else {
                MLR_LOGW(kTag, "Debug fullscreen VS: vkCreateShaderModule failed, using game vertex shader");
            }
        }
        // Set when the null-VS module was created; the null FS then has no inputs. If it failed, both game shaders
        // stay (the FS below falls back to the null-FS experiment with the game VS).
        bool null_vs_used = false;
        if (!force_stub && null_vs) {
            const std::vector<uint32_t> words = build_null_vs_spirv();
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = words.size() * sizeof(uint32_t);
            smci.pCode = words.data();
            VkShaderModule m = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &smci, nullptr, &m) == VK_SUCCESS && m != VK_NULL_HANDLE) {
                temp_modules.push_back(m);
                VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                s.stage = VK_SHADER_STAGE_VERTEX_BIT;
                s.module = m;
                s.pName = "main";
                stages.push_back(s);
                has_vs = true;
                null_vs_used = true;
            } else {
                MLR_LOGW(kTag, "EXPERIMENT null VS: vkCreateShaderModule failed for vs=%s, game shader kept",
                         fn_tag(vs_fn));
            }
        }
        // A stub vertex function (AIR the translator could not handle) writes a position that rasterizes nothing and no
        // varyings, so the game's fragment function never runs with it: the stub fragment stage goes in its place. With
        // the game's one, its inputs came from no output, and Qualcomm's compiler crashed linking such a pair (RoboCop
        // 0.4.2: SIGSEGV in mlr-pso-1, "TFDataMap[PreRasOutputEntries[i]].first != MAX_VPC_LIMIT"). Same picture.
        const bool stub_vs_alone = !force_stub && !has_vs && vs_fn && vs_fn->is_fallback && fs_fn && !fs_fn->is_fallback;
        if (stub_vs_alone && !cache_only) {
            static std::atomic<uint64_t> s_n{0};
            const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 4 || (n & (n - 1)) == 0) {
                MLR_LOGI(kTag, "Pipeline #%llu of a stub vertex function: built without the game's fragment function "
                         "(vs=%s fs=%s; the stub draws nothing either way)", static_cast<unsigned long long>(n),
                         fn_tag(vs_fn), fn_tag(fs_fn));
            }
        }
        // Fragment inputs no vertex output feeds: logged (pipeline libraries leave such pairs to this path, which the
        // crash report lists).
        if (!cache_only && !force_stub && !stub_vs_alone && !null_fs && !null_vs_used && !debug_fullscreen_vs) {
            note_varying_gap(vs_fn, fs_fn);
        }
        // The game's own stages: their modules may have to be made from the SPIR-V cache (fn_module_for_compile).
        const bool vs_by_id = by_id && !force_stub && !has_vs && fn_has_identifier(vs_fn);
        const bool fs_by_id = by_id && !force_stub && !null_fs && !stub_vs_alone && fn_has_identifier(fs_fn);
        const VkShaderModule vs_game =
            (!force_stub && !has_vs && !vs_by_id) ? fn_module_for_compile(vs_fn, temp_modules) : VK_NULL_HANDLE;
        const VkShaderModule fs_game = (!force_stub && !fs_by_id && !stub_vs_alone)
                                           ? fn_module_for_compile(fs_fn, temp_modules)
                                           : VK_NULL_HANDLE;
        if (vs_game != VK_NULL_HANDLE || vs_by_id) {
            VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            s.stage = VK_SHADER_STAGE_VERTEX_BIT;
            s.module = vs_game;
            s.pName = "main";
            if (vs_by_id) fn_stage_by_identifier(vs_fn, s, vs_idci);
            stages.push_back(s);
            has_vs = true;
        }
        if (fs_game != VK_NULL_HANDLE || fs_by_id) {
            VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
            s.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            s.module = fs_game;
            s.pName = "main";
            s.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_FRAGMENT_BIT);  // 64-lane waves (Adreno 6xx / 7xx)
            if (fs_by_id) fn_stage_by_identifier(fs_fn, s, fs_idci);
            if (null_fs) {
                const std::vector<uint32_t> words = build_null_fs_spirv(null_vs_used ? nullptr : fs_fn, sig);
                VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
                smci.codeSize = words.size() * sizeof(uint32_t);
                smci.pCode = words.data();
                VkShaderModule m = VK_NULL_HANDLE;
                if (vkCreateShaderModule(dev, &smci, nullptr, &m) == VK_SUCCESS && m != VK_NULL_HANDLE) {
                    temp_modules.push_back(m);
                    s.module = m;
                    const uint32_t n = g_null_fs_pipelines.fetch_add(1, std::memory_order_relaxed) + 1;
                    if (n <= 5 || n % 100 == 0) {
                        MLR_LOGI(kTag, "EXPERIMENT null %s #%u: vs=%s fs=%s -> constant FS (%d varyings, %u colors)",
                                 null_vs_used ? "VS + FS" : "FS", n, fn_tag(vs_fn), fn_tag(fs_fn),
                                 null_vs_used ? 0 : __builtin_popcount(fs_fn->frag_input_mask), sig.color_count());
                    }
                } else {
                    MLR_LOGW(kTag, "EXPERIMENT null FS: vkCreateShaderModule failed for fs=%s, game shader kept",
                             fn_tag(fs_fn));
                }
            }
            stages.push_back(s);
        }
        if (!has_vs) {
            auto vs_bytes = make_stub_spirv_bytes(ShaderStage::Vertex);
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = vs_bytes.size();
            smci.pCode = reinterpret_cast<const uint32_t*>(vs_bytes.data());
            VkShaderModule vs_mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &smci, nullptr, &vs_mod) == VK_SUCCESS && vs_mod != VK_NULL_HANDLE) {
                temp_modules.push_back(vs_mod);
                VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                s.stage = VK_SHADER_STAGE_VERTEX_BIT;
                s.module = vs_mod;
                s.pName = "main";
                stages.push_back(s);
            }
        }
        if (stages.size() == 1 && stages[0].stage == VK_SHADER_STAGE_VERTEX_BIT && rasterization_enabled &&
            !depth_only_pipeline) {
            auto fs_bytes = make_stub_spirv_bytes(ShaderStage::Fragment);
            VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            smci.codeSize = fs_bytes.size();
            smci.pCode = reinterpret_cast<const uint32_t*>(fs_bytes.data());
            VkShaderModule fs_mod = VK_NULL_HANDLE;
            if (vkCreateShaderModule(dev, &smci, nullptr, &fs_mod) == VK_SUCCESS && fs_mod != VK_NULL_HANDLE) {
                temp_modules.push_back(fs_mod);
                VkPipelineShaderStageCreateInfo s{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
                s.stage = VK_SHADER_STAGE_FRAGMENT_BIT;
                s.module = fs_mod;
                s.pName = "main";
                stages.push_back(s);
            }
        }

        GfxFixedState fx(rasterization_enabled, sig, blend, vin, depth_clamp);
        if (raster_discard) fx.rs.rasterizerDiscardEnable = VK_TRUE;
        const uint32_t n_color = fx.n_color;
        const BlendStates& cbas = fx.cbas;
        const uint32_t n_dyn = fx.dyn.dynamicStateCount;

        VkGraphicsPipelineCreateInfo gpci{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gpci.stageCount = static_cast<uint32_t>(stages.size());
        gpci.pStages = stages.data();
        fx.apply_all(gpci);
        gpci.layout = layout;
        gpci.renderPass = rp;
        if (g_perf_diag && g_vk->supports_executable_stats() && !cache_only) {
            gpci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
        }
        // Only the pipeline cache is asked (metal_runtime_pso_gpl.inl): VK_PIPELINE_COMPILE_REQUIRED = not there.
        const bool used_id = vs_by_id || fs_by_id;
        if (cache_only || used_id) gpci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;

        VkPipeline out_pipe = VK_NULL_HANDLE;
        InflightPipeline* inflight = inflight_begin();
        if (inflight) {
            uint32_t n_attr = vin ? static_cast<uint32_t>(vin->attrs.size()) : 0;
            uint32_t n_bind = vin ? static_cast<uint32_t>(vin->bindings.size()) : 0;
            char fmts[96];
            size_t fo = 0;
            fmts[0] = '\0';
            for (uint32_t i = 0; i < n_color && fo + 12 < sizeof(fmts); ++i) {
                fo += static_cast<size_t>(std::snprintf(fmts + fo, sizeof(fmts) - fo, "%s%d%s", i ? "," : "",
                                                        static_cast<int>(sig.color[i]),
                                                        cbas[i].blendEnable ? "b" : ""));
            }
            std::snprintf(inflight->desc, sizeof(inflight->desc),
                          "graphics%s%s%s%s vs=%s(%zu w)%s fs=%s(%zu w)%s raster=%d colors=[%s] ds=%d "
                          "vin=%u attrs/%u binds dyn=%u",
                          force_stub ? " [stub stages]" : "", debug_fullscreen_vs ? " [debug VS]" : "",
                          depth_clamp ? " [depth clamp]" : "",
                          (null_fs && !force_stub) ? (null_vs_used ? " [null VS+FS experiment]" : " [null FS experiment]")
                                                   : "",
                          fn_name_or(vs_fn, "stub"), fn_words(vs_fn),
                          vs_fn ? (" " + trace_fn_tag(vs_fn)).c_str() : "",
                          fn_name_or(fs_fn, "stub"), fn_words(fs_fn),
                          fs_fn ? (" " + trace_fn_tag(fs_fn)).c_str() : "",
                          rasterization_enabled ? 1 : 0, fmts, static_cast<int>(sig.ds), n_attr, n_bind, n_dyn);
            inflight_set_stage(inflight, 0, (force_stub || debug_fullscreen_vs || null_vs_used) ? nullptr : vs_fn);
            inflight_set_stage(inflight, 1, (force_stub || null_fs || stub_vs_alone) ? nullptr : fs_fn);
        }
        const int64_t t0 = steady_now_ns();
        g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
        g_hud_building_gfx.fetch_add(1, std::memory_order_relaxed);
        VkResult res = vkCreateGraphicsPipelines(dev, g_vk->pipeline_cache(), 1, &gpci, nullptr, &out_pipe);
        g_hud_building_gfx.fetch_sub(1, std::memory_order_relaxed);
        g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
        inflight_end(inflight);
        const int64_t dt = steady_now_ns() - t0;
        if (res == VK_SUCCESS) hud_note_pipeline(false, fn_name_or(fs_fn, fn_name_or(vs_fn, "stub")), dt, used_id);
        g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
        if (used_id) {
            (res == VK_SUCCESS ? g_stat_fn_id_hits : g_stat_fn_id_misses).fetch_add(1, std::memory_order_relaxed);
        }
        if (cache_only || (used_id && res != VK_SUCCESS)) {
            for (VkShaderModule m : temp_modules) vkDestroyShaderModule(dev, m, nullptr);
            if (res != VK_SUCCESS) {  // VK_PIPELINE_COMPILE_REQUIRED: not in the cache
                if (used_id && res == VK_PIPELINE_COMPILE_REQUIRED) id_miss = true;
                return VK_NULL_HANDLE;
            }
            g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
            return out_pipe;
        }
        // 0.2.16: a depth-only pipeline (no fragment function) is "vs:<hash>+-", as in the "GPU top" rows: Palworld's
        // heaviest depth pass (vs:153c917dddc3+-, 8.6 M indices a frame) had no driver statistics.
        const std::string pair_key =
            vs_fn ? trace_fn_tag(vs_fn) + "+" + (fs_fn ? trace_fn_tag(fs_fn) : std::string("-")) : std::string();
        if (res == VK_SUCCESS && !force_stub && !debug_fullscreen_vs && !null_fs && !used_id &&
            (!t_psolib_warmup || (g_perf_diag && !pair_key.empty() && hot_pipeline_wanted(pair_key)))) {
            // Driver statistics of the first pipeline of this shader pair; a heavy spiller (or a hot pipeline of the
            // previous session, also inside the warm-up) gets its assembly logged (needs the shader modules, so
            // before they are destroyed).
            const std::string& key = pair_key;
            const std::string st = note_driver_stats(key, out_pipe);
            if (!st.empty()) maybe_dump_driver_ir(key, st, gpci);
        }
        for (VkShaderModule m : temp_modules) {
            vkDestroyShaderModule(dev, m, nullptr);
        }
        if (dt >= kSlowPipelineNs && note_slow_pipeline()) {
            MLR_LOGI(kTag, "Slow pipeline compile: %.0f ms graphics vs=%s(%zu)%s fs=%s(%zu)%s (cache %s)",
                     static_cast<double>(dt) * 1e-6, fn_name_or(vs_fn, "stub"), fn_words(vs_fn), fn_tag(vs_fn),
                     fn_name_or(fs_fn, "stub"), fn_words(fs_fn), fn_tag(fs_fn),
                     g_vk->pipeline_cache() != VK_NULL_HANDLE ? "on" : "off");
        }
        if (res != VK_SUCCESS) return VK_NULL_HANDLE;
        g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
        maybe_save_pipeline_cache();
        return out_pipe;
    };

    // Not logged per PSO any more: with a warm VkPipelineCache most of these are cache hits, and one line per
    // PSO read as "everything is compiled again". Real compile cost shows up as "Slow pipeline compile".
    // A hot pipeline of the previous session (hot_pipelines.txt) is compiled from its modules, even during the PSO
    // warm-up and when the pipeline cache has it: the driver-assembly dump (maybe_dump_driver_ir) needs the modules
    // and a real compile. Until 0.1.52 the hot render pipelines of LoP were never dumped (all were cache hits).
    const bool hot_dump = g_perf_diag && vs_fn && !null_fs && !debug_fullscreen_vs &&
                          hot_pipeline_wanted(trace_fn_tag(vs_fn) + "+" +
                                              (fs_fn ? trace_fn_tag(fs_fn) : std::string("-")));
    if (cache_only) {
        if (null_fs || raster_discard || debug_fullscreen_vs) return VK_NULL_HANDLE;  // experiments compile in full
        if (hot_dump) return VK_NULL_HANDLE;                        // compiled in full below for the dump
        return build_with_stages(false, /*by_id=*/true);  // an identifier miss = not cached as well
    }
    static std::atomic<uint64_t> gfx_pso_log{0};
    if (!t_psolib_warmup && (gfx_pso_log.fetch_add(1, std::memory_order_relaxed) < 20 ||
                             (vs_fn && vs_fn->is_fallback) || (fs_fn && fs_fn->is_fallback))) {
        MLR_LOGI(kTag, "Creating graphics PSO: vs=%s(%zu)%s fs=%s(%zu)%s%s",
                 fn_name_or(vs_fn, "stub"), fn_words(vs_fn), fn_tag(vs_fn),
                 fn_name_or(fs_fn, "stub"), fn_words(fs_fn), fn_tag(fs_fn),
                 debug_fullscreen_vs ? " [DEBUG fullscreen VS]" : "");
    }
    VkPipeline pipe =
        build_with_stages(false, /*by_id=*/!debug_fullscreen_vs && !null_fs && !raster_discard && !hot_dump);
    if (pipe == VK_NULL_HANDLE && id_miss) pipe = build_with_stages(false);  // not cached: compile from the modules
    if (pipe != VK_NULL_HANDLE && !debug_fullscreen_vs) {
        psolib_record_graphics(vs_fn, fs_fn, rasterization_enabled, sig, blend, vin, depth_clamp, /*in_cache=*/true);
    }
    if (pipe == VK_NULL_HANDLE && no_stub_retry) {
        MLR_LOGW(kTag, "vkCreateGraphicsPipelines failed (vs=%s, fs=%s); the caller keeps its pipeline",
                 fn_name_or(vs_fn, "none"), fn_name_or(fs_fn, "none"));
        return VK_NULL_HANDLE;
    }
    if (pipe == VK_NULL_HANDLE) {
        MLR_LOGW(kTag, "vkCreateGraphicsPipelines failed (vs=%s, fs=%s) -> retrying with stub stages",
                 (vs_fn && !vs_fn->meta.name.empty()) ? vs_fn->meta.name.c_str() : "none",
                 (fs_fn && !fs_fn->meta.name.empty()) ? fs_fn->meta.name.c_str() : "none");
        pipe = build_with_stages(true);
    }
    return pipe;
}

// What a pipeline is built from, held for a background thread: metal_runtime_pso_build.inl
#include "metal_runtime_pso_build.inl"
// Pipeline libraries, cache-only lookups and the background compile thread: metal_runtime_pso_gpl.inl
#include "metal_runtime_pso_gpl.inl"
// Pipelines built without stopping the frame: metal_runtime_pso_compile_pool.inl
#include "metal_runtime_pso_compile_pool.inl"

// ---- Metal Shader Converter stage-in functions ----
// A converter vertex function that reads its attributes through a linked function (links_stage_in) is a stub on its
// own. The game makes the stage-in function at run time from its vertex layout (IRMetalLibSynthesizeStageInFunction)
// and links it with -[MTLRenderPipelineDescriptor setVertexLinkedFunctions:] (RoboCop: Rogue City, UE5). Each (vertex
// function, linked functions) pair is translated once with the body built in (air_rt_link.cpp stage_in_link) and the
// result is shared by the pipelines of that pair for the rest of the run; the SPIR-V disk cache keeps it across runs.
std::mutex g_stage_in_mtx;
std::unordered_map<uint64_t, MlrMTLFunction*> g_stage_in_variants;  // retained; nullptr = the pair does not translate
std::atomic<uint64_t> g_stage_in_made{0}, g_stage_in_failed{0}, g_stage_in_cached{0};

// The variant for this pipeline (+0, kept by g_stage_in_variants), or nullptr: the stub vertex function stays.
MlrMTLFunction* stage_in_variant(MlrMTLFunction* vs, objc::ObjcObject* linked) {
    vs = valid_fn(vs);
    if (!vs || !vs->links_stage_in) return nullptr;
    std::vector<const MetallibFunction*> metas;
    std::vector<MlrMTLFunction*> fns;
    for (MlrMTLFunction* f : rt::linked_functions_of(linked)) {
        if (f && !f->meta.bitcode.empty()) {
            metas.push_back(&f->meta);
            fns.push_back(f);
        }
    }
    if (metas.empty()) {
        static std::atomic<uint64_t> s_n{0};
        const uint64_t n = s_n.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 4 || (n & (n - 1)) == 0) {
            MLR_LOGW(kTag, "Stage-in #%llu: vertex function %s %s reads its attributes through a linked function, but "
                     "the pipeline descriptor links %s: stub", static_cast<unsigned long long>(n), vs->meta.name.c_str(),
                     trace_fn_tag(vs).c_str(), linked ? "no function with its AIR" : "nothing (vertexLinkedFunctions nil)");
        }
        return nullptr;
    }
    // The vertex function's AIR: in memory, or in the PSO library once it was dropped there (drop_fn_sources).
    MetallibFunction air_copy;
    const MetallibFunction* air = &vs->meta;
    if (air->bitcode.empty()) {
        if (!vs->lib_key || g_debug_opts.pso_library_dir.empty() ||
            !psolib_load_fn(g_debug_opts.pso_library_dir, vs->lib_key, air_copy)) {
            if (log_first_time(("stage-in no AIR " + vs->meta.name).c_str())) {
                MLR_LOGE(kTag, "Stage-in: vertex function %s %s has no AIR left to link with (PSO library entry %016llx "
                         "unreadable): stub", vs->meta.name.c_str(), trace_fn_tag(vs).c_str(),
                         static_cast<unsigned long long>(vs->lib_key));
            }
            return nullptr;
        }
        air = &air_copy;
    }
    uint64_t key = vs->lib_key ? vs->lib_key : psolib_fn_key_of(*air);
    for (const MetallibFunction* m : metas) {
        const uint64_t k2 = psolib_fn_key_of(*m);
        for (int i = 0; i < 8; ++i) {
            key ^= (k2 >> (8 * i)) & 0xff;
            key *= 0x100000001b3ULL;
        }
    }
    {
        std::lock_guard lock(g_stage_in_mtx);
        if (auto it = g_stage_in_variants.find(key); it != g_stage_in_variants.end()) return it->second;
    }
    // Shader debugging: the stage-in functions go to the dump folder (they exist only while the game runs).
    if (g_debug_opts.dump_all_fallback_air) {
        std::lock_guard lock(g_dump_mtx);
        for (MlrMTLFunction* f : fns) dump_function_locked(f, "stage-in function");
    }
    std::vector<uint32_t> spirv;
    std::string err;
    ShaderTranslateInfo info;
    const int64_t t0 = steady_now_ns();
    const bool ok = translate_linked_vertex_to_spirv(*air, metas, spirv, err, &info);
    const double ms = static_cast<double>(steady_now_ns() - t0) * 1e-6;
    MlrMTLFunction* v = nullptr;
    if (ok) {
        realize_constexpr_samplers();  // slots the translation (or the cache file) named get their VkSamplers
        v = objc::make_object<MlrMTLFunction>(g_cls_function);
        v->meta.name = vs->meta.name;
        v->meta.stage = vs->meta.stage;
        v->meta.hash = vs->meta.hash;
        v->spirv = std::move(spirv);
        v->spirv_words = static_cast<uint32_t>(v->spirv.size());
        v->spv_cache_path = info.cache_path;
        v->spv_cache_exact = !info.cache_path.empty() && !info.post_processed;
        v->stage_in_linked = true;
        set_fn_trace_tag(v);
        scan_spirv_vertex_inputs(v->spirv, v);
        v->skinned = spirv_vs_skinned(v->spirv);
        v->writes_layer = v->writes_layer || spirv_writes_layer(v->spirv);
        VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        smci.codeSize = v->spirv.size() * sizeof(uint32_t);
        smci.pCode = v->spirv.data();
        if (!g_vk || g_vk->device() == VK_NULL_HANDLE ||
            vkCreateShaderModule(g_vk->device(), &smci, nullptr, &v->module) != VK_SUCCESS) {
            err = "vkCreateShaderModule failed";
            objc::release_object(v);
            v = nullptr;
        } else {
            drop_fn_sources(v);  // its SPIR-V: kept by the disk cache entry
        }
    }
    MlrMTLFunction* kept = nullptr;
    {
        std::lock_guard lock(g_stage_in_mtx);
        auto [it, fresh] = g_stage_in_variants.emplace(key, v);
        kept = it->second;
        if (!fresh && v) objc::release_object(v);  // another thread made the same pair first
        if (!fresh) return kept;
    }
    if (!v) {
        const uint64_t n = g_stage_in_failed.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            MLR_LOGE(kTag, "Stage-in #%llu: vertex function %s %s with %s (%zu linked) does not translate: %s; stub",
                     static_cast<unsigned long long>(n), vs->meta.name.c_str(), trace_fn_tag(vs).c_str(),
                     metas[0]->name.c_str(), metas.size(), err.c_str());
        }
        if (g_debug_opts.dump_all_fallback_air) {
            std::lock_guard lock(g_dump_mtx);
            dump_function_locked(vs, "stage-in link failed");
        }
        return nullptr;
    }
    const bool from_cache = info.cache_hit;
    const uint64_t n = (from_cache ? g_stage_in_cached : g_stage_in_made).fetch_add(1, std::memory_order_relaxed) + 1;
    if (n <= 8 || (n & (n - 1)) == 0) {
        MLR_LOGI(kTag, "Stage-in %s #%llu: vertex function %s %s linked with %s (%zu functions): %u words, %.1f ms",
                 from_cache ? "(disk cache)" : "translated", static_cast<unsigned long long>(n), vs->meta.name.c_str(),
                 trace_fn_tag(v).c_str(), metas[0]->name.c_str(), metas.size(), v->spirv_words, ms);
    }
    return v;
}

void* dev_new_render_pso(MlrMTLDevice*, objc::SEL, MlrMTLRenderPipelineDescriptor* desc, void** /*error*/) {
    if (!desc || !g_vk || g_vk->device() == VK_NULL_HANDLE) return nullptr;
    if (!ensure_bindless_infra()) return nullptr;
    auto* pso = static_cast<MlrMTLRenderPipelineState*>(objc::alloc_object(g_cls_pso, sizeof(MlrMTLRenderPipelineState)));

    // Attachment signature and per-slot blend state from the descriptor (Metal: a slot whose pixelFormat is
    // Invalid is unused; the PSO must match the render pass formats it is used with).
    RtSignature sig;
    BlendStates blend{};
    static std::atomic<uint32_t> s_odd_pso_logs{0};
    for (uint32_t i = 0; i < kMaxColorAttachments; ++i) {
        auto* ca = desc->color_attachments ? desc->color_attachments->atts[i] : nullptr;
        VkPipelineColorBlendAttachmentState& cba = blend[i];
        cba.colorWriteMask = 0;
        if (!ca || ca->pixel_format == 0) continue;
        audit_format_use(ca->pixel_format, 16u, "renderPSO.color");
        sig.color[i] = mtl_pixel_format_to_vk(ca->pixel_format);
        if (sig.color[i] == VK_FORMAT_UNDEFINED) {
            MLR_LOGW(kTag, "Render PSO color[%u]: pixel format %llu has no Vulkan format, slot dropped (fs=%s)", i,
                     static_cast<unsigned long long>(ca->pixel_format), fn_name_or(desc->fragment_fn, "none"));
            continue;
        }
        cba.colorWriteMask = mtl_write_mask_to_vk(ca->write_mask);
        if ((ca->write_mask & 0xF) != 0xF && s_odd_pso_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
            MLR_LOGI(kTag, "Render PSO color[%u] writeMask=0x%llx (vk=0x%x) blend=%d fmt=%llu vs=%s fs=%s", i,
                     static_cast<unsigned long long>(ca->write_mask), cba.colorWriteMask, ca->blending_enabled ? 1 : 0,
                     static_cast<unsigned long long>(ca->pixel_format), fn_name_or(desc->vertex_fn, "none"),
                     fn_name_or(desc->fragment_fn, "none"));
        }
        if (ca->blending_enabled) {
            cba.blendEnable = VK_TRUE;
            cba.srcColorBlendFactor = mtl_blend_factor_to_vk(ca->src_rgb);
            cba.dstColorBlendFactor = mtl_blend_factor_to_vk(ca->dst_rgb);
            cba.colorBlendOp = mtl_blend_op_to_vk(ca->rgb_blend_op);
            cba.srcAlphaBlendFactor = mtl_blend_factor_to_vk(ca->src_alpha);
            cba.dstAlphaBlendFactor = mtl_blend_factor_to_vk(ca->dst_alpha);
            cba.alphaBlendOp = mtl_blend_op_to_vk(ca->alpha_blend_op);
        }
    }
    // Depth and stencil share one Vulkan attachment: a combined format, or whichever of the two is set.
    if (desc->depth_pixel_format) audit_format_use(desc->depth_pixel_format, 16u, "renderPSO.depth");
    if (desc->stencil_pixel_format) audit_format_use(desc->stencil_pixel_format, 16u, "renderPSO.stencil");
    {
        const VkFormat df = desc->depth_pixel_format ? mtl_pixel_format_to_vk(desc->depth_pixel_format) : VK_FORMAT_UNDEFINED;
        const VkFormat sf = desc->stencil_pixel_format ? mtl_pixel_format_to_vk(desc->stencil_pixel_format) : VK_FORMAT_UNDEFINED;
        sig.ds = df != VK_FORMAT_UNDEFINED ? df : sf;
        if (df != VK_FORMAT_UNDEFINED && sf != VK_FORMAT_UNDEFINED && df != sf) {
            static std::atomic<uint32_t> s_warn{0};
            if (s_warn.fetch_add(1, std::memory_order_relaxed) < 5) {
                MLR_LOGW(kTag, "Render PSO with separate depth (%llu) and stencil (%llu) formats: Vulkan has one "
                         "depth/stencil attachment, stencil dropped (fs=%s)",
                         static_cast<unsigned long long>(desc->depth_pixel_format),
                         static_cast<unsigned long long>(desc->stencil_pixel_format), fn_name_or(desc->fragment_fn, "none"));
            }
        }
    }
    if (!desc->rasterization_enabled && s_odd_pso_logs.fetch_add(1, std::memory_order_relaxed) < 20) {
        MLR_LOGI(kTag, "Render PSO with rasterization disabled: vs=%s", fn_name_or(desc->vertex_fn, "none"));
    }
    // alphaToCoverageEnabled (0.1.93; marker machlator_no_alpha_to_coverage = ignored as before). Coverage comes from
    // the fragment shader's alpha of color 0, so a PSO without a fragment function or color 0 keeps it off.
    if (desc->alpha_to_coverage) {
        static std::atomic<uint64_t> s_a2c{0};
        const bool on = g_debug_opts.alpha_to_coverage && desc->rasterization_enabled && desc->fragment_fn &&
                        sig.color[0] != VK_FORMAT_UNDEFINED;
        blend.alpha_to_coverage = on;
        const uint64_t n = s_a2c.fetch_add(1, std::memory_order_relaxed) + 1;
        if (n <= 8 || (n & (n - 1)) == 0) {
            MLR_LOGI(kTag, "Render PSO #%llu with alphaToCoverage: %s (sampleCount=%llu, color0 fmt=%d, vs=%s fs=%s)",
                     static_cast<unsigned long long>(n),
                     on ? "on" : (g_debug_opts.alpha_to_coverage ? "off (no fragment function / color 0)"
                                                                 : "IGNORED (machlator_no_alpha_to_coverage)"),
                     static_cast<unsigned long long>(desc->sample_count), static_cast<int>(sig.color[0]),
                     fn_name_or(desc->vertex_fn, "none"), fn_name_or(desc->fragment_fn, "none"));
        }
    }
    // Framebuffer fetch: a fragment function reading its colour attachments ([[color(n)]], input attachments in set
    // kFetchSet) gets the fetch pipeline layout, and from now on every pass with colour attachments is a fetch pass.
    bool fetch = false;
    if (desc->fragment_fn && desc->fragment_fn->isa == g_cls_function && desc->fragment_fn->fb_fetch_mask &&
        desc->rasterization_enabled) {
        if (g_fetch_pipeline_layout == VK_NULL_HANDLE) {
            MLR_LOGW(kTag, "Render PSO fs=%s reads colour attachments (mask 0x%x) but the fetch pipeline layout is "
                     "missing: pipeline not created", fn_name_or(desc->fragment_fn, "none"),
                     desc->fragment_fn->fb_fetch_mask);
            return pso;
        }
        fetch = true;
        if (!g_fb_fetch_on.exchange(true, std::memory_order_acq_rel)) {
            MLR_LOGI(kTag, "Framebuffer fetch on (first PSO fs=%s, attachments mask 0x%x): colour attachments are input "
                     "attachments from the next render pass on, %s", fn_name_or(desc->fragment_fn, "none"),
                     desc->fragment_fn->fb_fetch_mask,
                     g_fetch_raster_order ? "rasterization order access" : "by-region barrier between fetch draws");
        }
    }
    sig.fetch = g_fb_fetch_on.load(std::memory_order_acquire) && sig.color_count() > 0;
    pso->fetch = fetch;
    pso->sig = sig;
    pso->blend = blend;
    // A converter vertex function with its stage-in function built in, when the descriptor links one (stage_in_variant).
    MlrMTLFunction* vs_linked = (desc->vertex_fn && desc->vertex_fn->isa == g_cls_function && desc->vertex_fn->links_stage_in)
                                    ? stage_in_variant(desc->vertex_fn, desc->vertex_linked)
                                    : nullptr;
    hold_function(pso->vertex_fn, vs_linked ? vs_linked : desc->vertex_fn);  // pass-format variants are built from them later
    hold_function(pso->fragment_fn, desc->fragment_fn);
    objc::set_object_dtor(pso, &render_pso_dtor);
    pso->rasterization_enabled = desc->rasterization_enabled;
    pso->render_pass = compat_render_pass(sig);  // shared, owned by the compat cache
    pso->pipeline_layout = fetch ? g_fetch_pipeline_layout : g_shared_pipeline_layout;
    pso->vertex_input = build_vertex_input(desc->vertex_desc, pso->vertex_fn);
    if (pso->vertex_fn && pso->vertex_fn->isa == g_cls_function && pso->vertex_fn->tess_domain != 0) {
        TessPipelineConfig& c = pso->tess_cfg;
        pso->tess = true;
        c.domain = pso->vertex_fn->tess_domain;
        c.cps = pso->vertex_fn->tess_cps;
        c.partition = static_cast<uint32_t>(desc->tess_partition);
        c.winding = static_cast<uint32_t>(desc->tess_winding);
        c.factor_step = static_cast<uint32_t>(desc->tess_factor_step & 3u);
        c.max_factor = static_cast<uint32_t>(std::min<uint64_t>(desc->tess_max_factor, 64));
        c.input_mask = pso->vertex_fn->vertex_input_mask;
        c.int_mask = pso->vertex_fn->vertex_input_int_mask;
        c.sint_mask = pso->vertex_fn->vertex_input_sint_mask;
        pso->tess_cp_index_type = static_cast<uint32_t>(desc->tess_cp_index_type);
        if (desc->tess_factor_format != 0 || desc->tess_factor_scale || desc->tess_partition > 3) {
            MLR_LOGW(kTag, "Tessellation PSO %s: factorFormat=%llu scaleEnabled=%d partition=%llu not handled "
                     "(half factors, no scale assumed)", fn_name_or(pso->vertex_fn, "none"),
                     static_cast<unsigned long long>(desc->tess_factor_format), desc->tess_factor_scale ? 1 : 0,
                     static_cast<unsigned long long>(desc->tess_partition));
        }
        if (!desc->rasterization_enabled) {
            MLR_LOGW(kTag, "Tessellation PSO %s with rasterization disabled: not handled, draws dropped",
                     fn_name_or(pso->vertex_fn, "none"));
            return pso;
        }
    }
    // Everything the build needs is in the PSO now. Read it through render_pso_main_pipeline().
    GfxBuild b = gfx_build_of(pso, pso->sig);
    if (gfx_no_wait()) {
        pso_create_in_background(pso, std::move(b));  // metal_runtime_pso_compile_pool.inl
        return pso;
    }
    // The full pipeline from the cache, or one linked from libraries now and the full compile in the background
    // (metal_runtime_pso_gpl.inl), else the full compile here: the PSO is finished when the game's call returns.
    pso->main.value = gfx_build_compile(b);
    gfx_build_published(b, pso);
    return pso;
}

struct ComputeLimits {
    uint32_t max_size[3] = {1024, 1024, 64};
    uint32_t max_invocations = 1024;
    uint32_t subgroup_size = 64;
    uint32_t max_groups[3] = {65535, 65535, 65535};  // maxComputeWorkGroupCount (Vulkan's guaranteed minimum)
};
const ComputeLimits& compute_limits() {
    static ComputeLimits lim = [] {
        ComputeLimits l;
        if (!g_vk || g_vk->physical_device() == VK_NULL_HANDLE) return l;
        VkPhysicalDeviceSubgroupProperties sgp{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SUBGROUP_PROPERTIES};
        VkPhysicalDeviceProperties2 pp2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
        pp2.pNext = &sgp;
        vkGetPhysicalDeviceProperties2(g_vk->physical_device(), &pp2);
        for (int i = 0; i < 3; ++i) l.max_size[i] = pp2.properties.limits.maxComputeWorkGroupSize[i];
        l.max_invocations = pp2.properties.limits.maxComputeWorkGroupInvocations;
        // With the wave pinned to 64 a workgroup holds at most maxComputeWorkgroupSubgroups waves (Turnip on
        // Adreno 6xx / 7xx reports invocations for 128-lane waves).
        if (const uint32_t w64 = g_vk->wave64_max_invocations()) l.max_invocations = std::min(l.max_invocations, w64);
        for (int i = 0; i < 3; ++i) {
            l.max_size[i] = std::min(l.max_size[i], l.max_invocations);
            if (pp2.properties.limits.maxComputeWorkGroupCount[i]) l.max_groups[i] = pp2.properties.limits.maxComputeWorkGroupCount[i];
        }
        l.subgroup_size = g_vk->translated_subgroup_size();
        if (!l.subgroup_size && sgp.subgroupSize) l.subgroup_size = sgp.subgroupSize;
        MLR_LOGI(kTag, "Compute limits: workgroup %ux%ux%u, %u invocations, subgroup %u, group count %ux%ux%u",
                 l.max_size[0], l.max_size[1], l.max_size[2], l.max_invocations, l.subgroup_size, l.max_groups[0],
                 l.max_groups[1], l.max_groups[2]);
        return l;
    }();
    return lim;
}

// Unreal Engine's particle kernels, built before the game dispatches them: metal_runtime_particles.inl
#include "metal_runtime_particles.inl"

// `into`: a pipeline built ahead for metal_runtime_particles.inl, into that cache and not the run's own.
VkPipeline create_compute_pipeline(MlrMTLFunction* fn, uint32_t x, uint32_t y, uint32_t z, const uint32_t* stage_in,
                                   VkPipelineCache into) {
    // Threadgroup size (SpecIds 0..2), then the stage-in descriptor words when there is one (kStageInSpecBase..).
    uint32_t spec_data[3 + kStageInSpecWords] = {x, y, z};
    VkSpecializationMapEntry entries[3 + kStageInSpecWords] = {{0, 0, 4}, {1, 4, 4}, {2, 8, 4}};
    uint32_t n_spec = 3;
    if (stage_in) {
        for (uint32_t i = 0; i < kStageInSpecWords; ++i, ++n_spec) {
            spec_data[n_spec] = stage_in[i];
            entries[n_spec] = {kStageInSpecBase + i, n_spec * 4, 4};
        }
    }
    VkSpecializationInfo spec{n_spec, entries, n_spec * 4, spec_data};

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    // The function's module, or one made from the SPIR-V cache for this compile (fn_module_for_compile); the latter
    // is destroyed when this function returns, after the driver statistics / IR dump below have used the pipeline.
    struct TempModules {
        std::vector<VkShaderModule> v;
        ~TempModules() {
            for (VkShaderModule m : v) vkDestroyShaderModule(g_vk->device(), m, nullptr);
        }
    } temp_modules;
    // First by module identifier (a pipeline-cache hit reads no SPIR-V), then from the module.
    VkPipelineShaderStageModuleIdentifierCreateInfoEXT idci{};
    const bool by_id = fn_has_identifier(fn);
    cpci.stage.module = by_id ? VK_NULL_HANDLE : fn_module_for_compile(fn, temp_modules.v);
    if (!by_id && cpci.stage.module == VK_NULL_HANDLE) return VK_NULL_HANDLE;  // logged by fn_module_for_compile
    cpci.stage.pName = "main";
    cpci.stage.pSpecializationInfo = &spec;
    // 64-lane waves on GPUs that could run 128 (Adreno 6xx / 7xx; vk_context.hpp kTranslatorWave). compute_variant
    // keeps the workgroup within maxComputeWorkgroupSubgroups * 64.
    cpci.stage.pNext = g_vk->wave64_stage_pnext(VK_SHADER_STAGE_COMPUTE_BIT);
    const void* const stage_pnext = cpci.stage.pNext;
    if (by_id) fn_stage_by_identifier(fn, cpci.stage, idci);
    // A kernel translated with its linked ray tracing functions reads the set of top-level structures.
    cpci.layout = fn->rt_linked ? rt::pipeline_layout() : g_shared_pipeline_layout;
    const bool ahead = into != VK_NULL_HANDLE;
    if (g_perf_diag && !ahead && g_vk->supports_executable_stats()) {
        cpci.flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    InflightPipeline* inflight = inflight_begin();
    if (inflight) {
        std::snprintf(inflight->desc, sizeof(inflight->desc), "compute fn=%s(%zu w) %s tg=%ux%ux%u",
                      fn_name_or(fn, "?"), fn_words(fn), trace_fn_tag(fn).c_str(), x, y, z);
        inflight_set_stage(inflight, 0, fn);
        inflight_set_stage(inflight, 1, nullptr);
    }
    const int64_t t0 = steady_now_ns();
    if (!ahead) g_pipeline_compile_depth.fetch_add(1, std::memory_order_relaxed);
    g_hud_building_cs.fetch_add(1, std::memory_order_relaxed);
    VkResult r = VK_PIPELINE_COMPILE_REQUIRED;
    bool hud_cached = false;
    if (by_id) {
        const VkPipelineCreateFlags flags = cpci.flags;
        cpci.flags |= VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT;
        r = vkCreateComputePipelines(g_vk->device(), g_vk->pipeline_cache(), 1, &cpci, nullptr, &pipe);
        (r == VK_SUCCESS ? g_stat_fn_id_hits : g_stat_fn_id_misses).fetch_add(1, std::memory_order_relaxed);
        hud_cached = r == VK_SUCCESS;
        cpci.flags = flags;
        if (r != VK_SUCCESS) pipe = VK_NULL_HANDLE;
    }
    if (r != VK_SUCCESS && !ahead && !stage_in) {
        pipe = particles::from_pack(cpci, fn->pack_key, {x, y, z});
        if (pipe != VK_NULL_HANDLE) {
            r = VK_SUCCESS;
            hud_cached = true;
        }
    }
    if (by_id && r != VK_SUCCESS) {  // not cached: from the module
        cpci.stage.pNext = stage_pnext;
        cpci.stage.module = fn_module_for_compile(fn, temp_modules.v);
        r = cpci.stage.module != VK_NULL_HANDLE ? VK_PIPELINE_COMPILE_REQUIRED : VK_ERROR_INITIALIZATION_FAILED;
    }
    if (r == VK_PIPELINE_COMPILE_REQUIRED) {
        r = vkCreateComputePipelines(g_vk->device(), ahead ? into : g_vk->pipeline_cache(), 1, &cpci, nullptr, &pipe);
    }
    g_hud_building_cs.fetch_sub(1, std::memory_order_relaxed);
    if (!ahead) g_pipeline_compile_depth.fetch_sub(1, std::memory_order_relaxed);
    inflight_end(inflight);
    const int64_t dt = steady_now_ns() - t0;
    if (!ahead) g_pipeline_compile_ns.fetch_add(static_cast<uint64_t>(dt), std::memory_order_relaxed);
    if (r == VK_SUCCESS) hud_note_pipeline(true, fn_name_or(fn, "cs"), dt, hud_cached);
    if (!ahead && dt >= kSlowPipelineNs && note_slow_pipeline()) {
        // Compute pipelines are built lazily at the first dispatch, i.e. on the game's render thread.
        MLR_LOGI(kTag, "Slow pipeline compile: %.0f ms compute fn=%s(%zu)%s tg=%ux%ux%u", static_cast<double>(dt) * 1e-6,
                 !fn->meta.name.empty() ? fn->meta.name.c_str() : "cs", fn_words(fn), fn_tag(fn), x, y, z);
    }
    if (r != VK_SUCCESS) {
        MLR_LOGE(kTag, "vkCreateComputePipelines failed (%d): fn=%s tg=%ux%ux%u%s", static_cast<int>(r),
                 !fn->meta.name.empty() ? fn->meta.name.c_str() : "cs", x, y, z, fn_tag(fn));
        return VK_NULL_HANDLE;
    }
    if (ahead) return pipe;
    g_pipelines_created.fetch_add(1, std::memory_order_relaxed);
    maybe_save_pipeline_cache();
    // Recorded in the PSO library only once a dispatch uses it (compute_variant -> psolib_record_compute).
    if (!t_psolib_warmup) note_driver_stats(trace_fn_tag(fn), pipe);
    if (cpci.stage.module != VK_NULL_HANDLE) maybe_dump_compute_ir(trace_fn_tag(fn), cpci);  // needs the module
    return pipe;
}

constexpr uint32_t kDefaultTg[3] = {8, 8, 1};

std::mutex g_cs_variant_mtx;
struct CsVariantKey {
    const void* pso;
    uint32_t x, y, z;
    bool operator==(const CsVariantKey& o) const { return pso == o.pso && x == o.x && y == o.y && z == o.z; }
};
struct CsVariantKeyHash {
    size_t operator()(const CsVariantKey& k) const {
        uint64_t h = reinterpret_cast<uintptr_t>(k.pso) * 0x9E3779B97F4A7C15ULL;
        h ^= (static_cast<uint64_t>(k.x) << 40) ^ (static_cast<uint64_t>(k.y) << 20) ^ k.z;
        return static_cast<size_t>(h ^ (h >> 29));
    }
};
std::unordered_map<CsVariantKey, VkPipeline, CsVariantKeyHash> g_cs_variants;  // guarded by g_cs_variant_mtx
// PSOs with a variant being compiled (outside the lock); compute_pso_dtor waits for them on g_cs_compiled_cv, so no
// variant of a dead PSO enters g_cs_variants for a later PSO at the same address to inherit.
std::unordered_multiset<const void*> g_cs_compiling;  // guarded by g_cs_variant_mtx
std::condition_variable g_cs_compiled_cv;
// 0.1.270: variants being compiled right now (a dispatch waits for a background compile of the same variant instead
// of compiling it a second time), variants a background thread built that no dispatch has asked for yet, and how often
// each threadgroup size was asked for by a dispatch (the guess for functions the PSO library does not know). All
// guarded by g_cs_variant_mtx.
std::unordered_set<CsVariantKey, CsVariantKeyHash> g_cs_inflight;
std::unordered_set<CsVariantKey, CsVariantKeyHash> g_cs_pre_unused;
// Variants a dispatch has had, so recorded in the PSO library (0.1.57).
std::unordered_set<CsVariantKey, CsVariantKeyHash> g_cs_recorded;
std::unordered_map<uint64_t, uint32_t> g_cs_tg_hist;  // x | y << 21 | z << 42 -> new variants at a dispatch
uint32_t g_cs_tg_hist_total = 0;
std::atomic<uint64_t> g_cs_dispatch_compiles{0}, g_cs_dispatch_compile_ns{0};
std::atomic<uint64_t> g_cs_precompiled{0}, g_cs_precompiled_used{0};

// Compute PSO released by the game: drop its function and its cached variants (a later PSO at the same address
// must not inherit them). Their VkPipelines go once command buffers in flight are done with them (retire_pipelines).
// The PSO's variant_slots hold only pipelines that are also in g_cs_variants, so they are retired here too.
void compute_pso_dtor(objc::ObjcObject* o) {
    auto* pso = static_cast<MlrMTLComputePipelineState*>(o);
    bg_cancel_owner(pso);  // queued background compiles of its variants are dropped, a running one finishes
    std::vector<VkPipeline> pipes{pso->pipeline};
    pso->pipeline = VK_NULL_HANDLE;
    {
        std::unique_lock lock(g_cs_variant_mtx);
        g_cs_compiled_cv.wait(lock, [pso] { return g_cs_compiling.count(pso) == 0; });
        std::erase_if(g_cs_pre_unused, [pso](const CsVariantKey& k) { return k.pso == pso; });
        std::erase_if(g_cs_recorded, [pso](const CsVariantKey& k) { return k.pso == pso; });
        std::erase_if(g_cs_variants, [pso, &pipes](const auto& kv) {
            if (kv.first.pso != pso) return false;
            pipes.push_back(kv.second);
            return true;
        });
    }
    retire_pipelines(std::move(pipes));
    hold_function(pso->fn, nullptr);
    rt::pso_release(pso);
}

// Pipeline specialised for Metal's threadsPerThreadgroup (translated shaders take WorkgroupSize from
// SpecIds 0..2). Returns VK_NULL_HANDLE when the size is not supported by the device.
VkPipeline compute_variant(MlrMTLComputePipelineState* pso, MTLSize tg) {
    if (!pso || !fn_has_module(pso->fn)) return pso ? pso->pipeline : VK_NULL_HANDLE;
    uint32_t x = static_cast<uint32_t>(std::max<uint64_t>(1, tg.width));
    uint32_t y = static_cast<uint32_t>(std::max<uint64_t>(1, tg.height));
    uint32_t z = static_cast<uint32_t>(std::max<uint64_t>(1, tg.depth));
    if (x == kDefaultTg[0] && y == kDefaultTg[1] && z == kDefaultTg[2] && pso->pipeline != VK_NULL_HANDLE) {
        return pso->pipeline;
    }
    const ComputeLimits& lim = compute_limits();
    if (x > lim.max_size[0] || y > lim.max_size[1] || z > lim.max_size[2] ||
        static_cast<uint64_t>(x) * y * z > lim.max_invocations) {
        static std::atomic<uint32_t> warn{0};
        if (warn.fetch_add(1, std::memory_order_relaxed) < 20) {
            MLR_LOGE(kTag, "threadsPerThreadgroup %ux%ux%u exceeds device limits (%ux%ux%u, %u); dispatch dropped (fn=%s)",
                     x, y, z, lim.max_size[0], lim.max_size[1], lim.max_size[2], lim.max_invocations,
                     pso->fn->meta.name.c_str());
        }
        return VK_NULL_HANDLE;
    }
    const CsVariantKey key{pso, x, y, z};
    // R10: the PSO's own slots first (no lock); see MlrMTLComputePipelineState::variant_slots.
    const bool use_slots = !legacy_record_paths();
    const uint64_t slot_key = static_cast<uint64_t>(x) | (static_cast<uint64_t>(y) << 21) | (static_cast<uint64_t>(z) << 42);
    if (use_slots) {
        for (const auto& s : pso->variant_slots) {
            const uint64_t k = s.key.load(std::memory_order_acquire);
            if (k == slot_key) return s.pipe;
            if (k == 0) break;  // slots are claimed in order: no later one is in use
        }
    }
    // Caches `pipe`, the value g_cs_variants holds for `key`, in a free slot (first claim wins; full = map only).
    // A background compile leaves the slots alone, so the first dispatch takes the map path and is counted.
    auto remember = [pso, slot_key, use_slots](VkPipeline pipe) {
        if (!use_slots || t_bg_worker) return;
        for (auto& s : pso->variant_slots) {
            uint64_t expected = 0;
            if (s.key.compare_exchange_strong(expected, MlrMTLComputePipelineState::kVariantClaiming,
                                              std::memory_order_acq_rel)) {
                s.pipe = pipe;
                s.key.store(slot_key, std::memory_order_release);
                return;
            }
            // A slot being filled right now (two stores away) may be this very variant from another thread: wait for
            // its key, else both would cache it and spend two slots (until 2026-12-09).
            while (expected == MlrMTLComputePipelineState::kVariantClaiming) {
                std::this_thread::yield();
                expected = s.key.load(std::memory_order_acquire);
            }
            if (expected == slot_key) return;  // another thread cached it already
        }
    };
    // The PSO library gets the variant once a dispatch has it (0.1.57; until then every compiled variant was recorded,
    // also those compiled ahead and never dispatched, and the next warm-up built them all). A ray tracing pipeline is its
    // kernel plus linked functions, which the library does not record. The map path runs about once per variant and
    // thread (the PSO's slots answer after it); psolib_add_state_locked drops repeats.
    auto record_used = [pso, x, y, z](VkPipeline p) {
        if (p != VK_NULL_HANDLE && !t_bg_worker && !t_psolib_warmup && !pso->fn->rt_linked) {
            psolib_record_compute(pso->fn, x, y, z);
        }
    };
    struct GameWait {  // the HUD's "the game waits for", and the sign for the background builds to hold back
        const bool counts = !t_bg_worker;
        GameWait() { g_cs_game_waits.fetch_add(counts, std::memory_order_relaxed); }
        ~GameWait() { g_cs_game_waits.fetch_sub(counts, std::memory_order_relaxed); }
    } game_wait;
    // Every dispatch waits for its pipeline, also with "do not wait for shader compiles" on (that is for render
    // pipelines, metal_runtime_pso_compile_pool.inl). A compute pass is often the only writer of data later passes
    // read, and many write it once: Palworld 0.1.86 (UE5) skipped 2048+ dispatches of 64x1x1 kernels within 10 ms of
    // the world load (the burst of uploads into persistent GPU buffers) and its world stayed black with only the HUD
    // drawn. The skips gained nothing there: they all fell on the loading screen (179 variants, 3.8 s of background
    // compiles), and after the load 3 new variants came in 10 s, then none. Cost of waiting: the first dispatch of a
    // variant not in the PSO library waits for its compile (54 ms on average on Adreno, 249 ms at most in that log);
    // the library records it, and the next start builds it in the warm-up.
    {
        UniqueLock lock(g_cs_variant_mtx);
        // A background thread compiling this very variant: wait for it rather than compile it twice (0.1.270).
        if (g_cs_inflight.count(key)) {
            g_cs_compiled_cv.wait(lock.std_lock(), [&key]() MLR_NO_THREAD_SAFETY_ANALYSIS { return g_cs_inflight.count(key) == 0; });
        }
        auto it = g_cs_variants.find(key);
        if (it != g_cs_variants.end()) {
            const VkPipeline found = it->second;
            if (!t_bg_worker && g_cs_pre_unused.erase(key)) {
                g_cs_precompiled_used.fetch_add(1, std::memory_order_relaxed);
            }
            const bool first_use = !t_bg_worker && g_cs_recorded.insert(key).second;
            lock.unlock();
            if (first_use) record_used(found);
            remember(found);
            return found;
        }
        if (!t_bg_worker) {
            ++g_cs_tg_hist[slot_key];
            ++g_cs_tg_hist_total;
        }
        g_cs_compiling.insert(pso);
        g_cs_inflight.insert(key);
    }
    // Compiled outside the lock (until 0.1.187 a compile, tens of ms on a pipeline cache miss, held every other
    // thread's variant lookup; docs/optimization-audit-5.md, Ch4). Two dispatch threads building the same new variant
    // at once both compile; the second result is dropped (it was never recorded into a command buffer).
    const int64_t t0 = steady_now_ns();
    VkPipeline pipe = create_compute_pipeline(pso->fn, x, y, z, pso->has_stage_in ? pso->stage_in : nullptr);
    if (!t_bg_worker) {
        const int64_t ns = steady_now_ns() - t0;
        g_cs_dispatch_compiles.fetch_add(1, std::memory_order_relaxed);
        g_cs_dispatch_compile_ns.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
        static std::atomic<uint32_t> s_logged{0};
        if (ns >= 30'000'000 && s_logged.fetch_add(1, std::memory_order_relaxed) < 100) {
            MLR_LOGI(kTag, "A dispatch waited %.0f ms for its pipeline: %s (%zu words) %ux%ux%u, %s%s, its state was created "
                     "%.0f ms before%s%s", static_cast<double>(ns) * 1e-6, fn_name_or(pso->fn, "cs"), fn_words(pso->fn), x, y, z,
                     kernel_kind_name(pso->fn->kind), particles::where_it_was(pso->fn), pso->created_ns ? static_cast<double>(t0 - pso->created_ns) * 1e-6 : 0.0,
                     pso->fn->arg_text.empty() ? "" : "; arguments: ", pso->fn->arg_text.c_str());
        }
    }
    std::unique_lock lock(g_cs_variant_mtx);
    if (!t_bg_worker && pipe != VK_NULL_HANDLE && g_cs_recorded.insert(key).second) {
        lock.unlock();
        record_used(pipe);  // outside the variant lock (file append)
        lock.lock();
    }
    g_cs_compiling.erase(g_cs_compiling.find(pso));
    g_cs_inflight.erase(key);
    g_cs_compiled_cv.notify_all();
    auto [it, inserted] = g_cs_variants.emplace(key, pipe);  // failures are cached as VK_NULL_HANDLE (logged once)
    if (inserted && t_bg_worker && pipe != VK_NULL_HANDLE) {
        g_cs_pre_unused.insert(key);
        g_cs_precompiled.fetch_add(1, std::memory_order_relaxed);
    }
    if (!inserted) {
        if (pipe != VK_NULL_HANDLE && pipe != it->second) vkDestroyPipeline(g_vk->device(), pipe, nullptr);
        remember(it->second);
        return it->second;
    }
    remember(pipe);
    return pipe;
}

void* dev_new_compute_pso_ex(MlrMTLDevice* dev, MlrMTLFunction* fn, void** error, const uint32_t* stage_in);
void* dev_new_compute_pso(MlrMTLDevice* dev, objc::SEL, MlrMTLFunction* fn, void** error) {
    return dev_new_compute_pso_ex(dev, fn, error, nullptr);
}

// `stage_in`: kStageInSpecWords words from the descriptor's stage input (nullptr = none).
void* dev_new_compute_pso_ex(MlrMTLDevice* dev, MlrMTLFunction* fn, void** error, const uint32_t* stage_in) {
    // A kernel that traces rays, asked for without a descriptor: no linked functions.
    if (fn && fn->rt_kernel) return rt::new_pipeline_state(dev, fn, nullptr, error);
    if (!fn_has_module(fn) || !g_vk || g_vk->device() == VK_NULL_HANDLE || !ensure_bindless_infra()) {
        static std::atomic<uint32_t> s_warn{0};
        if (s_warn.fetch_add(1, std::memory_order_relaxed) < 32) {
            MLR_LOGE(kTag, "newComputePipelineState -> nil: fn=%p %s (%s); the game's dispatches with it are dropped",
                     static_cast<void*>(fn), fn ? trace_fn_tag(fn).c_str() : "-",
                     !fn ? "no function" : !fn_has_module(fn) ? "no VkShaderModule" : "Vulkan not ready");
        }
        return nullptr;
    }
    auto* pso = static_cast<MlrMTLComputePipelineState*>(objc::alloc_object(g_cls_compute_pso, sizeof(MlrMTLComputePipelineState)));
    pso->pipeline_layout = g_shared_pipeline_layout;
    hold_function(pso->fn, fn);  // variants are built from it at dispatch time, long after the game released it
    pso->created_ns = steady_now_ns();
    objc::set_object_dtor(pso, &compute_pso_dtor);
    if (stage_in) {
        pso->has_stage_in = true;
        std::memcpy(pso->stage_in, stage_in, sizeof(pso->stage_in));
    }

    static std::atomic<uint64_t> cs_pso_log{0};
    if (cs_pso_log.fetch_add(1, std::memory_order_relaxed) < 20 || fn->is_fallback) {
        MLR_LOGI(kTag, "Creating compute PSO (pipelines are built per threadgroup size at dispatch): fn=%s(%zu)%s",
                 !fn->meta.name.empty() ? fn->meta.name.c_str() : "cs", fn_words(fn), fn_tag(fn));
    }
    // Pipelines are compiled lazily at the first dispatch, specialised for the threadgroup size actually
    // used (compiling every PSO eagerly at 8x8x1 took ~2 minutes at startup and was mostly wasted).
    pso->pipeline = VK_NULL_HANDLE;
    // 0.1.270: ...but the sizes a dispatch used in an earlier run ("U" lines of the PSO library) are compiled ahead by a
    // background thread, behind the compiles a dispatch is waiting for (bg_submit_urgent); the warm-up before the game
    // put them in the pipeline cache, so each is a cache hit of a few ms. 0.1.57: no more guessing a size from this
    // run's dispatches for functions the library does not know. Lies of P, 0.1.55: UE4 creates compute PSOs by the
    // thousand, the guesses queued 5600 compiles in a few minutes, 25 of the first 483 were ever dispatched and none of
    // the later ones, and the compiles the game was dispatching waited behind them.
    if (g_debug_opts.compute_precompile && !fn->rt_linked && fn->lib_key) {
        std::vector<std::array<uint32_t, 3>> sizes;
        {
            std::lock_guard lock(g_psolib_mtx);
            if (auto it = g_psolib_cs_sizes.find(fn->lib_key); it != g_psolib_cs_sizes.end()) sizes = it->second;
        }
        if (sizes.size() > 4) sizes.resize(4);
        for (const auto& tg : sizes) {
            bg_submit(pso, BgRank::kDispatch, [pso, tg] { compute_variant(pso, MTLSize{tg[0], tg[1], tg[2]}); });
        }
        static std::atomic<uint32_t> s_log{0};
        if (!sizes.empty() && s_log.fetch_add(1, std::memory_order_relaxed) < 5) {
            MLR_LOGI(kTag, "Compute PSO %s: %zu threadgroup size(s) used in an earlier run queued for a background "
                     "compile (first %ux%ux%u)", fn_tag(fn), sizes.size(), sizes[0][0], sizes[0][1], sizes[0][2]);
        }
    }
    return pso;
}

// --- PSO library warm-up -----------------------------------------------------------------------------------
struct WarmState {
    bool compute = false;
    uint64_t fn0 = 0;  // compute function / vertex function (0 = stub)
    uint64_t fn1 = 0;  // fragment function (0 = stub)
    uint32_t x = 1, y = 1, z = 1;
    bool raster = true;
    RtSignature sig;
    BlendStates blend{};
    const VertexInputState* vin = nullptr;  // G/R lines since 0.1.15; nullptr = no vertex buffers
    bool legacy_vin = false;                // G line from before 0.1.15 (vertex input unknown)
    bool legacy_sig = false;                // G line (before 0.1.23): attachment signature not recorded
    bool clamp = false;                     // R line with "DC": static depth-clamp variant (0.1.234+)
    const std::string* line = nullptr;
};

// Reads " <blendEnable> <srcC> <dstC> <opC> <srcA> <dstA> <opA> <mask>" into `c`; returns chars consumed or -1.
int parse_blend_fields(const char* p, VkPipelineColorBlendAttachmentState& c) {
    int sc = 0, dc = 0, oc = 0, sa = 0, da = 0, oa = 0, consumed = 0;
    unsigned be = 0, mask = 0;
    if (std::sscanf(p, " %u %d %d %d %d %d %d %u%n", &be, &sc, &dc, &oc, &sa, &da, &oa, &mask, &consumed) != 8) return -1;
    c.blendEnable = be ? VK_TRUE : VK_FALSE;
    c.srcColorBlendFactor = static_cast<VkBlendFactor>(sc);
    c.dstColorBlendFactor = static_cast<VkBlendFactor>(dc);
    c.colorBlendOp = static_cast<VkBlendOp>(oc);
    c.srcAlphaBlendFactor = static_cast<VkBlendFactor>(sa);
    c.dstAlphaBlendFactor = static_cast<VkBlendFactor>(da);
    c.alphaBlendOp = static_cast<VkBlendOp>(oa);
    c.colorWriteMask = mask;
    return consumed;
}

// Optional trailing vertex input token of R/G lines ("V2:..."); empty = no vertex buffers.
bool parse_warm_vin(const char* rest, WarmState& s) {
    while (*rest == ' ') ++rest;
    if (!*rest) return true;
    if (std::strncmp(rest, "V2:", 3) != 0) return false;
    VertexInputState vi;
    if (!decode_vertex_input(rest, vi)) return false;
    s.vin = intern_vertex_input(std::move(vi));
    return true;
}

bool parse_warm_state(const std::string& line, WarmState& s) {
    unsigned long long a = 0, b = 0;
    if (line[0] == 'U') {
        unsigned x = 0, y = 0, z = 0;
        if (std::sscanf(line.c_str(), "U %llx %u %u %u", &a, &x, &y, &z) != 4 || !a || !x || !y || !z) return false;
        s.compute = true;
        s.fn0 = a;
        s.x = x;
        s.y = y;
        s.z = z;
        return true;
    }
    if (line[0] == 'R') {  // 0.1.23+: MRT + depth/stencil
        int raster = 0, ds = 0, consumed = 0;
        unsigned n = 0;
        if (std::sscanf(line.c_str(), "R %llx %llx %d %d %u%n", &a, &b, &raster, &ds, &n, &consumed) != 5 ||
            n > kMaxColorAttachments) {
            return false;
        }
        const char* p = line.c_str() + consumed;
        for (unsigned i = 0; i < n; ++i) {
            int fmt = 0, c1 = 0;
            if (std::sscanf(p, " %d%n", &fmt, &c1) != 1 || fmt < 0) return false;
            p += c1;
            const int c2 = parse_blend_fields(p, s.blend[i]);
            if (c2 < 0) return false;
            p += c2;
            s.sig.color[i] = static_cast<VkFormat>(fmt);
        }
        s.sig.ds = static_cast<VkFormat>(ds);
        while (*p == ' ') ++p;
        if (p[0] == 'D' && p[1] == 'C' && (p[2] == ' ' || p[2] == '\0')) {
            s.clamp = true;
            p += 2;
            while (*p == ' ') ++p;
        }
        if (p[0] == 'A' && p[1] == 'C' && (p[2] == ' ' || p[2] == '\0')) {  // alphaToCoverage (0.1.93+)
            s.blend.alpha_to_coverage = g_debug_opts.alpha_to_coverage;
            p += 2;
        }
        if (!parse_warm_vin(p, s)) return false;
        s.fn0 = a;
        s.fn1 = b;
        s.raster = raster != 0;
        return true;
    }
    if (line[0] == 'G') {  // before 0.1.23: one color attachment, no depth
        int raster = 0, fmt = 0, consumed = 0;
        if (std::sscanf(line.c_str(), "G %llx %llx %d %d%n", &a, &b, &raster, &fmt, &consumed) != 4 || fmt <= 0) {
            return false;
        }
        const char* p = line.c_str() + consumed;
        const int c2 = parse_blend_fields(p, s.blend[0]);
        if (c2 < 0) return false;
        p += c2;
        while (*p == ' ') ++p;
        if (std::strncmp(p, "V2:", 3) == 0) {
            if (!parse_warm_vin(p, s)) return false;
        } else {
            s.legacy_vin = true;
        }
        s.sig.color[0] = static_cast<VkFormat>(fmt);
        s.legacy_sig = true;
        s.fn0 = a;
        s.fn1 = b;
        s.raster = raster != 0;
        return true;
    }
    return false;
}

// Runs fn(i) for i in [0, n) on worker threads; fn must be thread-safe. One queue (the next index), one thread per
// bulk compile core (every usable core but a small fastest class: 8s Gen 4 cores 0-6), and each job takes a slot of
// the compile governor (compile_governor.hpp): all threads work while the CPU is cool, fewer with rests in between as
// it warms up, one at a time with long rests when hot. Until 2026-12-08: up to 6 unbound threads at full speed from
// start to end (the CPU reached 105 C on a cold cache). The calling thread only waits: the workers' binding and nice
// must not stay on it. After skip_startup_compiling() the jobs in work are finished and no others begun.
template <typename Fn>
void parallel_for(size_t n, Fn&& fn) {
    if (n == 0) return;
    const size_t workers = std::min<size_t>(n, compile_gov::pool_threads());
    std::atomic<size_t> next{0};
    auto body = [&](size_t w) {
        char name[16];
        std::snprintf(name, sizeof(name), "mlr-warm-%zu", w);
        pthread_setname_np(pthread_self(), name);
        darwin::apply_compile_thread_policy(CompileCores::kBulk, name, 5);
        for (size_t i = next.fetch_add(1); i < n && !g_skip_compiling; i = next.fetch_add(1)) {
            compile_gov::Slot slot;
            if (g_skip_compiling) break;  // asked for while this thread waited for its slot
            fn(i);
        }
    };
    std::vector<std::thread> pool;
    pool.reserve(workers);
    for (size_t w = 0; w < workers; ++w) pool.emplace_back(body, w);
    for (auto& t : pool) t.join();
}

// Work the game cannot leave out of a frame while its pipeline is built (draw_waits_because), as far as a recorded state
// tells: dispatches, vertex work without a picture, passes without a depth buffer (full-screen ones, the screen itself),
// and passes with nothing but one (shadow maps, which may be drawn once and kept).
bool holds_the_game(const WarmState& s) {
    return s.compute || !s.raster || s.sig.ds == VK_FORMAT_UNDEFINED || s.sig.color_count() == 0;
}

struct WarmCounts {
    std::atomic<uint32_t> built{0}, failed{0}, skipped{0}, gone_through{0};
};

// A function of the PSO library with its shader module; null = it cannot be had. Its SPIR-V stays until the pipelines are
// made: if the driver's compiler faults on one, the crash report dumps exactly what it was compiling. Without it the
// report of Qualcomm's compiler crash (0.1.116) named the shaders but had nothing to save.
std::unique_ptr<MlrMTLFunction> load_warm_function(uint64_t key) {
    auto fn = std::make_unique<MlrMTLFunction>();
    fn->isa = g_cls_function;
    std::string err;
    ShaderTranslateInfo info;
    if (!psolib_load_fn(g_debug_opts.pso_library_dir, key, fn->meta) || !translate_air_to_spirv(fn->meta, fn->spirv, err, &info)) {
        MLR_LOGW(kTag, "PSO warm-up: shader %016llx unavailable (%s)", static_cast<unsigned long long>(key),
                 err.empty() ? "missing or corrupt library file" : err.c_str());
        return nullptr;
    }
    realize_constexpr_samplers();
    fn->is_fallback = info.fallback;
    fn->is_passthrough = info.passthrough;
    set_fn_trace_tag(fn.get());
    fn->lib_key = key;
    particles::recognise(fn.get(), fn->meta);
    scan_spirv_vertex_inputs(fn->spirv, fn.get());
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = fn->spirv.size() * sizeof(uint32_t);
    smci.pCode = fn->spirv.data();
    if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &fn->module) != VK_SUCCESS) return nullptr;
    std::vector<uint8_t>().swap(fn->meta.bitcode);  // only the module is needed from here on
    return fn;
}

// Builds the pipeline of a recorded state into the driver's cache, against the shared per-signature compatibility render
// pass. `function(key)`: the state's functions, null when missing. True = there is nothing left to do for this state.
template <typename Function>
bool build_warm_state(const WarmState& s, Function&& function, WarmCounts& count) {
    MlrMTLFunction* f0 = s.fn0 ? function(s.fn0) : nullptr;
    MlrMTLFunction* f1 = s.fn1 ? function(s.fn1) : nullptr;
    if ((s.fn0 && !f0) || (s.fn1 && !f1)) {
        count.skipped.fetch_add(1);
        return false;
    }
    // Recorded before 0.1.15 without its MTLVertexDescriptor: the game will record it again.
    if (s.legacy_vin && f0 && f0->vertex_input_mask) {
        count.skipped.fetch_add(1);
        return false;
    }
    // Framebuffer fetch: its pipelines need the fetch layout and fetch passes (whose subpass the recorded signature does not
    // describe), built when the game asks for them. Listed all the same: there is nothing to do here at the next start
    // either (Saleblazers went through 84 of them before every start).
    if (!s.compute && ((f1 && f1->fb_fetch_mask) || g_fb_fetch_on.load(std::memory_order_relaxed))) {
        count.skipped.fetch_add(1);
        return f1 && f1->fb_fetch_mask;
    }
    VkPipeline pipe = VK_NULL_HANDLE;
    t_psolib_warmup = true;
    if (s.compute) {
        const ComputeLimits& lim = compute_limits();
        if (s.x <= lim.max_size[0] && s.y <= lim.max_size[1] && s.z <= lim.max_size[2] &&
            static_cast<uint64_t>(s.x) * s.y * s.z <= lim.max_invocations) {
            pipe = create_compute_pipeline(f0, s.x, s.y, s.z);
        }
    } else if (const VkRenderPass rp = compat_render_pass(s.sig); rp != VK_NULL_HANDLE) {
        // A DC line recorded on a driver with static depth clamp builds the plain pipeline elsewhere (a cache hit when the
        // plain line was built too).
        pipe = compile_graphics_pipeline_for_rp(f0, f1, s.raster, s.sig, s.blend, g_shared_pipeline_layout, rp, s.vin, false,
                                                s.clamp && g_static_depth_clamp);
    }
    t_psolib_warmup = false;
    (pipe != VK_NULL_HANDLE ? count.built : count.failed).fetch_add(1);
    if (pipe == VK_NULL_HANDLE) return false;
    vkDestroyPipeline(g_vk->device(), pipe, nullptr);  // only the VkPipelineCache entry is wanted
    return true;
}

// The recorded pipelines the start has left, built while the game runs (BgRank::kRest: one at a time, in the order they
// were recorded, so that neighbours share their functions). All the jobs hold this; the last one ends it.
struct RestOfTheStart {
    std::unordered_map<uint64_t, std::unique_ptr<MlrMTLFunction>> functions;
    WarmCounts count;
    const int64_t t0 = steady_now_ns();
    uint32_t asked_for = 0;  // by the game, meanwhile
    size_t left = 0;

    void build(const std::string& line) {
        --left;
        {
            std::lock_guard lock(g_psolib_mtx);
            if (g_psolib_listed.count(line)) {
                ++asked_for;
                return;
            }
        }
        WarmState s;
        if (!parse_warm_state(line, s)) return;
        if (functions.size() > 32) functions.clear();
        const bool done = build_warm_state(s, [this](uint64_t key) {
            auto [it, missing] = functions.try_emplace(key);
            if (missing) it->second = load_warm_function(key);
            return it->second.get();
        }, count);
        if (!done) return;
        std::lock_guard lock(g_psolib_mtx);
        psolib_add_state_locked(line, /*in_cache=*/true);
    }
    ~RestOfTheStart() {
        MLR_LOGI(kTag, "Recorded pipelines the start had left: %u built while the game ran, %u the game had asked for before, %u "
                 "failed, %u without a shader, %zu not begun; %.0f s", count.built.load(), asked_for, count.failed.load(),
                 count.skipped.load(), left, static_cast<double>(steady_now_ns() - t0) * 1e-9);
        // Kept now: many games end without an end. What was cut short is saved by shutdown_flush.
        if (left == 0 && count.built != 0) save_pipeline_cache_now(/*force=*/true, /*wait=*/false);
    }
};

void build_rest_in_game(const std::vector<WarmState>& rest) {
    const auto work = std::make_shared<RestOfTheStart>();
    std::vector<const std::string*> lines;
    {
        std::lock_guard lock(g_psolib_mtx);
        for (const WarmState& s : rest) {
            if (!g_psolib_listed.count(*s.line)) lines.push_back(s.line);
        }
    }
    if (lines.empty()) return;
    work->left = lines.size();
    MLR_LOGI(kTag, "PSO warm-up: the game starts, %zu recorded pipelines are built while it runs", lines.size());
    for (const std::string* l : lines) bg_submit(nullptr, BgRank::kRest, [work, line = *l] { work->build(line); });
}

// Saves the cache now (the game must not lose it to a crash), then remembers what it contains.
void save_what_the_start_built(const std::vector<std::string>& lines) {
    const std::string& cache_path = g_debug_opts.pipeline_cache_path;
    if (cache_path.empty() || lines.empty()) return;
    bool idle = false;
    while (!g_cache_save_busy.compare_exchange_weak(idle, true)) {
        idle = false;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    {
        std::lock_guard lock(g_psolib_mtx);
        for (const std::string& l : lines) {
            if (g_psolib_listed.insert(l).second) g_psolib_built.push_back(l);
        }
    }
    save_pipeline_cache_and_list(cache_path);
    g_pipelines_at_last_save.store(g_pipelines_created.load());
    g_last_cache_save_ns.store(steady_now_ns());
    g_cache_save_busy.store(false, std::memory_order_release);
}

// Builds `todo` into the driver's cache and saves that. `first`: the part before the particle kernels.
void build_warm_states(const std::vector<WarmState>& todo, bool first, WarmCounts& count) {
    if (todo.empty()) return;
    const int64_t t_start = steady_now_ns();
    // 1) Shaders: AIR -> SPIR-V (mostly SPIR-V disk-cache hits) + VkShaderModule.
    std::unordered_set<uint64_t> fn_keys;
    for (const WarmState& s : todo) {
        if (s.fn0) fn_keys.insert(s.fn0);
        if (s.fn1) fn_keys.insert(s.fn1);
    }
    std::vector<uint64_t> keys(fn_keys.begin(), fn_keys.end());
    std::vector<std::unique_ptr<MlrMTLFunction>> fns(keys.size());
    std::atomic<uint32_t> fn_done{0};
    std::atomic<int64_t> last_log_ns{steady_now_ns()};
    auto progress = [&](const char* what, uint32_t done, size_t total) {
        // For the launcher's on-screen note: 's'haders or 'p'ipelines, one count for both of the first part.
        const bool shaders = what[0] == 's';
        if (first) {
            set_startup_stage(static_cast<StartupStage>(kStartupStageFirst), shaders ? done : static_cast<uint32_t>(keys.size()) + done,
                              static_cast<uint32_t>(keys.size() + todo.size()));
        } else {
            set_startup_stage(shaders ? StartupStage::WarmupShaders : StartupStage::WarmupPipelines, done, static_cast<uint32_t>(total));
        }
        const int64_t now = steady_now_ns();
        int64_t prev = last_log_ns.load(std::memory_order_relaxed);
        if (now - prev < 1'500'000'000LL || !last_log_ns.compare_exchange_strong(prev, now)) return;
        MLR_LOGI(kTag, "PSO warm-up: %s %u/%zu (%.0f%%), %.0f s", what, done, total,
                 total ? 100.0 * done / static_cast<double>(total) : 100.0, static_cast<double>(now - t_start) * 1e-9);
    };
    parallel_for(keys.size(), [&](size_t i) {
        fns[i] = load_warm_function(keys[i]);
        progress("shaders", fn_done.fetch_add(1) + 1, keys.size());
    });
    std::unordered_map<uint64_t, MlrMTLFunction*> by_key;
    for (size_t i = 0; i < keys.size(); ++i) {
        if (fns[i]) by_key.emplace(keys[i], fns[i].get());
    }

    // 2) Pipelines.
    const auto function = [&by_key](uint64_t key) -> MlrMTLFunction* {
        const auto it = by_key.find(key);
        return it == by_key.end() ? nullptr : it->second;
    };
    std::mutex done_mtx;
    std::vector<std::string> done_lines;
    std::atomic<uint32_t> n_done{0};
    parallel_for(g_skip_compiling ? 0 : todo.size(), [&](size_t i) {
        if (build_warm_state(todo[i], function, count)) {
            std::lock_guard lock(done_mtx);
            done_lines.push_back(*todo[i].line);
        }
        progress("pipelines", n_done.fetch_add(1) + 1, todo.size());
    });
    fns.clear();  // ~MlrMTLFunction destroys the shader modules

    // 3) Persist it.
    save_what_the_start_built(done_lines);
    count.gone_through += n_done.load();
}

PipelineWarmupResult warm_up_pipelines_impl(const std::vector<std::string>& shader_files, StartupBuild how, bool game_follows) {
    PipelineWarmupResult res;
    const std::string dir = g_debug_opts.pso_library_dir;
    if (dir.empty() || !g_vk || g_vk->device() == VK_NULL_HANDLE || !ensure_bindless_infra()) return res;
    const auto t_start = std::chrono::steady_clock::now();
    auto elapsed_s = [&] {
        return std::chrono::duration<double>(std::chrono::steady_clock::now() - t_start).count();
    };

    // `warmed`: the states already in the current VkPipelineCache (psolib_list_path; nothing is when the cache was not
    // loaded: a new cache version, a driver update or a first run). One shared list for every driver and translation
    // variant (until 0.1.59) made an rbuf_views run skip the warm-up of its own modules and compile them in game all
    // session (log 165212). Lists of 0.1.60 and earlier (.warmed.txt) drop their cache file at start.
    std::vector<std::string> lines;
    std::unordered_set<std::string> warmed;
    {
        std::lock_guard lock(g_psolib_mtx);
        if (!psolib_load_locked()) return res;
        lines.assign(g_psolib_states.begin(), g_psolib_states.end());
        warmed = g_psolib_listed;
    }
    res.recorded = static_cast<uint32_t>(lines.size());
    std::vector<WarmState> todo;
    std::unordered_set<uint64_t> fn_keys;
    uint32_t legacy_lines = 0, created_only_cs = 0;
    for (const auto& l : lines) {
        if (warmed.count(l)) continue;
        // "C": a compute state recorded when its pipeline was compiled, also by the compiles ahead of a first dispatch
        // that most often never came (Lies of P, 0.1.55: 25 of 483 used, then 0 of 170). Only "U" (used by a
        // dispatch, 0.1.57+) is built before the game starts; a "C" state the game uses comes back as "U".
        if (l[0] == 'C') {
            ++created_only_cs;
            continue;
        }
        WarmState s;
        if (!parse_warm_state(l, s)) {
            MLR_LOGW(kTag, "PSO library: unreadable state line '%s' ignored", l.c_str());
            continue;
        }
        s.line = &l;
        if (s.legacy_sig) {  // pre-0.1.23 state: no shaders to translate, nothing to build
            ++legacy_lines;
            continue;
        }
        if (s.fn0) fn_keys.insert(s.fn0);
        if (s.fn1) fn_keys.insert(s.fn1);
        todo.push_back(s);
    }
    res.pending = static_cast<uint32_t>(todo.size());
    if (created_only_cs) {
        MLR_LOGI(kTag, "PSO warm-up: %u compute states recorded at creation (before 0.1.57, not known to be used) "
                 "skipped; those a dispatch uses are recorded again", created_only_cs);
    }
    if (legacy_lines) {
        MLR_LOGI(kTag, "PSO warm-up: %u pre-0.1.23 graphics states (no depth/MRT signature) skipped; the game "
                 "records them again", legacy_lines);
    }
    if (todo.empty()) {
        MLR_LOGI(kTag, "PSO warm-up: all %u recorded pipelines are already in the pipeline cache", res.recorded);
        if (how != StartupBuild::kLeast) particles::prepare(shader_files, game_follows);
        return res;
    }
    const auto first_end = std::stable_partition(todo.begin(), todo.end(), &holds_the_game);
    const auto n_first = static_cast<size_t>(first_end - todo.begin());
    MLR_LOGI(kTag, "PSO warm-up: %zu of %u recorded pipelines to build (%zu shaders), first %zu the game would stand still "
             "for...", todo.size(), res.recorded, fn_keys.size(), n_first);
    const std::vector<WarmState> rest(first_end, todo.end());
    todo.erase(first_end, todo.end());

    WarmCounts count;
    build_warm_states(todo, true, count);
    if (how != StartupBuild::kLeast) particles::prepare(shader_files, game_follows);
    if (how == StartupBuild::kAll) build_warm_states(rest, false, count);

    res.built = count.built.load();
    res.failed = count.failed.load();
    res.skipped = count.skipped.load();
    res.seconds = elapsed_s();
    MLR_LOGI(kTag, "PSO warm-up done: %u built, %u failed, %u skipped (shader missing) of %u in %.1f s", res.built,
             res.failed, res.skipped, res.pending, res.seconds);
    if (const uint32_t left = res.pending - count.gone_through.load()) {
        MLR_LOGI(kTag, "PSO warm-up: %u of %u left%s", left, res.pending, g_skip_compiling ? ", cut short by the player" : "");
    }
    compile_gov::log_summary("the PSO warm-up");
    if (game_follows && (how == StartupBuild::kRestInGame || g_skip_compiling)) build_rest_in_game(rest);
    return res;
}
