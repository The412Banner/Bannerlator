#pragma once

// FSR 4 of the launcher: the port's own network upscaler, an INT8 convolutional network run with Vulkan compute after
// FSR 3.1 (the fourth implementation of the game's MetalFX temporal scaler, metal_runtime_mtlfx.inl kImplFsr4). FSR 3.1
// upscales; the network then adds a correction to its output image in place (shaders/nn_io.comp NN_PACK -> layers of
// shaders/nn_conv.comp -> NN_APPLY).
//
// Weights come from a package the player installs (launcher -> Components, a .mlrnn file kept in the app's files/);
// no weights and no AMD code are part of the repository or the APK. Package format, little endian:
//   header   char magic[8] = "MLRNN01\0"; u32 version (1); u32 tensor_count; u32 layer_count; char name[64]
//   tensors  tensor_count x { u32 channels (multiple of 4); u32 div (resolution divisor: 1, 2, 4, 8, 16); f32 scale }
//            tensor 0 = the input (4 channels r, g, b, luma tonemapped, div 1); real value = int8 * scale
//   layers   layer_count x { u32 in0; u32 in1 (0xFFFFFFFF = none); u32 out; u32 k (1 / 3); u32 stride (1 / 2);
//                            u32 relu (0 / 1); u32 reserved (0) }
//            the conv's grid (what it reads, at `stride` per output pixel) has the divisor div(out) / stride; in1 (if
//            any) is at the grid's divisor, in0 at the grid's divisor or twice it (read at half resolution: nearest
//            upsampling); a tensor of divisor d has ceil(W / d) x ceil(H / d) pixels; inputs are tensor 0 or the
//            output of an earlier layer; the last layer's output (4 channels: r, g, b correction, unused; div 1) is
//            added to the image
//   data     per layer, in order: int8 weights [cout][k][k][cin] (cin = channels(in0) + channels(in1), in0 first),
//            f32 wscale[cout], f32 bias[cout]; output = relu?((sum over in0 * s(in0) + sum over in1 * s(in1)) *
//            wscale + bias)
// Benchmark mode: random weights in a fixed architecture, strength 0 (the picture stays FSR 3.1's) - the network's cost
// on this GPU without a package.
//
// The conv kernel (shaders/nn_conv.comp, "v2") is specialized per layer (shape as specialization constants, weights and
// the 3x3 input tile in shared memory, several output channels per invocation). Once per network, after the dot / plain
// decision, one record also runs every layer through the 0.1.88 kernel (shaders/nn_conv_ref.comp) and compares bit for
// bit on the GPU ("FSR 4 self-check" in the log); a path that disagrees is not used. GPU time per layer: "FSR 4 layers"
// lines. On the PC: tests/test_nn/run_nn_conv_test.py.

#include <cstdint>
#include <string>

#include "../vulkan/vk_context.hpp"  // Vulkan headers the runtime's way (VK_NO_PROTOTYPES, platform defines)

namespace machlator::gfx::nn {

// Launcher / in-game panel, any thread, before or while the game runs: the package to use ("" = none) and the
// benchmark mode (random weights, picture unchanged; wins over a package). The package is read and checked here (the
// result is logged); the GPU side is (re)built at the next record().
void set_config(const std::string& package_path, bool benchmark);

enum State : int {
    kStateOff = 0,       // FSR 4 has not run within the last 2 s (not chosen, or the game uses no MetalFX upscaler)
    kStateRunning = 1,   // the network ran within the last 2 s
    kStateFallback = 2,  // FSR 4 was asked for within the last 2 s but FSR 3.1 ran alone (reason())
};
enum Path : int { kPathNone = 0, kPathDot = 1, kPathPlain = 2 };
struct Status {
    int state = kStateOff;
    int path = kPathNone;     // the conv shader in use (OpSDot / unpacked products)
    uint32_t avg_us = 0;      // GPU time of the network (timestamps, recent average); 0 = not measured yet
    bool benchmark = false;   // the running weights are random (strength 0)
    std::string reason;       // kStateFallback: why
};
Status status();
const char* path_name(int path);

// Encoding thread of the MetalFX temporal scaler, inside its command buffer, after FSR 3.1 wrote `image` (RGBA16F,
// storage, layout GENERAL, `view` its 2D view) of w x h and before the caller copies it to the game's output. Records
// the network over it (in place) and returns true; false = nothing recorded (reason logged once per new reason, kept for
// status()): the caller keeps FSR 3.1's image.
bool record(vk::VkContext& ctx, VkCommandBuffer cmd, VkImageView view, uint32_t w, uint32_t h);
// FSR 4 was asked for but could not run before record() (e.g. the output texture can be neither written nor blitted):
// noted as a fallback with this reason.
void note_fallback(const char* reason);

}  // namespace machlator::gfx::nn
