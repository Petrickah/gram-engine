#pragma once

#include "Gram/Renderer/SwapchainFunctions.hpp"

#ifdef GRAM_DLSS_ENABLED
GRAM_NAMESPACE_BEGIN

class Streamline: public Gram::UniqueObject
{
private:
    struct Api;

public:
    enum class DlssMode : uint32_t { Dlaa, Quality, Balanced, Performance, UltraPerformance };

    explicit Streamline(Gram::VulkanRendererSpecification* renderSpec);
    ~Streamline();

    bool IsReady() const { return m_Ready; }
    bool IsSupported() const { return m_Supported; }

    // After the device exists: gives it to Streamline, then asks whether DLSS Ray Reconstruction runs on it.
    bool SetDevice(VkInstance instance, VkPhysicalDevice physicalDevice, VkDevice device, uint32_t queueFamily);
    // Before the device is destroyed (Streamline frees what it made on it).
    void Shutdown();

    std::optional<vk::Extent2D> GetRenderExtent(DlssMode mode, vk::Extent2D output) const;

    // One image given to DLSS: what an sl::Resource is made of. Its layout is the one it's really in when the
    // command buffer reaches the evaluation (the pass transitions it first).
    struct DlssImage
    {
        vk::Image           Image  = {};
        vk::ImageView       View   = {};
        vk::ImageLayout     Layout = vk::ImageLayout::eUndefined;
        vk::Extent2D        Extent = {};
        vk::Format          Format = vk::Format::eUndefined;
        vk::ImageUsageFlags Usage  = {};
    };

    // What one frame gives DLSS Ray Reconstruction (Task 5.8, step 3; docs/interlude-5.5-dlss.md). The matrices are
    // glm's (column vectors: clip = ViewToClip * WorldToView * world), without the jitter; Streamline wants its own
    // convention (sl_matrix_helpers.h), which Evaluate converts to.
    struct DlssFrame
    {
        uint32_t     FrameIndex = 0;
        DlssMode     Mode       = DlssMode::Quality;
        // The noisy color at the render resolution; the clean one at the output's (the screen's).
        DlssImage    Color, Output;
        // The guides, at the render resolution: metres along the camera's axis; current minus previous pixel;
        // diffuse albedo; specular albedo; world-space normal with linear roughness in alpha.
        DlssImage    Depth, Motion, DiffuseAlbedo, SpecularAlbedo, NormalRoughness;
        glm::mat4    WorldToView     = glm::mat4(1.0f), ViewToClip     = glm::mat4(1.0f);
        glm::mat4    PrevWorldToView = glm::mat4(1.0f), PrevViewToClip = glm::mat4(1.0f);
        glm::vec2    Jitter      = {};       // pixels from the pixel's centre: where this frame's camera rays went
        glm::vec2    MotionScale = {};       // what turns Motion's xy into DLSS's: current to previous, in [-1, 1]
        glm::vec3    CameraPosition = {}, CameraForward = {}, CameraUp = {}, CameraRight = {};
        float        Near = 0.1f, Far = 1000.0f, FovY = 0.0f, Aspect = 1.0f;   // FovY in radians
        bool         Reset = false;          // a cut: nothing of the last frames applies (a new scene, a resize, a mode)
    };

    // DLSS Ray Reconstruction for one frame: the frame token, slSetConstants, slDLSSDSetOptions, slSetTagForFrame, slEvaluateFeature,
    // recorded into `cmd`. Afterwards the command buffer's bound state is Streamline's: the next pass binds its own.
    bool Evaluate(vk::CommandBuffer cmd, const DlssFrame& frame);
    // DLSS's own resources (its history, its network) for the viewport: on a mode change, or when the chain is left.
    void FreeResources();

    // The manual hooking's proxies for the swapchain's calls (from sl.interposer's vkGetDeviceProcAddr, after SetDevice):
    // the swapchain and the frame call them instead of Vulkan's, so sl.common sees every present.
    const SwapchainFunctions& GetSwapchainFunctions() const;

private:
    std::unique_ptr<Api> m_Api;
    bool                 m_Supported = false;
    bool                 m_Ready     = false;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_DLSS_ENABLED