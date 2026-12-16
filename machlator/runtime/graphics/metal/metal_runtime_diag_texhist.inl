// --- Texture write history (diagnostic a game profile turns on, 2026-12-07, Palworld) -----------------------------------
// Which path wrote each mip level of an image and when: replaceRegion (R), copyFromBuffer:...toTexture: (B),
// copyFromTexture (T, with the source texture and level), generateMipmaps (G), a render pass attachment (P). Kept per
// VkImage (views write into their parent's levels: the level is the image's, view_base_mip included), reset when a
// texture creates the image, at most kMaxImages images. Printed as "TEXHIST" lines next to the TEXDUMP of a texture
// (tex_dump in metal_runtime_frame_probe.inl). Off unless set_diag_schedule asks for it: then every write path takes
// one mutex and a hash lookup.
namespace tex_hist {
constexpr uint8_t kReplace = 1, kBuffer = 2, kTexCopy = 4, kMipGen = 8, kRender = 16;
constexpr uint32_t kLevels = 16;
constexpr size_t kMaxImages = 16384;  // ~6 MiB of history

struct Level {
    uint8_t paths = 0, last = 0, src_mip = 0xFF;
    uint32_t n = 0, first = 0, last_frame = 0, src_id = 0;
    // The source level's own history when the last copy read it: 0 no history of the source image, 1 its image was
    // created while the history was on, 2 it existed before. src_n 0 with src_state 1: never written.
    uint8_t src_state = 0, src_paths = 0;
    uint32_t src_n = 0, src_born = 0;
};
struct Image {
    uint32_t id = 0, born = 0, mips = 0, w = 0, h = 0, views = 0;
    bool seen_create = false;  // false: the image existed before the history was turned on
    Level lv[kLevels];
};

std::atomic<bool> g_on{false};
std::mutex g_mtx;  // a leaf
std::unordered_map<uint64_t, Image> g_imgs;
uint64_t g_untracked = 0;  // writes into images past kMaxImages

inline bool on() { return g_on.load(std::memory_order_relaxed); }
inline uint64_t key_of(VkImage img) { return reinterpret_cast<uint64_t>(img); }
inline uint32_t frame_now() { return static_cast<uint32_t>(g_present_count.load(std::memory_order_relaxed)); }

// Caller holds g_mtx. Null when the table is full.
Image* find_or_add_locked(VkImage img) {
    auto it = g_imgs.find(key_of(img));
    if (it != g_imgs.end()) return &it->second;
    if (g_imgs.size() >= kMaxImages) {
        ++g_untracked;
        return nullptr;
    }
    return &g_imgs[key_of(img)];
}

// note_slot_live: a texture or a view got its slot. A texture that owns its image starts the image's history afresh
// (a VkImage handle can be reused after the old image was destroyed); a view is counted on its image.
void on_live(const MlrMTLTexture* t) {
    if (!on() || !t || t->vk_img.image == VK_NULL_HANDLE || t->is_swapchain_image) return;
    std::lock_guard lock(g_mtx);
    if (t->view_levels == 0) {
        Image* im = find_or_add_locked(t->vk_img.image);
        if (!im) return;
        *im = Image{};
        im->id = static_cast<uint32_t>(t->gpu_id);
        im->born = frame_now();
        im->mips = t->vk_img.mip_levels;
        im->w = t->vk_img.width;
        im->h = t->vk_img.height;
        im->seen_create = true;
    } else if (Image* im = find_or_add_locked(t->vk_img.image)) {
        ++im->views;
    }
}

// A write of image level `mip` by `path`; copies name their source texture id and level.
void note(VkImage img, uint32_t mip, uint8_t path, uint32_t src_id = 0, uint32_t src_mip = 0xFF,
          VkImage src_img = VK_NULL_HANDLE) {
    if (!on() || img == VK_NULL_HANDLE) return;
    const uint32_t f = frame_now();
    std::lock_guard lock(g_mtx);
    // The source level's history first (a copy within one image may add the destination's entry below).
    uint8_t s_state = 0, s_paths = 0;
    uint32_t s_n = 0, s_born = 0;
    if (path == kTexCopy && src_img != VK_NULL_HANDLE) {
        auto it = g_imgs.find(key_of(src_img));
        if (it != g_imgs.end()) {
            const Image& si = it->second;
            const Level& sl = si.lv[std::min(src_mip, kLevels - 1)];
            s_state = si.seen_create ? 1 : 2;
            s_paths = sl.paths;
            s_n = sl.n;
            s_born = si.born;
        }
    }
    Image* im = find_or_add_locked(img);
    if (!im) return;
    Level& l = im->lv[std::min(mip, kLevels - 1)];
    if (l.n == 0) l.first = f;
    ++l.n;
    l.last_frame = f;
    l.paths |= path;
    l.last = path;
    if (path == kTexCopy) {
        l.src_id = src_id;
        l.src_mip = static_cast<uint8_t>(std::min<uint32_t>(src_mip, 0xFF));
        l.src_state = s_state;
        l.src_paths = s_paths;
        l.src_n = s_n;
        l.src_born = s_born;
    }
}

std::string path_letters(uint8_t p) {
    std::string s;
    if (p & kReplace) s += 'R';
    if (p & kBuffer) s += 'B';
    if (p & kTexCopy) s += 'T';
    if (p & kMipGen) s += 'G';
    if (p & kRender) s += 'P';
    return s.empty() ? "-" : s;
}

// The history of `img` as log lines (at most two levels lines of up to 8 levels each).
std::vector<std::string> describe(VkImage img) {
    std::vector<std::string> out;
    if (!on()) return out;
    std::lock_guard lock(g_mtx);
    auto it = g_imgs.find(key_of(img));
    char b[160];
    if (it == g_imgs.end()) {
        std::snprintf(b, sizeof(b), "no history (no write seen since the history was turned on; %zu images tracked, "
                      "%llu writes untracked)", g_imgs.size(), static_cast<unsigned long long>(g_untracked));
        out.emplace_back(b);
        return out;
    }
    const Image& im = it->second;
    if (im.seen_create) {
        std::snprintf(b, sizeof(b), "created f=%u as id=0x%x %ux%u, %u mips, %u views since", im.born, im.id, im.w, im.h,
                      im.mips, im.views);
    } else {
        std::snprintf(b, sizeof(b), "created before the history was on, %u views since", im.views);
    }
    out.emplace_back(b);
    const uint32_t n = std::min<uint32_t>(std::max<uint32_t>(im.mips, 1), kLevels);
    std::string line;
    for (uint32_t m = 0; m < n; ++m) {
        const Level& l = im.lv[m];
        if (l.n == 0) {
            std::snprintf(b, sizeof(b), " m%u:never", m);
        } else if (l.paths & kTexCopy) {
            // How the source level had been written when it was copied: "src B x1 born f12", "src never" (its image
            // was created with the history on and that level was never written), "src ?" (no history of it).
            char sb[64];
            if (l.src_state == 0) {
                std::snprintf(sb, sizeof(sb), "src ?");
            } else if (l.src_n == 0) {
                std::snprintf(sb, sizeof(sb), "src never%s", l.src_state == 2 ? " (made before the history)" : "");
            } else {
                std::snprintf(sb, sizeof(sb), "src %s x%u%s", path_letters(l.src_paths).c_str(), l.src_n,
                              l.src_state == 2 ? " (made before the history)" : "");
            }
            if (l.src_state == 1) {
                const size_t k = std::strlen(sb);
                std::snprintf(sb + k, sizeof(sb) - k, " born f%u", l.src_born);
            }
            std::snprintf(b, sizeof(b), " m%u:%s x%u f%u-%u last %s T<-0x%x m%u (%s)", m, path_letters(l.paths).c_str(),
                          l.n, l.first, l.last_frame, path_letters(l.last).c_str(), l.src_id, l.src_mip, sb);
        } else {
            std::snprintf(b, sizeof(b), " m%u:%s x%u f%u-%u", m, path_letters(l.paths).c_str(), l.n, l.first,
                          l.last_frame);
        }
        line += b;
        if ((m + 1) % 8 == 0 || m + 1 == n) {
            out.push_back("levels" + line);
            line.clear();
        }
    }
    return out;
}
}  // namespace tex_hist
