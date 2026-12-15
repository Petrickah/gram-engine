#pragma once

#include "Gram/Editor/Editor.hpp"
#include "Gram/Renderer/BenchmarkRecorder.hpp"
#include "Gram/Scripting/Assets/Geometry.hpp"
#include "Gram/Renderer/VulkanAccelerationStructure.hpp"
#include "Gram/Renderer/VulkanBuffer.hpp"
#include "Gram/Renderer/VulkanDevice.hpp"
#include "Gram/Renderer/VulkanImage.hpp"
#include "Gram/Renderer/VulkanPass.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Scripting/Math/BVHTree.hpp"

#include "SkySun.hpp"
#include "Components.generated.hpp"
#include "Passes.generated.hpp"

#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#ifdef GRAM_VULKAN_RENDERER

namespace Gram { class MeshStore; class World; }

// The defaults are the camera of Content/scenes/random-objects/random-objects.blend, the scene loaded at startup,
// so the two renders can be compared as they are. From Blender (Z up) to here (Y up, the OBJ export's axes):
// position (x, y, z) -> (x, z, -y), pitch = rotation X - 90, yaw = -rotation Z, and FovY from the focal length
// on Blender's 36 mm wide sensor: 2 atan(18 / focal * 9/16) for 16:9 (50 mm -> ~23 degrees).
struct CameraControls
{
    bool      PostProcessDoF = true; // false: the lens blurs in the ray tracer; true: a pinhole there, DepthOfField.hlsl blurs from the depth output
    // Cycles' Light Paths defaults: 12 in all, of which at most 4 diffuse, 4 glossy and 12 through glass.
    uint32_t  MaxBounces          = 12;
    uint32_t  DiffuseBounces      = 4;
    uint32_t  GlossyBounces       = 4;
    uint32_t  TransmissionBounces = 12;
    bool      Caustics            = false;   // the sun off a reflection or through glass onto a diffuse surface: fireflies
    bool      RussianRoulette     = true;    // a path past RouletteStart bounces ends by chance, weighted (GRAM_ROULETTE=0|1)
    uint32_t  RouletteStart       = 3;
};

// What lights the scene from outside: an HDR environment map (its sun taken out as a light), or, when there's
// none, one color in every direction (Blender's World without a texture: the Cornell box's dim grey).
struct SkySetup
{
    std::filesystem::path Hdr;
    glm::vec3             Color = glm::vec3(0.0f);
};

using Gram::BVHTree;

// The scene every ray tracer draws (Task 5.5 step 7): the World packed for the GPU every frame (spheres, materials,
// lights, instances), the meshes uploaded once (vertices, primitives, geometries), the software forest (the spheres'
// tree, which every path walks, and the meshes' trees, which only the compute kernel does), the hardware BLASes and
// TLAS, the sky, the camera and the accumulation, the outputs, and the render settings with their panel. Generated
// from RayTracing.pass.ron (its uniform, buffers and images); a pass that draws the scene (RayTracingPass, the ray
// tracing pipeline; RayTracePass, the optional compute kernel) binds all of it through Bind and copies the uniform
// with CopyParams, so what it keeps is only how its rays find what they hit.
//
// A pass itself, added first: its Record does this frame's work once, whichever ray tracer then draws (no GPU work of
// its own beyond the TLAS's build; its buffers are host-visible). Which ray tracer draws is the panel's Path combo,
// filled by AddPath: the chosen one enabled, the others not.
class RayTracingScene : public Gram::VulkanPass
{
public:
    RayTracingScene(const SkySetup& sky, Gram::VulkanDevice& device, Gram::World& world, Gram::MeshStore& store, const std::shared_ptr<Gram::VulkanRenderTarget>& target);

    const char* GetName() const override { return "Scene"; }
    bool Record(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx) override;

    // Points every scene binding of `pass` at the scene's resources: the buffers and images now, the TLAS whenever it
    // was rebuilt (call it from the pass's OnPrepare every frame: it only writes what changed since the last call for
    // that pass, the scene having waited for the queue before rebuilding). `bound` is the pass's own record of it.
    struct Bound { uint64_t Resources = 0; uint64_t TlasGeneration = 0; uint64_t Scene = 0; };   // 0: nothing bound yet
    template <typename Pass>
    void Bind(Pass& pass, Gram::VulkanDevice& device, Bound& bound) const;

    // This frame's uniform, worked out once by Record, into a pass's own uniform type: generated from the same fields
    // (`shares: "RayTracing"`), so the same bytes.
    template <typename Params>
    void CopyParams(Params& params) const
    {
        static_assert(sizeof(Params) == sizeof(RayTracingParams) && std::is_trivially_copyable_v<Params>, "a pass sharing RayTracing.pass.ron's uniform");
        std::memcpy(&params, &m_Params, sizeof(Params));
    }

    // The ray tracers: one entry of the panel's Path combo each. `select(true)` makes it the one that draws (enable its
    // pass), `select(false)` stops it; `describe` is the benchmark setting `ray_tracing_path` while it's chosen. The
    // caller picks the first with SelectPath, once every path is added (none draws until then).
    // `softwareMeshes`: the path walks the meshes through the forest (the compute kernel without ray queries), so
    // their software trees are built when it's first chosen; the hardware paths only need the BLASes and the TLAS.
    void AddPath(std::string key, std::string label, std::function<void(bool selected)> select, std::function<std::string()> describe, bool softwareMeshes = false);
    bool SelectPath(std::string_view key);   // by key ("compute", "ray-query", "pipeline"); false: no such path
    // The chosen path's key, empty before SelectPath. Only "pipeline" writes the motion output (Task 5.6).
    std::string_view GetPathKey() const { return m_PathIndex < m_Paths.size() ? std::string_view(m_Paths[m_PathIndex].Key) : std::string_view(); }
    void RestartAccumulation() { m_SceneChanged = true; }

#ifdef GRAM_IMGUI_ENABLED
    void DrawRayTracerUI();
    // DLSS RR's inputs (guides, jitter, what's shown): drawn by main.cpp's Debug/Denoiser panel, under RR's header.
    void DrawDlssInputsUI();
    void RegisterPanels(std::unique_ptr<Gram::Editor>& editor)
    {
        editor->AddPanel("Debug/Ray Tracer", [this] { DrawRayTracerUI(); });
    }
#endif // #ifdef GRAM_IMGUI_ENABLED

    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputColor()  { return m_OutputColor; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputDepth()  { return m_OutputDepth; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputAlbedo() { return m_OutputAlbedo; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputNormal() { return m_OutputNormal; }
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputMotion() { return m_OutputMotion; }   // Task 5.6: the motion vectors
    std::shared_ptr<Gram::VulkanRenderTarget>& GetOutputSpecularAlbedo() { return m_OutputSpecular; }   // Task 5.8: RR's guide

    // ReSTIR DI (Task 5.11): how the first hit picks its light, and the reservoirs kept from frame to frame.
    enum class LightSampling : uint32_t { Nee, Ris, Temporal, Spatiotemporal };   // the uniform's light_sampling
    void SetLightSampling(LightSampling mode) { if (m_LightSampling != mode) { m_LightSampling = mode; m_SceneChanged = true; } }
    void SetRestirCandidates(uint32_t count) { count = std::max(count, 1u); if (m_RestirCandidates != count) { m_RestirCandidates = count; m_SceneChanged = true; } }
    void SetRestirVisibility(bool on) { if (m_RestirVisibility != on) { m_RestirVisibility = on; m_SceneChanged = true; } }
    // ReSTIR GI (Task 5.11): the first hit's bounced light from a reservoir of secondary hits. The uniform's gi_sampling.
    enum class GiSampling : uint32_t { Off, Initial, Temporal, Spatiotemporal };
    void SetGiSampling(GiSampling mode) { if (m_GiSampling != mode) { m_GiSampling = mode; m_SceneChanged = true; } }
    void SetGiMaxHistory(uint32_t frames) { m_GiMaxHistory = std::max(frames, 1u); m_SceneChanged = true; }
    GiSampling GetGiSampling() const { return m_GiSampling; }
    void SetRestirBoiling(float strength) { strength = std::clamp(strength, 0.0f, 1.0f); if (m_RestirBoiling != strength) { m_RestirBoiling = strength; m_SceneChanged = true; } }
    LightSampling GetLightSampling() const { return m_LightSampling; }
    // After the ray tracer's dispatch: this frame's reservoirs into prev_*, what the next frame reuses (with light_sampling 2).
    void CopyReservoirs(vk::CommandBuffer cmd);

    // DLSS Ray Reconstruction's inputs (Task 5.8): its guides instead of OIDN's, and one sample position per frame.
    // This frame's jitter, in pixels from the pixel's centre: what Constants::jitterOffset is told (0 without it).
    void      SetDlssGuides(bool enabled) { if (m_DlssGuides != enabled) { m_DlssGuides = enabled; m_SceneChanged = true; } }
    // The DepthOfField pass blurs (the ray tracer a pinhole): the panel's choice, but never under DLSS RR, whose chain has none.
    bool      UsesPostProcessDoF() const { return m_CameraControls.PostProcessDoF && !m_DlssGuides; }
    void      SetFixedJitter(bool enabled) { m_FixedJitter = enabled; }
    glm::vec2 GetJitter() const { return m_Params.Jitter; }
    // The ray tracer's resolution for a scene target's size, asked every frame before the outputs are resized: DLSS's
    // render resolution on its path, nullopt to follow the Render scale again. Not set: always the scale.
    using RenderExtentFunction = std::function<std::optional<vk::Extent2D>(vk::Extent2D target)>;
    void SetRenderExtent(RenderExtentFunction renderExtent) { m_RenderExtent = std::move(renderExtent); }
    // This frame's uniform: the camera (now and one frame ago), its FOV and aspect, the jitter. For DLSS's constants.
    const RayTracingParams& GetParams() const { return m_Params; }
    vk::Extent2D GetExtent() const { return m_OutputColor ? m_OutputColor->GetImage().GetExtent() : vk::Extent2D {}; }

    // The lens's settings, for the depth of field post-process (the same camera, simulated afterwards).
    const Gram::Camera&    GetCamera()          const { return m_Camera; }
    const CameraControls&  GetCameraControls()  const { return m_CameraControls; }
    const Gram::Transform& GetCameraTransform() const { return m_CameraTransform; }
    void SetCameraControls(const CameraControls& camera) { m_CameraControls = camera; m_SceneChanged = true; }      // a scene's own camera controls
    void SetLampPower(float power);   // every lamp's light, W: a scene's own at the start, then the panel's Lamp power
    void SetLampTemperature(float kelvin);   // every lamp's colour a black body's at `kelvin`; 0: the lamps' own colours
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
    void SetExposure(float ev) { m_ToneMapping.Exposure = ev; }
    void SetCaustics(bool on) { if (m_CameraControls.Caustics != on) { m_CameraControls.Caustics = on; m_SceneChanged = true; } }   // a scene's own (SceneSetup::Caustics)
    // Another scene, already in the World and the MeshStore: its sky, textures and lamps, the meshes packed again.
    void Reload(const SkySetup& sky);
    // Called at the start of every Record, before anything of the frame is recorded: where a Reload can happen.
    void SetOnFrameStart(std::function<void()> onFrameStart) { m_OnFrameStart = std::move(onFrameStart); }
    void SetIndirectClamp(float luminance) { if (m_IndirectClamp != luminance) { m_IndirectClamp = luminance; m_SceneChanged = true; } }   // a scene's own (SceneSetup::IndirectClamp)   // a scene's own starting exposure (SceneSetup::Exposure)
    float GetSharpening() const { return m_Quality.Sharpening; }
    uint32_t GetSamplesPerFrame() const { return m_Quality.Samples; }   // what one frame adds to the accumulation
    // Whether this frame's image starts over: the scene moved or changed, or the outputs were recreated (Task 5.6:
    // the temporal pass caps its history then). Decided by Record, before the passes after it fill their uniforms.
    bool HasChanged() const { return m_Changed; }

    // Asked once per frame, by Record: this frame's place in the accumulation (0 = its first, or nothing accumulates),
    // given whether the scene itself restarts it (it changed, the outputs were recreated). The ray tracer records
    // before Accumulate, so the count is decided here and Accumulate uses the same one; the shaders average the albedo
    // and normal outputs over it. Not set: always 0, each frame's own.
    using AccumulationFunction = std::function<uint32_t(bool restart)>;
    void SetAccumulation(AccumulationFunction accumulation) { m_Accumulation = std::move(accumulation); }

    // What the scene and the chosen path are, for a benchmark recording's settings (VulkanRenderer::SetBenchmarkSettings).
    void AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const;

    // The scene as packed, for a ray tracer's own panel and settings.
    const BVHTree&                 GetForest()            const { return m_Forest; }
    uint32_t                       GetLargeSpheresCount() const { return m_LargeSpheresCount; }
    const Gram::VulkanAccelerationStructure& GetTlas()    const { return m_Tlas; }

private:
    bool PackScene();
    void PackGeometries(Gram::VulkanDevice& device, bool softwareMeshes);
    void CreateSkySun();   // the sky's sun as a DirectionalLight entity, when the sky has one
    void LoadTextures(Gram::VulkanDevice& device);   // the materials' textures into m_Textures (Task 5.12)
    void CreateLampLights();                         // a PointLight or SpotLight entity per lamp mesh (Task 5.12)
    bool IsLampMaterial(const Gram::Material& material) const;
    struct LensPart { glm::vec3 Centre; float Size; glm::vec3 Normal; };
    static std::vector<LensPart> SplitLens(const Gram::Geometry& geometry, const glm::mat4& M);   // a spotlight lens' connected parts
    void BuildBlases(Gram::VulkanDevice& device);
    void BuildTlas(Gram::VulkanDevice& device);
    void UpdateParams();
    void Upload(uint32_t frame);

private:
    Gram::VulkanDevice&                       m_Device;   // for the first PackGeometries, from SelectPath before any frame
    Gram::World&                              m_World;
    Gram::MeshStore&                          m_MeshStore;
    std::shared_ptr<Gram::VulkanRenderTarget> m_Target;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputColor;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputDepth;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputAlbedo;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputNormal;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputMotion;
    std::shared_ptr<Gram::VulkanRenderTarget> m_OutputSpecular;
    // ReSTIR DI's reservoirs (Task 5.11), at the outputs' size: this frame's, and last frame's copy (CopyReservoirs).
    std::shared_ptr<Gram::VulkanRenderTarget> m_Reservoir;
    std::shared_ptr<Gram::VulkanRenderTarget> m_ReservoirSurface;
    std::shared_ptr<Gram::VulkanRenderTarget> m_PrevReservoir;
    std::shared_ptr<Gram::VulkanRenderTarget> m_PrevReservoirSurface;
    std::shared_ptr<Gram::VulkanRenderTarget> m_SpatialReservoir;          // spatial reuse's output (step 5), the history then
    std::shared_ptr<Gram::VulkanRenderTarget> m_SpatialReservoirSurface;
    std::shared_ptr<Gram::VulkanRenderTarget> m_HitObject;                 // the visibility buffer: what the camera's ray hit
    std::shared_ptr<Gram::VulkanRenderTarget> m_HitInfo;
    LightSampling                             m_LightSampling     = LightSampling::Nee;
    uint32_t                                  m_RestirCandidates  = 32;
    uint32_t                                  m_RestirMaxHistory  = 20;      // times the candidates: last frame's M capped at 20 M
    bool                                      m_RestirVisibility  = true;    // initial visibility: the kept candidate's shadow ray in RestirInitial
    float                                     m_RestirBoiling     = 0.7f;    // the boiling filter's strength, 0 = off: 0.7 (a threshold of 5.3x the wave's mean) keeps Bistro's walls from blotching; RTXDI's 0.2 never fired there
    uint32_t                                  m_RestirSpatialCount  = 5;     // the neighbours each pixel asks (spatial reuse)
    float                                     m_RestirSpatialRadius = 30.0f; // in pixels, at the output's resolution
    bool                                      m_ReservoirsValid   = false;   // prev_* hold last frame's reservoirs, for these lights and this mode
    // ReSTIR GI's reservoirs: this frame's (Shade's candidate, then GiTemporal's), and last frame's copy (CopyReservoirs).
    std::shared_ptr<Gram::VulkanRenderTarget> m_GiSample;
    std::shared_ptr<Gram::VulkanRenderTarget> m_GiRadiance;
    std::shared_ptr<Gram::VulkanRenderTarget> m_GiSurface;
    std::shared_ptr<Gram::VulkanRenderTarget> m_PrevGiSample;
    std::shared_ptr<Gram::VulkanRenderTarget> m_PrevGiRadiance;
    std::shared_ptr<Gram::VulkanRenderTarget> m_PrevGiSurface;
    GiSampling                                m_GiSampling       = GiSampling::Off;
    uint32_t                                  m_GiMaxHistory     = 30;       // last frame's GI M capped at this
    uint32_t                                  m_GiSpatialCount   = 3;        // the neighbours each pixel asks (GI spatial reuse)
    float                                     m_GiSpatialRadius  = 30.0f;    // in pixels
    bool                                      m_GiValid          = false;    // prev_gi_* hold last frame's GI reservoirs, in this mode
    std::optional<uint64_t>                   m_GiGeneration     = std::nullopt;   // m_GiSample's: a resize empties the history
    GiSampling                                m_GiMode           = GiSampling::Off;
    std::optional<uint64_t>                   m_ReservoirGeneration = std::nullopt;   // m_Reservoir's: a new one (a resize) empties the history
    uint32_t                                  m_ReservoirLights   = 0;       // the light count they were made with: other lights, other indices
    LightSampling                             m_ReservoirMode     = LightSampling::Nee;
    float                                     m_IndirectClamp     = 0.0f;    // the uniform's indirect_clamp: 0 = off
    bool                                      m_DlssGuides  = false;   // Task 5.8: RR's guides (the uniform's `guides`)
    bool                                      m_FixedJitter = false;   // one sample position per frame, Halton(2, 3)
    uint32_t                                  m_ShowGuide   = 0;       // a check: a guide written into the color instead
    RenderExtentFunction                      m_RenderExtent;
    bool                                      m_RenderExtentForced = false;   // this frame's resolution was RenderExtent's
    SkySun                                    m_SkySun;   // before m_Skybox: loading the sky fills it
    Gram::VulkanImage                         m_Skybox;
    // The scene's textures (MeshStore::GetTextures' order: a material's AlbedoTexture/AlphaTexture minus one), each its own
    // device-local image, mip 0 only; bound as one array by the bindless descriptor (Task 5.12 step 2, the user's).
    std::vector<Gram::VulkanImage>            m_Textures;
    std::vector<uint8_t>                      m_GlossInAlpha;   // per texture: 1 when a specular map's alpha is a glossiness
    std::vector<glm::vec3>                    m_TextureMean;    // per texture: an emission texture's mean colour, linear
    std::vector<Gram::ObjectID>               m_LampLights;     // the PointLights CreateLampLights made
    float                                     m_LampPower = 40.0f;   // their power, W: the panel's Lamp power
    std::vector<glm::vec3>                    m_LampColors;     // each one's own colour (the texture's mean, the bulb's emission)
    std::vector<std::pair<Gram::ObjectID, glm::vec3>> m_LampGlows;   // the scene's bulbs and lenses (Material::Lamp 1, 3): their own emission
    float                                     m_LampTemperature = 0.0f;      // applied, K; 0: the lamps' own colours
    float                                     m_LampKelvin      = 2700.0f;   // the panel's Lamp temperature slider, K
    vk::UniqueSampler                         m_TextureSampler;

    RayTracingParams        m_Params           = {};             // this frame's uniform, for every pass (CopyParams)
    bool                    m_SceneChanged     = false;
    bool                    m_Changed          = false;            // this frame's restart, kept for HasChanged
    uint32_t                m_FrameCounter     = 0;
    std::optional<uint64_t> m_OutputGeneration = std::nullopt;   // m_OutputColor's, at the last Record: a new one restarts the accumulation
    AccumulationFunction    m_Accumulation;
    Gram::Transform         m_CameraTransform   = {};
    Gram::Camera            m_Camera            = {};
    CameraControls          m_CameraControls;

    // The camera as the last frame drew it (Task 5.6): the uniform's prev_* fields. None before the first frame.
    struct CameraVectors
    {
        glm::vec3 Position;
        glm::vec3 Right;
        glm::vec3 Up;
        glm::vec3 Forward;
    };
    std::optional<CameraVectors> m_LastCamera;

    struct Path
    {
        std::string                       Key;
        std::string                       Label;
        std::function<void(bool)>         Select;
        std::function<std::string()>      Describe;
        bool                              SoftwareMeshes = false;
    };
    std::vector<Path> m_Paths;
    static constexpr size_t NoPath = SIZE_MAX;
    size_t            m_PathIndex = NoPath;   // none until SelectPath

    // Every tree in one forest, uploaded as the Nodes buffer: [the BLASes, built once][the spheres' tree][the TLAS],
    // the ones that change most often last (Truncate drops a tree and everything after it).
    BVHTree           m_Forest { 32 };                        // PathTracing.hlsli's g_StackSize: keep them equal
    uint32_t          m_StaticNodeCount = 0;                  // Nodes[0, this): the BLASes, never truncated
    uint32_t          m_SphereRoot      = BVHTree::NoRoot;
    bool              m_TlasDirty       = false;
    uint32_t          m_TlasStart       = 0;                  // Nodes[this, ...): the TLAS, the last tree
    uint32_t          m_TlasRoot        = BVHTree::NoRoot;    // the tree over m_Instances (only with the meshes' trees)
    // Whether the meshes' software trees (their BLASes and the TLAS of the forest) are built: only once a path that
    // walks them is chosen (none yet: nothing packed). Never dropped: choosing that path again costs nothing.
    std::optional<bool> m_SoftwareMeshes;
    uint64_t            m_ResourceGeneration = 0;            // bumped by every PackGeometries: the passes bind the buffers again
    uint64_t            m_BindGeneration     = 1;            // bumped by every Reload: the passes bind the sky and the textures again
    std::function<void()> m_OnFrameStart;                    // SetOnFrameStart
    uint64_t            m_NodesVersion    = 0;                  // bumped whenever the forest changes: Upload copies it only then
    bool                m_RebuildTree  = false;                    // set by the Build combo: rebuild even if the scene didn't change
    BVHTree::Strategy   m_TreeStrategy = BVHTree::Strategy::Sah;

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
    float               m_SkyRotation = 0.0f;   // radians around +Y: the sky turned with its sun entity (PackScene)
    float               m_SunAzimuth  = 0.0f;   // the panel's sliders for the sky's sun entity, degrees: its own state, so straight up
    float               m_SunHeight   = 0.0f;   // keeps its azimuth instead of jumping
    glm::vec3           m_SunDirectionShown = glm::vec3(0.0f);   // the direction they last gave: another one means the Inspector moved it
    bool                m_MarkNonFinite = false;  // NaN or infinite samples in magenta, kept until the accumulation restarts

    uint32_t                  m_LargeSpheresCount = 0;      // Spheres[0, m_LargeCount): outside the tree (the ground)
    std::vector<SphereData>   m_PackedSpheres;   // last frame's spheres in the World's order, before the tree reordered them
    std::vector<InstanceData> m_PackedInstances; // last frame's instances in the World's order, before the tree reordered them

    std::vector<MaterialData> m_Materials;
    std::vector<SphereData>   m_Spheres;
    std::vector<LightData>    m_Lights;             // the DirectionalLight and PointLight entities, as uploaded

    // The MeshStore's geometries, uploaded once by PackGeometries (Vertices and Primitives are device-local), and
    // this frame's instances of them: one per Mesh entity.
    std::vector<GeometryData> m_Geometries;
    std::vector<InstanceData> m_Instances;

    static constexpr uint32_t m_SphereCount   = 512;
    static constexpr uint32_t m_InstanceCount = 16384;  // Bistro's street: one per group and material
    static constexpr uint32_t m_LightCount    = 4096;   // suns and points, then every emissive triangle
    static constexpr uint32_t m_MaterialCount = m_SphereCount + m_InstanceCount;   // one per sphere, then one per mesh
    uint32_t                  m_NodeCapacity   = 0;     // the Nodes buffers' elements: every tree of the forest at its largest
    uint32_t                  m_AreaLightFirst = 0;     // m_Lights[first, + count): the emissive triangles
    uint32_t                  m_AreaLightCount = 0;
    float                     m_AreaLightPower = 0.0f;  // their power in all, the denominator of picking one (Cdf)

    // The GPU's copies. Per frame in flight, host-visible, written by Upload (the nodes only when they changed, per
    // frame: m_NodesUploaded); the meshes' once, device-local.
    std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight> m_SphereBuffers;
    std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight> m_MaterialBuffers;
    std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight> m_LightBuffers;
    std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight> m_InstanceBuffers;
    std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight> m_NodeBuffers;
    std::array<std::optional<uint64_t>, Gram::vkMaxFramesInFlight> m_NodesUploaded {};
    Gram::VulkanBuffer m_VertexBuffer;      // also the BLASes' vertex input (Task 5.12 step 0), reached by address
    Gram::VulkanBuffer m_BlasIndexBuffer;   // the BLASes' index input: 3 absolute uint32 per primitive, in Primitives' order; only
                                            // for the build (a built BLAS keeps its own copy), so freed after it
    uint32_t           m_VertexCount    = 0; // the BLASes' maxVertex + 1
    Gram::VulkanBuffer m_PrimitiveBuffer;   // a triangle's 3 vertex indices (TriangleHit)
    Gram::VulkanBuffer m_GeometryBuffer;
    vk::DeviceSize     m_VertexRange    = 0;
    vk::DeviceSize     m_PrimitiveRange = 0;
    vk::DeviceSize     m_GeometryRange  = 0;

    // The hardware's: a BLAS per geometry (built once), the TLAS over the instances (rebuilt when one moves).
    std::vector<Gram::VulkanAccelerationStructure> m_Blases;
    Gram::VulkanAccelerationStructure m_Tlas;
    Gram::VulkanBuffer m_TlasInstances;
    uint64_t           m_TlasGeneration = 0;   // bumped by every build: a pass rebinds the TLAS when it differs from its own
};

template <typename Pass>
void RayTracingScene::Bind(Pass& pass, Gram::VulkanDevice& device, Bound& bound) const
{
    using Params = typename Pass::ParamsType;

    if (bound.Resources == 0 || bound.Scene != m_BindGeneration)   // the first time, and after a Reload
    {
        bound.Scene = m_BindGeneration;
        // Set 1: the base writes the images' descriptors in its Record, again whenever a target is recreated.
        if (m_Skybox.IsValid()) pass.SetImage(Params::SkyboxBinding, m_Skybox);
        pass.SetImage(Params::ResultBinding, m_OutputColor);
        pass.SetImage(Params::AlbedoBinding, m_OutputAlbedo);
        pass.SetImage(Params::NormalBinding, m_OutputNormal);
        pass.SetImage(Params::DepthBinding,  m_OutputDepth);
        pass.SetImage(Params::MotionBinding, m_OutputMotion);
        pass.SetImage(Params::SpecularAlbedoBinding, m_OutputSpecular);
        pass.SetImage(Params::ReservoirBinding,             m_Reservoir);
        pass.SetImage(Params::ReservoirSurfaceBinding,      m_ReservoirSurface);
        pass.SetImage(Params::PrevReservoirBinding,         m_PrevReservoir);
        pass.SetImage(Params::PrevReservoirSurfaceBinding,  m_PrevReservoirSurface);
        pass.SetImage(Params::SpatialReservoirBinding,        m_SpatialReservoir);
        pass.SetImage(Params::SpatialReservoirSurfaceBinding, m_SpatialReservoirSurface);
        pass.SetImage(Params::HitObjectBinding,               m_HitObject);
        pass.SetImage(Params::HitInfoBinding,                 m_HitInfo);
        pass.SetImage(Params::GiSampleBinding,                m_GiSample);
        pass.SetImage(Params::GiRadianceBinding,              m_GiRadiance);
        pass.SetImage(Params::GiSurfaceBinding,               m_GiSurface);
        pass.SetImage(Params::PrevGiSampleBinding,            m_PrevGiSample);
        pass.SetImage(Params::PrevGiRadianceBinding,          m_PrevGiRadiance);
        pass.SetImage(Params::PrevGiSurfaceBinding,           m_PrevGiSurface);
        
        // Set 2: the base writes the textures' descriptor in its Record, again whenever a target is recreated.
        pass.SetTextures(device, *m_TextureSampler, m_Textures);
    }

    // The buffers, again whenever the meshes were packed again (PackGeometries waited for the queue first).
    if (bound.Resources != m_ResourceGeneration)
    {
        // Set 0: the per-frame buffers, then the meshes' (one for every frame).
        pass.BindBuffers(device, Params::SpheresBinding,   m_SphereBuffers,   m_SphereCount   * sizeof(SphereData));
        pass.BindBuffers(device, Params::MaterialsBinding, m_MaterialBuffers, m_MaterialCount * sizeof(MaterialData));
        pass.BindBuffers(device, Params::LightsBinding,    m_LightBuffers,    m_LightCount    * sizeof(LightData));
        pass.BindBuffers(device, Params::InstancesBinding, m_InstanceBuffers, m_InstanceCount * sizeof(InstanceData));
        pass.BindBuffers(device, Params::NodesBinding,     m_NodeBuffers,     static_cast<vk::DeviceSize>(m_NodeCapacity) * sizeof(BVHNode));
        pass.BindBuffer (device, Params::VerticesBinding,   m_VertexBuffer,    m_VertexRange);
        pass.BindBuffer (device, Params::PrimitivesBinding, m_PrimitiveBuffer, m_PrimitiveRange);
        pass.BindBuffer (device, Params::GeometriesBinding, m_GeometryBuffer,  m_GeometryRange);
        bound.Resources = m_ResourceGeneration;
    }

    // The TLAS, once built and whenever rebuilt since (Record waited for the queue first: no frame uses the sets).
    if (m_Tlas.IsValid() && bound.TlasGeneration != m_TlasGeneration && device.HasRayQuery())
    {
        pass.SetAccelerationStructure(device, Params::SceneBinding, m_Tlas);
        bound.TlasGeneration = m_TlasGeneration;
    }
}

#endif // #ifdef GRAM_VULKAN_RENDERER
