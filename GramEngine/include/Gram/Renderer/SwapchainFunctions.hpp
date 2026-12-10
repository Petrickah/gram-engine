#pragma once

#include "Gram/Renderer/Common.hpp"

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

// The swapchain's Vulkan calls to make instead of Vulkan's own: Streamline's proxies under its manual hooking (Task 5.8
// step 3e, docs/interlude-5.5-dlss.md), so its common plugin sees the swapchain created and every frame presented. The
// engine doesn't know who gives them: VulkanSwapchain and VulkanFrame call these when they're given, Vulkan's otherwise.
struct SwapchainFunctions
{
    PFN_vkCreateSwapchainKHR    CreateSwapchainKHR    = nullptr;
    PFN_vkDestroySwapchainKHR   DestroySwapchainKHR   = nullptr;
    PFN_vkGetSwapchainImagesKHR GetSwapchainImagesKHR = nullptr;
    PFN_vkAcquireNextImageKHR   AcquireNextImageKHR   = nullptr;
    PFN_vkQueuePresentKHR       QueuePresentKHR       = nullptr;
    PFN_vkDeviceWaitIdle        DeviceWaitIdle        = nullptr;

    // The first one missing, for the log; nullptr when every one is there.
    const char* FirstMissing() const
    {
        if (!CreateSwapchainKHR)    return "vkCreateSwapchainKHR";
        if (!DestroySwapchainKHR)   return "vkDestroySwapchainKHR";
        if (!GetSwapchainImagesKHR) return "vkGetSwapchainImagesKHR";
        if (!AcquireNextImageKHR)   return "vkAcquireNextImageKHR";
        if (!QueuePresentKHR)       return "vkQueuePresentKHR";
        if (!DeviceWaitIdle)        return "vkDeviceWaitIdle";
        return nullptr;
    }
    bool IsComplete() const { return FirstMissing() == nullptr; }
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
