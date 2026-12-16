// metal_runtime.cpp, part: MetalFX classes, storage self-test, pipeline cache per driver.
// register_metalfx_classes, storage_write_selftest, key_pipeline_cache_by_driver.
// Included by metal_runtime.cpp inside namespace machlator::gfx::metal, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here (docs/runtime-audit.md,
// phase 5: split without changing the compiled code).

// +[MTLFXTemporalScalerDescriptor supportedInputContentMin/MaxScaleForDevice:]. Games that size their render target
// from these (instead of their own screen percentage) see a range starting at 1.0 (native size, never larger than the
// output). Stray's MetalFX4UE does not ask: its range is a fixed 50..100 % (see the "MTLFX resolutions" line).
constexpr float kFxSupportedMinScale = 1.0f;
constexpr float kFxSupportedMaxScale = 3.0f;

void register_metalfx_classes(objc::ObjcClass* nsobj) {
    using D = MlrMTLFXScalerDescriptor;
    using S = MlrMTLFXScaler;
    g_cls_fx_temporal_desc = objc::register_class("MTLFXTemporalScalerDescriptor", nsobj, sizeof(D));
    g_cls_fx_spatial_desc = objc::register_class("MTLFXSpatialScalerDescriptor", nsobj, sizeof(D));
    g_cls_fx_temporal = objc::register_class("MlrMTLFXTemporalScaler", nsobj, sizeof(S));
    g_cls_fx_spatial = objc::register_class("MlrMTLFXSpatialScaler", nsobj, sizeof(S));

#define MLR_FX_U64(cls, T, getter, setter, field)                                                                    \
    objc::register_method(cls, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, uint64_t v) { if (d) d->field = v; })); \
    objc::register_method(cls, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> uint64_t { return d ? d->field : 0; }))
#define MLR_FX_BOOL(cls, T, getter, getter2, setter, field)                                                          \
    objc::register_method(cls, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, bool v) { if (d) d->field = v; })); \
    objc::register_method(cls, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> bool { return d && d->field; })); \
    objc::register_method(cls, getter2, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> bool { return d && d->field; }))
#define MLR_FX_F32(cls, T, getter, setter, field)                                                                    \
    objc::register_method(cls, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, float v) { if (d) d->field = v; })); \
    objc::register_method(cls, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> float { return d ? d->field : 0.0f; }))
#define MLR_FX_OBJ(cls, T, FT, getter, setter, field)                                                                \
    objc::register_method(cls, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, FT* v) { if (d) d->field = v; })); \
    objc::register_method(cls, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> void* { return d ? d->field : nullptr; }))

    for (objc::ObjcClass* cls : {g_cls_fx_temporal_desc, g_cls_fx_spatial_desc}) {
        objc::register_method(cls, "init", default_init_imp<D>());
        MLR_FX_U64(cls, D, "colorTextureFormat", "setColorTextureFormat:", color_fmt);
        MLR_FX_U64(cls, D, "depthTextureFormat", "setDepthTextureFormat:", depth_fmt);
        MLR_FX_U64(cls, D, "motionTextureFormat", "setMotionTextureFormat:", motion_fmt);
        MLR_FX_U64(cls, D, "outputTextureFormat", "setOutputTextureFormat:", output_fmt);
        MLR_FX_U64(cls, D, "reactiveMaskTextureFormat", "setReactiveMaskTextureFormat:", reactive_fmt);
        MLR_FX_U64(cls, D, "inputWidth", "setInputWidth:", in_w);
        MLR_FX_U64(cls, D, "inputHeight", "setInputHeight:", in_h);
        MLR_FX_U64(cls, D, "outputWidth", "setOutputWidth:", out_w);
        MLR_FX_U64(cls, D, "outputHeight", "setOutputHeight:", out_h);
        MLR_FX_U64(cls, D, "colorProcessingMode", "setColorProcessingMode:", color_processing_mode);
        MLR_FX_BOOL(cls, D, "isAutoExposureEnabled", "autoExposureEnabled", "setAutoExposureEnabled:", auto_exposure);
        MLR_FX_BOOL(cls, D, "isInputContentPropertiesEnabled", "inputContentPropertiesEnabled",
                    "setInputContentPropertiesEnabled:", content_props);
        MLR_FX_BOOL(cls, D, "isReactiveMaskTextureEnabled", "reactiveMaskTextureEnabled",
                    "setReactiveMaskTextureEnabled:", reactive_enabled);
        MLR_FX_BOOL(cls, D, "requiresSynchronousInitialization", "requiresSynchronousInitialization",
                    "setRequiresSynchronousInitialization:", sync_init);
        MLR_FX_F32(cls, D, "inputContentMinScale", "setInputContentMinScale:", min_scale);
        MLR_FX_F32(cls, D, "inputContentMaxScale", "setInputContentMaxScale:", max_scale);
        objc::register_class_method(cls, "supportsDevice:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void*) -> bool { return true; }));
        objc::register_class_method(cls, "supportedInputContentMinScaleForDevice:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void*) -> float { return kFxSupportedMinScale; }));
        objc::register_class_method(cls, "supportedInputContentMaxScaleForDevice:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void*) -> float { return kFxSupportedMaxScale; }));
        objc::register_class_method(cls, "methodSignatureForSelector:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL, objc::SEL s) -> void* {
                if (s && (std::strcmp(s, "supportedInputContentMinScaleForDevice:") == 0 ||
                          std::strcmp(s, "supportedInputContentMaxScaleForDevice:") == 0)) {
                    return c;  // 0x103a74140 / 0x103a741bc only check non-nil before calling the selector directly
                }
                return nullptr;
            }));
    }

    // -newTemporalScalerWithDevice: / -newSpatialScalerWithDevice: (+ the ...compiler: forms of macOS 26).
    static auto make_scaler = [](D* d, bool temporal) -> void* {
        if (!d) return nullptr;
        S* s = alloc_with_defaults<S>(temporal ? g_cls_fx_temporal : g_cls_fx_spatial);
        if (!s) return nullptr;
        const objc::ObjcObject hdr = *static_cast<objc::ObjcObject*>(&s->desc);
        s->desc = *d;
        *static_cast<objc::ObjcObject*>(&s->desc) = hdr;
        s->temporal = temporal;
        s->reset = true;
        MLR_LOGI(kTag,
                 "MTLFX: new %s scaler in=%llux%llu out=%llux%llu fmt color=%llu depth=%llu motion=%llu out=%llu "
                 "autoExposure=%d contentProps=%d scale=[%.2f,%.2f] reactive=%d",
                 temporal ? "temporal" : "spatial", static_cast<unsigned long long>(d->in_w),
                 static_cast<unsigned long long>(d->in_h), static_cast<unsigned long long>(d->out_w),
                 static_cast<unsigned long long>(d->out_h), static_cast<unsigned long long>(d->color_fmt),
                 static_cast<unsigned long long>(d->depth_fmt), static_cast<unsigned long long>(d->motion_fmt),
                 static_cast<unsigned long long>(d->output_fmt), d->auto_exposure ? 1 : 0, d->content_props ? 1 : 0,
                 d->min_scale, d->max_scale, d->reactive_enabled ? 1 : 0);
        // The render size the game chose against the output size (2026-12-07: Stray rendered 1408x792 for a 1280x720
        // output, x0.91: a down-scale, so the upscaler only filters and the frame costs 21 % more pixels than native).
        // The choice is the game's (its screen percentage); this line says which way it went.
        if (d->in_w && d->in_h && d->out_w && d->out_h) {
            const double sx = static_cast<double>(d->out_w) / static_cast<double>(d->in_w);
            const double sy = static_cast<double>(d->out_h) / static_cast<double>(d->in_h);
            const bool down = d->in_w > d->out_w || d->in_h > d->out_h;
            const char* kind = down ? "DOWN-scale: the game renders above the output size (its own screen percentage "
                                      "> 100 %); the upscaler only filters"
                                    : (d->in_w == d->out_w && d->in_h == d->out_h ? "native: no upscaling"
                                                                                    : "upscale");
            const int pct = static_cast<int>(100.0 / sx + 0.5);
            ::machlator::log_msg(down ? ::machlator::LogLevel::Warn : ::machlator::LogLevel::Info, kTag,
                                 "MTLFX resolutions: render %llux%llu -> output %llux%llu, scale x%.2f / x%.2f (screen "
                                 "percentage ~%d %%) - %s | reported to the game: supportedInputContentMin/MaxScale "
                                 "%.2f/%.2f",
                                 static_cast<unsigned long long>(d->in_w), static_cast<unsigned long long>(d->in_h),
                                 static_cast<unsigned long long>(d->out_w), static_cast<unsigned long long>(d->out_h),
                                 sx, sy, pct, kind, static_cast<double>(kFxSupportedMinScale),
                                 static_cast<double>(kFxSupportedMaxScale));
        }
        return s;
    };
    objc::register_method(g_cls_fx_temporal_desc, "newTemporalScalerWithDevice:",
        reinterpret_cast<objc::IMP>(+[](D* d, objc::SEL, void*) -> void* { return make_scaler(d, true); }));
    objc::register_method(g_cls_fx_temporal_desc, "newTemporalScalerWithDevice:compiler:",
        reinterpret_cast<objc::IMP>(+[](D* d, objc::SEL, void*, void*) -> void* { return make_scaler(d, true); }));
    objc::register_method(g_cls_fx_spatial_desc, "newSpatialScalerWithDevice:",
        reinterpret_cast<objc::IMP>(+[](D* d, objc::SEL, void*) -> void* { return make_scaler(d, false); }));
    objc::register_method(g_cls_fx_spatial_desc, "newSpatialScalerWithDevice:compiler:",
        reinterpret_cast<objc::IMP>(+[](D* d, objc::SEL, void*, void*) -> void* { return make_scaler(d, false); }));

    for (objc::ObjcClass* cls : {g_cls_fx_temporal, g_cls_fx_spatial}) {
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "colorTexture", "setColorTexture:", color);
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "depthTexture", "setDepthTexture:", depth);
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "motionTexture", "setMotionTexture:", motion);
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "outputTexture", "setOutputTexture:", output);
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "exposureTexture", "setExposureTexture:", exposure);
        MLR_FX_OBJ(cls, S, MlrMTLTexture, "reactiveMaskTexture", "setReactiveMaskTexture:", reactive);
        MLR_FX_OBJ(cls, S, void, "fence", "setFence:", fence);
        MLR_FX_F32(cls, S, "preExposure", "setPreExposure:", pre_exposure);
        MLR_FX_F32(cls, S, "jitterOffsetX", "setJitterOffsetX:", jitter_x);
        MLR_FX_F32(cls, S, "jitterOffsetY", "setJitterOffsetY:", jitter_y);
        MLR_FX_F32(cls, S, "motionVectorScaleX", "setMotionVectorScaleX:", mv_scale_x);
        MLR_FX_F32(cls, S, "motionVectorScaleY", "setMotionVectorScaleY:", mv_scale_y);
        MLR_FX_BOOL(cls, S, "reset", "reset", "setReset:", reset);
        MLR_FX_BOOL(cls, S, "isDepthReversed", "depthReversed", "setDepthReversed:", depth_reversed);
        MLR_FX_U64(cls, S, "inputContentWidth", "setInputContentWidth:", content_w);
        MLR_FX_U64(cls, S, "inputContentHeight", "setInputContentHeight:", content_h);
        objc::register_method(cls, "inputWidth", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.in_w : 0; }));
        objc::register_method(cls, "inputHeight", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.in_h : 0; }));
        objc::register_method(cls, "outputWidth", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.out_w : 0; }));
        objc::register_method(cls, "outputHeight", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.out_h : 0; }));
        objc::register_method(cls, "colorTextureFormat", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.color_fmt : 0; }));
        objc::register_method(cls, "depthTextureFormat", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.depth_fmt : 0; }));
        objc::register_method(cls, "motionTextureFormat", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.motion_fmt : 0; }));
        objc::register_method(cls, "outputTextureFormat", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.output_fmt : 0; }));
        objc::register_method(cls, "inputContentMinScale", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> float { return s ? s->desc.min_scale : 1.0f; }));
        objc::register_method(cls, "inputContentMaxScale", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> float { return s ? s->desc.max_scale : 1.0f; }));
        objc::register_method(cls, "colorProcessingMode", reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL) -> uint64_t { return s ? s->desc.color_processing_mode : 0; }));
        // MTLTextureUsage the textures need: inputs ShaderRead (1), output ShaderRead|ShaderWrite|RenderTarget (7).
        for (const char* sel : {"colorTextureUsage", "depthTextureUsage", "motionTextureUsage", "reactiveTextureUsage",
                                "exposureTextureUsage"}) {
            objc::register_method(cls, sel, reinterpret_cast<objc::IMP>(+[](S*, objc::SEL) -> uint64_t { return 1; }));
        }
        objc::register_method(cls, "outputTextureUsage", reinterpret_cast<objc::IMP>(+[](S*, objc::SEL) -> uint64_t { return 7; }));
        objc::register_method(cls, "encodeToCommandBuffer:",
            reinterpret_cast<objc::IMP>(+[](S* s, objc::SEL, MlrMTLCommandBuffer* cb) { if (s) mtlfx::encode(s, cb); }));
    }

    // MTLFXFrameInterpolatorDescriptor / frame interpolator (docs/metalfx_frame_interpolation.md, stage 1).
    using FD = MlrMTLFXFrameInterpolatorDescriptor;
    using FI = MlrMTLFXFrameInterpolator;
    g_cls_fx_interp_desc = objc::register_class("MTLFXFrameInterpolatorDescriptor", nsobj, sizeof(FD));
    g_cls_fx_interp = objc::register_class("MlrMTLFXFrameInterpolator", nsobj, sizeof(FI));
    objc::register_method(g_cls_fx_interp_desc, "init", default_init_imp<FD>());
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "colorTextureFormat", "setColorTextureFormat:", color_fmt);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "depthTextureFormat", "setDepthTextureFormat:", depth_fmt);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "motionTextureFormat", "setMotionTextureFormat:", motion_fmt);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "outputTextureFormat", "setOutputTextureFormat:", output_fmt);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "uiTextureFormat", "setUITextureFormat:", ui_fmt);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "inputWidth", "setInputWidth:", in_w);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "inputHeight", "setInputHeight:", in_h);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "outputWidth", "setOutputWidth:", out_w);
    MLR_FX_U64(g_cls_fx_interp_desc, FD, "outputHeight", "setOutputHeight:", out_h);
    MLR_FX_OBJ(g_cls_fx_interp_desc, FD, MlrMTLFXScaler, "scaler", "setScaler:", scaler);
    objc::register_class_method(g_cls_fx_interp_desc, "supportsDevice:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void*) -> bool { return true; }));
    objc::register_class_method(g_cls_fx_interp_desc, "supportsMetal4FX:",
        reinterpret_cast<objc::IMP>(+[](objc::ObjcClass*, objc::SEL, void*) -> bool { return false; }));
    static auto make_interpolator = [](FD* d) -> void* {
        if (!d) return nullptr;
        FI* f = alloc_with_defaults<FI>(g_cls_fx_interp);
        if (!f) return nullptr;
        const objc::ObjcObject hdr = *static_cast<objc::ObjcObject*>(&f->desc);
        f->desc = *d;
        *static_cast<objc::ObjcObject*>(&f->desc) = hdr;
        f->reset = true;
        f->id = g_stat_mtlfx_interp_created.fetch_add(1, std::memory_order_relaxed) + 1;
        mtlfx::fg_snap::note_created();
        if (f->id <= 8 || (f->id & (f->id - 1)) == 0) {
            const MlrMTLFXScaler* s = d->scaler;
            MLR_LOGI(kTag,
                     "MTLFX: new frame interpolator #%llu in=%llux%llu out=%llux%llu fmt color=%llu depth=%llu motion=%llu "
                     "out=%llu ui=%llu scaler=%s%s",
                     static_cast<unsigned long long>(f->id), static_cast<unsigned long long>(mtlfx::interp_in_w(f)),
                     static_cast<unsigned long long>(mtlfx::interp_in_h(f)),
                     static_cast<unsigned long long>(mtlfx::interp_out_w(f)),
                     static_cast<unsigned long long>(mtlfx::interp_out_h(f)), static_cast<unsigned long long>(d->color_fmt),
                     static_cast<unsigned long long>(d->depth_fmt), static_cast<unsigned long long>(d->motion_fmt),
                     static_cast<unsigned long long>(d->output_fmt), static_cast<unsigned long long>(d->ui_fmt),
                     s ? (s->temporal ? "temporal" : "spatial") : "none",
                     f->id > 8 ? " (re-created again: the game found its sizes or format different)" : "");
        }
        return f;
    };
    objc::register_method(g_cls_fx_interp_desc, "newFrameInterpolatorWithDevice:",
        reinterpret_cast<objc::IMP>(+[](FD* d, objc::SEL, void*) -> void* { return make_interpolator(d); }));
    objc::register_method(g_cls_fx_interp_desc, "newFrameInterpolatorWithDevice:compiler:",
        reinterpret_cast<objc::IMP>(+[](FD* d, objc::SEL, void*, void*) -> void* { return make_interpolator(d); }));

    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "colorTexture", "setColorTexture:", color);
    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "prevColorTexture", "setPrevColorTexture:", prev_color);
    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "depthTexture", "setDepthTexture:", depth);
    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "motionTexture", "setMotionTexture:", motion);
    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "outputTexture", "setOutputTexture:", output);
    MLR_FX_OBJ(g_cls_fx_interp, FI, MlrMTLTexture, "uiTexture", "setUITexture:", ui);
    MLR_FX_OBJ(g_cls_fx_interp, FI, void, "fence", "setFence:", fence);
    MLR_FX_F32(g_cls_fx_interp, FI, "deltaTime", "setDeltaTime:", delta_time);
    MLR_FX_F32(g_cls_fx_interp, FI, "nearPlane", "setNearPlane:", near_plane);
    MLR_FX_F32(g_cls_fx_interp, FI, "farPlane", "setFarPlane:", far_plane);
    MLR_FX_F32(g_cls_fx_interp, FI, "fieldOfView", "setFieldOfView:", fov);
    MLR_FX_F32(g_cls_fx_interp, FI, "aspectRatio", "setAspectRatio:", aspect);
    MLR_FX_F32(g_cls_fx_interp, FI, "motionVectorScaleX", "setMotionVectorScaleX:", mv_scale_x);
    MLR_FX_F32(g_cls_fx_interp, FI, "motionVectorScaleY", "setMotionVectorScaleY:", mv_scale_y);
    MLR_FX_F32(g_cls_fx_interp, FI, "jitterOffsetX", "setJitterOffsetX:", jitter_x);
    MLR_FX_F32(g_cls_fx_interp, FI, "jitterOffsetY", "setJitterOffsetY:", jitter_y);
    MLR_FX_BOOL(g_cls_fx_interp, FI, "shouldResetHistory", "shouldResetHistory", "setShouldResetHistory:", reset);
    MLR_FX_BOOL(g_cls_fx_interp, FI, "isDepthReversed", "depthReversed", "setDepthReversed:", depth_reversed);
    MLR_FX_BOOL(g_cls_fx_interp, FI, "isUITextureComposited", "uiTextureComposited", "setIsUITextureComposited:",
                ui_composited);
    // simd_float4x4 arguments: a homogeneous aggregate of four float4 columns, passed in v0..v3.
    typedef float mlr_float4 __attribute__((ext_vector_type(4)));
    struct MlrFloat4x4 {
        mlr_float4 c[4];
    };
    objc::register_method(g_cls_fx_interp, "setWorldToViewMatrix:",
        reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL, MlrFloat4x4 m) {
            if (!f) return;
            std::memcpy(f->world_to_view, &m, sizeof(f->world_to_view));
            f->has_world_to_view = true;
        }));
    objc::register_method(g_cls_fx_interp, "setViewToClipMatrix:",
        reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL, MlrFloat4x4 m) {
            if (!f) return;
            std::memcpy(f->view_to_clip, &m, sizeof(f->view_to_clip));
            f->has_view_to_clip = true;
        }));
    objc::register_method(g_cls_fx_interp, "inputWidth", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? mtlfx::interp_in_w(f) : 0; }));
    objc::register_method(g_cls_fx_interp, "inputHeight", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? mtlfx::interp_in_h(f) : 0; }));
    objc::register_method(g_cls_fx_interp, "outputWidth", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? mtlfx::interp_out_w(f) : 0; }));
    objc::register_method(g_cls_fx_interp, "outputHeight", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? mtlfx::interp_out_h(f) : 0; }));
    objc::register_method(g_cls_fx_interp, "colorTextureFormat", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? f->desc.color_fmt : 0; }));
    objc::register_method(g_cls_fx_interp, "depthTextureFormat", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? f->desc.depth_fmt : 0; }));
    objc::register_method(g_cls_fx_interp, "motionTextureFormat", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? f->desc.motion_fmt : 0; }));
    objc::register_method(g_cls_fx_interp, "outputTextureFormat", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? f->desc.output_fmt : 0; }));
    objc::register_method(g_cls_fx_interp, "uiTextureFormat", reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL) -> uint64_t { return f ? f->desc.ui_fmt : 0; }));
    for (const char* sel : {"colorTextureUsage", "prevColorTextureUsage", "depthTextureUsage", "motionTextureUsage",
                            "uiTextureUsage"}) {
        objc::register_method(g_cls_fx_interp, sel, reinterpret_cast<objc::IMP>(+[](FI*, objc::SEL) -> uint64_t { return 1; }));
    }
    objc::register_method(g_cls_fx_interp, "outputTextureUsage", reinterpret_cast<objc::IMP>(+[](FI*, objc::SEL) -> uint64_t { return 7; }));
    objc::register_method(g_cls_fx_interp, "encodeToCommandBuffer:",
        reinterpret_cast<objc::IMP>(+[](FI* f, objc::SEL, MlrMTLCommandBuffer* cb) { if (f) mtlfx::interpolate_encode(f, cb); }));
#undef MLR_FX_U64
#undef MLR_FX_BOOL
#undef MLR_FX_F32
#undef MLR_FX_OBJ
}

void storage_write_selftest() {
    if (!g_vk || g_vk->device() == VK_NULL_HANDLE) return;
    // glslc -O of: layout(local_size_x=4, local_size_y=4) in; layout(binding=0) uniform writeonly image2DArray img;
    // void main() { imageStore(img, ivec3(gl_GlobalInvocationID.xy, 0), vec4(0.5, 0.25, 0.125, 1.0)); }
    static const uint32_t kSpv[] = {
        0x07230203, 0x00010300, 0x000d000a, 0x00000023, 0x00000000, 0x00020011, 0x00000001, 0x00020011,
        0x00000038, 0x0006000b, 0x00000001, 0x4c534c47, 0x6474732e, 0x3035342e, 0x00000000, 0x0003000e,
        0x00000000, 0x00000001, 0x0006000f, 0x00000005, 0x00000004, 0x6e69616d, 0x00000000, 0x0000000e,
        0x00060010, 0x00000004, 0x00000011, 0x00000004, 0x00000004, 0x00000001, 0x00040047, 0x00000009,
        0x00000022, 0x00000000, 0x00040047, 0x00000009, 0x00000021, 0x00000000, 0x00030047, 0x00000009,
        0x00000019, 0x00040047, 0x0000000e, 0x0000000b, 0x0000001c, 0x00040047, 0x00000022, 0x0000000b,
        0x00000019, 0x00020013, 0x00000002, 0x00030021, 0x00000003, 0x00000002, 0x00030016, 0x00000006,
        0x00000020, 0x00090019, 0x00000007, 0x00000006, 0x00000001, 0x00000000, 0x00000001, 0x00000000,
        0x00000002, 0x00000000, 0x00040020, 0x00000008, 0x00000000, 0x00000007, 0x0004003b, 0x00000008,
        0x00000009, 0x00000000, 0x00040015, 0x0000000b, 0x00000020, 0x00000000, 0x00040017, 0x0000000c,
        0x0000000b, 0x00000003, 0x00040020, 0x0000000d, 0x00000001, 0x0000000c, 0x0004003b, 0x0000000d,
        0x0000000e, 0x00000001, 0x00040017, 0x0000000f, 0x0000000b, 0x00000002, 0x00040015, 0x00000012,
        0x00000020, 0x00000001, 0x00040017, 0x00000013, 0x00000012, 0x00000002, 0x0004002b, 0x00000012,
        0x00000015, 0x00000000, 0x00040017, 0x00000016, 0x00000012, 0x00000003, 0x00040017, 0x0000001a,
        0x00000006, 0x00000004, 0x0004002b, 0x00000006, 0x0000001b, 0x3f000000, 0x0004002b, 0x00000006,
        0x0000001c, 0x3e800000, 0x0004002b, 0x00000006, 0x0000001d, 0x3e000000, 0x0004002b, 0x00000006,
        0x0000001e, 0x3f800000, 0x0007002c, 0x0000001a, 0x0000001f, 0x0000001b, 0x0000001c, 0x0000001d,
        0x0000001e, 0x0004002b, 0x0000000b, 0x00000020, 0x00000004, 0x0004002b, 0x0000000b, 0x00000021,
        0x00000001, 0x0006002c, 0x0000000c, 0x00000022, 0x00000020, 0x00000020, 0x00000021, 0x00050036,
        0x00000002, 0x00000004, 0x00000000, 0x00000003, 0x000200f8, 0x00000005, 0x0004003d, 0x00000007,
        0x0000000a, 0x00000009, 0x0004003d, 0x0000000c, 0x00000010, 0x0000000e, 0x0007004f, 0x0000000f,
        0x00000011, 0x00000010, 0x00000010, 0x00000000, 0x00000001, 0x0004007c, 0x00000013, 0x00000014,
        0x00000011, 0x00050051, 0x00000012, 0x00000017, 0x00000014, 0x00000000, 0x00050051, 0x00000012,
        0x00000018, 0x00000014, 0x00000001, 0x00060050, 0x00000016, 0x00000019, 0x00000017, 0x00000018,
        0x00000015, 0x00040063, 0x0000000a, 0x00000019, 0x0000001f, 0x000100fd, 0x00010038};
    VkDevice dev = g_vk->device();
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = sizeof(kSpv);
    smci.pCode = kSpv;
    VkShaderModule sm = VK_NULL_HANDLE;
    VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dlci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dlci.bindingCount = 1;
    dlci.pBindings = &b;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkPipelineLayout pl = VK_NULL_HANDLE;
    VkPipeline pipe = VK_NULL_HANDLE;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &smci, nullptr, &sm) != VK_SUCCESS ||
        vkCreateDescriptorSetLayout(dev, &dlci, nullptr, &dsl) != VK_SUCCESS) {
        MLR_LOGW(kTag, "STORAGE SELFTEST: shader module / set layout creation failed");
        return;
    }
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &dsl;
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, sm,
                  "main", nullptr};
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 8};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 8;
    dpci.poolSizeCount = 1;
    dpci.pPoolSizes = &ps;
    if (vkCreatePipelineLayout(dev, &plci, nullptr, &pl) == VK_SUCCESS &&
        (cpci.layout = pl, vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipe)) == VK_SUCCESS &&
        vkCreateDescriptorPool(dev, &dpci, nullptr, &pool) == VK_SUCCESS) {
        constexpr uint32_t kDim = 64;
        const VkFormat formats[] = {VK_FORMAT_B10G11R11_UFLOAT_PACK32, VK_FORMAT_R16G16B16A16_SFLOAT,
                                    VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
        for (VkFormat f : formats) {
            if (!format_supports_storage(f)) {
                MLR_LOGI(kTag, "STORAGE SELFTEST VkFormat %d: no STORAGE_IMAGE support, skipped", static_cast<int>(f));
                continue;
            }
            vk::VkAllocatedImage img{};
            vk::VkAllocatedBuffer rb{};
            const VkImageUsageFlags u = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                        VK_IMAGE_USAGE_STORAGE_BIT;
            if (!g_vk->create_image(kDim, kDim, 1, 1, f, u, VK_IMAGE_ASPECT_COLOR_BIT, img) ||
                !g_vk->create_buffer(4 * 16, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, rb) ||
                !rb.mapped) {
                MLR_LOGW(kTag, "STORAGE SELFTEST VkFormat %d: image/buffer creation failed", static_cast<int>(f));
                if (img.image) g_vk->destroy_image(img);
                if (rb.buffer) g_vk->destroy_buffer(rb);
                continue;
            }
            std::memset(rb.mapped, 0xCD, 4 * 16);
            VkImageView sv = create_2d_array_view(img.image, f, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1);
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
            dsai.descriptorPool = pool;
            dsai.descriptorSetCount = 1;
            dsai.pSetLayouts = &dsl;
            if (sv != VK_NULL_HANDLE && vkAllocateDescriptorSets(dev, &dsai, &set) == VK_SUCCESS) {
                VkDescriptorImageInfo dii{VK_NULL_HANDLE, sv, VK_IMAGE_LAYOUT_GENERAL};
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
                w.dstSet = set;
                w.descriptorCount = 1;
                w.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
                w.pImageInfo = &dii;
                vkUpdateDescriptorSets(dev, 1, &w, 0, nullptr);
                std::unique_lock pool_lock(g_ctx_pool_mtx);  // VkContext's one-time command pool
                VkCommandBuffer cmd = g_vk->begin_one_time_commands();
                cmd_transition_image(cmd, img.image, VK_IMAGE_ASPECT_COLOR_BIT, 1, 1, VK_IMAGE_LAYOUT_UNDEFINED,
                                     VK_IMAGE_LAYOUT_GENERAL);
                vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
                vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &set, 0, nullptr);
                vkCmdDispatch(cmd, kDim / 4, kDim / 4, 1);
                VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
                ib.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
                ib.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
                ib.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
                ib.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
                ib.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                ib.image = img.image;
                ib.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0,
                                     nullptr, 0, nullptr, 1, &ib);
                VkBufferImageCopy regions[4];
                const int32_t xy[4][2] = {{0, 0}, {kDim - 1, 0}, {kDim / 2, kDim / 2}, {kDim - 1, kDim - 1}};
                for (int i = 0; i < 4; ++i) {
                    regions[i] = {};
                    regions[i].bufferOffset = 16u * i;
                    regions[i].imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                    regions[i].imageOffset = {xy[i][0], xy[i][1], 0};
                    regions[i].imageExtent = {1, 1, 1};
                }
                vkCmdCopyImageToBuffer(cmd, img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buffer, 4, regions);
                VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
                mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
                mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
                vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0,
                                     nullptr, 0, nullptr);
                g_vk->end_one_time_commands(cmd);
                pool_lock.unlock();
                std::string res;
                bool ok = true;
                for (int i = 0; i < 4; ++i) {
                    float v[4] = {0, 0, 0, 0};
                    const uint8_t* p = static_cast<const uint8_t*>(rb.mapped) + 16 * i;
                    const uint32_t nch = frame_probe::decode(f, p, v);
                    char t[96];
                    std::snprintf(t, sizeof(t), " (%.4g %.4g %.4g %.4g)", v[0], v[1], v[2], v[3]);
                    res += t;
                    const float want[4] = {0.5f, 0.25f, 0.125f, 1.0f};
                    for (uint32_t c = 0; c < nch && c < 4; ++c) {
                        if (std::fabs(v[c] - want[c]) > 0.01f) ok = false;
                    }
                }
                if (ok) {
                    MLR_LOGI(kTag, "STORAGE SELFTEST VkFormat %d: OK%s", static_cast<int>(f), res.c_str());
                } else {
                    MLR_LOGE(kTag, "STORAGE SELFTEST VkFormat %d: FAILED, wrote (0.5 0.25 0.125 1), read back%s",
                             static_cast<int>(f), res.c_str());
                }
            } else {
                MLR_LOGW(kTag, "STORAGE SELFTEST VkFormat %d: storage view / descriptor set unavailable",
                         static_cast<int>(f));
            }
            if (sv != VK_NULL_HANDLE) vkDestroyImageView(dev, sv, nullptr);
            g_vk->destroy_image(img);
            g_vk->destroy_buffer(rb);
        }
    } else {
        MLR_LOGW(kTag, "STORAGE SELFTEST: pipeline creation failed");
    }
    if (pool) vkDestroyDescriptorPool(dev, pool, nullptr);
    if (pipe) vkDestroyPipeline(dev, pipe, nullptr);
    if (pl) vkDestroyPipelineLayout(dev, pl, nullptr);
    vkDestroyDescriptorSetLayout(dev, dsl, nullptr);
    vkDestroyShaderModule(dev, sm, nullptr);
}

// One VkPipelineCache file per driver build: <dir>/vk_pipeline_cache[_ir3-x].<pipelineCacheUUID>.bin. A single file
// shared by the stock driver and the Turnip builds was rejected (header mismatch) and then overwritten every time the
// driver changed, so each switch cost a cold 37 s warm-up (logs 182639, 185457). Caches of other drivers are kept,
// the least recently written beyond kKeepOtherDrivers are deleted (each holds up to ~150 MB).
//
// And one per translation variant (shader_variant_suffix(), e.g. _q128 with machlator_rbuf_views): the same states build
// other modules there. Until 0.1.60 both variants filled one file, which outgrew load_pipeline_cache's 512 MiB read
// limit (596 MiB after an rbuf warm-up, log 181337); the next start ignored it, warmed up cold and overwrote it with
// one variant, losing the other (log 185930). The variant is known once ensure_bindless_infra() has looked at the
// device, so it runs here (the PSO warm-up would run it a few ms later anyway).
void key_pipeline_cache_by_driver() {
    std::string& p = g_debug_opts.pipeline_cache_path;
    if (p.empty() || !g_vk || g_vk->physical_device() == VK_NULL_HANDLE) return;
    if (!ensure_bindless_infra()) MLR_LOGW(kTag, "Pipeline cache: bindless setup failed, translation variant unknown");
    namespace fs = std::filesystem;
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(g_vk->physical_device(), &props);
    char uuid[2 * VK_UUID_SIZE + 1] = {};
    for (uint32_t i = 0; i < VK_UUID_SIZE; ++i) {
        std::snprintf(uuid + 2 * i, 3, "%02x", static_cast<unsigned>(props.pipelineCacheUUID[i]));
    }
    const fs::path orig(p);
    const std::string base = orig.stem().string();  // vk_pipeline_cache or vk_pipeline_cache_ir3-<flag>
    const fs::path dir = orig.parent_path();
    const std::string variant = shader_variant_suffix();
    p = (dir / (base + "." + uuid + variant + orig.extension().string())).string();
    MLR_LOGI(kTag, "Pipeline cache file for this driver (%s, driverVersion 0x%x, pipelineCacheUUID %s, translation "
             "variant '%s'): %s", props.deviceName, props.driverVersion, uuid, variant.c_str(), p.c_str());
    {
        // A PSO warm-up list of 0.1.60 or earlier (.warmed.txt) next to it: the file may hold the pipelines of another
        // translation variant (one file for all, log 185930), and both would outgrow the read limit together. It
        // starts again empty; the warm-up fills it (.warmed.v2.txt).
        fs::path legacy = fs::path(p).replace_extension(".warmed.txt");
        std::error_code lec;
        if (fs::exists(legacy, lec) && !fs::exists(fs::path(p).replace_extension(".warmed.v2.txt"), lec)) {
            const auto sz = fs::file_size(p, lec);
            fs::remove(p, lec);
            fs::remove(legacy, lec);
            MLR_LOGW(kTag, "Pipeline cache of 0.1.60 or earlier (%llu KiB, maybe of another translation variant) "
                     "dropped: this start warms up from an empty cache", static_cast<unsigned long long>(
                         sz == static_cast<std::uintmax_t>(-1) ? 0 : sz / 1024));
        }
    }

    constexpr size_t kKeepOtherDrivers = 2;
    std::vector<std::pair<fs::file_time_type, fs::path>> others;
    std::error_code ec;
    for (const auto& ent : fs::directory_iterator(dir, ec)) {
        const std::string n = ent.path().filename().string();
        if (ent.path().extension() != ".bin" || n.rfind("vk_pipeline_cache", 0) != 0 || ent.path() == fs::path(p)) continue;
        std::error_code tec;
        others.emplace_back(fs::last_write_time(ent.path(), tec), ent.path());
    }
    std::sort(others.begin(), others.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = kKeepOtherDrivers; i < others.size(); ++i) {
        std::error_code rec;
        const auto sz = fs::file_size(others[i].second, rec);
        fs::remove(others[i].second, rec);
        // Its PSO warm-up lists (the variant is part of the stem; .warmed.txt = 0.1.60 and earlier) and the particle
        // kernels built ahead.
        for (const char* ext : {".warmed.v2.txt", ".warmed.txt", ".particles.pack"}) {
            fs::path with_it = others[i].second;
            fs::remove(with_it.replace_extension(ext), rec);
        }
        MLR_LOGI(kTag, "Pipeline cache of another driver removed (keeping the %zu newest): %s (%llu KiB)",
                 kKeepOtherDrivers, others[i].second.string().c_str(),
                 static_cast<unsigned long long>(sz == static_cast<std::uintmax_t>(-1) ? 0 : sz / 1024));
    }
}
