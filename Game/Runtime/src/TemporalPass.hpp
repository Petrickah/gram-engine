#pragma once

#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShaderPass.hpp"

#include "Passes.generated.hpp"

#include <functional>
#include <memory>

#ifdef GRAM_VULKAN_RENDERER

// The temporal accumulation (Task 5.6, docs/wave-5-temporal-reprojection.md): Content/shaders/Temporal.hlsl, one
// thread per pixel, this frame blended with the history read where the pixel's point was last frame. The shader
// reads the history at other pixels than the one it writes, so it reads last frame's copy: after the dispatch, this
// pass copies its result into m_History and the scene's depth into m_HistoryDepth, for the next frame.
//
// Its output is given, not its own: Accumulate's, so whichever of the two runs, the passes after it (Denoise,
// DepthOfField) read the same image. The other one is disabled (the Profiler panel, until step 4's switch).
class TemporalPass : public Gram::VulkanShaderPass<TemporalParams>
{
public:
    // This frame's settings, asked once per frame; `historyRecreated`: the history images were (re)made this frame,
    // so there's nothing in them yet and the uniform's reset must be 1.
    using FillFunction = std::function<TemporalParams(bool historyRecreated)>;

    TemporalPass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader,
                 std::shared_ptr<Gram::VulkanRenderTarget> color, std::shared_ptr<Gram::VulkanRenderTarget> motion,
                 std::shared_ptr<Gram::VulkanRenderTarget> depth, std::shared_ptr<Gram::VulkanRenderTarget> output,
                 FillFunction fill);

protected:
    bool OnPrepare(Gram::VulkanPass::Context ctx) override;
    void Fill(TemporalParams& params, Gram::VulkanPass::Context ctx) override;
    bool OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    // Disabled: nothing drawn (Accumulate fills the output), and the history goes stale: enabled again, it starts over.
    bool Bypass(vk::CommandBuffer, Gram::VulkanPass::Context) override { m_HistoryRecreated = true; return true; }

private:
    std::shared_ptr<Gram::VulkanRenderTarget> m_Color;
    std::shared_ptr<Gram::VulkanRenderTarget> m_Depth;
    std::shared_ptr<Gram::VulkanRenderTarget> m_Output;
    std::shared_ptr<Gram::VulkanRenderTarget> m_History;        // last frame's result (rgb, alpha = the history length)
    std::shared_ptr<Gram::VulkanRenderTarget> m_HistoryDepth;   // last frame's depth
    FillFunction                              m_Fill;
    bool                                      m_HistoryRecreated = true;   // nothing in the history yet
};

#endif // #ifdef GRAM_VULKAN_RENDERER
