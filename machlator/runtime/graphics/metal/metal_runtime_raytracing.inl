// Metal acceleration structures on VK_KHR_acceleration_structure. Included by metal_runtime.cpp.
//
// Only what the game calls (tools/metal_sel_scan.py, docs/raytracing.md section 2): primitive structures of
// triangle geometry, instance structures whose instances are MTLIndirectAccelerationStructureInstanceDescriptor
// (type 3) with row- or column-major matrices, build / refit / compacted size / copy-and-compact. Everything else is refused
// with a log line naming it. Active only on a device created with ray queries (VkContext::supports_ray_query()).
namespace {  // the same unnamed namespace as the declarations of these hooks in metal_runtime.cpp
namespace rt {

constexpr uint64_t kAccelGpuIdBase = 0x30000001ULL;  // textures 0x1..., samplers 0x2...

// MTLAccelerationStructureUsage
constexpr uint64_t kUsageRefit = 1, kUsagePreferFastBuild = 2;

struct TriangleGeometryDesc : objc::ObjcObject {
    MlrMTLBuffer* vertex_buffer = nullptr;
    uint64_t vertex_offset = 0;
    uint64_t vertex_stride = 0;   // 0 = the format's size
    uint64_t vertex_format = 30;  // MTLAttributeFormatFloat3
    MlrMTLBuffer* index_buffer = nullptr;
    uint64_t index_offset = 0;
    uint64_t index_type = 1;  // MTLIndexTypeUInt32
    uint64_t triangle_count = 0;
    bool opaque = true;
    MlrMTLBuffer* transform_buffer = nullptr;
    uint64_t transform_offset = 0;
    uint64_t transform_layout = 0;  // MTLMatrixLayoutColumnMajor; the game sets RowMajor (1)
    uint64_t table_offset = 0;      // intersectionFunctionTableOffset (the game never sets it)
};
// MTLAccelerationStructureBoundingBoxGeometryDescriptor: procedural primitives, one MTLAxisAlignedBoundingBox
// (float min[3], max[3]: 24 bytes, VkAabbPositionsKHR's layout) per primitive. Control imports the class.
struct BoundingBoxGeometryDesc : objc::ObjcObject {
    MlrMTLBuffer* box_buffer = nullptr;
    uint64_t box_offset = 0;
    uint64_t box_stride = 24;  // sizeof(MTLAxisAlignedBoundingBox)
    uint64_t box_count = 0;
    bool opaque = true;
    uint64_t table_offset = 0;
};
struct PrimitiveDesc : objc::ObjcObject {
    uint64_t usage = 0;
    objc::ObjcObject* geometries = nullptr;  // retained NSArray of TriangleGeometryDesc / BoundingBoxGeometryDesc
};
struct InstanceDesc : objc::ObjcObject {
    uint64_t usage = 0;
    uint64_t instance_count = 0;
    MlrMTLBuffer* instance_buffer = nullptr;
    uint64_t instance_offset = 0;
    uint64_t instance_stride = 0;    // 0 = the descriptor type's size
    uint64_t descriptor_type = 0;    // MTLAccelerationStructureInstanceDescriptorType; the game sets Indirect (3)
    uint64_t matrix_layout = 0;      // MTLMatrixLayoutColumnMajor; Cyberpunk sets RowMajor (1), Control keeps 0
};
struct AccelStruct : objc::ObjcObject {
    VkAccelerationStructureKHR handle = VK_NULL_HANDLE;
    vk::VkAllocatedBuffer storage{};
    uint64_t size = 0;
    uint64_t gpu_id = 0;
    VkDeviceAddress address = 0;
    bool top_level = false;  // set by its first build
    bool built = false;      // a build (or a copy from a built structure) was encoded into it; guarded by g_accel_mtx
    uint64_t built_seq = 0;  // order of top-level builds (newest wins a descriptor slot)
};
struct AccelEncoder : objc::ObjcObject {
    MlrMTLCommandBuffer* cmd_buf = nullptr;
};
struct MTLAccelerationStructureSizes {
    uint64_t accelerationStructureSize, buildScratchBufferSize, refitScratchBufferSize;
};

objc::ObjcClass* g_cls_tri_geo = nullptr;
objc::ObjcClass* g_cls_bbox_geo = nullptr;
objc::ObjcClass* g_cls_prim_desc = nullptr;
objc::ObjcClass* g_cls_inst_desc = nullptr;
objc::ObjcClass* g_cls_accel = nullptr;
objc::ObjcClass* g_cls_accel_enc = nullptr;

std::mutex g_accel_mtx;                   // guards the table and the query pool below
std::vector<AccelStruct*> g_accel_table;  // index = gpu_id - kAccelGpuIdBase; nullptr = free
std::vector<uint32_t> g_accel_free;
uint64_t g_tlas_builds = 0;
VkQueryPool g_compact_pool = VK_NULL_HANDLE;  // ACCELERATION_STRUCTURE_COMPACTED_SIZE queries, used as a ring
constexpr uint32_t kCompactQueries = 4096;
uint32_t g_compact_next = 0;

bool available() { return g_vk && g_vk->device() != VK_NULL_HANDLE && g_vk->supports_ray_query(); }

// Once per `what`: something the game asked for that this file does not do.
void refuse(const char* what, uint64_t value) {
    static std::mutex mtx;
    static std::unordered_set<std::string> seen;
    std::lock_guard lock(mtx);
    if (!seen.insert(std::string(what) + ":" + std::to_string(value)).second) return;
    MLR_LOGE(kTag, "RT: %s = %llu is not supported (docs/raytracing.md, section 2)", what,
             static_cast<unsigned long long>(value));
}

uint64_t array_count(objc::ObjcObject* arr) {
    if (!arr) return 0;
    return reinterpret_cast<uint64_t (*)(void*, objc::SEL)>(objc::mlr_objc_msgSend)(arr, objc::register_selector("count"));
}
objc::ObjcObject* array_at(objc::ObjcObject* arr, uint64_t i) {
    return static_cast<objc::ObjcObject*>(reinterpret_cast<void* (*)(void*, objc::SEL, uint64_t)>(objc::mlr_objc_msgSend)(
        arr, objc::register_selector("objectAtIndex:"), i));
}

// The acceleration structure a gpuResourceID names (caller holds g_accel_mtx).
AccelStruct* accel_of_locked(uint64_t gpu_id) {
    if (gpu_id < kAccelGpuIdBase || gpu_id - kAccelGpuIdBase >= g_accel_table.size()) return nullptr;
    return g_accel_table[gpu_id - kAccelGpuIdBase];
}

// A Metal descriptor as a Vulkan build. `staging` receives the converted instance array of an instance descriptor
// when `with_data` is set (a build); a size query needs the counts only.
struct Build {
    VkAccelerationStructureBuildGeometryInfoKHR info{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    std::vector<VkAccelerationStructureGeometryKHR> geos;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    std::vector<uint32_t> counts;
    vk::VkAllocatedBuffer staging{};
    bool top_level = false;
};

bool translate(objc::ObjcObject* desc, Build& b, bool with_data) {
    if (!desc) return false;
    uint64_t usage = 0;
    if (desc->isa == g_cls_prim_desc) {
        auto* pd = static_cast<PrimitiveDesc*>(desc);
        usage = pd->usage;
        const uint64_t n = array_count(pd->geometries);
        for (uint64_t i = 0; i < n; ++i) {
            objc::ObjcObject* g = array_at(pd->geometries, i);
            if (g && g->isa == g_cls_bbox_geo) {
                const auto* bg = static_cast<const BoundingBoxGeometryDesc*>(g);
                const uint64_t stride = bg->box_stride ? bg->box_stride : 24;
                if (stride % 8 != 0) {  // VkAccelerationStructureGeometryAabbsDataKHR::stride must be a multiple of 8
                    refuse("bounding box geometry boundingBoxStride (not a multiple of 8)", stride);
                    return false;
                }
                VkAccelerationStructureGeometryKHR vg{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
                vg.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
                vg.flags = bg->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
                auto& a = vg.geometry.aabbs;
                a.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR;
                a.stride = stride;
                if (with_data) {
                    if (!bg->box_buffer || bg->box_buffer->vk_buf.device_address == 0) {
                        refuse("bounding box geometry without a buffer, index", i);
                        return false;
                    }
                    a.data.deviceAddress = bg->box_buffer->vk_buf.device_address + bg->box_offset;
                }
                b.geos.push_back(vg);
                b.ranges.push_back({static_cast<uint32_t>(bg->box_count), 0, 0, 0});
                b.counts.push_back(static_cast<uint32_t>(bg->box_count));
                continue;
            }
            if (!g || g->isa != g_cls_tri_geo) {
                refuse("a geometry descriptor that is not triangle geometry, index", i);
                return false;
            }
            const auto* tg = static_cast<const TriangleGeometryDesc*>(g);
            const MtlVertexFormatInfo vf = mtl_vertex_format_info(tg->vertex_format);
            if (vf.vk == VK_FORMAT_UNDEFINED) {
                refuse("triangle geometry vertexFormat", tg->vertex_format);
                return false;
            }
            if (tg->transform_buffer && tg->transform_layout != 1) {
                refuse("triangle geometry transformationMatrixLayout (only RowMajor)", tg->transform_layout);
                return false;
            }
            const uint64_t stride = tg->vertex_stride ? tg->vertex_stride : 12;
            VkAccelerationStructureGeometryKHR vg{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            vg.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            vg.flags = tg->opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
            auto& t = vg.geometry.triangles;
            t.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
            t.vertexFormat = vf.vk;
            t.vertexStride = stride;
            t.indexType = !tg->index_buffer ? VK_INDEX_TYPE_NONE_KHR
                                            : (tg->index_type == 0 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
            // Metal has no vertex count: the bound is what the buffer holds from the offset on.
            uint64_t max_vertex = tg->triangle_count * 3;
            if (tg->vertex_buffer && tg->vertex_buffer->vk_buf.size > tg->vertex_offset) {
                max_vertex = (tg->vertex_buffer->vk_buf.size - tg->vertex_offset) / stride;
            }
            t.maxVertex = static_cast<uint32_t>(max_vertex ? max_vertex - 1 : 0);
            if (with_data) {
                if (!tg->vertex_buffer || tg->vertex_buffer->vk_buf.device_address == 0) {
                    refuse("triangle geometry without a vertex buffer, index", i);
                    return false;
                }
                t.vertexData.deviceAddress = tg->vertex_buffer->vk_buf.device_address + tg->vertex_offset;
                // An index or transform buffer without a GPU address (no Vulkan buffer behind it) would be read at
                // address 0 + offset by the build.
                if ((tg->index_buffer && tg->index_buffer->vk_buf.device_address == 0) ||
                    (tg->transform_buffer && tg->transform_buffer->vk_buf.device_address == 0)) {
                    refuse("triangle geometry index / transformation buffer without a GPU address, index", i);
                    return false;
                }
                if (tg->index_buffer) t.indexData.deviceAddress = tg->index_buffer->vk_buf.device_address + tg->index_offset;
            }
            // Vulkan sizes a build by whether there is a transform, not by its address.
            if (tg->transform_buffer) {
                t.transformData.deviceAddress = tg->transform_buffer->vk_buf.device_address + tg->transform_offset;
            }
            b.geos.push_back(vg);
            b.ranges.push_back({static_cast<uint32_t>(tg->triangle_count), 0, 0, 0});
            b.counts.push_back(static_cast<uint32_t>(tg->triangle_count));
        }
        b.info.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        // Metal compacts any primitive structure on request, so every one is built to allow it.
        b.info.flags = VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    } else if (desc->isa == g_cls_inst_desc) {
        auto* id = static_cast<InstanceDesc*>(desc);
        usage = id->usage;
        if (id->descriptor_type != 3) {
            refuse("instanceDescriptorType (only Indirect)", id->descriptor_type);
            return false;
        }
        // MTLMatrixLayout: 0 ColumnMajor (Metal's default; Control leaves it, 0.1.100 log), 1 RowMajor (Cyberpunk).
        // The instance array is converted on the CPU anyway, so a column-major transform is transposed there.
        if (id->matrix_layout > 1) {
            refuse("instanceTransformationMatrixLayout", id->matrix_layout);
            return false;
        }
        const bool column_major = id->matrix_layout == 0;
        VkAccelerationStructureGeometryKHR vg{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        vg.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        vg.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
        const uint32_t count = static_cast<uint32_t>(id->instance_count);
        if (with_data && count != 0) {
            // MTLIndirectAccelerationStructureInstanceDescriptor (72 bytes): float[12] row-major 3x4 transform,
            // u32 options, u32 mask, u32 intersectionFunctionTableOffset, u32 userID, u64 accelerationStructureID.
            // VkAccelerationStructureInstanceKHR (64 bytes): the same transform, 24-bit custom index + 8-bit mask,
            // 24-bit shader binding table offset + 8-bit flags, u64 device address. The option bits (disable
            // culling 1, counter-clockwise front 2, opaque 4, non-opaque 8) have the same values in both.
            // The instance buffer is read here, on the CPU, when the build is encoded: the game must have written
            // it by then (it does on a Mac too, unless a shader fills it; that case would show up as garbage).
            const uint64_t stride = id->instance_stride ? id->instance_stride : 72;
            // A Private instance buffer has no host mapping since M2 (phase 3): mapped here on first use.
            MlrMTLBuffer* src_buf = const_cast<MlrMTLBuffer*>(id->instance_buffer);
            const void* src_map = src_buf ? g_vk->map_lazily(src_buf->vk_buf) : nullptr;
            if (!src_buf || !src_map || id->instance_offset + stride * count > src_buf->vk_buf.size) {
                refuse("instance descriptor buffer missing, unmapped or too small for instanceCount", count);
                return false;
            }
            if (!g_vk->create_buffer(sizeof(VkAccelerationStructureInstanceKHR) * count, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, b.staging) ||
                !b.staging.mapped) {
                MLR_LOGE(kTag, "RT: no memory for %u converted instances", count);
                return false;
            }
            const uint8_t* src = static_cast<const uint8_t*>(src_map) + id->instance_offset;
            auto* dst = static_cast<VkAccelerationStructureInstanceKHR*>(b.staging.mapped);
            uint32_t unknown = 0, wide_ids = 0;
            std::lock_guard lock(g_accel_mtx);
            for (uint32_t i = 0; i < count; ++i, src += stride) {
                uint32_t f[4];
                uint64_t as_id;
                std::memcpy(f, src + 48, 16);
                std::memcpy(&as_id, src + 64, 8);
                VkAccelerationStructureInstanceKHR vi{};
                if (column_major) {
                    // MTLPackedFloat4x3: four columns of three floats (the last is the translation);
                    // VkTransformMatrixKHR: three rows of four.
                    float m[12];
                    std::memcpy(m, src, 48);
                    for (int r = 0; r < 3; ++r) {
                        for (int c = 0; c < 4; ++c) vi.transform.matrix[r][c] = m[c * 3 + r];
                    }
                } else {
                    std::memcpy(&vi.transform, src, 48);
                }
                vi.flags = f[0] & 0xF;
                vi.mask = f[1] & 0xFF;
                vi.instanceShaderBindingTableRecordOffset = f[2] & 0xFFFFFF;
                vi.instanceCustomIndex = f[3] & 0xFFFFFF;
                wide_ids += f[3] > 0xFFFFFF;
                const AccelStruct* blas = accel_of_locked(as_id);
                vi.accelerationStructureReference = blas ? blas->address : 0;  // 0 = an inactive instance
                unknown += as_id != 0 && !blas;
                dst[i] = vi;
            }
            if (unknown) refuse("instances naming an acceleration structure that does not exist, count", unknown);
            if (wide_ids) refuse("instance userID above 24 bits (Vulkan keeps 24), count", wide_ids);
            vg.geometry.instances.data.deviceAddress = b.staging.device_address;
        }
        b.geos.push_back(vg);
        b.ranges.push_back({count, 0, 0, 0});
        b.counts.push_back(count);
        b.info.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        b.top_level = true;
    } else {
        refuse("an acceleration structure descriptor of an unknown class", 0);
        return false;
    }
    if (usage & kUsageRefit) b.info.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    b.info.flags |= (usage & kUsagePreferFastBuild) ? VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR
                                                    : VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    b.info.geometryCount = static_cast<uint32_t>(b.geos.size());
    b.info.pGeometries = b.geos.data();
    return true;
}

MTLAccelerationStructureSizes dev_accel_sizes(MlrMTLDevice*, objc::SEL, objc::ObjcObject* desc) {
    Build b;
    if (!available() || !translate(desc, b, false)) return {0, 0, 0};
    VkAccelerationStructureBuildSizesInfoKHR sz{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(g_vk->device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &b.info,
                                            b.counts.data(), &sz);
    // The scratch buffer is the game's, at an offset of its choice: the build rounds the address up to the
    // device's alignment, so the sizes it is told include that slack.
    const uint64_t slack = g_vk->accel_scratch_alignment();
    return {sz.accelerationStructureSize, sz.buildScratchSize + slack, sz.updateScratchSize + slack};
}

void accel_dtor(objc::ObjcObject* obj) {
    auto* a = static_cast<AccelStruct*>(obj);
    {
        std::lock_guard lock(g_accel_mtx);
        if (a->gpu_id >= kAccelGpuIdBase && a->gpu_id - kAccelGpuIdBase < g_accel_table.size()) {
            g_accel_table[a->gpu_id - kAccelGpuIdBase] = nullptr;
            g_accel_free.push_back(static_cast<uint32_t>(a->gpu_id - kAccelGpuIdBase));
        }
    }
    if (a->handle == VK_NULL_HANDLE && a->storage.buffer == VK_NULL_HANDLE) return;
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    d.buf = a->storage;
    d.accel = a->handle;
    std::lock_guard lock(g_release_mtx);
    g_releases.push_back(std::move(d));
}

// -[MTLDevice newAccelerationStructureWithSize:] (also on MTLHeap). The kind is not known yet: Vulkan's generic
// type leaves it to the first build.
void* dev_new_accel(MlrMTLDevice*, objc::SEL, uint64_t size) {
    if (!available() || size == 0) {
        MLR_LOGE(kTag, "RT: newAccelerationStructureWithSize:%llu refused (ray queries %s)",
                 static_cast<unsigned long long>(size), available() ? "on" : "off");
        return nullptr;
    }
    auto* a = alloc_with_defaults<AccelStruct>(g_cls_accel);
    a->size = size;
    if (!g_vk->create_buffer(size, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR,
                             VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, a->storage)) {
        MLR_LOGE(kTag, "RT: no memory for an acceleration structure of %llu bytes", static_cast<unsigned long long>(size));
        objc::release_object(a);
        return nullptr;
    }
    VkAccelerationStructureCreateInfoKHR ci{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR};
    ci.buffer = a->storage.buffer;
    ci.size = size;
    ci.type = VK_ACCELERATION_STRUCTURE_TYPE_GENERIC_KHR;
    if (vkCreateAccelerationStructureKHR(g_vk->device(), &ci, nullptr, &a->handle) != VK_SUCCESS) {
        MLR_LOGE(kTag, "RT: vkCreateAccelerationStructureKHR failed for %llu bytes", static_cast<unsigned long long>(size));
        g_vk->destroy_buffer(a->storage);
        objc::release_object(a);
        return nullptr;
    }
    VkAccelerationStructureDeviceAddressInfoKHR ai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR};
    ai.accelerationStructure = a->handle;
    a->address = vkGetAccelerationStructureDeviceAddressKHR(g_vk->device(), &ai);
    {
        std::lock_guard lock(g_accel_mtx);
        uint32_t idx;
        if (!g_accel_free.empty()) {
            idx = g_accel_free.back();
            g_accel_free.pop_back();
        } else {
            idx = static_cast<uint32_t>(g_accel_table.size());
            g_accel_table.push_back(nullptr);
        }
        g_accel_table[idx] = a;
        a->gpu_id = kAccelGpuIdBase + idx;
    }
    objc::set_object_dtor(a, &accel_dtor);
    return a;
}

void* cb_accel_encoder(MlrMTLCommandBuffer* cb, objc::SEL) {
    auto* e = static_cast<AccelEncoder*>(objc::alloc_object(g_cls_accel_enc, sizeof(AccelEncoder)));
    e->cmd_buf = cb;
    if (cb) {
        RecGuard rg(cb);
        flush_compute_writes_locked(cb);  // the buffers a build reads may have been written by dispatches / copies
        ++cb->enc_since_rp;
    }
    return adopt_cb_transient(cb, e);
}

bool encoder_ready(const AccelEncoder* e, const char* what) {
    if (available() && e && e->cmd_buf && e->cmd_buf->cmd != VK_NULL_HANDLE) return true;
    refuse(what, 0);
    return false;
}

// What the game asks to be built, once per 10 s while it builds anything. The sizes decide what a driver has to
// carry: Turnip's A8xx stack builds a structure correctly up to 8192 leaves and hangs above (docs/raytracing.md,
// section 4), so the counts above that line are the part of the scene such a driver cannot take as it is.
constexpr uint32_t kTurnipLeafLimit = 8192;
void note_build(const Build& b, bool refit) {
    struct Stats {
        uint64_t blas_builds = 0, blas_refits = 0, triangles = 0, blas_large = 0, tlas_builds = 0, tlas_large = 0;
        uint32_t blas_max = 0, geos_max = 0, tlas_last = 0, tlas_max = 0;
    };
    static Stats s;
    static std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    uint64_t leaves = 0;
    for (uint32_t c : b.counts) leaves += c;
    std::lock_guard lock(g_accel_mtx);
    if (b.top_level) {
        ++s.tlas_builds;
        s.tlas_last = static_cast<uint32_t>(leaves);
        s.tlas_max = std::max(s.tlas_max, s.tlas_last);
        s.tlas_large += leaves > kTurnipLeafLimit;
    } else {
        ++(refit ? s.blas_refits : s.blas_builds);
        s.triangles += leaves;
        s.blas_max = std::max(s.blas_max, static_cast<uint32_t>(leaves));
        s.geos_max = std::max(s.geos_max, static_cast<uint32_t>(b.counts.size()));
        s.blas_large += leaves > kTurnipLeafLimit;
    }
    const auto now = std::chrono::steady_clock::now();
    const double sec = std::chrono::duration<double>(now - since).count();
    if (sec < 10.0) return;
    MLR_LOGI(kTag, "RT structures %.1fs: bottom-level %llu builds + %llu refits, %llu triangles (largest %u, %llu "
             "above %u, up to %u geometries) | top-level %llu builds, %u instances in the last, largest %u (%llu "
             "above %u)", sec, static_cast<unsigned long long>(s.blas_builds),
             static_cast<unsigned long long>(s.blas_refits), static_cast<unsigned long long>(s.triangles), s.blas_max,
             static_cast<unsigned long long>(s.blas_large), kTurnipLeafLimit, s.geos_max,
             static_cast<unsigned long long>(s.tlas_builds), s.tlas_last, s.tlas_max,
             static_cast<unsigned long long>(s.tlas_large), kTurnipLeafLimit);
    s = Stats{};
    since = now;
}

// Acceleration-structure work as a GPU unit of its own (diagnosis 2026-12-01, docs/workarounds.md section 23). Before,
// a build, refit, copy or size query had no breadcrumb: its GPU time went to the next dispatch / render pass in the
// "GPU top" rows, and when the driver hung inside a build the DEVICE_LOST dump blamed that unit's shader (on DD-Turnip
// v1.0.0 cs:1f1b7b125ade, a plain scatter, which then counted towards running as a stub). Each operation is now a
// unit whose description starts with "accel <kind> <level>": profile_unit_key gives each kind one row, and
// dump_breadcrumbs never auto-disables a shader for a hang in or right behind one. `trace_item` names the kind in the
// command buffer's fault trace ("Last 8 submitted command buffers"; consecutive equal items collapse). `stages`: where
// the recorded command runs; in forensic mode the breadcrumb's slot write waits for them, so a landed breadcrumb means
// the operation finished. Caller holds the command buffer's RecGuard.
void accel_unit_locked(MlrMTLCommandBuffer* cb, VkPipelineStageFlags stages, const char* trace_item, std::string desc)
    MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    trace_cb(cb, trace_item);
    cb->last_traced_pso.store(nullptr, std::memory_order_relaxed);  // the next dispatch names its shader again
    if (!bc_wanted(cb)) return;
    if (g_bc_forensic) {
        vkCmdPipelineBarrier(cb->cmd, stages, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 0, nullptr);
    }
    breadcrumb(cb, cb->cmd, std::move(desc));
}

// Once per kind: work on a structure that no build was encoded for before it (recording order; the driver reads an
// empty or stale structure), or a build into memory smaller than the driver asks for.
void warn_accel_once(const char* kind, const std::string& detail) {
    static std::mutex mtx;
    static std::unordered_set<std::string> seen;
    {
        std::lock_guard lock(mtx);
        if (!seen.insert(kind).second) return;
    }
    MLR_LOGE(kTag, "RT: %s (%s); logged once", kind, detail.c_str());
}

// build (src == nullptr) or refit of `dst` from `src`.
void encode_build(AccelEncoder* e, AccelStruct* src, AccelStruct* dst, objc::ObjcObject* desc, MlrMTLBuffer* scratch,
                  uint64_t scratch_offset) {
    if (!encoder_ready(e, "acceleration structure build outside a command buffer") || !dst || !scratch) return;
    Build b;
    if (!translate(desc, b, true)) return;
    note_build(b, src != nullptr);
    const uint64_t align = g_vk->accel_scratch_alignment();
    b.info.mode = src ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    b.info.srcAccelerationStructure = src ? src->handle : VK_NULL_HANDLE;
    b.info.dstAccelerationStructure = dst->handle;
    b.info.scratchData.deviceAddress = (scratch->vk_buf.device_address + scratch_offset + align - 1) / align * align;
    // What the driver needs against what the game gave (the game sizes both from dev_accel_sizes): a build past the
    // end of either writes into other memory.
    VkAccelerationStructureBuildSizesInfoKHR need{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR};
    vkGetAccelerationStructureBuildSizesKHR(g_vk->device(), VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &b.info,
                                            b.counts.data(), &need);
    const uint64_t scratch_used = b.info.scratchData.deviceAddress - scratch->vk_buf.device_address;
    const uint64_t scratch_have = scratch->vk_buf.size > scratch_used ? scratch->vk_buf.size - scratch_used : 0;
    const uint64_t scratch_need = src ? need.updateScratchSize : need.buildScratchSize;
    uint64_t leaves = 0;
    for (uint32_t c : b.counts) leaves += c;
    bool src_built = true;
    if (src) {
        std::lock_guard lock(g_accel_mtx);
        src_built = src->built;
    }
    char txt[288];
    std::snprintf(txt, sizeof(txt), "accel %s %s id=0x%llx", src ? "refit" : "build", b.top_level ? "TLAS" : "BLAS",
                  static_cast<unsigned long long>(dst->gpu_id));
    std::string desc_str = txt;
    if (src && src != dst) {
        std::snprintf(txt, sizeof(txt), " from=0x%llx", static_cast<unsigned long long>(src->gpu_id));
        desc_str += txt;
    }
    std::snprintf(txt, sizeof(txt), " %s=%llu geos=%zu flags=0x%x struct=%llu/%llu scratch=%llu/%llu%s%s%s",
                  b.top_level ? "instances" : "tris", static_cast<unsigned long long>(leaves), b.counts.size(),
                  static_cast<unsigned>(b.info.flags), static_cast<unsigned long long>(need.accelerationStructureSize),
                  static_cast<unsigned long long>(dst->size), static_cast<unsigned long long>(scratch_need),
                  static_cast<unsigned long long>(scratch_have), leaves == 0 ? " EMPTY" : "",
                  need.accelerationStructureSize > dst->size || scratch_need > scratch_have ? " TOO SMALL" : "",
                  src_built ? "" : " SOURCE NEVER BUILT");
    desc_str += txt;
    if (need.accelerationStructureSize > dst->size) warn_accel_once("a build into a structure smaller than it needs", desc_str);
    if (scratch_need > scratch_have) warn_accel_once("a build with less scratch memory than it needs", desc_str);
    if (!src_built) warn_accel_once("a refit of a structure no build was encoded for", desc_str);
    const VkAccelerationStructureBuildRangeInfoKHR* ranges = b.ranges.data();
    {
        RecGuard rg(e->cmd_buf);
        flush_compute_writes_locked(e->cmd_buf);
        vkCmdBuildAccelerationStructuresKHR(e->cmd_buf->cmd, 1, &b.info, &ranges);
        // Later commands of this command buffer read the structure (a top-level build its instances' structures,
        // a dispatch the top level), and the next build may reuse the scratch memory.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                           VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(e->cmd_buf->cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
        accel_unit_locked(e->cmd_buf, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          b.top_level ? (src ? "as:tlas-refit" : "as:tlas-build") : (src ? "as:blas-refit" : "as:blas-build"),
                          std::move(desc_str));
    }
    if (b.staging.buffer != VK_NULL_HANDLE) {  // the converted instances live until the GPU has run the build
        DeferredRelease d;
        d.ticket = make_retire_ticket();
        d.buf = b.staging;
        std::lock_guard lock(g_release_mtx);
        g_releases.push_back(std::move(d));
    }
    std::lock_guard lock(g_accel_mtx);
    dst->built = true;
    if (b.top_level) {
        dst->top_level = true;
        dst->built_seq = ++g_tlas_builds;
    }
}

void enc_build(AccelEncoder* e, objc::SEL, AccelStruct* dst, objc::ObjcObject* desc, MlrMTLBuffer* scratch, uint64_t off) {
    encode_build(e, nullptr, dst, desc, scratch, off);
}
void enc_refit(AccelEncoder* e, objc::SEL, AccelStruct* src, objc::ObjcObject* desc, AccelStruct* dst,
               MlrMTLBuffer* scratch, uint64_t off) {
    if (!src) return;
    encode_build(e, src, dst ? dst : src, desc, scratch, off);  // destination nil = refit in place
}

// writeCompactedAccelerationStructureSize:toBuffer:offset:sizeDataType: - the size lands in the buffer when the GPU
// gets there, as on Metal: a query, then a copy of its result.
void enc_write_compacted(AccelEncoder* e, objc::SEL, AccelStruct* a, MlrMTLBuffer* buf, uint64_t offset, uint64_t data_type) {
    if (!encoder_ready(e, "compacted size query outside a command buffer") || !a || !buf) return;
    const bool wide = data_type == 0x55;  // MTLDataTypeULong (the game); MTLDataTypeUInt = 0x21
    if (!wide && data_type != 0x21) {
        refuse("writeCompactedAccelerationStructureSize sizeDataType", data_type);
        return;
    }
    uint32_t query;
    {
        std::lock_guard lock(g_accel_mtx);
        if (g_compact_pool == VK_NULL_HANDLE) {
            VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
            qi.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
            qi.queryCount = kCompactQueries;
            if (vkCreateQueryPool(g_vk->device(), &qi, nullptr, &g_compact_pool) != VK_SUCCESS) {
                MLR_LOGE(kTag, "RT: vkCreateQueryPool(compacted size) failed");
                g_compact_pool = VK_NULL_HANDLE;
                return;
            }
        }
        query = g_compact_next;
        g_compact_next = (g_compact_next + 1) % kCompactQueries;
    }
    bool built, top_level;
    {
        std::lock_guard lock(g_accel_mtx);
        built = a->built;
        top_level = a->top_level;
    }
    char txt[128];
    std::snprintf(txt, sizeof(txt), "accel size-query %s id=0x%llx%s", top_level ? "TLAS" : "BLAS",
                  static_cast<unsigned long long>(a->gpu_id), built ? "" : " NEVER BUILT");
    if (!built) warn_accel_once("a compacted-size query of a structure no build was encoded for", txt);
    uint64_t wb, we;
    xfer_range(buf->vk_buf, offset, wide ? 8 : 4, wb, we);
    RecGuard rg(e->cmd_buf);
    flush_compute_writes_locked(e->cmd_buf);
    vkCmdResetQueryPool(e->cmd_buf->cmd, g_compact_pool, query, 1);
    vkCmdWriteAccelerationStructuresPropertiesKHR(e->cmd_buf->cmd, 1, &a->handle,
                                                  VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, g_compact_pool, query);
    // The copy of the result is a transfer write into the game's buffer, ordered and made visible like the blit
    // encoder's buffer copies.
    xfer_begin_locked(e->cmd_buf, 0, 0, wb, we);
    vkCmdCopyQueryPoolResults(e->cmd_buf->cmd, g_compact_pool, query, 1, buf->vk_buf.buffer, offset, wide ? 8 : 4,
                              (wide ? VK_QUERY_RESULT_64_BIT : 0) | VK_QUERY_RESULT_WAIT_BIT);
    accel_unit_locked(e->cmd_buf, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_TRANSFER_BIT,
                      "as:size-query", txt);
}

void enc_copy(AccelEncoder* e, AccelStruct* src, AccelStruct* dst, bool compact) {
    if (!encoder_ready(e, "acceleration structure copy outside a command buffer") || !src || !dst) return;
    VkCopyAccelerationStructureInfoKHR ci{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    ci.src = src->handle;
    ci.dst = dst->handle;
    ci.mode = compact ? VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR : VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
    bool src_built, src_top;
    {
        std::lock_guard lock(g_accel_mtx);
        src_built = src->built;
        src_top = src->top_level;
    }
    char txt[160];
    std::snprintf(txt, sizeof(txt), "accel %s %s id=0x%llx from=0x%llx size=%llu->%llu%s", compact ? "compact" : "clone",
                  src_top ? "TLAS" : "BLAS", static_cast<unsigned long long>(dst->gpu_id),
                  static_cast<unsigned long long>(src->gpu_id), static_cast<unsigned long long>(src->size),
                  static_cast<unsigned long long>(dst->size), src_built ? "" : " SOURCE NEVER BUILT");
    if (!src_built) warn_accel_once("a copy from a structure no build was encoded for", txt);
    {
        RecGuard rg(e->cmd_buf);
        vkCmdCopyAccelerationStructureKHR(e->cmd_buf->cmd, &ci);
        // As after a build (encode_build): a later build reads the copy (a top level its instances), a dispatch traces
        // it. Up to 2026-12-09 nothing ordered the copy's writes before those reads.
        VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        mb.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
        mb.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
                           VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(e->cmd_buf->cmd, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                             VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                             0, 1, &mb, 0, nullptr, 0, nullptr);
        accel_unit_locked(e->cmd_buf, VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                          compact ? "as:compact" : "as:clone", txt);
    }
    std::lock_guard lock(g_accel_mtx);
    dst->built = src->built;
    dst->top_level = src->top_level;
    if (dst->top_level) dst->built_seq = ++g_tlas_builds;
}

// The top-level structures for the descriptor array of ray tracing pipelines (metal_shaders.hpp, kRtAccelSlots):
// slot = gpuResourceID & (kRtAccelSlots - 1). An empty slot gets the newest top-level structure (with one scene
// structure alive, whatever id it has is found). Returns false when there is none at all.
bool top_level_slots(VkAccelerationStructureKHR out[kRtAccelSlots]) {
    std::lock_guard lock(g_accel_mtx);
    const AccelStruct* slot[kRtAccelSlots] = {};
    const AccelStruct* newest = nullptr;
    for (const AccelStruct* a : g_accel_table) {
        if (!a || !a->top_level) continue;
        const AccelStruct*& s = slot[a->gpu_id & (kRtAccelSlots - 1)];
        if (s) refuse("two live top-level structures share a descriptor slot, slot", a->gpu_id & (kRtAccelSlots - 1));
        if (!s || a->built_seq > s->built_seq) s = a;
        if (!newest || a->built_seq > newest->built_seq) newest = a;
    }
    if (!newest) return false;
    for (uint32_t i = 0; i < kRtAccelSlots; ++i) out[i] = (slot[i] ? slot[i] : newest)->handle;
    return true;
}

// ---- Ray tracing pipelines: linked functions, function tables, the set of top-level structures ----
//
// A kernel that traces rays (MlrMTLFunction::rt_kernel) is translated a second time when its pipeline is created,
// together with the functions of the descriptor's MTLLinkedFunctions (air_rt_link.cpp). A function's index in that
// list + 1 is its id: what a function handle carries and what a function table stores.

struct FunctionDesc : objc::ObjcObject {  // MTLFunctionDescriptor
    objc::ObjcObject* name = nullptr;  // retained NSString
    objc::ObjcObject* specialized_name = nullptr;
    objc::ObjcObject* constant_values = nullptr;
    uint64_t options = 0;
};
struct LinkedFunctions : objc::ObjcObject {
    objc::ObjcObject* functions = nullptr;  // retained NSArray of MlrMTLFunction
};
struct FunctionHandle : objc::ObjcObject {
    uint32_t id = 0;
};
struct FunctionTableDesc : objc::ObjcObject {
    uint64_t function_count = 0;
};
// A visible or intersection function table: { u32 count; u32 id[count]; u32 zero; } in GPU memory, its address is
// the table's gpuResourceID (metal_shaders.hpp).
struct FunctionTable : objc::ObjcObject {
    vk::VkAllocatedBuffer buf{};
    uint32_t count = 0;
};

objc::ObjcClass* g_cls_fn_desc = nullptr;
objc::ObjcClass* g_cls_linked = nullptr;
objc::ObjcClass* g_cls_fn_handle = nullptr;
objc::ObjcClass* g_cls_vft_desc = nullptr;
objc::ObjcClass* g_cls_ift_desc = nullptr;
objc::ObjcClass* g_cls_fn_table = nullptr;

void set_retained(objc::ObjcObject*& slot, objc::ObjcObject* v) {
    if (slot == v) return;
    if (v) objc::retain_object(v);
    if (slot) objc::release_object(slot);
    slot = v;
}

std::vector<MlrMTLFunction*> linked_functions_of(objc::ObjcObject* linked) {
    std::vector<MlrMTLFunction*> out;
    objc::ObjcObject* arr = (linked && linked->isa == g_cls_linked) ? static_cast<LinkedFunctions*>(linked)->functions : nullptr;
    const uint64_t n = array_count(arr);
    for (uint64_t i = 0; i < n; ++i) out.push_back(valid_fn(static_cast<MlrMTLFunction*>(array_at(arr, i))));
    return out;
}

std::mutex g_set_mtx;  // guards everything below
VkDescriptorSetLayout g_set_layout = VK_NULL_HANDLE;
VkPipelineLayout g_pipeline_layout = VK_NULL_HANDLE;
// The set is rewritten only when the top-level structures change (a structure created or freed, not rebuilt), and
// each rewrite takes another set of the ring: command buffers in flight keep the ones they were recorded with. A set
// that stops being the current one gets a retire ticket (make_retire_ticket: command buffers that bound it may still
// be recording, or queued); it is written again only once that ticket is ready. Up to 0.1.214 the ring was reused
// round-robin with no such check, i.e. a set still read by a pending command buffer could be rewritten.
// No set free: the ring grows by kSetRing sets (a pool of their own), logged. It never waits for one: the caller
// records under RecGuard (g_vk_cmd_mtx shared), and a ticket only advances through commits and presents, which a
// recording thread must not wait for (presenting commits take that lock exclusively).
constexpr uint32_t kSetRing = 64;              // sets per descriptor pool
constexpr uint32_t kSetRingMax = 16 * kSetRing;  // beyond this the dispatch is dropped (logged): something leaks
struct SetSlot {
    VkDescriptorSet set = VK_NULL_HANDLE;
    bool used = false;      // written at least once
    RetireTicket ticket{};  // taken when it stopped being the current set
};
std::vector<SetSlot> g_sets;
std::vector<VkDescriptorPool> g_set_pools;
uint32_t g_set_cur = UINT32_MAX;
VkAccelerationStructureKHR g_set_content[kRtAccelSlots]{};
uint64_t g_set_rewrites = 0;  // statistics for the log lines below
uint64_t g_set_skipped = 0;   // sets passed over because their ticket was not ready yet
uint64_t g_set_dropped = 0;   // dispatches dropped with the ring at kSetRingMax

// Adds kSetRing sets, from a descriptor pool of their own, to the ring (caller holds g_set_mtx).
bool grow_sets_locked(VkDevice dev) {
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kSetRing * kRtAccelSlots};
    VkDescriptorPoolCreateInfo pi{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    pi.maxSets = kSetRing;
    pi.poolSizeCount = 1;
    pi.pPoolSizes = &ps;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(dev, &pi, nullptr, &pool) != VK_SUCCESS) return false;
    VkDescriptorSetLayout per_set[kSetRing];
    for (VkDescriptorSetLayout& l : per_set) l = g_set_layout;
    VkDescriptorSet sets[kSetRing]{};
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    ai.descriptorPool = pool;
    ai.descriptorSetCount = kSetRing;
    ai.pSetLayouts = per_set;
    if (vkAllocateDescriptorSets(dev, &ai, sets) != VK_SUCCESS) {
        vkDestroyDescriptorPool(dev, pool, nullptr);
        return false;
    }
    g_set_pools.push_back(pool);
    for (VkDescriptorSet s : sets) g_sets.push_back(SetSlot{s});
    return true;
}

// The set to write the new top-level structures into: the first one after the current set (the oldest first) that
// no command buffer can still use; the ring grows when there is none. UINT32_MAX = none (logged).
uint32_t free_set_locked() {
    const uint32_t n = static_cast<uint32_t>(g_sets.size());
    const uint32_t start = g_set_cur == UINT32_MAX ? 0 : g_set_cur + 1;
    for (uint32_t k = 0; k < n; ++k) {
        const uint32_t i = (start + k) % n;
        if (i == g_set_cur) continue;
        SetSlot& s = g_sets[i];
        if (!s.used || retire_ticket_ready(s.ticket)) return i;
        ++g_set_skipped;
    }
    if (n + kSetRing <= kSetRingMax && grow_sets_locked(g_vk->device())) {
        MLR_LOGW(kTag, "RT: none of the %u sets of top-level structures is retired yet (rewrite %llu, %llu sets passed "
                 "over so far; present %llu, submission %llu, completed %llu): ring grown to %u sets", n,
                 static_cast<unsigned long long>(g_set_rewrites + 1), static_cast<unsigned long long>(g_set_skipped),
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_last_submitted_seq.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_completed_seq.load(std::memory_order_acquire)), n + kSetRing);
        return n;  // the first of the new sets
    }
    if (g_set_dropped++ % 100 == 0) {
        MLR_LOGE(kTag, "RT: none of the %u sets of top-level structures is retired and the ring cannot grow (limit %u): "
                 "ray tracing dispatch dropped (%llu so far; present %llu, submission %llu, completed %llu)", n,
                 kSetRingMax, static_cast<unsigned long long>(g_set_dropped),
                 static_cast<unsigned long long>(g_present_count.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_last_submitted_seq.load(std::memory_order_relaxed)),
                 static_cast<unsigned long long>(g_completed_seq.load(std::memory_order_acquire)));
    }
    return UINT32_MAX;
}

static_assert(kRtAccelSet == 1, "the ray tracing pipeline layout is [shared set 0, top-level structures]");

// The layout of ray tracing pipelines: the shared bindless set, the same push constants, and the array of top-level
// structures as a second set. Compatible with g_shared_pipeline_layout for set 0, so everything the compute encoder
// binds through that layout stays valid. VK_NULL_HANDLE when ray queries are off or creation failed (logged).
VkPipelineLayout pipeline_layout() {
    std::lock_guard lock(g_set_mtx);
    if (g_pipeline_layout != VK_NULL_HANDLE || !available() || g_bindless_set_layout == VK_NULL_HANDLE) {
        return g_pipeline_layout;
    }
    VkDevice dev = g_vk->device();
    const VkDescriptorSetLayoutBinding b{kRtAccelBinding, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, kRtAccelSlots,
                                         VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo li{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    li.bindingCount = 1;
    li.pBindings = &b;
    const VkPushConstantRange pcr{VK_SHADER_STAGE_ALL, 0, sizeof(PushConstantsData)};
    VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    pl.setLayoutCount = 2;
    pl.pushConstantRangeCount = 1;
    pl.pPushConstantRanges = &pcr;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    // A retry after a failure keeps what the earlier attempt created (the sets belong to g_set_layout).
    bool ok = (g_set_layout != VK_NULL_HANDLE ||
               vkCreateDescriptorSetLayout(dev, &li, nullptr, &g_set_layout) == VK_SUCCESS) &&
              (!g_sets.empty() || grow_sets_locked(dev));
    if (ok) {
        const VkDescriptorSetLayout sets[2] = {g_bindless_set_layout, g_set_layout};
        pl.pSetLayouts = sets;
        ok = vkCreatePipelineLayout(dev, &pl, nullptr, &layout) == VK_SUCCESS;
    }
    if (!ok) {
        MLR_LOGE(kTag, "RT: the pipeline layout with the set of top-level structures could not be created");
        return VK_NULL_HANDLE;
    }
    g_pipeline_layout = layout;
    return g_pipeline_layout;
}

// Binds the set of top-level structures for a dispatch of a ray tracing pipeline (the caller records into `cmd`).
// false = there is nothing to trace against, and the dispatch must not be recorded: the pipeline reads the set.
// Recording mode (RecGuard) at least: it never waits for a retire ticket (see free_set_locked).
bool bind_top_level_locked(VkCommandBuffer cmd) MLR_REQUIRES_SHARED(g_vk_cmd_mtx) {
    VkAccelerationStructureKHR want[kRtAccelSlots];
    if (!top_level_slots(want)) {
        refuse("a ray tracing dispatch before any top-level structure was built", 0);
        return false;
    }
    std::lock_guard lock(g_set_mtx);
    if (g_pipeline_layout == VK_NULL_HANDLE) return false;
    if (g_set_cur == UINT32_MAX || std::memcmp(want, g_set_content, sizeof(want)) != 0) {
        const uint32_t next = free_set_locked();
        if (next == UINT32_MAX) return false;  // logged; the current set keeps its (old) structures
        if (g_set_cur != UINT32_MAX) g_sets[g_set_cur].ticket = make_retire_ticket();
        g_set_cur = next;
        g_sets[next].used = true;
        ++g_set_rewrites;
        VkWriteDescriptorSetAccelerationStructureKHR was{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        was.accelerationStructureCount = kRtAccelSlots;
        was.pAccelerationStructures = want;
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.pNext = &was;
        w.dstSet = g_sets[next].set;
        w.dstBinding = kRtAccelBinding;
        w.descriptorCount = kRtAccelSlots;
        w.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        vkUpdateDescriptorSets(g_vk->device(), 1, &w, 0, nullptr);
        std::memcpy(g_set_content, want, sizeof(want));
    }
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, g_pipeline_layout, kRtAccelSet, 1,
                            &g_sets[g_set_cur].set, 0, nullptr);
    return true;
}

// Does the bitcode name the intrinsic that traces rays? (Names sit in the module's string table as plain bytes.)
bool bitcode_traces_rays(const std::vector<uint8_t>& bc) {
    static const char kName[] = "air.intersect.";
    return std::search(bc.begin(), bc.end(), kName, kName + sizeof(kName) - 1) != bc.end();
}

void pso_release(MlrMTLComputePipelineState* pso) {
    if (!pso || !pso->rt_linked) return;
    for (MlrMTLFunction* f : *pso->rt_linked) objc::release_object(f);
    delete pso->rt_linked;
    pso->rt_linked = nullptr;
}

// The compute pipeline state of a kernel that traces rays. `linked`: the descriptor's MTLLinkedFunctions or nullptr.
void* new_pipeline_state(MlrMTLDevice* dev, MlrMTLFunction* kernel, objc::ObjcObject* linked, void** err) {
    if (!available() || !kernel || kernel->meta.bitcode.empty() || pipeline_layout() == VK_NULL_HANDLE) {
        MLR_LOGE(kTag, "RT: no pipeline for kernel %s: %s", kernel ? kernel->meta.name.c_str() : "?",
                 !available() ? "ray queries are off" : !kernel || kernel->meta.bitcode.empty() ? "its AIR is gone" : "no layout");
        return nullptr;
    }
    auto held = std::make_unique<std::vector<MlrMTLFunction*>>();
    std::vector<const MetallibFunction*> metas;
    objc::ObjcObject* arr = (linked && linked->isa == g_cls_linked) ? static_cast<LinkedFunctions*>(linked)->functions : nullptr;
    const uint64_t n = array_count(arr);
    for (uint64_t i = 0; i < n; ++i) {
        MlrMTLFunction* f = valid_fn(static_cast<MlrMTLFunction*>(array_at(arr, i)));
        if (!f || f->meta.bitcode.empty()) {
            refuse("a linked function that is not a function with its AIR, index", i);
            continue;  // ids are positions in `held`, the same list function handles are looked up in
        }
        held->push_back(f);
        metas.push_back(&f->meta);
    }
    std::vector<uint32_t> spirv, uses;
    std::string e;
    const int64_t t0 = steady_now_ns();
    if (!lower_air_bitcode_to_spirv(kernel->meta, spirv, e, &metas, &uses)) {
        MLR_LOGE(kTag, "RT: kernel %s with %zu linked functions does not translate: %s", kernel->meta.name.c_str(),
                 metas.size(), e.c_str());
        return nullptr;
    }
    uint32_t unused = 0;
    for (uint32_t u : uses) unused += u == 0;
    auto* variant = objc::make_object<MlrMTLFunction>(g_cls_function);
    variant->meta.name = kernel->meta.name;
    variant->meta.stage = kernel->meta.stage;
    variant->meta.hash = kernel->meta.hash;
    variant->spirv = std::move(spirv);
    variant->spirv_words = static_cast<uint32_t>(variant->spirv.size());
    variant->rt_linked = true;
    set_fn_trace_tag(variant);
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = variant->spirv.size() * sizeof(uint32_t);
    smci.pCode = variant->spirv.data();
    void* pso_v = nullptr;
    if (vkCreateShaderModule(g_vk->device(), &smci, nullptr, &variant->module) != VK_SUCCESS) {
        MLR_LOGE(kTag, "RT: vkCreateShaderModule failed for kernel %s", kernel->meta.name.c_str());
    } else {
        pso_v = dev_new_compute_pso(dev, nullptr, variant, err);
    }
    objc::release_object(variant);  // the pipeline state holds it
    if (!pso_v) return nullptr;
    MLR_LOGI(kTag, "RT: pipeline for kernel %s %s: %zu functions linked (%u reached by no call), %zu words, translated "
             "in %.0f ms", kernel->meta.name.c_str(), trace_fn_tag(kernel).c_str(), metas.size(), unused,
             static_cast<size_t>(static_cast<MlrMTLComputePipelineState*>(pso_v)->fn->spirv_words),
             static_cast<double>(steady_now_ns() - t0) * 1e-6);
    for (MlrMTLFunction* f : *held) objc::retain_object(f);
    static_cast<MlrMTLComputePipelineState*>(pso_v)->rt_linked = held.release();
    return pso_v;
}

void* pso_function_handle(MlrMTLComputePipelineState* pso, objc::SEL, MlrMTLFunction* fn) {
    auto* h = alloc_with_defaults<FunctionHandle>(g_cls_fn_handle);
    fn = valid_fn(fn);
    if (pso && pso->rt_linked && fn) {
        const auto& l = *pso->rt_linked;
        for (size_t i = 0; i < l.size() && h->id == 0; ++i) {
            // The same object, or another object of the same function (asked from the library twice).
            if (l[i] == fn || (l[i]->meta.hash == fn->meta.hash && l[i]->meta.name == fn->meta.name)) {
                h->id = static_cast<uint32_t>(i + 1);
            }
        }
    }
    if (h->id == 0) {
        // Seen once in the 0.1.144 runs without any context; the handle reads as id 0 ("no function") in the
        // table. Logged once per (pipeline kernel, function) with what is needed to tell the cases apart: nil or
        // a non-function argument, a pipeline that links nothing, or a function the linker left out.
        static std::mutex mtx;
        static std::unordered_set<std::string> seen;
        const std::string kname = pso && pso->fn ? pso->fn->meta.name + " " + trace_fn_tag(pso->fn) : "?";
        const std::string fname = fn ? fn->meta.name + " " + trace_fn_tag(fn) : "nil or not a function";
        const std::string links = !pso || !pso->rt_linked
                                      ? std::string("links no functions")
                                      : "links " + std::to_string(pso->rt_linked->size()) + " functions, not this one";
        std::lock_guard lock(mtx);
        if (seen.insert(kname + "|" + fname).second) {
            MLR_LOGE(kTag, "RT: functionHandleWithFunction: on the pipeline of %s for %s: the pipeline %s; the handle "
                     "is id 0 (calls through it reach no function)", kname.c_str(), fname.c_str(), links.c_str());
        }
    }
    return objc::autorelease_object(h);
}

void fn_table_dtor(objc::ObjcObject* obj) {
    auto* t = static_cast<FunctionTable*>(obj);
    if (t->buf.buffer == VK_NULL_HANDLE) return;
    DeferredRelease d;
    d.ticket = make_retire_ticket();
    d.buf = t->buf;
    std::lock_guard lock(g_release_mtx);
    g_releases.push_back(std::move(d));
}

void* pso_new_table(MlrMTLComputePipelineState*, objc::SEL, FunctionTableDesc* d) {
    if (!available()) return nullptr;
    auto* t = alloc_with_defaults<FunctionTable>(g_cls_fn_table);
    t->count = d ? static_cast<uint32_t>(d->function_count) : 0;
    const uint64_t bytes = (static_cast<uint64_t>(t->count) + 2) * 4;
    if (!g_vk->create_buffer(bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, t->buf) ||
        !t->buf.mapped) {
        MLR_LOGE(kTag, "RT: no memory for a function table of %u entries", t->count);
        objc::release_object(t);
        return nullptr;
    }
    std::memset(t->buf.mapped, 0, static_cast<size_t>(bytes));
    std::memcpy(t->buf.mapped, &t->count, 4);
    register_buffer_range(t->buf.device_address, t->buf.size, "function table (" + std::to_string(t->count) + ")");
    objc::set_object_dtor(t, &fn_table_dtor);
    return t;
}

void table_set(FunctionTable* t, uint64_t index, uint32_t id) {
    if (!t || !t->buf.mapped || index >= t->count) {
        refuse("a function table entry beyond functionCount, index", index);
        return;
    }
    std::memcpy(static_cast<uint8_t*>(t->buf.mapped) + 4 + index * 4, &id, 4);
}

template <typename T>
objc::IMP make_descriptor_imp() {  // +descriptor: a +0 convenience constructor
    return reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        return objc::autorelease_object(alloc_with_defaults<T>(c));
    });
}

void prim_desc_dtor(objc::ObjcObject* obj) {
    if (auto* g = static_cast<PrimitiveDesc*>(obj)->geometries) objc::release_object(g);
}

#define MLR_RT_PROP(cls, T, setter, getter, type, field)                                                          \
    objc::register_method(cls, setter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL, type v) { if (d) d->field = v; })); \
    objc::register_method(cls, getter, reinterpret_cast<objc::IMP>(+[](T* d, objc::SEL) -> type { return d ? d->field : decltype(d->field){}; }));

// `heap_cls`: MTLHeap, which creates acceleration structures as the device does.
void register_classes(objc::ObjcClass* nsobj, objc::ObjcClass* heap_cls) {
    g_cls_tri_geo = objc::register_class("MTLAccelerationStructureTriangleGeometryDescriptor", nsobj, sizeof(TriangleGeometryDesc));
    objc::register_method(g_cls_tri_geo, "init", default_init_imp<TriangleGeometryDesc>());
    objc::register_class_method(g_cls_tri_geo, "descriptor", make_descriptor_imp<TriangleGeometryDesc>());
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setVertexBuffer:", "vertexBuffer", MlrMTLBuffer*, vertex_buffer)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setVertexBufferOffset:", "vertexBufferOffset", uint64_t, vertex_offset)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setVertexStride:", "vertexStride", uint64_t, vertex_stride)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setVertexFormat:", "vertexFormat", uint64_t, vertex_format)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setIndexBuffer:", "indexBuffer", MlrMTLBuffer*, index_buffer)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setIndexBufferOffset:", "indexBufferOffset", uint64_t, index_offset)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setIndexType:", "indexType", uint64_t, index_type)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setTriangleCount:", "triangleCount", uint64_t, triangle_count)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setOpaque:", "opaque", bool, opaque)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setTransformationMatrixBuffer:", "transformationMatrixBuffer", MlrMTLBuffer*, transform_buffer)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setTransformationMatrixBufferOffset:", "transformationMatrixBufferOffset", uint64_t, transform_offset)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setTransformationMatrixLayout:", "transformationMatrixLayout", uint64_t, transform_layout)
    MLR_RT_PROP(g_cls_tri_geo, TriangleGeometryDesc, "setIntersectionFunctionTableOffset:", "intersectionFunctionTableOffset", uint64_t, table_offset)
    objc::register_method(g_cls_tri_geo, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));

    g_cls_bbox_geo = objc::register_class("MTLAccelerationStructureBoundingBoxGeometryDescriptor", nsobj, sizeof(BoundingBoxGeometryDesc));
    objc::register_method(g_cls_bbox_geo, "init", default_init_imp<BoundingBoxGeometryDesc>());
    objc::register_class_method(g_cls_bbox_geo, "descriptor", make_descriptor_imp<BoundingBoxGeometryDesc>());
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setBoundingBoxBuffer:", "boundingBoxBuffer", MlrMTLBuffer*, box_buffer)
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setBoundingBoxBufferOffset:", "boundingBoxBufferOffset", uint64_t, box_offset)
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setBoundingBoxStride:", "boundingBoxStride", uint64_t, box_stride)
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setBoundingBoxCount:", "boundingBoxCount", uint64_t, box_count)
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setOpaque:", "opaque", bool, opaque)
    MLR_RT_PROP(g_cls_bbox_geo, BoundingBoxGeometryDesc, "setIntersectionFunctionTableOffset:", "intersectionFunctionTableOffset", uint64_t, table_offset)
    objc::register_method(g_cls_bbox_geo, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));
    // MTLAccelerationStructureGeometryDescriptor.allowDuplicateIntersectionFunctionInvocation (Control, 0.1.86 log:
    // unimplemented selector). Only intersection functions could see a duplicate; ray queries, which this runtime
    // lowers every intersection to, do not: the value is accepted and Metal's default (YES) reported.
    for (objc::ObjcClass* c : {g_cls_tri_geo, g_cls_bbox_geo}) {
        objc::register_method(c, "setAllowDuplicateIntersectionFunctionInvocation:",
                              reinterpret_cast<objc::IMP>(+[](void*, objc::SEL, bool) {}));
        objc::register_method(c, "allowDuplicateIntersectionFunctionInvocation",
                              reinterpret_cast<objc::IMP>(+[](void*, objc::SEL) -> bool { return true; }));
    }

    g_cls_prim_desc = objc::register_class("MTLPrimitiveAccelerationStructureDescriptor", nsobj, sizeof(PrimitiveDesc));
    objc::register_method(g_cls_prim_desc, "init", reinterpret_cast<objc::IMP>(+[](PrimitiveDesc* d, objc::SEL) -> void* {
        construct_defaults(d);
        if (d) objc::set_object_dtor(d, &prim_desc_dtor);
        return d;
    }));
    objc::register_class_method(g_cls_prim_desc, "descriptor", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        auto* d = alloc_with_defaults<PrimitiveDesc>(c);
        objc::set_object_dtor(d, &prim_desc_dtor);
        return objc::autorelease_object(d);
    }));
    MLR_RT_PROP(g_cls_prim_desc, PrimitiveDesc, "setUsage:", "usage", uint64_t, usage)
    objc::register_method(g_cls_prim_desc, "setGeometryDescriptors:", reinterpret_cast<objc::IMP>(+[](PrimitiveDesc* d, objc::SEL, objc::ObjcObject* arr) {
        if (!d || d->geometries == arr) return;
        if (arr) objc::retain_object(arr);
        if (d->geometries) objc::release_object(d->geometries);
        d->geometries = arr;
    }));
    objc::register_method(g_cls_prim_desc, "geometryDescriptors", reinterpret_cast<objc::IMP>(+[](PrimitiveDesc* d, objc::SEL) -> void* {
        return d ? d->geometries : nullptr;
    }));

    g_cls_inst_desc = objc::register_class("MTLInstanceAccelerationStructureDescriptor", nsobj, sizeof(InstanceDesc));
    objc::register_method(g_cls_inst_desc, "init", default_init_imp<InstanceDesc>());
    objc::register_class_method(g_cls_inst_desc, "descriptor", make_descriptor_imp<InstanceDesc>());
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setUsage:", "usage", uint64_t, usage)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceCount:", "instanceCount", uint64_t, instance_count)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceDescriptorBuffer:", "instanceDescriptorBuffer", MlrMTLBuffer*, instance_buffer)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceDescriptorBufferOffset:", "instanceDescriptorBufferOffset", uint64_t, instance_offset)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceDescriptorStride:", "instanceDescriptorStride", uint64_t, instance_stride)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceDescriptorType:", "instanceDescriptorType", uint64_t, descriptor_type)
    MLR_RT_PROP(g_cls_inst_desc, InstanceDesc, "setInstanceTransformationMatrixLayout:", "instanceTransformationMatrixLayout", uint64_t, matrix_layout)

    g_cls_accel = objc::register_class("MlrMTLAccelerationStructure", nsobj, sizeof(AccelStruct));
    objc::register_method(g_cls_accel, "size", reinterpret_cast<objc::IMP>(+[](AccelStruct* a, objc::SEL) -> uint64_t { return a ? a->size : 0; }));
    objc::register_method(g_cls_accel, "allocatedSize", reinterpret_cast<objc::IMP>(+[](AccelStruct* a, objc::SEL) -> uint64_t { return a ? a->size : 0; }));
    objc::register_method(g_cls_accel, "gpuResourceID", reinterpret_cast<objc::IMP>(+[](AccelStruct* a, objc::SEL) -> uint64_t { return a ? a->gpu_id : 0; }));
    objc::register_method(g_cls_accel, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));
    objc::register_method(g_cls_accel, "label", reinterpret_cast<objc::IMP>(+[](AccelStruct*, objc::SEL) -> void* { return nullptr; }));
    objc::register_method(g_cls_accel, "setPurgeableState:", reinterpret_cast<objc::IMP>(+[](AccelStruct*, objc::SEL, uint64_t) -> uint64_t { return 2; }));

    g_cls_accel_enc = objc::register_class("MlrMTLAccelerationStructureCommandEncoder", nsobj, sizeof(AccelEncoder));
    objc::register_method(g_cls_accel_enc, "buildAccelerationStructure:descriptor:scratchBuffer:scratchBufferOffset:", reinterpret_cast<objc::IMP>(&enc_build));
    objc::register_method(g_cls_accel_enc, "refitAccelerationStructure:descriptor:destination:scratchBuffer:scratchBufferOffset:", reinterpret_cast<objc::IMP>(&enc_refit));
    // MTLAccelerationStructureRefitOptions (vertex data / per-primitive data) only say which inputs changed; the refit
    // rebuilds from all of them either way (Control's d3d.dylib calls this form, 0x38c60).
    objc::register_method(g_cls_accel_enc, "refitAccelerationStructure:descriptor:destination:scratchBuffer:scratchBufferOffset:options:",
        reinterpret_cast<objc::IMP>(+[](AccelEncoder* e, objc::SEL s, AccelStruct* src, objc::ObjcObject* desc, AccelStruct* dst,
                                        MlrMTLBuffer* scratch, uint64_t off, uint64_t) { enc_refit(e, s, src, desc, dst, scratch, off); }));
    objc::register_method(g_cls_accel_enc, "writeCompactedAccelerationStructureSize:toBuffer:offset:sizeDataType:",reinterpret_cast<objc::IMP>(&enc_write_compacted));
    objc::register_method(g_cls_accel_enc, "copyAndCompactAccelerationStructure:toAccelerationStructure:", reinterpret_cast<objc::IMP>(+[](AccelEncoder* e, objc::SEL, AccelStruct* s, AccelStruct* d) { enc_copy(e, s, d, true); }));
    objc::register_method(g_cls_accel_enc, "copyAccelerationStructure:toAccelerationStructure:", reinterpret_cast<objc::IMP>(+[](AccelEncoder* e, objc::SEL, AccelStruct* s, AccelStruct* d) { enc_copy(e, s, d, false); }));
    objc::register_method(g_cls_accel_enc, "endEncoding", reinterpret_cast<objc::IMP>(+[](AccelEncoder*, objc::SEL) {}));
    objc::register_method(g_cls_accel_enc, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));
    objc::register_method(g_cls_accel_enc, "useResource:usage:", reinterpret_cast<objc::IMP>(+[](AccelEncoder*, objc::SEL, void*, uint64_t) {}));
    objc::register_method(g_cls_accel_enc, "useResources:count:usage:", reinterpret_cast<objc::IMP>(+[](AccelEncoder*, objc::SEL, void*, uint64_t, uint64_t) {}));
    objc::register_method(g_cls_accel_enc, "useHeap:", reinterpret_cast<objc::IMP>(+[](AccelEncoder*, objc::SEL, void*) {}));

    objc::register_method(g_cls_device, "accelerationStructureSizesWithDescriptor:", reinterpret_cast<objc::IMP>(&dev_accel_sizes));
    objc::register_method(g_cls_device, "newAccelerationStructureWithSize:", reinterpret_cast<objc::IMP>(&dev_new_accel));
    // The size and alignment an acceleration structure of `size` bytes takes in a heap.
    objc::register_method(g_cls_device, "heapAccelerationStructureSizeAndAlignWithSize:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLDevice*, objc::SEL, uint64_t size) -> MTLSizeAndAlign {
            return {(size + 255) & ~255ULL, 256};
        }));
    if (heap_cls) {
        objc::register_method(heap_cls, "newAccelerationStructureWithSize:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL s, uint64_t size) -> void* {
                return dev_new_accel(g_default_device, s, size);
            }));
        objc::register_method(heap_cls, "newAccelerationStructureWithSize:offset:",
            reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL s, uint64_t size, uint64_t) -> void* {
                return dev_new_accel(g_default_device, s, size);
            }));
    }
    objc::register_method(g_cls_cmd_buf, "accelerationStructureCommandEncoder", reinterpret_cast<objc::IMP>(&cb_accel_encoder));

    // Functions by descriptor or with constant values: the values specialise the function
    // (lib_new_function_with_constants, 0.1.105; before, only the name was used -- Cyberpunk's caches declare no
    // function constant, Unity 6's MSL and UE5's AIR do).
    g_cls_fn_desc = objc::register_class("MTLFunctionDescriptor", nsobj, sizeof(FunctionDesc));
    static const auto fn_desc_dtor = +[](objc::ObjcObject* o) {
        auto* d = static_cast<FunctionDesc*>(o);
        set_retained(d->name, nullptr);
        set_retained(d->specialized_name, nullptr);
        set_retained(d->constant_values, nullptr);
    };
    objc::register_method(g_cls_fn_desc, "init", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL) -> void* {
        construct_defaults(d);
        if (d) objc::set_object_dtor(d, fn_desc_dtor);
        return d;
    }));
    objc::register_class_method(g_cls_fn_desc, "functionDescriptor", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        auto* d = alloc_with_defaults<FunctionDesc>(c);
        objc::set_object_dtor(d, fn_desc_dtor);
        return objc::autorelease_object(d);
    }));
    objc::register_method(g_cls_fn_desc, "setName:", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL, objc::ObjcObject* v) { if (d) set_retained(d->name, v); }));
    objc::register_method(g_cls_fn_desc, "name", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL) -> void* { return d ? d->name : nullptr; }));
    objc::register_method(g_cls_fn_desc, "setSpecializedName:", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL, objc::ObjcObject* v) { if (d) set_retained(d->specialized_name, v); }));
    objc::register_method(g_cls_fn_desc, "specializedName", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL) -> void* { return d ? d->specialized_name : nullptr; }));
    objc::register_method(g_cls_fn_desc, "setConstantValues:", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL, objc::ObjcObject* v) { if (d) set_retained(d->constant_values, v); }));
    objc::register_method(g_cls_fn_desc, "constantValues", reinterpret_cast<objc::IMP>(+[](FunctionDesc* d, objc::SEL) -> void* { return d ? d->constant_values : nullptr; }));
    MLR_RT_PROP(g_cls_fn_desc, FunctionDesc, "setOptions:", "options", uint64_t, options)
    objc::register_method(g_cls_library, "newFunctionWithDescriptor:error:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLLibrary* lib, objc::SEL s, FunctionDesc* d, void** err) -> void* {
            if (err) *err = nullptr;
            if (!d || !d->name) return nullptr;
            return lib_new_function_with_constants(lib, s, d->name, d->constant_values);
        }));
    objc::register_method(g_cls_library, "newFunctionWithName:constantValues:error:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLLibrary* lib, objc::SEL s, void* name, void* values, void** err) -> void* {
            if (err) *err = nullptr;
            return lib_new_function_with_constants(lib, s, name, values);
        }));
    // The asynchronous form (Frostpunk 2, 0.1.104: unimplemented selector): the function is made here and the handler
    // ^(function, error) runs before the call returns; the function is the handler's to retain, as with Metal.
    objc::register_method(g_cls_library, "newFunctionWithName:constantValues:completionHandler:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLLibrary* lib, objc::SEL s, void* name, void* values, void* block) {
            struct Block {
                void* isa;
                int32_t flags, reserved;
                void (*invoke)(void*, void*, void*);
            };
            void* fn = lib_new_function_with_constants(lib, s, name, values);
            if (auto* b = static_cast<Block*>(block); b && b->invoke) b->invoke(b, fn, nullptr);
            if (fn) objc::release_object(static_cast<objc::ObjcObject*>(fn));
        }));
    objc::register_method(g_cls_library, "newFunctionWithDescriptor:completionHandler:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLLibrary* lib, objc::SEL s, FunctionDesc* d, void* block) {
            struct Block {
                void* isa;
                int32_t flags, reserved;
                void (*invoke)(void*, void*, void*);
            };
            void* fn = d && d->name ? lib_new_function_with_constants(lib, s, d->name, d->constant_values) : nullptr;
            if (auto* b = static_cast<Block*>(block); b && b->invoke) b->invoke(b, fn, nullptr);
            if (fn) objc::release_object(static_cast<objc::ObjcObject*>(fn));
        }));
    // The asynchronous form the game's ray tracing pipeline code also uses: the pipeline is built right here and the
    // handler ^(pipelineState, reflection, error) runs before the call returns. The state is the handler's to
    // retain, as with Metal.
    objc::register_method(g_cls_device, "newComputePipelineStateWithFunction:options:completionHandler:",
        reinterpret_cast<objc::IMP>(+[](MlrMTLDevice* dev, objc::SEL s, MlrMTLFunction* fn, uint64_t, void* block) {
            struct Block {
                void* isa;
                int32_t flags, reserved;
                void (*invoke)(void*, void*, void*, void*);
            };
            void* pso = dev_new_compute_pso(dev, s, fn, nullptr);
            if (auto* b = static_cast<Block*>(block); b && b->invoke) b->invoke(b, pso, nullptr, nullptr);
            if (pso) objc::release_object(static_cast<objc::ObjcObject*>(pso));
        }));

    g_cls_linked = objc::register_class("MTLLinkedFunctions", nsobj, sizeof(LinkedFunctions));
    static const auto linked_dtor = +[](objc::ObjcObject* o) { set_retained(static_cast<LinkedFunctions*>(o)->functions, nullptr); };
    objc::register_method(g_cls_linked, "init", reinterpret_cast<objc::IMP>(+[](LinkedFunctions* l, objc::SEL) -> void* {
        construct_defaults(l);
        if (l) objc::set_object_dtor(l, linked_dtor);
        return l;
    }));
    objc::register_class_method(g_cls_linked, "linkedFunctions", reinterpret_cast<objc::IMP>(+[](objc::ObjcClass* c, objc::SEL) -> void* {
        auto* l = alloc_with_defaults<LinkedFunctions>(c);
        objc::set_object_dtor(l, linked_dtor);
        return objc::autorelease_object(l);
    }));
    objc::register_method(g_cls_linked, "setFunctions:", reinterpret_cast<objc::IMP>(+[](LinkedFunctions* l, objc::SEL, objc::ObjcObject* v) { if (l) set_retained(l->functions, v); }));
    objc::register_method(g_cls_linked, "functions", reinterpret_cast<objc::IMP>(+[](LinkedFunctions* l, objc::SEL) -> void* { return l ? l->functions : nullptr; }));
    // groups (call site label -> functions it may call) only narrows Metal's indirect calls; air_rt_link.cpp turns every
    // indirect call into a switch over all linked functions, so the hint is accepted and dropped (Control's d3d.dylib).
    objc::register_method(g_cls_linked, "setGroups:", reinterpret_cast<objc::IMP>(+[](LinkedFunctions*, objc::SEL, objc::ObjcObject* v) {
        if (v && log_first_time("MTLLinkedFunctions.setGroups")) {
            MLR_LOGI(kTag, "MTLLinkedFunctions setGroups: accepted and ignored (indirect calls switch over all linked functions)");
        }
    }));
    objc::register_method(g_cls_linked, "groups", reinterpret_cast<objc::IMP>(+[](LinkedFunctions*, objc::SEL) -> void* { return nullptr; }));

    g_cls_fn_handle = objc::register_class("MlrMTLFunctionHandle", nsobj, sizeof(FunctionHandle));
    for (auto [cls, name, ctor] : {std::tuple{&g_cls_vft_desc, "MTLVisibleFunctionTableDescriptor", "visibleFunctionTableDescriptor"},
                                   std::tuple{&g_cls_ift_desc, "MTLIntersectionFunctionTableDescriptor", "intersectionFunctionTableDescriptor"}}) {
        *cls = objc::register_class(name, nsobj, sizeof(FunctionTableDesc));
        objc::register_method(*cls, "init", default_init_imp<FunctionTableDesc>());
        objc::register_class_method(*cls, ctor, make_descriptor_imp<FunctionTableDesc>());
        MLR_RT_PROP(*cls, FunctionTableDesc, "setFunctionCount:", "functionCount", uint64_t, function_count)
    }
    g_cls_fn_table = objc::register_class("MlrMTLFunctionTable", nsobj, sizeof(FunctionTable));
    objc::register_method(g_cls_fn_table, "setFunction:atIndex:", reinterpret_cast<objc::IMP>(+[](FunctionTable* t, objc::SEL, FunctionHandle* h, uint64_t i) {
        table_set(t, i, h && h->isa == g_cls_fn_handle ? h->id : 0);
    }));
    // An entry served by Metal's own triangle test: no function, the candidate is a hit.
    objc::register_method(g_cls_fn_table, "setOpaqueTriangleIntersectionFunctionWithSignature:atIndex:",
        reinterpret_cast<objc::IMP>(+[](FunctionTable* t, objc::SEL, uint64_t, uint64_t i) { table_set(t, i, 0); }));
    // Buffers bound to the table's functions: the game's intersection functions take everything from the payload.
    objc::register_method(g_cls_fn_table, "setBuffer:offset:atIndex:", reinterpret_cast<objc::IMP>(+[](FunctionTable*, objc::SEL, void* b, uint64_t, uint64_t i) {
        if (b) refuse("a buffer bound to an intersection function table (ignored), index", i);
    }));
    objc::register_method(g_cls_fn_table, "gpuResourceID", reinterpret_cast<objc::IMP>(+[](FunctionTable* t, objc::SEL) -> uint64_t { return t ? t->buf.device_address : 0; }));
    objc::register_method(g_cls_fn_table, "setLabel:", reinterpret_cast<objc::IMP>(&objc::unkept_arg_method));

    objc::register_method(g_cls_compute_pso, "functionHandleWithFunction:", reinterpret_cast<objc::IMP>(&pso_function_handle));
    objc::register_method(g_cls_compute_pso, "newVisibleFunctionTableWithDescriptor:", reinterpret_cast<objc::IMP>(&pso_new_table));
    objc::register_method(g_cls_compute_pso, "newIntersectionFunctionTableWithDescriptor:", reinterpret_cast<objc::IMP>(&pso_new_table));
    // The kernel reads its tables and its top-level structure through the ids the game writes into memory; binding
    // them at a buffer index adds nothing here.
    for (const char* sel : {"setIntersectionFunctionTable:atBufferIndex:", "setVisibleFunctionTable:atBufferIndex:",
                            "setAccelerationStructure:atBufferIndex:"}) {
        objc::register_method(g_cls_compute_enc, sel, reinterpret_cast<objc::IMP>(+[](objc::ObjcObject*, objc::SEL, void*, uint64_t) {}));
    }
}
#undef MLR_RT_PROP

}  // namespace rt
}  // namespace
