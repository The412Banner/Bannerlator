// Part of frameworks_core_extra.inl (so of frameworks_core.cpp, inside namespace machlator::frameworks::{anonymous}):
// AppKit / Foundation classes an Unreal game touches while it starts, beyond Cyberpunk 2077's set. Registered with the
// other extras (register_foundation_extras, on an engine module's request). First user: Palworld (UE 5), whose start
// reads image files (splash, cursors), asks the screens for their name and safe area, opens NSWorkspace for its
// notification centre, makes pipes with NSFileHandle and asks NSURL for resource values.
//
// Images: the file header is read for real (PNG, JPEG, BMP, GIF, TIFF: size, samples per pixel); pixels are NOT decoded.
// Nothing on Android draws an NSImage (the splash window and the cursors have no surface here), so the size is what the
// callers use. A caller that asks for pixels gets a zeroed buffer of the right size and one warning naming the image.

// -[NSWorkspace openURL:]: where an http / https link the game asks to open goes (set_open_url_sink).
std::atomic<OpenUrlSink> g_open_url_sink{nullptr};

// Hands `url` to the sink. Only http / https links: a game opens its store page, its support site, or the sign-in
// page of its online service (Epic Online Services' account portal: DREDGE and Road Redemption wait on it at start
// when they were not started by Epic's launcher). Other schemes (file:, custom ones) have no receiver on the phone.
bool open_url_on_host(const std::string& url, const char* selector) {
    const bool web = url.rfind("https://", 0) == 0 || url.rfind("http://", 0) == 0;
    const OpenUrlSink sink = g_open_url_sink.load(std::memory_order_acquire);
    const bool ok = web && sink && sink(url.c_str());
    if (ok) {
        MLR_LOGI(kTag, "-[NSWorkspace %s'%s']: handed to the phone's browser", selector, url.c_str());
    } else {
        MLR_LOGW(kTag, "-[NSWorkspace %s'%s']: not opened (%s)", selector, url.c_str(),
                 !web ? "not an http / https link" : !sink ? "no browser hand-over in this run" : "the phone refused");
    }
    return ok;
}

// --- Image file headers ------------------------------------------------------------------------------------------
struct ImageHeader {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t samples_per_pixel = 0;
    uint32_t bits_per_sample = 8;
    const char* format = "";
};

uint32_t be16(const uint8_t* p) { return (uint32_t(p[0]) << 8) | p[1]; }
uint32_t be32(const uint8_t* p) { return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3]; }
uint32_t le16(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24); }

bool read_tiff_header(const uint8_t* b, size_t n, ImageHeader* h) {
    const bool le = b[0] == 'I';
    auto u16 = [&](size_t o) { return o + 2 <= n ? (le ? le16(b + o) : be16(b + o)) : 0u; };
    auto u32 = [&](size_t o) { return o + 4 <= n ? (le ? le32(b + o) : be32(b + o)) : 0u; };
    const size_t ifd = u32(4);
    if (ifd < 8 || ifd + 2 > n) return false;
    const uint32_t count = u16(ifd);
    h->samples_per_pixel = 1;
    for (uint32_t i = 0; i < count; ++i) {
        const size_t e = ifd + 2 + size_t(i) * 12;
        if (e + 12 > n) break;
        const uint32_t tag = u16(e), type = u16(e + 2);
        const uint32_t value = type == 3 ? u16(e + 8) : u32(e + 8);  // SHORT or LONG, first value
        if (tag == 256) h->width = value;
        else if (tag == 257) h->height = value;
        else if (tag == 258) h->bits_per_sample = type == 3 && u32(e + 4) == 1 ? value : 8;
        else if (tag == 277) h->samples_per_pixel = value;
    }
    h->format = "TIFF";
    return h->width && h->height;
}

// The pixel size and layout from an encoded image, without decoding it. false: not an image format read here.
bool read_image_header(const uint8_t* b, size_t n, ImageHeader* h) {
    *h = ImageHeader{};
    if (!b || n < 26) return false;
    if (std::memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0 && std::memcmp(b + 12, "IHDR", 4) == 0) {
        h->width = be32(b + 16);
        h->height = be32(b + 20);
        h->bits_per_sample = b[24];
        switch (b[25]) {  // colour type: 0 grey, 2 RGB, 3 palette (AppKit expands it to RGB), 4 grey + alpha, 6 RGBA
            case 0: h->samples_per_pixel = 1; break;
            case 4: h->samples_per_pixel = 2; break;
            case 6: h->samples_per_pixel = 4; break;
            default: h->samples_per_pixel = 3; break;
        }
        if (b[25] == 3) h->bits_per_sample = 8;
        h->format = "PNG";
        return h->width && h->height;
    }
    if (b[0] == 0xFF && b[1] == 0xD8) {
        size_t i = 2;
        while (i + 9 < n) {
            if (b[i] != 0xFF) { ++i; continue; }
            const uint8_t m = b[i + 1];
            if (m == 0xFF) { ++i; continue; }
            if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) { i += 2; continue; }
            const uint32_t len = be16(b + i + 2);
            // SOF0..SOF15 except DHT (C4), JPG (C8), DAC (CC)
            if (m >= 0xC0 && m <= 0xCF && m != 0xC4 && m != 0xC8 && m != 0xCC) {
                h->bits_per_sample = b[i + 4];
                h->height = be16(b + i + 5);
                h->width = be16(b + i + 7);
                h->samples_per_pixel = b[i + 9];
                h->format = "JPEG";
                return h->width && h->height;
            }
            if (m == 0xDA || len < 2) return false;  // scan data before any frame header
            i += 2 + len;
        }
        return false;
    }
    if (b[0] == 'B' && b[1] == 'M') {
        const int32_t w = static_cast<int32_t>(le32(b + 18));
        const int32_t hh = static_cast<int32_t>(le32(b + 22));
        const uint32_t bpp = le16(b + 28);
        h->width = static_cast<uint32_t>(w < 0 ? -w : w);
        h->height = static_cast<uint32_t>(hh < 0 ? -hh : hh);
        h->samples_per_pixel = bpp == 32 ? 4 : 3;
        h->format = "BMP";
        return h->width && h->height;
    }
    if (std::memcmp(b, "GIF87a", 6) == 0 || std::memcmp(b, "GIF89a", 6) == 0) {
        h->width = le16(b + 6);
        h->height = le16(b + 8);
        h->samples_per_pixel = 4;  // AppKit gives GIF frames an alpha channel
        h->format = "GIF";
        return h->width && h->height;
    }
    if ((b[0] == 'I' && b[1] == 'I' && b[2] == 42 && b[3] == 0) || (b[0] == 'M' && b[1] == 'M' && b[2] == 0 && b[3] == 42)) {
        return read_tiff_header(b, n, h);
    }
    return false;
}

// NSFileHandle's descriptor is read with plain read(2): a network game's file (runtime/vfs) is fetched whole first,
// and one opened for writing is the overlay's copy.
int open_for_file_handle(const std::string& path, int flags) {
    const vfs::OpenPlan plan = vfs::plan_open(vfs::map_path(path), flags, false);
    if (plan.err) {
        errno = plan.err;
        return -1;
    }
    return ::open(plan.path.c_str(), flags | O_CLOEXEC);
}

bool read_whole_file(const std::string& path, std::vector<uint8_t>* out, size_t limit) {
    if (!vfs::ensure_file(path)) return false;  // a network game's file (runtime/vfs)
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    out->clear();
    uint8_t buf[65536];
    size_t got = 0;
    while ((got = std::fread(buf, 1, sizeof(buf), f)) > 0) {
        if (out->size() + got > limit) {
            std::fclose(f);
            return false;
        }
        out->insert(out->end(), buf, buf + got);
    }
    std::fclose(f);
    return true;
}

CFDataObj* new_data(const uint8_t* p, size_t n) {
    auto* d = static_cast<CFDataObj*>(objc::alloc_object(g_cls_nsdata, sizeof(CFDataObj)));
    new (&d->bytes) std::vector<uint8_t>(p, p + n);
    objc::set_object_dtor(d, &cf_data_obj_dtor);
    return d;
}

void log_once_appkit(const std::string& what, const char* fmt_text) {
    static std::mutex s_mtx;
    static std::unordered_set<std::string> s_seen;
    {
        std::lock_guard lock(s_mtx);
        if (!s_seen.insert(what).second) return;
    }
    MLR_LOGW(kTag, "%s: %s", what.c_str(), fmt_text);
}

// --- NSBitmapImageRep ----------------------------------------------------------------------------------------------
// The first members are the layout the UE4 module's copy of this class used (from the Lies of P port).
struct BitmapRepObj : objc::ObjcObject {
    uint8_t* data;
    bool owns_data;
    uint64_t width;
    uint64_t height;
    uint64_t bytes_per_row;
    uint64_t bits_per_pixel;
    uint64_t samples_per_pixel;
    std::vector<uint8_t>* encoded;  // the file / data it was made from (header read, pixels not decoded); else null
    const char* format;
};

void bitmap_rep_dtor(objc::ObjcObject* o) {
    auto* r = static_cast<BitmapRepObj*>(o);
    if (r->owns_data) std::free(r->data);
    r->data = nullptr;
    delete r->encoded;
    r->encoded = nullptr;
}

void* bitmap_rep_init_planes(BitmapRepObj* self, objc::SEL, uint8_t** planes, int64_t w, int64_t h, int64_t bps,
                             int64_t spp, bool /*has_alpha*/, bool is_planar, void* /*color_space*/, uint64_t /*format*/,
                             int64_t bytes_per_row, int64_t bits_per_pixel) {
    if (!self || w <= 0 || h <= 0 || w > 16384 || h > 16384 || bps <= 0 || spp <= 0) {
        MLR_LOGW(kTag, "-[NSBitmapImageRep initWithBitmapDataPlanes:...]: unsupported %lldx%lld bps=%lld spp=%lld "
                 "(answered nil)", static_cast<long long>(w), static_cast<long long>(h), static_cast<long long>(bps),
                 static_cast<long long>(spp));
        return nullptr;
    }
    if (is_planar) log_once_appkit("NSBitmapImageRep planar", "planar bitmap reps are kept as one meshed buffer");
    self->width = static_cast<uint64_t>(w);
    self->height = static_cast<uint64_t>(h);
    self->samples_per_pixel = static_cast<uint64_t>(spp);
    self->bits_per_pixel = bits_per_pixel > 0 ? static_cast<uint64_t>(bits_per_pixel) : static_cast<uint64_t>(bps * spp);
    self->bytes_per_row = bytes_per_row > 0 ? static_cast<uint64_t>(bytes_per_row)
                                            : (self->width * self->bits_per_pixel + 7) / 8;
    if (planes && planes[0]) {
        self->data = planes[0];
        self->owns_data = false;
    } else {
        self->data = static_cast<uint8_t*>(std::calloc(self->height, self->bytes_per_row));
        self->owns_data = true;
    }
    self->format = "";
    objc::set_object_dtor(self, &bitmap_rep_dtor);
    return self;
}

// -initWithData: on a fresh rep: nil (and the rep released) when the bytes are no image format read here.
void* bitmap_rep_init_encoded(BitmapRepObj* self, const uint8_t* p, size_t n, const char* who) {
    if (!self) return nullptr;
    ImageHeader h;
    if (!read_image_header(p, n, &h) || h.width > 65535 || h.height > 65535) {
        MLR_LOGW(kTag, "%s: %zu bytes, not a PNG / JPEG / BMP / GIF / TIFF image (nil)", who, n);
        objc::release_object(self);
        return nullptr;
    }
    self->width = h.width;
    self->height = h.height;
    self->samples_per_pixel = h.samples_per_pixel ? h.samples_per_pixel : 4;
    self->bits_per_pixel = self->samples_per_pixel * (h.bits_per_sample > 8 ? h.bits_per_sample : 8);
    self->bytes_per_row = (self->width * self->bits_per_pixel + 7) / 8;
    self->data = nullptr;
    self->owns_data = true;
    self->encoded = new std::vector<uint8_t>(p, p + n);
    self->format = h.format;
    objc::set_object_dtor(self, &bitmap_rep_dtor);
    return self;
}

uint8_t* bitmap_rep_pixels(BitmapRepObj* r) {
    if (!r) return nullptr;
    if (!r->data && r->encoded) {
        char what[96];
        std::snprintf(what, sizeof(what), "-[NSBitmapImageRep bitmapData] of a %s image %llux%llu", r->format,
                      static_cast<unsigned long long>(r->width), static_cast<unsigned long long>(r->height));
        log_once_appkit(what, "image files are not decoded here: the pixels are zero (transparent black)");
        r->data = static_cast<uint8_t*>(std::calloc(r->height ? r->height : 1, r->bytes_per_row ? r->bytes_per_row : 1));
        r->owns_data = true;
    }
    return r->data;
}

objc::ObjcClass* g_cls_bitmap_rep = nullptr;

BitmapRepObj* new_bitmap_rep_from(const uint8_t* p, size_t n, const char* who) {
    auto* r = static_cast<BitmapRepObj*>(objc::alloc_object(g_cls_bitmap_rep, sizeof(BitmapRepObj)));
    return static_cast<BitmapRepObj*>(bitmap_rep_init_encoded(r, p, n, who));
}

// --- NSImage (side table: the class is registered without room for fields) ----------------------------------------
struct ImageInfo {
    NSSize size{0.0, 0.0};
    BitmapRepObj* rep = nullptr;  // retained; null for -initWithSize: images
};
std::mutex g_images_mtx;
std::unordered_map<const void*, ImageInfo> g_images;

void image_dtor(objc::ObjcObject* o) {
    BitmapRepObj* rep = nullptr;
    {
        std::lock_guard lock(g_images_mtx);
        auto it = g_images.find(o);
        if (it == g_images.end()) return;
        rep = it->second.rep;
        g_images.erase(it);
    }
    if (rep) objc::release_object(rep);
}

void* image_init_with_bytes(void* self, const uint8_t* p, size_t n, const std::string& source) {
    if (!self) return nullptr;
    const std::string who = "-[NSImage init] from " + source;
    BitmapRepObj* rep = new_bitmap_rep_from(p, n, who.c_str());
    if (!rep) {
        objc::release_object(static_cast<objc::ObjcObject*>(self));
        return nullptr;
    }
    {
        std::lock_guard lock(g_images_mtx);
        g_images[self] = ImageInfo{NSSize{double(rep->width), double(rep->height)}, rep};
    }
    objc::set_object_dtor(static_cast<objc::ObjcObject*>(self), &image_dtor);
    MLR_LOGI(kTag, "NSImage %p: %s %llux%llu from %s", self, rep->format, static_cast<unsigned long long>(rep->width),
             static_cast<unsigned long long>(rep->height), source.c_str());
    return self;
}

void* image_init_with_file(void* self, const std::string& path) {
    std::vector<uint8_t> bytes;
    if (path.empty() || !read_whole_file(path, &bytes, 256u << 20)) {
        MLR_LOGI(kTag, "-[NSImage initWithContentsOfFile:'%s']: no such readable file (nil)", path.c_str());
        if (self) objc::release_object(static_cast<objc::ObjcObject*>(self));
        return nullptr;
    }
    return image_init_with_bytes(self, bytes.data(), bytes.size(), "'" + path + "'");
}

// --- NSFileHandle / NSPipe -------------------------------------------------------------------------------------------
struct FileHandleObj : objc::ObjcObject {
    int fd;
    bool close_on_dealloc;
};
struct PipeObj : objc::ObjcObject {
    FileHandleObj* reader;
    FileHandleObj* writer;
};
objc::ObjcClass* g_cls_file_handle = nullptr;

void file_handle_dtor(objc::ObjcObject* o) {
    auto* fh = static_cast<FileHandleObj*>(o);
    if (fh->close_on_dealloc && fh->fd >= 0) ::close(fh->fd);
    fh->fd = -1;
}
FileHandleObj* file_handle_init(void* self, int fd, bool close_on_dealloc) {
    if (!self) return nullptr;
    auto* fh = static_cast<FileHandleObj*>(self);
    fh->fd = fd;
    fh->close_on_dealloc = close_on_dealloc;
    objc::set_object_dtor(fh, &file_handle_dtor);
    return fh;
}
FileHandleObj* new_file_handle(int fd, bool close_on_dealloc) {
    return file_handle_init(objc::alloc_object(g_cls_file_handle, sizeof(FileHandleObj)), fd, close_on_dealloc);
}
// Reads until `limit` bytes or end of file; `once` = return after the first read that got anything (availableData).
CFDataObj* file_handle_read(FileHandleObj* fh, size_t limit, bool once) {
    std::vector<uint8_t> out;
    if (fh && fh->fd >= 0) {
        uint8_t buf[65536];
        while (out.size() < limit) {
            const ssize_t got = ::read(fh->fd, buf, std::min(sizeof(buf), limit - out.size()));
            if (got < 0 && errno == EINTR) continue;
            if (got <= 0) break;
            out.insert(out.end(), buf, buf + got);
            if (once) break;
        }
    }
    return new_data(out.data(), out.size());
}

// --- NSURL resource values ---------------------------------------------------------------------------------------------
// Whether the file system holding `path` tells names apart by case: the path (or its nearest existing parent with a
// letter in its last component) is looked up again with that component's case flipped. The same file under the other
// spelling = case-insensitive (Android's shared storage, /sdcard, is).
bool path_case_sensitive(std::string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    for (int depth = 0; depth < 64 && path.size() > 1; ++depth) {
        struct stat a {};
        const size_t slash = path.rfind('/');
        const std::string leaf = path.substr(slash + 1);
        bool has_letter = false;
        std::string flipped = leaf;
        for (char& c : flipped) {
            if (std::isalpha(static_cast<unsigned char>(c))) {
                has_letter = true;
                c = std::isupper(static_cast<unsigned char>(c)) ? char(std::tolower(c)) : char(std::toupper(c));
            }
        }
        if (has_letter && ::stat(path.c_str(), &a) == 0) {
            struct stat b {};
            const std::string other = path.substr(0, slash + 1) + flipped;
            return !(::stat(other.c_str(), &b) == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino);
        }
        if (slash == std::string::npos || slash == 0) break;
        path.resize(slash);
    }
    return true;  // nothing to test against: what most Linux file systems are
}

bool is_bundle_dir(const std::string& path) {
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    std::string p = path;
    while (p.size() > 1 && p.back() == '/') p.pop_back();
    for (const char* ext : {".app", ".bundle", ".framework", ".plugin", ".kext"}) {
        const size_t n = std::strlen(ext);
        if (p.size() > n && strcasecmp(p.c_str() + p.size() - n, ext) == 0) return true;
    }
    return false;
}

// -[NSURL getResourceValue:forKey:error:] -> YES with *value, or NO with *value = nil (the error is not filled in).
bool url_resource_value(const std::string& raw_path, const std::string& key, void** value) {
    *value = nullptr;
    const std::string path = darwin::remap_darwin_path(raw_path.c_str());
    struct stat st {};
    const bool exists = ::stat(path.c_str(), &st) == 0;
    if (key == "NSURLVolumeSupportsCaseSensitiveNamesKey") {
        *value = path_case_sensitive(path) ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr;
        return true;
    }
    if (key == "NSURLIsUbiquitousItemKey") {
        const bool ub = exists && raw_path.find("Mobile Documents") != std::string::npos;
        *value = ub ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr;
        return true;
    }
    if (key == "NSURLUbiquitousItemDownloadingStatusKey") {
        *value = objc::autorelease_object(make_nsstring("NSURLUbiquitousItemDownloadingStatusCurrent"));
        return true;
    }
    if (key == "NSURLUbiquitousItemDownloadRequestedKey") {
        *value = g_cf_boolean_false_ptr;
        return true;
    }
    if (key == "NSURLUbiquitousItemDownloadingErrorKey") {
        *value = nullptr;
        return true;
    }
    if (!exists) return false;
    if (key == "NSURLIsDirectoryKey") { *value = S_ISDIR(st.st_mode) ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr; return true; }
    if (key == "NSURLIsRegularFileKey") { *value = S_ISREG(st.st_mode) ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr; return true; }
    if (key == "NSURLIsSymbolicLinkKey") { *value = g_cf_boolean_false_ptr; return true; }  // stat follows links
    if (key == "NSURLIsPackageKey") { *value = is_bundle_dir(path) ? g_cf_boolean_true_ptr : g_cf_boolean_false_ptr; return true; }
    if (key == "NSURLFileSizeKey" || key == "NSURLTotalFileSizeKey") {
        if (!S_ISREG(st.st_mode)) return true;  // nil value, YES: what Foundation answers for a folder
        *value = new_number(st.st_size, double(st.st_size), false);
        return true;
    }
    if (key == "NSURLNameKey") {
        const size_t slash = path.find_last_of('/');
        *value = make_nsstring(slash == std::string::npos ? path : path.substr(slash + 1));
        return true;
    }
    return false;
}

// NSAlert's texts and buttons (see register_appkit_files_and_images).
struct AlertInfo {
    std::string message;
    std::string informative;
    std::vector<std::string> buttons;
    int64_t style = 0;
};
std::mutex g_alerts_mtx;
std::unordered_map<void*, AlertInfo> g_alerts;
// The entry of one alert; the reference stays valid (unordered_map nodes do not move), alerts are used on one thread.
AlertInfo& alert_info(void* self) {
    std::lock_guard lock(g_alerts_mtx);
    return g_alerts[self];
}

void register_appkit_files_and_images(loader::SymbolResolver& resolver) {
    using objc::IMP;
    using objc::ObjcClass;
    using objc::ObjcObject;
    using objc::SEL;
    ObjcClass* nsobj = objc::lookup_class("NSObject");
    auto cls_or_new = [&](const char* name, size_t size) {
        ObjcClass* c = objc::lookup_class(name);
        if (!c) c = objc::register_class(name, nsobj, size);
        resolver.register_host_symbol(std::string("_OBJC_CLASS_$_") + name, c);
        resolver.register_host_symbol(std::string("_OBJC_METACLASS_$_") + name, c->isa);
        return c;
    };
#define M(cls, sel, ...) objc::register_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))
#define CM(cls, sel, ...) objc::register_class_method(cls, sel, reinterpret_cast<IMP>(__VA_ARGS__))

    // --- NSAlert ---
    // A game's own error box (SDL_ShowMessageBox -> SDLMessageBoxPresenter, Civilization VI 1.4.6 right before its
    // exit(0) in 0.2.71): up to 0.2.71 a placeholder class, so the text the game wanted to show was lost. The box is
    // not drawn on the phone; its texts and buttons go to the log, and -runModal answers the first button
    // (NSAlertFirstButtonReturn = 1000), the default a player pressing Return would pick.
    ObjcClass* alert = cls_or_new("NSAlert", sizeof(ObjcObject));
    M(alert, "setMessageText:", +[](void* self, SEL, void* s) { alert_info(self).message = cf_string_utf8(s); });
    M(alert, "setInformativeText:", +[](void* self, SEL, void* s) { alert_info(self).informative = cf_string_utf8(s); });
    M(alert, "messageText", +[](void* self, SEL) -> void* { return objc::autorelease_object(make_nsstring(alert_info(self).message)); });
    M(alert, "informativeText", +[](void* self, SEL) -> void* { return objc::autorelease_object(make_nsstring(alert_info(self).informative)); });
    M(alert, "setAlertStyle:", +[](void* self, SEL, int64_t style) { alert_info(self).style = style; });
    M(alert, "alertStyle", +[](void* self, SEL) -> int64_t { return alert_info(self).style; });
    M(alert, "addButtonWithTitle:", +[](void* self, SEL, void* title) -> void* {
        alert_info(self).buttons.push_back(cf_string_utf8(title));
        return nullptr;  // the NSButton is not made; callers that set its key equivalent message nil
    });
    M(alert, "setShowsHelp:", +[](void*, SEL, bool) {});
    M(alert, "setIcon:", +[](void*, SEL, void*) {});
    M(alert, "layout", +[](void*, SEL) {});
    M(alert, "window", +[](void*, SEL) -> void* { return nullptr; });
    M(alert, "runModal", +[](void* self, SEL) -> int64_t {
        AlertInfo a = alert_info(self);
        std::string buttons;
        for (const auto& b : a.buttons) buttons += (buttons.empty() ? "'" : ", '") + b + "'";
        MLR_LOGW(kTag, "NSAlert (style %lld, not shown on the phone): '%s' | '%s' | buttons: %s -> first button (1000)",
                 static_cast<long long>(a.style), a.message.c_str(), a.informative.c_str(),
                 buttons.empty() ? "none ('OK')" : buttons.c_str());
        return 1000;
    });
    // The texts live beside the object (keyed by its address, never erased: an alert or two per run); -init starts
    // them afresh, so a new alert at a reused address does not show an old one's texts.
    M(alert, "init", +[](void* self, SEL) -> void* {
        alert_info(self) = AlertInfo{};
        return self;
    });

    // --- NSBitmapImageRep ---
    ObjcClass* rep = cls_or_new("NSBitmapImageRep", sizeof(BitmapRepObj));
    g_cls_bitmap_rep = rep;
    M(rep, "initWithBitmapDataPlanes:pixelsWide:pixelsHigh:bitsPerSample:samplesPerPixel:hasAlpha:isPlanar:"
           "colorSpaceName:bitmapFormat:bytesPerRow:bitsPerPixel:", &bitmap_rep_init_planes);
    M(rep, "initWithBitmapDataPlanes:pixelsWide:pixelsHigh:bitsPerSample:samplesPerPixel:hasAlpha:isPlanar:"
           "colorSpaceName:bytesPerRow:bitsPerPixel:",
      +[](BitmapRepObj* self, SEL s, uint8_t** planes, int64_t w, int64_t h, int64_t bps, int64_t spp, bool alpha,
          bool planar, void* cs, int64_t bpr, int64_t bpp) -> void* {
          return bitmap_rep_init_planes(self, s, planes, w, h, bps, spp, alpha, planar, cs, 0, bpr, bpp);
      });
    M(rep, "initWithData:", +[](BitmapRepObj* self, SEL, CFDataObj* d) -> void* {
        if (!d) { if (self) objc::release_object(self); return nullptr; }
        return bitmap_rep_init_encoded(self, d->bytes.data(), d->bytes.size(), "-[NSBitmapImageRep initWithData:]");
    });
    CM(rep, "imageRepWithData:", +[](ObjcClass*, SEL, CFDataObj* d) -> void* {
        if (!d) return nullptr;
        BitmapRepObj* r = new_bitmap_rep_from(d->bytes.data(), d->bytes.size(), "+[NSBitmapImageRep imageRepWithData:]");
        return r ? objc::autorelease_object(r) : nullptr;
    });
    M(rep, "bitmapData", +[](BitmapRepObj* r, SEL) -> void* { return bitmap_rep_pixels(r); });
    M(rep, "pixelsWide", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->width) : 0; });
    M(rep, "pixelsHigh", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->height) : 0; });
    M(rep, "bytesPerRow", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->bytes_per_row) : 0; });
    M(rep, "bytesPerPlane", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->bytes_per_row * r->height) : 0; });
    M(rep, "numberOfPlanes", +[](BitmapRepObj*, SEL) -> int64_t { return 1; });
    M(rep, "isPlanar", +[](BitmapRepObj*, SEL) -> bool { return false; });
    M(rep, "bitsPerPixel", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->bits_per_pixel) : 0; });
    M(rep, "samplesPerPixel", +[](BitmapRepObj* r, SEL) -> int64_t { return r ? int64_t(r->samples_per_pixel) : 0; });
    M(rep, "bitsPerSample", +[](BitmapRepObj* r, SEL) -> int64_t {
        return (r && r->samples_per_pixel) ? int64_t(r->bits_per_pixel / r->samples_per_pixel) : 0;
    });
    M(rep, "hasAlpha", +[](BitmapRepObj* r, SEL) -> bool { return r && (r->samples_per_pixel == 2 || r->samples_per_pixel == 4); });
    M(rep, "size", +[](BitmapRepObj* r, SEL) -> NSSize { return r ? NSSize{double(r->width), double(r->height)} : NSSize{0.0, 0.0}; });
    M(rep, "setSize:", +[](BitmapRepObj*, SEL, NSSize) {});
    M(rep, "TIFFRepresentation", +[](BitmapRepObj* r, SEL) -> void* {
        // The encoded bytes the rep came from (not TIFF); -imageRepWithData: here reads them back.
        if (!r || !r->encoded) return nullptr;
        return objc::autorelease_object(new_data(r->encoded->data(), r->encoded->size()));
    });

    // --- NSImage ---
    if (ObjcClass* img = objc::lookup_class("NSImage")) {
        resolver.register_host_symbol("_OBJC_CLASS_$_NSImage", img);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSImage", img->isa);
        M(img, "initWithContentsOfFile:", +[](void* self, SEL, void* path) -> void* {
            return image_init_with_file(self, cf_string_utf8(path));
        });
        M(img, "initByReferencingFile:", +[](void* self, SEL, void* path) -> void* {
            return image_init_with_file(self, cf_string_utf8(path));
        });
        M(img, "initWithContentsOfURL:", +[](void* self, SEL, CFStringObj* url) -> void* {
            return image_init_with_file(self, url ? url->utf8 : std::string());
        });
        M(img, "initWithData:", +[](void* self, SEL, CFDataObj* d) -> void* {
            if (!d) { if (self) objc::release_object(static_cast<ObjcObject*>(self)); return nullptr; }
            return image_init_with_bytes(self, d->bytes.data(), d->bytes.size(), "NSData");
        });
        M(img, "size", +[](void* self, SEL) -> NSSize {
            std::lock_guard lock(g_images_mtx);
            auto it = g_images.find(self);
            return it == g_images.end() ? NSSize{0.0, 0.0} : it->second.size;
        });
        M(img, "setSize:", +[](void* self, SEL, NSSize s) {
            std::lock_guard lock(g_images_mtx);
            auto it = g_images.find(self);
            if (it != g_images.end()) it->second.size = s;
        });
        M(img, "isValid", +[](void* self, SEL) -> bool {
            std::lock_guard lock(g_images_mtx);
            return g_images.count(self) != 0;
        });
        M(img, "representations", +[](void* self, SEL) -> void* {
            auto* arr = new_array();
            std::lock_guard lock(g_images_mtx);
            auto it = g_images.find(self);
            // Arrays here do not retain their items (nsarr_*); the image keeps the rep alive.
            if (it != g_images.end() && it->second.rep) arr->items.push_back(it->second.rep);
            return objc::autorelease_object(arr);
        });
        M(img, "TIFFRepresentation", +[](void* self, SEL) -> void* {
            BitmapRepObj* r = nullptr;
            {
                std::lock_guard lock(g_images_mtx);
                auto it = g_images.find(self);
                if (it != g_images.end()) r = it->second.rep;
            }
            if (!r || !r->encoded) return nullptr;
            return objc::autorelease_object(new_data(r->encoded->data(), r->encoded->size()));
        });
    }

    // --- NSScreen ---
    if (g_cls_nsscreen) {
        struct NSEdgeInsets { double top, left, bottom, right; };
        // The game's surface is the whole screen: the launcher already keeps it clear of the camera cut-out.
        M(g_cls_nsscreen, "safeAreaInsets", +[](ObjcObject*, SEL) -> NSEdgeInsets { return NSEdgeInsets{0.0, 0.0, 0.0, 0.0}; });
        M(g_cls_nsscreen, "localizedName", +[](ObjcObject*, SEL) -> void* {
            static void* const s_name = make_nsstring("Built-in Display");
            return s_name;
        });
    }

    // --- NSWorkspace ---
    if (g_cls_nsworkspace) {
        resolver.register_host_symbol("_OBJC_CLASS_$_NSWorkspace", g_cls_nsworkspace);
        resolver.register_host_symbol("_OBJC_METACLASS_$_NSWorkspace", g_cls_nsworkspace->isa);
        CM(g_cls_nsworkspace, "sharedWorkspace", +[](ObjcClass* c, SEL) -> void* {
            static ObjcObject* const s_ws = objc::alloc_object(c, sizeof(ObjcObject));
            return s_ws;
        });
        // Its own centre on macOS; here the default centre (workspace notifications are never posted, and their
        // names are distinct from the others).
        M(g_cls_nsworkspace, "notificationCenter", +[](ObjcObject*, SEL) -> void* {
            return g_cls_nsnotification_center ? fw_msg(g_cls_nsnotification_center, "defaultCenter") : nullptr;
        });
        M(g_cls_nsworkspace, "isVoiceOverEnabled", +[](ObjcObject*, SEL) -> bool { return false; });
        M(g_cls_nsworkspace, "isSwitchControlEnabled", +[](ObjcObject*, SEL) -> bool { return false; });
        M(g_cls_nsworkspace, "accessibilityDisplayShouldReduceMotion", +[](ObjcObject*, SEL) -> bool { return false; });
        M(g_cls_nsworkspace, "isFilePackageAtPath:", +[](ObjcObject*, SEL, void* p) -> bool { return is_bundle_dir(cf_string_utf8(p)); });
        M(g_cls_nsworkspace, "fullPathForApplication:", +[](ObjcObject*, SEL, void* name) -> void* {
            MLR_LOGW(kTag, "-[NSWorkspace fullPathForApplication:'%s']: no other applications here (nil)",
                     cf_string_utf8(name).c_str());
            return nullptr;
        });
        M(g_cls_nsworkspace, "openURL:", +[](ObjcObject*, SEL, CFStringObj* url) -> bool {
            return open_url_on_host(url ? url->utf8 : std::string(), "openURL:");
        });
        // The completion handler (NSRunningApplication*, NSError*) is not called: no running application object exists.
        M(g_cls_nsworkspace, "openURL:configuration:completionHandler:", +[](ObjcObject*, SEL, CFStringObj* url, void*, void*) {
            open_url_on_host(url ? url->utf8 : std::string(), "openURL:configuration:completionHandler: ");
        });
        M(g_cls_nsworkspace, "selectFile:inFileViewerRootedAtPath:", +[](ObjcObject*, SEL, void* f, void*) -> bool {
            MLR_LOGW(kTag, "-[NSWorkspace selectFile:'%s' inFileViewerRootedAtPath:]: no file viewer (NO)", cf_string_utf8(f).c_str());
            return false;
        });
        // KVO on the workspace (Palworld, UE5: accessibility display options, front application): the observed values
        // never change here, so no observeValueForKeyPath: is ever due. Accepted and dropped.
        M(g_cls_nsworkspace, "addObserver:forKeyPath:options:context:", +[](ObjcObject*, SEL, void*, void* key, uint64_t, void*) {
            MLR_LOGI(kTag, "-[NSWorkspace addObserver:forKeyPath:'%s']: values never change here, no notifications",
                     cf_string_utf8(key).c_str());
        });
        M(g_cls_nsworkspace, "removeObserver:forKeyPath:", +[](ObjcObject*, SEL, void*, void*) {});
        M(g_cls_nsworkspace, "removeObserver:forKeyPath:context:", +[](ObjcObject*, SEL, void*, void*, void*) {});
    }

    // --- NSFileHandle / NSPipe ---
    ObjcClass* fhc = cls_or_new("NSFileHandle", sizeof(FileHandleObj));
    g_cls_file_handle = fhc;
    M(fhc, "initWithFileDescriptor:", +[](void* self, SEL, int fd) -> void* { return file_handle_init(self, fd, false); });
    M(fhc, "initWithFileDescriptor:closeOnDealloc:", +[](void* self, SEL, int fd, bool c) -> void* { return file_handle_init(self, fd, c); });
    for (const char* sel : {"fileHandleWithStandardInput", "fileHandleWithStandardOutput", "fileHandleWithStandardError"}) {
        CM(fhc, sel, +[](ObjcClass*, SEL s) -> void* {
            const std::string n = s ? s : "";  // SEL is the selector's name
            const int fd = n.find("Input") != std::string::npos ? 0 : n.find("Output") != std::string::npos ? 1 : 2;
            static FileHandleObj* s_std[3] = {};
            if (!s_std[fd]) s_std[fd] = new_file_handle(fd, false);
            return s_std[fd];
        });
    }
    CM(fhc, "fileHandleForReadingAtPath:", +[](ObjcClass*, SEL, void* p) -> void* {
        const int fd = open_for_file_handle(cf_string_utf8(p), O_RDONLY);
        return fd < 0 ? nullptr : objc::autorelease_object(new_file_handle(fd, true));
    });
    CM(fhc, "fileHandleForWritingAtPath:", +[](ObjcClass*, SEL, void* p) -> void* {
        const int fd = open_for_file_handle(cf_string_utf8(p), O_WRONLY);
        return fd < 0 ? nullptr : objc::autorelease_object(new_file_handle(fd, true));
    });
    CM(fhc, "fileHandleForUpdatingAtPath:", +[](ObjcClass*, SEL, void* p) -> void* {
        const int fd = open_for_file_handle(cf_string_utf8(p), O_RDWR);
        return fd < 0 ? nullptr : objc::autorelease_object(new_file_handle(fd, true));
    });
    M(fhc, "fileDescriptor", +[](FileHandleObj* fh, SEL) -> int { return fh ? fh->fd : -1; });
    M(fhc, "availableData", +[](FileHandleObj* fh, SEL) -> void* { return objc::autorelease_object(file_handle_read(fh, SIZE_MAX, true)); });
    M(fhc, "readDataToEndOfFile", +[](FileHandleObj* fh, SEL) -> void* { return objc::autorelease_object(file_handle_read(fh, SIZE_MAX, false)); });
    M(fhc, "readDataOfLength:", +[](FileHandleObj* fh, SEL, uint64_t n) -> void* { return objc::autorelease_object(file_handle_read(fh, n, false)); });
    M(fhc, "writeData:", +[](FileHandleObj* fh, SEL, CFDataObj* d) {
        if (!fh || fh->fd < 0 || !d) return;
        size_t off = 0;
        while (off < d->bytes.size()) {
            const ssize_t w = ::write(fh->fd, d->bytes.data() + off, d->bytes.size() - off);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) break;
            off += size_t(w);
        }
    });
    M(fhc, "closeFile", +[](FileHandleObj* fh, SEL) {
        if (fh && fh->fd >= 0) ::close(fh->fd);
        if (fh) fh->fd = -1;
    });
    M(fhc, "synchronizeFile", +[](FileHandleObj* fh, SEL) { if (fh && fh->fd >= 0) ::fsync(fh->fd); });
    M(fhc, "seekToEndOfFile", +[](FileHandleObj* fh, SEL) -> uint64_t {
        const off_t o = (fh && fh->fd >= 0) ? ::lseek(fh->fd, 0, SEEK_END) : -1;
        return o < 0 ? 0 : uint64_t(o);
    });
    M(fhc, "seekToFileOffset:", +[](FileHandleObj* fh, SEL, uint64_t o) { if (fh && fh->fd >= 0) ::lseek(fh->fd, off_t(o), SEEK_SET); });
    M(fhc, "offsetInFile", +[](FileHandleObj* fh, SEL) -> uint64_t {
        const off_t o = (fh && fh->fd >= 0) ? ::lseek(fh->fd, 0, SEEK_CUR) : -1;
        return o < 0 ? 0 : uint64_t(o);
    });
    M(fhc, "setReadabilityHandler:", +[](FileHandleObj* fh, SEL, void* block) {
        if (block) MLR_LOGW(kTag, "-[NSFileHandle setReadabilityHandler:] on fd %d: not supported, the handler is never called", fh ? fh->fd : -1);
    });

    ObjcClass* pipe_cls = cls_or_new("NSPipe", sizeof(PipeObj));
    auto pipe_init = +[](void* self, SEL) -> void* {
        if (!self) return nullptr;
        int fds[2] = {-1, -1};
        if (::pipe2(fds, O_CLOEXEC) != 0) {
            MLR_LOGW(kTag, "-[NSPipe init]: pipe2 failed (errno %d), nil", errno);
            objc::release_object(static_cast<ObjcObject*>(self));
            return nullptr;
        }
        auto* p = static_cast<PipeObj*>(self);
        p->reader = new_file_handle(fds[0], true);
        p->writer = new_file_handle(fds[1], true);
        objc::set_object_dtor(p, +[](ObjcObject* o) {
            auto* pp = static_cast<PipeObj*>(o);
            if (pp->reader) objc::release_object(pp->reader);
            if (pp->writer) objc::release_object(pp->writer);
            pp->reader = pp->writer = nullptr;
        });
        return p;
    };
    M(pipe_cls, "init", pipe_init);
    CM(pipe_cls, "pipe", +[](ObjcClass* c, SEL) -> void* {
        void* p = objc::alloc_object(c, sizeof(PipeObj));
        p = fw_msg(p, "init");
        return p ? objc::autorelease_object(static_cast<ObjcObject*>(p)) : nullptr;
    });
    M(pipe_cls, "fileHandleForReading", +[](PipeObj* p, SEL) -> void* { return p ? p->reader : nullptr; });
    M(pipe_cls, "fileHandleForWriting", +[](PipeObj* p, SEL) -> void* { return p ? p->writer : nullptr; });

    // --- NSURL resource values ---
    for (ObjcClass* uc : {g_cls_nsurl, g_cls_nsstring}) {
        if (!uc) continue;
        M(uc, "getResourceValue:forKey:error:", +[](CFStringObj* self, SEL, void** value, void* key, void** error) -> bool {
            if (error) *error = nullptr;
            void* v = nullptr;
            const std::string k = cf_string_utf8(key);
            const std::string path = self ? self->utf8 : std::string();
            const bool ok = url_resource_value(path, k, &v);
            if (value) *value = v;
            if (!ok) {
                log_once_appkit("-[NSURL getResourceValue:forKey:'" + k + "']", "not provided here (NO, value nil)");
            } else if (k == "NSURLVolumeSupportsCaseSensitiveNamesKey") {
                MLR_LOGI(kTag, "-[NSURL getResourceValue:forKey:NSURLVolumeSupportsCaseSensitiveNamesKey] '%s' -> %s",
                         path.c_str(), v == g_cf_boolean_true_ptr ? "YES" : "NO");
            }
            return ok;
        });
    }
#undef M
#undef CM
}
