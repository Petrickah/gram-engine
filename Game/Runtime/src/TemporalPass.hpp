#pragma once

#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShaderPass.hpp"

#include "Passes.generated.hpp"

#include <array>
#include <functional>
#include <memory>

#ifdef GRAM_VULKAN_RENDERER

// The temporal accumulation (Task 5.6, docs/wave-5-temporal-reprojection.md): Content/shaders/Temporal.hlsl, one
// thread per pixel, this frame blended with the history read where the pixel's point was last frame. The shader
// reads the history at other pixels than the one it writes, so it reads last frame's copy: after the dispatch, this
// pass copies its result into m_History and the depth it used into m_HistoryDepth, for the next frame.
//
// It runs after the denoiser, on the denoised image (OIDN keeps the correlated noise a reprojected history has, so
// the history is made of denoised frames instead), and writes its result back into that same image, so the passes
// after it (DepthOfField) read it whether this pass runs or not. A second one may run before the denoiser, on the
// noisy frame (Task 5.13's experiment, `name` "TemporalBefore", no latency): fewer noisy samples' worth of noise for
// OIDN, its history read from the nearest pixel (`nearest_history`) so the noise stays uncorrelated.
//
// The denoiser is a few frames behind: the image it gives at frame N is frame N - latency's. Its motion vectors, its
// depth and whether anything moved must be that frame's too, so this pass keeps the last few of them in a ring and
// hands the shader the ones `latency` frames old. A change of latency (the denoiser switched on, off, async) starts
// the history over.
class TemporalPass : public Gram::VulkanShaderPass<TemporalParams>
{
public:
    // This frame's settings, asked once per frame: Moving = whether anything moved this frame (the pass delays it
    // with the rest), Reset = start the history over (a recording, Take Picture), MaxHistory, DepthTolerance.
    using FillFunction    = std::function<TemporalParams()>;
    using LatencyFunction = std::function<uint32_t()>;          // frames between a frame and its denoised image
    using FrameFunction   = std::function<void(uint64_t frames)>; // after each frame's count: the history's length

    static constexpr uint32_t MaxLatency = 3;

    // `color`: the image to stabilize, which the result is copied back into; `motion`, `depth`: the scene's.
    // `name`: the profiler's (and GRAM_DISABLE_PASSES'), so two of them can be told apart.
    TemporalPass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader,
                 std::shared_ptr<Gram::VulkanRenderTarget> color, std::shared_ptr<Gram::VulkanRenderTarget> motion,
                 std::shared_ptr<Gram::VulkanRenderTarget> depth, FillFunction fill, LatencyFunction latency,
                 const char* name = TemporalParams::Shader);

    const char* GetName() const override { return m_Name; }
    void SetOnFrame(FrameFunction onFrame) { m_OnFrame = std::move(onFrame); }

    // The history's length, as the shader counts it where nothing was rejected: one more frame each time, capped
    // to MaxHistory while anything moves, 1 after a reset.
    uint64_t GetHistoryFrames() const { return m_Frames; }
    uint32_t GetLatency()       const { return m_AppliedLatency; }

    bool Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

protected:
    bool OnPrepare(Gram::VulkanPass::Context ctx) override;
    void Fill(TemporalParams& params, Gram::VulkanPass::Context ctx) override;
    bool OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    // Disabled: the image passes through untouched and nothing is recorded; the ring and the history go stale, so
    // enabled again, both start over.
    bool Bypass(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

private:
    // This frame's motion, depth and Moving into the ring; the ones `latency` frames old into the images the shader reads.
    void Delay(vk::CommandBuffer cmd, bool moving);

    struct Delayed
    {
        std::shared_ptr<Gram::VulkanRenderTarget> Motion;
        std::shared_ptr<Gram::VulkanRenderTarget> Depth;
        bool                                      Moving = false;
    };

    std::shared_ptr<Gram::VulkanRenderTarget> m_Color;          // the denoised image: read, then overwritten with the result
    std::shared_ptr<Gram::VulkanRenderTarget> m_Motion;         // the scene's, this frame's
    std::shared_ptr<Gram::VulkanRenderTarget> m_Depth;          // the scene's, this frame's
    std::shared_ptr<Gram::VulkanRenderTarget> m_Output;         // the shader's result, copied into m_Color and m_History
    std::shared_ptr<Gram::VulkanRenderTarget> m_DelayedMotion;  // what the shader reads: `latency` frames old
    std::shared_ptr<Gram::VulkanRenderTarget> m_DelayedDepth;
    std::shared_ptr<Gram::VulkanRenderTarget> m_History;        // last frame's result (rgb, alpha = the history length)
    std::shared_ptr<Gram::VulkanRenderTarget> m_HistoryDepth;   // the depth last frame's result was made with
    std::array<Delayed, MaxLatency + 1>       m_Ring;           // the last frames' motion, depth and Moving, by frame
    uint64_t                                  m_RingFrame = 0;  // frames pushed into the ring
    bool                                      m_DelayedMoving = false;

    const char*                               m_Name;
    FillFunction                              m_Fill;
    TemporalParams                            m_Params {};      // this frame's, from m_Fill (Record), used by Fill
    LatencyFunction                           m_Latency;
    FrameFunction                             m_OnFrame;
    uint32_t                                  m_AppliedLatency = 0;
    uint64_t                                  m_Frames         = 0;
    bool                                      m_WasMoving      = false;
    bool                                      m_HistoryRecreated = true;   // nothing in the history yet
};

#endif // #ifdef GRAM_VULKAN_RENDERER
