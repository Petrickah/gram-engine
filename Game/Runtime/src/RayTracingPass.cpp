#include "RayTracingPass.hpp"

#include "Gram/Logging/GramLogger.hpp"

#include <string>

#ifdef GRAM_VULKAN_RENDERER

// The base makes no pipeline from a RayTracing shader (only its layouts): the shader is kept for step 6's.
RayTracingPass::RayTracingPass(Gram::VulkanDevice& device, Gram::VulkanShader shader, RayTracingScene& scene)
    : VulkanShaderPass(device, shader)
    , m_Scene(scene)
    , m_Shader(std::move(shader))
{
    GramCheckVoid(m_Shader.IsValid(), "RayTracingPass: {} couldn't be loaded", RayTracingParams::Shader);

    auto setLayout = GetSetLayouts();
    std::vector<vk::RayTracingShaderGroupCreateInfoKHR> groups;

    auto alignUp = [](uint32_t x, uint32_t a) -> uint32_t
    {
        return (x + a - 1) & ~(a - 1);
    };

    uint32_t handleSize   = device.GetRayTracingProperties().ShaderGroupHandleSize;      // Size
    uint32_t handleAlign  = device.GetRayTracingProperties().ShaderGroupHandleAlignment; // Handle
    uint32_t baseAlign    = device.GetRayTracingProperties().ShaderGroupBaseAlignment;   // Base
    uint32_t handleStride = alignUp(handleSize, handleAlign);                            // Stride
    uint32_t raygenStride = alignUp(handleStride, baseAlign);   // each raygen record its own region: its start on the base alignment

    std::array<uint32_t, static_cast<size_t>(Gram::PassShaderRegion::RegionCount)> counts{}, sizes{}, offsets{};
    std::vector<std::pair<Gram::PassShaderRegion, uint32_t>> placement;   // per group: region + position in it

    for (uint32_t index = 0; index < RayTracingParams::Entries.size(); index++)
    {
        const Gram::PassEntry& entry = RayTracingParams::Entries[index];

        switch (entry.Stage)
        {
        case Gram::PassShaderStage::RayGen:
            placement.push_back({ Gram::PassShaderRegion::RayGenRegion, counts[static_cast<uint32_t>(Gram::PassShaderRegion::RayGenRegion)]++ });
            groups.push_back(vk::RayTracingShaderGroupCreateInfoKHR
            {
                .type = vk::RayTracingShaderGroupTypeKHR::eGeneral,
                .generalShader = index
            });
            break;
        case Gram::PassShaderStage::Miss:
            placement.push_back({ Gram::PassShaderRegion::MissRegion, counts[static_cast<uint32_t>(Gram::PassShaderRegion::MissRegion)]++ });
            groups.push_back(vk::RayTracingShaderGroupCreateInfoKHR
            {
                .type = vk::RayTracingShaderGroupTypeKHR::eGeneral,
                .generalShader = index
            });
            break;
        case Gram::PassShaderStage::ClosestHit:
            placement.push_back({ Gram::PassShaderRegion::HitRegion, counts[static_cast<uint32_t>(Gram::PassShaderRegion::HitRegion)]++ });
            groups.push_back(vk::RayTracingShaderGroupCreateInfoKHR
            {
                .type = vk::RayTracingShaderGroupTypeKHR::eTrianglesHitGroup,
                .closestHitShader = index
            });
            break;
        case Gram::PassShaderStage::AnyHit:
            groups.back().anyHitShader = index;
            break;
        }
    }
    
    m_Pipeline = Gram::VulkanPipeline::RayTracing(device, m_Shader, setLayout, groups);
    GramCheckVoid(m_Pipeline.IsValid(), "RayTracing: invalid pipeline.");

    // Step 6: the pipeline from m_Shader's stages and GetSetLayouts(), into m_Pipeline, then the shader binding table.
    vk::Device logical    = static_cast<vk::Device>(device.GetLogicalDevice());
    auto shaderGroups = logical.getRayTracingShaderGroupHandlesKHR<uint8_t>(m_Pipeline.Get(), 0, groups.size(), groups.size() * handleSize, device.GetDispatch());
    GramVulkanCheckVoid(shaderGroups.result, "RayTracing: error retrieving the shader groups.");

    for (uint32_t index = 0; index < counts.size(); index++)
    {
        const uint32_t stride = index == static_cast<uint32_t>(Gram::PassShaderRegion::RayGenRegion) ? raygenStride : handleStride;
        sizes  [index] = alignUp(counts[index] * stride, baseAlign);
        offsets[index] = index > 0 ? offsets[index - 1] + sizes[index - 1] : 0;
    }

    uint32_t total = offsets[3] + sizes[3];
    m_ShaderBindingTable = Gram::VulkanBuffer::Create(device, total, vk::MemoryPropertyFlagBits::eHostVisible | vk::MemoryPropertyFlagBits::eHostCoherent, Gram::vkShaderBindingTableUsage);
    GramCheckVoid(m_ShaderBindingTable.IsValid(), "RayTracing: invalid shader binding table.");

    auto map = m_ShaderBindingTable.Map<uint8_t, Gram::VulkanBuffer::Access::Write>();
    for (uint32_t g = 0; g < placement.size(); g++)
    {
        auto [region, position] = placement[g];
        const uint8_t* source      = shaderGroups.value.data() + g * handleSize;
        const uint32_t stride      = region == Gram::PassShaderRegion::RayGenRegion ? raygenStride : handleStride;
        uint32_t       destination = offsets[static_cast<uint32_t>(region)] + position * stride;
        map.Write(source, destination, handleSize);
    }

    vk::DeviceAddress address = m_ShaderBindingTable.GetDeviceAddress();
    for (uint32_t raygen = 0; raygen < counts[0]; raygen++)
        m_RayGenRegions.push_back({ .deviceAddress = address + offsets[0] + raygen * raygenStride, .stride = raygenStride, .size = raygenStride });
    GramCheckVoid(m_RayGenRegions.size() == StageCount, "RayTracing: {} RayGen entries, the frame has {} stages", m_RayGenRegions.size(), static_cast<uint32_t>(StageCount));
    m_MissRegion     = vk::StridedDeviceAddressRegionKHR { .deviceAddress = address + offsets[1], .stride = handleStride, .size = sizes[1] };
    m_HitRegion      = vk::StridedDeviceAddressRegionKHR { .deviceAddress = address + offsets[2], .stride = handleStride, .size = sizes[2] };
    m_CallableRegion = vk::StridedDeviceAddressRegionKHR {};
}

void RayTracingPass::AddPaths(RayTracingScene& scene)
{
    scene.AddPath("pipeline", "Ray tracing pipeline",
                  [this](bool selected) { SetEnabled(selected); },
                  [] { return std::string("ray tracing pipeline"); });
}

bool RayTracingPass::OnPrepare(Gram::VulkanPass::Context ctx)
{
    m_Scene.Bind(*this, ctx.Device, m_Bound);
    return true;
}

void RayTracingPass::Fill(RayTracingParams& params, Gram::VulkanPass::Context)
{
    m_Scene.CopyParams(params);
}

// The frame's stages (Task 5.11), one traceRaysKHR each, in order: the primary hits into the visibility buffer,
// the reservoirs (RIS and temporal), their spatial reuse, then the shading. A stage reads what the one before
// it wrote, so a barrier between them: every image is a storage image in eGeneral, a memory barrier suffices.
bool RayTracingPass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    using Sampling = RayTracingScene::LightSampling;

    const vk::Extent2D extent   = m_Scene.GetExtent();
    const Sampling     sampling = m_Scene.GetLightSampling();

    auto trace = [&](Stage stage)
    {
        cmd.traceRaysKHR(&m_RayGenRegions[stage], &m_MissRegion, &m_HitRegion, &m_CallableRegion, extent.width, extent.height, 1, ctx.Device.GetDispatch());
    };
    auto barrier = [&]
    {
        vk::MemoryBarrier2 memory
        {
            .srcStageMask  = vk::PipelineStageFlagBits2::eRayTracingShaderKHR,
            .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
            .dstStageMask  = vk::PipelineStageFlagBits2::eRayTracingShaderKHR,
            .dstAccessMask = vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite
        };
        cmd.pipelineBarrier2(vk::DependencyInfo { .memoryBarrierCount = 1, .pMemoryBarriers = &memory });
    };

    trace(PrimaryRays);
    barrier();
    if (sampling >= Sampling::Ris)
    {
        trace(RestirInitial);
        barrier();
    }
    if (sampling == Sampling::Spatiotemporal)
    {
        trace(RestirSpatial);
        barrier();
    }
    trace(Shade);
    // ReSTIR GI (Task 5.11): Shade's candidates combined with their history, then the neighbours and the image.
    if (m_Scene.GetGiSampling() != RayTracingScene::GiSampling::Off)
    {
        barrier();
        trace(GiTemporal);
        barrier();
        trace(GiSpatial);
    }

    m_Scene.CopyReservoirs(cmd);   // ReSTIR DI (Task 5.11): this frame's reservoirs, the next one's history
    return true;
}

#endif // #ifdef GRAM_VULKAN_RENDERER
