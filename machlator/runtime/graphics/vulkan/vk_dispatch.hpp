#pragma once

// Vulkan entry points used by the runtime, resolved at run time from a chosen libvulkan.so handle
// (the system loader, or a private loader copy whose HAL is a user-supplied driver, see
// vk_driver_loader.hpp). The runtime does not link -lvulkan: every vkX below is a hidden global
// function pointer, so the unqualified vkX(...) calls in the runtime stay unchanged.
//
// Include only through vk_context.hpp (it defines VK_NO_PROTOTYPES before <vulkan/vulkan.h>).

#ifndef VK_NO_PROTOTYPES
#error "vk_dispatch.hpp must be included after <vulkan/vulkan.h> with VK_NO_PROTOTYPES (use vk_context.hpp)"
#endif

// Entry points dispatched on the loader, a VkInstance or a VkPhysicalDevice, plus the vkGetDeviceProcAddr resolver
// itself: they keep the loader's address (dlsym, else vkGetInstanceProcAddr) for the whole run. vkGetDeviceProcAddr
// must not be asked for them: it returns NULL (and Android's loader logs every such call as an error).
#ifdef __ANDROID__
#define MLR_VK_SURFACE_CREATE(X) X(vkCreateAndroidSurfaceKHR)
#else
#define MLR_VK_SURFACE_CREATE(X) X(vkCreateXcbSurfaceKHR)
#endif
#define MLR_VK_INSTANCE_FUNCTIONS(X)              \
    X(vkGetInstanceProcAddr)                      \
    X(vkCreateInstance)                           \
    X(vkDestroyInstance)                          \
    X(vkEnumeratePhysicalDevices)                 \
    X(vkEnumerateDeviceExtensionProperties)       \
    X(vkGetPhysicalDeviceFeatures2)               \
    X(vkGetPhysicalDeviceFormatProperties)        \
    X(vkGetPhysicalDeviceFormatProperties2)       \
    X(vkGetPhysicalDeviceImageFormatProperties)   \
    X(vkGetPhysicalDeviceMemoryProperties)        \
    X(vkGetPhysicalDeviceProperties)              \
    X(vkGetPhysicalDeviceProperties2)             \
    X(vkGetPhysicalDeviceQueueFamilyProperties)   \
    X(vkGetPhysicalDeviceSurfaceCapabilitiesKHR)  \
    X(vkGetPhysicalDeviceSurfaceFormatsKHR)       \
    X(vkGetPhysicalDeviceSurfacePresentModesKHR)  \
    X(vkGetPhysicalDeviceSurfaceSupportKHR)       \
    MLR_VK_SURFACE_CREATE(X)                      \
    X(vkDestroySurfaceKHR)                        \
    X(vkCreateDevice)                             \
    X(vkGetDeviceProcAddr)

// Entry points dispatched on a VkDevice, VkQueue or VkCommandBuffer (first parameter); a new name belongs here only
// then. The loader's exported vkCmdDraw & co. are trampolines: Android's libvulkan reads the dispatch table out of the
// handle and jumps again, on each of the ~27 000 vkCmd* calls of a frame (docs/runtime-audit.md, R11). After
// vkCreateDevice, load_vulkan_device_functions() replaces them with what vkGetDeviceProcAddr returns: the driver's own
// functions, or the loader's where the loader must act itself (vkGetDeviceQueue, vkAllocateCommandBuffers,
// vkDestroyDevice and the swapchain functions, which Android's loader implements).
#define MLR_VK_DEVICE_FUNCTIONS(X)                \
    X(vkDestroyDevice)                            \
    X(vkGetDeviceQueue)                           \
    X(vkDeviceWaitIdle)                           \
    X(vkQueueSubmit)                              \
    X(vkQueueWaitIdle)                            \
    X(vkQueuePresentKHR)                          \
    X(vkCreateSwapchainKHR)                       \
    X(vkDestroySwapchainKHR)                      \
    X(vkGetSwapchainImagesKHR)                    \
    X(vkAcquireNextImageKHR)                      \
    X(vkAllocateMemory)                           \
    X(vkFreeMemory)                               \
    X(vkMapMemory)                                \
    X(vkUnmapMemory)                              \
    X(vkCreateBuffer)                             \
    X(vkDestroyBuffer)                            \
    X(vkCreateBufferView)                         \
    X(vkDestroyBufferView)                        \
    X(vkBindBufferMemory)                         \
    X(vkGetBufferMemoryRequirements)              \
    X(vkGetBufferDeviceAddress)                   \
    X(vkCreateImage)                              \
    X(vkDestroyImage)                             \
    X(vkBindImageMemory)                          \
    X(vkGetImageMemoryRequirements)               \
    X(vkGetImageMemoryRequirements2)              \
    X(vkGetImageSubresourceLayout)                \
    X(vkCreateImageView)                          \
    X(vkDestroyImageView)                         \
    X(vkCreateSampler)                            \
    X(vkDestroySampler)                           \
    X(vkCreateShaderModule)                       \
    X(vkDestroyShaderModule)                      \
    X(vkCreatePipelineCache)                      \
    X(vkDestroyPipelineCache)                     \
    X(vkGetPipelineCacheData)                     \
    X(vkCreatePipelineLayout)                     \
    X(vkDestroyPipelineLayout)                    \
    X(vkCreateGraphicsPipelines)                  \
    X(vkCreateComputePipelines)                   \
    X(vkDestroyPipeline)                          \
    X(vkCreateRenderPass)                         \
    X(vkDestroyRenderPass)                        \
    X(vkCreateFramebuffer)                        \
    X(vkDestroyFramebuffer)                       \
    X(vkCreateDescriptorSetLayout)                \
    X(vkDestroyDescriptorSetLayout)               \
    X(vkCreateDescriptorPool)                     \
    X(vkDestroyDescriptorPool)                    \
    X(vkAllocateDescriptorSets)                   \
    X(vkFreeDescriptorSets)                       \
    X(vkUpdateDescriptorSets)                     \
    X(vkCreateCommandPool)                        \
    X(vkDestroyCommandPool)                       \
    X(vkAllocateCommandBuffers)                   \
    X(vkFreeCommandBuffers)                       \
    X(vkBeginCommandBuffer)                       \
    X(vkEndCommandBuffer)                         \
    X(vkCreateFence)                              \
    X(vkDestroyFence)                             \
    X(vkGetFenceStatus)                           \
    X(vkWaitForFences)                            \
    X(vkResetFences)                              \
    X(vkCreateEvent)                              \
    X(vkGetEventStatus)                           \
    X(vkSetEvent)                                 \
    X(vkResetEvent)                               \
    X(vkCreateSemaphore)                          \
    X(vkDestroySemaphore)                         \
    X(vkCreateQueryPool)                          \
    X(vkDestroyQueryPool)                         \
    X(vkGetQueryPoolResults)                      \
    X(vkCmdBeginRenderPass)                       \
    X(vkCmdEndRenderPass)                         \
    X(vkCmdBeginQuery)                            \
    X(vkCmdEndQuery)                              \
    X(vkCmdExecuteCommands)                       \
    X(vkCmdBindDescriptorSets)                    \
    X(vkCmdBindIndexBuffer)                       \
    X(vkCmdBindPipeline)                          \
    X(vkCmdBindVertexBuffers)                     \
    X(vkCmdBlitImage)                             \
    X(vkCmdClearColorImage)                       \
    X(vkCmdClearDepthStencilImage)                \
    X(vkCmdCopyBuffer)                            \
    X(vkCmdCopyBufferToImage)                     \
    X(vkCmdCopyImage)                             \
    X(vkCmdCopyImageToBuffer)                     \
    X(vkCmdCopyQueryPoolResults)                  \
    X(vkCmdDispatch)                              \
    X(vkCmdDispatchIndirect)                      \
    X(vkCmdDraw)                                  \
    X(vkCmdDrawIndexed)                           \
    X(vkCmdDrawIndexedIndirect)                   \
    X(vkCmdDrawIndirect)                          \
    X(vkCmdFillBuffer)                            \
    X(vkCmdUpdateBuffer)                          \
    X(vkCmdPipelineBarrier)                       \
    X(vkCmdPushConstants)                         \
    X(vkCmdResetQueryPool)                        \
    X(vkCmdSetBlendConstants)                     \
    X(vkCmdSetDepthBias)                          \
    X(vkCmdSetEvent)                              \
    X(vkCmdSetScissor)                            \
    X(vkCmdSetStencilCompareMask)                 \
    X(vkCmdSetStencilReference)                   \
    X(vkCmdSetStencilWriteMask)                   \
    X(vkCmdSetViewport)                           \
    X(vkCmdWaitEvents)                            \
    X(vkCmdWriteTimestamp)

#define MLR_VK_FUNCTIONS(X) MLR_VK_INSTANCE_FUNCTIONS(X) MLR_VK_DEVICE_FUNCTIONS(X)

// Ray tracing (VK_KHR_acceleration_structure; ray queries themselves are shader instructions). Not part of the
// table above: a driver without the extension has none of them, and that is not an error. They are resolved by
// load_vulkan_ray_tracing_functions() on a device created with the extension, and stay null otherwise.
#define MLR_VK_RT_FUNCTIONS(X)                       \
    X(vkCreateAccelerationStructureKHR)              \
    X(vkDestroyAccelerationStructureKHR)             \
    X(vkGetAccelerationStructureBuildSizesKHR)       \
    X(vkGetAccelerationStructureDeviceAddressKHR)    \
    X(vkCmdBuildAccelerationStructuresKHR)           \
    X(vkCmdCopyAccelerationStructureKHR)             \
    X(vkCmdWriteAccelerationStructuresPropertiesKHR)

#define MLR_VK_DECLARE_PFN(name) extern __attribute__((visibility("hidden"))) PFN_##name name;
MLR_VK_FUNCTIONS(MLR_VK_DECLARE_PFN)
MLR_VK_RT_FUNCTIONS(MLR_VK_DECLARE_PFN)
#undef MLR_VK_DECLARE_PFN

namespace machlator::gfx::vk {

// Opens the system Vulkan loader (libvulkan.so) with dlopen. nullptr (logged) on failure.
void* open_system_vulkan_loader();

// Fills every entry point above from `loader` (a libvulkan.so handle) with dlsym. Entries the
// library does not export stay null and are retried by load_vulkan_instance_functions(). Returns
// false (logged) when vkGetInstanceProcAddr / vkCreateInstance are missing. `label` names the
// loader in the log ("system", "custom:<lib>").
bool load_vulkan_global_functions(void* loader, const char* label);

// After vkCreateInstance: resolves the still-null entry points through vkGetInstanceProcAddr and
// logs each one that stays unresolved (calling it would crash, so the name must be visible).
void load_vulkan_instance_functions(VkInstance instance);

// How load_vulkan_device_functions() fills MLR_VK_DEVICE_FUNCTIONS (docs/runtime-audit.md, R11). true (the default):
// the device's own table from vkGetDeviceProcAddr, direct calls into the driver. false: the loader's trampolines, as
// before (an A/B switch). Read once, right after vkCreateDevice: call it before VkContext::init.
void set_device_dispatch(bool device_table);

// Right after vkCreateDevice, before anything records or submits (and before anyone copies or wraps these pointers,
// e.g. the Metal runtime's call-accounting thunks): re-resolves MLR_VK_DEVICE_FUNCTIONS for `device` with
// vkGetDeviceProcAddr, unless set_device_dispatch(false). A name it returns NULL for keeps its loader pointer (logged).
// Logs one "Vulkan dispatch:" line with the mode and the counts. The pointers then belong to this one device.
void load_vulkan_device_functions(VkDevice device);

// After vkCreateDevice with VK_KHR_acceleration_structure enabled: resolves MLR_VK_RT_FUNCTIONS through
// vkGetDeviceProcAddr. false (every missing name logged) when the driver lacks one of them.
bool load_vulkan_ray_tracing_functions(VkDevice device);

// Clears the table (before switching to another loader; the next load_vulkan_global_functions() brings back the
// loader's addresses of the device-level entry points too).
void reset_vulkan_functions();

}  // namespace machlator::gfx::vk
