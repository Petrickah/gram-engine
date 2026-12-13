#include "RayTracePass.hpp"

#include "Gram/Logging/GramLogger.hpp"

#include <imgui.h>

#if defined(GRAM_VULKAN_RENDERER) && defined(GRAM_COMPUTE_RAY_TRACER)

RayTracePass::RayTracePass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader, RayTracingScene& scene)
    : VulkanShaderPass(device, shader)
    , m_Scene(scene)
{
}

void RayTracePass::AddPaths(RayTracingScene& scene)
{
    scene.AddPath("compute", "Compute (software BVH)",
                  [this](bool selected) { if (selected) m_WantRayQuery = false; SetEnabled(selected); },
                  [this] { return Describe(); }, /*softwareMeshes*/ true);   // the meshes through the forest

    if (!HasRayQueryPipeline()) return;   // no ray queries on this device: the forest only
    scene.AddPath("ray-query", "Compute (ray queries)",
                  [this](bool selected) { if (selected) m_WantRayQuery = true; SetEnabled(selected); },
                  [this] { return Describe(); });
}

// What actually runs: a scene without meshes has no TLAS, so the ray query path walks the forest there too.
std::string RayTracePass::Describe() const
{
    std::string path = IsUsingRayQuery() ? "compute, ray query" : "compute";
    if (!m_UseBvh)        path += ", no BVH";
    if (m_DebugView != 0) path += ", heat map";
    return path;
}

// Before the base binds the images: the scene's resources (the TLAS again whenever it was rebuilt), and which variant
// draws. The ray query one only with a TLAS bound: a scene without meshes (book, furnace) stays on the plain one,
// whose shader doesn't declare `Scene`.
bool RayTracePass::OnPrepare(Gram::VulkanPass::Context ctx)
{
    m_Scene.Bind(*this, ctx.Device, m_Bound);

    const bool rayQuery = m_WantRayQuery && m_Scene.GetTlas().IsValid() && HasRayQueryPipeline();
    if (rayQuery != IsUsingRayQuery()) m_Scene.RestartAccumulation();   // two variants, one image: from the next frame
    UseRayQuery(rayQuery);
    return true;
}

// The scene's uniform, then the kernel's own fields over it.
void RayTracePass::Fill(RayTracerParams& params, Gram::VulkanPass::Context)
{
    m_Scene.CopyParams(params);
    params.UseBvh          = m_UseBvh ? 1u : 0u;
    params.DebugView       = m_DebugView;
    params.DebugWholePath  = m_DebugWholePath ? 1u : 0u;
    params.BoxThreshold    = m_BoxThreshold;
    params.SphereThreshold = m_SphereThreshold;
}

// The pipeline and both sets are bound (the scene uploaded this frame's buffers): one thread per pixel, 8x8 per group.
bool RayTracePass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context)
{
    const vk::Extent2D extent = m_Scene.GetExtent();
    cmd.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
    m_Scene.CopyReservoirs(cmd);   // ReSTIR DI (Task 5.11): this frame's reservoirs, the next one's history

    // No transition back: whoever reads the outputs next (Accumulate, DepthOfField) brings them into its own layout.
    return true;
}

#ifdef GRAM_IMGUI_ENABLED
void RayTracePass::DrawComputeUI()
{
    bool changed = false;

    ImGui::TextDisabled("%s%s", Describe().c_str(), IsEnabled() ? "" : " (not the scene's path)");

    // Off: every ray tests every sphere (the old loop); on: through the tree. The same image either way.
    changed |= ImGui::Checkbox("Use BVH", &m_UseBvh);

    // The heat map: what the ray through each pixel tested on its way through the tree, instead of the image.
    // The accumulation would blend new colors in slowly, so every change here restarts it.
    int view = static_cast<int>(m_DebugView);
    if (ImGui::Combo("Show cost", &view, "Off\0Box tests\0Sphere tests\0Both (boxes red, spheres blue)\0"))
    {
        m_DebugView = static_cast<uint32_t>(view);
        changed     = true;
    }

    // Off: the camera's ray only, shaded by what it hit. On: every bounce of the path, averaged over frames.
    if (m_DebugView != 0) changed |= ImGui::Checkbox("Whole path (every bounce)", &m_DebugWholePath);

    // The threshold is the color scale: that many tests = full color (red, or red/blue for Both); past it, white.
    // Logarithmic: a whole path without the BVH reaches thousands (486 spheres per bounce).
    const uint32_t minTests = 1, maxBoxTests = 2000, maxSphereTests = 5000;
    if (m_DebugView == 1 || m_DebugView == 3)
    {
        changed |= ImGui::SliderScalar("Box threshold", ImGuiDataType_U32, &m_BoxThreshold, &minTests, &maxBoxTests, nullptr, ImGuiSliderFlags_Logarithmic);
    }
    if (m_DebugView == 2 || m_DebugView == 3)
    {
        changed |= ImGui::SliderScalar("Sphere threshold", ImGuiDataType_U32, &m_SphereThreshold, &minTests, &maxSphereTests, nullptr, ImGuiSliderFlags_Logarithmic);
    }

    if (changed) m_Scene.RestartAccumulation();
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #if defined(GRAM_VULKAN_RENDERER) && defined(GRAM_COMPUTE_RAY_TRACER)
