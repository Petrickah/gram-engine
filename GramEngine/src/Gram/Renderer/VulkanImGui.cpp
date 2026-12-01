#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanImGui.hpp"

#include "Gram/Application/GLFWApplication.hpp"

#ifdef GRAM_IMGUI_ENABLED
#include <imgui_impl_glfw.h>
#include <imgui_impl_vulkan.h>
#include <imgui.h>

GRAM_NAMESPACE_BEGIN

VulkanImGui::VulkanImGui(
    const VulkanRendererSpecification *rendererSpec,
    const vk::Instance&                instance,
    const vk::PhysicalDevice&          physicalDevice,
    const vk::Device&                  device,
    const vk::SurfaceFormatKHR&        swapChainFormat,
    QueueFamilyIndices&                queueFamilyIndices,
    uint32_t                           imageCount
)
{
    // create descriptor pool for IMGUI
    // the size of the pool is very oversize, but it's copied from imgui demo itself.
    std::vector<vk::DescriptorPoolSize> poolSizes
    {
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eSampler             , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1000 },   // ImGui_ImplVulkan_AddTexture
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eSampledImage        , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eStorageImage        , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eUniformTexelBuffer  , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eStorageTexelBuffer  , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eUniformBuffer       , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eStorageBuffer       , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eUniformBufferDynamic, .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eStorageBufferDynamic, .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eInputAttachment     , .descriptorCount = 1000 },
        vk::DescriptorPoolSize { .type = vk::DescriptorType::eCombinedImageSampler, .descriptorCount = 1000 }
    };

    vk::DescriptorPoolCreateInfo poolInfo {
        .flags         = vk::DescriptorPoolCreateFlagBits::eFreeDescriptorSet,
        .maxSets       = 1000,
        .poolSizeCount = static_cast<uint32_t>(poolSizes.size()),
        .pPoolSizes    = poolSizes.data(),
    };

    vk::ResultValue<vk::UniqueDescriptorPool> result = device.createDescriptorPoolUnique(poolInfo);
    GramVulkanCheckVoid(result.result, "error creating the descriptor pool for ImGui");

    m_ImGuiPool = std::move(result.value);
    m_IniPath   = (rendererSpec->m_ProjectWorkspace / "imgui.ini").string();

    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = m_IniPath.c_str();
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
#ifdef GRAM_IMGUI_VIEWPORTS
    ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
#endif // #ifdef GRAM_IMGUI_VIEWPORTS

    if (!queueFamilyIndices.IsComplete())
    {
        return;
    }
    const vk::Queue graphicsQueue = device.getQueue(*queueFamilyIndices.m_GraphicsComputeFamily, 0);
    
    //this initializes imgui for Vulkan
    // A member, not a local: ImGui copies the main viewport's format list at init, but keeps the secondary viewports'
    // pointer and reads it only when a panel is first dragged out of the window. A local was gone by then, the
    // garbage matched no surface format and ImGui fell back to B8G8R8A8_UNORM: no sRGB encoding, a darker image.
    m_SwapchainFormat = static_cast<VkFormat>(swapChainFormat.format);
    ImGui_ImplVulkan_InitInfo initInfo {
        .Instance            = static_cast<VkInstance>(instance),
        .PhysicalDevice      = static_cast<VkPhysicalDevice>(physicalDevice),
        .Device              = static_cast<VkDevice>(device),
        .QueueFamily         = *queueFamilyIndices.m_GraphicsComputeFamily,
        .Queue               = static_cast<VkQueue>(graphicsQueue),
        .DescriptorPool      = static_cast<VkDescriptorPool>(*m_ImGuiPool),
        .MinImageCount       = imageCount,
        .ImageCount          = imageCount,
        .PipelineInfoMain    = { 
            .PipelineRenderingCreateInfo = {
                .sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
                .colorAttachmentCount    = 1,
                .pColorAttachmentFormats = &m_SwapchainFormat
            }
        },
        .PipelineInfoForViewports =  {
            .PipelineRenderingCreateInfo = {
                .sType                   = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR,
                .colorAttachmentCount    = 1,
                .pColorAttachmentFormats = &m_SwapchainFormat
            }
        },
        .UseDynamicRendering = true,
    };

    m_Application = dynamic_cast<GLFWApplication*>(rendererSpec->m_Application);
    if (!m_Application)
    {
        GramError("ImGui: no GLFWApplication to attach to");
        return;
    }

    constexpr bool installCallbacks = true;
    if (!ImGui_ImplGlfw_InitForVulkan(m_Application->GetWindow(), installCallbacks))
    {
        GramError("ImGui: GLFW backend initialization failed");
        return;
    }

    m_BaseStyle    = ImGui::GetStyle();
    m_AppliedScale = 0.0f;

    if (!ImGui_ImplVulkan_Init(&initInfo))
    {
        GramError("ImGui: Vulkan backend initialization failed");
        return;
    }
}

float VulkanImGui::CalculateImGuiScale() const
{
    float contentScale     = ImGui_ImplGlfw_GetContentScaleForWindow(m_Application->GetWindow());

    if (m_Application->GetWindowMode() != Gram::GLFWApplicationWindowMode::Fullscreen) return contentScale;

    float desktopHeight    = static_cast<float>(m_Application->GetDesktopMode().Height);
    float fullscreenHeight = static_cast<float>(m_Application->GetFullscreenMode().Height);
    return std::max(1.0f, contentScale * (fullscreenHeight / desktopHeight));
}

bool VulkanImGui::Record(vk::CommandBuffer cmd, VulkanPass::Context ctx)
{
    // Loads what the passes before this one rendered (or clears, if none did): ImGui draws on top.
    BeginSwapchainRendering(ctx);
    ImGui_ImplVulkan_NewFrame();
    ImGui_ImplGlfw_NewFrame();

    float scale = CalculateImGuiScale();
    if (m_AppliedScale != scale)
    {
        ImGuiStyle& style = ImGui::GetStyle();
        style = m_BaseStyle;
        style.ScaleAllSizes(scale);
        style.FontScaleDpi = scale;

        GramInfo("ImGui: Scale Changed; Old: {} -> New: {}", m_AppliedScale, scale);

        m_AppliedScale = scale;
    }

    ImGui::NewFrame();
    ImGui::DockSpaceOverViewport(0, nullptr, ImGuiDockNodeFlags_PassthruCentralNode);
    DrawFrame();
    ImGui::Render();
    
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), static_cast<VkCommandBuffer>(cmd));
    cmd.endRendering();

    return true;
}

bool VulkanImGui::Finish()
{
    if (!super::Finish())
    {
        GramError("finishing all the layers failed");
    }
    
    UnregisterAll();
    ImGui_ImplVulkan_Shutdown();
    ImGui_ImplGlfw_Shutdown();
    ImGui::DestroyContext();

    return true;
}

bool VulkanImGui::OnPresented()
{
    ImGui::UpdatePlatformWindows();
    ImGui::RenderPlatformWindowsDefault();
    return true;
}

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_IMGUI_ENABLED