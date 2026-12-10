#pragma once

#include "Gram/Renderer/VulkanImage.hpp"
#include "Gram/Renderer/SwapchainFunctions.hpp"

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

struct QueueFamilyIndices;
struct VulkanRendererSpecification;

struct SwapChainSupportDetails
{
    vk::SurfaceCapabilitiesKHR m_Capabilities;
    std::vector<vk::SurfaceFormatKHR> m_Formats;
    std::vector<vk::PresentModeKHR> m_PresentModes;

    bool ChooseSwapchainSurfaceFormat(vk::SurfaceFormatKHR& surfaceFormat, bool showDebug = false);
    bool ChooseSwapchainPresentMode(vk::PresentModeKHR& presentMode, bool vsync, bool showDebug = false);
    bool ChooseSwapchainExtent(vk::Extent2D& extent, const VulkanRendererSpecification* rendererSpec = nullptr, bool showDebug = false);
    bool ChooseSwapchainImageCount(uint32_t& imageCount, bool showDebug);
};

class VulkanSwapchain : private UniqueObject
{
public:
    VulkanSwapchain(const VulkanRendererSpecification* rendererSpec, QueueFamilyIndices& indices, vk::Device device, vk::PhysicalDevice physicalDevice, vk::SurfaceKHR surface, bool extensionsSupported = false, const SwapchainFunctions* functions = nullptr);
    ~VulkanSwapchain();

public:
    // Rebuilds the swapchain for the surface's current size (window resized, or the old one
    // went out of date). Returns false while it can't be built, e.g. a minimized window.
    bool Recreate();

    // On: Fifo, one image per display refresh. Off: Mailbox (no tearing) or Immediate, whichever the
    // surface offers, else Fifo still. Applied at the next Recreate.
    void SetVSync(bool on) { m_VSync = on; }
    bool GetVSync() const  { return m_VSync; }

public:
    // m_ImageCount is only what we asked for; the driver may create more, so compare against the real images.
    bool IsValid() const { return m_Swapchain && !m_SwapchainImages.empty() && m_SwapchainImages.size() == m_ImageCount; }

    uint32_t GetImageCount() const { return static_cast<uint32_t>(m_SwapchainImages.size()); }

    const vk::Extent2D&         GetExtent2D()                               const { return m_Extent2D; }
    const vk::SwapchainKHR&     GetSwapchain()                              const { return m_Swapchain; }
    const vk::PresentModeKHR&   GetPresentMode()                            const { return m_PresentMode; }
    const vk::SurfaceFormatKHR& GetSurfaceFormat()                          const { return m_SurfaceFormat; }
    const vk::Image&            GetSwapchainImage(uint32_t imageIndex)      const { return m_SwapchainImages[imageIndex].Image; }
    const vk::ImageView&        GetSwapchainImageView(uint32_t imageIndex)  const { return m_SwapchainImages[imageIndex].View; }
    // How the image was last used, for VulkanFrame's transitions. Rebuilt with the images in Recreate().
    VulkanImage::State&         GetSwapchainImageState(uint32_t imageIndex)       { return m_SwapchainImages[imageIndex]; }

    // The swapchain's calls, through the functions given at construction (Streamline's proxies, Task 5.8 step 3e) or
    // Vulkan's own. The results as Vulkan gives them: eSuboptimalKHR and eErrorOutOfDateKHR mean "recreate".
    vk::Result AcquireNextImage(vk::Semaphore signal, uint32_t& imageIndex);
    vk::Result Present(vk::Queue queue, const vk::PresentInfoKHR& presentInfo);
    vk::Result WaitIdle();
    // The functions are given until the one who gave them is gone: after slShutdown, Vulkan's own again.
    void ForgetFunctions() { m_Functions = nullptr; }
    
private:
    bool Build(bool showDebug);
    bool CreateSwapchain(std::vector<VulkanImage::State>& swapchainImages, QueueFamilyIndices& indices, uint32_t requestedImageCount, const vk::SurfaceFormatKHR& surfaceFormat, const vk::Extent2D& extent, const vk::PresentModeKHR& presentMode);
    bool CreateSwapchainImageView(vk::ImageView& imageView, const vk::Image& image, const vk::SurfaceFormatKHR& surfaceFormat);
    bool QuerySwapchainSupport(const vk::PhysicalDevice& device, SwapChainSupportDetails& supportDetails, bool extensionsSupported);
    vk::Result CreateSwapchainKHR(const vk::SwapchainCreateInfoKHR& info, vk::SwapchainKHR& swapchain);
    void       DestroySwapchainKHR(vk::SwapchainKHR swapchain);
    vk::Result GetSwapchainImagesKHR(uint32_t& count, vk::Image* images);

private:
    const VulkanRendererSpecification* m_RendererSpec = nullptr;
    const SwapchainFunctions*          m_Functions    = nullptr;   // nullptr: Vulkan's own
    QueueFamilyIndices* m_Indices = nullptr;
    bool m_ExtensionsSupported = false;

    vk::Extent2D m_Extent2D;
    vk::SwapchainKHR m_Swapchain;
    vk::PresentModeKHR m_PresentMode = vk::PresentModeKHR::eFifo;
    bool               m_VSync       = true;
    vk::SurfaceFormatKHR m_SurfaceFormat;

    uint32_t m_ImageCount = 0;
    std::vector<VulkanImage::State> m_SwapchainImages;

    VkDevice m_Device = VK_NULL_HANDLE;
    VkSurfaceKHR m_Surface = VK_NULL_HANDLE;
    VkPhysicalDevice m_PhysicalDevice = VK_NULL_HANDLE;
    SwapChainSupportDetails m_SupportDetails;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
