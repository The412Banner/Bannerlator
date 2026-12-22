// The on-screen controls inside the composed frame (X11 renderer).
//
// The app draws them with the CPU into one bitmap the size of the controls' view and hands over the part
// that changed; the renderer keeps that picture as a texture and blends it, only where a control is, in the
// pass that writes the swapchain image anyway. As an Android view over the game every stick move costs a
// HWUI frame and a new display composition on the GPU the game is using.
//
// Method (bitmap + changed area + small tiles blended in the renderer's last pass) from Orion by Guna
// Charan Teja, widget/ControlsOverlay.java + renderer/egl.cpp (GPL-3.0). The Wayland compositor's twin is
// waylandrs/compositor/src/present/osc.rs.

#include "VulkanRendererContext.h"

#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstring>

static constexpr int kCell     = 32;
static constexpr int kMaxTiles = 8;

static int64_t controlsNowNs() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}

using CRect = VulkanRendererContext::ControlsRect;

static CRect unite(const CRect& a, const CRect& b) {
    return {std::min(a.l, b.l), std::min(a.t, b.t), std::max(a.r, b.r), std::max(a.b, b.b)};
}
static int64_t areaOf(const CRect& r) { return (int64_t)(r.r - r.l) * (r.b - r.t); }

// Touching cells joined into boxes, overlapping boxes joined (nothing is blended twice), then the cheapest
// pairs joined until at most kMaxTiles are left.
static std::vector<CRect> makeTiles(const std::vector<uint8_t>& cells, int w, int h) {
    const int cw = (w + kCell - 1) / kCell, ch = (h + kCell - 1) / kCell;
    std::vector<uint8_t> seen(cells.size(), 0);
    std::vector<CRect> out;
    std::vector<int> stack;
    for (int s = 0; s < (int)cells.size(); s++) {
        if (!cells[s] || seen[s]) continue;
        seen[s] = 1;
        stack.assign(1, s);
        CRect b{INT_MAX, INT_MAX, 0, 0};
        while (!stack.empty()) {
            const int c = stack.back(); stack.pop_back();
            const int cx = c % cw, cy = c / cw;
            b = unite(b, {cx, cy, cx + 1, cy + 1});
            const int nb[4][2] = {{cx + 1, cy}, {cx - 1, cy}, {cx, cy + 1}, {cx, cy - 1}};
            for (auto& n : nb) {
                if (n[0] < 0 || n[1] < 0 || n[0] >= cw || n[1] >= ch) continue;
                const int i = n[1] * cw + n[0];
                if (cells[i] && !seen[i]) { seen[i] = 1; stack.push_back(i); }
            }
        }
        out.push_back({b.l * kCell, b.t * kCell, std::min(b.r * kCell, w), std::min(b.b * kCell, h)});
    }
    for (;;) {
        size_t pi = 0, pj = 0;
        int64_t best = INT64_MAX;
        for (size_t i = 0; i < out.size(); i++) {
            for (size_t j = i + 1; j < out.size(); j++) {
                const CRect &a = out[i], &b = out[j];
                const bool overlap = a.l < b.r && b.l < a.r && a.t < b.b && b.t < a.b;
                const int64_t grow = overlap ? INT64_MIN : areaOf(unite(a, b)) - areaOf(a) - areaOf(b);
                if (grow < best) { best = grow; pi = i; pj = j; }
            }
        }
        if (best == INT64_MAX || (best != INT64_MIN && out.size() <= (size_t)kMaxTiles)) break;
        out[pi] = unite(out[pi], out[pj]);
        out.erase(out.begin() + (long)pj);
    }
    return out;
}

// UI thread. `src` = the app's RGBA8 bitmap (premultiplied); `r` = the part it just drew; x, y = the view's
// place on a surface of surfW x surfH, all in view pixels.
void VulkanRendererContext::controlsUpdate(const uint8_t* src, size_t stride, int w, int h, ControlsRect r,
                                           int x, int y, int surfW, int surfH) {
    if (!src || w <= 0 || h <= 0 || stride < (size_t)w * 4) return;
    {
        std::lock_guard<std::mutex> lk(controlsMutex_);
        ControlsPicture& p = controlsPic_;
        r = {std::clamp(r.l, 0, w), std::clamp(r.t, 0, h), std::clamp(r.r, 0, w), std::clamp(r.b, 0, h)};
        const int cw = (w + kCell - 1) / kCell, ch = (h + kCell - 1) / kCell;
        if (p.w != w || p.h != h) {
            p.w = w; p.h = h;
            p.px.assign((size_t)w * h * 4, 0);
            p.cells.assign((size_t)cw * ch, 0);
            p.dirty = false;
            r = {0, 0, w, h};
        }
        p.x = x; p.y = y; p.surfW = surfW; p.surfH = surfH;
        if (r.r <= r.l || r.b <= r.t) return;
        const size_t row = (size_t)w * 4;
        for (int yy = r.t; yy < r.b; yy++)
            memcpy(p.px.data() + yy * row + (size_t)r.l * 4, src + yy * stride + (size_t)r.l * 4, (size_t)(r.r - r.l) * 4);
        p.area = p.dirty ? unite(p.area, r) : r;
        p.dirty = true;
        bool changed = false;
        for (int cy = r.t / kCell; cy <= (r.b - 1) / kCell; cy++) {
            for (int cx = r.l / kCell; cx <= (r.r - 1) / kCell; cx++) {
                uint8_t on = 0;
                for (int yy = cy * kCell; yy < std::min((cy + 1) * kCell, h) && !on; yy++)
                    for (int xx = cx * kCell; xx < std::min((cx + 1) * kCell, w); xx++)
                        if (p.px[yy * row + (size_t)xx * 4 + 3]) { on = 1; break; }
                uint8_t& c = p.cells[(size_t)cy * cw + cx];
                changed |= c != on;
                c = on;
            }
        }
        if (changed) p.tiles = makeTiles(p.cells, w, h);
    }
    controlsWaiting_.store(true);
    // A game that is drawing takes the change along with its next frame.
    if (controlsShown_.load() && controlsNowNs() - controlsLastFrameNs_.load() > 30000000) controlsRedraw();
}

// The same signal as a moved pointer: nothing of the scene changed.
void VulkanRendererContext::controlsRedraw() {
    { std::lock_guard<std::mutex> lk(dirtyMutex); cursorMoved.store(true); }
    dirtyCV.notify_one();
}

void VulkanRendererContext::controlsShow(bool on) {
    if (controlsShown_.exchange(on) == on) return;
    RLOG("on-screen controls: %s", on ? "drawn into the game's picture" : "drawn by the app over the game");
    controlsRedraw();
}

void VulkanRendererContext::controlsNudge() {
    if (controlsShown_.load() && controlsWaiting_.load()) controlsRedraw();
}

// How long every frame has been able to carry the controls, -1 = the last one could not.
int VulkanRendererContext::controlsCapableMs() const {
    const int64_t t = controlsCapableNs_.load();
    return t == 0 ? -1 : (int)std::min<int64_t>((controlsNowNs() - t) / 1000000, INT_MAX);
}

void VulkanRendererContext::controlsNoteFrame(bool capable) {
    if (!capable) controlsCapableNs_.store(0);
    else if (controlsCapableNs_.load() == 0) controlsCapableNs_.store(controlsNowNs());
}

// Render thread, outside a render pass, this frame slot's fence waited: brings the texture up to date.
void VulkanRendererContext::controlsBegin(VkCommandBuffer cb) {
    controlsTiles_.clear();
    controlsLastFrameNs_.store(controlsNowNs());
    const bool usable = !controlsFailed_ && (!compositeActive() || cursorDrawnPerPresent());
    controlsNoteFrame(usable);
    if (!usable || !controlsShown_.load()) return;

    std::lock_guard<std::mutex> lk(controlsMutex_);
    ControlsPicture& p = controlsPic_;
    if (p.w <= 0 || p.h <= 0 || p.surfW <= 0 || p.surfH <= 0) return;
    try {
        if (controlsPipeline_ == VK_NULL_HANDLE) createPipeline(true, controlsPipeline_, true);
        const bool fresh = controlsW_ != p.w || controlsH_ != p.h;
        if (fresh) controlsCreateTexture(p.w, p.h);
        if (fresh || p.dirty) {
            const ControlsRect r = fresh ? ControlsRect{0, 0, p.w, p.h} : p.area;
            const VkDeviceSize bytes = (VkDeviceSize)areaOf(r) * 4;
            ControlsStaging& s = controlsStg_[currentFrame];
            if (s.size < bytes) {
                if (s.buf != VK_NULL_HANDLE) {
                    vk_.DestroyBuffer(device, s.buf, nullptr); vk_.FreeMemory(device, s.mem, nullptr);
                    s = ControlsStaging{};
                }
                const VkDeviceSize sz = std::max<VkDeviceSize>(bytes, 256 * 1024);
                createBuffer(sz, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, s.buf, s.mem);
                if (vk_.MapMemory(device, s.mem, 0, sz, 0, &s.ptr) != VK_SUCCESS || !s.ptr)
                    throw std::runtime_error("controls staging");
                s.size = sz;
            }
            const size_t row = (size_t)p.w * 4, n = (size_t)(r.r - r.l) * 4;
            for (int y = r.t; y < r.b; y++)
                memcpy((uint8_t*)s.ptr + (size_t)(y - r.t) * n, p.px.data() + y * row + (size_t)r.l * 4, n);

            VkImageMemoryBarrier b{}; b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            b.oldLayout = fresh ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL; b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            b.image = controlsImg_; b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            b.srcAccessMask = 0; b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            vk_.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &b);
            VkBufferImageCopy c{}; c.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            c.imageOffset = {r.l, r.t, 0}; c.imageExtent = {(uint32_t)(r.r - r.l), (uint32_t)(r.b - r.t), 1};
            vk_.CmdCopyBufferToImage(cb, s.buf, controlsImg_, VK_IMAGE_LAYOUT_GENERAL, 1, &c);
            b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            vk_.CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                0, 0, nullptr, 0, nullptr, 1, &b);
            p.dirty = false;
        }
    } catch (...) {
        RLOG_E("on-screen controls: no texture on this driver; the app draws them over the game");
        controlsFailed_ = true;
        controlsNoteFrame(false);
        return;
    }
    controlsWaiting_.store(false);
    controlsTiles_ = p.tiles;
    controlsX_ = p.x; controlsY_ = p.y; controlsSurfW_ = p.surfW; controlsSurfH_ = p.surfH;
}

// Inside a render pass on a swapchain image: the picture as one quad, scissored to each place in turn.
void VulkanRendererContext::controlsDraw(VkCommandBuffer cb) {
    if (controlsTiles_.empty() || controlsDS_ == VK_NULL_HANDLE) return;
    const float W = (float)swapchainExt.width, H = (float)swapchainExt.height;
    VkViewport vp{0, 0, W, H, 0, 1};
    vk_.CmdSetViewport(cb, 0, 1, &vp);
    vk_.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, controlsPipeline_);
    vk_.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeLayout, 0, 1, &controlsDS_, 0, nullptr);
    WindowPushConstants pc{};
    pc.ndcX0 = (float)controlsX_ / controlsSurfW_ * 2.f - 1.f;
    pc.ndcY0 = (float)controlsY_ / controlsSurfH_ * 2.f - 1.f;
    pc.ndcX1 = (float)(controlsX_ + controlsW_) / controlsSurfW_ * 2.f - 1.f;
    pc.ndcY1 = (float)(controlsY_ + controlsH_) / controlsSurfH_ * 2.f - 1.f;
    pc.useTexAlpha = 1;
    vk_.CmdPushConstants(cb, pipeLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
    const float kx = W / controlsSurfW_, ky = H / controlsSurfH_;
    for (const ControlsRect& t : controlsTiles_) {
        const int l = std::max(0, (int)std::lround((controlsX_ + t.l) * kx));
        const int o = std::max(0, (int)std::lround((controlsY_ + t.t) * ky));
        const int r = std::min((int)swapchainExt.width,  (int)std::lround((controlsX_ + t.r) * kx));
        const int b = std::min((int)swapchainExt.height, (int)std::lround((controlsY_ + t.b) * ky));
        if (r <= l || b <= o) continue;
        VkRect2D sc{{l, o}, {(uint32_t)(r - l), (uint32_t)(b - o)}};
        vk_.CmdSetScissor(cb, 0, 1, &sc);
        vk_.CmdDraw(cb, 4, 1, 0, 0);
    }
}

void VulkanRendererContext::controlsCreateTexture(int w, int h) {
    if (controlsImg_ != VK_NULL_HANDLE) vk_.DeviceWaitIdle(device);   // a rotation or a fold
    controlsDestroyTexture();
    VkImageCreateInfo ii{}; ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO; ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_R8G8B8A8_UNORM; ii.extent = {(uint32_t)w, (uint32_t)h, 1}; ii.mipLevels = 1; ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT; ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (vk_.CreateImage(device, &ii, nullptr, &controlsImg_) != VK_SUCCESS) { controlsImg_ = VK_NULL_HANDLE; throw std::runtime_error("controls image"); }
    VkMemoryRequirements req; vk_.GetImageMemoryRequirements(device, controlsImg_, &req);
    VkMemoryAllocateInfo ai{}; ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO; ai.allocationSize = req.size;
    ai.memoryTypeIndex = findMemType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (vk_.AllocateMemory(device, &ai, nullptr, &controlsMem_) != VK_SUCCESS) { controlsMem_ = VK_NULL_HANDLE; throw std::runtime_error("controls memory"); }
    if (vk_.BindImageMemory(device, controlsImg_, controlsMem_, 0) != VK_SUCCESS) throw std::runtime_error("controls bind");
    VkImageViewCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO; vi.image = controlsImg_;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D; vi.format = ii.format; vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk_.CreateImageView(device, &vi, nullptr, &controlsView_) != VK_SUCCESS) { controlsView_ = VK_NULL_HANDLE; throw std::runtime_error("controls view"); }
    if (controlsDS_ == VK_NULL_HANDLE) {
        VkDescriptorSetAllocateInfo di{}; di.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        di.descriptorPool = winTexPool; di.descriptorSetCount = 1; di.pSetLayouts = &dsLayout;
        if (vk_.AllocateDescriptorSets(device, &di, &controlsDS_) != VK_SUCCESS) { controlsDS_ = VK_NULL_HANDLE; throw std::runtime_error("controls ds"); }
    }
    VkDescriptorImageInfo dii{}; dii.imageLayout = VK_IMAGE_LAYOUT_GENERAL; dii.imageView = controlsView_; dii.sampler = upscaleSampler;
    VkWriteDescriptorSet wr{}; wr.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr.dstSet = controlsDS_; wr.dstBinding = 0;
    wr.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr.descriptorCount = 1; wr.pImageInfo = &dii;
    vk_.UpdateDescriptorSets(device, 1, &wr, 0, nullptr);
    controlsW_ = w; controlsH_ = h;
}

void VulkanRendererContext::controlsDestroyTexture() {
    if (controlsView_ != VK_NULL_HANDLE) { vk_.DestroyImageView(device, controlsView_, nullptr); controlsView_ = VK_NULL_HANDLE; }
    if (controlsImg_  != VK_NULL_HANDLE) { vk_.DestroyImage(device, controlsImg_, nullptr); controlsImg_ = VK_NULL_HANDLE; }
    if (controlsMem_  != VK_NULL_HANDLE) { vk_.FreeMemory(device, controlsMem_, nullptr); controlsMem_ = VK_NULL_HANDLE; }
    controlsW_ = controlsH_ = 0;
}

// Destructor only: the device is idle. The descriptor set goes with winTexPool.
void VulkanRendererContext::controlsDestroy() {
    controlsDestroyTexture();
    for (ControlsStaging& s : controlsStg_) {
        if (s.buf != VK_NULL_HANDLE) vk_.DestroyBuffer(device, s.buf, nullptr);
        if (s.mem != VK_NULL_HANDLE) vk_.FreeMemory(device, s.mem, nullptr);
        s = ControlsStaging{};
    }
    if (controlsPipeline_ != VK_NULL_HANDLE) { vk_.DestroyPipeline(device, controlsPipeline_, nullptr); controlsPipeline_ = VK_NULL_HANDLE; }
}
