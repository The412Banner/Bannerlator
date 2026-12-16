// FSR 4 of the launcher: the INT8 network after FSR 3.1 (nn_vk.hpp: what it does, the package format).
#include "nn_vk.hpp"

#include <time.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <sys/stat.h>
#include <vector>

#include "../../core/logger.hpp"

namespace machlator::gfx::nn {
namespace {

constexpr const char* kTag = "MLR_FSR4";

constexpr uint32_t kConvDotSpv[] = {
#include "shaders/nn_conv_dot.spv.inc"
};
constexpr uint32_t kConvPlainSpv[] = {
#include "shaders/nn_conv_plain.spv.inc"
};
constexpr uint32_t kConvRefSpv[] = {
#include "shaders/nn_conv_ref.spv.inc"
};
constexpr uint32_t kCheckSpv[] = {
#include "shaders/nn_check.spv.inc"
};
constexpr uint32_t kPackSpv[] = {
#include "shaders/nn_pack.spv.inc"
};
constexpr uint32_t kApplySpv[] = {
#include "shaders/nn_apply.spv.inc"
};

// Push constants of shaders/nn_conv.comp and nn_conv_ref.comp (std430: ivec2 at 8-byte offsets, then 7 ints and 3
// floats). nn_conv.comp takes k, stride, up0, relu and the channel counts from its specialization constants instead.
struct ConvPush {
    int32_t in_size[2], grid[2], out_size[2];
    int32_t cin0_4, cin1_4, cout_4, k, stride, up0, relu;
    float s0, s1, out_inv;
};
static_assert(sizeof(ConvPush) == 64, "push constant block must match nn_conv.comp");
// Push constants of shaders/nn_check.comp (pushed through the conv's pipeline layout).
struct CheckPush {
    int32_t n, slot;
};
// Specialization constants of shaders/nn_conv.comp, constant_id = field index (mirrored by
// tests/test_nn/run_nn_conv_test.py conv_spec).
struct ConvSpec {
    int32_t k, stride, up0, cin0_4, cin1_4, cout_4, ob, relu, wsh, tile, sw_n, st_n;
};
constexpr uint32_t kSpecCount = 12;
static_assert(sizeof(ConvSpec) == 4 * kSpecCount, "one int32 per specialization constant");
constexpr uint32_t kSharedBudget = 16384;  // bytes of shared memory a conv workgroup may use (two groups per 32 KiB)
// Push constants of shaders/nn_io.comp.
struct IoPush {
    int32_t size[2];
    float scale, strength;
};
static_assert(sizeof(IoPush) == 16, "push constant block must match nn_io.comp");

constexpr uint32_t kNone = 0xFFFFFFFFu;
constexpr uint32_t kMaxTensors = 64, kMaxLayers = 64, kMaxChannels = 256;
constexpr long kMaxPackage = 256L << 20;
constexpr uint32_t kRing = 16;            // descriptor sets / timestamp pairs reused round-robin, one slot per record
constexpr uint32_t kCalibWarm = 3;        // first samples of each conv path not counted (pipeline / cache warm-up)
constexpr uint32_t kCalibSamples = 12;    // samples of each path before the faster one is chosen
constexpr uint32_t kCalibGiveUp = 400;    // records without enough samples: choose by the driver's report
constexpr uint32_t kAvgWindow = 32;       // samples of the running average
constexpr uint32_t kTsPerSlot = kMaxLayers + 3;  // start, after pack, after each layer, after apply
constexpr uint32_t kLayerLogFrames = 300; // measured frames of the chosen path per per-layer time line
constexpr uint32_t kCheckAfter = 8;       // records after the path decision before the one-time self-check
constexpr int64_t kActiveNs = 2'000'000'000LL;

int64_t now_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
}

// --- the network (CPU side) ------------------------------------------------------------------------------------------
struct Tensor {
    uint32_t channels = 0, div = 1;
    float scale = 1.0f;
};
struct Layer {
    uint32_t in0 = 0, in1 = kNone, out = 0, k = 3, stride = 1, relu = 0;
    uint32_t grid_div = 1, up0 = 1, cin = 0, cout = 0;  // derived (check_graph)
    std::vector<uint8_t> w;   // int8 [cout][k][k][cin]
    std::vector<float> sb;    // [cout] x (wscale, bias)
};
struct Net {
    std::string name;
    std::vector<Tensor> t;
    std::vector<Layer> l;
    bool benchmark = false;
    float strength = 1.0f;
    size_t weight_bytes = 0;
};

bool pow2_div(uint32_t d) { return d == 1 || d == 2 || d == 4 || d == 8 || d == 16; }

// Checks tensors and layers (everything but the data) and derives the per-layer values. "" = fine.
std::string check_graph(Net& n) {
    char b[256];
    if (n.t.size() < 2 || n.t.size() > kMaxTensors) return "tensor count " + std::to_string(n.t.size()) + " (2..64)";
    if (n.l.empty() || n.l.size() > kMaxLayers) return "layer count " + std::to_string(n.l.size()) + " (1..64)";
    for (size_t i = 0; i < n.t.size(); ++i) {
        const Tensor& t = n.t[i];
        if (t.channels == 0 || t.channels % 4 != 0 || t.channels > kMaxChannels || !pow2_div(t.div) ||
            !std::isfinite(t.scale) || t.scale <= 0.0f) {
            std::snprintf(b, sizeof(b), "tensor %zu: channels %u (multiple of 4, <= 256), div %u (1/2/4/8/16), scale %g "
                          "(finite, > 0)", i, t.channels, t.div, static_cast<double>(t.scale));
            return b;
        }
    }
    if (n.t[0].channels != 4 || n.t[0].div != 1) return "tensor 0 (the input) must have 4 channels at div 1";
    std::vector<int> producer(n.t.size(), -1);
    for (size_t i = 0; i < n.l.size(); ++i) {
        Layer& L = n.l[i];
        const auto ready = [&](uint32_t t) { return t == 0 || (t < n.t.size() && producer[t] >= 0); };
        if (L.in0 >= n.t.size() || (L.in1 != kNone && L.in1 >= n.t.size()) || L.out >= n.t.size() || L.out == 0) {
            std::snprintf(b, sizeof(b), "layer %zu: tensor index out of range (in0 %u, in1 %u, out %u)", i, L.in0, L.in1, L.out);
            return b;
        }
        if (!ready(L.in0) || (L.in1 != kNone && !ready(L.in1))) {
            std::snprintf(b, sizeof(b), "layer %zu reads a tensor no earlier layer wrote (in0 %u, in1 %u)", i, L.in0, L.in1);
            return b;
        }
        if (producer[L.out] >= 0 || L.out == L.in0 || L.out == L.in1) {
            std::snprintf(b, sizeof(b), "layer %zu: tensor %u is written twice or read and written by one layer", i, L.out);
            return b;
        }
        if ((L.k != 1 && L.k != 3) || (L.stride != 1 && L.stride != 2) || L.relu > 1) {
            std::snprintf(b, sizeof(b), "layer %zu: k %u (1/3), stride %u (1/2), relu %u (0/1)", i, L.k, L.stride, L.relu);
            return b;
        }
        const uint32_t dout = n.t[L.out].div;
        if (dout % L.stride != 0) {
            std::snprintf(b, sizeof(b), "layer %zu: output div %u is not a multiple of stride %u", i, dout, L.stride);
            return b;
        }
        L.grid_div = dout / L.stride;
        const uint32_t d0 = n.t[L.in0].div;
        if (d0 == L.grid_div) {
            L.up0 = 1;
        } else if (d0 == 2 * L.grid_div) {
            L.up0 = 2;
        } else {
            std::snprintf(b, sizeof(b), "layer %zu: in0 div %u fits neither the grid's div %u nor twice it", i, d0, L.grid_div);
            return b;
        }
        if (L.in1 != kNone && n.t[L.in1].div != L.grid_div) {
            std::snprintf(b, sizeof(b), "layer %zu: in1 div %u != the grid's div %u", i, n.t[L.in1].div, L.grid_div);
            return b;
        }
        L.cin = n.t[L.in0].channels + (L.in1 != kNone ? n.t[L.in1].channels : 0);
        L.cout = n.t[L.out].channels;
        producer[L.out] = static_cast<int>(i);
    }
    for (size_t t = 1; t < n.t.size(); ++t) {
        if (producer[t] < 0) return "tensor " + std::to_string(t) + " is written by no layer";
    }
    const Tensor& last = n.t[n.l.back().out];
    if (last.channels != 4 || last.div != 1) return "the last layer's output must have 4 channels at div 1";
    return {};
}

template <class T>
bool take(const uint8_t*& p, const uint8_t* e, T& v) {
    if (static_cast<size_t>(e - p) < sizeof(T)) return false;
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return true;
}

// Parses and checks a package. "" = fine.
std::string parse(const std::vector<uint8_t>& d, Net& n) {
    const uint8_t* p = d.data();
    const uint8_t* const e = p + d.size();
    char magic[8];
    uint32_t version = 0, tensors = 0, layers = 0;
    char name[64];
    if (!take(p, e, magic) || !take(p, e, version) || !take(p, e, tensors) || !take(p, e, layers) || !take(p, e, name)) {
        return "file too small for the header (" + std::to_string(d.size()) + " bytes)";
    }
    if (std::memcmp(magic, "MLRNN01\0", 8) != 0) return "no MLRNN01 signature: not a Machlator FSR 4 package";
    if (version != 1) return "package version " + std::to_string(version) + " (this build reads 1)";
    if (tensors < 2 || tensors > kMaxTensors || layers < 1 || layers > kMaxLayers) {
        return "tensor_count " + std::to_string(tensors) + " / layer_count " + std::to_string(layers) +
               " out of range (2..64 / 1..64)";
    }
    name[63] = '\0';
    n.name = name;
    n.t.resize(tensors);
    for (Tensor& t : n.t) {
        if (!take(p, e, t.channels) || !take(p, e, t.div) || !take(p, e, t.scale)) return "file ends in the tensor table";
    }
    n.l.resize(layers);
    for (Layer& L : n.l) {
        uint32_t reserved = 0;
        if (!take(p, e, L.in0) || !take(p, e, L.in1) || !take(p, e, L.out) || !take(p, e, L.k) || !take(p, e, L.stride) ||
            !take(p, e, L.relu) || !take(p, e, reserved)) {
            return "file ends in the layer table";
        }
    }
    if (std::string why = check_graph(n); !why.empty()) return why;
    size_t need = static_cast<size_t>(p - d.data());
    for (const Layer& L : n.l) need += static_cast<size_t>(L.cout) * L.k * L.k * L.cin + 8u * L.cout;
    if (need != d.size()) {
        return "size " + std::to_string(d.size()) + " bytes, the tables describe " + std::to_string(need);
    }
    for (size_t i = 0; i < n.l.size(); ++i) {
        Layer& L = n.l[i];
        const size_t wb = static_cast<size_t>(L.cout) * L.k * L.k * L.cin;
        L.w.assign(p, p + wb);
        p += wb;
        std::vector<float> ws(L.cout), bias(L.cout);
        std::memcpy(ws.data(), p, 4u * L.cout);
        p += 4u * L.cout;
        std::memcpy(bias.data(), p, 4u * L.cout);
        p += 4u * L.cout;
        L.sb.resize(2u * L.cout);
        for (uint32_t c = 0; c < L.cout; ++c) {
            if (!std::isfinite(ws[c]) || !std::isfinite(bias[c])) {
                return "layer " + std::to_string(i) + ": weight scale / bias of channel " + std::to_string(c) + " not finite";
            }
            L.sb[2 * c] = ws[c];
            L.sb[2 * c + 1] = bias[c];
        }
        n.weight_bytes += wb;
    }
    n.strength = 1.0f;
    return {};
}

// The benchmark network: random weights, strength 0. 4 -> 16 s2; 16 -> 32 s2; 32 -> 32; 32 -> 32; up + concat T1 -> 16;
// up + concat T0 -> 8; 1x1 8 -> 4.
std::shared_ptr<Net> make_benchmark() {
    auto n = std::make_shared<Net>();
    n->name = "benchmark (random weights)";
    n->benchmark = true;
    n->strength = 0.0f;
    constexpr float kAct = 1.0f / 32.0f;
    n->t = {{4, 1, 1.0f / 127.0f}, {16, 2, kAct}, {32, 4, kAct}, {32, 4, kAct}, {32, 4, kAct},
            {16, 2, kAct},         {8, 1, kAct},  {4, 1, kAct}};
    const uint32_t spec[7][6] = {{0, kNone, 1, 3, 2, 1}, {1, kNone, 2, 3, 2, 1}, {2, kNone, 3, 3, 1, 1},
                                 {3, kNone, 4, 3, 1, 1}, {4, 1, 5, 3, 1, 1},     {5, 0, 6, 3, 1, 1},
                                 {6, kNone, 7, 1, 1, 0}};
    for (const auto& s : spec) {
        Layer L;
        L.in0 = s[0];
        L.in1 = s[1];
        L.out = s[2];
        L.k = s[3];
        L.stride = s[4];
        L.relu = s[5];
        n->l.push_back(std::move(L));
    }
    if (std::string why = check_graph(*n); !why.empty()) {
        MLR_LOGE(kTag, "FSR 4: the benchmark network is malformed (%s)", why.c_str());
        return nullptr;
    }
    uint32_t x = 0x2545F491u;
    const auto rnd = [&x]() {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        return x;
    };
    for (Layer& L : n->l) {
        const size_t fan = static_cast<size_t>(L.k) * L.k * L.cin;
        L.w.resize(fan * L.cout);
        for (uint8_t& v : L.w) v = static_cast<uint8_t>(static_cast<int8_t>(static_cast<int>(rnd() % 255u) - 127));
        L.sb.resize(2u * L.cout);
        for (uint32_t c = 0; c < L.cout; ++c) {
            L.sb[2 * c] = 1.0f / (73.0f * std::sqrt(static_cast<float>(fan)));  // keeps the activations near 1
            L.sb[2 * c + 1] = 0.0f;
        }
        n->weight_bytes += L.w.size();
    }
    return n;
}

// The specialization of nn_conv.comp for layer L. Output words per invocation (ob): the largest divisor of cout / 4 up
// to 8 (4 with a second input: two sums per channel), so 32 (16 + 16) int32 sums stay in registers. The chunk's
// weights go to shared memory when they fit the budget (ob made smaller until they do; if not even ob = 1 fits, the
// weights are read from the buffer and ob stays the largest); a 3x3 conv's input tile joins them when it fits beside.
// Mirrored by tests/test_nn/run_nn_conv_test.py conv_spec: change both.
ConvSpec conv_spec(const Net& n, const Layer& L, uint32_t budget) {
    ConvSpec s{};
    s.k = static_cast<int32_t>(L.k);
    s.stride = static_cast<int32_t>(L.stride);
    s.up0 = static_cast<int32_t>(L.up0);
    s.cin0_4 = static_cast<int32_t>(n.t[L.in0].channels / 4);
    s.cin1_4 = L.in1 != kNone ? static_cast<int32_t>(n.t[L.in1].channels / 4) : 0;
    s.cout_4 = static_cast<int32_t>(L.cout / 4);
    s.relu = static_cast<int32_t>(L.relu);
    const int64_t cin_4 = s.cin0_4 + s.cin1_4, kk = static_cast<int64_t>(s.k) * s.k;
    const int64_t bud = budget;
    const int32_t max_ob = s.cin1_4 > 0 ? 4 : 8;
    int32_t ob = 1;
    for (int32_t d = 1; d <= max_ob; ++d) {
        if (s.cout_4 % d == 0) ob = d;
    }
    const auto wbytes = [&](int32_t o) { return 16 * o * kk * cin_4; };
    int32_t ob_sh = ob;
    while (ob_sh > 1 && wbytes(ob_sh) > bud) {
        do {
            --ob_sh;
        } while (s.cout_4 % ob_sh != 0);
    }
    s.wsh = wbytes(ob_sh) <= bud ? 1 : 0;
    s.ob = s.wsh ? ob_sh : ob;
    const int64_t tw = 7 * s.stride + s.k;
    const int64_t tbytes = 4 * tw * tw * cin_4;
    s.tile = (s.k == 3 && (s.wsh ? wbytes(s.ob) : 0) + tbytes <= bud) ? 1 : 0;
    s.sw_n = s.wsh ? static_cast<int32_t>(s.ob * kk * cin_4) : 1;
    s.st_n = s.tile ? static_cast<int32_t>(tw * tw * cin_4) : 1;
    return s;
}

// --- GPU side ----------------------------------------------------------------------------------------------------------
struct LayerGpu {  // a layer's conv pipelines (nn_conv.comp specialized for it)
    ConvSpec spec{};
    VkPipeline pipe[3]{};  // [kPathDot], [kPathPlain]
};
enum CheckState : int { kCheckNone = 0, kCheckRecorded = 1, kCheckDone = 2, kCheckOff = 3 };
struct GpuNet {  // a network's weights on the GPU, its pipelines and descriptor sets
    std::shared_ptr<const Net> net;
    std::vector<vk::VkAllocatedBuffer> w, sb;
    std::vector<LayerGpu> lg;
    bool dot_ok = false;  // every layer has a dot pipeline
    VkDescriptorPool pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> sets;  // [slot][layers + 2]: the layers, pack, apply
    // One-time self-check (nn_conv.comp against nn_conv_ref.comp on the GPU, every layer, both paths).
    int check = kCheckNone;
    uint64_t check_rec = 0;
    int64_t check_ns = 0;
    int check_path = kPathNone;  // the path of the record that ran it
    bool path_bad[3]{};          // a path that disagreed with the reference
    vk::VkAllocatedBuffer scratch_ref{}, scratch_other{}, counters{};
    VkDescriptorPool check_pool = VK_NULL_HANDLE;
    std::vector<VkDescriptorSet> check_sets;  // [layer][4]: ref, other path, check chosen, check other
};
struct Plan {  // tensors for one image size and network
    uint32_t w = 0, h = 0;
    uint64_t gen = ~0ULL;  // g_gnet_gen of the network they were made for
    std::vector<vk::VkAllocatedBuffer> t;
    std::vector<uint32_t> tw, th;
};
struct Retired {
    std::vector<vk::VkAllocatedBuffer> bufs;
    VkDescriptorPool pool = VK_NULL_HANDLE, pool2 = VK_NULL_HANDLE;
    std::vector<VkPipeline> pipes;
    uint64_t rec = 0;
    int64_t ns = 0;
};
struct TsSlot {
    bool pending = false;
    int path = kPathNone;
    uint32_t layers = 0;  // timestamps of the slot: layers + 3
};

std::mutex g_mtx;
// Configuration (set_config).
std::shared_ptr<const Net> g_net;
uint64_t g_net_gen = 0;
std::string g_cfg_key;      // path | benchmark | size | mtime of the last set_config: a repeat is not re-read
std::string g_cfg_reason;   // why there is no network ("" = there is one)
// Device objects.
vk::VkContext* g_ctx = nullptr;
VkDevice g_dev = VK_NULL_HANDLE;
bool g_ready = false, g_failed = false;
std::string g_gpu_reason;
VkDescriptorSetLayout g_conv_dsl = VK_NULL_HANDLE, g_io_dsl = VK_NULL_HANDLE;
VkPipelineLayout g_conv_layout = VK_NULL_HANDLE, g_io_layout = VK_NULL_HANDLE;
VkShaderModule g_conv_mod[3]{};  // nn_conv.comp: [kPathDot], [kPathPlain]; specialized per layer (ensure_gnet)
VkPipeline g_ref = VK_NULL_HANDLE, g_check = VK_NULL_HANDLE;  // self-check: nn_conv_ref.comp, nn_check.comp
VkPipeline g_pack = VK_NULL_HANDLE, g_apply = VK_NULL_HANDLE;
uint32_t g_shared_budget = kSharedBudget;
bool g_dot_accel = false;
VkQueryPool g_ts = VK_NULL_HANDLE;
double g_ts_period = 0.0;
uint64_t g_ts_mask = 0;
TsSlot g_ts_slots[kRing];
// What runs.
std::unique_ptr<GpuNet> g_gnet;
uint64_t g_gnet_gen = ~0ULL;
Plan g_plan;
std::vector<Retired> g_retired;
uint64_t g_rec = 0;
// Conv path: calibration, then the chosen one.
int g_chosen = kPathNone;
uint32_t g_calib_n[3]{}, g_calib_seen[3]{};
double g_calib_sum[3]{};
uint32_t g_calib_records = 0;
uint32_t g_avg_us[kAvgWindow]{};
uint32_t g_avg_n = 0, g_avg_pos = 0;
uint64_t g_samples = 0;
// Per-stage GPU time sums: [path][0 = pack, 1 + i = layer i, layers + 1 = apply], over g_stage_n[path] frames.
double g_stage_us[3][kMaxLayers + 2]{};
uint32_t g_stage_n[3]{};
// Status.
int64_t g_last_run_ns = 0, g_last_fallback_ns = 0;
std::string g_reason, g_logged_reason;
uint32_t g_reason_logs = 0;

const char* kPathNames[3] = {"none", "dot", "plain"};

bool fail(const std::string& why) {
    g_reason = why;
    g_last_fallback_ns = now_ns();
    if (why != g_logged_reason && g_reason_logs < 32) {
        ++g_reason_logs;
        g_logged_reason = why;
        MLR_LOGW(kTag, "FSR 4 not applied, FSR 3.1 output kept: %s", why.c_str());
    }
    return false;
}

void retire(std::vector<vk::VkAllocatedBuffer>&& bufs, VkDescriptorPool pool, VkDescriptorPool pool2 = VK_NULL_HANDLE,
            std::vector<VkPipeline>&& pipes = {}) {
    Retired r;
    r.bufs = std::move(bufs);
    r.pool = pool;
    r.pool2 = pool2;
    r.pipes = std::move(pipes);
    r.rec = g_rec;
    r.ns = now_ns();
    g_retired.push_back(std::move(r));
}

// Everything of a GpuNet goes to the retired list.
void retire_gnet(GpuNet& gn) {
    std::vector<vk::VkAllocatedBuffer> bufs = std::move(gn.w);
    for (auto& b : gn.sb) bufs.push_back(b);
    for (vk::VkAllocatedBuffer* b : {&gn.scratch_ref, &gn.scratch_other, &gn.counters}) {
        if (b->buffer != VK_NULL_HANDLE) bufs.push_back(*b);
    }
    std::vector<VkPipeline> pipes;
    for (const LayerGpu& l : gn.lg) {
        for (VkPipeline p : l.pipe) {
            if (p != VK_NULL_HANDLE) pipes.push_back(p);
        }
    }
    retire(std::move(bufs), gn.pool, gn.check_pool, std::move(pipes));
    gn.sb.clear();
    gn.lg.clear();
    gn.pool = gn.check_pool = VK_NULL_HANDLE;
}

// Objects a command buffer may still use go away 2 * kRing records and at least 1 s after they were replaced.
void sweep(bool all) {
    const int64_t now = now_ns();
    for (size_t i = 0; i < g_retired.size();) {
        Retired& r = g_retired[i];
        if (all || (r.rec + 2 * kRing <= g_rec && now - r.ns > 1'000'000'000LL)) {
            for (vk::VkAllocatedBuffer& b : r.bufs) {
                if (b.buffer != VK_NULL_HANDLE) g_ctx->destroy_buffer(b);
            }
            if (r.pool != VK_NULL_HANDLE) vkDestroyDescriptorPool(g_dev, r.pool, nullptr);
            if (r.pool2 != VK_NULL_HANDLE) vkDestroyDescriptorPool(g_dev, r.pool2, nullptr);
            for (VkPipeline p : r.pipes) vkDestroyPipeline(g_dev, p, nullptr);
            g_retired[i] = std::move(g_retired.back());
            g_retired.pop_back();
        } else {
            ++i;
        }
    }
}

VkShaderModule make_module(const uint32_t* code, size_t bytes) {
    VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    ci.codeSize = bytes;
    ci.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    return vkCreateShaderModule(g_dev, &ci, nullptr, &m) == VK_SUCCESS ? m : VK_NULL_HANDLE;
}

VkPipeline make_pipe_mod(VkShaderModule m, VkPipelineLayout layout, const ConvSpec* spec) {
    VkSpecializationMapEntry me[kSpecCount];
    for (uint32_t i = 0; i < kSpecCount; ++i) me[i] = {i, 4 * i, 4};
    const VkSpecializationInfo si{kSpecCount, me, sizeof(ConvSpec), spec};
    VkComputePipelineCreateInfo ci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, m, "main",
                spec ? &si : nullptr};
    ci.layout = layout;
    VkPipeline p = VK_NULL_HANDLE;
    if (vkCreateComputePipelines(g_dev, g_ctx->pipeline_cache(), 1, &ci, nullptr, &p) != VK_SUCCESS) p = VK_NULL_HANDLE;
    return p;
}

VkPipeline make_pipe(const uint32_t* code, size_t bytes, VkPipelineLayout layout) {
    VkShaderModule m = make_module(code, bytes);
    if (m == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    VkPipeline p = make_pipe_mod(m, layout, nullptr);
    vkDestroyShaderModule(g_dev, m, nullptr);
    return p;
}

uint64_t layer_macs(const Net& n, const Layer& L, uint32_t w, uint32_t h) {
    const uint64_t d = n.t[L.out].div;
    return ((w + d - 1) / d) * ((h + d - 1) / d) * static_cast<uint64_t>(L.cout) * L.k * L.k * L.cin;
}

// Set layouts, pipelines and the timestamp pool, once per device.
bool ensure_gpu(vk::VkContext& ctx) {
    if (g_dev != ctx.device()) {  // a new device: the old one's objects died with it
        g_ctx = &ctx;
        g_dev = ctx.device();
        g_ready = g_failed = false;
        g_conv_dsl = g_io_dsl = VK_NULL_HANDLE;
        g_conv_layout = g_io_layout = VK_NULL_HANDLE;
        g_conv_mod[0] = g_conv_mod[1] = g_conv_mod[2] = VK_NULL_HANDLE;
        g_ref = g_check = VK_NULL_HANDLE;
        g_pack = g_apply = VK_NULL_HANDLE;
        g_ts = VK_NULL_HANDLE;
        g_gnet.reset();
        g_gnet_gen = ~0ULL;
        g_plan = Plan{};
        g_retired.clear();
        g_chosen = kPathNone;
    }
    if (g_ready) return true;
    if (g_failed) return false;
    g_failed = true;

    VkDescriptorSetLayoutBinding cb[5]{};
    for (uint32_t i = 0; i < 5; ++i) cb[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dl.bindingCount = 5;
    dl.pBindings = cb;
    bool ok = vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &g_conv_dsl) == VK_SUCCESS;
    const VkDescriptorSetLayoutBinding ib[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    dl.bindingCount = 2;
    dl.pBindings = ib;
    ok = ok && vkCreateDescriptorSetLayout(g_dev, &dl, nullptr, &g_io_dsl) == VK_SUCCESS;
    const VkPushConstantRange cr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ConvPush)};
    const VkPushConstantRange ir{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(IoPush)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 1;
    pl.pSetLayouts = &g_conv_dsl;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &cr;
    ok = ok && vkCreatePipelineLayout(g_dev, &pl, nullptr, &g_conv_layout) == VK_SUCCESS;
    pl.pSetLayouts = &g_io_dsl;
    pl.pPushConstantRanges = &ir;
    ok = ok && vkCreatePipelineLayout(g_dev, &pl, nullptr, &g_io_layout) == VK_SUCCESS;
    if (!ok) {
        g_gpu_reason = "Vulkan set / pipeline layouts could not be created";
        MLR_LOGE(kTag, "FSR 4: %s", g_gpu_reason.c_str());
        return false;
    }
    // nn_conv.comp: one module per path, specialized per layer in ensure_gnet; a probe pipeline with the shader's
    // default constants shows here whether the driver takes the module at all.
    const auto probe = [](VkShaderModule m) {
        VkPipeline p = make_pipe_mod(m, g_conv_layout, nullptr);
        if (p != VK_NULL_HANDLE) vkDestroyPipeline(g_dev, p, nullptr);
        return p != VK_NULL_HANDLE;
    };
    g_conv_mod[kPathPlain] = make_module(kConvPlainSpv, sizeof(kConvPlainSpv));
    if (g_conv_mod[kPathPlain] != VK_NULL_HANDLE && !probe(g_conv_mod[kPathPlain])) {
        vkDestroyShaderModule(g_dev, g_conv_mod[kPathPlain], nullptr);
        g_conv_mod[kPathPlain] = VK_NULL_HANDLE;
    }
    g_pack = make_pipe(kPackSpv, sizeof(kPackSpv), g_io_layout);
    g_apply = make_pipe(kApplySpv, sizeof(kApplySpv), g_io_layout);
    if (g_conv_mod[kPathPlain] == VK_NULL_HANDLE || g_pack == VK_NULL_HANDLE || g_apply == VK_NULL_HANDLE) {
        g_gpu_reason = "compute pipelines (conv plain / pack / apply) could not be created";
        MLR_LOGE(kTag, "FSR 4: %s", g_gpu_reason.c_str());
        return false;
    }
    g_dot_accel = ctx.int_dot_accelerated();
    if (ctx.supports_int_dot()) {
        g_conv_mod[kPathDot] = make_module(kConvDotSpv, sizeof(kConvDotSpv));
        if (g_conv_mod[kPathDot] != VK_NULL_HANDLE && !probe(g_conv_mod[kPathDot])) {
            vkDestroyShaderModule(g_dev, g_conv_mod[kPathDot], nullptr);
            g_conv_mod[kPathDot] = VK_NULL_HANDLE;
        }
        if (g_conv_mod[kPathDot] == VK_NULL_HANDLE) {
            MLR_LOGW(kTag, "FSR 4: the OpSDot conv pipeline could not be created although shaderIntegerDotProduct is on; "
                     "the plain path runs");
        }
    } else {
        MLR_LOGI(kTag, "FSR 4: shaderIntegerDotProduct unsupported by this driver: the plain conv path runs");
    }
    g_ref = make_pipe(kConvRefSpv, sizeof(kConvRefSpv), g_conv_layout);
    g_check = make_pipe(kCheckSpv, sizeof(kCheckSpv), g_conv_layout);
    if (g_ref == VK_NULL_HANDLE || g_check == VK_NULL_HANDLE) {
        MLR_LOGW(kTag, "FSR 4: the self-check pipelines (reference conv %s, compare %s) could not be created: the conv "
                 "is not checked against the reference on this GPU", g_ref != VK_NULL_HANDLE ? "ok" : "failed",
                 g_check != VK_NULL_HANDLE ? "ok" : "failed");
    }

    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(ctx.physical_device(), &props);
    g_shared_budget = std::min<uint32_t>(kSharedBudget, props.limits.maxComputeSharedMemorySize);
    uint32_t nq = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical_device(), &nq, nullptr);
    std::vector<VkQueueFamilyProperties> qf(nq);
    vkGetPhysicalDeviceQueueFamilyProperties(ctx.physical_device(), &nq, qf.data());
    const uint32_t fam = ctx.graphics_queue_family();
    const uint32_t bits = fam < nq ? qf[fam].timestampValidBits : 0;
    if (bits != 0 && props.limits.timestampPeriod > 0.0f) {
        VkQueryPoolCreateInfo qci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
        qci.queryCount = kTsPerSlot * kRing;
        if (vkCreateQueryPool(g_dev, &qci, nullptr, &g_ts) != VK_SUCCESS) g_ts = VK_NULL_HANDLE;
        g_ts_period = props.limits.timestampPeriod;
        g_ts_mask = bits >= 64 ? ~0ULL : ((1ULL << bits) - 1);
    }
    for (TsSlot& s : g_ts_slots) s = TsSlot{};
    if (g_ts == VK_NULL_HANDLE) {
        MLR_LOGW(kTag, "FSR 4: no GPU timestamps on the graphics queue (valid bits %u): the network's time is not "
                 "measured, the conv path is chosen by the driver's report", bits);
    }
    MLR_LOGI(kTag, "FSR 4: pipelines ready: conv dot %s (4x8-bit packed signed dot product accelerated: %s), conv "
             "plain, pack, apply, self-check %s; %zu + %zu + %zu + %zu bytes of SPIR-V; timestamps %s (per layer); "
             "conv kernel v2: specialized per layer, shared memory up to %u of %u bytes per workgroup",
             g_conv_mod[kPathDot] != VK_NULL_HANDLE ? "yes" : "no", g_dot_accel ? "yes" : "no",
             g_ref != VK_NULL_HANDLE && g_check != VK_NULL_HANDLE ? "yes" : "no", sizeof(kConvDotSpv),
             sizeof(kConvPlainSpv), sizeof(kPackSpv), sizeof(kApplySpv), g_ts != VK_NULL_HANDLE ? "on" : "off",
             g_shared_budget, props.limits.maxComputeSharedMemorySize);
    g_failed = false;
    g_ready = true;
    return true;
}

// Uploads the current network's weights and makes its descriptor sets (the old ones are retired).
bool ensure_gnet() {
    if (g_gnet && g_gnet_gen == g_net_gen) return true;
    if (!g_gnet && g_gnet_gen == g_net_gen) return false;  // this network failed already: not again every frame
    if (g_gnet) {
        retire_gnet(*g_gnet);
        g_gnet.reset();
    }
    g_gnet_gen = g_net_gen;
    auto gn = std::make_unique<GpuNet>();
    gn->net = g_net;
    const Net& n = *g_net;
    bool ok = true;
    // The layers' pipelines: nn_conv.comp specialized for each (conv_spec), per path.
    gn->dot_ok = g_conv_mod[kPathDot] != VK_NULL_HANDLE;
    for (const Layer& L : n.l) {
        LayerGpu lg;
        lg.spec = conv_spec(n, L, g_shared_budget);
        for (int path : {kPathDot, kPathPlain}) {
            if (g_conv_mod[path] == VK_NULL_HANDLE) continue;
            lg.pipe[path] = make_pipe_mod(g_conv_mod[path], g_conv_layout, &lg.spec);
        }
        if (lg.pipe[kPathDot] == VK_NULL_HANDLE) gn->dot_ok = false;
        if (lg.pipe[kPathPlain] == VK_NULL_HANDLE) ok = false;
        gn->lg.push_back(lg);
    }
    if (!ok) MLR_LOGE(kTag, "FSR 4: a layer's conv pipeline (plain) could not be created");
    if (g_conv_mod[kPathDot] != VK_NULL_HANDLE && !gn->dot_ok) {
        MLR_LOGW(kTag, "FSR 4: a layer's OpSDot conv pipeline could not be created: the plain path runs");
    }
    for (const Layer& L : n.l) {
        if (!ok) break;
        vk::VkAllocatedBuffer w{}, sb{};
        const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        ok = g_ctx->create_buffer(L.w.size(), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, w) && w.mapped;
        if (ok) std::memcpy(w.mapped, L.w.data(), L.w.size());
        if (w.buffer != VK_NULL_HANDLE) gn->w.push_back(w);
        ok = ok && g_ctx->create_buffer(L.sb.size() * sizeof(float), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, sb) &&
             sb.mapped;
        if (ok) std::memcpy(sb.mapped, L.sb.data(), L.sb.size() * sizeof(float));
        if (sb.buffer != VK_NULL_HANDLE) gn->sb.push_back(sb);
        if (!ok) break;
    }
    const uint32_t per_slot = static_cast<uint32_t>(n.l.size()) + 2;
    if (ok) {
        const VkDescriptorPoolSize ps[2] = {
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, kRing * (5 * static_cast<uint32_t>(n.l.size()) + 2)},
            {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kRing * 2}};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = kRing * per_slot;
        dp.poolSizeCount = 2;
        dp.pPoolSizes = ps;
        ok = vkCreateDescriptorPool(g_dev, &dp, nullptr, &gn->pool) == VK_SUCCESS;
    }
    if (ok) {
        std::vector<VkDescriptorSetLayout> layouts;
        for (uint32_t s = 0; s < kRing; ++s) {
            for (size_t i = 0; i < n.l.size(); ++i) layouts.push_back(g_conv_dsl);
            layouts.push_back(g_io_dsl);
            layouts.push_back(g_io_dsl);
        }
        gn->sets.resize(layouts.size());
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = gn->pool;
        ai.descriptorSetCount = static_cast<uint32_t>(layouts.size());
        ai.pSetLayouts = layouts.data();
        ok = vkAllocateDescriptorSets(g_dev, &ai, gn->sets.data()) == VK_SUCCESS;
    }
    if (!ok) {
        retire_gnet(*gn);
        return false;
    }
    MLR_LOGI(kTag, "FSR 4: network '%s' on the GPU: %zu layers, %zu tensors, %zu KiB of weights%s", n.name.c_str(),
             n.l.size(), n.t.size(), n.weight_bytes / 1024, n.benchmark ? " (benchmark: strength 0)" : "");
    for (size_t i = 0; i < n.l.size(); ++i) {
        const Layer& L = n.l[i];
        const ConvSpec& s = gn->lg[i].spec;
        MLR_LOGI(kTag, "FSR 4: layer %zu: %u%s -> %u, k%u s%u%s%s; conv kernel: %d output channels per invocation "
                 "(%d workgroup chunks), weights %s, input tile %s, %d bytes of shared memory",
                 i, n.t[L.in0].channels, L.in1 != kNone ? (" + " + std::to_string(n.t[L.in1].channels)).c_str() : "",
                 L.cout, L.k, L.stride, L.up0 == 2 ? " up2" : "", L.relu ? " relu" : "", 4 * s.ob, s.cout_4 / s.ob,
                 s.wsh ? "in shared memory" : "read from the buffer", s.tile ? "in shared memory" : "read from the buffer",
                 (s.wsh ? 16 * s.sw_n : 0) + (s.tile ? 4 * s.st_n : 0));
    }
    g_gnet = std::move(gn);
    return true;
}

void reset_stages();

// Tensors for a w x h image (the old ones are retired).
bool ensure_plan(uint32_t w, uint32_t h) {
    const Net& n = *g_gnet->net;
    if (g_plan.w == w && g_plan.h == h && g_plan.gen == g_gnet_gen && !g_plan.t.empty()) return true;
    reset_stages();  // per-stage times are per image size
    if (!g_plan.t.empty()) retire(std::move(g_plan.t), VK_NULL_HANDLE);
    g_plan = Plan{};
    Plan p;
    p.w = w;
    p.h = h;
    p.gen = g_gnet_gen;
    uint64_t total = 0;
    for (const Tensor& t : n.t) {
        const uint32_t tw = (w + t.div - 1) / t.div, th = (h + t.div - 1) / t.div;
        vk::VkAllocatedBuffer b{};
        const VkDeviceSize bytes = static_cast<VkDeviceSize>(tw) * th * t.channels;  // int8 per channel
        if (!g_ctx->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, b)) {
            MLR_LOGE(kTag, "FSR 4: tensor buffer of %llu bytes (%ux%u x %u channels) could not be created",
                     static_cast<unsigned long long>(bytes), tw, th, t.channels);
            retire(std::move(p.t), VK_NULL_HANDLE);
            return false;
        }
        total += bytes;
        p.t.push_back(b);
        p.tw.push_back(tw);
        p.th.push_back(th);
    }
    uint64_t macs = 0;
    for (const Layer& L : n.l) macs += layer_macs(n, L, w, h);
    MLR_LOGI(kTag, "FSR 4: tensors for %ux%u: %zu buffers, %llu KiB; the network: %.2f GMAC per frame", w, h,
             p.t.size(), static_cast<unsigned long long>(total / 1024), static_cast<double>(macs) / 1e9);
    g_plan = std::move(p);
    return true;
}

// One line of per-stage GPU times of `path` (averages over g_stage_n[path] frames) for the current plan; "MLR_FSR4
// layers ..." in the log. Each layer: shape, time, its share of the multiply-adds and the rate it reached.
void log_stages(int path, const char* what) {
    if (!g_gnet || g_stage_n[path] == 0) return;
    const Net& n = *g_gnet->net;
    const double frames = g_stage_n[path];
    std::string s;
    char b[192];
    double total = 0.0;
    for (size_t i = 0; i < n.l.size() + 2; ++i) total += g_stage_us[path][i] / frames;
    std::snprintf(b, sizeof(b), "pack %.0f", g_stage_us[path][0] / frames);
    s += b;
    for (size_t i = 0; i < n.l.size(); ++i) {
        const Layer& L = n.l[i];
        const double us = g_stage_us[path][1 + i] / frames;
        const double gmac = static_cast<double>(layer_macs(n, L, g_plan.w, g_plan.h)) / 1e9;
        std::snprintf(b, sizeof(b), " | L%zu %u->%u k%u s%u @%ux%u: %.0f us, %.3f GMAC, %.0f GMAC/s", i, L.cin, L.cout,
                      L.k, L.stride, g_plan.tw[L.out], g_plan.th[L.out], us, gmac, us > 0.0 ? gmac / (us * 1e-6) : 0.0);
        s += b;
    }
    std::snprintf(b, sizeof(b), " | apply %.0f", g_stage_us[path][n.l.size() + 1] / frames);
    s += b;
    MLR_LOGI(kTag, "FSR 4 layers (%s, path %s, average of %u frames, us): total %.0f = %s", what, kPathNames[path],
             g_stage_n[path], total, s.c_str());
}

void reset_stages() {
    for (int p = 0; p < 3; ++p) {
        g_stage_n[p] = 0;
        for (double& v : g_stage_us[p]) v = 0.0;
    }
}

// Reads every finished slot's timestamps: calibration samples, then the running average of the chosen path; the
// per-stage times go to log_stages.
void collect_timestamps() {
    if (g_ts == VK_NULL_HANDLE) return;
    for (uint32_t s = 0; s < kRing; ++s) {
        TsSlot& slot = g_ts_slots[s];
        if (!slot.pending) continue;
        const uint32_t nts = slot.layers + 3;
        uint64_t r[2 * kTsPerSlot]{};
        const VkResult res = vkGetQueryPoolResults(g_dev, g_ts, kTsPerSlot * s, nts, sizeof(r), r, 2 * sizeof(uint64_t),
                                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (res != VK_SUCCESS && res != VK_NOT_READY) continue;
        bool all = true;
        for (uint32_t i = 0; i < nts; ++i) all = all && r[2 * i + 1] != 0;
        if (!all) continue;
        slot.pending = false;
        const auto span_us = [&](uint32_t a, uint32_t b) {
            return static_cast<double>((r[2 * b] - r[2 * a]) & g_ts_mask) * g_ts_period / 1000.0;
        };
        const double us = span_us(0, nts - 1);
        if (us <= 0.0 || us > 1e6) continue;  // a wrapped or bogus pair
        const int path = slot.path;
        const bool stages = g_gnet && slot.layers == g_gnet->net->l.size();
        if (g_chosen == kPathNone) {
            if (++g_calib_seen[path] > kCalibWarm) {
                g_calib_sum[path] += us;
                ++g_calib_n[path];
                if (stages) {
                    for (uint32_t i = 0; i + 1 < nts; ++i) g_stage_us[path][i] += span_us(i, i + 1);
                    ++g_stage_n[path];
                }
            }
            continue;
        }
        if (path != g_chosen) continue;
        if (stages) {
            for (uint32_t i = 0; i + 1 < nts; ++i) g_stage_us[path][i] += span_us(i, i + 1);
            if (++g_stage_n[path] >= kLayerLogFrames) {
                log_stages(path, "running");
                reset_stages();
            }
        }
        g_avg_us[g_avg_pos] = static_cast<uint32_t>(us + 0.5);
        g_avg_pos = (g_avg_pos + 1) % kAvgWindow;
        if (g_avg_n < kAvgWindow) ++g_avg_n;
        ++g_samples;
    }
}

uint32_t average_us() {
    if (g_avg_n == 0) return 0;
    uint64_t sum = 0;
    for (uint32_t i = 0; i < g_avg_n; ++i) sum += g_avg_us[i];
    return static_cast<uint32_t>(sum / g_avg_n);
}

// The conv path of this record: the chosen one, or (while calibrating) dot and plain in turn.
int pick_path() {
    if (g_chosen != kPathNone) return g_chosen;
    if (!g_gnet->dot_ok || g_gnet->path_bad[kPathDot]) {
        g_chosen = kPathPlain;
        MLR_LOGI(kTag, "FSR 4: conv path plain (%s)", g_gnet->dot_ok ? "the OpSDot path disagreed with the reference"
                                                                      : "no OpSDot pipeline");
        return g_chosen;
    }
    if (g_gnet->path_bad[kPathPlain]) {
        g_chosen = kPathDot;
        MLR_LOGI(kTag, "FSR 4: conv path dot (the plain path disagreed with the reference)");
        return g_chosen;
    }
    if (g_ts == VK_NULL_HANDLE) {
        g_chosen = g_dot_accel ? kPathDot : kPathPlain;
        MLR_LOGI(kTag, "FSR 4: conv path %s (no timestamps; the driver reports 4x8-bit dot products %saccelerated)",
                 kPathNames[g_chosen], g_dot_accel ? "" : "not ");
        return g_chosen;
    }
    if (g_calib_n[kPathDot] >= kCalibSamples && g_calib_n[kPathPlain] >= kCalibSamples) {
        const double dot = g_calib_sum[kPathDot] / g_calib_n[kPathDot];
        const double plain = g_calib_sum[kPathPlain] / g_calib_n[kPathPlain];
        g_chosen = dot <= plain ? kPathDot : kPathPlain;
        MLR_LOGI(kTag, "FSR 4: conv path measured: dot %.0f us, plain %.0f us (average of %u frames each, %u warm-up "
                 "frames left out) -> %s", dot, plain, kCalibSamples, kCalibWarm, kPathNames[g_chosen]);
        log_stages(kPathDot, "calibration");
        log_stages(kPathPlain, "calibration");
        reset_stages();
        return g_chosen;
    }
    if (++g_calib_records > kCalibGiveUp) {
        g_chosen = g_dot_accel ? kPathDot : kPathPlain;
        MLR_LOGW(kTag, "FSR 4: conv path not measured after %u frames (samples dot %u, plain %u): %s by the driver's "
                 "report", kCalibGiveUp, g_calib_n[kPathDot], g_calib_n[kPathPlain], kPathNames[g_chosen]);
        return g_chosen;
    }
    return (g_calib_records & 1u) ? kPathDot : kPathPlain;
}

void reset_calibration() {
    g_chosen = kPathNone;
    for (int p = 0; p < 3; ++p) {
        g_calib_n[p] = g_calib_seen[p] = 0;
        g_calib_sum[p] = 0.0;
    }
    g_calib_records = 0;
    g_avg_n = g_avg_pos = 0;
    for (TsSlot& s : g_ts_slots) s.pending = false;
    reset_stages();
}

void compute_barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0,
                         nullptr, 0, nullptr);
}

// --- self-check: once per network, after the path decision, the record also runs the reference kernel (nn_conv_ref.comp,
// the 0.1.88 conv) and the other path on each layer's input and counts differing output words (nn_check.comp) ----------
constexpr uint32_t kCheckSlots = 2 * kMaxLayers;  // counter slot: layer i of the record's path; kMaxLayers + i: other

// Buffers and descriptor sets of the self-check for the current plan. false = it cannot run (logged).
bool prepare_check(GpuNet& gn) {
    const Net& n = *gn.net;
    VkDeviceSize max_bytes = 4;
    for (const Layer& L : n.l) {
        max_bytes = std::max<VkDeviceSize>(max_bytes, static_cast<VkDeviceSize>(g_plan.tw[L.out]) * g_plan.th[L.out] *
                                                          L.cout);
    }
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    bool ok = g_ctx->create_buffer(max_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                   gn.scratch_ref) &&
              g_ctx->create_buffer(max_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                   gn.scratch_other) &&
              g_ctx->create_buffer(4 * 2 * kCheckSlots, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, host, gn.counters) &&
              gn.counters.mapped;
    const uint32_t nsets = 4 * static_cast<uint32_t>(n.l.size());
    if (ok) {
        const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5 * nsets};
        VkDescriptorPoolCreateInfo dp{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
        dp.maxSets = nsets;
        dp.poolSizeCount = 1;
        dp.pPoolSizes = &ps;
        ok = vkCreateDescriptorPool(g_dev, &dp, nullptr, &gn.check_pool) == VK_SUCCESS;
    }
    if (ok) {
        std::vector<VkDescriptorSetLayout> layouts(nsets, g_conv_dsl);
        gn.check_sets.resize(nsets);
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool = gn.check_pool;
        ai.descriptorSetCount = nsets;
        ai.pSetLayouts = layouts.data();
        ok = vkAllocateDescriptorSets(g_dev, &ai, gn.check_sets.data()) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGW(kTag, "FSR 4: self-check buffers / descriptor sets (%llu bytes of scratch) could not be created: the "
                 "conv is not checked against the reference", static_cast<unsigned long long>(max_bytes));
        return false;
    }
    std::memset(gn.counters.mapped, 0, 4 * 2 * kCheckSlots);
    std::vector<VkDescriptorBufferInfo> bi;
    bi.reserve(5 * nsets);
    std::vector<VkWriteDescriptorSet> wr;
    const auto put = [&](VkDescriptorSet set, std::initializer_list<VkBuffer> bufs) {
        uint32_t binding = 0;
        for (VkBuffer b : bufs) {
            bi.push_back({b, 0, VK_WHOLE_SIZE});
            VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            x.dstSet = set;
            x.dstBinding = binding++;
            x.descriptorCount = 1;
            x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            x.pBufferInfo = &bi.back();
            wr.push_back(x);
        }
    };
    for (size_t i = 0; i < n.l.size(); ++i) {
        const Layer& L = n.l[i];
        const VkBuffer in0 = g_plan.t[L.in0].buffer, in1 = g_plan.t[L.in1 != kNone ? L.in1 : L.in0].buffer;
        const VkBuffer w = gn.w[i].buffer, sb = gn.sb[i].buffer;
        VkDescriptorSet* s = &gn.check_sets[4 * i];
        put(s[0], {in0, in1, w, sb, gn.scratch_ref.buffer});                             // reference -> scratch_ref
        put(s[1], {in0, in1, w, sb, gn.scratch_other.buffer});                           // other path -> scratch_other
        put(s[2], {g_plan.t[L.out].buffer, gn.scratch_ref.buffer, w, sb, gn.counters.buffer});  // record's path vs ref
        put(s[3], {gn.scratch_other.buffer, gn.scratch_ref.buffer, w, sb, gn.counters.buffer}); // other path vs ref
    }
    vkUpdateDescriptorSets(g_dev, static_cast<uint32_t>(wr.size()), wr.data(), 0, nullptr);
    return true;
}

void dispatch_check(VkCommandBuffer cmd, VkDescriptorSet set, uint32_t words, uint32_t slot) {
    const CheckPush cp{static_cast<int32_t>(words), static_cast<int32_t>(slot)};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_check);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_conv_layout, 0, 1, &set, 0, nullptr);
    vkCmdPushConstants(cmd, g_conv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(cp), &cp);
    vkCmdDispatch(cmd, std::min<uint32_t>((words + 63) / 64, 1024), 1, 1);
}

// The self-check's counts, once the record that ran it is surely done (as sweep: 2 * kRing records and 1 s later).
void read_check(GpuNet& gn) {
    if (gn.check != kCheckRecorded || gn.check_rec + 2 * kRing > g_rec || now_ns() - gn.check_ns < 1'000'000'000LL) return;
    gn.check = kCheckDone;
    const Net& n = *gn.net;
    const auto* c = static_cast<const uint32_t*>(gn.counters.mapped);
    const int other = gn.check_path == kPathDot ? kPathPlain : kPathDot;
    const bool has_other = gn.lg[0].pipe[other] != VK_NULL_HANDLE;
    uint64_t diff[3]{}, words[3]{};
    bool ran = true;
    std::string detail;
    for (size_t i = 0; i < n.l.size(); ++i) {
        for (int k = 0; k < (has_other ? 2 : 1); ++k) {
            const int path = k == 0 ? gn.check_path : other;
            const uint32_t slot = static_cast<uint32_t>(k * kMaxLayers + i);
            diff[path] += c[2 * slot];
            words[path] += c[2 * slot + 1];
            if (c[2 * slot + 1] == 0) ran = false;
            if (c[2 * slot] != 0) {
                detail += " L" + std::to_string(i) + " " + kPathNames[path] + ": " + std::to_string(c[2 * slot]) +
                          " of " + std::to_string(c[2 * slot + 1]) + ";";
            }
        }
    }
    if (!ran) {
        MLR_LOGW(kTag, "FSR 4 self-check: no counts came back from the GPU (the record did not run?): not checked");
        return;
    }
    const auto verdict = [&](int path) {
        return std::to_string(diff[path]) + " of " + std::to_string(words[path]) + " words differ";
    };
    if (diff[kPathDot] == 0 && diff[kPathPlain] == 0) {
        MLR_LOGI(kTag, "FSR 4 self-check (conv v2 against the 0.1.88 kernel, every layer, same input, bit for bit): "
                 "%s %s%s%s -> identical", kPathNames[gn.check_path], verdict(gn.check_path).c_str(),
                 has_other ? (std::string("; ") + kPathNames[other] + " ").c_str() : "",
                 has_other ? verdict(other).c_str() : "");
        return;
    }
    MLR_LOGE(kTag, "FSR 4 self-check FAILED (conv v2 against the 0.1.88 kernel): %s %s%s%s; per layer:%s",
             kPathNames[gn.check_path], verdict(gn.check_path).c_str(),
             has_other ? (std::string("; ") + kPathNames[other] + " ").c_str() : "",
             has_other ? verdict(other).c_str() : "", detail.c_str());
    for (int path : {kPathDot, kPathPlain}) {
        if (words[path] != 0 && diff[path] != 0) gn.path_bad[path] = true;
    }
    if (gn.path_bad[g_chosen]) {
        const int alt = g_chosen == kPathDot ? kPathPlain : kPathDot;
        if (words[alt] != 0 && !gn.path_bad[alt]) {
            g_chosen = alt;
            g_avg_n = g_avg_pos = 0;
            reset_stages();
            MLR_LOGW(kTag, "FSR 4: conv path switched to %s (it matched the reference)", kPathNames[alt]);
        }
    }
}

}  // namespace

const char* path_name(int path) { return path >= 0 && path < 3 ? kPathNames[path] : "?"; }

void set_config(const std::string& package_path, bool benchmark) {
    std::string key = (benchmark ? "bench|" : "pkg|") + package_path;
    struct stat sb {};
    const bool exists = !package_path.empty() && ::stat(package_path.c_str(), &sb) == 0;
    if (!benchmark && exists) {
        key += "|" + std::to_string(static_cast<long long>(sb.st_size)) + "|" + std::to_string(static_cast<long long>(sb.st_mtime));
    }
    {
        std::lock_guard lock(g_mtx);
        if (key == g_cfg_key) return;
    }
    std::shared_ptr<Net> net;
    std::string reason;
    if (benchmark) {
        net = make_benchmark();
        if (!net) reason = "the benchmark network could not be built (see above)";
    } else if (package_path.empty()) {
        reason = "no FSR 4 package installed (launcher -> Components) and the benchmark mode is off";
    } else if (!exists) {
        reason = "the FSR 4 package " + package_path + " does not exist";
    } else if (sb.st_size > kMaxPackage) {
        reason = "the FSR 4 package is " + std::to_string(static_cast<long long>(sb.st_size)) + " bytes (at most 256 MiB)";
    } else {
        std::vector<uint8_t> data(static_cast<size_t>(sb.st_size));
        FILE* f = std::fopen(package_path.c_str(), "rb");
        const bool read = f && std::fread(data.data(), 1, data.size(), f) == data.size();
        if (f) std::fclose(f);
        if (!read) {
            reason = "the FSR 4 package " + package_path + " could not be read";
        } else {
            net = std::make_shared<Net>();
            if (std::string why = parse(data, *net); !why.empty()) {
                reason = "the FSR 4 package " + package_path + " was rejected: " + why;
                net.reset();
            }
        }
    }
    if (net) {
        if (net->benchmark) {
            MLR_LOGI(kTag, "FSR 4: benchmark mode: random weights, %zu layers (4->16 s2, 16->32 s2, 32->32, 32->32, "
                     "up+concat->16, up+concat->8, 1x1 8->4), strength 0 (the picture stays FSR 3.1's)", net->l.size());
        } else {
            MLR_LOGI(kTag, "FSR 4: package '%s' (%s) loaded: %zu tensors, %zu layers, %zu KiB of weights",
                     net->name.c_str(), package_path.c_str(), net->t.size(), net->l.size(), net->weight_bytes / 1024);
        }
    } else {
        MLR_LOGW(kTag, "FSR 4: %s; FSR 4 falls back to FSR 3.1", reason.c_str());
    }
    std::lock_guard lock(g_mtx);
    g_cfg_key = key;
    g_net = std::move(net);
    g_cfg_reason = reason;
    ++g_net_gen;
    reset_calibration();
}

Status status() {
    std::lock_guard lock(g_mtx);
    Status s;
    const int64_t now = now_ns();
    const bool ran = g_last_run_ns != 0 && now - g_last_run_ns < kActiveNs;
    const bool fell = g_last_fallback_ns != 0 && now - g_last_fallback_ns < kActiveNs;
    if (ran && g_last_run_ns >= g_last_fallback_ns) {
        s.state = kStateRunning;
    } else if (fell) {
        s.state = kStateFallback;
        s.reason = g_reason;
    }
    s.path = g_chosen;
    s.avg_us = average_us();
    s.benchmark = g_net && g_net->benchmark;
    return s;
}

void note_fallback(const char* reason) {
    std::lock_guard lock(g_mtx);
    fail(reason);
}

bool record(vk::VkContext& ctx, VkCommandBuffer cmd, VkImageView view, uint32_t w, uint32_t h) {
    std::lock_guard lock(g_mtx);
    if (!g_net) return fail(g_cfg_reason.empty() ? "no FSR 4 network configured" : g_cfg_reason);
    if (cmd == VK_NULL_HANDLE || view == VK_NULL_HANDLE || w == 0 || h == 0) return fail("no image to work on");
    if (!ensure_gpu(ctx)) return fail(g_gpu_reason);
    ++g_rec;
    sweep(false);
    if (!ensure_gnet()) return fail("the network's weights / descriptor sets could not be put on the GPU");
    if (!ensure_plan(w, h)) return fail("tensor buffers for " + std::to_string(w) + "x" + std::to_string(h) + " could not be created");
    collect_timestamps();
    read_check(*g_gnet);
    const int path = pick_path();
    if (g_gnet->path_bad[path]) {
        return fail("the conv kernels disagree with the reference kernel on this GPU (MLR_FSR4 self-check above)");
    }
    const Net& n = *g_gnet->net;
    const uint32_t slot = static_cast<uint32_t>(g_rec % kRing);
    const uint32_t per_slot = static_cast<uint32_t>(n.l.size()) + 2;
    VkDescriptorSet* sets = &g_gnet->sets[slot * per_slot];

    // --- descriptors of this slot (a slot comes round again kRing records later) ---
    std::vector<VkDescriptorBufferInfo> bi;
    bi.reserve(5 * n.l.size() + 2);
    std::vector<VkWriteDescriptorSet> wr;
    wr.reserve(5 * n.l.size() + 4);
    const auto buf = [&](VkDescriptorSet set, uint32_t binding, VkBuffer b) {
        bi.push_back({b, 0, VK_WHOLE_SIZE});
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstSet = set;
        x.dstBinding = binding;
        x.descriptorCount = 1;
        x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        x.pBufferInfo = &bi.back();
        wr.push_back(x);
    };
    for (size_t i = 0; i < n.l.size(); ++i) {
        const Layer& L = n.l[i];
        buf(sets[i], 0, g_plan.t[L.in0].buffer);
        buf(sets[i], 1, g_plan.t[L.in1 != kNone ? L.in1 : L.in0].buffer);  // cin1 = 0: never read
        buf(sets[i], 2, g_gnet->w[i].buffer);
        buf(sets[i], 3, g_gnet->sb[i].buffer);
        buf(sets[i], 4, g_plan.t[L.out].buffer);
    }
    const uint32_t last = n.l.back().out;
    VkDescriptorSet pack_set = sets[n.l.size()], apply_set = sets[n.l.size() + 1];
    buf(pack_set, 1, g_plan.t[0].buffer);
    buf(apply_set, 1, g_plan.t[last].buffer);
    const VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    for (VkDescriptorSet set : {pack_set, apply_set}) {
        VkWriteDescriptorSet x{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        x.dstSet = set;
        x.dstBinding = 0;
        x.descriptorCount = 1;
        x.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        x.pImageInfo = &ii;
        wr.push_back(x);
    }
    vkUpdateDescriptorSets(g_dev, static_cast<uint32_t>(wr.size()), wr.data(), 0, nullptr);

    // --- the one-time self-check rides on this record (its timestamps are not counted) ---
    GpuNet& gn = *g_gnet;
    bool check = false;
    if (gn.check == kCheckNone && g_chosen != kPathNone && g_ref != VK_NULL_HANDLE && g_check != VK_NULL_HANDLE) {
        if (gn.check_rec == 0) gn.check_rec = g_rec + kCheckAfter;  // a few records after the path decision
        if (g_rec >= gn.check_rec) {
            check = prepare_check(gn);
            gn.check = check ? kCheckRecorded : kCheckOff;
            gn.check_rec = g_rec;
            gn.check_ns = now_ns();
            gn.check_path = path;
        }
    }
    const int other = path == kPathDot ? kPathPlain : kPathDot;

    // --- commands ---
    compute_barrier(cmd);  // FSR 3.1's last pass wrote the image; the previous frame's network used the tensors
    const bool timed = g_ts != VK_NULL_HANDLE && !check;
    const uint32_t ts0 = kTsPerSlot * slot;
    const uint32_t nts = static_cast<uint32_t>(n.l.size()) + 3;
    if (timed) {
        vkCmdResetQueryPool(cmd, g_ts, ts0, nts);
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts, ts0);
    }
    const uint32_t gx = (w + 7) / 8, gy = (h + 7) / 8;
    IoPush io{{static_cast<int32_t>(w), static_cast<int32_t>(h)}, 1.0f / n.t[0].scale, 0.0f};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pack);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_io_layout, 0, 1, &pack_set, 0, nullptr);
    vkCmdPushConstants(cmd, g_io_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(io), &io);
    vkCmdDispatch(cmd, gx, gy, 1);
    if (timed) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts, ts0 + 1);
    for (size_t i = 0; i < n.l.size(); ++i) {
        const Layer& L = n.l[i];
        const LayerGpu& lg = gn.lg[i];
        compute_barrier(cmd);
        ConvPush pc{};
        pc.in_size[0] = static_cast<int32_t>(g_plan.tw[L.in0]);
        pc.in_size[1] = static_cast<int32_t>(g_plan.th[L.in0]);
        pc.grid[0] = static_cast<int32_t>((w + L.grid_div - 1) / L.grid_div);
        pc.grid[1] = static_cast<int32_t>((h + L.grid_div - 1) / L.grid_div);
        pc.out_size[0] = static_cast<int32_t>(g_plan.tw[L.out]);
        pc.out_size[1] = static_cast<int32_t>(g_plan.th[L.out]);
        pc.cin0_4 = static_cast<int32_t>(n.t[L.in0].channels / 4);
        pc.cin1_4 = L.in1 != kNone ? static_cast<int32_t>(n.t[L.in1].channels / 4) : 0;
        pc.cout_4 = static_cast<int32_t>(L.cout / 4);
        pc.k = static_cast<int32_t>(L.k);
        pc.stride = static_cast<int32_t>(L.stride);
        pc.up0 = static_cast<int32_t>(L.up0);
        pc.relu = static_cast<int32_t>(L.relu);
        pc.s0 = n.t[L.in0].scale;
        pc.s1 = L.in1 != kNone ? n.t[L.in1].scale : 0.0f;
        pc.out_inv = 1.0f / n.t[L.out].scale;
        const uint32_t ox = (g_plan.tw[L.out] + 7) / 8, oy = (g_plan.th[L.out] + 7) / 8;
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lg.pipe[path]);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_conv_layout, 0, 1, &sets[i], 0, nullptr);
        vkCmdPushConstants(cmd, g_conv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdDispatch(cmd, ox, oy, static_cast<uint32_t>(lg.spec.cout_4 / lg.spec.ob));
        if (timed) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts, ts0 + 2 + static_cast<uint32_t>(i));
        if (check) {  // the same input through the reference kernel and the other path, then compare
            const VkDescriptorSet* cs = &gn.check_sets[4 * i];
            const uint32_t words = g_plan.tw[L.out] * g_plan.th[L.out] * (L.cout / 4);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_ref);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_conv_layout, 0, 1, &cs[0], 0, nullptr);
            vkCmdPushConstants(cmd, g_conv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
            vkCmdDispatch(cmd, ox, oy, L.cout / 4);
            if (lg.pipe[other] != VK_NULL_HANDLE) {
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, lg.pipe[other]);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_conv_layout, 0, 1, &cs[1], 0, nullptr);
                vkCmdPushConstants(cmd, g_conv_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
                vkCmdDispatch(cmd, ox, oy, static_cast<uint32_t>(lg.spec.cout_4 / lg.spec.ob));
            }
            compute_barrier(cmd);
            dispatch_check(cmd, cs[2], words, static_cast<uint32_t>(i));
            if (lg.pipe[other] != VK_NULL_HANDLE) dispatch_check(cmd, cs[3], words, kMaxLayers + static_cast<uint32_t>(i));
        }
    }
    compute_barrier(cmd);
    io.scale = n.t[last].scale;
    io.strength = n.strength;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_apply);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_io_layout, 0, 1, &apply_set, 0, nullptr);
    vkCmdPushConstants(cmd, g_io_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(io), &io);
    vkCmdDispatch(cmd, gx, gy, 1);
    if (timed) {
        vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_ts, ts0 + nts - 1);
        g_ts_slots[slot].pending = true;
        g_ts_slots[slot].path = path;
        g_ts_slots[slot].layers = static_cast<uint32_t>(n.l.size());
    } else {
        g_ts_slots[slot].pending = false;
    }
    if (check) {
        MLR_LOGI(kTag, "FSR 4 self-check recorded (record #%llu, path %s%s): every layer also through the 0.1.88 "
                 "reference kernel, the result about %u records later", static_cast<unsigned long long>(g_rec),
                 kPathNames[path], gn.lg[0].pipe[other] != VK_NULL_HANDLE ? " and the other path" : "", 2 * kRing);
    }

    g_last_run_ns = now_ns();
    if (g_rec <= 2 || g_rec % 1800 == 0) {
        MLR_LOGI(kTag, "FSR 4 record #%llu: %ux%u, '%s', conv path %s%s, average %u us over %u frames (%llu measured)",
                 static_cast<unsigned long long>(g_rec), w, h, n.name.c_str(), kPathNames[path],
                 g_chosen == kPathNone ? " (calibrating)" : "", average_us(), g_avg_n,
                 static_cast<unsigned long long>(g_samples));
    }
    return true;
}

}  // namespace machlator::gfx::nn
