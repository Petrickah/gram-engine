#include "TemporalPass.hpp"

#include "Gram/Logging/GramLogger.hpp"

#ifdef GRAM_VULKAN_RENDERER

TemporalPass::TemporalPass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader,
                           std::shared_ptr<Gram::VulkanRenderTarget> color, std::shared_ptr<Gram::VulkanRenderTarget> motion,
                           std::shared_ptr<Gram::VulkanRenderTarget> depth, std::shared_ptr<Gram::VulkanRenderTarget> output,
                           FillFunction fill)
    : VulkanShaderPass(device, shader)
    , m_Color(std::move(color))
    , m_Depth(depth)
    , m_Output(std::move(output))
    , m_Fill(std::move(fill))
{
    GramCheckVoid(m_Color && motion && m_Depth && m_Output, "TemporalPass: an image is missing");

    // The history: sampled by the shader, written by the copies at the end of each frame.
    const vk::Extent2D extent = m_Color->GetImage().GetExtent();
    m_History      = std::make_shared<Gram::VulkanRenderTarget>(device, extent, vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);
    m_HistoryDepth = std::make_shared<Gram::VulkanRenderTarget>(device, extent, vk::Format::eR32Sfloat,          vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferDst);

    SetImage(TemporalParams::ColorBinding,        m_Color);
    SetImage(TemporalParams::MotionBinding,       std::move(motion));
    SetImage(TemporalParams::DepthBinding,        std::move(depth));
    SetImage(TemporalParams::HistoryBinding,      m_History);
    SetImage(TemporalParams::HistoryDepthBinding, m_HistoryDepth);
    SetImage(TemporalParams::ResultBinding,       m_Output);
}

// Before the base binds the images: the history follows the ray tracer's size. A new size is a new history, empty.
bool TemporalPass::OnPrepare(Gram::VulkanPass::Context)
{
    GramCheck(m_Output && m_Output->GetImage().IsValid() && m_History && m_HistoryDepth, "TemporalPass: an image is invalid");

    const vk::Extent2D extent = m_Color->GetImage().GetExtent();
    for (const std::shared_ptr<Gram::VulkanRenderTarget>& history : { m_History, m_HistoryDepth })
    {
        history->RequestExtent(extent);
        if (history->ApplyRequestedExtent()) m_HistoryRecreated = true;
    }
    return true;
}

void TemporalPass::Fill(TemporalParams& params, Gram::VulkanPass::Context)
{
    params = m_Fill ? m_Fill(m_HistoryRecreated) : TemporalParams { .Reset = 1u };
    if (m_HistoryRecreated) params.Reset = 1u;   // whatever the game says: there's nothing to read
    m_HistoryRecreated = false;
}

bool TemporalPass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context)
{
    const vk::Extent2D extent = m_Output->GetImage().GetExtent();
    cmd.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);

    // This frame's result and depth become the next frame's history: copies, same size, no filtering. The next
    // frame's Record brings them back to the layouts the shader reads them in; the output is left for the passes
    // after this one (Denoise) to transition, as every pass does.
    m_Output->GetImage().Blit(cmd, m_History->GetImage().GetState(), vk::Filter::eNearest);
    m_Depth ->GetImage().Blit(cmd, m_HistoryDepth->GetImage().GetState(), vk::Filter::eNearest);
    return true;
}

#endif // #ifdef GRAM_VULKAN_RENDERER
