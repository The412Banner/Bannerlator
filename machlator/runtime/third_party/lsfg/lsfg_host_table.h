#pragma once
// The Vulkan entry points the LSFG chain (lsfg_vkd.cpp) and its capability probe (lsfg_probe.cpp) take from their renderer. In Bannerlator this is the
// compositor's VkTable (VulkanRendererContext.h); here lsfg_bridge.cpp fills it from the host's own loader (gfx_vk_core.c vk_get_instance_proc_addr), which
// with a custom GPU driver is libadrenotools' copy of libvulkan.so, not the system's.
#include <vulkan/vulkan.h>

struct VkTable {
    PFN_vkAllocateDescriptorSets      AllocateDescriptorSets      = nullptr;
    PFN_vkAllocateMemory              AllocateMemory              = nullptr;
    PFN_vkBindBufferMemory            BindBufferMemory            = nullptr;
    PFN_vkBindImageMemory             BindImageMemory             = nullptr;
    PFN_vkCmdBindDescriptorSets       CmdBindDescriptorSets       = nullptr;
    PFN_vkCmdBindPipeline             CmdBindPipeline             = nullptr;
    PFN_vkCmdCopyImage                CmdCopyImage                = nullptr;
    PFN_vkCmdDispatch                 CmdDispatch                 = nullptr;
    PFN_vkCmdPipelineBarrier          CmdPipelineBarrier          = nullptr;
    PFN_vkCreateBuffer                CreateBuffer                = nullptr;
    PFN_vkCreateComputePipelines      CreateComputePipelines      = nullptr;
    PFN_vkCreateDescriptorPool        CreateDescriptorPool        = nullptr;
    PFN_vkCreateDescriptorSetLayout   CreateDescriptorSetLayout   = nullptr;
    PFN_vkCreateImage                 CreateImage                 = nullptr;
    PFN_vkCreateImageView             CreateImageView             = nullptr;
    PFN_vkCreatePipelineLayout        CreatePipelineLayout        = nullptr;
    PFN_vkCreateSampler               CreateSampler               = nullptr;
    PFN_vkCreateShaderModule          CreateShaderModule          = nullptr;
    PFN_vkDestroyBuffer               DestroyBuffer               = nullptr;
    PFN_vkDestroyDescriptorPool       DestroyDescriptorPool       = nullptr;
    PFN_vkDestroyDescriptorSetLayout  DestroyDescriptorSetLayout  = nullptr;
    PFN_vkDestroyImage                DestroyImage                = nullptr;
    PFN_vkDestroyImageView            DestroyImageView            = nullptr;
    PFN_vkDestroyPipeline             DestroyPipeline             = nullptr;
    PFN_vkDestroyPipelineLayout       DestroyPipelineLayout       = nullptr;
    PFN_vkDestroySampler              DestroySampler              = nullptr;
    PFN_vkDestroyShaderModule         DestroyShaderModule         = nullptr;
    PFN_vkFreeMemory                  FreeMemory                  = nullptr;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements = nullptr;
    PFN_vkGetImageMemoryRequirements  GetImageMemoryRequirements  = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties = nullptr;
    PFN_vkMapMemory                   MapMemory                   = nullptr;
    PFN_vkUnmapMemory                 UnmapMemory                 = nullptr;
    PFN_vkUpdateDescriptorSets        UpdateDescriptorSets        = nullptr;
    // lsfg_probe.cpp
    PFN_vkGetPhysicalDeviceProperties       GetPhysicalDeviceProperties       = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2        GetPhysicalDeviceFeatures2        = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties GetPhysicalDeviceFormatProperties = nullptr;
};
