#pragma once

#include "Gram/Scripting/Math/BVHTree.hpp"
#include "SkySun.hpp"
#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/VulkanAccelerationStructure.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShaderPass.hpp"

#include "Components.generated.hpp"
#include "Passes.generated.hpp"

#ifdef GRAM_VULKAN_RENDERER

namespace Gram { class MeshStore; }

// The defaults are the camera of Content/scenes/random-objects/random-objects.blend, the scene loaded at startup,
// so the two renders can be compared as they are. From Blender (Z up) to here (Y up, the OBJ export's axes):
// position (x, y, z) -> (x, z, -y), pitch = rotation X - 90, yaw = -rotation Z, and FovY from the focal length
// on Blender's 36 mm wide sensor: 2 atan(18 / focal * 9/16) for 16:9 (50 mm -> ~23 degrees).
struct CameraControls
{
    // glm::vec3 Position       = { -12.0f, 6.5f, 12.5f };   // Blender: (-12, -12.5, 6.5)
    // float     Yaw            =  47.5f; // degrees, around Y axis; 0 = looks at -Z (Blender: rotation Z -47.5)
    // float     Pitch          = -17.5f; // degrees, up/down; limited at ±89 (Blender: rotation X 72.5)
    // float     FovY           =  23.0f; // degrees (Blender: 50 mm)
    // float     FStop          =  01.8f; // f/1.4 (wide open, most blur) ... f/22 (almost everything sharp)
    // float     FocusDistance  =  12.5f; // metres to the sharp plane: the middle of the objects
    // float     BokehScale     =  01.0f; // artistic: multiplies the physical lens radius (1 = a real camera)
    bool      PostProcessDoF = true; // false: the lens blurs in the ray tracer; true: a pinhole here, DepthOfField.hlsl blurs from the depth output
    // Cycles' Light Paths defaults: 12 in all, of which at most 4 diffuse, 4 glossy and 12 through glass.
    uint32_t  MaxBounces          = 12;
    uint32_t  DiffuseBounces      = 4;
    uint32_t  GlossyBounces       = 4;
    uint32_t  TransmissionBounces = 12;
    bool      Caustics            = false;   // the sun off a reflection or through glass onto a diffuse surface: fireflies
};

// What lights the scene from outside: an HDR environment map (its sun taken out as a light), or, when there's
// none, one color in every direction (Blender's World without a texture: the Cornell box's dim grey).
struct SkySetup
{
    std::filesystem::path Hdr;
    glm::vec3             Color = glm::vec3(0.0f);
};

// The GPU-side structs (RayTracerParams: the camera uniform; SphereData, MaterialData: the storage
// buffers' elements) and every binding number are generated from Content/shaders/RayTracer.pass.ron into
// Passes.generated.hpp, the same layout as RayTracer.generated.hlsli.

// The game's scene: one complete scene raytraced from Content/shaders/RayTracer.hlsl, drawn into the
// renderer's scene target (shown by the editor's viewport panel), at whatever size the target currently has.
// Registered by RuntimeApplication through VulkanRenderer::AddPass; the engine only runs it.
// Its descriptors, pipeline, uniform and images are VulkanShaderPass's (from RayTracer.pass.ron); what's left
// here is the scene: packing the World, the BVH, the storage buffers and the dispatch.
using Gram::BVHTree;

class RayTracePass : public Gram::VulkanShaderPass<RayTracerParams>
{
public:
    RayTracePass(const SkySetup& sky, Gram::VulkanDevice& device, const Gram::VulkanShader& shader, Gram::World& world, Gram::MeshStore& store, const std::shared_ptr<Gram::VulkanRenderTarget>& target);

#ifdef GRAM_IMGUI_ENABLED
    void DrawRayTracerUI();
    void RegisterPanels(std::unique_ptr<Gram::Editor>& editor)
    {
        editor->AddPanel("Debug/Ray Tracer", [this] { DrawRayTracerUI(); });
    }
#endif // #ifdef GRAM_IMGUI_ENABLED

public:
    bool PackScene();

    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputColor()  { return m_OutputColor; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputDepth()  { return m_OutputDepth; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputAlbedo() { return m_OutputAlbedo; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputNormal() { return m_OutputNormal; }
    // The lens's settings, for the depth of field post-process (the same camera, simulated afterwards).
    const Gram::Camera&    GetCamera()          const { return m_Camera; }
    const CameraControls&  GetCameraControls()  const { return m_CameraControls; }
    const Gram::Transform& GetCameraTransform() const { return m_CameraTransform; }
    void SetCameraControls(const CameraControls& camera) { m_CameraControls = camera; m_SceneChanged = true; }      // a scene's own camera controls
    void SetRayQuery(bool use) { m_UseRayQuery = use; }   // the meshes through the TLAS when there is one (the panel's Ray queries)
    // The upscaling settings, for the Resample and Sharpen passes after it.
    bool  UsesFsr()       const { return m_Quality.Fsr && m_Quality.RenderScale < 1.0f; }

    // The ToneMapping pass's settings (after DepthOfField, before Resample): what ToneMapping.hlsl's `curve` means.
    enum class ToneCurve : uint32_t { None, Reinhard, Aces, AgX };
    struct ToneMappingControls
    {
        float     Exposure   = 0.0f;              // EV: the image times 2^Exposure before the curve (+1 = twice the light)
        float     Contrast   = 1.0f;              // a power around middle grey (0.18), before the curve: over 1 darker shadows and brighter highlights
        float     Saturation = 1.0f;              // after the curve, around the luminance: 0 = greyscale; much past 1.5 bright colors clip and shift hue
        ToneCurve Curve      = ToneCurve::AgX;    // Blender's default view transform
    };
    const ToneMappingControls& GetToneMapping() const { return m_ToneMapping; }
    float GetSharpening() const { return m_Quality.Sharpening; }
    uint32_t GetSamplesPerFrame() const { return m_Quality.Samples; }   // what one frame adds to the accumulation

    // Asked once per frame, from Fill: this frame's place in the accumulation (0 = its first, or nothing accumulates),
    // given whether the ray tracer itself restarts it (the scene changed, the outputs were recreated). The ray tracer
    // records before Accumulate, so the count is decided here and Accumulate uses the same one; the shader averages
    // the albedo and normal outputs over it. Not set: always 0, each frame's own.
    using AccumulationFunction = std::function<uint32_t(bool restart)>;
    void SetAccumulation(AccumulationFunction accumulation) { m_Accumulation = std::move(accumulation); }

    // What ran, for a benchmark recording's settings (VulkanRenderer::SetBenchmarkSettings).
    void AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const;

private:
    void BuildBlases(Gram::VulkanDevice& device);
    void BuildTlas(Gram::VulkanDevice& device);
    
protected:
    bool OnPrepare(Gram::VulkanPass::Context ctx) override;
    void Fill(RayTracerParams& params, Gram::VulkanPass::Context ctx) override;
    bool OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

private:
    Gram::World&                              m_World;
    Gram::MeshStore&                          m_MeshStore;
    std::shared_ptr<Gram::VulkanRenderTarget> m_Target;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputColor;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputDepth;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputAlbedo;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputNormal;
    SkySun                                    m_SkySun;   // before m_Skybox: loading the sky fills it
    Gram::VulkanImage                         m_Skybox;

    bool                    m_SceneChanged     = false;
    uint32_t                m_FrameCounter     = 0;
    std::optional<uint64_t> m_OutputGeneration = std::nullopt;   // m_OutputColor's, at the last Fill: a new one restarts the accumulation
    AccumulationFunction    m_Accumulation;
    Gram::Transform         m_CameraTransform   = {};
    Gram::Camera            m_Camera            = {};
    CameraControls          m_CameraControls;

    // Every tree in one forest, uploaded as the Nodes buffer: [the BLASes, built once][the spheres' tree][the TLAS],
    // the ones that change most often last (Truncate drops a tree and everything after it).
    BVHTree           m_Forest { 32 };                        // RayTracer.hlsl's g_StackSize: keep them equal
    uint32_t          m_StaticNodeCount = 0;                  // Nodes[0, this): the BLASes, never truncated
    uint32_t          m_SphereRoot      = BVHTree::NoRoot;
    bool              m_TlasDirty       = false;
    uint32_t          m_TlasStart       = 0;                  // Nodes[this, ...): the TLAS, the last tree
    uint32_t          m_TlasRoot        = BVHTree::NoRoot;    // the tree over m_Instances
    uint64_t          m_NodesVersion    = 0;                  // bumped whenever the forest changes: Upload copies it only then
    bool              m_UseRayQuery  = false;                    // the panel's Ray queries: the meshes through the TLAS, when there is one
    bool              m_UseBvh       = true;
    bool              m_RebuildTree  = false;                    // set by the Build combo: rebuild even if the scene didn't change
    BVHTree::Strategy m_TreeStrategy = BVHTree::Strategy::Sah;

    // The cost knobs of the Quality panel: the ray tracer renders at RenderScale times the screen's size on each
    // axis (under 1: magnified by the last pass; over 1: averaged, SSAA), and
    // Samples rays per pixel per frame (the accumulation averages them over frames anyway).
    struct QualityControls
    {
        float    RenderScale = 1.0f;   // 100%: the accumulation's jitter already supersamples a still image
        uint32_t Samples     = 1;
        bool     Fsr         = true;   // under 100%: FSR 1 (EASU + RCAS) rather than a bilinear magnification
        float    Sharpening  = 0.2f;   // RCAS, in stops below its strongest (0 = the most); AMD's default
    } m_Quality;

    ToneMappingControls m_ToneMapping;
    bool                m_UseSkySun   = true;   // the sun taken out of the sky, as a light; off: the sky without its sun
    float               m_SkyStrength = 1.0f;   // the skybox times this: 1 = the HDR as it is, 0 = only our lights

    bool           m_DebugWholePath = false;     // the heat map counts every bounce, not only the camera's ray
    uint32_t       m_DebugView         = 0;      // the heat map: 0 off, 1 box tests, 2 sphere tests, 3 both
    bool           m_MarkNonFinite     = false;  // NaN or infinite samples in magenta, kept until the accumulation restarts
    uint32_t       m_BoxThreshold      = 64;     // the heat map: box tests for full red
    uint32_t       m_SphereThreshold   = 16;     // ... sphere tests for full blue
    uint32_t       m_LargeSpheresCount = 0;      // Spheres[0, m_LargeCount): outside the tree (the ground)
    std::vector<SphereData>   m_PackedSpheres;   // last frame's spheres in the World's order, before the tree reordered them
    std::vector<InstanceData> m_PackedInstances; // last frame's instances in the World's order, before the tree reordered them

    std::vector<MaterialData> m_Materials;
    std::vector<SphereData>   m_Spheres;
    std::vector<LightData>    m_Lights;             // the DirectionalLight and PointLight entities, as uploaded

    // The MeshStore's geometries, uploaded once by PackGeometries (Vertices and Primitives are device-local), and
    // this frame's instances of them: one per Mesh entity.
    std::vector<GeometryData> m_Geometries;
    std::vector<InstanceData> m_Instances;
    void PackGeometries(Gram::VulkanDevice& device);

    static constexpr uint32_t m_SphereCount   = 512;
    static constexpr uint32_t m_MaterialCount = 512;
    static constexpr uint32_t m_LightCount    = 4096;   // suns and points, then every emissive triangle
    static constexpr uint32_t m_InstanceCount = 4096;
    uint32_t                  m_AreaLightFirst = 0;     // m_Lights[first, + count): the emissive triangles
    uint32_t                  m_AreaLightCount = 0;
    float                     m_AreaLightPower = 0.0f;  // their power in all, the denominator of picking one (Cdf)

    // Anything a Hardware RayTracer might need, stays here.
    std::vector<Gram::VulkanAccelerationStructure> m_Blases;
    Gram::VulkanAccelerationStructure m_Tlas;
    Gram::VulkanBuffer m_TlasInstances;
};

#endif // #ifdef GRAM_VULKAN_RENDERER
