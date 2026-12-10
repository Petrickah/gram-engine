#pragma once

#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/BenchmarkRecorder.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanFrame.hpp"
#include "Gram/Renderer/VulkanImGui.hpp"
#include "Gram/Renderer/VulkanInstance.hpp"
#include "Gram/Renderer/VulkanPass.hpp"
#include "Gram/Renderer/VulkanProfiler.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShader.hpp"
#include "Gram/Renderer/VulkanSurface.hpp"
#include "Gram/Renderer/VulkanSwapchain.hpp"
#include "Gram/Renderer/Streamline/Streamline.hpp"

#include <chrono>
#include <functional>
#include <unordered_set>

#ifndef GRAM_EDITOR_ENABLED
#include "Gram/Renderer/VulkanPresentPass.hpp"
#endif // #ifndef GRAM_EDITOR_ENABLED

#ifdef GRAM_VULKAN_RENDERER
GRAM_NAMESPACE_BEGIN

class GLFWApplication;

struct ImGuiApplicationLayer;

class VulkanRenderer: public Renderer, public Layer<GLFWApplication>
{
public:
    ~VulkanRenderer();
    VulkanRenderer(const VulkanRendererSpecification* rendererSpec);

    template<std::derived_from<VulkanPass> T, typename... Args>
    T& AddPass(Args&&... args)
    {
        return static_cast<T&>(*m_Passes.emplace_back(std::make_unique<T>(std::forward<Args>(args)...)));
    }

public:
    bool OnStart() override;
    bool OnDrawFrame() override;
    bool OnFinish() override;
    bool OnStop() override;

    void OnResize() override { m_VulkanFrame.MarkSwapchainStale(); }

    // What a game needs to build its passes before handing them to AddPass.
    VulkanDevice&          GetDevice()          { return m_VulkanDevice; }
    const VulkanSwapchain& GetSwapchain() const { return m_VulkanSwapchain; }
    // The image a game renders its scene into, shown by the editor's viewport panel.
    std::shared_ptr<VulkanRenderTarget>& GetSceneTarget() { return m_SceneTarget; }
#ifdef GRAM_DLSS_ENABLED
    // NVIDIA's Streamline (Task 5.8): DLSS Ray Reconstruction, for the game's pass. IsSupported() before anything else.
    Streamline& GetStreamline() { return m_Streamline; }
#endif // #ifdef GRAM_DLSS_ENABLED
    GramImGuiOnly(LayerOwner<ImGuiApplicationLayer>& GetImGuiApplication() { return m_VulkanImGui; })
    // V-Sync: the swapchain is recreated with the new present mode at the start of the next frame.
    void SetVSync(bool on) { m_VulkanSwapchain.SetVSync(on); m_VulkanFrame.MarkSwapchainStale(); }
    bool GetVSync() const  { return m_VulkanSwapchain.GetVSync(); }
    // Saves the scene target (what the viewport shows, without the editor around it) as a PNG at `path`, at
    // the start of the next frame, before any pass records into it. Logs where it went.
    void RequestScreenshot(std::filesystem::path path) { m_ScreenshotPath = std::move(path); }
    // Each pass's GPU time, shown by the editor's Profiler panel.
    const VulkanProfiler& GetProfiler() const { return m_Profiler; }
    // The game's pass the profiler calls `name`, for the Profiler panel's checkbox; nullptr for the engine's own
    // (the present pass, ImGui), which can't be turned off.
    VulkanPass* FindPass(std::string_view name) const
    {
        auto found = std::ranges::find_if(m_Passes, [name](const std::unique_ptr<VulkanPass>& pass) { return name == pass->GetName(); });
        return found != m_Passes.end() ? found->get() : nullptr;
    }

    // Benchmark recordings (the Profiler panel's Record button): the engine's settings (machine, driver,
    // configuration, resolution, V-Sync, disabled passes) plus the game's, from the function it set here.
    using BenchmarkSettingsFunction = std::function<void(BenchmarkRecorder::Settings&)>;
    void SetBenchmarkSettings(BenchmarkSettingsFunction settings) { m_BenchmarkSettings = std::move(settings); }
    // Everything a recording's .json holds before its "recording" entry: the note (if any), the engine's, the game's.
    // Also what a capture without the editor (GRAM_CAPTURE) writes next to its image, so both are compared alike.
    BenchmarkRecorder::Settings CollectBenchmarkSettings(std::string_view note = {}) const;
    // A game that accumulates its image over frames (a path tracer) tells the benchmark how: `Restart` starts the
    // accumulation over (a recording starts from a clean image), `Samples` is how many per pixel it has so far,
    // which a recording can run until. Without it, recordings only run for a duration.
    struct Accumulation
    {
        std::function<void()>     Restart;
        std::function<uint64_t()> Samples;
    };
    void SetAccumulation(Accumulation accumulation) { m_Accumulation = std::move(accumulation); }
    bool HasAccumulation() const { return m_Accumulation.Restart && m_Accumulation.Samples; }
    uint64_t GetAccumulatedSamples() const { return HasAccumulation() ? m_Accumulation.Samples() : 0; }

    // `note`: what the settings can't tell (a code change, a panel moved), written first in the .json; empty = none.
    // `samples` > 0: the recording runs until the accumulation has that many per pixel, however long it takes
    // (`durationSeconds` ignored); 0: for `durationSeconds`, however many it gathers. Either way it ends with a
    // capture of what it rendered, <name>_capture.png next to its .csv.
    bool StartRecording(const std::filesystem::path& folder, float intervalSeconds, float durationSeconds, std::string_view note = {}, uint64_t samples = 0);
    void StopRecording() { m_Recorder.Stop(); RequestBenchmarkCapture(); }   // stopped early: still the capture of what it measured
    const BenchmarkRecorder& GetRecorder() const { return m_Recorder; }
    uint64_t GetRecordingSamples() const { return m_RecordingSamples; }   // the running recording's target, 0 = a duration

private:
    bool RecreateSwapchain();
    BenchmarkRecorder::Settings EngineBenchmarkSettings() const;
    void RequestBenchmarkCapture();
    bool SaveScreenshot(const std::filesystem::path& path);

    // After the device, before the swapchain: Streamline sees the swapchain created (manual hooking).
    const SwapchainFunctions* InitStreamline();

private:
    VulkanRendererSpecification m_RendererSpec;
#ifdef GRAM_DLSS_ENABLED
    Streamline m_Streamline;
#endif // #ifdef GRAM_DLSS_ENABLED
    VulkanInstance m_VulkanInstance;
    VulkanSurface m_VulkanSurface;
    VulkanDevice m_VulkanDevice;
    VulkanSwapchain m_VulkanSwapchain;
    VulkanFrame m_VulkanFrame;
    VulkanProfiler m_Profiler;
    std::optional<std::filesystem::path> m_ScreenshotPath;
    std::shared_ptr<VulkanRenderTarget> m_SceneTarget;
    BenchmarkRecorder                   m_Recorder;
    BenchmarkSettingsFunction           m_BenchmarkSettings;
    Accumulation                        m_Accumulation;
    uint64_t                            m_RecordingSamples = 0;
    std::optional<std::chrono::steady_clock::time_point> m_LastFrameStart;   // a frame's time = from one OnDrawFrame to the next
    GramImGuiOnly(VulkanImGui m_VulkanImGui);

#ifndef GRAM_EDITOR_ENABLED
    // Without the editor's Viewport (Release, Final), the scene goes straight to the swapchain, under
    // the game's own ImGui panels in Release.
    VulkanPresentPass m_VulkanPresentPass;
#endif // #ifndef GRAM_EDITOR_ENABLED

private:
    std::vector<std::unique_ptr<VulkanPass>> m_Passes;
    // The game's passes whose last Record failed: skipped, not fatal, and logged only when that changes.
    std::unordered_set<const VulkanPass*>    m_FailingPasses;
};

GRAM_NAMESPACE_END
#endif // #ifdef GRAM_VULKAN_RENDERER