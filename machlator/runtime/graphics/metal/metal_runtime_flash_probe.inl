// Part of metal_runtime.cpp: present brightness probe (performance diagnostics).
// Included there, inside namespace machlator::gfx::metal and its anonymous namespace, at the place the code
// used to stand: it is not a translation unit of its own and relies on everything defined above the include.

// --- Present brightness probe (perf diagnostics) ------------------------------------------------------------------
// Users see short white flashes in the world and black blinks on loading screens, and nothing in the log explains
// them. The presenting command buffer copies an 8x8 grid of pixels of the swapchain image into a host buffer at its
// very end; once it completed, the frame's brightness is compared with the recent frames. A frame that is suddenly
// black or white is logged with what the frame did: how its image reached the swapchain (present path), passes and
// draws into the drawable, all draws / dispatches, pipelines created and texture uploads since the previous present.
namespace flash_probe {
constexpr uint32_t kGrid = 8, kPx = kGrid * kGrid, kSlots = 8;
constexpr int kMaxEvents = 60;
struct Counters {
    uint64_t draws = 0, swap_draws = 0, swap_passes = 0, dispatches = 0, pipes = 0, uploads = 0;
};
Counters read_counters() {
    Counters c;
    c.draws = g_total_draw_count.load(std::memory_order_relaxed);
    c.swap_draws = g_swap_draw_count.load(std::memory_order_relaxed);
    c.swap_passes = g_swap_pass_count.load(std::memory_order_relaxed);
    c.dispatches = total_dispatch_count();
    c.pipes = g_pipelines_created.load(std::memory_order_relaxed);
    c.uploads = g_stat_init_ops.load(std::memory_order_relaxed);
    return c;
}
struct Slot {
    bool pending = false;
    bool bgr = false;  // B8G8R8A8 swapchain
    uint64_t seq = 0, frame = 0, drawable_id = 0;
    uint32_t image = 0;
    int64_t ns = 0, gap_ns = 0;
    const char* path = "";
    Counters d;  // this frame's share (difference to the previous sample)
};
std::mutex g_mtx;  // everything below
vk::VkAllocatedBuffer g_buf;
bool g_init_failed = false;
Slot g_slots[kSlots];
uint32_t g_next = 0;
Counters g_prev{};
int64_t g_prev_ns = 0;
double g_ema = -1.0, g_ema_bright = 0.0;
uint32_t g_warm = 0, g_followups = 0;
int g_events = 0;
uint64_t g_last_frame_mean = 0;
// Window statistics, logged every 10 s.
int64_t g_win_ns = 0;
uint64_t g_win_frames = 0, g_win_black = 0, g_win_white = 0, g_win_skipped = 0, g_win_never_rendered = 0;
double g_win_min = 255.0, g_win_max = 0.0, g_win_sum = 0.0;

// Caller holds g_vk_cmd_mtx exclusively (cb_commit: the swapchain image of the present); records into cb->cmd right
// before vkEndCommandBuffer.
void record_locked(MlrMTLCommandBuffer* cb, const char* path) MLR_REQUIRES(g_vk_cmd_mtx) {
    if (!g_perf_diag || !cb || cb->cmd == VK_NULL_HANDLE || !cb->pending_present || !g_vk->swapchain_readable()) return;
    MlrCAMetalDrawable* d = cb->pending_present;
    const auto& imgs = g_vk->swapchain_images();
    if (d->swap_gen != g_swapchain_gen.load(std::memory_order_relaxed) || d->image_index >= imgs.size()) return;
    const VkFormat fmt = g_vk->swapchain_format();
    const bool bgr = fmt == VK_FORMAT_B8G8R8A8_UNORM || fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (!bgr && fmt != VK_FORMAT_R8G8B8A8_UNORM && fmt != VK_FORMAT_R8G8B8A8_SRGB) return;
    std::lock_guard lk(g_mtx);
    if (g_init_failed) return;
    if (g_buf.buffer == VK_NULL_HANDLE) {
        if (!g_vk->create_buffer(kSlots * kPx * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                 VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, g_buf) ||
            !g_buf.mapped) {
            g_init_failed = true;
            MLR_LOGW(kTag, "Flash probe disabled: readback buffer allocation failed");
            return;
        }
        MLR_LOGI(kTag, "Flash probe on: %ux%u pixel grid of every presented image (VkFormat %d), black / white frames "
                 "are logged with their frame context", kGrid, kGrid, static_cast<int>(fmt));
    }
    if (std::strncmp(path, "undefined", 9) == 0) ++g_win_never_rendered;
    Slot& s = g_slots[g_next];
    if (s.pending) {  // the GPU is more than kSlots presents behind: skip this frame
        ++g_win_skipped;
        return;
    }
    const VkImage img = imgs[d->image_index];
    const VkExtent2D ext = g_vk->swapchain_image_extent();  // the images' own size (portrait when pre-rotated)
    VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b.oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                         nullptr, 1, &b);
    VkBufferImageCopy regions[kPx];
    for (uint32_t i = 0; i < kPx; ++i) {
        VkBufferImageCopy& r = regions[i];
        r = VkBufferImageCopy{};
        r.bufferOffset = (static_cast<VkDeviceSize>(g_next) * kPx + i) * 4;
        r.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        r.imageOffset = {static_cast<int32_t>((2 * (i % kGrid) + 1) * ext.width / (2 * kGrid)),
                         static_cast<int32_t>((2 * (i / kGrid) + 1) * ext.height / (2 * kGrid)), 0};
        r.imageExtent = {1, 1, 1};
    }
    vkCmdCopyImageToBuffer(cb->cmd, img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_buf.buffer, kPx, regions);
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.dstAccessMask = 0;
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 1,
                         &b);
    const Counters now = read_counters();
    const int64_t ns = mono_now_ns();
    s.pending = true;
    s.bgr = bgr;
    s.seq = cb->submit_seq;
    s.frame = g_present_count.load(std::memory_order_relaxed) + 1;
    s.drawable_id = d->drawable_id;
    s.image = d->image_index;
    s.ns = ns;
    s.gap_ns = g_prev_ns ? ns - g_prev_ns : 0;
    s.path = path;
    s.d.draws = now.draws - g_prev.draws;
    s.d.swap_draws = now.swap_draws - g_prev.swap_draws;
    s.d.swap_passes = now.swap_passes - g_prev.swap_passes;
    s.d.dispatches = now.dispatches - g_prev.dispatches;
    s.d.pipes = now.pipes - g_prev.pipes;
    s.d.uploads = now.uploads - g_prev.uploads;
    g_prev = now;
    g_prev_ns = ns;
    g_next = (g_next + 1) % kSlots;
}

// Called after every present: evaluates the samples whose command buffer completed, oldest first.
void process() {
    if (!g_perf_diag) return;
    std::lock_guard lk(g_mtx);
    if (g_buf.mapped == nullptr) return;
    const uint64_t done = g_completed_seq.load(std::memory_order_acquire);
    for (uint32_t k = 0; k < kSlots; ++k) {
        Slot& s = g_slots[(g_next + k) % kSlots];
        if (!s.pending || s.seq > done) continue;
        s.pending = false;
        const uint8_t* px = static_cast<const uint8_t*>(g_buf.mapped) +
                            static_cast<size_t>((&s - g_slots)) * kPx * 4;
        double sum = 0.0;
        uint32_t bright = 0, dark = 0;
        char grid[kPx + kGrid + 1];
        size_t gi = 0;
        for (uint32_t i = 0; i < kPx; ++i) {
            const uint8_t* p = px + i * 4;
            const double r = s.bgr ? p[2] : p[0], g = p[1], b = s.bgr ? p[0] : p[2];
            const double y = 0.2126 * r + 0.7152 * g + 0.0722 * b;
            sum += y;
            if (y > 235.0) ++bright;
            if (y < 12.0) ++dark;
            if (i && i % kGrid == 0) grid[gi++] = '/';
            grid[gi++] = "0123456789abcdef"[static_cast<int>(y) >> 4];
        }
        grid[gi] = '\0';
        const double mean = sum / kPx;
        ++g_win_frames;
        g_win_sum += mean;
        g_win_min = std::min(g_win_min, mean);
        g_win_max = std::max(g_win_max, mean);
        const char* kind = nullptr;
        if (g_warm >= 8) {
            if (mean < 6.0 && g_ema > 20.0) kind = "BLACK";
            else if ((bright >= 40 && g_ema_bright < 16.0) || mean > g_ema + 90.0) kind = "WHITE";
        }
        if (kind) {
            if (kind[0] == 'B') ++g_win_black; else ++g_win_white;
            if (g_events++ < kMaxEvents) {
                MLR_LOGW(kTag, "Flash probe: %s frame #%llu (drawable %llu, image %u, %s): brightness %.0f vs recent "
                         "%.0f (previous frame %llu), bright %u/64 dark %u/64 | this frame: %llu draws (%llu into the "
                         "drawable in %llu passes), %llu dispatches, %llu new pipelines, %llu texture uploads, %.1f ms "
                         "after the previous present | luma grid %s", kind, static_cast<unsigned long long>(s.frame),
                         static_cast<unsigned long long>(s.drawable_id), s.image, s.path, mean, g_ema,
                         static_cast<unsigned long long>(g_last_frame_mean), bright, dark,
                         static_cast<unsigned long long>(s.d.draws), static_cast<unsigned long long>(s.d.swap_draws),
                         static_cast<unsigned long long>(s.d.swap_passes),
                         static_cast<unsigned long long>(s.d.dispatches), static_cast<unsigned long long>(s.d.pipes),
                         static_cast<unsigned long long>(s.d.uploads), static_cast<double>(s.gap_ns) * 1e-6, grid);
                g_followups = 3;
            }
        } else {
            if (g_followups > 0) {
                --g_followups;
                MLR_LOGI(kTag, "Flash probe: after it, frame #%llu brightness %.0f (%s, %llu draws, %llu into the "
                         "drawable, %llu dispatches)", static_cast<unsigned long long>(s.frame), mean, s.path,
                         static_cast<unsigned long long>(s.d.draws), static_cast<unsigned long long>(s.d.swap_draws),
                         static_cast<unsigned long long>(s.d.dispatches));
            }
            // Flagged frames stay out of the reference, so a flash does not hide the next one.
            g_ema = g_ema < 0.0 ? mean : 0.75 * g_ema + 0.25 * mean;
            g_ema_bright = 0.75 * g_ema_bright + 0.25 * bright;
            ++g_warm;
        }
        g_last_frame_mean = static_cast<uint64_t>(mean);
    }
    const int64_t ns = mono_now_ns();
    if (g_win_ns == 0) g_win_ns = ns;
    if (ns - g_win_ns >= 10'000'000'000LL) {
        MLR_LOGI(kTag, "Flash probe %.1fs: %llu frames, brightness min %.0f avg %.0f max %.0f | black %llu, white %llu | "
                 "presented without being rendered %llu | not sampled (GPU too far behind) %llu",
                 static_cast<double>(ns - g_win_ns) * 1e-9, static_cast<unsigned long long>(g_win_frames),
                 g_win_frames ? g_win_min : 0.0, g_win_frames ? g_win_sum / g_win_frames : 0.0, g_win_max,
                 static_cast<unsigned long long>(g_win_black), static_cast<unsigned long long>(g_win_white),
                 static_cast<unsigned long long>(g_win_never_rendered),
                 static_cast<unsigned long long>(g_win_skipped));
        g_win_ns = ns;
        g_win_frames = g_win_black = g_win_white = g_win_skipped = g_win_never_rendered = 0;
        g_win_min = 255.0;
        g_win_max = g_win_sum = 0.0;
    }
}
}  // namespace flash_probe
