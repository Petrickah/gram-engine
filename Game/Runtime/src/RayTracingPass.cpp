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

    // Step 6: the pipeline from m_Shader's stages and GetSetLayouts(), into m_Pipeline, then the shader binding table.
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

// Step 6: cmd.traceRaysKHR(raygen, miss, hit, callable regions, width, height, 1, dispatch) over m_Scene.GetExtent().
bool RayTracingPass::OnRecord(vk::CommandBuffer, Gram::VulkanPass::Context)
{
    return true;
}

#endif // #ifdef GRAM_VULKAN_RENDERER
