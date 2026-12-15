#pragma once

#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanPipeline.hpp"
#include "Gram/Renderer/VulkanShader.hpp"
#include "Gram/Renderer/VulkanShaderPass.hpp"

#include "Passes.generated.hpp"
#include "RayTracingScene.hpp"

#include <filesystem>

#ifdef GRAM_VULKAN_RENDERER

// The scene drawn by the ray tracing pipeline (Task 5.5 step 6): Content/shaders/RayTracing.hlsl, a library of
// RayGen, Miss and ClosestHit shaders (RayTracing.pass.ron's entries), traceRaysKHR over the scene's extent. Added
// only where the device has VK_KHR_ray_tracing_pipeline (the RTX 5060 Ti; not MoltenVK).
//
// Its set layouts, images and uniform are VulkanShaderPass's, like the compute pass's; the scene's resources are bound
// through RayTracingScene::Bind and its uniform copied with CopyParams. What's left for step 6, and the learning part:
// the pipeline (vk::RayTracingPipelineCreateInfoKHR from m_Shader's stages and GetSetLayouts()), the shader binding
// table, and the traceRaysKHR call in OnRecord. Until then there's no pipeline: the base logs that once and the
// renderer skips the pass.
class RayTracingPass : public Gram::VulkanShaderPass<RayTracingParams>
{
public:
    RayTracingPass(Gram::VulkanDevice& device, Gram::VulkanShader shader, RayTracingScene& scene);   // VulkanShader::RayTracing

    // The scene's Path combo: "pipeline".
    void AddPaths(RayTracingScene& scene);

protected:
    bool OnPrepare(Gram::VulkanPass::Context ctx) override;
    void Fill(RayTracingParams& params, Gram::VulkanPass::Context ctx) override;
    bool OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

private:
    RayTracingScene&       m_Scene;
    RayTracingScene::Bound m_Bound;
    Gram::VulkanBuffer     m_ShaderBindingTable;
    Gram::VulkanShader     m_Shader;   // RayTracing.raytracing.spv: one module, a stage per entry, in Entries' order

    // One region per RayGen entry, in Entries' order (RayTracing.pass.ron): the frame's stages (Task 5.11).
    enum Stage : uint32_t { PrimaryRays, RestirInitial, RestirSpatial, Shade, GiTemporal, GiSpatial, StageCount };
    std::vector<vk::StridedDeviceAddressRegionKHR> m_RayGenRegions;
    vk::StridedDeviceAddressRegionKHR m_MissRegion     = {};
    vk::StridedDeviceAddressRegionKHR m_HitRegion      = {};
    vk::StridedDeviceAddressRegionKHR m_CallableRegion = {};
};

#endif // #ifdef GRAM_VULKAN_RENDERER
