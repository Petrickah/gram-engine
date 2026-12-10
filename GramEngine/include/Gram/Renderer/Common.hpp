#pragma once

#include "Gram/Common.hpp"
#include "Gram/Application/GLFWApplication.hpp"

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

class GLFWApplication;

#ifdef GRAM_PLATFORM_APPLE
// Offered only by non-conformant drivers (MoltenVK); must be enabled whenever it's offered.
inline constexpr const char* vkPortabilitySubsetExtension = "VK_KHR_portability_subset";
#endif // #ifdef GRAM_PLATFORM_APPLE

// GRAM_VULKAN_EXTERNAL_MEMORY: buffers whose memory another API on the same GPU imports (OpenImageDenoise,
// VulkanBuffer::CreateExported): an NT handle on Windows, the MTLBuffer behind it on Apple (MoltenVK, KosmicKrisp).
#if defined(GRAM_PLATFORM_WINDOWS)
#define GRAM_VULKAN_EXTERNAL_MEMORY
inline constexpr const char* vkExternalMemoryExtension = "VK_KHR_external_memory_win32";
#elif defined(GRAM_PLATFORM_APPLE)
#define GRAM_VULKAN_EXTERNAL_MEMORY
inline constexpr const char* vkExternalMemoryExtension = "VK_EXT_external_memory_metal";
#endif

// Hardware ray tracing from any shader (Task 5.5): a device has it when it offers all three and their features
// (accelerationStructure, rayQuery, and Vulkan 1.2's bufferDeviceAddress). Enabled on such a device, preferred
// within its tier, never required (VulkanDevice::HasRayQuery). The Mac's drivers don't offer them.
inline constexpr std::array<const char*, 3> vkRayQueryExtensions = {
    "VK_KHR_acceleration_structure",
    "VK_KHR_ray_query",
    "VK_KHR_deferred_host_operations",   // required by VK_KHR_acceleration_structure
};
// The ray tracing pipeline (raygen, miss, hit shaders and a shader binding table), on top of vkRayQueryExtensions.
inline constexpr const char* vkRayTracingPipelineExtension = "VK_KHR_ray_tracing_pipeline";

// The max number of frames that can be rendered at a time;
// One active render while the other is presented on the screen.
inline constexpr uint32_t vkMaxFramesInFlight = 2;

// ImGui's backend (1.92.9b docking) transitions secondary-viewport swapchain
// images without acquiring them first; not ours to fix.
inline constexpr const char* vkNonAcquiredSwapchainImageUsed = "UNASSIGNED-non-acquired-swapchain-image-used";

// ImGui's backend (1.93.0 docking, imgui_impl_vulkan.cpp's FrameRender/FramePresent) gives a secondary viewport's
// swapchain one render-complete semaphore per frame (SemaphoreIndex, ImageCount + 1 of them), not per image, so
// the layer sees one signalled again while a present may still hold it, as soon as a panel leaves the main window.
// Our own swapchain has one per image (VulkanFrame's finished semaphores), which is the fix the layer suggests;
// ImGui's would need a patched port. Not ours to fix either.
inline constexpr const char* vkSwapchainSemaphoreReused = "VUID-vkQueueSubmit-pSignalSemaphores-00067";

struct VulkanRendererSpecification
{
    bool                                     m_DisplayDebug     = false;
    Gram::Application*                       m_Application      = nullptr;
    std::filesystem::path                    m_ProjectWorkspace = "";
    std::vector<std::string>                 m_ExtensionLayers  = {};
    std::vector<std::string>                 m_DeviceExtensions = {};
    std::vector<std::string>                 m_ValidationLayers = {};
    vk::PhysicalDeviceVulkan12Features       m_ExtraFeatures12  = {};   // what a library (Streamline) asks for on top of ours
    vk::PhysicalDeviceVulkan13Features       m_ExtraFeatures13  = {};
    
    VulkanRendererSpecification(Gram::Application* application, const Gram::GLFWApplicationSpecification& spec)
        : m_Application(application)
        , m_ProjectWorkspace(spec.m_Workspace)
        , m_DisplayDebug(spec.m_EnableLogging)
    {
        m_ExtensionLayers  = spec.GetRequiredInstanceExtensions(this, static_cast<uint32_t>(m_RequiredExtensionsLayers.size()), m_RequiredExtensionsLayers.data(), m_DisplayDebug);
        m_DeviceExtensions = spec.GetRequiredDeviceExtensions  (this, static_cast<uint32_t>(m_RequiredDeviceExtensions.size()), m_RequiredDeviceExtensions.data(), m_DisplayDebug);
        m_ValidationLayers = spec.GetRequiredValidationLayers  (this, static_cast<uint32_t>(m_RequiredValidationLayers.size()), m_RequiredValidationLayers.data(), m_DisplayDebug);
    }

    bool AreDeviceExtensionsSupported(const std::vector<std::string>& extensions, bool displayDebug = false) const;
    bool AreExtensionsSupported(const std::vector<std::string>& extensions, bool displayDebug = false) const;
    bool AreValidationsSupported(const std::vector<std::string>& validations, bool displayDebug = false) const;

    // C-string views into the std::string members above (what Vulkan's create infos want).
    // They stay valid only while the members are unchanged, and the returned vector must be
    // kept alive for as long as its .data() is in use: never call .data() on the temporary.
    std::vector<const char*> GetExtensionLayers()  const { return ToCStrings(m_ExtensionLayers);  }
    std::vector<const char*> GetDeviceExtensions() const { return ToCStrings(m_DeviceExtensions); }
    std::vector<const char*> GetValidationLayers() const { return ToCStrings(m_ValidationLayers); }

    // Enabled when the chosen device offers them, never a reason to reject one: VulkanDevice::IsExtensionEnabled.
    // Memory budget: what the device's heaps hold and may hold, the Profiler's VRAM line (VulkanDevice::GetMemoryBudget).
    // External memory: buffers another API imports (OpenImageDenoise on CUDA or Metal, VulkanBuffer::CreateExported).
    std::vector<const char*> m_OptionalDeviceExtensions = {
        VK_EXT_MEMORY_BUDGET_EXTENSION_NAME,
#ifdef GRAM_VULKAN_EXTERNAL_MEMORY
        vkExternalMemoryExtension,
#endif // #ifdef GRAM_VULKAN_EXTERNAL_MEMORY
    };

private:
    std::vector<const char*> m_RequiredExtensionsLayers = { GramAppleOnly("VK_KHR_portability_enumeration",) "VK_EXT_debug_utils" };
    std::vector<const char*> m_RequiredDeviceExtensions = { "VK_KHR_swapchain" };
    std::vector<const char*> m_RequiredValidationLayers = { GramValidationOnly("VK_LAYER_KHRONOS_validation") };

protected:
    static std::vector<const char*> ToCStrings(const std::vector<std::string>& strings)
    {
        std::vector<const char*> cStrings;
        cStrings.reserve(strings.size());
        for (const std::string& string: strings)
        {
            cStrings.push_back(string.c_str());
        }

        return cStrings;
    }
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER
