#include "device_info.hpp"

#include <sched.h>
#include <sys/auxv.h>
#include <sys/sysinfo.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <asm/hwcap.h>
#endif

#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif

#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#include "logger.hpp"

namespace machlator::device {
namespace {

constexpr const char* kTag = "MLR_DEV";

std::string prop(const char* name) {
#ifdef __ANDROID__
    char v[PROP_VALUE_MAX] = {};
    if (__system_property_get(name, v) > 0) return v;
#else
    (void)name;
#endif
    return {};
}

std::string vendor_text(const std::string& v) {
    if (v == "QTI" || v == "QCOM" || v == "Qualcomm Technologies, Inc") return "Qualcomm";
    if (v == "Mediatek" || v == "MediaTek" || v == "MTK") return "MediaTek";
    return v;
}

// Vendor + model, or the platform code name when the phone sets no ro.soc.* (older vendor images).
std::string raw_soc(const DeviceInfo& d) {
    std::string out = vendor_text(d.soc_vendor);
    if (!d.soc_model.empty()) {
        // Google's model already names the chip ("Tensor G3"); everything else gets the vendor in front.
        if (!out.empty() && d.soc_model.find(out) == std::string::npos) out += ' ';
        else out.clear();
        out += d.soc_model;
    }
    if (out.empty()) out = d.platform.empty() ? std::string("unknown SoC") : ("platform " + d.platform);
    return out;
}

DeviceInfo read_info() {
    DeviceInfo d;
    d.manufacturer = prop("ro.product.manufacturer");
    d.model = prop("ro.product.model");
    d.soc_vendor = prop("ro.soc.manufacturer");
    d.soc_model = prop("ro.soc.model");
    d.platform = prop("ro.board.platform");
    d.android_release = prop("ro.build.version.release");
    d.sdk = std::atoi(prop("ro.build.version.sdk").c_str());
    struct sysinfo si{};
    if (sysinfo(&si) == 0) d.ram_bytes = static_cast<uint64_t>(si.totalram) * si.mem_unit;
    d.soc_raw = raw_soc(d);
    return d;
}

std::mutex g_soc_mu;
std::string g_soc_brand;  // the launcher's marketing name (SocNames.kt), "" = not given

std::mutex g_gpu_mu;
std::string g_gpu_label;
std::atomic<uint32_t> g_gpu_vendor{0}, g_gpu_device{0}, g_gpu_code{0};
std::atomic<bool> g_gpu_known{false};

// "Adreno (TM) 825" -> "Adreno 825"; "Turnip Adreno (TM) 750" -> "Turnip Adreno 750" (the label keeps what the
// driver says apart from the marks).
std::string clean_gpu_name(const char* name) {
    std::string s = name ? name : "";
    for (const char* mark : {"(TM)", "(R)", "(tm)", "(r)"}) {
        for (size_t p = s.find(mark); p != std::string::npos; p = s.find(mark)) s.erase(p, std::strlen(mark));
    }
    std::string out;
    for (char c : s) {
        if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
        out += c;
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

// CPU features of the game's compile target (Apple M1: ARMv8.4 plus FRINTTS, FlagM2, SB) that this CPU lacks, from
// the kernel's HWCAP bits: the instructions clang may emit for that target. Snapdragon 8 Gen 1 and newer (ARMv9) have
// all of them; ARMv8.2 phones (Snapdragon 865 / 870 / 888) lack several. A missing one only matters if the game
// executes such an instruction - then it dies with SIGILL, and this list in the log explains why.
std::string missing_m1_features() {
    std::string out;
#if defined(__aarch64__)
    const unsigned long hw = getauxval(AT_HWCAP);
    const unsigned long hw2 = getauxval(AT_HWCAP2);
    struct Feature {
        bool second;  // AT_HWCAP2
        unsigned long bit;
        const char* name;
    };
    const Feature kFeatures[] = {
        {false, HWCAP_AES, "aes"},          {false, HWCAP_PMULL, "pmull"},      {false, HWCAP_SHA1, "sha1"},
        {false, HWCAP_SHA2, "sha2"},        {false, HWCAP_CRC32, "crc32"},      {false, HWCAP_ATOMICS, "lse"},
        {false, HWCAP_FPHP, "fp16"},        {false, HWCAP_ASIMDHP, "asimdhp"},  {false, HWCAP_ASIMDRDM, "rdm"},
        {false, HWCAP_JSCVT, "jscvt"},      {false, HWCAP_FCMA, "fcma"},        {false, HWCAP_LRCPC, "rcpc"},
        {false, HWCAP_SHA3, "sha3"},        {false, HWCAP_ASIMDDP, "dotprod"},  {false, HWCAP_SHA512, "sha512"},
        {false, HWCAP_ASIMDFHM, "fhm"},     {false, HWCAP_ILRCPC, "rcpc2"},     {false, HWCAP_FLAGM, "flagm"},
        {false, HWCAP_SB, "sb"},            {true, HWCAP2_FLAGM2, "flagm2"},    {true, HWCAP2_FRINT, "frintts"},
    };
    for (const Feature& f : kFeatures) {
        if (((f.second ? hw2 : hw) & f.bit) == 0) {
            if (!out.empty()) out += ' ';
            out += f.name;
        }
    }
#endif
    return out;
}

}  // namespace

const DeviceInfo& info() {
    static const DeviceInfo s_info = read_info();
    return s_info;
}

void set_soc_brand(const char* name) {
    std::lock_guard<std::mutex> lk(g_soc_mu);
    g_soc_brand = name ? name : "";
}

std::string soc_brand() {
    {
        std::lock_guard<std::mutex> lk(g_soc_mu);
        if (!g_soc_brand.empty()) return g_soc_brand;
    }
    return info().soc_raw;
}

int usable_cpu_count() {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(cpu_mask_reference(), sizeof(set), &set) == 0) {
        const int n = CPU_COUNT(&set);
        if (n > 0) return n;
    }
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

void set_gpu_identity(uint32_t vendor_id, uint32_t device_id, const char* vk_device_name) {
    std::string label = clean_gpu_name(vk_device_name);
    uint32_t code = device_id & 0xFFFFu;
    if (const size_t p = label.find("Adreno"); p != std::string::npos) {
        // The Adreno number as hex digits: 825 -> 0x825 (the value the runtime has always reported for its phone).
        uint32_t hex = 0;
        int digits = 0;
        for (size_t i = p + 6; i < label.size() && digits < 5; ++i) {
            const char c = label[i];
            if (std::isdigit(static_cast<unsigned char>(c))) {
                hex = (hex << 4) | static_cast<uint32_t>(c - '0');
                ++digits;
            } else if (digits > 0) {
                break;
            }
        }
        if (digits > 0) code = hex;
    }
    {
        std::lock_guard<std::mutex> lk(g_gpu_mu);
        g_gpu_label = label;
    }
    g_gpu_vendor.store(vendor_id, std::memory_order_relaxed);
    g_gpu_device.store(device_id, std::memory_order_relaxed);
    g_gpu_code.store(code, std::memory_order_relaxed);
    g_gpu_known.store(true, std::memory_order_release);
    MLR_LOGI(kTag, "GPU identity: '%s' (vendor 0x%04x, device 0x%08x, model code 0x%x) - the names the game sees are "
             "built from it", label.c_str(), vendor_id, device_id, code);
}

bool gpu_known() { return g_gpu_known.load(std::memory_order_acquire); }
uint32_t gpu_vendor_id() { return g_gpu_vendor.load(std::memory_order_relaxed); }
uint32_t gpu_device_id() { return g_gpu_device.load(std::memory_order_relaxed); }
uint32_t gpu_model_code() { return g_gpu_code.load(std::memory_order_relaxed); }
std::string gpu_label() {
    std::lock_guard<std::mutex> lk(g_gpu_mu);
    return g_gpu_label;
}

void log_device_banner() {
    const DeviceInfo& d = info();
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    const long conf = sysconf(_SC_NPROCESSORS_CONF);
    const std::string brand = soc_brand();
    MLR_LOGI(kTag, "Device: %s %s | SoC: %s%s%s%s%s%s | RAM %llu MiB | Android %s (SDK %d) | CPU: %ld cores (%ld "
             "online, %d usable by this process)",
             d.manufacturer.empty() ? "?" : d.manufacturer.c_str(), d.model.empty() ? "?" : d.model.c_str(),
             brand.c_str(), brand != d.soc_raw ? " (" : "", brand != d.soc_raw ? d.soc_raw.c_str() : "",
             brand != d.soc_raw ? ")" : "", d.platform.empty() ? "" : " platform ", d.platform.c_str(),
             static_cast<unsigned long long>(d.ram_bytes >> 20),
             d.android_release.empty() ? "?" : d.android_release.c_str(), d.sdk, conf, online, usable_cpu_count());
    const std::string missing = missing_m1_features();
    if (missing.empty()) {
        MLR_LOGI(kTag, "CPU features: every one of the game's target (Apple M1) is present");
    } else {
        MLR_LOGW(kTag, "CPU features of the game's target (Apple M1) this CPU LACKS: %s - the game dies with SIGILL "
                 "if it executes one of these instructions (older ARMv8.2 chips such as Snapdragon 865 / 888)",
                 missing.c_str());
    }
}

}  // namespace machlator::device
