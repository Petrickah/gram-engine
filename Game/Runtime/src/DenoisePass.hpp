#pragma once

#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/Common.hpp"
#include "Gram/Renderer/BenchmarkRecorder.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanPass.hpp"

#ifdef GRAM_OIDN_ENABLED

#include "OpenImageDenoise/oidn.hpp"

// Vulkan memory exported and imported by OIDN on the same GPU: as an NT handle on Windows (its CUDA device on
// NVIDIA), as its MTLBuffer on Apple (its Metal device): the images never leave the GPU. Elsewhere, and whenever an
// import fails, the images go through host memory.
#ifdef GRAM_VULKAN_EXTERNAL_MEMORY
#define GRAM_OIDN_SHARED_MEMORY
#endif // #ifdef GRAM_VULKAN_EXTERNAL_MEMORY

namespace Gram
{
    class VulkanDevice;
    class VulkanRenderTarget;
}

// OpenImageDenoise's RT filter over the accumulated color, with the ray tracer's albedo and normal as guides.
// One job at a time: started in one frame, waited for (sync) in the next, its output copied into the image then.
//
// Through host memory (any OIDN device): host-visible Vulkan buffers, one set per frame in flight (a slot's copies
// are done once Begin waited on its fence), then OIDN's own buffers: the denoiser may run on another device (Metal,
// CUDA) and, async, may still be running while the GPU writes the next copies. Three frames behind.
//
// Shared memory (GRAM_OIDN_SHARED_MEMORY, OIDN on the same GPU as Vulkan): device-local buffers Vulkan exports and
// OIDN imports, in three sets, so neither side ever touches what the other may still be using (see RecordShared).
// The images are copied inside the VRAM only. Two frames behind.
class DenoisePass: public Gram::VulkanPass
{
public:
    struct Settings
    {
        int           Device  = -1;                       // a physical device's ID (oidn::getNumPhysicalDevices); -1 = the GPU Vulkan runs on, else OIDN's choice
        bool          Async   = true;                     // false: denoised while recording, the frame waits for it
        oidn::Quality Quality = oidn::Quality::Balanced;  // OIDN's advice for real time
        bool          CleanAux = false;                   // on: the albedo and normal are noise-free (averaged over many samples);
                                                          // off: the filter cleans them too, and its edges follow theirs (1 spp)
        bool          SharedMemory = true;                // where possible: off forces the host path, to compare

        bool operator==(const Settings&) const = default;
    };

public:
    DenoisePass(Gram::VulkanDevice& device, std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> inputs, vk::Format format = vk::Format::eR32G32B32A32Sfloat);
    ~DenoisePass() override;

    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputColor() { return m_TargetOutput; }

    // How many frames old the image it outputs is, once it outputs denoised ones (both paths): frame N denoises frame
    // N - 2's images; async, the job ends a frame later. The temporal pass after it delays its vectors as much.
    uint32_t GetLatency() const { return m_Settings.Async ? 3u : 2u; }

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

    // Shared memory: three sets, indexed by the pass's frame count. Frame N copies its images into the inputs of set
    // N % 3 and starts a job on set (N + 1) % 3's inputs (frame N - 2's: its fence was waited for), writing set N % 3's
    // output, which frame N + 1 copies into the image (or frame N itself, not async).
    static constexpr int SharedSetCount = 3;

    // Vulkan's side, kept while the size holds (settings changes keep it: the GPU may still be using it).
    struct SharedBuffers
    {
        struct Set
        {
            Gram::VulkanBuffer Color, Albedo, Normal; // Vulkan writes (copies from the images), OIDN reads
            Gram::VulkanBuffer Output;                // OIDN writes, Vulkan reads (a copy into the output image)
            int64_t            Filled = -1;           // the frame whose images were copied into the inputs
        };
        std::array<Set, SharedSetCount> Sets;
        vk::Extent2D                    Extent = {};
    };

    // OIDN's side: the same memory imported, once per set of Vulkan buffers (CUDA refuses a second import of the same
    // memory), and one filter per set (filters on one device share their scratch memory), remade with the settings.
    // Declared after m_Device, so destroyed before it and before the Vulkan memory.
    struct SharedDenoiser
    {
        struct Set { oidn::BufferRef Color, Albedo, Normal, Output; };
        std::array<Set, SharedSetCount>             Imported;
        std::array<oidn::FilterRef, SharedSetCount> Filters;   // Filters[f]: the inputs of set (f + 1) % 3, the output of set f
    };

    bool OnPrepare(Gram::VulkanPass::Context ctx);
    Slot CreateSlot(Gram::VulkanDevice& device, vk::Extent2D extent);
    void ApplySettings();                        // the device (re)created, the filter dropped, when the settings changed
    bool CreateDenoiser(vk::Extent2D extent);
    bool CheckError(const char* what);           // logs OIDN's last error; false when there was one

    bool RecordHost  (vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx, vk::Extent2D extent);
#ifdef GRAM_OIDN_SHARED_MEMORY
    bool RecordShared(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx, vk::Extent2D extent);
    bool CreateSharedBuffers(Gram::VulkanDevice& device, vk::Extent2D extent);
    bool ImportSharedBuffers();                  // once per set of Vulkan buffers: CUDA won't import the same memory twice
    bool CreateSharedFilters(vk::Extent2D extent);  // again with every settings change
    void DisableSharedMemory(const char* why);   // back to the host path for good (this device and these settings)
#endif // #ifdef GRAM_OIDN_SHARED_MEMORY

private:
    Gram::VulkanDevice&                                      m_VulkanDevice;
    std::shared_ptr<Gram::VulkanRenderTarget>                m_SizeOf = nullptr;
    std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> m_TargetInputs;
    std::shared_ptr<Gram::VulkanRenderTarget>                m_TargetOutput;

    std::array<std::optional<Slot>, Gram::vkMaxFramesInFlight> m_Slots;
    std::optional<SharedBuffers>                               m_SharedBuffers;

    oidn::DeviceRef                                  m_Device;
    Denoiser                                         m_Denoiser;
    std::optional<SharedDenoiser>                    m_SharedDenoiser;
    bool                                             m_SharedAvailable = false; // Vulkan exports, OIDN imports, both on the same GPU
    bool                                             m_UsingShared = false;     // this frame's path (shown in the panel and the benchmarks)
    int64_t                                          m_Frame = 0;               // Record calls: the shared sets' index
    int                                              m_PendingOutput = -1;      // shared: the set whose output the running job writes
    bool                                             m_Pending = false;   // a job was started and not waited for yet
    Settings                                         m_Settings;          // what the panel edits
    std::optional<Settings>                          m_Applied;           // what the device and the filter were made with
    std::vector<std::pair<int, std::string>>         m_PhysicalDevices;   // ID, "name (type)"
    std::string                                      m_DeviceLabel;       // the device in use
    float                                            m_CpuMs = 0.0f;      // this frame's time on the CPU: waiting, copying, denoising
};

#endif // #ifdef GRAM_OIDN_ENABLED
