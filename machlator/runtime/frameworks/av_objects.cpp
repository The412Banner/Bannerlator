#include "av_objects.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <list>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "../core/logger.hpp"
#include "frameworks_core.hpp"

extern "C" uint8_t darwin_dispatch_main_q[256];
extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags);
extern "C" void darwin_dispatch_async_f(void* queue, void* context, void (*fn)(void*));

namespace machlator::frameworks::av {
namespace {

constexpr const char* kTag = "MLR_AV";
using objc::ObjcClass;
using objc::ObjcObject;
using objc::SEL;

template <typename R = void*, typename... A>
R msg(const void* obj, const char* sel, A... args) {
    if (!obj) return R();
    return reinterpret_cast<R (*)(void*, SEL, A...)>(&objc::mlr_objc_msgSend)(const_cast<void*>(obj), objc::register_selector(sel), args...);
}
template <typename F>
void method(ObjcClass* c, const char* sel, F f) {
    objc::register_method(c, sel, reinterpret_cast<objc::IMP>(f));
}

ObjcClass* g_loader_cls = nullptr;
ObjcClass* g_request_cls = nullptr;
ObjcClass* g_info_cls = nullptr;
ObjcClass* g_data_cls = nullptr;
ObjcClass* g_tap_cls = nullptr;
ObjcClass* g_tex_cache_cls = nullptr;
ObjcClass* g_tex_cls = nullptr;

// --- AVAssetResourceLoader -------------------------------------------------------------------------------------------

// One loading request: what the delegate has answered so far.
struct Loading {
    std::mutex m;
    std::condition_variable cv;
    int64_t offset = 0;
    int64_t length = 0;
    std::vector<uint8_t> data;
    int64_t content_length = -1;
    std::string content_type;
    bool ranges = false;
    bool finished = false;
    bool failed = false;
    bool cancelled = false;
};
struct InfoRequestObj : ObjcObject {
    std::shared_ptr<Loading> st;
};
struct DataRequestObj : ObjcObject {
    std::shared_ptr<Loading> st;
};
struct LoadingRequestObj : ObjcObject {
    std::shared_ptr<Loading> st;
    ObjcObject* url_request = nullptr;
    ObjcObject* info = nullptr;
    ObjcObject* data = nullptr;
    ~LoadingRequestObj() {
        for (ObjcObject* o : {url_request, info, data}) {
            if (o) objc::release_object(o);
        }
    }
};

class ResourceReader;
struct LoaderObj : ObjcObject {
    std::shared_ptr<ResourceReader> reader;
};

// The bytes of one asset, asked of the delegate in blocks of 1 MiB and kept while recently used (the extractor reads a
// few bytes at a time, and the picture and sound tracks from two places).
class ResourceReader : public ByteSource {
public:
    explicit ResourceReader(ObjcObject* url) : url_(url) {
        if (url_) objc::retain_object(url_);
    }
    ~ResourceReader() override {
        objc::weak_store(&delegate_, nullptr);
        objc::weak_store(&loader_, nullptr);
        if (url_) objc::release_object(url_);
    }
    void set_loader(ObjcObject* loader) { objc::weak_store(&loader_, loader); }
    void set_delegate(void* delegate, void* queue) {
        std::lock_guard<std::mutex> lk(delegate_mu_);
        objc::weak_store(&delegate_, delegate);
        queue_ = queue;
    }
    void* delegate() { return objc::weak_load_retained(&delegate_); }  // +1
    void* queue() {
        std::lock_guard<std::mutex> lk(delegate_mu_);
        return queue_;
    }

    int64_t size(const std::atomic<bool>* stop) override {
        std::lock_guard<std::mutex> lk(fetch_mu_);
        if (size_ >= 0) return size_;
        // As AVFoundation begins: the first two bytes together with the content information.
        const auto st = run(0, 2, true, stop);
        std::lock_guard<std::mutex> sl(st->m);
        if (st->failed || st->content_length < 0) {
            if (!st->cancelled) MLR_LOGE(kTag, "resource loader: the delegate gave no content length (%s)", st->failed ? "failed" : "not set");
            return -1;
        }
        size_ = st->content_length;
        MLR_LOGI(kTag, "resource loader: %lld bytes, type '%s'", static_cast<long long>(size_), st->content_type.c_str());
        return size_;
    }

    int64_t read_at(int64_t offset, void* buf, size_t n, const std::atomic<bool>* stop) override {
        const int64_t total = size(stop);
        if (total < 0 || offset < 0) return -1;
        if (offset >= total) return 0;
        n = static_cast<size_t>(std::min<int64_t>(static_cast<int64_t>(n), total - offset));
        size_t done = 0;
        while (done < n) {
            const int64_t at = offset + static_cast<int64_t>(done);
            const std::shared_ptr<std::vector<uint8_t>> b = block(at / kBlock, total, stop);
            if (!b) return done ? static_cast<int64_t>(done) : -1;
            const auto in = static_cast<size_t>(at % kBlock);
            const size_t take = std::min(n - done, b->size() - in);
            std::memcpy(static_cast<uint8_t*>(buf) + done, b->data() + in, take);
            done += take;
        }
        return static_cast<int64_t>(done);
    }

private:
    static constexpr int64_t kBlock = 1 << 20;
    static constexpr size_t kBlocksKept = 8;

    std::shared_ptr<std::vector<uint8_t>> block(int64_t index, int64_t total, const std::atomic<bool>* stop) {
        std::lock_guard<std::mutex> lk(fetch_mu_);
        for (auto it = blocks_.begin(); it != blocks_.end(); ++it) {
            if (it->first != index) continue;
            blocks_.splice(blocks_.begin(), blocks_, it);
            return blocks_.front().second;
        }
        const int64_t from = index * kBlock;
        const int64_t want = std::min(kBlock, total - from);
        auto b = std::make_shared<std::vector<uint8_t>>();
        b->reserve(static_cast<size_t>(want));
        // A delegate may finish a request before all of it is answered; the rest is asked for again.
        while (static_cast<int64_t>(b->size()) < want) {
            const auto have = static_cast<int64_t>(b->size());
            const auto st = run(from + have, want - have, false, stop);
            std::lock_guard<std::mutex> sl(st->m);
            const auto got = std::min<int64_t>(static_cast<int64_t>(st->data.size()), want - have);
            b->insert(b->end(), st->data.begin(), st->data.begin() + got);
            if (got == 0) {
                if (!st->cancelled) {
                    MLR_LOGE(kTag, "resource loader: no bytes at %lld of %lld (%s)", static_cast<long long>(from + have),
                             static_cast<long long>(total), st->failed ? "the delegate failed the request" : "finished empty");
                }
                return nullptr;
            }
        }
        blocks_.emplace_front(index, b);
        if (blocks_.size() > kBlocksKept) blocks_.pop_back();
        return b;
    }

    // Sends one request to the delegate on its queue and waits for the answer.
    std::shared_ptr<Loading> run(int64_t offset, int64_t length, bool want_info, const std::atomic<bool>* stop) {
        auto st = std::make_shared<Loading>();
        st->offset = offset;
        st->length = length;
        auto* del = static_cast<ObjcObject*>(delegate());
        if (!del) {
            st->failed = st->finished = true;
            MLR_LOGE(kTag, "resource loader: the asset's URL needs a delegate and there is none");
            return st;
        }
        const objc::AutoreleasePoolScope pool;
        auto* req = objc::make_object<LoadingRequestObj>(g_request_cls);
        req->st = st;
        req->url_request = static_cast<ObjcObject*>(msg(objc::lookup_class("NSMutableURLRequest"), "requestWithURL:", static_cast<void*>(url_)));
        if (req->url_request) objc::retain_object(req->url_request);
        auto* data = objc::make_object<DataRequestObj>(g_data_cls);
        data->st = st;
        req->data = data;
        if (want_info) {
            auto* info = objc::make_object<InfoRequestObj>(g_info_cls);
            info->st = st;
            req->info = info;
        }
        struct Call {
            ObjcObject *delegate, *loader, *request;
            std::shared_ptr<Loading> st;
            bool cancel;
            ~Call() {
                for (ObjcObject* o : {delegate, loader, request}) {
                    if (o) objc::release_object(o);
                }
            }
        };
        static void (*const deliver)(void*) = +[](void* p) {
            std::unique_ptr<Call> c(static_cast<Call*>(p));
            const objc::AutoreleasePoolScope inner;
            void* const loader = c->loader;
            void* const request = c->request;
            if (c->cancel) {
                constexpr const char* kSel = "resourceLoader:didCancelLoadingRequest:";
                if (msg<bool>(c->delegate, "respondsToSelector:", objc::register_selector(kSel))) msg<void>(c->delegate, kSel, loader, request);
                return;
            }
            const bool will = msg<bool>(c->delegate, "resourceLoader:shouldWaitForLoadingOfRequestedResource:", loader, request);
            if (will) return;
            std::lock_guard<std::mutex> lk(c->st->m);
            if (!c->st->finished) c->st->failed = c->st->finished = true;
            c->st->cv.notify_all();
        };
        void* const q = queue() ? queue() : darwin_dispatch_get_global_queue(0, 0);
        auto* loader = static_cast<ObjcObject*>(objc::weak_load_retained(&loader_));
        objc::retain_object(del);
        if (loader) objc::retain_object(loader);
        objc::retain_object(req);
        darwin_dispatch_async_f(q, new Call{del, loader, req, st, false}, deliver);

        bool cancel = false;
        {
            std::unique_lock<std::mutex> lk(st->m);
            size_t seen = 0;
            auto last = std::chrono::steady_clock::now();
            while (!st->finished && !(!want_info && static_cast<int64_t>(st->data.size()) >= length)) {
                st->cv.wait_for(lk, std::chrono::milliseconds(20));
                const auto now = std::chrono::steady_clock::now();
                if (st->data.size() != seen) {
                    seen = st->data.size();
                    last = now;
                }
                const bool late = now - last > std::chrono::seconds(15);
                if (late) {
                    MLR_LOGE(kTag, "resource loader: no answer for %lld bytes at %lld in 15 s%s", static_cast<long long>(length),
                             static_cast<long long>(offset), q == darwin_dispatch_main_q ? " (the delegate's queue is the main one)" : "");
                }
                if (late || (stop && stop->load(std::memory_order_acquire))) {
                    cancel = st->cancelled = true;
                    if (late) st->failed = true;
                    break;
                }
            }
        }
        if (cancel) {
            darwin_dispatch_async_f(q, new Call{del, loader, req, st, true}, deliver);  // takes the three references
        } else {
            objc::release_object(del);
            if (loader) objc::release_object(loader);
            objc::release_object(req);
        }
        return st;
    }

    ObjcObject* const url_;
    std::mutex delegate_mu_;
    void* delegate_ = nullptr;  // weak
    void* loader_ = nullptr;    // weak
    void* queue_ = nullptr;     // dispatch queues live for the whole run
    std::mutex fetch_mu_;
    int64_t size_ = -1;
    std::list<std::pair<int64_t, std::shared_ptr<std::vector<uint8_t>>>> blocks_;
};

void finish(const std::shared_ptr<Loading>& st, bool failed) {
    std::lock_guard<std::mutex> lk(st->m);
    if (st->finished) return;
    st->finished = true;
    st->failed = failed;
    st->cv.notify_all();
}

void register_loader_classes(ObjcClass* nsobj) {
    g_loader_cls = objc::register_class("AVAssetResourceLoader", nsobj, sizeof(LoaderObj));
    g_request_cls = objc::register_class("AVAssetResourceLoadingRequest", nsobj, sizeof(LoadingRequestObj));
    g_info_cls = objc::register_class("AVAssetResourceLoadingContentInformationRequest", nsobj, sizeof(InfoRequestObj));
    g_data_cls = objc::register_class("AVAssetResourceLoadingDataRequest", nsobj, sizeof(DataRequestObj));

    method(g_loader_cls, "setDelegate:queue:", +[](LoaderObj* l, SEL, void* delegate, void* queue) {
        MLR_LOGI(kTag, "AVAssetResourceLoader: delegate %s", delegate ? "set" : "removed");
        l->reader->set_delegate(delegate, queue);
    });
    method(g_loader_cls, "delegate", +[](LoaderObj* l, SEL) -> void* {
        auto* d = static_cast<ObjcObject*>(l->reader->delegate());
        return d ? objc::autorelease_object(d) : nullptr;
    });
    method(g_loader_cls, "delegateQueue", +[](LoaderObj* l, SEL) -> void* { return l->reader->queue(); });

    method(g_request_cls, "request", +[](LoadingRequestObj* r, SEL) -> void* { return r->url_request; });
    method(g_request_cls, "contentInformationRequest", +[](LoadingRequestObj* r, SEL) -> void* { return r->info; });
    method(g_request_cls, "dataRequest", +[](LoadingRequestObj* r, SEL) -> void* { return r->data; });
    method(g_request_cls, "isCancelled", +[](LoadingRequestObj* r, SEL) -> bool {
        std::lock_guard<std::mutex> lk(r->st->m);
        return r->st->cancelled;
    });
    method(g_request_cls, "isFinished", +[](LoadingRequestObj* r, SEL) -> bool {
        std::lock_guard<std::mutex> lk(r->st->m);
        return r->st->finished;
    });
    method(g_request_cls, "finishLoading", +[](LoadingRequestObj* r, SEL) { finish(r->st, false); });
    method(g_request_cls, "finishLoadingWithError:", +[](LoadingRequestObj* r, SEL, void* error) {
        if (error) MLR_LOGE(kTag, "resource loader: the delegate answered %s", cf_string_utf8(msg(error, "localizedDescription")).c_str());
        finish(r->st, true);
    });

    method(g_info_cls, "setContentType:", +[](InfoRequestObj* r, SEL, void* t) {
        std::lock_guard<std::mutex> lk(r->st->m);
        r->st->content_type = t ? cf_string_utf8(t) : std::string();
    });
    method(g_info_cls, "contentType", +[](InfoRequestObj* r, SEL) -> void* {
        std::lock_guard<std::mutex> lk(r->st->m);
        return r->st->content_type.empty() ? nullptr : cf_make_string(r->st->content_type);
    });
    method(g_info_cls, "setContentLength:", +[](InfoRequestObj* r, SEL, int64_t n) {
        std::lock_guard<std::mutex> lk(r->st->m);
        r->st->content_length = n;
    });
    method(g_info_cls, "contentLength", +[](InfoRequestObj* r, SEL) -> int64_t {
        std::lock_guard<std::mutex> lk(r->st->m);
        return std::max<int64_t>(0, r->st->content_length);
    });
    method(g_info_cls, "setByteRangeAccessSupported:", +[](InfoRequestObj* r, SEL, bool on) {
        std::lock_guard<std::mutex> lk(r->st->m);
        r->st->ranges = on;
    });
    method(g_info_cls, "isByteRangeAccessSupported", +[](InfoRequestObj* r, SEL) -> bool {
        std::lock_guard<std::mutex> lk(r->st->m);
        return r->st->ranges;
    });

    method(g_data_cls, "requestedOffset", +[](DataRequestObj* r, SEL) -> int64_t { return r->st->offset; });
    method(g_data_cls, "requestedLength", +[](DataRequestObj* r, SEL) -> int64_t { return r->st->length; });
    method(g_data_cls, "currentOffset", +[](DataRequestObj* r, SEL) -> int64_t {
        std::lock_guard<std::mutex> lk(r->st->m);
        return r->st->offset + static_cast<int64_t>(r->st->data.size());
    });
    method(g_data_cls, "requestsAllDataToEndOfResource", +[](DataRequestObj*, SEL) -> bool { return false; });
    method(g_data_cls, "respondWithData:", +[](DataRequestObj* r, SEL, void* data) {
        const auto* bytes = msg<const uint8_t*>(data, "bytes");
        const auto n = msg<size_t>(data, "length");
        if (!bytes || !n) return;
        std::lock_guard<std::mutex> lk(r->st->m);
        r->st->data.insert(r->st->data.end(), bytes, bytes + n);
        r->st->cv.notify_all();
    });
}

// --- MTAudioProcessingTap --------------------------------------------------------------------------------------------

struct CMTimeT {
    int64_t value;
    int32_t timescale;
    uint32_t flags;
    int64_t epoch;
};
struct BufferT {  // AudioBuffer
    uint32_t channels;
    uint32_t bytes;
    void* data;
};
struct BufferListT {  // AudioBufferList
    uint32_t count;
    BufferT buffers[1];
};
#pragma pack(push, 4)
struct TapCallbacks {  // MTAudioProcessingTapCallbacks, packed to 4 bytes in the SDK
    int32_t version;
    void* client_info;
    void (*init)(void* tap, void* client_info, void** storage);
    void (*finalize)(void* tap);
    void (*prepare)(void* tap, int64_t max_frames, const AudioStreamDescription* format);
    void (*unprepare)(void* tap);
    void (*process)(void* tap, int64_t frames, uint32_t flags, BufferListT* list, int64_t* frames_out, uint32_t* flags_out);
};
#pragma pack(pop)
static_assert(sizeof(TapCallbacks) == 0x34);
constexpr uint32_t kTapStartOfStream = 1u << 8;

struct TapObj : ObjcObject {
    TapCallbacks cb{};
    void* storage = nullptr;
    // The sound being processed (one buffer per channel), valid inside `process`.
    std::vector<std::vector<float>> planes;
    int64_t frames = 0;
    int64_t time_us = 0, duration_us = 0;
    uint32_t flags = 0;
    ~TapObj() {
        if (cb.finalize) cb.finalize(this);
    }
};
TapObj* as_tap(void* tap) {
    auto* o = static_cast<ObjcObject*>(tap);
    return o && g_tap_cls && o->isa == g_tap_cls ? static_cast<TapObj*>(o) : nullptr;
}

class PlaybackTap : public AudioTap {
public:
    explicit PlaybackTap(TapObj* t) : t_(t) { objc::retain_object(t_); }
    ~PlaybackTap() override { objc::release_object(t_); }
    void prepare(double rate, int channels, int max_frames) override {
        AudioStreamDescription d{};  // what AVFoundation hands a tap: 32-bit float, one buffer per channel
        d.sample_rate = rate;
        d.format_id = 0x6c70636d;                // 'lpcm'
        d.format_flags = 1u | 8u | (1u << 5);    // float, packed, non-interleaved
        d.bytes_per_packet = d.bytes_per_frame = 4;
        d.frames_per_packet = 1;
        d.channels = static_cast<uint32_t>(channels);
        d.bits = 32;
        MLR_LOGI(kTag, "movie: sound goes through the game's processing tap (%.0f Hz, %d channel(s))", rate, channels);
        const objc::AutoreleasePoolScope pool;
        if (t_->cb.prepare) t_->cb.prepare(t_, max_frames, &d);
    }
    void unprepare() override {
        const objc::AutoreleasePoolScope pool;
        if (t_->cb.unprepare) t_->cb.unprepare(t_);
    }
    void process(float* samples, int frames, int channels, int64_t time_us, int64_t duration_us, bool start) override {
        if (!t_->cb.process || frames <= 0 || channels <= 0) return;
        const auto nch = static_cast<size_t>(channels), n = static_cast<size_t>(frames);
        t_->planes.resize(nch);
        out_.resize(nch);
        for (size_t c = 0; c < nch; ++c) {
            t_->planes[c].resize(n);
            out_[c].assign(n, 0.0f);
            for (size_t f = 0; f < n; ++f) t_->planes[c][f] = samples[f * nch + c];
        }
        t_->frames = frames;
        t_->time_us = time_us;
        t_->duration_us = duration_us;
        t_->flags = start ? kTapStartOfStream : 0;
        list_.assign(sizeof(BufferListT) + sizeof(BufferT) * nch, 0);
        auto* list = reinterpret_cast<BufferListT*>(list_.data());
        list->count = static_cast<uint32_t>(channels);
        for (size_t c = 0; c < nch; ++c) list->buffers[c] = BufferT{1, static_cast<uint32_t>(n * 4), out_[c].data()};
        int64_t got = 0;
        uint32_t flags_out = 0;
        {
            const objc::AutoreleasePoolScope pool;
            t_->cb.process(t_, frames, t_->flags, list, &got, &flags_out);
        }
        t_->frames = 0;
        // What the tap left in the buffers is played; a buffer it emptied (or frames it did not give) is silence.
        for (size_t c = 0; c < nch; ++c) {
            const auto* p = static_cast<const float*>(list->buffers[c].data);
            const size_t have = p ? std::min<size_t>({n, static_cast<size_t>(std::max<int64_t>(0, got)), list->buffers[c].bytes / 4u}) : 0;
            for (size_t f = 0; f < n; ++f) samples[f * nch + c] = f < have ? p[f] : 0.0f;
        }
    }

private:
    TapObj* const t_;
    std::vector<std::vector<float>> out_;
    std::vector<uint8_t> list_;
};

// --- CVMetalTextureCache ---------------------------------------------------------------------------------------------

// Textures whose CVMetalTexture is gone, used again for the next pictures of the same size. A game keeps a
// CVMetalTexture until the GPU is done with its texture (CoreVideo's rule), so a free one is idle.
struct TexturePool {
    struct Entry {
        ObjcObject* texture;
        uint64_t format;
        size_t width, height;
    };
    std::mutex m;
    std::vector<Entry> idle;
    ~TexturePool() {
        for (const Entry& e : idle) objc::release_object(e.texture);
    }
};
struct TextureCacheObj : ObjcObject {
    ObjcObject* device = nullptr;
    std::shared_ptr<TexturePool> pool = std::make_shared<TexturePool>();
    ~TextureCacheObj() {
        if (device) objc::release_object(device);
    }
};
struct CvTextureObj : ObjcObject {
    TexturePool::Entry e{};
    std::shared_ptr<TexturePool> pool;
    ~CvTextureObj() {
        if (!e.texture) return;
        {
            std::lock_guard<std::mutex> lk(pool->m);
            if (pool->idle.size() < 4) {
                pool->idle.push_back(e);
                return;
            }
        }
        objc::release_object(e.texture);
    }
};

}  // namespace

void register_av_object_classes(ObjcClass* nsobject_class) {
    register_loader_classes(nsobject_class);
    g_tap_cls = objc::register_class("__MTAudioProcessingTap", nsobject_class, sizeof(TapObj));
    g_tex_cache_cls = objc::register_class("__CVMetalTextureCache", nsobject_class, sizeof(TextureCacheObj));
    g_tex_cls = objc::register_class("__CVMetalTexture", nsobject_class, sizeof(CvTextureObj));
}

ObjcObject* make_resource_loader(ObjcObject* url) {
    auto* l = objc::make_object<LoaderObj>(g_loader_cls);
    l->reader = std::make_shared<ResourceReader>(url);
    l->reader->set_loader(l);
    return l;
}

std::shared_ptr<ByteSource> resource_loader_bytes(ObjcObject* loader) {
    return loader && loader->isa == g_loader_cls ? static_cast<LoaderObj*>(loader)->reader : nullptr;
}

int32_t audio_tap_create(void*, const void* callbacks, uint32_t flags, void** out) {
    if (!out) return -50;  // paramErr
    *out = nullptr;
    if (!callbacks || !g_tap_cls) return -50;
    auto* t = objc::make_object<TapObj>(g_tap_cls);
    std::memcpy(&t->cb, callbacks, sizeof(TapCallbacks));
    if (t->cb.init) t->cb.init(t, t->cb.client_info, &t->storage);
    MLR_LOGI(kTag, "MTAudioProcessingTapCreate: tap %p (%s)", static_cast<void*>(t), (flags & 1) ? "before the mix" : "after the mix");
    *out = t;
    return 0;
}

void* audio_tap_storage(void* tap) {
    TapObj* t = as_tap(tap);
    return t ? t->storage : nullptr;
}

int32_t audio_tap_source_audio(void* tap, int64_t frames, void* buffer_list, uint32_t* flags_out, void* time_range_out,
                               int64_t* frames_out) {
    TapObj* t = as_tap(tap);
    auto* list = static_cast<BufferListT*>(buffer_list);
    if (frames_out) *frames_out = 0;
    if (!t || !list || t->frames <= 0) return -12780;  // kMTAudioProcessingTapInvalidArgumentErr: outside `process`
    const int64_t n = std::min(frames, t->frames);
    for (uint32_t i = 0; i < list->count; ++i) {
        BufferT& b = list->buffers[i];
        const bool have = i < t->planes.size();
        if (!b.data) {
            b.data = have ? t->planes[i].data() : nullptr;
        } else if (have) {
            std::memcpy(b.data, t->planes[i].data(), static_cast<size_t>(n) * 4);
        } else {
            std::memset(b.data, 0, static_cast<size_t>(n) * 4);
        }
        b.channels = 1;
        b.bytes = static_cast<uint32_t>(n * 4);
    }
    if (flags_out) *flags_out = t->flags;
    if (time_range_out) {
        auto* r = static_cast<CMTimeT*>(time_range_out);
        r[0] = CMTimeT{t->time_us, 1000000, 1, 0};
        r[1] = CMTimeT{t->duration_us, 1000000, 1, 0};
    }
    if (frames_out) *frames_out = n;
    return 0;
}

std::shared_ptr<AudioTap> audio_tap_for_playback(void* tap) {
    TapObj* t = as_tap(tap);
    return t ? std::make_shared<PlaybackTap>(t) : nullptr;
}

int32_t metal_texture_cache_create(void*, void*, void* device, void*, void** out) {
    if (!out) return -6661;  // kCVReturnInvalidArgument
    *out = nullptr;
    if (!device || !g_tex_cache_cls) return -6661;
    auto* c = objc::make_object<TextureCacheObj>(g_tex_cache_cls);
    c->device = static_cast<ObjcObject*>(device);
    objc::retain_object(c->device);
    MLR_LOGI(kTag, "CVMetalTextureCacheCreate: cache %p", static_cast<void*>(c));
    *out = c;
    return 0;
}

int32_t metal_texture_from_image(void*, void* cache, void* image, void*, uint64_t pixel_format, size_t width,
                                 size_t height, size_t plane, void** out) {
    if (!out) return -6661;
    *out = nullptr;
    auto* c = static_cast<TextureCacheObj*>(cache);
    PixelBufferView v;
    if (!c || c->isa != g_tex_cache_cls || !pixel_buffer_view(image, &v) || plane > 1 || (plane == 1 && v.planes != 2)) return -6661;
    // MTLPixelFormatBGRA8Unorm (80) / _sRGB (81), R8Unorm (10) and RG8Unorm (30) for the planes.
    const bool fits = v.planes == 0 ? (pixel_format == 80 || pixel_format == 81) : pixel_format == (plane == 0 ? 10u : 30u);
    if (!fits) {
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGE(kTag, "CVMetalTextureCacheCreateTextureFromImage: MTLPixelFormat %llu does not fit plane %zu of a '%c%c%c%c' buffer",
                     static_cast<unsigned long long>(pixel_format), plane, char(v.format >> 24), char(v.format >> 16), char(v.format >> 8), char(v.format));
        }
        return -6680;  // kCVReturnInvalidPixelFormat
    }
    if (!width || !height || width > static_cast<size_t>(v.plane_width[plane]) || height > static_cast<size_t>(v.plane_height[plane])) return -6681;  // kCVReturnInvalidSize

    TexturePool::Entry e{nullptr, pixel_format, width, height};
    {
        std::lock_guard<std::mutex> lk(c->pool->m);
        auto& idle = c->pool->idle;
        for (auto it = idle.begin(); it != idle.end(); ++it) {
            if (it->format != pixel_format || it->width != width || it->height != height) continue;
            e = *it;
            idle.erase(it);
            break;
        }
    }
    if (!e.texture) {
        const objc::AutoreleasePoolScope pool;
        void* d = msg(objc::lookup_class("MTLTextureDescriptor"), "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", pixel_format,
                      static_cast<uint64_t>(width), static_cast<uint64_t>(height), false);
        msg<void>(d, "setUsage:", uint64_t{1});  // MTLTextureUsageShaderRead
        e.texture = static_cast<ObjcObject*>(msg(c->device, "newTextureWithDescriptor:", d));
        if (!e.texture) return -6662;  // kCVReturnAllocationFailed
        static std::atomic<int> s_logged{0};
        if (s_logged.fetch_add(1, std::memory_order_relaxed) < 4) {
            MLR_LOGI(kTag, "CVMetalTexture: %zux%zu, MTLPixelFormat %llu", width, height, static_cast<unsigned long long>(pixel_format));
        }
    }
    struct Region {  // MTLRegion
        uint64_t x, y, z, w, h, d;
    };
    msg<void>(e.texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", Region{0, 0, 0, width, height, 1}, uint64_t{0},
              static_cast<const void*>(v.base[plane]), static_cast<uint64_t>(v.stride[plane]));
    auto* t = objc::make_object<CvTextureObj>(g_tex_cls);
    t->e = e;
    t->pool = c->pool;
    *out = t;
    return 0;
}

void* metal_texture_of(void* cv_texture) {
    auto* t = static_cast<CvTextureObj*>(cv_texture);
    return t && t->isa == g_tex_cls ? t->e.texture : nullptr;
}

// CoreVideo drops what nobody uses here. The few idle textures are the next pictures' (games flush before each one).
void metal_texture_cache_flush(void*, uint64_t) {}

}  // namespace machlator::frameworks::av
