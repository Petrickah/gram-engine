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

    // What tells Vulkan's GPU apart: its UUID (what CUDA reports too) and its name.
    struct VulkanGpu
    {
        std::array<uint8_t, VK_UUID_SIZE> UUID;
        std::string                       Name;
    };

    VulkanGpu GetVulkanGpu(const Gram::VulkanDevice& device)
    {
        const vk::PhysicalDevice physical(device.GetPhysicalDevice());
        return { device.GetDeviceUUID(), physical ? std::string(physical.getProperties().deviceName.data()) : std::string() };
    }

    // Whether OIDN's physical device is the GPU Vulkan runs on: shared memory needs both on the same one.
    bool IsSameGpu(int id, const VulkanGpu& vulkan)
    {
        const oidn::PhysicalDeviceRef physical(id);
        if (physical.get<bool>("uuidSupported"))
        {
            const oidn::UUID uuid = physical.get<oidn::UUID>("uuid");
            return std::equal(vulkan.UUID.begin(), vulkan.UUID.end(), std::begin(uuid.bytes));
        }
        // Metal has no UUID (and MoltenVK's and KosmicKrisp's differ): a Mac has one GPU, which both name the same.
        return physical.get<oidn::DeviceType>("type") == oidn::DeviceType::Metal && physical.get<std::string>("name") == vulkan.Name;
    }
}

DenoisePass::DenoisePass(Gram::VulkanDevice& device, std::array<std::shared_ptr<Gram::VulkanRenderTarget>, 3> inputs, vk::Format format /*= vk::Format::eR32G32B32A32Sfloat*/)
    : m_VulkanDevice(device), m_SizeOf(inputs.at(0)), m_TargetInputs(inputs)
    , m_TargetOutput(std::make_shared<Gram::VulkanRenderTarget>(device, m_SizeOf->GetImage().GetExtent(), format, vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst))
{
    // The devices OIDN can run on here (its modules next to the executable): the panel's list.
    const VulkanGpu vulkanGpu = GetVulkanGpu(m_VulkanDevice);
    const int count = oidn::getNumPhysicalDevices();
    for (int id = 0; id < count; id++)
    {
        const oidn::PhysicalDeviceRef physical(id);
        m_PhysicalDevices.emplace_back(id, std::format("{} ({}){}", physical.get<std::string>("name"), DeviceTypeName(physical.get<oidn::DeviceType>("type")), IsSameGpu(id, vulkanGpu) ? ", Vulkan's GPU" : ""));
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
    m_Pending        = false;
    m_PendingOutput  = -1;
    m_Denoiser       = {};           // recreated at the next Record, with the new quality or device
    // The shared filters too; the imports stay: CUDA refuses to import the same Vulkan memory twice (OS call failed).
    if (m_SharedDenoiser) m_SharedDenoiser->Filters = {};

    if (!m_Applied || m_Applied->Device != m_Settings.Device)
    {
        // A new device imports new memory: the old buffers go with the old imports (the GPU may still use them: waited for).
        if (m_SharedBuffers)
        {
            GramVulkanCheckVoid(static_cast<vk::Device>(m_VulkanDevice.GetLogicalDevice()).waitIdle(), "Denoise: waiting for the GPU");
            m_SharedDenoiser.reset();
            m_SharedBuffers.reset();
        }

        // Automatic: the GPU Vulkan runs on when OIDN has a device for it (the shared memory needs it), else OIDN's choice.
        const VulkanGpu vulkanGpu = GetVulkanGpu(m_VulkanDevice);
        int id = m_Settings.Device;
        if (id < 0)
        {
            const auto same = std::find_if(m_PhysicalDevices.begin(), m_PhysicalDevices.end(), [&](const auto& device) { return IsSameGpu(device.first, vulkanGpu); });
            if (same != m_PhysicalDevices.end()) id = same->first;
        }
        [[maybe_unused]] bool sameGpu = id >= 0 && IsSameGpu(id, vulkanGpu);   // read only where memory can be shared

        m_Device = id < 0 ? oidn::newDevice() : oidn::newDevice(id);
        m_Device.commit();
        if (!CheckError("creating the device"))
        {
            m_Device = oidn::newDevice(oidn::DeviceType::CPU);   // always there
            m_Device.commit();
            CheckError("creating the CPU device");
            sameGpu = false;
        }
        m_DeviceLabel = DeviceTypeName(m_Device.get<oidn::DeviceType>("type"));
        GramInfo("Denoise: running on {}", m_DeviceLabel);

        m_SharedAvailable = false;
#ifdef GRAM_OIDN_SHARED_MEMORY
        const bool exports = m_VulkanDevice.IsExtensionEnabled(Gram::vkExternalMemoryExtension);
#ifdef GRAM_PLATFORM_WINDOWS
        const bool imports = (m_Device.get<unsigned int>("externalMemoryTypes") & OIDN_EXTERNAL_MEMORY_TYPE_FLAG_OPAQUE_WIN32) != 0;
        const char* noImport = "OpenImageDenoise's device doesn't import NT handles";
#else
        const bool imports = m_Device.get<oidn::DeviceType>("type") == oidn::DeviceType::Metal;   // MTLBuffers: Metal only
        const char* noImport = "OpenImageDenoise isn't on Metal";
#endif
        m_SharedAvailable = sameGpu && exports && imports;
        if (m_SharedAvailable) GramInfo("Denoise: the images stay on the GPU (Vulkan memory shared with OpenImageDenoise)");
        else GramInfo("Denoise: the images go through host memory ({})",
            !sameGpu ? "OpenImageDenoise isn't on Vulkan's GPU" : !exports ? std::format("no {}", Gram::vkExternalMemoryExtension).c_str() : noImport);
#endif // #ifdef GRAM_OIDN_SHARED_MEMORY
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
    bool recorded = false;

#ifdef GRAM_OIDN_SHARED_MEMORY
    m_UsingShared = m_SharedAvailable && m_Settings.SharedMemory;
    if (m_UsingShared) recorded = RecordShared(cmd, ctx, extent);
    else
#endif // #ifdef GRAM_OIDN_SHARED_MEMORY
    recorded = RecordHost(cmd, ctx, extent);

    m_Frame++;
    m_CpuMs = std::chrono::duration<float, std::milli>(std::chrono::steady_clock::now() - start).count();
    return recorded;
}

bool DenoisePass::RecordHost(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx, vk::Extent2D extent)
{
    m_UsingShared = false;
    const size_t size = 16 * static_cast<size_t>(extent.width) * extent.height;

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
    return true;
}

#ifdef GRAM_OIDN_SHARED_MEMORY
void DenoisePass::DisableSharedMemory(const char* why)
{
    GramWarning("Denoise: {}: the images go through host memory from now on", why);
    if (m_Device) m_Device.sync();
    m_Pending         = false;
    m_PendingOutput   = -1;
    m_SharedAvailable = false;   // until the device changes
    m_SharedDenoiser.reset();
}

bool DenoisePass::CreateSharedBuffers(Gram::VulkanDevice& device, vk::Extent2D extent)
{
    const vk::DeviceSize size = 16ull * extent.width * extent.height;

    m_SharedBuffers.emplace();
    for (SharedBuffers::Set& set : m_SharedBuffers->Sets)
    {
        set.Color  = Gram::VulkanBuffer::CreateExported(device, size, vk::BufferUsageFlagBits::eTransferDst);
        set.Albedo = Gram::VulkanBuffer::CreateExported(device, size, vk::BufferUsageFlagBits::eTransferDst);
        set.Normal = Gram::VulkanBuffer::CreateExported(device, size, vk::BufferUsageFlagBits::eTransferDst);
        set.Output = Gram::VulkanBuffer::CreateExported(device, size, vk::BufferUsageFlagBits::eTransferSrc);
        if (!set.Color.IsValid() || !set.Albedo.IsValid() || !set.Normal.IsValid() || !set.Output.IsValid())
        {
            m_SharedBuffers.reset();
            return false;
        }
    }
    m_SharedBuffers->Extent = extent;
    return true;
}

bool DenoisePass::ImportSharedBuffers()
{
#ifdef GRAM_PLATFORM_WINDOWS
    const oidn::ExternalMemoryTypeFlags type = oidn::ExternalMemoryTypeFlag::OpaqueWin32 | oidn::ExternalMemoryTypeFlag::Dedicated;

    // A new NT handle per import, closed when the lambda returns: OIDN (CUDA) keeps its own reference to the memory.
    // The whole allocation is imported (its size may be larger than the buffer's), the images start at offset 0.
    const auto import = [&](const Gram::VulkanBuffer& buffer) -> oidn::BufferRef
    {
        const std::shared_ptr<void> handle = buffer.ExportWin32Handle();
        if (!handle) return {};
        return m_Device.newBuffer(type, handle.get(), nullptr, buffer.GetAllocationSize());
    };
#else
    // The MTLBuffer behind the Vulkan memory, which OIDN retains; the images start at offset 0.
    const auto import = [&](const Gram::VulkanBuffer& buffer) -> oidn::BufferRef
    {
        void* metalBuffer = buffer.ExportMetalBuffer();
        if (!metalBuffer) return {};
        return oidn::BufferRef(oidnNewSharedBufferFromMetal(m_Device.getHandle(), metalBuffer));   // C API: the C++ one is Objective-C only
    };
#endif

    m_SharedDenoiser.emplace();
    for (int i = 0; i < SharedSetCount; i++)
    {
        const SharedBuffers::Set& set      = m_SharedBuffers->Sets[i];
        SharedDenoiser::Set&      imported = m_SharedDenoiser->Imported[i];
        imported = { import(set.Color), import(set.Albedo), import(set.Normal), import(set.Output) };
        if (!CheckError("importing Vulkan's memory") || !imported.Color || !imported.Albedo || !imported.Normal || !imported.Output)
        {
            m_SharedDenoiser.reset();
            return false;
        }
    }
    return true;
}

bool DenoisePass::CreateSharedFilters(vk::Extent2D extent)
{
    const size_t w = extent.width, h = extent.height, row = 16 * w;
    for (int f = 0; f < SharedSetCount; f++)
    {
        const SharedDenoiser::Set& in  = m_SharedDenoiser->Imported[(f + 1) % SharedSetCount];   // frame - 2's images
        const SharedDenoiser::Set& out = m_SharedDenoiser->Imported[f];

        oidn::FilterRef filter = m_Device.newFilter("RT");
        filter.setImage("color",  in.Color,   oidn::Format::Float3, w, h, 0, 16, row);
        filter.setImage("albedo", in.Albedo,  oidn::Format::Float3, w, h, 0, 16, row);
        filter.setImage("normal", in.Normal,  oidn::Format::Float3, w, h, 0, 16, row);
        filter.setImage("output", out.Output, oidn::Format::Float3, w, h, 0, 16, row);
        filter.set("hdr",      true);
        filter.set("cleanAux", m_Settings.CleanAux);
        filter.set("quality",  m_Settings.Quality);
        filter.commit();
        m_SharedDenoiser->Filters[f] = filter;
    }
    if (!CheckError("creating the filters"))
    {
        m_SharedDenoiser->Filters = {};
        return false;
    }
    return true;
}

// Who touches what, with N the pass's frame and two frames in flight (Begin of frame N waited for frame N - 2):
// - the inputs of set N % 3 are written by frame N's commands and read by the job started at frame N + 2 (frame N
//   done by then); frames N + 1 and N + 2 write the other two sets; frame N + 3 writes them again, after that job
//   was waited for (at its start);
// - the output of set N % 3 is written by the job started at frame N and read by frame N + 1's commands (frame N's,
//   not async); the next job writing it starts at frame N + 3, whose Begin waited for frame N + 1.
// The host waits for OIDN (sync), Begin waits for Vulkan: no semaphore is needed, at the price of one frame's delay.
bool DenoisePass::RecordShared(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx, vk::Extent2D extent)
{
    if (!m_SharedBuffers || m_SharedBuffers->Extent != extent)
    {
        // A new size: the old sets may still be in use by the frame in flight, so the GPU is waited for (rare: the
        // renderer just did the same to resize the images).
        GramVulkanCheck_(static_cast<vk::Device>(ctx.Device.GetLogicalDevice()).waitIdle(), "Denoise: waiting for the GPU", return false);
        m_Device.sync();
        m_Pending       = false;
        m_PendingOutput = -1;
        m_SharedDenoiser.reset();
        m_SharedBuffers.reset();
        GramInfo("Denoise: shared buffers for {}x{}", extent.width, extent.height);
        if (!CreateSharedBuffers(ctx.Device, extent))
        {
            DisableSharedMemory("Vulkan couldn't export the buffers");
            return RecordHost(cmd, ctx, extent);
        }
    }
    if (!m_SharedDenoiser && !ImportSharedBuffers())
    {
        DisableSharedMemory("OpenImageDenoise couldn't import Vulkan's memory");
        return RecordHost(cmd, ctx, extent);
    }
    if (!m_SharedDenoiser->Filters[0] && !CreateSharedFilters(extent))
    {
        DisableSharedMemory("OpenImageDenoise couldn't create its filters on Vulkan's memory");
        return RecordHost(cmd, ctx, extent);
    }

    const int64_t frame   = m_Frame;
    const int     written = static_cast<int>(frame % SharedSetCount);         // this frame's images go in; this frame's job writes its output
    const int     read    = static_cast<int>((frame + 1) % SharedSetCount);   // frame - 2's images
    int           ready   = -1;                                               // the set whose output is shown

    // 1. Async: the job started last frame, waited for.
    if (m_Pending)
    {
        m_Device.sync();
        m_Pending = false;
        if (CheckError("denoising")) ready = m_PendingOutput;
        m_PendingOutput = -1;
    }

    // 2. A job on frame - 2's images, when they are there (the pass may have been bypassed, or just started).
    if (m_SharedBuffers->Sets[read].Filled == frame - 2)
    {
        oidn::FilterRef& filter = m_SharedDenoiser->Filters[written];
        if (m_Settings.Async)
        {
            filter.executeAsync();
            m_Pending       = true;
            m_PendingOutput = written;
        }
        else
        {
            filter.execute();
            if (CheckError("denoising")) ready = written;
        }
    }

    const uint32_t family = *ctx.Device.GetQueueFamilyIndices().m_GraphicsComputeFamily;
    Gram::VulkanImage& output = m_TargetOutput->GetImage();
    const vk::BufferImageCopy region {
        .imageSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .imageExtent      = { extent.width, extent.height, 1 },
    };

    // 3. The output: the denoised image, or the input as it is until there is one. OIDN wrote it from outside Vulkan:
    // acquired from the external queue family first.
    if (ready >= 0)
    {
        const vk::Buffer source = m_SharedBuffers->Sets[ready].Output.Get();
        const vk::BufferMemoryBarrier2 acquire {
            .srcStageMask        = vk::PipelineStageFlagBits2::eNone,     .srcAccessMask = vk::AccessFlagBits2::eNone,
            .dstStageMask        = vk::PipelineStageFlagBits2::eTransfer, .dstAccessMask = vk::AccessFlagBits2::eTransferRead,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
            .dstQueueFamilyIndex = family,
            .buffer              = source,
            .offset              = 0,
            .size                = VK_WHOLE_SIZE,
        };
        cmd.pipelineBarrier2(vk::DependencyInfo { .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &acquire });

        output.Transition(cmd, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        cmd.copyBufferToImage(source, output.GetHandle(), vk::ImageLayout::eTransferDstOptimal, 1, &region);
    }
    else
    {
        m_TargetInputs[0]->GetImage().Blit(cmd, output.GetState());
    }

    // 4. This frame's color, albedo and normal into set `written`, then released to the external queue family (OIDN).
    SharedBuffers::Set& set = m_SharedBuffers->Sets[written];
    const std::array<const Gram::VulkanBuffer*, 3> buffers { &set.Color, &set.Albedo, &set.Normal };
    std::array<vk::BufferMemoryBarrier2, 3> release {};
    for (size_t i = 0; i < buffers.size(); i++)
    {
        Gram::VulkanImage& input = m_TargetInputs[i]->GetImage();
        input.Transition(cmd, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
        cmd.copyImageToBuffer(input.GetHandle(), vk::ImageLayout::eTransferSrcOptimal, buffers[i]->Get(), 1, &region);

        release[i] = vk::BufferMemoryBarrier2 {
            .srcStageMask        = vk::PipelineStageFlagBits2::eTransfer, .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
            .dstStageMask        = vk::PipelineStageFlagBits2::eNone,     .dstAccessMask = vk::AccessFlagBits2::eNone,
            .srcQueueFamilyIndex = family,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL,
            .buffer              = buffers[i]->Get(),
            .offset              = 0,
            .size                = VK_WHOLE_SIZE,
        };
    }
    cmd.pipelineBarrier2(vk::DependencyInfo { .bufferMemoryBarrierCount = static_cast<uint32_t>(release.size()), .pBufferMemoryBarriers = release.data() });
    set.Filled = frame;

    output.Transition(cmd, vk::ImageLayout::eShaderReadOnlyOptimal, vk::PipelineStageFlagBits2::eFragmentShader, vk::AccessFlagBits2::eShaderSampledRead);
    return true;
}
#endif // #ifdef GRAM_OIDN_SHARED_MEMORY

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
    settings.push_back({ "denoiser", std::format("OIDN on {}, {}, {}, {}, {}", m_DeviceLabel,
        quality != qualities.end() ? qualityNames[quality - qualities.begin()] : "default", m_Settings.Async ? "async" : "sync",
        m_Settings.CleanAux ? "clean aux" : "noisy aux", m_UsingShared ? "shared memory" : "host memory") });
}

#ifdef GRAM_IMGUI_ENABLED
void DenoisePass::DrawDenoiserUI()
{
    // The device: automatic (Vulkan's GPU when OIDN has it), or one of the physical devices it found. Applied at the next frame.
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
    ImGui::TextDisabled("running on %s, images through %s", m_DeviceLabel.c_str(), m_UsingShared ? "shared GPU memory" : "host memory");

    constexpr std::array qualities { oidn::Quality::Fast, oidn::Quality::Balanced, oidn::Quality::High };
    constexpr std::array qualityNames { "Fast", "Balanced", "High" };
    int quality = static_cast<int>(std::distance(qualities.begin(), std::find(qualities.begin(), qualities.end(), m_Settings.Quality)));
    if (ImGui::Combo("Quality", &quality, qualityNames.data(), static_cast<int>(qualityNames.size()))) m_Settings.Quality = qualities[quality];

    ImGui::Checkbox("Clean aux", &m_Settings.CleanAux);
    ImGui::SetItemTooltip("On: the albedo and normal are taken as noise-free (accumulated over many samples).\nOff: the filter denoises them too (one sample per pixel).");

    ImGui::Checkbox("Async", &m_Settings.Async);
    ImGui::SetItemTooltip("On: the denoiser runs while the next frame is prepared, one frame later.\nOff: the frame waits for it.");

#ifdef GRAM_OIDN_SHARED_MEMORY
    // Unavailable: shown off and greyed (the host path is what runs), the setting kept for when a device allows it.
    bool unavailable = false;
    ImGui::BeginDisabled(!m_SharedAvailable);
    ImGui::Checkbox("Shared memory", m_SharedAvailable ? &m_Settings.SharedMemory : &unavailable);
    ImGui::EndDisabled();
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip | ImGuiHoveredFlags_AllowWhenDisabled))
    {
        ImGui::SetTooltip("%s", m_SharedAvailable
            ? "On: Vulkan's memory is imported by OpenImageDenoise, the images stay on the GPU.\nOff: they go through host memory, as on the other platforms (to compare)."
            : "Not available: OpenImageDenoise isn't on Vulkan's GPU, or one side can't share memory (see the log).");
    }
#endif // #ifdef GRAM_OIDN_SHARED_MEMORY

    ImGui::Text("CPU %.2f ms", m_CpuMs);
    ImGui::SetItemTooltip("This pass's time on the CPU per frame: waiting for the denoiser and copying the images.\nThe profiler shows only the GPU's.");
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #ifdef GRAM_OIDN_ENABLED
