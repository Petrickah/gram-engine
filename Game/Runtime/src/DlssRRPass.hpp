#pragma once

#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanPass.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanRenderer.hpp"

#include <functional>
#include <memory>
#include <optional>

#ifdef GRAM_DLSS_ENABLED

class RayTracingScene;

// DLSS Ray Reconstruction (Task 5.8, step 3; docs/interlude-5.5-dlss.md): the ray tracer's noisy 1-spp frame and its
// guides, at DLSS's render resolution, denoised and upscaled over time into an image of the scene target's size, in
// one evaluation. On its chain it replaces Accumulate, both temporal passes, Denoise, DepthOfField, Resample and
// Sharpen; a ToneMapping of its own follows it into the scene target (DLSS takes and gives HDR).
//
// The pass gathers what the frame is (the images in the layouts DLSS reads them in, the camera, the jitter) into a
// Streamline::DlssFrame; Streamline::Evaluate gives it to DLSS.
class DlssRRPass : public Gram::VulkanPass
{
public:
    using Mode          = Gram::Streamline::DlssMode;
    using FrameFunction = std::function<void(uint64_t frames)>;   // after each evaluation: frames since the last reset

    // `sizeOf`: the image whose size the output follows (the scene target).
    DlssRRPass(Gram::VulkanDevice& device, Gram::Streamline& streamline, RayTracingScene& scene, std::shared_ptr<Gram::VulkanRenderTarget> sizeOf);
    ~DlssRRPass() override;

    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutput() { return m_Output; }

    Mode GetMode() const { return m_Mode; }
    void SetMode(Mode mode);
    // Starts DLSS's history over at the next frame (a recording, Take Picture): DLSS's own `reset`.
    void Restart() { m_Reset = true; }
    void SetOnFrame(FrameFunction onFrame) { m_OnFrame = std::move(onFrame); }

    // The ray tracer's resolution for a scene target this size in the current mode: asked by the scene every frame
    // on this chain (RayTracingScene::SetRenderExtent), so cached per (mode, size).
    std::optional<vk::Extent2D> GetRenderExtent(vk::Extent2D target);
    // Any mode's, for the UI: asked again each time, not cached, not logged.
    std::optional<vk::Extent2D> PreviewRenderExtent(Mode mode, vk::Extent2D target) const { return m_Streamline.GetRenderExtent(mode, target); }

    // DLSS's resources are freed when the chain is left (the denoiser switched back to OIDN): after this frame is
    // submitted (OnPresented), as for a mode change.
    void Leave();
    bool OnPresented() override;

    bool Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    // Disabled in the Profiler: the noisy color, magnified into the output.
    bool Bypass(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    const char* GetName() const override { return "DlssRR"; }

    static constexpr const char* ModeNames[] = { "DLAA", "Quality", "Balanced", "Performance", "Ultra Performance" };

private:
    Gram::Streamline::DlssFrame BuildFrame();
    // The camera's matrices, now and one frame ago, from the scene's uniform (glm's convention; Evaluate converts).
    void FillMatrices(Gram::Streamline::DlssFrame& frame) const;

private:
    Gram::VulkanDevice&                       m_Device;
    Gram::Streamline&                         m_Streamline;
    RayTracingScene&                          m_Scene;
    std::shared_ptr<Gram::VulkanRenderTarget> m_SizeOf;
    std::shared_ptr<Gram::VulkanRenderTarget> m_Output;
    Mode                                      m_Mode            = Mode::Quality;
    bool                                      m_Reset           = true;    // the first frame has no history
    bool                                      m_Allocated       = false;   // evaluated since the last free: DLSS holds resources
    bool                                      m_FreeResources   = false;   // after this frame's submit: a mode change, or leaving the chain
    uint32_t                                  m_FrameIndex      = 0;
    uint64_t                                  m_Frames          = 0;       // since the last reset
    std::optional<uint64_t>                   m_InputGeneration;           // the ray tracer's color's: a new one resets
    FrameFunction                             m_OnFrame;

    struct CachedExtent
    {
        Mode         Mode;
        vk::Extent2D Target;
        vk::Extent2D Render;
    };
    std::optional<CachedExtent> m_CachedExtent;
};

#endif // #ifdef GRAM_DLSS_ENABLED
