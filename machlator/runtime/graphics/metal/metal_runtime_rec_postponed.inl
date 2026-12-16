// metal_runtime.cpp, part: Draws put off to the end of their render pass.
// Included by metal_runtime.cpp inside its anonymous namespace, at this point of the file: one translation unit,
// so everything above in metal_runtime.cpp and its earlier parts is visible here.
//
// A pass that is rendered once and kept (a shadow atlas, a capture of the scene, a look-up table) must not lack a draw
// whose pipeline is still being built: the hole would stay. Such draws waited where they stood, one after the other. Now
// the pass goes on without them, notes what they need, and waits once at its end for all the missing pipelines, which
// are built at the same time meanwhile (Oceanhorn 3, 2026-12-14: 31 waits in turn, 3 s, in one frame of a level load).
//
// Only draws that can change places (draw_order_class) are put off: opaque geometry with a depth test, whose nearest
// surface wins in any order. The others wait where they stand, after the ones put off before them have been recorded; so
// does anything else that depends on them (an occlusion query, a draw of another class).

// One draw call, whichever method of the encoder made it.
struct DrawCall {
    enum Kind : uint8_t { kDirect, kIndexed, kIndirect, kIndexedIndirect, kPatches } kind = kDirect;
    uint64_t prim = 0;
    uint64_t first = 0, count = 0, instances = 1, base_instance = 0;
    int64_t base_vertex = 0;
    MlrMTLBuffer* indices = nullptr;
    uint64_t index_type = 0, indices_at = 0;
    MlrMTLBuffer* args = nullptr;
    uint64_t args_at = 0;
};

// What a draw takes from its encoder, besides the shader arguments (PushConstantsData).
struct DrawState {
    MlrMTLRenderPipelineState* pso;
    EncoderRasterState raster;
    VkViewport vp;
    VkRect2D sc;
    UboSlot vs_ubo[kPcInlineBufs], fs_ubo[kPcInlineBufs];
    VkBuffer vb_buf[32];
    VkDeviceSize vb_off[32];
    uint64_t vb_stride[32];

    explicit DrawState(const MlrMTLRenderCommandEncoder& e) : pso(e.active_pso), raster(e.raster), vp(e.cur_vp), sc(e.cur_sc) {
        std::copy(std::begin(e.vs_ubo), std::end(e.vs_ubo), vs_ubo);
        std::copy(std::begin(e.fs_ubo), std::end(e.fs_ubo), fs_ubo);
        std::copy(std::begin(e.vb_buf), std::end(e.vb_buf), vb_buf);
        std::copy(std::begin(e.vb_off), std::end(e.vb_off), vb_off);
        std::copy(std::begin(e.vb_stride), std::end(e.vb_stride), vb_stride);
    }
    // Back into the encoder; the next draw sends what differs from the command buffer's state.
    void put_into(MlrMTLRenderCommandEncoder& e) const {
        e.active_pso = pso;
        e.raster = raster;
        e.raster.dirty = true;
        e.cur_vp = vp;
        e.cur_sc = sc;
        e.vp_pending = e.sc_pending = true;
        std::copy(std::begin(vs_ubo), std::end(vs_ubo), e.vs_ubo);
        std::copy(std::begin(fs_ubo), std::end(fs_ubo), e.fs_ubo);
        std::copy(std::begin(vb_buf), std::end(vb_buf), e.vb_buf);
        std::copy(std::begin(vb_off), std::end(vb_off), e.vb_off);
        std::copy(std::begin(vb_stride), std::end(vb_stride), e.vb_stride);
    }
};

// The game may let go of the objects once its draw call has returned: they are held here. Of the Vulkan buffers and
// textures behind them, none is destroyed while the command buffer is open (RetireTicket).
struct PostponedDraw {
    DrawCall call;
    DrawState state;
    PushConstantsData pc{};
    PsoPool::Slot* slot;

    PostponedDraw(const MlrMTLRenderCommandEncoder& e, const DrawCall& c) : call(c), state(e), slot(e.pso_slot) {
        for (objc::ObjcObject* o : held()) {
            if (o) objc::retain_object(o);
        }
    }
    ~PostponedDraw() {
        for (objc::ObjcObject* o : held()) {
            if (o) objc::release_object(o);
        }
    }
    PostponedDraw(const PostponedDraw&) = delete;
    PostponedDraw& operator=(const PostponedDraw&) = delete;

private:
    std::array<objc::ObjcObject*, 3> held() const { return {state.pso, call.indices, call.args}; }
};

struct PostponedDraws {
    static constexpr size_t kMost = 2048;  // about 2 KB each
    uint64_t order = 0;                    // their class, the same for all (draw_order_class)
    DrawWait why = DrawWait::kNo;          // the first one's
    std::deque<PostponedDraw> draws;
};

void drop_postponed(MlrMTLRenderCommandEncoder* enc) { delete std::exchange(enc->postponed, nullptr); }

void enc_draw_primitives_impl(MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t vstart, uint64_t vcount,
                              uint64_t inst_count, uint64_t base_inst);
void enc_draw_indexed_impl(MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t idx_count, uint64_t idx_type,
                           MlrMTLBuffer* idx_buf, uint64_t idx_off, uint64_t inst_count, int64_t base_vertex,
                           uint64_t base_inst);
void enc_draw_indirect(MlrMTLRenderCommandEncoder* enc, uint64_t prim, MlrMTLBuffer* ibuf, uint64_t ioff);
void enc_draw_indexed_indirect(MlrMTLRenderCommandEncoder* enc, uint64_t prim, uint64_t itype, MlrMTLBuffer* ibuf, uint64_t ioff,
                               MlrMTLBuffer* indbuf, uint64_t indoff);

// Waits for the pipelines the put-off draws lack and records the draws, in the order the game made them. The encoder's own
// state is the same afterwards. The caller holds no recording lock.
void record_postponed(MlrMTLRenderCommandEncoder* enc) {
    if (!enc->postponed) return;
    const std::unique_ptr<PostponedDraws> list(std::exchange(enc->postponed, nullptr));
    if (!enc->rec || enc->rec->cmd == VK_NULL_HANDLE || !enc->in_render_pass) return;
    std::vector<PsoPool::Slot*> lacks;
    for (const PostponedDraw& d : list->draws) {
        if (d.slot->pending() && std::find(lacks.begin(), lacks.end(), d.slot) == lacks.end()) lacks.push_back(d.slot);
    }
    if (!lacks.empty()) {
        const int64_t t0 = steady_now_ns();
        g_pso_pool.wait_all(lacks.data(), lacks.size());
        note_draw_wait(enc, list->draws.front().state.pso, list->why, steady_now_ns() - t0, lacks.size(), list->draws.size());
    }
    g_put_off_draws.fetch_add(list->draws.size(), std::memory_order_relaxed);
    g_put_off_passes.fetch_add(1, std::memory_order_relaxed);

    const DrawState own(*enc);
    const VkPipeline own_pipeline = enc->bound_pipeline;
    const auto own_pending = std::make_tuple(enc->pso_pending, enc->pso_slot, enc->pso_why);
    const bool own_wait = std::exchange(enc->draws_wait, true);
    for (const PostponedDraw& d : list->draws) {
        d.state.put_into(*enc);
        enc->draw_pc = &d.pc;
        enc_bind_pso_pipeline(enc, d.state.pso);
        const DrawCall& c = d.call;
        switch (c.kind) {
            case DrawCall::kDirect:
                enc_draw_primitives_impl(enc, c.prim, c.first, c.count, c.instances, c.base_instance);
                break;
            case DrawCall::kIndexed:
                enc_draw_indexed_impl(enc, c.prim, c.count, c.index_type, c.indices, c.indices_at, c.instances, c.base_vertex,
                                      c.base_instance);
                break;
            case DrawCall::kIndirect: enc_draw_indirect(enc, c.prim, c.args, c.args_at); break;
            case DrawCall::kIndexedIndirect:
                enc_draw_indexed_indirect(enc, c.prim, c.index_type, c.indices, c.indices_at, c.args, c.args_at);
                break;
            case DrawCall::kPatches: break;  // never put off
        }
    }
    enc->draw_pc = nullptr;
    enc->draws_wait = own_wait;
    own.put_into(*enc);
    enc->bound_pipeline = own_pipeline;
    enc->pipe_pending = own_pipeline != VK_NULL_HANDLE;
    enc->vb_pipe_rebound = true;
    std::tie(enc->pso_pending, enc->pso_slot, enc->pso_why) = own_pending;
}

// draw_order_class of a draw the encoder is about to make.
uint64_t order_of_draw(const MlrMTLRenderCommandEncoder* enc, const DrawCall& c) {
    const MlrMTLRenderPipelineState* pso = enc->active_pso;
    if (c.kind == DrawCall::kPatches || c.prim < 3 || !pso || pso->fetch || pso->tess || !pso->rasterization_enabled ||
        enc->vis_active != 0 || !vk_format_has_depth(enc->active_sig.ds)) {
        return 0;
    }
    uint32_t colours = 0;  // what it writes: four bits per attachment
    for (uint32_t i = 0; pso->fragment_fn && i < kMaxColorAttachments; ++i) {
        if (enc->active_sig.color[i] == VK_FORMAT_UNDEFINED || pso->sig.color[i] == VK_FORMAT_UNDEFINED) continue;
        const uint32_t mask = pso->blend[i].colorWriteMask & 0xFu;
        if (mask && pso->blend[i].blendEnable) return 0;
        colours |= mask << (4 * i);
    }
    const DepthStencilValues& ds = enc->raster.ds;
    StencilUse stencil[2]{};
    if (vk_format_has_stencil(enc->active_sig.ds)) {
        const StencilFace* const faces[2]{&ds.front, &ds.back};
        for (int f = 0; f < 2; ++f) {
            stencil[f] = {faces[f]->cmp, faces[f]->fail, faces[f]->depth_fail, faces[f]->pass, faces[f]->write_mask};
        }
    }
    return draw_order_class(ds.depth_cmp, ds.depth_write, stencil, colours);
}

VkPipeline draw_pipeline_or_put_off(MlrMTLRenderCommandEncoder* enc, const DrawCall& call) {
    const VkPipeline pipe = enc->bound_pipeline ? enc->bound_pipeline : draw_fallback_pipeline(enc, enc->active_pso);
    const bool put_off = pipe == VK_NULL_HANDLE && enc->pso_slot;
    if (pipe == VK_NULL_HANDLE && !put_off) return VK_NULL_HANDLE;
    const uint64_t order = order_of_draw(enc, call);
    // Those before it stay before it when it cannot change places with them.
    if (enc->postponed && (enc->postponed->order != order || (put_off && enc->postponed->draws.size() >= PostponedDraws::kMost))) {
        record_postponed(enc);
    }
    if (!put_off) return pipe;
    if (order == 0) {
        const bool wait = std::exchange(enc->draws_wait, true);
        enc_bind_pso_pipeline(enc, enc->active_pso);
        enc->draws_wait = wait;
        return enc->bound_pipeline;
    }
    if (!enc->postponed) {
        enc->postponed = new PostponedDraws;
        enc->postponed->order = order;
        enc->postponed->why = static_cast<DrawWait>(enc->pso_why);
        objc::set_object_dtor(enc, &render_encoder_dtor);  // an encoder the game never ends
    }
    PostponedDraw& d = enc->postponed->draws.emplace_back(*enc, call);
    if (ensure_bindless_infra()) resolve_draw_push_constants(enc, d.pc);
    return VK_NULL_HANDLE;
}

// The pipeline of the draw the encoder is about to make, before it takes the recording lock. Null: there is nothing to
// record now; the draw was left out or put off, or it has no pipeline.
inline VkPipeline draw_pipeline(MlrMTLRenderCommandEncoder* enc, const DrawCall& call) {
    if (enc->bound_pipeline && !enc->postponed) return enc->bound_pipeline;
    return draw_pipeline_or_put_off(enc, call);
}
