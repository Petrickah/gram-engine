#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanPass.hpp"

#include "DenoisePass.hpp"

#include <chrono>

#ifdef GRAM_OIDN_ENABLED

namespace
{
    const char* DeviceTypeName(oidn::DeviceType type)
    {
        switch (type)
        {
            case oidn::DeviceType::CPU:   return "CPU";
            case oidn::DeviceType::SYCL:  return "SYCL";
            case oidn::DeviceType::CUDA:  return "CUDA";
            case oidn::DeviceType::HIP:   return "HIP";
            case oidn::DeviceType::Metal: return "Metal";
            default:                      return "?";
        }
    }
}

DenoisePass::DenoisePass(Gram::VulkanDevice& device, std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> inputs, vk::Format format /*= vk::Format::eR32G32B32A32Sfloat*/)
    : m_SizeOf(inputs.at(0)), m_TargetInputs(inputs)
    , m_TargetOutput(std::make_shared<Gram::VulkanRenderTarget>(device, m_SizeOf->GetImage().GetExtent(), format, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst))
{
    // The devices OIDN can run on here (its modules next to the executable): the panel's list.
    const int count = oidn::getNumPhysicalDevices();
    for (int id = 0; id < count; id++)
    {
        const oidn::PhysicalDeviceRef physical(id);
        m_PhysicalDevices.emplace_back(id, std::format("{} ({})", physical.get<std::string>("name"), DeviceTypeName(physical.get<oidn::DeviceType>("type"))));
    }
    ApplySettings();

    // On the CPU a frame took 1.2 s on the Legion Go S (OIDN has no GPU device for its AMD APU): the editor froze.
    // Off by default there; the Profiler panel's checkbox turns it on.
    if (m_Device && m_Device.get<oidn::DeviceType>("type") == oidn::DeviceType::CPU)
    {
        SetEnabled(false);
        GramWarning("Denoise: no GPU device for OpenImageDenoise here, only the CPU: off until turned on in the Profiler panel");
    }
}

// A job still running uses the device's buffers: waited for, or quitting hangs on it.
DenoisePass::~DenoisePass()
{
    if (m_Device) m_Device.sync();
}

bool DenoisePass::CheckError(const char* what)
{
    const char* message = nullptr;
    if (!m_Device || m_Device.getError(message) == oidn::Error::None) return true;
    GramWarning("Denoise: {}: {}", what, message ? message : "unknown error");
    return false;
}

void DenoisePass::ApplySettings()
{
    if (m_Applied && *m_Applied == m_Settings) return;

    if (m_Device) m_Device.sync();   // nothing of the old device's may still be running
    m_Pending  = false;
    m_Denoiser = {};                 // recreated at the next Record, with the new quality or device

    if (!m_Applied || m_Applied->Device != m_Settings.Device)
    {
        m_Device = m_Settings.Device < 0 ? oidn::newDevice() : oidn::newDevice(m_Settings.Device);
        m_Device.commit();
        if (!CheckError("creating the device"))
        {
            m_Device = oidn::newDevice(oidn::DeviceType::CPU);   // always there
            m_Device.commit();
            CheckError("creating the CPU device");
        }
        m_DeviceLabel = DeviceTypeName(m_Device.get<oidn::DeviceType>("type"));
        GramInfo("Denoise: running on {}", m_DeviceLabel);
    }
    m_Applied = m_Settings;
}

bool DenoisePass::CreateDenoiser(vk::Extent2D extent)
{
    const size_t w = extent.width, h = extent.height, row = 16 * w, size = row * h;

    m_Denoiser = {};
    m_Denoiser.Color  = m_Device.newBuffer(size);
    m_Denoiser.Albedo = m_Device.newBuffer(size);
    m_Denoiser.Normal = m_Device.newBuffer(size);
    m_Denoiser.Output = m_Device.newBuffer(size);

    // RGBA floats, as the Vulkan images are: Float3 with a 16-byte pixel stride ignores the alpha.
    m_Denoiser.Filter = m_Device.newFilter("RT");
    m_Denoiser.Filter.setImage("color",  m_Denoiser.Color,  oidn::Format::Float3, w, h, 0, 16, row);
    m_Denoiser.Filter.setImage("albedo", m_Denoiser.Albedo, oidn::Format::Float3, w, h, 0, 16, row);
    m_Denoiser.Filter.setImage("normal", m_Denoiser.Normal, oidn::Format::Float3, w, h, 0, 16, row);
    m_Denoiser.Filter.setImage("output", m_Denoiser.Output, oidn::Format::Float3, w, h, 0, 16, row);
    m_Denoiser.Filter.set("hdr",      true);
    m_Denoiser.Filter.set("cleanAux", m_Settings.CleanAux);   // the guides take the color's rays: as noisy as it, unless accumulated
    m_Denoiser.Filter.set("quality",  m_Settings.Quality);
    m_Denoiser.Filter.commit();
    m_Denoiser.Extent = extent;
    return CheckError("creating the filter");
}

DenoisePass::Slot DenoisePass::CreateSlot(Gram::VulkanDevice& device, vk::Extent2D extent)
{
    const vk::DeviceSize size = 16 * extent.width * extent.height;
    const vk::MemoryPropertyFlags readback = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent | vk::MemoryPropertyFlagBits::eHostCached;
    const vk::MemoryPropertyFlags upload   = vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent;

    DenoisePass::Slot slot {
        .ColorBuffer  = Gram::VulkanBuffer::Create(device, size, readback, vk::BufferUsageFlagBits::eTransferDst),
        .AlbedoBuffer = Gram::VulkanBuffer::Create(device, size, readback, vk::BufferUsageFlagBits::eTransferDst),
        .NormalBuffer = Gram::VulkanBuffer::Create(device, size, readback, vk::BufferUsageFlagBits::eTransferDst),
        .ResultBuffer = Gram::VulkanBuffer::Create(device, size, upload,   vk::BufferUsageFlagBits::eTransferSrc),
    };

    slot.Extent     = extent;
    slot.ColorData  = slot.ColorBuffer .Map<glm::vec4, Gram::VulkanBuffer::Access::Read>();
    slot.AlbedoData = slot.AlbedoBuffer.Map<glm::vec4, Gram::VulkanBuffer::Access::Read>();
    slot.NormalData = slot.NormalBuffer.Map<glm::vec4, Gram::VulkanBuffer::Access::Read>();
    slot.ResultData = slot.ResultBuffer.Map<glm::vec4, Gram::VulkanBuffer::Access::Write>();
    return slot;
}

bool DenoisePass::Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    if (!OnPrepare(ctx)) return false;   // an output of our own still follows its size

    const auto start = std::chrono::steady_clock::now();
    ApplySettings();

    const vk::Extent2D extent = m_TargetInputs[0]->GetImage().GetExtent();
    const size_t       size   = 16 * static_cast<size_t>(extent.width) * extent.height;

    std::optional<DenoisePass::Slot>& entry = m_Slots[ctx.ActiveFrame.FrameIndex];
    if (!entry || entry->Extent != extent)
    {
        entry.reset();                                  // destroyed in reverse order: the mappings (unmap), then the buffers
        entry.emplace(CreateSlot(ctx.Device, extent));  // constructed, never assigned
    }
    DenoisePass::Slot& slot = *entry;

    if (m_Denoiser.Extent != extent)
    {
        m_Device.sync();      // a job of the old size is dropped
        m_Pending = false;
        if (!CreateDenoiser(extent)) m_Denoiser = {};
    }

    bool ready = false;   // this slot's ResultBuffer holds a denoised image (the GPU's last read of it is done: its fence)

    // 1. Async: the job started last frame, waited for, its output into this slot's buffer.
    if (m_Pending)
    {
        m_Device.sync();
        m_Pending = false;
        if (CheckError("denoising"))
        {
            m_Denoiser.Output.read(0, size, slot.ResultData.Data());
            ready = true;
        }
    }

    // 2. What this slot copied two frames ago, handed to the denoiser: started (async) or done now.
    if (slot.Filled && m_Denoiser.Filter)
    {
        m_Denoiser.Color .write(0, size, slot.ColorData .Data());
        m_Denoiser.Albedo.write(0, size, slot.AlbedoData.Data());
        m_Denoiser.Normal.write(0, size, slot.NormalData.Data());
        if (m_Settings.Async)
        {
            m_Denoiser.Filter.executeAsync();
            m_Pending = true;
        }
        else
        {
            m_Denoiser.Filter.execute();
            if (CheckError("denoising"))
            {
                m_Denoiser.Output.read(0, size, slot.ResultData.Data());
                ready = true;
            }
        }
    }

    // 3. The output: the denoised image, or the input as it is until there is one.
    Gram::VulkanImage& output = m_TargetOutput->GetImage();
    const vk::BufferImageCopy region {
        .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .imageExtent      = { extent.width, extent.height, 1 },
    };
    if (ready)
    {
        output.Transition(cmd, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        cmd.copyBufferToImage(slot.ResultBuffer.Get(), output.GetHandle(), vk::ImageLayout::eTransferDstOptimal, 1, &region);
    }
    else
    {
        m_TargetInputs[0]->GetImage().Blit(cmd, output.GetState());
    }

    // 4. This frame's color, albedo and normal into the slot, for when it comes round again.
    const std::array<Gram::VulkanBuffer*, 3> buffers { &slot.ColorBuffer, &slot.AlbedoBuffer, &slot.NormalBuffer };
    for (size_t i = 0; i < buffers.size(); i++)
    {
        Gram::VulkanImage& input = m_TargetInputs[i]->GetImage();
        input.Transition(cmd, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        cmd.copyImageToBuffer(input.GetHandle(), vk::ImageLayout::eTransferSrcOptimal, buffers[i]->Get(), 1, &region);
    }
    const vk::MemoryBarrier2 toHost {
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,     .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    cmd.pipelineBarrier2(vk::DependencyInfo { .memoryBarrierCount = 1, .pMemoryBarriers = &toHost });
    slot.Filled = true;

    output.Transition(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderSampledRead);

    m_CpuMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    return true;
}

bool DenoisePass::OnPrepare(Gram::VulkanPass::Context ctx)
{
    GramCheck(m_TargetOutput && m_TargetOutput->GetImage().IsValid(), "DenoisePass: the output image was invalid");
    GramCheck(m_TargetInputs[0] && m_TargetInputs[1] && m_TargetInputs[2], "DenoisePass: an input is missing");

    m_TargetOutput->RequestExtent(m_SizeOf->GetImage().GetExtent());
    m_TargetOutput->ApplyRequestedExtent();
    return true;
}

bool DenoisePass::Bypass(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    if (!OnPrepare(ctx)) return false;   // an output of our own still follows its size

    Gram::VulkanImage& output = m_TargetOutput->GetImage();
    m_TargetInputs[0]->GetImage().Blit(cmd, output.GetState());

    // Left ready to sample, like Record leaves it.
    output.Transition(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderSampledRead);
    return true;
}

void DenoisePass::AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const
{
    if (!IsEnabled())
    {
        settings.push_back({ "denoiser", "off" });
        return;
    }
    constexpr std::array qualities { oidn::Quality::Fast, oidn::Quality::Balanced, oidn::Quality::High };
    constexpr std::array qualityNames { "fast", "balanced", "high" };
    const auto quality = std::find(qualities.begin(), qualities.end(), m_Settings.Quality);
    settings.push_back({ "denoiser", std::format("OIDN on {}, {}, {}, {}", m_DeviceLabel,
        quality != qualities.end() ? qualityNames[quality - qualities.begin()] : "default", m_Settings.Async ? "async" : "sync",
        m_Settings.CleanAux ? "clean aux" : "noisy aux") });
}

#ifdef GRAM_IMGUI_ENABLED
void DenoisePass::DrawDenoiserUI()
{
    // The device: OIDN's choice, or one of the physical devices it found. Applied at the next frame.
    const auto current = std::find_if(m_PhysicalDevices.begin(), m_PhysicalDevices.end(), [this](const auto& device) { return device.first == m_Settings.Device; });
    const char* preview = current != m_PhysicalDevices.end() ? current->second.c_str() : "Automatic";
    if (ImGui::BeginCombo("Device", preview))
    {
        if (ImGui::Selectable("Automatic", m_Settings.Device < 0)) m_Settings.Device = -1;
        for (const auto& [id, label] : m_PhysicalDevices)
        {
            if (ImGui::Selectable(label.c_str(), m_Settings.Device == id)) m_Settings.Device = id;
        }
        ImGui::EndCombo();
    }
    ImGui::TextDisabled("running on %s", m_DeviceLabel.c_str());

    constexpr std::array qualities { oidn::Quality::Fast, oidn::Quality::Balanced, oidn::Quality::High };
    constexpr std::array qualityNames { "Fast", "Balanced", "High" };
    int quality = static_cast<int>(std::distance(qualities.begin(), std::find(qualities.begin(), qualities.end(), m_Settings.Quality)));
    if (ImGui::Combo("Quality", &quality, qualityNames.data(), static_cast<int>(qualityNames.size()))) m_Settings.Quality = qualities[quality];

    ImGui::Checkbox("Clean aux", &m_Settings.CleanAux);
    ImGui::SetItemTooltip("On: the albedo and normal are taken as noise-free (accumulated over many samples).\nOff: the filter denoises them too (one sample per pixel).");

    ImGui::Checkbox("Async", &m_Settings.Async);
    ImGui::SetItemTooltip("On: the denoiser runs while the next frame is prepared, one frame later.\nOff: the frame waits for it.");

    ImGui::Text("CPU %.2f ms", m_CpuMs);
    ImGui::SetItemTooltip("This pass's time on the CPU per frame: waiting for the denoiser and copying the images.\nThe profiler shows only the GPU's.");
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #ifdef GRAM_OIDN_ENABLED
