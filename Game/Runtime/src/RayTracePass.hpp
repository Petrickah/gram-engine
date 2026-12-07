#pragma once

#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanShaderPass.hpp"

#include "Passes.generated.hpp"
#include "RayTracingScene.hpp"

#include <string>

#if defined(GRAM_VULKAN_RENDERER) && defined(GRAM_COMPUTE_RAY_TRACER)

// The compute ray tracer (Waves 2-5): Content/shaders/RayTracer.hlsl, one thread per pixel, the scene's rays walked
// through the software forest, or, in its GRAM_RAY_QUERY variant, the meshes through the hardware's TLAS with
// RayQuery (Task 5.5 step 3). Optional since step 7: built only with the CMake option GRAM_COMPUTE_RAY_TRACER, the
// way to draw the scene where there's no ray tracing pipeline (the Mac) and the reference the pipeline is compared to.
//
// The scene (RayTracingScene) holds everything it draws: this pass binds it (RayTracer.pass.ron shares
// RayTracing.pass.ron's resources), copies its uniform and adds only what's the kernel's own: the BVH switch, the
// heat map of the tests, and the choice between the forest's walk and ray queries. Two of the scene's paths,
// "compute" and "ray-query", one pass.
class RayTracePass : public Gram::VulkanShaderPass<RayTracerParams>
{
public:
    RayTracePass(Gram::VulkanDevice& device, const Gram::VulkanShader& shader, RayTracingScene& scene);

    // The scene's Path combo: "compute" (the forest), "ray-query" (the TLAS; only with the ray query pipeline).
    void AddPaths(RayTracingScene& scene);

#ifdef GRAM_IMGUI_ENABLED
    void DrawComputeUI();
    void RegisterPanels(std::unique_ptr<Gram::Editor>& editor)
    {
        editor->AddPanel("Debug/Compute Ray Tracer", [this] { DrawComputeUI(); });
    }
#endif // #ifdef GRAM_IMGUI_ENABLED

protected:
    bool OnPrepare(Gram::VulkanPass::Context ctx) override;
    void Fill(RayTracerParams& params, Gram::VulkanPass::Context ctx) override;
    bool OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

private:
    std::string Describe() const;

private:
    RayTracingScene&       m_Scene;
    RayTracingScene::Bound m_Bound;

    bool     m_WantRayQuery    = false;   // the path chosen: the meshes through the TLAS, when there is one
    bool     m_UseBvh          = true;    // off: every ray tests every sphere (the old loop); the same image
    uint32_t m_DebugView       = 0;       // the heat map: 0 off, 1 box tests, 2 sphere tests, 3 both
    bool     m_DebugWholePath  = false;   // the heat map counts every bounce, not only the camera's ray
    uint32_t m_BoxThreshold    = 64;      // the heat map: box tests for full red
    uint32_t m_SphereThreshold = 16;      // ... sphere tests for full blue
};

#endif // #if defined(GRAM_VULKAN_RENDERER) && defined(GRAM_COMPUTE_RAY_TRACER)
