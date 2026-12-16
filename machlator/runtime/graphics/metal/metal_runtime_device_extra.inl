// Part of metal_runtime.cpp: the rest of MTLDevice that MoltenVK and engines of their own ask for. Included there after
// the argument encoder part: it is not a translation unit of its own.
//
// Found with Path of Exile (0.3.81 log 075751: Vulkan through a MoltenVK linked into the game), from the imports the
// runtime did not have and from what MoltenVK sends to a device:
//  - the asynchronous compile calls (...completionHandler:). Without them the handler never ran, and MoltenVK waits for
//    it without a limit;
//  - argument encoders made from a list of MTLArgumentDescriptor instead of a function;
//  - the clock pair of -sampleTimestamps:gpuTimestamp:, "no counters here" for the counter API, the plain descriptor
//    classes and the CALayer properties MoltenVK reads off its surface.
namespace devextra {

extern "C" void* darwin_dispatch_get_global_queue(long identifier, unsigned long flags);

// --- Completion handlers ---------------------------------------------------------------------------------------------
// The work is done on the calling thread; the handler runs on a global queue, never inside the call: the caller may hold
// a lock that the handler takes (MoltenVK's MVKMetalCompiler does), and with Metal it runs on another thread as well.
struct Handler {
    void* block;    // a copy
    void* object;   // +1, released after the handler
    void* error;    // retained
    bool reflection;  // ^(object, reflection, error) instead of ^(object, error)
};
void run_handler(void* raw) {
    auto* h = static_cast<Handler*>(raw);
    struct Block {
        void* isa;
        int32_t flags, reserved;
        void* invoke;
    };
    {
        objc::AutoreleasePoolScope pool;
        void* fn = static_cast<Block*>(h->block)->invoke;
        if (h->reflection) {
            reinterpret_cast<void (*)(void*, void*, void*, void*)>(fn)(h->block, h->object, nullptr, h->error);
        } else {
            reinterpret_cast<void (*)(void*, void*, void*)>(fn)(h->block, h->object, h->error);
        }
    }
    darwin_Block_release(h->block);
    if (h->object) objc::release_object(static_cast<objc::ObjcObject*>(h->object));
    if (h->error) objc::release_object(static_cast<objc::ObjcObject*>(h->error));
    delete h;
}
void call_handler(void* block, void* object, void* error, bool reflection, const char* what) {
    if (!object && !error) error = make_ns_error("MTLLibraryErrorDomain", 3 /* compile failure */, std::string(what) + " failed");
    if (!block) {
        if (object) objc::release_object(static_cast<objc::ObjcObject*>(object));
        return;
    }
    if (error) objc::retain_object(static_cast<objc::ObjcObject*>(error));
    darwin_dispatch_async_f(darwin_dispatch_get_global_queue(0, 0),
                            new Handler{darwin_Block_copy(block), object, error, reflection}, &run_handler);
}
// The synchronous method of the same name, through the method table: what it does is the same work.
template <typename... A>
void* send(void* self, const char* sel, A... args) {
    return reinterpret_cast<void* (*)(void*, objc::SEL, A...)>(&objc::mlr_objc_msgSend)(self, objc::register_selector(sel), args...);
}

void register_completion_handlers() {
    using objc::IMP;
    using objc::SEL;
    objc::register_method(g_cls_device, "newLibraryWithSource:options:completionHandler:",
        reinterpret_cast<IMP>(+[](void* dev, SEL, void* src, void* opts, void* block) {
            void* err = nullptr;
            void* lib = send(dev, "newLibraryWithSource:options:error:", src, opts, &err);
            call_handler(block, lib, err, false, "newLibraryWithSource");
        }));
    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:completionHandler:",
        reinterpret_cast<IMP>(+[](void* dev, SEL, void* desc, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newRenderPipelineStateWithDescriptor:error:", desc, &err);
            call_handler(block, pso, err, false, "newRenderPipelineState");
        }));
    objc::register_method(g_cls_device, "newRenderPipelineStateWithDescriptor:options:completionHandler:",
        reinterpret_cast<IMP>(+[](void* dev, SEL, void* desc, uint64_t, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newRenderPipelineStateWithDescriptor:error:", desc, &err);
            call_handler(block, pso, err, true, "newRenderPipelineState");
        }));
    objc::register_method(g_cls_device, "newComputePipelineStateWithFunction:completionHandler:",
        reinterpret_cast<IMP>(+[](void* dev, SEL, void* fn, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newComputePipelineStateWithFunction:error:", fn, &err);
            call_handler(block, pso, err, false, "newComputePipelineState");
        }));
    objc::register_method(g_cls_device, "newComputePipelineStateWithDescriptor:options:completionHandler:",
        reinterpret_cast<IMP>(+[](void* dev, SEL, void* desc, uint64_t opts, void* block) {
            void* err = nullptr;
            void* pso = send(dev, "newComputePipelineStateWithDescriptor:options:reflection:error:", desc, opts,
                             static_cast<void**>(nullptr), &err);
            call_handler(block, pso, err, true, "newComputePipelineState");
        }));
    // Over the one of rt::register_classes, which runs the handler inside the call (see above).
    objc::register_method(g_cls_library, "newFunctionWithName:constantValues:completionHandler:",
        reinterpret_cast<IMP>(+[](void* lib, SEL, void* name, void* values, void* block) {
            void* err = nullptr;
            void* fn = send(lib, "newFunctionWithName:constantValues:error:", name, values, &err);
            call_handler(block, fn, err, false, "newFunctionWithName");
        }));
}

// --- MTLArgumentDescriptor / newArgumentEncoderWithArguments: ----------------------------------------------------------
struct ArgumentDesc : objc::ObjcObject {
    uint64_t data_type = 0;  // MTLDataType
    uint64_t index = 0;
    uint64_t array_length = 0;
    uint64_t access = 0;
    uint64_t texture_type = 2;
    uint64_t constant_block_alignment = 0;
};
// Size and alignment of one MTLDataType in an argument buffer; false for a type that is no member of one.
bool member_layout(uint64_t t, uint32_t& size, uint32_t& align) {
    const auto vec = [&](uint32_t scalar, uint64_t n) { size = align = scalar * (n == 1 ? 1 : n == 2 ? 2 : 4); };
    const auto mat = [&](uint32_t scalar, uint64_t cols, uint64_t rows) {
        vec(scalar, rows);
        size *= static_cast<uint32_t>(cols);
    };
    if (t >= 3 && t <= 6) vec(4, t - 2);                                        // Float .. Float4
    else if (t >= 7 && t <= 15) mat(4, (t - 7) / 3 + 2, (t - 7) % 3 + 2);       // Float2x2 .. Float4x4
    else if (t >= 16 && t <= 19) vec(2, t - 15);                                // Half .. Half4
    else if (t >= 20 && t <= 28) mat(2, (t - 20) / 3 + 2, (t - 20) % 3 + 2);    // Half2x2 .. Half4x4
    else if (t >= 29 && t <= 36) vec(4, (t - 29) % 4 + 1);                      // Int, UInt and their vectors
    else if (t >= 37 && t <= 44) vec(2, (t - 37) % 4 + 1);                      // Short, UShort
    else if (t >= 45 && t <= 56) vec(1, (t - 45) % 4 + 1);                      // Char, UChar, Bool
    else if (t >= 58 && t <= 60) size = align = 8;                              // Texture, Sampler, Pointer
    else if (t >= 78 && t <= 80) size = align = 8;                              // pipeline states, indirect command buffer
    else if (t >= 81 && t <= 88) vec(8, (t - 81) % 4 + 1);                      // Long, ULong
    else return false;
    return true;
}
// The members in the order of their ids, each at its own alignment: how Metal lays out a Tier 2 argument buffer, and what
// a shader that declares the same ids reads (metal_runtime_arg_encoder.inl).
void* new_encoder_with_arguments(void*, objc::SEL, void* array) {
    std::vector<const ArgumentDesc*> args;
    const uint64_t n = array ? reinterpret_cast<uint64_t>(send(array, "count")) : 0;
    for (uint64_t i = 0; i < n; ++i) args.push_back(static_cast<ArgumentDesc*>(send(array, "objectAtIndex:", i)));
    std::stable_sort(args.begin(), args.end(), [](auto* a, auto* b) { return a->index < b->index; });
    auto l = std::make_shared<argenc::Layout>();
    l->fn_name = "MTLArgumentDescriptor list";
    for (const ArgumentDesc* a : args) {
        uint32_t size = 0, align = 1;
        if (!member_layout(a->data_type, size, align)) {
            MLR_LOGE(kTag, "newArgumentEncoderWithArguments: MTLDataType %llu at index %llu is not handled: nil",
                     static_cast<unsigned long long>(a->data_type), static_cast<unsigned long long>(a->index));
            return nullptr;
        }
        align = std::max(align, static_cast<uint32_t>(a->constant_block_alignment));
        air::AirParamMeta::ArgBufMember m;
        m.id = static_cast<uint32_t>(a->index);
        m.size = size;
        m.count = static_cast<uint32_t>(std::max<uint64_t>(1, a->array_length));
        m.offset = (l->size + align - 1) / align * align;
        m.kind = a->data_type == 58 ? "air.texture" : a->data_type == 59 ? "air.sampler" : a->data_type == 60 ? "air.buffer" : "";
        l->size = m.offset + m.size * m.count;
        l->align = std::max(l->align, align);
        l->members.push_back(std::move(m));
    }
    l->size = (l->size + l->align - 1) / l->align * l->align;
    auto* e = objc::make_object<argenc::Encoder>(argenc::g_cls);
    e->layout = std::move(l);
    if (log_first_time("argenc.with_arguments")) {
        MLR_LOGI(kTag, "newArgumentEncoderWithArguments: first one: %zu argument(s), %u bytes", args.size(), e->layout->size);
    }
    return e;
}

// --- Plain descriptor classes ------------------------------------------------------------------------------------------
struct CounterBufferDesc : objc::ObjcObject {
    void* counter_set = nullptr;
    uint64_t storage_mode = 0;
    uint64_t sample_count = 0;
};
struct CaptureDesc : objc::ObjcObject {
    void* object = nullptr;
    int64_t destination = 1;  // MTLCaptureDestinationDeveloperTools
    void* url = nullptr;
};
// A property of a number or of an object the descriptor does not own.
template <auto Field>
struct Prop;
template <typename T, typename V, V T::*Field>
struct Prop<Field> {
    static void add(objc::ObjcClass* c, const char* getter, const char* setter) {
        objc::register_method(c, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> V { return d ? d->*Field : V{}; }));
        objc::register_method(c, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, V v) { if (d) d->*Field = v; }));
    }
};

void register_classes(loader::SymbolResolver& resolver, objc::ObjcClass* nsobj) {
    using objc::IMP;
    using objc::SEL;
    auto reg_mtl = [&](const char* name, void* ptr) { resolver.register_host_library_symbol("Metal", name, ptr); };
    auto new_class = [&](const char* name, size_t size) {
        objc::ObjcClass* c = objc::register_class(name, nsobj, size);
        reg_mtl((std::string("_OBJC_CLASS_$_") + name).c_str(), c);
        reg_mtl((std::string("_OBJC_METACLASS_$_") + name).c_str(), c->isa);
        return c;
    };
    register_completion_handlers();

    objc::ObjcClass* arg = new_class("MTLArgumentDescriptor", sizeof(ArgumentDesc));
    objc::register_method(arg, "init", default_init_imp<ArgumentDesc>());
    objc::register_class_method(arg, "argumentDescriptor", reinterpret_cast<IMP>(+[](objc::ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(alloc_with_defaults<ArgumentDesc>(c));
    }));
    Prop<&ArgumentDesc::data_type>::add(arg, "dataType", "setDataType:");
    Prop<&ArgumentDesc::index>::add(arg, "index", "setIndex:");
    Prop<&ArgumentDesc::array_length>::add(arg, "arrayLength", "setArrayLength:");
    Prop<&ArgumentDesc::access>::add(arg, "access", "setAccess:");
    Prop<&ArgumentDesc::texture_type>::add(arg, "textureType", "setTextureType:");
    Prop<&ArgumentDesc::constant_block_alignment>::add(arg, "constantBlockAlignment", "setConstantBlockAlignment:");
    objc::register_method(g_cls_device, "newArgumentEncoderWithArguments:", reinterpret_cast<IMP>(&new_encoder_with_arguments));

    // Counter samples: no counter set (-counterSets nil, -supportsCounterSampling: NO), so nothing to sample. The classes
    // exist for a game that names them; a sample buffer is refused with an error.
    objc::ObjcClass* csb = new_class("MTLCounterSampleBufferDescriptor", sizeof(CounterBufferDesc));
    Prop<&CounterBufferDesc::counter_set>::add(csb, "counterSet", "setCounterSet:");
    Prop<&CounterBufferDesc::storage_mode>::add(csb, "storageMode", "setStorageMode:");
    Prop<&CounterBufferDesc::sample_count>::add(csb, "sampleCount", "setSampleCount:");
    objc::register_method(csb, "setLabel:", reinterpret_cast<IMP>(&objc::unkept_arg_method));
    objc::register_method(g_cls_device, "counterSets", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_device, "newCounterSampleBufferWithDescriptor:error:",
        reinterpret_cast<IMP>(+[](void*, SEL, void*, void** err) -> void* {
            MLR_LOGW(kTag, "newCounterSampleBufferWithDescriptor: no GPU counters here (nil and an error)");
            if (err) *err = make_ns_error("MTLCounterErrorDomain", 2, "GPU counters are not available");
            return nullptr;
        }));
    static void* s_counter_set = frameworks::cf_make_string("timestamp");
    static void* s_counter = frameworks::cf_make_string("GPUTimestamp");
    reg_mtl("_MTLCommonCounterSetTimestamp", &s_counter_set);
    reg_mtl("_MTLCommonCounterTimestamp", &s_counter);
    // Both clocks of the pair are the one the runtime gives everywhere (mach_absolute_time, GPUStartTime).
    objc::register_method(g_cls_device, "sampleTimestamps:gpuTimestamp:",
        reinterpret_cast<IMP>(+[](void*, SEL, uint64_t* cpu, uint64_t* gpu) {
            timespec ts{};
            clock_gettime(CLOCK_MONOTONIC, &ts);
            const uint64_t ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
            if (cpu) *cpu = ns;
            if (gpu) *gpu = ns;
        }));

    // A blit pass descriptor carries counter sample attachments only.
    objc::ObjcClass* bpd = new_class("MTLBlitPassDescriptor", sizeof(objc::ObjcObject));
    objc::register_class_method(bpd, "blitPassDescriptor", reinterpret_cast<IMP>(+[](objc::ObjcClass* c, SEL) -> void* {
        return objc::autorelease_object(objc::alloc_object(c, sizeof(objc::ObjcObject)));
    }));
    objc::register_method(bpd, "sampleBufferAttachments", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));

    // Read by -[MTLCaptureManager startCaptureWithDescriptor:error:], which answers NO.
    objc::ObjcClass* cap = new_class("MTLCaptureDescriptor", sizeof(CaptureDesc));
    objc::register_method(cap, "init", default_init_imp<CaptureDesc>());
    Prop<&CaptureDesc::object>::add(cap, "captureObject", "setCaptureObject:");
    Prop<&CaptureDesc::destination>::add(cap, "destination", "setDestination:");
    Prop<&CaptureDesc::url>::add(cap, "outputURL", "setOutputURL:");

    // Residency sets: every resource is resident for its whole life here (useResource: / useHeap: have nothing to do
    // either), so there is no set to make. The error is written: a caller may read it without having cleared it.
    objc::register_method(g_cls_device, "newResidencySetWithDescriptor:error:",
        reinterpret_cast<IMP>(+[](void*, SEL, void*, void** err) -> void* {
            if (err) *err = nullptr;
            MLR_LOGI(kTag, "newResidencySetWithDescriptor: nil (every resource is always resident here)");
            return nullptr;
        }));
    for (const char* s : {"addResidencySet:", "removeResidencySet:"}) {
        objc::register_method(objc::lookup_class("MlrMTLCommandQueue"), s, reinterpret_cast<IMP>(+[](void*, SEL, void*) {}));
    }
    objc::register_method(g_cls_cmd_buf, "useResidencySet:", reinterpret_cast<IMP>(+[](void*, SEL, void*) {}));
    objc::register_method(g_cls_render_enc, "useHeap:stages:", reinterpret_cast<IMP>(+[](void*, SEL, void*, uint64_t) {}));

    // Where the GPU sits among several: one, built in.
    for (const char* s : {"peerGroupID", "location", "locationNumber", "maxTransferRate"}) {
        objc::register_method(g_cls_device, s, reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 0; }));
    }
    for (const char* s : {"peerIndex", "peerCount"}) {
        objc::register_method(g_cls_device, s, reinterpret_cast<IMP>(+[](void*, SEL) -> uint32_t { return 0; }));
    }
    objc::register_method(g_cls_device, "supportsFunctionPointersFromRender", reinterpret_cast<IMP>(&dev_ret_false));

    // Textures: where a view starts in its parent, where a buffer's texture starts in the buffer.
    objc::register_method(g_cls_texture, "parentRelativeLevel", reinterpret_cast<IMP>(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->view_base_mip : 0; }));
    objc::register_method(g_cls_texture, "parentRelativeSlice", reinterpret_cast<IMP>(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->view_base_layer : 0; }));
    objc::register_method(g_cls_texture, "bufferOffset", reinterpret_cast<IMP>(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->tbuf_vk_off : 0; }));
    objc::register_method(g_cls_texture, "bufferBytesPerRow", reinterpret_cast<IMP>(+[](MlrMTLTexture* t, SEL) -> uint64_t { return t ? t->tbuf_bytes : 0; }));
    for (const char* s : {"iosurface", "remoteStorageTexture"}) {
        objc::register_method(g_cls_texture, s, reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    }
    objc::register_method(g_cls_texture, "iosurfacePlane", reinterpret_cast<IMP>(+[](void*, SEL) -> uint64_t { return 0; }));

    // Compile options newer than fast math: like it, they do not change what the MSL compiler makes.
    if (objc::ObjcClass* co = objc::lookup_class("MTLCompileOptions")) {
        objc::register_method(co, "setPreserveInvariance:", reinterpret_cast<IMP>(+[](void*, SEL, bool) {}));
        objc::register_method(co, "setMathMode:", reinterpret_cast<IMP>(+[](void*, SEL, int64_t) {}));
        objc::register_method(co, "setMathFloatingPointFunctions:", reinterpret_cast<IMP>(+[](void*, SEL, int64_t) {}));
    }

    // CALayer: geometry (the layer covers the screen, in points), its delegate (the view it belongs to; not kept alive)
    // and the colour space it was given.
    struct Rect { double x, y, w, h; };
    for (const char* s : {"bounds", "frame"}) {
        objc::register_method(g_cls_layer, s, reinterpret_cast<IMP>(+[](void*, SEL) -> Rect {
            const auto dc = frameworks::get_display_config();
            return Rect{0.0, 0.0, static_cast<double>(dc.width), static_cast<double>(dc.height)};
        }));
    }
    objc::register_method(g_cls_layer, "delegate", reinterpret_cast<IMP>(+[](MlrCAMetalLayer* l, SEL) -> void* {
        void* d = l && l->delegate ? objc::weak_load_retained(l->delegate) : nullptr;
        return d ? objc::autorelease_object(static_cast<objc::ObjcObject*>(d)) : nullptr;
    }));
    objc::register_method(g_cls_layer, "setDelegate:", reinterpret_cast<IMP>(+[](MlrCAMetalLayer* l, SEL, void* d) {
        if (!l) return;
        if (!l->delegate) l->delegate = new void*(nullptr);
        objc::weak_store(l->delegate, d);
    }));
    objc::register_method(g_cls_layer, "name", reinterpret_cast<IMP>(+[](void*, SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_layer, "setName:", reinterpret_cast<IMP>(&objc::unkept_arg_method));
    objc::register_method(g_cls_layer, "colorspace", reinterpret_cast<IMP>(+[](MlrCAMetalLayer* l, SEL) -> void* { return l ? l->colorspace : nullptr; }));
}

}  // namespace devextra
