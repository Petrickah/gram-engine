#pragma once

#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/BenchmarkRecorder.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanPass.hpp"

#ifdef GRAM_OIDN_ENABLED

#include "OpenImageDenoise/oidn.hpp"

namespace Gram
{
    class VulkanDevice;
    class VulkanRenderTarget;
}

// OpenImageDenoise's RT filter over the accumulated color, with the ray tracer's albedo and normal as guides.
// The images reach it through host-visible Vulkan buffers (one set per frame in flight: a slot's copies are done
// once Begin waited on its fence), then through OIDN's own buffers: the denoiser may run on another device (Metal,
// CUDA) and, async, may still be running while the GPU writes the next copies. One job at a time: started in one
// frame, waited for (sync) in the next, its output uploaded then. Three frames behind the image it denoises.
class DenoisePass: public Gram::VulkanPass
{
public:
    struct Settings
    {
        int           Device  = -1;                       // a physical device's ID (oidn::getNumPhysicalDevices); -1 = OIDN's choice
        bool          Async   = true;                     // false: denoised while recording, the frame waits for it
        oidn::Quality Quality = oidn::Quality::Balanced;  // OIDN's advice for real time
        bool          CleanAux = false;                   // on: the albedo and normal are noise-free (averaged over many samples);
                                                          // off: the filter cleans them too, and its edges follow theirs (1 spp)

        bool operator==(const Settings&) const = default;
    };

public:
    DenoisePass(Gram::VulkanDevice& device, std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> inputs, vk::Format format = vk::Format::eR32G32B32A32Sfloat);
    ~DenoisePass() override;

    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputColor() { return m_TargetOutput; }

    bool Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    bool Bypass(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;
    const char* GetName() const override { return "Denoise"; }

    // What ran, for a benchmark recording's settings (next to the ray tracer's, VulkanRenderer::SetBenchmarkSettings).
    void AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const;

#ifdef GRAM_IMGUI_ENABLED
    void DrawDenoiserUI();
    void RegisterPanels(std::unique_ptr<Gram::Editor>& editor)
    {
        editor->AddPanel("Debug/Denoiser", [this] { DrawDenoiserUI(); });
    }
#endif // #ifdef GRAM_IMGUI_ENABLED

private:
    using ReadMapping  = Gram::VulkanBuffer::Mapping<glm::vec4, Gram::VulkanBuffer::Access::Read>;
    using WriteMapping = Gram::VulkanBuffer::Mapping<glm::vec4, Gram::VulkanBuffer::Access::Write>;

    // The Vulkan side, per frame in flight. Mappings after their buffers: destroyed first (unmap, then free).
    struct Slot
    {
        Gram::VulkanBuffer ColorBuffer, AlbedoBuffer, NormalBuffer; // GPU -> CPU
        ReadMapping        ColorData,   AlbedoData,   NormalData;   // GPU -> CPU
        Gram::VulkanBuffer ResultBuffer;   // CPU -> GPU
        WriteMapping       ResultData;     // CPU -> GPU
        vk::Extent2D       Extent = {};    // the size of its buffers
        bool               Filled = false; // the GPU copied a frame into it
    };

    // The OIDN side: one job at a time, so one set of buffers and one filter, recreated with the size or the settings.
    struct Denoiser
    {
        oidn::BufferRef Color, Albedo, Normal, Output;
        oidn::FilterRef Filter;
        vk::Extent2D    Extent = {};
    };

    bool OnPrepare(Gram::VulkanPass::Context ctx);
    Slot CreateSlot(Gram::VulkanDevice& device, vk::Extent2D extent);
    void ApplySettings();                        // the device (re)created, the filter dropped, when the settings changed
    bool CreateDenoiser(vk::Extent2D extent);
    bool CheckError(const char* what);           // logs OIDN's last error; false when there was one

private:
    std::shared_ptr<Gram::VulkanRenderTarget>                m_SizeOf = nullptr;
    std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> m_TargetInputs;
    std::shared_ptr<Gram::VulkanRenderTarget>                m_TargetOutput;

    std::array<std::optional<Slot>, Gram::vkMaxFramesInFlight> m_Slots;

    oidn::DeviceRef                                  m_Device;
    Denoiser                                         m_Denoiser;
    bool                                             m_Pending = false;   // a job was started and not waited for yet
    Settings                                         m_Settings;          // what the panel edits
    std::optional<Settings>                          m_Applied;           // what the device and the filter were made with
    std::vector<std::pair<int, std::string>>         m_PhysicalDevices;   // ID, "name (type)"
    std::string                                      m_DeviceLabel;       // the device in use
    float                                            m_CpuMs = 0.0f;      // this frame's time on the CPU: waiting, copying, denoising
};

#endif // #ifdef GRAM_OIDN_ENABLED
