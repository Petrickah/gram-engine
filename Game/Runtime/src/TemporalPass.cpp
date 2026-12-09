#include "TemporalPass.hpp"

#include "Gram/Logging/GramLogger.hpp"

#include <algorithm>

#ifdef GRAM_VULKAN_RENDERER

namespace
{
    std::shared_ptr<Gram::VulkanRenderTarget> MakeTarget(Gram::VulkanDevice& device, vk::Extent2D extent, vk::Format format, vk::ImageUsageFlags usage)
    {
        return std::make_shared<Gram::VulkanRenderTarget>(device, extent, format, usage);
    }

    // Resized to `extent` when it differs; true when it was recreated (its content is gone).
    bool Follow(const std::shared_ptr<Gram::VulkanRenderTarget>& target, vk::Extent2D extent)
    {
        target->RequestExtent(extent);
        return target->ApplyRequestedExtent();
    }

    // The whole of one image into another of the same format: a plain copy, cheaper than a blit (no filtering, no
    // conversion); a blit when the sizes differ. Leaves both in their transfer layouts, as a blit does.
    void Copy(vk::CommandBuffer cmd, Gram::VulkanRenderTarget& source, Gram::VulkanRenderTarget& destination)
    {
        Gram::VulkanImage& from = source.GetImage();
        Gram::VulkanImage& to   = destination.GetImage();
        if (from.GetExtent() != to.GetExtent()) { from.Blit(cmd, to.GetState(), vk::Filter::eNearest); return; }

        from.Transition(cmd, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        to  .Transition(cmd, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        const vk::Extent2D extent = from.GetExtent();
        const vk::ImageCopy region {
            .srcSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .dstSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
            .extent         = { extent.width, extent.height, 1 },
        };
        cmd.copyImage(from.GetHandle(), vk::ImageLayout::eTransferSrcOptimal, to.GetHandle(), vk::ImageLayout::eTransferDstOptimal, 1, &region);
    }
}

TemporalPass::TemporalPass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader,
                           std::shared_ptr<Gram::VulkanRenderTarget> color, std::shared_ptr<Gram::VulkanRenderTarget> motion,
                           std::shared_ptr<Gram::VulkanRenderTarget> depth, FillFunction fill, LatencyFunction latency,
                           const char* name)
    : VulkanShaderPass(device, shader)
    , m_Color(std::move(color))
    , m_Motion(std::move(motion))
    , m_Depth(std::move(depth))
    , m_Name(name)
    , m_Fill(std::move(fill))
    , m_Latency(std::move(latency))
{
    GramCheckVoid(m_Color && m_Motion && m_Depth, "TemporalPass: an image is missing");

    constexpr vk::Format rgba = vk::Format::eR32G32B32A32Sfloat;
    constexpr vk::Format r    = vk::Format::eR32Sfloat;
    // Copied into and out of; sampled only so the image can have a view (Vulkan wants one usage a view is for).
    constexpr vk::ImageUsageFlags copied  = vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
    constexpr vk::ImageUsageFlags written = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eTransferSrc;

    const vk::Extent2D extent = m_Color->GetImage().GetExtent();
    const vk::Extent2D scene  = m_Motion->GetImage().GetExtent();
    m_Output        = MakeTarget(device, extent, rgba, written);
    m_History       = MakeTarget(device, extent, rgba, copied);
    m_HistoryDepth  = MakeTarget(device, extent, r,    copied);
    m_DelayedMotion = MakeTarget(device, scene,  rgba, copied);
    m_DelayedDepth  = MakeTarget(device, scene,  r,    copied);
    for (Delayed& delayed : m_Ring)
    {
        delayed.Motion = MakeTarget(device, scene, rgba, copied);
        delayed.Depth  = MakeTarget(device, scene, r,    copied);
    }

    SetImage(TemporalParams::ColorBinding,        m_Color);
    SetImage(TemporalParams::MotionBinding,       m_DelayedMotion);
    SetImage(TemporalParams::DepthBinding,        m_DelayedDepth);
    SetImage(TemporalParams::HistoryBinding,      m_History);
    SetImage(TemporalParams::HistoryDepthBinding, m_HistoryDepth);
    SetImage(TemporalParams::ResultBinding,       m_Output);
}

void TemporalPass::Delay(vk::CommandBuffer cmd, bool moving)
{
    const uint32_t latency = std::min(m_Latency ? m_Latency() : 0u, MaxLatency);
    if (latency != m_AppliedLatency)
    {
        GramInfo("Temporal: {} frame(s) behind the scene, as the denoiser", latency);
        m_AppliedLatency   = latency;
        m_HistoryRecreated = true;   // the history was made with another frame's vectors
    }

    // The ring follows the scene's size; a new size empties it, and the history with it.
    const vk::Extent2D scene = m_Motion->GetImage().GetExtent();
    bool recreated = Follow(m_DelayedMotion, scene) | Follow(m_DelayedDepth, scene);
    for (Delayed& delayed : m_Ring) recreated |= Follow(delayed.Motion, scene) | Follow(delayed.Depth, scene);
    if (recreated) m_HistoryRecreated = true;

    // This frame's into its slot, then the slot `latency` frames back into the images the shader reads (this frame's
    // own while the ring isn't that full yet). Copies, same size, no filtering.
    const size_t slot   = m_RingFrame % m_Ring.size();
    const size_t source = m_RingFrame >= latency ? (m_RingFrame - latency) % m_Ring.size() : slot;
    Copy(cmd, *m_Motion, *m_Ring[slot].Motion);
    Copy(cmd, *m_Depth,  *m_Ring[slot].Depth);
    m_Ring[slot].Moving = moving;

    Copy(cmd, *m_Ring[source].Motion, *m_DelayedMotion);
    Copy(cmd, *m_Ring[source].Depth,  *m_DelayedDepth);
    m_DelayedMoving = m_Ring[source].Moving;
    m_RingFrame++;
}

bool TemporalPass::Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    // Asked once, here: Delay needs this frame's Moving before the base records anything.
    const TemporalParams params = m_Fill ? m_Fill() : TemporalParams { .Reset = 1u };
    if (params.Reset != 0) m_HistoryRecreated = true;
    m_Params = params;

    Delay(cmd, params.Moving != 0);
    return VulkanShaderPass::Record(cmd, ctx);
}

bool TemporalPass::Bypass(vk::CommandBuffer, Gram::VulkanPass::Context)
{
    // Nothing recorded: the ring starts empty again when the pass is enabled, and the history with it.
    m_RingFrame        = 0;
    m_HistoryRecreated = true;
    return true;
}

// Before the base binds the images: the result and the history follow the image's size. A new size is a new history, empty.
bool TemporalPass::OnPrepare(Gram::VulkanPass::Context)
{
    GramCheck(m_Color->GetImage().IsValid() && m_Output && m_History && m_HistoryDepth, "TemporalPass: an image is invalid");

    const vk::Extent2D extent = m_Color->GetImage().GetExtent();
    if (Follow(m_Output, extent) | Follow(m_History, extent) | Follow(m_HistoryDepth, extent)) m_HistoryRecreated = true;
    return true;
}

void TemporalPass::Fill(TemporalParams& params, Gram::VulkanPass::Context)
{
    // The delayed frame's Moving decides, not this one's: the image is that frame's. Its end starts the history over,
    // as Accumulate does at every change: what the history kept of the motion (its trails, the blur of its
    // resampling) would otherwise stay, its weight shrinking only as 1/n, still a tenth after 300 frames.
    const bool stopped = std::exchange(m_WasMoving, m_DelayedMoving) && !m_DelayedMoving;
    // Until the ring holds a frame `latency` frames old, the vectors aren't the image's: no history yet.
    const bool reset   = m_HistoryRecreated || stopped || m_RingFrame <= m_AppliedLatency;
    m_HistoryRecreated = false;

    const uint64_t kept = reset ? 0 : m_DelayedMoving ? std::min<uint64_t>(m_Frames, m_Params.MaxHistory) : m_Frames;
    m_Frames = kept + 1;

    params        = m_Params;
    params.Reset  = reset           ? 1u : 0u;
    params.Moving = m_DelayedMoving ? 1u : 0u;
    if (m_OnFrame) m_OnFrame(m_Frames);
}

bool TemporalPass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context)
{
    const vk::Extent2D extent = m_Output->GetImage().GetExtent();
    cmd.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);

    // The result back into the image the passes after this one read, and, with the depth it was made with, into the
    // history for the next frame. The next frame's Record brings them back to the layouts the shader reads them in;
    // the image is left for the passes after this one to transition, as every pass does.
    Copy(cmd, *m_Output,       *m_Color);
    Copy(cmd, *m_Output,       *m_History);
    Copy(cmd, *m_DelayedDepth, *m_HistoryDepth);
    return true;
}

#endif // #ifdef GRAM_VULKAN_RENDERER
