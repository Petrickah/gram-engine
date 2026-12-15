#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanImage.hpp"
#include "Gram/Renderer/VulkanPipeline.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"
#include "Gram/Scripting/ECS/ObjectID.hpp"
#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/Math/AABB.hpp"

#include "Components.generated.hpp"
#include "Passes.generated.hpp"
#include "RayTracingScene.hpp"

#include <algorithm>
#include <map>
#include <tuple>
#include <unordered_map>
#include <array>
#include <cmath>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <glm/ext/matrix_transform.hpp>
#include <glm/fwd.hpp>
#include <glm/geometric.hpp>
#include <glm/gtc/constants.hpp>
#include <glm/trigonometric.hpp>
#include <imgui.h>
#include <numbers>
#include <utility>
#include <vector>

#ifdef GRAM_VULKAN_RENDERER

// An entity's Transform as a matrix (translate, rotate Z, Y, X, scale); none: the identity.
static glm::mat4 TransformMatrix(const Gram::Transform* t)
{
    glm::mat4 M = glm::identity<glm::mat4>();
    if (t) M
        = glm::translate(M, t->Position)
        * glm::rotate(M, glm::radians(t->Rotation.z), glm::vec3(0.0f, 0.0f, 1.0f))
        * glm::rotate(M, glm::radians(t->Rotation.y), glm::vec3(0.0f, 1.0f, 0.0f))
        * glm::rotate(M, glm::radians(t->Rotation.x), glm::vec3(1.0f, 0.0f, 0.0f))
        * glm::scale(M, t->Scale)
        ;
    return M;
}

// A black body's colour at `kelvin` (1000-15000 K), linear sRGB, its brightest channel 1: the Planckian locus in CIE
// 1960 uv (Krystek 1985's rational fit), to xy, to XYZ at Y = 1, to linear sRGB (D65). 6500 K is about white; a
// filament bulb is 2700 K, yellow; 10000 K a bluish white. A lamp's colour temperature (the panel's Lamp temperature).
static glm::vec3 BlackbodyColor(float kelvin)
{
    const double T = std::clamp(static_cast<double>(kelvin), 1000.0, 15000.0);
    const double u = (0.860117757 + 1.54118254e-4 * T + 1.28641212e-7 * T * T) / (1.0 + 8.42420235e-4 * T + 7.08145163e-7 * T * T);
    const double v = (0.317398726 + 4.22806245e-5 * T + 4.20481691e-8 * T * T) / (1.0 - 2.89741816e-5 * T + 1.61456053e-7 * T * T);
    const double x = 3.0 * u / (2.0 * u - 8.0 * v + 4.0);
    const double y = 2.0 * v / (2.0 * u - 8.0 * v + 4.0);
    const double X = x / y, Y = 1.0, Z = (1.0 - x - y) / y;
    const glm::dvec3 rgb = glm::max(glm::dvec3( 3.2404542 * X - 1.5371385 * Y - 0.4985314 * Z,
                                               -0.9692660 * X + 1.8760108 * Y + 0.0415560 * Z,
                                                0.0556434 * X - 0.2040259 * Y + 1.0572252 * Z), glm::dvec3(0.0));
    return glm::vec3(rgb / std::max({ rgb.r, rgb.g, rgb.b }));
}

// The TLAS's instance masks: a lamp's glowing part (g_LampMask) is left out by the shadow rays aimed at its light,
// which sits inside it (RayTracing.hlsl asks 0x01 for a shadow ray, 0xFF for any other).
static constexpr uint8_t g_SolidMask = 0x01;
static constexpr uint8_t g_LampMask  = 0x02;
static bool IsLamp(const MaterialData& material) { return (material.EmissionTexture != 0 && material.Emission == glm::vec3(0.0f)) || material.Lamp != 0; }
// A lamp's housing: a small part (under g_HousingSize on every side) whose box comes within g_HousingReach of its
// light's radius. The street lights' PointLight sits in the bulb's socket, a metal cone 3 cm around it, under the
// bulb itself (an emissive mesh 2 cm above): both blocked every shadow ray aimed at it, so ReSTIR's reservoirs
// there were thrown away frame after frame. The lantern's base and its post are larger and still cast shadows.
static constexpr float g_HousingSize  = 0.5f;   // metres
static constexpr float g_HousingReach = 3.0f;   // light radii
// The textures as the shader sees them: an index into `textures` plus one, 0 = none. One that didn't load (a file
// missing from the download: Bistro's shop_diff.png) becomes none: its slot in the bindless array was never
// written, and reading it lost the device.
static MaterialData ToMaterialData(const Gram::Material& material, std::span<const Gram::VulkanImage> textures, std::span<const uint8_t> glossInAlpha)
{
    const auto loaded = [&](uint32_t texture) -> uint32_t
    {
        return texture != 0 && texture <= textures.size() && textures[texture - 1].IsValid() ? texture : 0;
    };
    return MaterialData
    {
        .Albedo       = material.Albedo,
        .Metallic     = material.Metallic,
        .Emission     = material.Emission,
        .Roughness    = material.Roughness,
        .Transmission = material.Transmission,
        .Ior          = material.Ior,
        .Sampled      = 0,
        .Transparency = std::clamp(material.Transparency, 0.0f, 1.0f),
        .AlbedoTexture = loaded(material.AlbedoTexture),
        .AlphaTexture  = loaded(material.AlphaTexture),
        .BumpTexture   = loaded(material.BumpTexture),
        .BumpStrength  = material.BumpStrength,
        .NormalTexture    = loaded(material.NormalTexture),
        .SpecularTexture  = loaded(material.SpecularTexture),
        .SpecularGloss    = loaded(material.SpecularTexture) != 0 && material.SpecularTexture <= glossInAlpha.size() ? glossInAlpha[material.SpecularTexture - 1] : 0u,
        .EmissionTexture  = loaded(material.EmissionTexture),
        .EmissionStrength = material.EmissionStrength,
        // A lamp whose light is a PointLight or SpotLight entity (CreateLampLights): the scene's bulb or lens (1, 3) or a
        // mesh glowing only through its emission texture (4); 2 its glass. The shader shows their glow, the entity lights.
        .Lamp             = material.Lamp != 0 ? material.Lamp
                          : loaded(material.EmissionTexture) != 0 && material.Emission == glm::vec3(0.0f) ? 4u : 0u,
    };
}

// An HDR sky without its sun, which becomes a light (SkySun.hpp); any other image as it is; no image: a 1x1 float
// image of the sky's color, the same in every direction (the sampler has nothing to blend it with).
static Gram::VulkanImage LoadSky(Gram::VulkanDevice& device, const SkySetup& sky, SkySun& sun)
{
    if (sky.Hdr.empty()) return Gram::VulkanImage::Upload(device, Gram::VulkanImage::FloatPixels { .Width = 1, .Height = 1, .Pixels = { glm::vec4(sky.Color, 1.0f) } });

    std::optional<Gram::VulkanImage::FloatPixels> hdr = Gram::VulkanImage::ReadHdr(sky.Hdr);
    if (!hdr) return Gram::VulkanImage::Load(device, sky.Hdr);

    sun = ExtractSun(*hdr);
    if (sun.Found) GramInfo("RayTracingScene: the sky's sun, {} pixels: direction ({:.3f}, {:.3f}, {:.3f}), irradiance ({:.2f}, {:.2f}, {:.2f}) W/m2, {:.2f} degrees wide",
                            sun.Pixels, sun.Direction.x, sun.Direction.y, sun.Direction.z, sun.Irradiance.r, sun.Irradiance.g, sun.Irradiance.b, sun.Angle);
    return Gram::VulkanImage::Upload(device, *hdr);
}

static std::span<const BVHNode> AsBVHNodes(const std::vector<Gram::BVHTree::Node>& nodes);

RayTracingScene::RayTracingScene(const SkySetup& sky, Gram::VulkanDevice& device, Gram::World& world, Gram::MeshStore& store, const std::shared_ptr<Gram::VulkanRenderTarget>& target)
    : m_Device(device)
    , m_World(world)
    , m_MeshStore(store)
    , m_Target(target)
    , m_Skybox(LoadSky(device, sky, m_SkySun))
{
    CreateSkySun();

    m_OutputColor  = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputAlbedo = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputNormal = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    // The depth also a copy's source: the temporal pass keeps this frame's for the next (Task 5.6).
    m_OutputDepth  = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32Sfloat,          vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputMotion = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    // DLSS Ray Reconstruction's specular albedo (Task 5.8): written only with RR's guides.
    m_OutputSpecular = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR16G16B16A16Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    // ReSTIR DI's reservoirs (Task 5.11): written by the shader, copied into last frame's after it (CopyReservoirs).
    constexpr vk::ImageUsageFlags reservoirUsage = vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc | vk::ImageUsageFlagBits::eTransferDst;
    for (std::shared_ptr<Gram::VulkanRenderTarget>* reservoir : { &m_Reservoir, &m_ReservoirSurface, &m_PrevReservoir, &m_PrevReservoirSurface,
                                                                  &m_SpatialReservoir, &m_SpatialReservoirSurface,
                                                                  &m_GiSample, &m_GiRadiance, &m_GiSurface, &m_PrevGiSample, &m_PrevGiRadiance, &m_PrevGiSurface })
        *reservoir = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, reservoirUsage) : nullptr;
    // The visibility buffer (Task 5.11): written by the first stage, read by the others; nothing else sees it.
    for (std::shared_ptr<Gram::VulkanRenderTarget>* visibility : { &m_HitObject, &m_HitInfo })
        *visibility = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage) : nullptr;
    GramCheckVoid(m_OutputColor && m_OutputAlbedo && m_OutputNormal && m_OutputDepth && m_OutputMotion && m_OutputSpecular && m_Reservoir && m_ReservoirSurface && m_PrevReservoir && m_PrevReservoirSurface
               && m_SpatialReservoir && m_SpatialReservoirSurface && m_HitObject && m_HitInfo
               && m_GiSample && m_GiRadiance && m_GiSurface && m_PrevGiSample && m_PrevGiRadiance && m_PrevGiSurface, "the output images were not created; no render target recieved");

    // The per-frame buffers, host-visible: Upload writes this frame's copy.
    m_SphereBuffers   = Gram::VulkanBuffer::Create<Gram::StorageBuffer<SphereData>>  (device, m_SphereCount);
    m_MaterialBuffers = Gram::VulkanBuffer::Create<Gram::StorageBuffer<MaterialData>>(device, m_MaterialCount);
    m_LightBuffers    = Gram::VulkanBuffer::Create<Gram::StorageBuffer<LightData>>   (device, m_LightCount);
    m_InstanceBuffers = Gram::VulkanBuffer::Create<Gram::StorageBuffer<InstanceData>>(device, m_InstanceCount);

    LoadTextures(device);
    CreateLampLights();

    // The meshes are packed by the first Record, once the paths are known: their software trees only if one needs them.
}

// The sky's sun, an entity like any light: edited in the Inspector, the sky turning with it (from_sky).
void RayTracingScene::CreateSkySun()
{
    if (!m_SkySun.Found) return;

    const float intensity = std::max({ m_SkySun.Irradiance.r, m_SkySun.Irradiance.g, m_SkySun.Irradiance.b });
    const Gram::ObjectID sun = m_World.CreateEntity();
    m_World.Add<Gram::DirectionalLight>(sun, {
        .Direction = m_SkySun.Direction,
        .Color     = m_SkySun.Irradiance / intensity,
        .Intensity = intensity,
        .Angle     = m_SkySun.Angle,
        .FromSky   = true,
    });
    GramInfo("sky sun: {:.2f} W/m2, {:.2f} degrees wide, {:.1f} degrees high, azimuth {:.1f} degrees (atan2(z, x) towards it)", intensity, m_SkySun.Angle, glm::degrees(std::asin(-m_SkySun.Direction.y)), glm::degrees(std::atan2(-m_SkySun.Direction.z, -m_SkySun.Direction.x)));
}

// Another scene in the same World and MeshStore, both already emptied and filled again (the editor's scene switch,
// main.cpp's LoadScene), called before this frame records anything: the sky and its sun, the textures and the lamps
// again, then the meshes packed by Record as at the start, every pass binding the sky, the textures and the buffers
// again (m_BindGeneration, m_ResourceGeneration). The settings stay: the scene's own are main.cpp's to apply.
void RayTracingScene::Reload(const SkySetup& sky)
{
    // The frames in flight still read the sky, the textures, the buffers and the trees replaced here.
    GramCheckVoid(static_cast<vk::Device>(m_Device.GetLogicalDevice()).waitIdle() == vk::Result::eSuccess, "RayTracingScene: waiting for the device failed");

    m_SkySun = {};
    m_Skybox = LoadSky(m_Device, sky, m_SkySun);
    CreateSkySun();
    LoadTextures(m_Device);
    m_LampTemperature = 0.0f;   // the new lamps in their own colours; main.cpp applies the scene's temperature
    CreateLampLights();

    m_SoftwareMeshes.reset();   // Record packs the meshes again (waited for above)
    m_ReservoirsValid = false;  // the reservoirs hold the old scene's lights
    m_GiValid         = false;  // ... and the GI reservoirs its surfaces
    m_BindGeneration++;
    m_SceneChanged = true;
}


// A lamp's light (Bistro's: lanterns, wall and ceiling lamps, street lights, spotlights): a light entity at the centre
// of every mesh whose material glows only through a texture (map_Ke with Ke 0; one with a constant emission, the
// exterior's glass, is already area lights) or that the scene named a bulb or a spotlight's lens (Material::Lamp 1,
// 3), its colour the texture's mean or the bulb's emission, its power m_LampPower, its radius a quarter of the part's
// smallest side. A spotlight's lens becomes a SpotLight per connected part (SplitLens), shining through the glass
// nearest to it (Material::Lamp 2). Its own shade would block the shadow rays aimed at
// it: the TLAS gives these meshes the mask g_LampMask, which shadow rays leave out (HitInstancesPipeline).
void RayTracingScene::CreateLampLights()
{
    struct Lamp { glm::vec3 Position; glm::vec3 Color; float Radius; bool Spot; glm::vec3 Axis; };
    std::vector<Lamp> lamps;

    // The lamps' glass pieces (Material::Lamp 2), each connected part's centre: a spotlight shines through its glass.
    std::vector<glm::vec3> glass;
    m_World.Each<Gram::Mesh>([&](Gram::ObjectID entity, Gram::Mesh& mesh)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || material->Lamp != 2 || mesh.Object >= m_MeshStore.GetObjects().size()) return;
        for (const LensPart& part : SplitLens(m_MeshStore.GetObjects()[mesh.Object].Geometry, TransformMatrix(m_World.Get<Gram::Transform>(entity))))
            glass.push_back(part.Centre);
    });
    m_World.Each<Gram::Mesh>([&](Gram::ObjectID entity, Gram::Mesh& mesh)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || !IsLampMaterial(*material) || mesh.Object >= m_MeshStore.GetObjects().size()) return;
        const Gram::Geometry& geometry = m_MeshStore.GetObjects()[mesh.Object].Geometry;
        const Gram::AABBBox   bounds   = geometry.Bounds;
        if (bounds.Min.x > bounds.Max.x) return;   // no vertices

        const glm::mat4 M = TransformMatrix(m_World.Get<Gram::Transform>(entity));
        Gram::AABBBox world = Gram::AABBBox::EmptyBox();
        for (int corner = 0; corner < 8; corner++)
        {
            const glm::vec3 local((corner & 1) ? bounds.Max.x : bounds.Min.x, (corner & 2) ? bounds.Max.y : bounds.Min.y, (corner & 4) ? bounds.Max.z : bounds.Min.z);
            world = world.Grow(glm::vec3(M * glm::vec4(local, 1.0f)));
        }
        const glm::vec3 size  = world.Max - world.Min;
        const bool      own   = material->Lamp == 1 || material->Lamp == 3;   // the scene's bulb or lens: its emission is its colour
        const glm::vec3 mean  = own ? material->Emission : m_TextureMean[material->EmissionTexture - 1];
        const float     peak  = std::max({ mean.r, mean.g, mean.b });

        if (material->Lamp == 3)
        {
            // A spotlight's lens or bulb: one SpotLight per connected part (Bistro's Spotlights_1 holds three fixtures
            // in one object), at its part's centre, shining through the nearest glass piece within half a metre (the
            // fixture's front). Neither the lens' own normals (it isn't a flat disc: their sum pointed anywhere) nor
            // the meshes around it (the facade's bulbs sit in the wall) gave its direction; without glass, straight down.
            for (const LensPart& part : SplitLens(geometry, M))
            {
                glm::vec3 axis(0.0f, -1.0f, 0.0f);
                float nearest = 0.5f;
                for (const glm::vec3& g : glass)
                {
                    const float distance = glm::distance(g, part.Centre);
                    if (distance < nearest && distance > 1e-4f) { nearest = distance; axis = glm::normalize(g - part.Centre); }
                }
                lamps.push_back({ .Position = part.Centre, .Color = peak > 0.0f ? mean / peak : glm::vec3(1.0f), .Radius = 0.25f * part.Size, .Spot = true, .Axis = axis });
            }
            return;
        }
        lamps.push_back({ .Position = world.Center(), .Color = peak > 0.0f ? mean / peak : glm::vec3(1.0f), .Radius = 0.25f * std::min({ size.x, size.y, size.z }),
                          .Spot = false, .Axis = glm::vec3(0.0f, -1.0f, 0.0f) });
    });

    m_LampLights.clear();
    m_LampColors.clear();
    m_LampGlows.clear();
    m_World.Each<Gram::Material>([&](Gram::ObjectID entity, Gram::Material& material)
    {
        if (material.Lamp == 1 || material.Lamp == 3) m_LampGlows.push_back({ entity, material.Emission });
    });
    size_t spots = 0;
    for (const Lamp& lamp : lamps)
    {
        m_LampColors.push_back(lamp.Color);
        const Gram::ObjectID light = m_World.CreateEntity();
        if (lamp.Spot)
        {
            m_World.Add<Gram::SpotLight>(light, { .Position = lamp.Position, .Direction = lamp.Axis, .Color = lamp.Color, .Power = m_LampPower,
                                                  .Radius = lamp.Radius, .SpotSize = 60.0f, .Blend = 0.3f });
            GramTrace("spotlight at ({:.2f}, {:.2f}, {:.2f}) shining towards ({:.2f}, {:.2f}, {:.2f})", lamp.Position.x, lamp.Position.y, lamp.Position.z, lamp.Axis.x, lamp.Axis.y, lamp.Axis.z);
            spots++;
        }
        else m_World.Add<Gram::PointLight>(light, { .Position = lamp.Position, .Color = lamp.Color, .Power = m_LampPower, .Radius = lamp.Radius });
        m_LampLights.push_back(light);
    }
    if (!lamps.empty()) GramInfo("{} lamps: {} PointLights, {} SpotLights, {:.0f} W", lamps.size(), lamps.size() - spots, spots, m_LampPower);
}

// A spotlight lens' connected parts (triangles sharing a position, in the world): each one's centre, smallest side and
// normal (the area-weighted sum of its triangles', straight down when they cancel).
std::vector<RayTracingScene::LensPart> RayTracingScene::SplitLens(const Gram::Geometry& geometry, const glm::mat4& M)
{
    const size_t triangles = geometry.Indices.size() / 3;
    std::vector<uint32_t> parent(triangles);
    for (uint32_t t = 0; t < triangles; t++) parent[t] = t;
    const auto root = [&](uint32_t t) { while (parent[t] != t) t = parent[t] = parent[parent[t]]; return t; };

    // Triangles meeting at a position (vertices are per corner: a seam splits them, a position doesn't).
    std::map<std::tuple<float, float, float>, uint32_t> firstAt;
    for (uint32_t t = 0; t < triangles; t++)
        for (int corner = 0; corner < 3; corner++)
        {
            const glm::vec3 p = geometry.Vertices[geometry.Indices[3 * t + corner]].Position;
            const auto [it, inserted] = firstAt.try_emplace({ p.x, p.y, p.z }, t);
            if (!inserted) parent[root(t)] = root(it->second);
        }

    const glm::mat3 normalMatrix = glm::transpose(glm::inverse(glm::mat3(M)));
    std::map<uint32_t, std::pair<Gram::AABBBox, glm::vec3>> parts;   // root -> world bounds, normal sum
    for (uint32_t t = 0; t < triangles; t++)
    {
        const glm::vec3 a = geometry.Vertices[geometry.Indices[3 * t + 0]].Position;
        const glm::vec3 b = geometry.Vertices[geometry.Indices[3 * t + 1]].Position;
        const glm::vec3 c = geometry.Vertices[geometry.Indices[3 * t + 2]].Position;
        auto [it, inserted] = parts.try_emplace(root(t), Gram::AABBBox::EmptyBox(), glm::vec3(0.0f));
        for (const glm::vec3& p : { a, b, c }) it->second.first = it->second.first.Grow(glm::vec3(M * glm::vec4(p, 1.0f)));
        it->second.second += normalMatrix * glm::cross(b - a, c - a);
    }

    std::vector<LensPart> result;
    for (const auto& [_, part] : parts)
    {
        const glm::vec3 size = part.first.Max - part.first.Min;
        const glm::vec3 n    = part.second;
        result.push_back({ .Centre = part.first.Center(), .Size = std::min({ size.x, size.y, size.z }),
                           .Normal = glm::dot(n, n) > 1e-12f ? glm::normalize(n) : glm::vec3(0.0f, -1.0f, 0.0f) });
    }
    return result;
}

// Every lamp's light at `power` watts (the scene's starting value, then the panel's Lamp power).
void RayTracingScene::SetLampPower(float power)
{
    m_LampPower = power;
    for (Gram::ObjectID lamp : m_LampLights)
    {
        if (Gram::PointLight* light = m_World.Get<Gram::PointLight>(lamp)) light->Power = power;
        if (Gram::SpotLight*  light = m_World.Get<Gram::SpotLight>(lamp))  light->Power = power;
    }
    m_SceneChanged = true;
}

// Every lamp's colour a black body's at `kelvin` (the panel's Lamp temperature), or with 0 their own again: the lights'
// colour, and the emission of the scene's bulbs and lenses at its own brightness, so the glow matches the light. A lamp
// that glows through its texture (Bistro's interior) keeps the texture's colour on its mesh: only its light changes.
void RayTracingScene::SetLampTemperature(float kelvin)
{
    m_LampTemperature = kelvin;
    const glm::vec3 blackbody = BlackbodyColor(kelvin);
    for (size_t i = 0; i < m_LampLights.size(); i++)
    {
        const glm::vec3 color = kelvin > 0.0f ? blackbody : m_LampColors[i];
        if (Gram::PointLight* light = m_World.Get<Gram::PointLight>(m_LampLights[i])) light->Color = color;
        if (Gram::SpotLight*  light = m_World.Get<Gram::SpotLight>(m_LampLights[i]))  light->Color = color;
    }
    for (const auto& [entity, emission] : m_LampGlows)
        if (Gram::Material* material = m_World.Get<Gram::Material>(entity))
            material->Emission = kelvin > 0.0f ? blackbody * std::max({ emission.r, emission.g, emission.b }) : emission;
    m_SceneChanged = true;
}

// A material that glows only through its emission texture, one that loaded: a lamp's (CreateLampLights).
bool RayTracingScene::IsLampMaterial(const Gram::Material& material) const
{
    if (material.Lamp == 1 || material.Lamp == 3) return true;   // a bulb or a spotlight's lens the scene named (SceneSetup::LampBulbs, LampSpots)
    return material.EmissionTexture != 0 && material.EmissionTexture <= m_Textures.size() && m_Textures[material.EmissionTexture - 1].IsValid()
        && material.Emission == glm::vec3(0.0f);
}

// Every texture the scene's materials name (Task 5.12), in MeshStore::GetTextures' order: a material's index minus
// one is its place in m_Textures. Colours are sRGB (the GPU decodes them to linear when sampling); a mask or a bump
// map is data, read as it is. One that can't be read stays an invalid image in its place, so the indices hold.
void RayTracingScene::LoadTextures(Gram::VulkanDevice& device)
{
    const std::vector<std::filesystem::path>& paths = m_MeshStore.GetTextures();

    vk::SamplerCreateInfo samplerInfo
    {
        .magFilter     = vk::Filter::eLinear,
        .minFilter     = vk::Filter::eLinear,
        .mipmapMode    = vk::SamplerMipmapMode::eLinear,
        .addressModeU  = vk::SamplerAddressMode::eRepeat,
        .addressModeV  = vk::SamplerAddressMode::eRepeat,
        .addressModeW  = vk::SamplerAddressMode::eRepeat,
        .maxLod        = 0.0f,
    };

    vk::Device logical = static_cast<vk::Device>(device.GetLogicalDevice());
    auto sampler = logical.createSamplerUnique(samplerInfo);
    GramVulkanCheckVoid(sampler.result, "Textures: loading failed, no sampler created");
    m_TextureSampler = std::move(sampler.value);

    std::vector<bool> linear(paths.size(), false), specular(paths.size(), false), emission(paths.size(), false);
    for (const Gram::MeshStore::Material& material : m_MeshStore.GetMaterials())
    {
        if (material.AlphaTexture    != 0) linear[material.AlphaTexture    - 1] = true;
        if (material.BumpTexture     != 0) linear[material.BumpTexture     - 1] = true;
        if (material.NormalTexture   != 0) linear[material.NormalTexture   - 1] = true;
        if (material.SpecularTexture != 0) specular[material.SpecularTexture - 1] = true;
        if (material.EmissionTexture != 0) emission[material.EmissionTexture - 1] = true;
    }

    // A specular map (CryEngine's spec/gloss, Bistro's): its colour is the specular reflectance, F0 (sRGB; black for
    // most dielectrics, Bronze_01_spec's 207, 178, 126 a metal), its alpha a glossiness (1 - roughness; alpha is never
    // sRGB-decoded). Sponza's are grey with an opaque alpha: no gloss there, which m_GlossInAlpha remembers.
    m_GlossInAlpha.assign(paths.size(), 0);
    m_TextureMean.assign(paths.size(), glm::vec3(0.0f));   // an emission texture's mean colour, linear: its lamp's light (CreateLampLights)
    const auto load = [&](size_t i) -> Gram::VulkanImage
    {
        const vk::Format format = linear[i] ? vk::Format::eR8G8B8A8Unorm : vk::Format::eR8G8B8A8Srgb;
        if (!specular[i] && !emission[i]) return Gram::VulkanImage::Load(device, paths[i], format);

        std::optional<Gram::VulkanImage::BytePixels> image = Gram::VulkanImage::Read(paths[i]);
        if (!image) return Gram::VulkanImage::Load(device, paths[i], format);   // logs why, returns an invalid image
        const std::vector<uint8_t>& pixels = image->Pixels;
        if (emission[i])
        {
            const auto linearOf = [](uint8_t c) { const float v = c / 255.0f; return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
            std::array<float, 256> table {};
            for (int c = 0; c < 256; c++) table[c] = linearOf(static_cast<uint8_t>(c));
            glm::dvec3 sum(0.0);
            for (size_t p = 0; p < pixels.size(); p += 4) sum += glm::dvec3(table[pixels[p]], table[pixels[p + 1]], table[pixels[p + 2]]);
            m_TextureMean[i] = glm::vec3(sum / static_cast<double>(std::max<size_t>(pixels.size() / 4, 1)));
            return Gram::VulkanImage::Upload(device, *image, format);
        }
        bool opaque = true;
        for (size_t p = 3; p < pixels.size() && opaque; p += 4) opaque = pixels[p] == 255;
        m_GlossInAlpha[i] = opaque ? 0 : 1;
        return Gram::VulkanImage::Upload(device, *image, format);
    };

    m_Textures.clear();
    m_Textures.reserve(paths.size());
    uint64_t bytes = 0;
    for (size_t i = 0; i < paths.size(); i++)
    {
        m_Textures.push_back(load(i));
        if (!m_Textures.back().IsValid()) { GramWarning("texture {}: couldn't be loaded", paths[i].string()); continue; }

        const vk::Extent2D extent = m_Textures.back().GetExtent();
        bytes += 4ull * extent.width * extent.height;
    }
    if (!paths.empty()) GramInfo("{} textures, {:.1f} MB", paths.size(), bytes / 1048576.0);
}

// A static, device-local buffer holding `data` (one element when empty: Vulkan has no empty buffer), and the range its
// descriptor covers. `buildInput`: also what an acceleration structure is built from, reached by its address.
template <typename Element>
static Gram::VulkanBuffer CreateStatic(Gram::VulkanDevice& device, std::span<const Element> data, vk::DeviceSize& range, bool buildInput = false)
{
    const Element none {};
    const std::span<const Element> contents = data.empty() ? std::span<const Element>(&none, 1) : data;
    range = contents.size() * sizeof(Element);
    return (buildInput && device.HasRayQuery()) ? Gram::VulkanBuffer::Create<Gram::AccelerationStructureInput<Element>>(device, contents)
                                                : Gram::VulkanBuffer::Create<Gram::StaticStorageBuffer<Element>>(device, contents);
}

// This frame's work, once, before whichever ray tracer draws: the World packed (the trees rebuilt where it changed),
// the TLAS rebuilt when an instance moved, the outputs at the scene's size, the uniform, and this frame's buffers.
bool RayTracingScene::Record(vk::CommandBuffer, Gram::VulkanPass::Context ctx)
{
    // First, before this frame records anything: what the game changes between frames (another scene: Reload).
    if (m_OnFrameStart) m_OnFrameStart();

    GramCheck(m_OutputColor && m_OutputAlbedo && m_OutputNormal && m_OutputDepth && m_OutputMotion && m_OutputSpecular && m_Reservoir && m_Target, "RayTracingScene: at least one of the images were nullptr");

    // The meshes: packed the first time, and again, with their software trees, once a path that walks them is chosen.
    const bool softwareMeshes = m_PathIndex < m_Paths.size() && m_Paths[m_PathIndex].SoftwareMeshes;
    if (!m_SoftwareMeshes || (softwareMeshes && !*m_SoftwareMeshes)) PackGeometries(ctx.Device, softwareMeshes);

    if (PackScene()) m_SceneChanged = true;

    if (m_TlasDirty && ctx.Device.HasRayQuery()) BuildTlas(ctx.Device);

    // Before the ray tracers record: a resize recreates the images, which their base passes see as a new generation.
    // With DLSS Ray Reconstruction (Task 5.8) its render resolution, for the scene target's size, instead of the scale.
    const vk::Extent2D                target = m_Target->GetImage().GetExtent();
    const std::optional<vk::Extent2D> forced = m_RenderExtent ? m_RenderExtent(target) : std::nullopt;
    m_RenderExtentForced = forced.has_value();
    for (const std::shared_ptr<Gram::VulkanRenderTarget>& output : { m_OutputColor, m_OutputAlbedo, m_OutputNormal, m_OutputDepth, m_OutputMotion, m_OutputSpecular,
                                                                      m_Reservoir, m_ReservoirSurface, m_PrevReservoir, m_PrevReservoirSurface,
                                                                      m_SpatialReservoir, m_SpatialReservoirSurface, m_HitObject, m_HitInfo,
                                                                      m_GiSample, m_GiRadiance, m_GiSurface, m_PrevGiSample, m_PrevGiRadiance, m_PrevGiSurface })
    {
        if (forced) output->RequestExtent(*forced);
        else        output->RequestExtent(target, m_Quality.RenderScale);
        output->ApplyRequestedExtent();
    }

    UpdateParams();
    Upload(ctx.ActiveFrame.FrameIndex);
    return true;
}

// The whole of one image into another of the same format and size (the reservoirs and their history follow the same
// extent): a plain copy, leaving both in their transfer layouts; the next Record brings them back to eGeneral.
static void CopyImage(vk::CommandBuffer cmd, Gram::VulkanRenderTarget& source, Gram::VulkanRenderTarget& destination)
{
    Gram::VulkanImage& from = source.GetImage();
    Gram::VulkanImage& to   = destination.GetImage();
    from.Transition(cmd, vk::ImageLayout::eTransferSrcOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferRead);
    to  .Transition(cmd, vk::ImageLayout::eTransferDstOptimal, vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
    const vk::Extent2D extent = from.GetExtent();
    const vk::ImageCopy region {
        .srcSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .dstSubresource = { vk::ImageAspectFlagBits::eColor, 0, 0, 1 },
        .extent         = { extent.width, extent.height, 1 },
    };
    cmd.copyImage(from.GetHandle(), vk::ImageLayout::eTransferSrcOptimal, to.GetHandle(), vk::ImageLayout::eTransferDstOptimal, 1, &region);
}

// After the ray tracer's dispatch (Task 5.11): this frame's reservoirs become last frame's for the next one. Only when
// they were made (not under NEE): the history is then valid for the next frame's UpdateParams.
void RayTracingScene::CopyReservoirs(vk::CommandBuffer cmd)
{
    // ReSTIR GI's: GiTemporal's output (the temporal reuse's, not the spatial one's), whatever DI does.
    if (m_GiSampling != GiSampling::Off)
    {
        CopyImage(cmd, *m_GiSample,   *m_PrevGiSample);
        CopyImage(cmd, *m_GiRadiance, *m_PrevGiRadiance);
        CopyImage(cmd, *m_GiSurface,  *m_PrevGiSurface);
        m_GiValid = true;
    }

    if (m_LightSampling == LightSampling::Nee) return;
    // The reservoirs the shading used: after spatial reuse its output, else the pixel's own (Task 5.11 step 5).
    const bool spatial = m_LightSampling == LightSampling::Spatiotemporal;
    CopyImage(cmd, spatial ? *m_SpatialReservoir        : *m_Reservoir,        *m_PrevReservoir);
    CopyImage(cmd, spatial ? *m_SpatialReservoirSurface : *m_ReservoirSurface, *m_PrevReservoirSurface);
    m_ReservoirsValid = true;
}

void RayTracingScene::Upload(uint32_t frame)
{
    auto write = [frame]<typename Element>(std::array<Gram::VulkanBuffer, Gram::vkMaxFramesInFlight>& buffers, const std::vector<Element>& data)
    {
        if (!data.empty()) buffers[frame].template Map<Element, Gram::VulkanBuffer::Access::Write>().Write(data.data(), 0, data.size());
    };
    write(m_SphereBuffers,   m_Spheres);
    write(m_MaterialBuffers, m_Materials);
    write(m_LightBuffers,    m_Lights);
    write(m_InstanceBuffers, m_Instances);

    // The nodes only when the forest changed (this frame in flight's copy is older): the dragon's software BLAS is 7 MB.
    if (m_NodesUploaded[frame] != m_NodesVersion)
    {
        const std::span<const BVHNode> nodes = AsBVHNodes(m_Forest.GetNodes());
        if (!nodes.empty()) m_NodeBuffers[frame].Map<BVHNode, Gram::VulkanBuffer::Access::Write>().Write(nodes.data(), 0, nodes.size());
        m_NodesUploaded[frame] = m_NodesVersion;
    }
}

void RayTracingScene::AddPath(std::string key, std::string label, std::function<void(bool selected)> select, std::function<std::string()> describe, bool softwareMeshes)
{
    m_Paths.push_back(Path { .Key = std::move(key), .Label = std::move(label), .Select = std::move(select), .Describe = std::move(describe), .SoftwareMeshes = softwareMeshes });
}

bool RayTracingScene::SelectPath(std::string_view key)
{
    const auto found = std::ranges::find(m_Paths, key, &Path::Key);
    if (found == m_Paths.end()) return false;

    const size_t index = static_cast<size_t>(found - m_Paths.begin());
    if (index == m_PathIndex) return true;

    // Every other path stopped first, then this one started: two paths may share a pass (the compute kernel's
    // "compute" and "ray-query"), which must end up enabled.
    for (size_t other = 0; other < m_Paths.size(); other++)
    {
        if (other != index) m_Paths[other].Select(false);
    }
    m_Paths[index].Select(true);

    // The first choice, before any frame: packed now, as the constructor used to, so the first frames (and a capture's
    // noise) don't depend on how long it takes. A later one is packed by the next Record: no frame being recorded
    // must lose the buffers it already uses.
    if (!m_SoftwareMeshes) PackGeometries(m_Device, m_Paths[index].SoftwareMeshes);
    m_PathIndex    = index;
    m_SceneChanged = true;   // another way of drawing: the image starts over
    return true;
}

// The forest's nodes as the shader's BVHNode: the same 32 bytes, so uploaded as they are, without a copy.
static std::span<const BVHNode> AsBVHNodes(const std::vector<Gram::BVHTree::Node>& nodes)
{
    static_assert(sizeof(BVHNode) == sizeof(Gram::BVHTree::Node));
    static_assert(offsetof(BVHNode, Min)   == offsetof(Gram::BVHTree::Node, Min));
    static_assert(offsetof(BVHNode, First) == offsetof(Gram::BVHTree::Node, First));
    static_assert(offsetof(BVHNode, Max)   == offsetof(Gram::BVHTree::Node, Max));
    static_assert(offsetof(BVHNode, Count) == offsetof(Gram::BVHTree::Node, Count));
    static_assert(std::is_trivially_copyable_v<BVHNode> && std::is_trivially_copyable_v<Gram::BVHTree::Node>);

    return std::span(reinterpret_cast<const BVHNode*>(nodes.data()), nodes.size());
}

// Adds a tree over `items` to `forest`, named `what` (the forest times and validates it; logged here), returns its
// root and reorders `items` into its order: position i then holds what the tree's leaves call primitive i. A copy,
// not a swap in place: reading `items` while writing it would read elements already moved.
template <typename T, typename BoxOf, typename CentroidOf>
static uint32_t BuildTree(const char* what, Gram::BVHTree& forest, std::span<T> items, Gram::BVHTree::Strategy strategy, BoxOf boxOf, CentroidOf centroidOf)
{
    std::vector<Gram::BVHTree::Primitive> primitives;
    primitives.reserve(items.size());
    for (uint32_t index = 0; index < items.size(); index++)
    {
        primitives.push_back({ .Box = boxOf(items[index]), .Centroid = centroidOf(items[index]), .Index = index });
    }

    const uint32_t root = forest.Add(primitives, strategy, what);
    if (root == Gram::BVHTree::NoRoot) return root;   // nothing to build a tree over

    std::vector<T> ordered;
    ordered.reserve(primitives.size());
    for (const Gram::BVHTree::Primitive& p : primitives) ordered.push_back(items[p.Index]);
    std::copy(ordered.begin(), ordered.end(), items.begin());

    const Gram::BVHTree::Stats& stats = forest.GetTrees().back().TreeStats;
    GramInfo("{}: {} nodes, {} leaves, depth {}, fullest leaf {}", what, stats.Nodes, stats.Leaves, stats.MaxDepth, stats.MaxLeafSize);
    GramInfo("{}: built in {} ms", what, stats.BuildMs);
    if (!stats.Error.empty()) GramWarning("{}: invalid tree: {}", what, stats.Error);
    return root;
}

// Every MeshStore object as a geometry the GPU keeps: its vertices (object space) after the ones before it, its
// triangles as 3 absolute indices into them, and a GeometryData saying where they are. Uploaded once, device-local:
// nothing here moves; an object is placed in the world by its instance (m_Instances, every frame).
//
// `softwareMeshes`: also each geometry's software tree in m_Forest, for the compute kernel's walk. Building one
// reorders its geometry's primitives, which the hardware BLAS is built from (PrimitiveIndex() reads Primitives in
// the order it was given), so adding the trees later means packing everything again: the buffers, the BLASes, the
// forest and the TLAS, and every pass binding the buffers again (m_ResourceGeneration).
void RayTracingScene::PackGeometries(Gram::VulkanDevice& device, bool softwareMeshes)
{
    const auto start = std::chrono::steady_clock::now();

    // Packed before: the frames in flight may still read the buffers, the BLASes and the TLAS replaced here.
    if (m_SoftwareMeshes)
    {
        GramCheckVoid(static_cast<vk::Device>(device.GetLogicalDevice()).waitIdle() == vk::Result::eSuccess, "RayTracingScene: waiting for the device failed");
    }
    m_SoftwareMeshes = softwareMeshes;
    m_Forest.Truncate(0);
    m_Blases.clear();
    m_Tlas          = {};
    m_TlasInstances = {};
    m_PackedSpheres.clear();     // PackScene builds the spheres' tree and the TLAS again, after the new BLASes
    m_PackedInstances.clear();
    m_RebuildTree    = true;
    m_SceneChanged   = true;

    std::vector<VertexData>    vertices;
    std::vector<PrimitiveData> primitives;
    m_Geometries.clear();

    for (const Gram::MeshStore::Object& object : m_MeshStore.GetObjects())
    {
        const Gram::Geometry& geometry = object.Geometry;
        const uint32_t firstVertex     = static_cast<uint32_t>(vertices.size());
        const uint32_t firstPrimitive  = static_cast<uint32_t>(primitives.size());

        for (const Gram::Vertex& v : geometry.Vertices)
        {
            vertices.push_back(VertexData { .Position = v.Position, .Radius = v.Radius, .Normal = v.Normal, .Uv = v.UV });
        }

        // Only triangles come from a file: 3 indices per primitive, made absolute.
        for (size_t i = 0; i + 2 < geometry.Indices.size(); i += 3)
        {
            primitives.push_back(PrimitiveData {
                .Vertex0 = firstVertex + geometry.Indices[i + 0],
                .Vertex1 = firstVertex + geometry.Indices[i + 1],
                .Vertex2 = firstVertex + geometry.Indices[i + 2],
            });
        }

        m_Geometries.push_back(GeometryData {
            .Kind           = static_cast<uint32_t>(geometry.Kind),
            .Root           = BVHTree::NoRoot,   // Task 5.4: this geometry's BLAS, built here (see docs/wave-5-two-level-bvh.md)
            .FirstPrimitive = firstPrimitive,
            .PrimitiveCount = static_cast<uint32_t>(primitives.size()) - firstPrimitive,
            .BoundsMin      = geometry.Bounds.Min,
            .BoundsMax      = geometry.Bounds.Max,
        });
    }

    // One BLAS per geometry, in object space, before the upload: building one reorders its geometry's primitives.
    for (uint32_t i = 0; softwareMeshes && i < m_Geometries.size(); i++)
    {
        GeometryData& g = m_Geometries[i];
        const Gram::MeshStore::Object& object = m_MeshStore.GetObjects()[i];

        if (g.PrimitiveCount == 0) continue;
        const std::span<PrimitiveData> geometry = std::span(primitives).subspan(g.FirstPrimitive, g.PrimitiveCount);
        const std::string name = std::format("BLAS {}", object.Name);

        g.Root = BuildTree(
        name.c_str(), m_Forest, geometry, m_TreeStrategy,
        [&vertices](const PrimitiveData& primitive) -> Gram::AABBBox
        {
            glm::vec3 v1 = vertices[primitive.Vertex0].Position;
            glm::vec3 v2 = vertices[primitive.Vertex1].Position;
            glm::vec3 v3 = vertices[primitive.Vertex2].Position;
            glm::vec3 epsilon = glm::vec3(1e-4f);

            return Gram::AABBBox
            {
                .Min = glm::min(glm::min(v1, v2), v3) - epsilon,
                .Max = glm::max(glm::max(v1, v2), v3) + epsilon
            };
        },
        [&vertices](const PrimitiveData& primitive) -> glm::vec3
        {
            glm::vec3 v1 = vertices[primitive.Vertex0].Position;
            glm::vec3 v2 = vertices[primitive.Vertex1].Position;
            glm::vec3 v3 = vertices[primitive.Vertex2].Position;

            return (v1 + v2 + v3) / 3.0f;
        });
    }

    // After the BLASes: PackScene truncates the forest to this before rebuilding the trees that follow them.
    m_StaticNodeCount = static_cast<uint32_t>(m_Forest.Size());
    m_TlasStart       = m_StaticNodeCount;

    // The vertices are also what each geometry's hardware BLAS reads its corners from (Task 5.12 step 0), by address.
    m_VertexBuffer    = CreateStatic<VertexData>   (device, vertices,     m_VertexRange, /*buildInput*/ true);
    m_VertexCount     = static_cast<uint32_t>(vertices.size());
    // The BLASes' indices, for the build only (BuildBlases frees them once every BLAS is built): from the primitives
    // as they end up, after the software trees reordered them, so a BLAS's primitive i is Primitives[FirstPrimitive + i].
    std::vector<uint32_t> blasIndices;
    blasIndices.reserve(3 * primitives.size());
    for (const PrimitiveData& p : primitives) blasIndices.insert(blasIndices.end(), { p.Vertex0, p.Vertex1, p.Vertex2 });
    vk::DeviceSize blasIndexRange = 0;
    m_BlasIndexBuffer = device.HasRayQuery() ? CreateStatic<uint32_t>(device, blasIndices, blasIndexRange, /*buildInput*/ true) : Gram::VulkanBuffer();
    // A triangle's vertex indices, for TriangleHit (and the compute path's walk): no longer a build input (Task 5.12 step 0).
    m_PrimitiveBuffer = CreateStatic<PrimitiveData>(device, primitives,   m_PrimitiveRange);
    m_GeometryBuffer  = CreateStatic<GeometryData> (device, m_Geometries, m_GeometryRange);
    // A binary tree over N primitives has at most 2N - 1 nodes: every tree of the forest, at its largest. Without the
    // meshes' trees, only the spheres' and the TLAS's (the dragon's alone is 7 MB per frame in flight).
    uint64_t staticPrimitives = 0;
    if (softwareMeshes) for (const GeometryData& g : m_Geometries) staticPrimitives += g.PrimitiveCount;
    m_NodeCapacity = static_cast<uint32_t>(2 * (m_SphereCount + m_InstanceCount + staticPrimitives));
    m_NodeBuffers  = Gram::VulkanBuffer::Create<Gram::StorageBuffer<BVHNode>>(device, m_NodeCapacity);
    m_NodesUploaded = {};

    if (device.HasRayQuery()) BuildBlases(device);

    m_ResourceGeneration++;
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    GramInfo("RayTracingScene: {} geometries, {} vertices, {} primitives, {}, packed in {:.1f} ms", m_Geometries.size(), vertices.size(), primitives.size(),
             softwareMeshes ? "with their software trees" : "without software trees", ms);
}

// The GPU's copy of the scene, rebuilt from the World every frame: one material per sphere, in the
// same order, so sphere i's material is element i; then one per Mesh entity, which its instance points at.
// Returns whether it differs from the last frame's.
bool RayTracingScene::PackScene()
{
    std::vector<SphereData>   spheres;
    std::vector<MaterialData> materials;
    std::vector<InstanceData> instances;

    m_World.Each<Gram::Sphere>([&](Gram::ObjectID entity, Gram::Sphere& sphere)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || spheres.size() >= m_SphereCount) return;   // no material to rande; the buffer is full

        materials.push_back(ToMaterialData(*material, m_Textures, m_GlossInAlpha));
        spheres.push_back({
            .Position      = sphere.Center,
            .Radius        = sphere.Radius,
            .InnerRadius   = sphere.InnerRadius,
            .MaterialIndex = static_cast<uint32_t>(materials.size() - 1),
        });
    });

    // Each Mesh entity: its material after the spheres', and an instance of its geometry pointing at it.
    const std::vector<Gram::MeshStore::Object>& objects = m_MeshStore.GetObjects();
    bool full = false;   // a buffer ran out: what's left of the scene isn't drawn
    std::vector<LightData> areaLights;   // the emissive meshes' triangles (kind 2), appended after the other lights
    m_World.Each<Gram::Mesh>([&](Gram::ObjectID entity, Gram::Mesh& m)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || m.Object >= objects.size()) return;   // nothing to render it with, or no such object

        const Gram::Geometry& geometry = objects[m.Object].Geometry;
        if (materials.size() >= m_MaterialCount || instances.size() >= m_InstanceCount)
        {
            full = true;
            return;
        }

        // An emissive mesh is also a light: each of its triangles, sampled at every diffuse hit (the material says so,
        // so a ray that then hits it by chance doesn't add its emission a second time).
        const bool emissive = glm::any(glm::greaterThan(material->Emission, glm::vec3(0.0f))) && material->Lamp != 1 && material->Lamp != 3;   // a bulb, a lens: its light entity is its light
        materials.push_back(ToMaterialData(*material, m_Textures, m_GlossInAlpha));
        materials.back().Sampled = emissive ? 1u : 0u;

        const uint32_t materialIndex = static_cast<uint32_t>(materials.size() - 1);

        const glm::mat4 M = TransformMatrix(m_World.Get<Gram::Transform>(entity));

        // The mesh as an instance of its geometry: the TLAS's leaves. Only a geometry with triangles: one without
        // primitives (an "o" with no faces) has nothing to walk into.
        if (m_Geometries[m.Object].PrimitiveCount > 0)
        {
            instances.push_back(InstanceData { .ObjectToWorld = M, .WorldToObject = glm::inverse(M), .Geometry = m.Object, .Material = materialIndex });
        }

        // An emissive mesh's triangles are also lights, in the world: the only triangles the CPU still moves.
        if (!emissive) return;
        for (size_t index = 0; index + 2 < geometry.Indices.size(); index += 3)
        {
            const glm::vec3 v1 = M * glm::vec4(geometry.Vertices[geometry.Indices[index + 0]].Position, 1.0f);
            const glm::vec3 v2 = M * glm::vec4(geometry.Vertices[geometry.Indices[index + 1]].Position, 1.0f);
            const glm::vec3 v3 = M * glm::vec4(geometry.Vertices[geometry.Indices[index + 2]].Position, 1.0f);
            areaLights.push_back(LightData { .Kind = 2, .Radiance = material->Emission, .Position = v1, .Edge1 = v2 - v1, .Edge2 = v3 - v1 });
        }
    });

    if (full) GramWarning("RayTracingScene: the scene has more than {} meshes or {} materials, the rest isn't drawn", m_InstanceCount, m_MaterialCount);

    // Each DirectionalLight: kind 0 in the Lights buffer, everything the shader needs already worked out.
    // The sky's own sun (from_sky, made by CreateSkySunEntity) is as strong as the sky it came from, and turns the
    // sky with it: the sky's rotation is how far its azimuth moved from the HDR's, around +Y in the shader's mapping
    // (DirToSphericalUV's atan2(z, x), towards the sun). Its height changes only the light: the sky keeps the sun's
    // painted-over spot where the photograph had it.
    std::vector<LightData> lights;
    m_SkyRotation = 0.0f;
    m_World.Each<Gram::DirectionalLight>([&](Gram::ObjectID, Gram::DirectionalLight& light)
    {
        if (lights.size() >= m_LightCount || glm::dot(light.Direction, light.Direction) < 1e-12f) return;   // full; no direction to light along
        if (light.FromSky && !m_UseSkySun) return;
        const glm::vec3 direction = glm::normalize(light.Direction);
        if (light.FromSky && m_SkySun.Found)
        {
            const float azimuth  = std::atan2(-direction.z,         -direction.x);
            const float original = std::atan2(-m_SkySun.Direction.z, -m_SkySun.Direction.x);
            m_SkyRotation = azimuth - original;
        }
        lights.push_back(LightData {
            .Direction = direction,
            .Kind      = 0,
            .Radiance  = light.Color * light.Intensity * (light.FromSky ? m_SkyStrength : 1.0f),
            .CosAngle  = std::cos(glm::radians(std::clamp(light.Angle, 0.0f, 180.0f)) * 0.5f),   // the angle is the whole disc's: half of it from the centre
        });
    });

    // Each PointLight: kind 1. Blender's power (W) spreads over the whole sphere of directions: P / 4pi per steradian.
    m_World.Each<Gram::PointLight>([&](Gram::ObjectID, Gram::PointLight& light)
    {
        if (lights.size() >= m_LightCount) return;
        lights.push_back(LightData {
            .Kind      = 1,
            .Radiance  = light.Color * light.Power / (4.0f * std::numbers::pi_v<float>),
            .Position  = light.Position,
            .Radius    = std::max(light.Radius, 0.0f),
        });
    });

    // Each SpotLight: kind 3, a point light whose light fills a cone (Blender's Spot: the same power over the whole
    // sphere, the cone letting a part of it through; its edge softened over (1 - cos) * Blend, as Cycles does).
    m_World.Each<Gram::SpotLight>([&](Gram::ObjectID, Gram::SpotLight& light)
    {
        if (lights.size() >= m_LightCount || glm::dot(light.Direction, light.Direction) < 1e-12f) return;
        const float cosAngle = std::cos(glm::radians(std::clamp(light.SpotSize, 0.0f, 180.0f)) * 0.5f);
        lights.push_back(LightData {
            .Direction  = glm::normalize(light.Direction),
            .Kind       = 3,
            .Radiance   = light.Color * light.Power / (4.0f * std::numbers::pi_v<float>),
            .CosAngle   = cosAngle,
            .Position   = light.Position,
            .Radius     = std::max(light.Radius, 0.0f),
            .SpotSmooth = (1.0f - cosAngle) * std::clamp(light.Blend, 0.0f, 1.0f),
        });
    });

    // The area lights after the others, each with its share of their power (emission's luminance times area): the
    // shader picks one with a random number against the running sum (Cdf), and multiplies what it brings by its
    // area over that probability (Weight), so a brighter or bigger triangle is asked more often, not counted more.
    const uint32_t areaFirst = static_cast<uint32_t>(lights.size());
    {
        const auto power = [](const LightData& l)
        {
            const float area = 0.5f * glm::length(glm::cross(l.Edge1, l.Edge2));
            return glm::dot(l.Radiance, glm::vec3(0.2126f, 0.7152f, 0.0722f)) * area;
        };
        std::erase_if(areaLights, [&](const LightData& l) { return !(power(l) > 0.0f); });   // degenerate triangles
        if (areaLights.size() > m_LightCount - lights.size())
        {
            GramWarning("RayTracingScene: {} emissive triangles, only {} fit as lights", areaLights.size(), m_LightCount - lights.size());
            areaLights.resize(m_LightCount - lights.size());
        }
        double total = 0.0;
        for (const LightData& l : areaLights) total += power(l);
        double running = 0.0;
        for (LightData& l : areaLights)
        {
            const double p = power(l) / total;
            running  += p;
            l.Cdf     = static_cast<float>(running);
            l.Weight  = static_cast<float>(0.5 * glm::length(glm::cross(l.Edge1, l.Edge2)) / p);
        }
        if (!areaLights.empty()) areaLights.back().Cdf = 1.0f;   // whatever the rounding: the last one catches every number
        m_AreaLightPower = static_cast<float>(total);
        lights.insert(lights.end(), areaLights.begin(), areaLights.end());
    }
    m_AreaLightFirst = areaFirst;
    m_AreaLightCount = static_cast<uint32_t>(lights.size()) - areaFirst;

    auto differs = [](const auto& a, const auto& b)
    {
        return a.size() != b.size() || std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) != 0;
    };
    // Compared with the last frame's array as it came from the World, not with m_Spheres: building the tree
    // reorders the spheres, so a scene that didn't move would look changed every frame.
    const bool spheresChanged   = differs(spheres,   m_PackedSpheres);
    const bool instancesChanged = differs(instances, m_PackedInstances);
    const bool materialsChanged = differs(materials, m_Materials);
    const bool lightsChanged    = differs(lights,    m_Lights);
    const bool rebuild          = std::exchange(m_RebuildTree, false);   // the Build combo: the spheres' tree and the TLAS, read once

    // Where each sphere and instance was one frame ago, for the motion vectors (Task 5.6): its own last frame, found
    // by its place in the World's order, since nothing is reordered yet; a list that grew or shrank has no last frame,
    // so previous = current. The packed copies keep the prev_* fields zero, so the comparisons above only see motion.
    const std::vector<SphereData>   lastSpheres   = std::exchange(m_PackedSpheres,   spheres);
    const std::vector<InstanceData> lastInstances = std::exchange(m_PackedInstances, instances);
    for (size_t i = 0; i < spheres.size(); i++)
    {
        spheres[i].PrevPosition = lastSpheres.size() == spheres.size() ? lastSpheres[i].Position : spheres[i].Position;
    }
    for (size_t i = 0; i < instances.size(); i++)
    {
        const bool same = lastInstances.size() == instances.size() && lastInstances[i].Geometry == instances[i].Geometry;
        instances[i].PrevObjectToWorld = same ? lastInstances[i].ObjectToWorld : instances[i].ObjectToWorld;
    }
    // Unchanged, the uploaded arrays stay as they are: still holding the last motion, which is over. Nothing moved
    // since, so previous = current.
    if (!spheresChanged)   for (SphereData&   s : m_Spheres)   s.PrevPosition      = s.Position;
    if (!instancesChanged) for (InstanceData& i : m_Instances) i.PrevObjectToWorld = i.ObjectToWorld;

    // The forest after the BLASes (built once): the spheres' tree, then the TLAS, the one that changes most often.
    // Rebuilding a tree drops it and everything after it, so a new sphere tree means a new TLAS too.
    const bool rebuildSpheres = spheresChanged || rebuild;
    const bool rebuildTlas    = instancesChanged || rebuildSpheres;

    if (rebuildSpheres)
    {
        m_Forest.Truncate(m_StaticNodeCount);   // the old sphere tree, and the TLAS after it

        // Huge spheres (the ground) go first and stay out of the tree: one of them would make every box on its
        // way down as big as itself, and nearly every ray would enter them all. They're tested one by one.
        constexpr float largeRadius = 10.0f;
        auto largeSpheres   = std::partition(spheres.begin(), spheres.end(), [&](const SphereData& s) { return s.Radius > largeRadius; });
        m_LargeSpheresCount = static_cast<uint32_t>(largeSpheres - spheres.begin());

        // The tree's indices start after the large ones, which stay first, untouched.
        m_SphereRoot = BuildTree("spheres", m_Forest, std::span(spheres).subspan(m_LargeSpheresCount), m_TreeStrategy,
            [](const SphereData& s) { return Gram::AABBBox { .Min = s.Position - s.Radius, .Max = s.Position + s.Radius }; },
            [](const SphereData& s) { return s.Position; });

        m_Spheres   = std::move(spheres);   // only together with the tree: its leaves point at them in its order
        m_TlasStart = static_cast<uint32_t>(m_Forest.Size());   // the TLAS follows the spheres' tree
    }

    if (rebuildTlas)
    {
        // An instance's box in the world: its geometry's object-space box, all 8 corners transformed (a rotation
        // moves min and max anywhere), then their min and max.
        auto boxOf = [&geometries = m_Geometries](const InstanceData& instance) -> Gram::AABBBox
        {
            const GeometryData& g = geometries[instance.Geometry];
            Gram::AABBBox box = Gram::AABBBox::EmptyBox();

            for (int corner = 0; corner < 8; corner++)
            {
                const glm::vec3 local(
                    corner & 1 ? g.BoundsMax.x : g.BoundsMin.x,
                    corner & 2 ? g.BoundsMax.y : g.BoundsMin.y,
                    corner & 4 ? g.BoundsMax.z : g.BoundsMin.z
                );

                box = box.Grow(glm::vec3(instance.ObjectToWorld * glm::vec4(local, 1.0f)));
            }
            
            return box;
        };

        auto centroidOf = [&boxOf](const InstanceData& instance) -> glm::vec3
        {
            return boxOf(instance).Center();
        };

        // The forest's TLAS only for the meshes' walk; the hardware's (BuildTlas) doesn't care about the order.
        m_Forest.Truncate(m_TlasStart);
        m_TlasDirty = true;
        m_TlasRoot  = m_SoftwareMeshes.value_or(false) ? BuildTree("TLAS", m_Forest, std::span(instances), m_TreeStrategy, boxOf, centroidOf) : BVHTree::NoRoot;
        m_Instances = std::move(instances);   // as for the spheres: in the tree's order only now
    }

    if (rebuildSpheres || rebuildTlas) m_NodesVersion++;

    if (lightsChanged) m_Lights = std::move(lights);

    if (materialsChanged)   // never reordered: each sphere and instance carries its material's index
    {
        m_Materials = std::move(materials);
    }

    return spheresChanged || instancesChanged || materialsChanged || lightsChanged;
}

// The radical inverse of `index` in `base`: its digits mirrored behind the point. Successive indexes fill [0, 1)
// evenly, each new one in the largest gap left (a Halton sequence: one base per axis, 2 and 3).
static float Halton(uint32_t index, uint32_t base)
{
    float fraction = 1.0f;
    float result   = 0.0f;
    while (index > 0)
    {
        fraction /= static_cast<float>(base);
        result   += fraction * static_cast<float>(index % base);
        index    /= base;
    }
    return result;
}

// The camera and the settings, once per frame: what every ray tracer's uniform holds (CopyParams). The compute
// kernel's own fields (the BVH switch, the heat map) get their defaults here; that pass sets them after the copy.
void RayTracingScene::UpdateParams()
{
    // The image's own size, not the swapchain's: the ray tracer fills the target, whatever the window.
    const vk::Extent2D extent = m_OutputColor->GetImage().GetExtent();

    glm::vec3 position = { -12.0f, 6.5f, 12.5f };
    float     yaw      = glm::radians( 47.5f);
    float     pitch    = glm::radians(-17.5f);
    float     fovy     = glm::radians( 23.0f);
    float     fstop    = 01.8f;
    float     bokeh    = 01.0f;
    float     focus    = 12.5f;

    auto differs = [](const auto& a, const auto& b)
    {
        return sizeof(a) == sizeof(b) && std::memcmp(&a, &b, sizeof(a)) != 0;
    };

    m_World.Each<Gram::Camera>([&](Gram::ObjectID entity, const Gram::Camera& camera)
    {
        if (const Gram::Transform* cameraTransform = m_World.Get<Gram::Transform>(entity))
        {
            position = cameraTransform->Position;
            yaw      = glm::radians(cameraTransform->Rotation.y);
            pitch    = glm::radians(cameraTransform->Rotation.x);
            fovy     = glm::radians(camera.FovY);
            fstop    = camera.FStop;
            bokeh    = camera.BokehScale;
            focus    = camera.FocusDistance;
            
            m_SceneChanged |= differs(m_Camera, camera) || differs(m_CameraTransform, *cameraTransform);

            if (m_SceneChanged)
            { 
                m_Camera = camera;
                m_CameraTransform = *cameraTransform;
            }
        }
    });

    const glm::vec3 forward = glm::normalize(glm::vec3(std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw)));
    const glm::vec3 right   = glm::normalize(glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f)));   // lumea are Y în sus
    const glm::vec3 up      = glm::cross(right, forward);

    // The camera as the last frame drew it (Task 5.6), then this one for the next frame. The first frame has none:
    // it was where it is.
    const CameraVectors camera { .Position = position, .Right = right, .Up = up, .Forward = forward };
    const CameraVectors last   = m_LastCamera.value_or(camera);
    m_LastCamera = camera;

    // One unit = 1 m. The focal length a full-frame camera (a 24 mm tall sensor) needs for this FOV, and
    // the lens's radius at this f-stop: N = focal length / aperture diameter, so radius = f / (2N).
    constexpr float sensorHeight = 0.024f;
    const     float tanHalfFovY  = std::tan(fovy * 0.5f);
    const     float focalLength  = (sensorHeight * 0.5f) / tanHalfFovY;
    // With the post-process depth of field, the ray tracer stays a pinhole: everything sharp, blurred afterwards. Not
    // under DLSS RR: its chain has no DepthOfField pass, so the lens blurs here and RR denoises it.
    const     float lensRadius   = UsesPostProcessDoF() ? 0.0f : focalLength / (2.0f * fstop) * bokeh;

    // The accumulation starts over with a changed scene or new outputs (a resize, a render scale): their old content is gone.
    const bool     restart           = std::exchange(m_SceneChanged, false) || m_OutputGeneration != m_OutputColor->GetGeneration();
    m_OutputGeneration               = m_OutputColor->GetGeneration();
    m_Changed                        = restart;
    const uint32_t accumulatedFrames = m_Accumulation ? m_Accumulation(restart) : 0u;

    // ReSTIR DI's history (Task 5.11): last frame's reservoirs are usable only if last frame copied them (CopyReservoirs),
    // at this size, for the same lights (a light's index is what a reservoir keeps) and in the same mode. A camera move
    // keeps them: following the point through the motion vectors is the shader's.
    const uint32_t lightCount = static_cast<uint32_t>(m_Lights.size());
    const bool     restirReset = !m_ReservoirsValid || m_ReservoirGeneration != m_Reservoir->GetGeneration()
                              || m_ReservoirLights != lightCount || m_ReservoirMode != m_LightSampling;
    m_ReservoirGeneration = m_Reservoir->GetGeneration();
    m_ReservoirLights     = lightCount;
    m_ReservoirMode       = m_LightSampling;
    m_ReservoirsValid     = false;   // until this frame's are copied

    // ReSTIR GI's history: the same, for its own images and mode. A scene reload empties it too (Reload).
    const bool giReset = !m_GiValid || m_GiGeneration != m_GiSample->GetGeneration() || m_GiMode != m_GiSampling;
    m_GiGeneration = m_GiSample->GetGeneration();
    m_GiMode       = m_GiSampling;
    m_GiValid      = false;   // until this frame's are copied

    // One sample position per frame for the whole image (Task 5.8): DLSS Ray Reconstruction is told where it sampled.
    // Halton(2, 3) over 32 frames, from index 1 (index 0 is the pixel's corner), centred on the pixel.
    const uint32_t  phase  = m_FrameCounter % 32u + 1u;
    const glm::vec2 jitter = m_FixedJitter ? glm::vec2(Halton(phase, 2) - 0.5f, Halton(phase, 3) - 0.5f) : glm::vec2(0.0f);

    m_Params = RayTracingParams
    {
        .Position            = position, .TanHalfFovY  = tanHalfFovY,
        .Right               = right,                                                                .Aspect       = static_cast<float>(extent.width) / static_cast<float>(extent.height),
        .Up                  = up,                                                                   .SphereCount  = static_cast<uint32_t>(m_Spheres.size()),
        .Forward             = forward,                                                              .FrameIndex   = m_FrameCounter++,
        .Samples             = m_Quality.Samples,                                                    .SampleScale  = 1.0f / static_cast<float>(m_Quality.Samples),
        .MaxBounces          = m_CameraControls.MaxBounces,                                          .LensRadius   = lensRadius,
        .FocusDistance       = focus,
        .NodeCount           = static_cast<uint32_t>(m_Forest.Size()),   // every tree of the forest
        .UseBvh              = 1u,                  // the compute kernel's own, from here to SphereThreshold: set by that pass
        .LargeCount          = m_LargeSpheresCount,
        .DebugView           = 0u,
        .DebugWholePath      = 0u,
        .BoxThreshold        = 64u,
        .SphereThreshold     = 16u,
        .LightCount          = static_cast<uint32_t>(m_Lights.size()),
        .SkyStrength         = m_SkyStrength,
        .SkyRotation         = m_SkyRotation,
        .AccumulatedFrames   = accumulatedFrames,
        .DiffuseBounces      = m_CameraControls.DiffuseBounces,
        .GlossyBounces       = m_CameraControls.GlossyBounces,
        .TransmissionBounces = m_CameraControls.TransmissionBounces,
        .Caustics            = m_CameraControls.Caustics ? 1u : 0u,
        .AreaLightFirst      = m_AreaLightFirst,
        .AreaLightCount      = m_AreaLightCount,
        .AreaLightPower      = m_AreaLightPower,
        .MarkNonFinite       = m_MarkNonFinite ? 1u : 0u,
        .SphereRoot          = m_SphereRoot,
        .TlasRoot            = m_TlasRoot,
        .InstanceCount       = static_cast<uint32_t>(m_Instances.size()),
        .GeometryCount       = static_cast<uint32_t>(m_Geometries.size()),
        .PrevPosition        = last.Position,
        .PrevRight           = last.Right,
        .PrevUp              = last.Up,
        .PrevForward         = last.Forward,
        .Guides              = m_DlssGuides ? 1u : 0u,
        .FixedJitter         = m_FixedJitter ? 1u : 0u,
        .Jitter              = jitter,
        .ShowGuide           = m_ShowGuide,
        .Roulette            = m_CameraControls.RussianRoulette ? 1u : 0u,
        .RouletteStart       = m_CameraControls.RouletteStart,
        .LightSampling       = static_cast<uint32_t>(m_LightSampling),
        .RestirCandidates    = m_RestirCandidates,
        .RestirMaxHistory    = m_RestirMaxHistory,
        .RestirReset         = restirReset ? 1u : 0u,
        .RestirVisibility    = m_RestirVisibility ? 1u : 0u,
        .RestirBoiling       = m_RestirBoiling,
        .RestirSpatialCount  = m_RestirSpatialCount,
        .RestirSpatialRadius = m_RestirSpatialRadius,
        .IndirectClamp       = m_IndirectClamp,
        .GiSampling          = static_cast<uint32_t>(m_GiSampling),
        .GiReset             = giReset ? 1u : 0u,
        .GiMaxHistory        = m_GiMaxHistory,
        .GiSpatialCount      = m_GiSpatialCount,
        .GiSpatialRadius     = m_GiSpatialRadius,
    };
}

// What actually ran, not what's ticked: FSR 1 only runs below 100% (UsesFsr), the resolution is the output's own.
void RayTracingScene::AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const
{
    auto add = [&settings](std::string key, std::string value) { settings.push_back({ std::move(key), std::move(value) }); };
    const vk::Extent2D extent = m_OutputColor ? m_OutputColor->GetImage().GetExtent() : vk::Extent2D {};

    if (m_PathIndex < m_Paths.size()) add("ray_tracing_path", m_Paths[m_PathIndex].Describe());   // what the chosen ray tracer actually ran
    add("ray_tracer_resolution", std::format("{}x{}", extent.width, extent.height));
    add("render_scale",          m_RenderExtentForced ? std::string("DLSS Ray Reconstruction's") : std::format("{:.0f}%", m_Quality.RenderScale * 100.0f));
    add("fsr",                   UsesFsr() ? std::format("on, sharpening {:.2f}", m_Quality.Sharpening) : "off");
    constexpr std::array curves { "none", "Reinhard", "ACES", "AgX" };
    add("tone_mapping",          std::format("{}, exposure {:+.1f} EV, contrast {:.2f}, saturation {:.2f}", curves[static_cast<uint32_t>(m_ToneMapping.Curve)], m_ToneMapping.Exposure, m_ToneMapping.Contrast, m_ToneMapping.Saturation));
    add("samples_per_frame",     std::to_string(m_Quality.Samples));
    add("max_bounces",           std::format("{} (diffuse {}, glossy {}, transmission {})", m_CameraControls.MaxBounces, m_CameraControls.DiffuseBounces, m_CameraControls.GlossyBounces, m_CameraControls.TransmissionBounces));
    add("caustics",                  m_CameraControls.Caustics ? "on" : "off");
    add("russian_roulette",      m_CameraControls.RussianRoulette ? std::format("from bounce {}", m_CameraControls.RouletteStart) : std::string("off"));
    constexpr std::array samplings { "NEE", "RIS", "RIS + temporal", "RIS + temporal + spatial" };
    add("light_sampling",        m_LightSampling == LightSampling::Nee ? std::string("NEE")
                                 : std::format("{}, {} candidates{}", samplings[static_cast<uint32_t>(m_LightSampling)], m_RestirCandidates,
                                               (m_RestirVisibility ? std::string(", initial visibility") : std::string())
                                             + (m_RestirBoiling > 0.0f ? std::format(", boiling filter {:.2f}", m_RestirBoiling) : std::string())
                                             + (m_LightSampling >= LightSampling::Temporal ? std::format(", history {}x", m_RestirMaxHistory) : std::string())
                                             + (m_LightSampling == LightSampling::Spatiotemporal ? std::format(", {} neighbours within {:.0f} px", m_RestirSpatialCount, m_RestirSpatialRadius) : std::string())));
    add("indirect_clamp",        m_IndirectClamp > 0.0f ? std::format("{:.1f}", m_IndirectClamp) : std::string("off"));
    constexpr std::array giModes { "off", "ReSTIR GI, no reuse", "ReSTIR GI + temporal", "ReSTIR GI + temporal + spatial" };
    add("global_illumination",   std::format("{}{}{}", giModes[static_cast<uint32_t>(m_GiSampling)],
                                             m_GiSampling >= GiSampling::Temporal ? std::format(", history {}", m_GiMaxHistory) : std::string(),
                                             m_GiSampling == GiSampling::Spatiotemporal ? std::format(", {} neighbours within {:.0f} px", m_GiSpatialCount, m_GiSpatialRadius) : std::string()));
    if (m_MarkNonFinite) add("mark_non_finite", "on");   // magenta pixels in the capture: not an image to compare
    add("depth_of_field",        UsesPostProcessDoF() ? "post-process" : "lens");
    add("spheres",               std::to_string(m_Spheres.size()));
    uint64_t triangles = 0;   // every instance's: what the rays can hit, a mesh drawn twice counted twice
    for (const InstanceData& instance : m_Instances) triangles += m_Geometries[instance.Geometry].PrimitiveCount;
    add("triangles",             std::to_string(triangles));
    add("lights",                std::to_string(m_Lights.size()));
    add("sky_strength",          std::format("{:.2f}", m_SkyStrength));
    add("sky_sun",               m_SkySun.Found ? (m_UseSkySun ? "on" : "off") : "none");
    add("bvh",                   m_TreeStrategy == BVHTree::Strategy::Sah ? "SAH" : "Midpoint");
    const BVHTree::Stats forest = m_Forest.GetStats();
    add("bvh_forest",            std::format("{} trees, {} nodes, depth {}, fullest leaf {}, {}", forest.Trees, forest.Nodes, forest.MaxDepth, forest.MaxLeafSize, forest.Error.empty() ? "valid" : "invalid"));
}

void RayTracingScene::BuildBlases(Gram::VulkanDevice &device)
{
    vk::Device logical = static_cast<vk::Device>(device.GetLogicalDevice());

    const vk::detail::DispatchLoaderDynamic &dispatch = device.GetDispatch();

    vk::QueryPoolCreateInfo queryPoolInfo
    {
        .queryType  = vk::QueryType::eAccelerationStructureCompactedSizeKHR,
        .queryCount = 1
    };

    auto pool = logical.createQueryPoolUnique(queryPoolInfo, nullptr, dispatch);
    GramCheckVoid(pool.result == vk::Result::eSuccess, "BLAS: query pool creation for compaction failed ({})", vk::to_string(pool.result));

    // Triangles
    for (uint32_t index = 0; index < m_Geometries.size(); index++)
    {
        const GeometryData& g = m_Geometries[index];
        if (g.PrimitiveCount == 0) { m_Blases.emplace_back(); continue; }

        vk::AccelerationStructureGeometryKHR asGeometry
        {
            .geometryType  = vk::GeometryTypeKHR::eTriangles,
            .geometry      = {
                .triangles = {
                    .vertexFormat = vk::Format::eR32G32B32Sfloat,
                    .vertexData   = { .deviceAddress = m_VertexBuffer.GetDeviceAddress() },
                    .vertexStride = sizeof(VertexData),
                    .maxVertex    = m_VertexCount - 1,
                    .indexType    = vk::IndexType::eUint32,
                    .indexData    = m_BlasIndexBuffer.GetDeviceAddress() + g.FirstPrimitive * 3 * sizeof(uint32_t)
                }
            },
            .flags = vk::GeometryFlagBitsKHR::eOpaque
        };

        vk::AccelerationStructureBuildGeometryInfoKHR asBuildGeometryInfo
        {
            .type          = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags         = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace | vk::BuildAccelerationStructureFlagBitsKHR::eAllowCompaction,
            .mode          = vk::BuildAccelerationStructureModeKHR::eBuild,
            .geometryCount = 1,
            .pGeometries   = &asGeometry
        };

        const vk::AccelerationStructureBuildSizesInfoKHR sizes = logical.getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice, asBuildGeometryInfo, g.PrimitiveCount, dispatch);
        Gram::VulkanAccelerationStructure blas = Gram::VulkanAccelerationStructure::Create(device, vk::AccelerationStructureTypeKHR::eBottomLevel, sizes.accelerationStructureSize);
        GramCheckVoid(blas.IsValid(), "{}: {} triangles, BLAS invalid", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount);

        Gram::VulkanBuffer scratch = Gram::VulkanBuffer::Create(device, sizes.buildScratchSize + device.GetRayTracingProperties().ScratchOffsetAlignment, vk::MemoryPropertyFlagBits::eDeviceLocal, Gram::vkScratchBufferUsage);

        asBuildGeometryInfo.dstAccelerationStructure  = blas.Get();
        asBuildGeometryInfo.scratchData.deviceAddress = (scratch.GetDeviceAddress() + device.GetRayTracingProperties().ScratchOffsetAlignment - 1) & ~(device.GetRayTracingProperties().ScratchOffsetAlignment - 1);
    
        vk::AccelerationStructureBuildRangeInfoKHR asBuildRangeInfo
        {
            .primitiveCount = g.PrimitiveCount
        };

        const vk::AccelerationStructureBuildRangeInfoKHR* ranges = &asBuildRangeInfo;
        const vk::Result built = device.Submit([&](vk::CommandBuffer cmd)
        {
            cmd.buildAccelerationStructuresKHR(1, &asBuildGeometryInfo, &ranges, dispatch);
            cmd.pipelineBarrier(
                vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                vk::PipelineStageFlagBits::eAccelerationStructureBuildKHR,
                {},
                vk::MemoryBarrier {
                    .srcAccessMask = vk::AccessFlagBits::eAccelerationStructureWriteKHR,
                    .dstAccessMask = vk::AccessFlagBits::eAccelerationStructureReadKHR,
                },
                nullptr, // Buffer Memory Barrier
                nullptr, // Image Memory Barrier
                dispatch
            );
            cmd.resetQueryPool(*pool.value, 0, 1);
            cmd.writeAccelerationStructuresPropertiesKHR(blas.Get(), vk::QueryType::eAccelerationStructureCompactedSizeKHR, *pool.value, 0, dispatch);
            return vk::Result::eSuccess;
        });

        GramCheckVoid(built == vk::Result::eSuccess, "{}: {} triangles, the BLAS build failed ({})", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, vk::to_string(built));
        
        vk::DeviceSize compactedSize  = 0;
        const vk::Result queryResults = logical.getQueryPoolResults(*pool.value, 0, 1, sizeof(vk::DeviceSize), &compactedSize, /*stride: */ sizeof(vk::DeviceSize), vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
        GramCheckVoid(queryResults == vk::Result::eSuccess, "{}: {} triangles, the BLAS query failed ({})", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, vk::to_string(queryResults));
        GramInfo("{}: {} triangles, BLAS {:.2f} MB, scratch {:.2f} MB, compacted {:.2f} MB", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, sizes.accelerationStructureSize / 1048576.0, sizes.buildScratchSize / 1048576.0, compactedSize / 1048576.0);
        
        Gram::VulkanAccelerationStructure compact = Gram::VulkanAccelerationStructure::Create(device, vk::AccelerationStructureTypeKHR::eBottomLevel, compactedSize);
        GramCheckVoid(compact.IsValid(), "{}: {} triangles, invalid BLAS compact buffer", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount);

        const vk::Result copy = device.Submit([&](vk::CommandBuffer cmd)
        {
            cmd.copyAccelerationStructureKHR(vk::CopyAccelerationStructureInfoKHR {
                .src = blas.Get(),
                .dst = compact.Get(),
                .mode = vk::CopyAccelerationStructureModeKHR::eCompact
            }, dispatch);

            return vk::Result::eSuccess;
        });

        GramCheckVoid(copy == vk::Result::eSuccess, "{}: {} triangles, the BLAS compaction failed ({})", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, vk::to_string(copy));
        m_Blases.push_back(std::move(compact));
    }

    m_BlasIndexBuffer = {};
}

void RayTracingScene::BuildTlas(Gram::VulkanDevice &device)
{
    auto mat = [](glm::mat4 M) -> vk::TransformMatrixKHR
    {
        vk::TransformMatrixKHR transform;
        for (uint32_t r = 0; r < 3; r++)
        {
            for (uint32_t c = 0; c < 4; c++)
            {
                transform.matrix[r][c] = M[c][r];
            }
        }
        return transform;
    };

    vk::Device logical = static_cast<vk::Device>(device.GetLogicalDevice());

    const vk::detail::DispatchLoaderDynamic &dispatch = device.GetDispatch();

    m_TlasDirty = false;   // built now, or nothing to build: either way not again until the instances change

    // The old TLAS and its instances are destroyed below, and every frame's set is rewritten: the frame still in
    // flight may be reading them (the ray query variant traces against it). Waiting for the queue first is the
    // simplest correct thing; a rebuild inside the frame's command buffer (step 2.4) will remove this stall.
    GramCheckVoid(logical.waitIdle() == vk::Result::eSuccess, "TLAS: waiting for the device failed");

    // The lamps' lights, to find their housings (g_HousingSize).
    std::vector<glm::vec4> lampSpheres;
    for (Gram::ObjectID lamp : m_LampLights)
    {
        if (const Gram::PointLight* light = m_World.Get<Gram::PointLight>(lamp)) lampSpheres.emplace_back(light->Position, light->Radius);
        else if (const Gram::SpotLight* spot = m_World.Get<Gram::SpotLight>(lamp)) lampSpheres.emplace_back(spot->Position, spot->Radius);
    }
    auto housesLamp = [&](const InstanceData& instance)
    {
        if (lampSpheres.empty()) return false;
        const GeometryData& geometry = m_Geometries[instance.Geometry];
        Gram::AABBBox world = Gram::AABBBox::EmptyBox();
        for (int corner = 0; corner < 8; corner++)
        {
            const glm::vec3 local((corner & 1) ? geometry.BoundsMax.x : geometry.BoundsMin.x, (corner & 2) ? geometry.BoundsMax.y : geometry.BoundsMin.y,
                                  (corner & 4) ? geometry.BoundsMax.z : geometry.BoundsMin.z);
            world = world.Grow(glm::vec3(instance.ObjectToWorld * glm::vec4(local, 1.0f)));
        }
        const glm::vec3 size = world.Max - world.Min;
        if (std::max({ size.x, size.y, size.z }) > g_HousingSize) return false;
        for (const glm::vec4& lamp : lampSpheres)
        {
            const glm::vec3 reach(g_HousingReach * lamp.w);
            if (glm::all(glm::greaterThanEqual(glm::vec3(lamp), world.Min - reach)) && glm::all(glm::lessThanEqual(glm::vec3(lamp), world.Max + reach)))
                return true;
        }
        return false;
    };
    size_t housings = 0;

    std::vector<vk::AccelerationStructureInstanceKHR> instancesVector;
    for (uint32_t index = 0; index < m_Instances.size(); index++)
    {
        // An empty geometry has no BLAS (address 0): its instance is left out. The custom index stays the position
        // in m_Instances, so the ones that remain still find their data.
        if (!m_Blases[m_Instances[index].Geometry].IsValid()) continue;

        const MaterialData& material = m_Materials[m_Instances[index].Material];
        vk::GeometryInstanceFlagsKHR flags = vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable
                                           | (material.AlphaTexture != 0 
                                           ? vk::GeometryInstanceFlagBitsKHR::eForceNoOpaque
                                           : vk::GeometryInstanceFlagBitsKHR::eForceOpaque)
                                           ;

        bool lamp = IsLamp(material);
        if (!lamp && housesLamp(m_Instances[index])) { lamp = true; housings++; }

        instancesVector.push_back({
            .transform                              = mat(m_Instances[index].ObjectToWorld),
            .instanceCustomIndex                    = index,
            .mask                                   = lamp ? g_LampMask : g_SolidMask,
            .instanceShaderBindingTableRecordOffset = 0,
            .flags                                  = static_cast<VkGeometryInstanceFlagsKHR>(flags),
            .accelerationStructureReference         = m_Blases[m_Instances[index].Geometry].GetDeviceAddress()
        });
    }
    static size_t s_LoggedHousings = SIZE_MAX;
    if (housings != s_LoggedHousings) { GramInfo("TLAS: {} lamp housings left out of shadow rays", housings); s_LoggedHousings = housings; }

    // A scene without meshes (book, furnace) still gets a TLAS, an empty one (0 instances, which Vulkan allows): the
    // pipeline's shaders trace against `Scene` whatever the scene holds, and an unwritten descriptor is invalid
    // (VUID-vkCmdTraceRaysKHR-None-08114). The count is the real one; the buffer gets one zeroed instance, never read,
    // only so it isn't empty.
    const uint32_t instanceCount = static_cast<uint32_t>(instancesVector.size());
    if (instancesVector.empty()) instancesVector.push_back({});

    // 1. The input: the instances, in a device-local buffer the build reads by address.
    m_TlasInstances = Gram::VulkanBuffer::Create<Gram::AccelerationStructureInput<vk::AccelerationStructureInstanceKHR>>(device, instancesVector);
    GramCheckVoid(m_TlasInstances.IsValid(), "TLAS: the instances' buffer couldn't be made");

    // 2. Its description.
    vk::AccelerationStructureGeometryKHR asGeometry
    {
        .geometryType = vk::GeometryTypeKHR::eInstances,
        .geometry     = { .instances = { .arrayOfPointers = false, .data = { .deviceAddress = m_TlasInstances.GetDeviceAddress() } } },
        .flags        = vk::GeometryFlagBitsKHR::eOpaque
    };
    
    vk::AccelerationStructureBuildGeometryInfoKHR asBuildGeometryInfo
    {
        .type          = vk::AccelerationStructureTypeKHR::eTopLevel,
        .flags         = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
        .mode          = vk::BuildAccelerationStructureModeKHR::eBuild,
        .geometryCount = 1,
        .pGeometries   = &asGeometry
    };
    
    // 3. The sizes, for the real count (0 in a scene without meshes).
    const vk::AccelerationStructureBuildSizesInfoKHR sizes = logical.getAccelerationStructureBuildSizesKHR(vk::AccelerationStructureBuildTypeKHR::eDevice, asBuildGeometryInfo, instanceCount, dispatch);

    // 4. The structure and the scratch (its own buffer, alive until the build is done: Submit waits for it).
    m_Tlas = Gram::VulkanAccelerationStructure::Create(device, vk::AccelerationStructureTypeKHR::eTopLevel, sizes.accelerationStructureSize);
    GramCheckVoid(m_Tlas.IsValid(), "TLAS: {} instances, TLAS invalid", instanceCount);

    const vk::DeviceSize alignment = device.GetRayTracingProperties().ScratchOffsetAlignment;
    const Gram::VulkanBuffer scratch = Gram::VulkanBuffer::Create(device, sizes.buildScratchSize + alignment, vk::MemoryPropertyFlagBits::eDeviceLocal, Gram::vkScratchBufferUsage);
    GramCheckVoid(scratch.IsValid(), "TLAS: the scratch buffer couldn't be made");

    // 5. Where it goes, and where it works.
    asBuildGeometryInfo.dstAccelerationStructure  = m_Tlas.Get();
    asBuildGeometryInfo.scratchData.deviceAddress = (scratch.GetDeviceAddress() + alignment - 1) & ~(alignment - 1);

    // 6. The range: every instance in the buffer.
    vk::AccelerationStructureBuildRangeInfoKHR asBuildRangeInfo
    {
        .primitiveCount = instanceCount
    };

    const vk::AccelerationStructureBuildRangeInfoKHR* ranges = &asBuildRangeInfo;
    const vk::Result built = device.Submit([&](vk::CommandBuffer cmd)
    {
        cmd.buildAccelerationStructuresKHR(1, &asBuildGeometryInfo, &ranges, dispatch);
        return vk::Result::eSuccess;
    });
    GramCheckVoid(built == vk::Result::eSuccess, "TLAS: {} instances, the build failed ({})", instanceCount, vk::to_string(built));

    // A new TLAS: each pass that draws the scene points its `Scene` at it in its next OnPrepare (Bind), while no
    // frame uses the sets (see the wait above).
    m_TlasGeneration++;

    GramInfo("TLAS: {} instances, TLAS {:.1f} KB, scratch {:.1f} KB, at 0x{:x}", instanceCount, sizes.accelerationStructureSize / 1024.0, sizes.buildScratchSize / 1024.0, m_Tlas.GetDeviceAddress());
}

#ifdef GRAM_IMGUI_ENABLED
void RayTracingScene::DrawRayTracerUI()
{
    // Which ray tracer draws the scene: one entry per AddPath. A change restarts the accumulation (SelectPath).
    if (!m_Paths.empty())
    {
        if (ImGui::BeginCombo("Path", m_PathIndex < m_Paths.size() ? m_Paths[m_PathIndex].Label.c_str() : "(none)"))
        {
            for (size_t index = 0; index < m_Paths.size(); index++)
            {
                if (ImGui::Selectable(m_Paths[index].Label.c_str(), index == m_PathIndex)) SelectPath(m_Paths[index].Key);
            }
            ImGui::EndCombo();
        }
        if (m_PathIndex < m_Paths.size()) ImGui::TextDisabled("%s", m_Paths[m_PathIndex].Describe().c_str());
    }
    else ImGui::TextDisabled("no ray tracer on this device");

    if (ImGui::CollapsingHeader("BVH", ImGuiTreeNodeFlags_DefaultOpen))
    {
        // The whole forest, then each tree (as last built: a tree rebuilt every frame shows this frame's).
        const BVHTree::Stats f = m_Forest.GetStats();
        ImGui::Text("forest: %u trees, %u primitives, %u nodes, %u leaves", f.Trees, f.Primitives, f.Nodes, f.Leaves);
        ImGui::Text("deepest %u, fullest leaf %u, built in %.3f ms", f.MaxDepth, f.MaxLeafSize, f.BuildMs);
        if (f.Error.empty()) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "valid");
        else                 ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "invalid: %s", f.Error.c_str());

        if (ImGui::TreeNode("Trees"))
        {
            if (ImGui::BeginTable("BVH trees", 7, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY, ImVec2(0.0f, 8.0f * ImGui::GetTextLineHeightWithSpacing())))
            {
                ImGui::TableSetupScrollFreeze(0, 1);
                for (const char* column : { "tree", "root", "primitives", "nodes", "depth", "ms", "" }) ImGui::TableSetupColumn(column);
                ImGui::TableHeadersRow();
                for (const BVHTree::Tree& tree : m_Forest.GetTrees())
                {
                    const BVHTree::Stats& t = tree.TreeStats;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn(); ImGui::TextUnformatted(tree.Name.c_str());
                    ImGui::TableNextColumn(); ImGui::Text("%u", tree.Root);
                    ImGui::TableNextColumn(); ImGui::Text("%u", t.Primitives);
                    ImGui::TableNextColumn(); ImGui::Text("%u", t.Nodes);
                    ImGui::TableNextColumn(); ImGui::Text("%u", t.MaxDepth);
                    ImGui::TableNextColumn(); ImGui::Text("%.3f", t.BuildMs);
                    ImGui::TableNextColumn();
                    if (t.Error.empty()) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "valid");
                    else                 ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "%s", t.Error.c_str());
                }
                ImGui::EndTable();
            }
            ImGui::TreePop();
        }

        int strategy = static_cast<int>(m_TreeStrategy);
        if (ImGui::Combo("Build", &strategy, "Midpoint\0SAH\0"))   // rebuilt next frame; the image stays the same
        {
            m_TreeStrategy = static_cast<BVHTree::Strategy>(strategy);
            m_RebuildTree  = true;
        }
        ImGui::Text("%u large sphere(s) outside the tree", m_LargeSpheresCount);

        // A NaN or infinite sample, in magenta until the accumulation restarts; off, Accumulate drops it (Task 5.1b).
        // Restarts the accumulation, so the marks are this image's only.
        if (ImGui::Checkbox("Mark non-finite samples", &m_MarkNonFinite)) m_SceneChanged = true;
        ImGui::SetItemTooltip("NaN or infinite samples in magenta, kept until the accumulation restarts.\nOff, the accumulation drops them.");
    }


    bool changed = false;
    ImGui::BeginDisabled(m_Spheres.size() >= m_SphereCount);
    if (ImGui::Button("Add Sphere"))
    {
        const Gram::ObjectID entity = m_World.CreateEntity();
        m_World.Add(entity, Gram::Sphere {
            .Center = { 0.0f, 0.0f, -0.2f },
            .Radius = 0.45f,
            .InnerRadius = 0.0f
        });
        m_World.Add(entity, Gram::Material {
            .Albedo = { 0.8f, 0.3f, 0.3f }
        });
    }
    ImGui::EndDisabled();

    // What makes a frame expensive: pixels (the render scale squared: 50% is a quarter of the screen's pixels,
    // 200% is SSAA 2x, four times as many), rays per pixel
    // per frame (samples), and the length of each ray's path (bounces).
    if (ImGui::CollapsingHeader("Quality", ImGuiTreeNodeFlags_DefaultOpen))
    {
        constexpr std::array scales { 0.5f, 0.67f, 0.75f, 1.0f, 2.0f, 4.0f };
        constexpr std::array names  { "50% (upscaled)", "67% (upscaled)", "75% (upscaled)", "100%", "200% (SSAA 2x)", "400% (SSAA 4x)" };
        int scale = static_cast<int>(std::ranges::find(scales, m_Quality.RenderScale) - scales.begin());
        ImGui::BeginDisabled(m_RenderExtentForced);   // DLSS Ray Reconstruction picks it (its mode, Debug/Denoiser)
        if (ImGui::Combo("Render scale", &scale, names.data(), static_cast<int>(names.size())))
        {
            m_Quality.RenderScale = scales[scale];   // the images are recreated next frame, which resets the accumulation
        }
        ImGui::EndDisabled();
        const vk::Extent2D rendered = m_OutputColor->GetImage().GetExtent();
        ImGui::TextDisabled("ray tracing %u x %u", rendered.width, rendered.height);

        // Under 100%, how the smaller image is magnified to the screen. No accumulation reset: the ray tracer's
        // output doesn't change, only what's done to it after.
        ImGui::BeginDisabled(m_Quality.RenderScale >= 1.0f);
        ImGui::Checkbox("FSR 1 upscaling", &m_Quality.Fsr);
        ImGui::BeginDisabled(!m_Quality.Fsr);
        ImGui::SliderFloat("Sharpening (stops)", &m_Quality.Sharpening, 0.0f, 2.0f, "%.2f");   // 0 = sharpest
        ImGui::EndDisabled();
        ImGui::EndDisabled();

        const uint32_t minSamples = 1, maxSamples = 16, minBounces = 1, maxBounces = 100, noBounces = 0;
        changed |= ImGui::SliderScalar("Samples per frame", ImGuiDataType_U32, &m_Quality.Samples, &minSamples, &maxSamples);
        changed |= ImGui::SliderScalar("Max bounces", ImGuiDataType_U32, &m_CameraControls.MaxBounces, &minBounces, &maxBounces);
        // Per kind, as Blender's Light Paths: a path ends past any of them (or past Max bounces in all).
        changed |= ImGui::SliderScalar("Diffuse bounces",      ImGuiDataType_U32, &m_CameraControls.DiffuseBounces,      &minBounces, &maxBounces);
        changed |= ImGui::SliderScalar("Glossy bounces",       ImGuiDataType_U32, &m_CameraControls.GlossyBounces,       &minBounces, &maxBounces);
        changed |= ImGui::SliderScalar("Transmission bounces", ImGuiDataType_U32, &m_CameraControls.TransmissionBounces, &noBounces, &maxBounces);
        changed |= ImGui::Checkbox("Caustics", &m_CameraControls.Caustics);   // off, as the fireflies they make never settle without MIS
        changed |= ImGui::Checkbox("Russian roulette", &m_CameraControls.RussianRoulette);
        ImGui::BeginDisabled(!m_CameraControls.RussianRoulette);
        changed |= ImGui::SliderScalar("Roulette from bounce", ImGuiDataType_U32, &m_CameraControls.RouletteStart, &noBounces, &maxBounces);
        ImGui::EndDisabled();

        // Fireflies (the wine glasses): what a sample brings after the first bounce capped in luminance. Biased (it
        // darkens what it cuts), a common trade; 0 = off.
        changed |= ImGui::SliderFloat("Indirect clamp", &m_IndirectClamp, 0.0f, 100.0f, m_IndirectClamp > 0.0f ? "%.1f" : "off", ImGuiSliderFlags_Logarithmic);
        ImGui::SetItemTooltip("A sample's light after the first bounce capped at this luminance, its colour kept.\nRemoves fireflies, darkens a little what it cuts. 0 = off.");
    }

    // The lights are entities (DirectionalLight, PointLight, edited in the Inspector); here, the sky's share and its sun.
    if (ImGui::CollapsingHeader("Lights", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::TextDisabled("%zu of %u lights", m_Lights.size(), m_LightCount);
        changed |= ImGui::SliderFloat("Sky strength", &m_SkyStrength, 0.0f, 2.0f, "%.2f");   // 0: the sky lights nothing, only our lights do
        ImGui::BeginDisabled(!m_SkySun.Found);
        changed |= ImGui::Checkbox("Sun from the sky", &m_UseSkySun);   // off: the sky without its sun (its pixels stay painted over)
        ImGui::EndDisabled();
        if (m_SkySun.Found) ImGui::TextDisabled("%.1f W/m2, %.2f degrees wide, %.0f degrees high", (m_SkySun.Irradiance.r + m_SkySun.Irradiance.g + m_SkySun.Irradiance.b) / 3.0f, m_SkySun.Angle, glm::degrees(std::asin(-m_SkySun.Direction.y)));
        else                ImGui::TextDisabled("no sun found in the sky");

        // The sky's sun entity (from_sky) by its azimuth and height rather than a vector: the sky turns with the
        // azimuth; the height moves only the light (the sky keeps the photograph's sun where it was).
        m_World.Each<Gram::DirectionalLight>([&](Gram::ObjectID, Gram::DirectionalLight& light)
        {
            if (!light.FromSky || glm::dot(light.Direction, light.Direction) < 1e-12f) return;

            // The angles are the panel's own, not read back from the vector every frame: straight up the azimuth
            // is undefined (atan2 of ~0, ~0) and jumped. Read back only when something else (the Inspector) moved it.
            if (light.Direction != m_SunDirectionShown)
            {
                const glm::vec3 towards = -glm::normalize(light.Direction);
                const float     flat    = std::sqrt(towards.x * towards.x + towards.z * towards.z);
                if (flat > 1e-4f) m_SunAzimuth = glm::degrees(std::atan2(towards.z, towards.x));   // straight up: keep the last one
                m_SunHeight = glm::degrees(std::asin(std::clamp(towards.y, -1.0f, 1.0f)));
            }

            bool moved = ImGui::SliderFloat("Sun azimuth", &m_SunAzimuth, -180.0f, 180.0f, "%.1f deg");
            moved     |= ImGui::SliderFloat("Sun height",  &m_SunHeight,   -10.0f,  90.0f, "%.1f deg");
            ImGui::SetItemTooltip("Under 0 the sun is below the horizon: the sky still shows the photograph's light.");
            if (moved)
            {
                const float a = glm::radians(m_SunAzimuth), h = glm::radians(m_SunHeight);
                light.Direction = -glm::vec3(std::cos(h) * std::cos(a), std::sin(h), std::cos(h) * std::sin(a));
                changed = true;
            }
            m_SunDirectionShown = light.Direction;
        });

        // The lamps' lights (CreateLampLights), all at once; each one is still its own in the Inspector.
        if (!m_LampLights.empty())
        {
            if (ImGui::SliderFloat("Lamp power", &m_LampPower, 0.0f, 1000.0f, "%.0f W", ImGuiSliderFlags_Logarithmic)) { SetLampPower(m_LampPower); changed = true; }
            ImGui::SetItemTooltip("%zu lamps, each a PointLight or a SpotLight inside its glowing part", m_LampLights.size());

            // Their colour temperature: a black body's colour, from a candle's yellow to a bluish white; off, the
            // lamps' own colours (the texture's mean, the scene's bulbs).
            bool blackbody = m_LampTemperature > 0.0f;
            if (ImGui::Checkbox("##Blackbody", &blackbody)) { SetLampTemperature(blackbody ? m_LampKelvin : 0.0f); changed = true; }
            ImGui::SetItemTooltip("On: every lamp a black body's colour at this temperature. Off: the lamps' own colours.");
            ImGui::SameLine();
            ImGui::BeginDisabled(!blackbody);
            if (ImGui::SliderFloat("Lamp temperature", &m_LampKelvin, 1000.0f, 12000.0f, "%.0f K", ImGuiSliderFlags_Logarithmic) && blackbody)
            {
                SetLampTemperature(m_LampKelvin);
                changed = true;
            }
            ImGui::SetItemTooltip("1800 K a candle, 2700 K a filament bulb, 4000 K a cool white, 6500 K daylight, 10000 K a bluish sky");
            ImGui::EndDisabled();
            ImGui::SameLine();
            const glm::vec3 shown = glm::pow(BlackbodyColor(m_LampKelvin), glm::vec3(1.0f / 2.2f));   // on screen, roughly sRGB
            ImGui::ColorButton("##LampColor", ImVec4(shown.r, shown.g, shown.b, 1.0f), ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoBorder);
        }
    }

    // ReSTIR DI (Task 5.11): how the first hit picks its light; the deeper bounces keep NEE.
    if (ImGui::CollapsingHeader("Light sampling", ImGuiTreeNodeFlags_DefaultOpen))
    {
        static constexpr const char* modes[] = { "NEE", "RIS", "RIS + temporal", "RIS + temporal + spatial" };
        int mode = static_cast<int>(m_LightSampling);
        if (ImGui::Combo("Mode", &mode, modes, IM_ARRAYSIZE(modes))) { SetLightSampling(static_cast<LightSampling>(mode)); changed = true; }
        ImGui::SetItemTooltip("NEE: one light picked at random, one shadow ray.\nRIS: the best of many candidates by their unshadowed light, one shadow ray.\nRIS + temporal: last frame's reservoir reused where the point was.\nRIS + temporal + spatial: and its neighbours' reservoirs.");
        ImGui::BeginDisabled(m_LightSampling == LightSampling::Nee);
        static constexpr uint32_t oneCandidate = 1, maxCandidates = 256, oneFrame = 1, maxHistory = 100;
        changed |= ImGui::SliderScalar("Candidates", ImGuiDataType_U32, &m_RestirCandidates, &oneCandidate, &maxCandidates, "%u", ImGuiSliderFlags_Logarithmic);
        changed |= ImGui::Checkbox("Initial visibility", &m_RestirVisibility);
        ImGui::SetItemTooltip("A shadow ray to the kept candidate before last frame's reservoir sees it:\na hidden light weighs nothing, so the history keeps the visible ones.");
        changed |= ImGui::SliderFloat("Boiling filter", &m_RestirBoiling, 0.0f, 1.0f, "%.2f");
        ImGui::SetItemTooltip("A reservoir far brighter than its neighbours' mean is dropped (RTXDI's boiling filter):\nthe blotches reuse spreads. 0 = off; stronger, a lower threshold.");
        ImGui::BeginDisabled(m_LightSampling < LightSampling::Temporal);
        changed |= ImGui::SliderScalar("History (x candidates)", ImGuiDataType_U32, &m_RestirMaxHistory, &oneFrame, &maxHistory);
        ImGui::SetItemTooltip("Last frame's reservoir weighs at most this many times this frame's candidates:\nlonger, less noise; shorter, quicker to follow a change.");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(m_LightSampling != LightSampling::Spatiotemporal);
        static constexpr uint32_t oneNeighbour = 1, maxNeighbours = 16;
        static constexpr float    minRadius = 1.0f, maxRadius = 100.0f;
        changed |= ImGui::SliderScalar("Neighbours", ImGuiDataType_U32, &m_RestirSpatialCount, &oneNeighbour, &maxNeighbours);
        ImGui::SetItemTooltip("How many neighbours' reservoirs each pixel weighs (spatial reuse).");
        changed |= ImGui::SliderFloat("Radius (px)", &m_RestirSpatialRadius, minRadius, maxRadius, "%.0f");
        ImGui::SetItemTooltip("How far the neighbours are looked for.");
        ImGui::EndDisabled();
        ImGui::EndDisabled();
    }

    // ReSTIR GI (Task 5.11): the first hit's bounced light from a reservoir of secondary hits, reused like the lights'.
    if (ImGui::CollapsingHeader("Global illumination", ImGuiTreeNodeFlags_DefaultOpen))
    {
        static constexpr const char* modes[] = { "Path tracer", "ReSTIR GI, no reuse", "ReSTIR GI + temporal", "ReSTIR GI + temporal + spatial" };
        int mode = static_cast<int>(m_GiSampling);
        if (ImGui::Combo("Mode###GiMode", &mode, modes, IM_ARRAYSIZE(modes))) { SetGiSampling(static_cast<GiSampling>(mode)); changed = true; }
        ImGui::SetItemTooltip("Path tracer: the first hit's bounce, the path's own.\nNo reuse: the same bounce through a reservoir (the path tracer's image: the check).\n+ temporal: last frame's reservoir reused where the point was.\n+ spatial: and its neighbours' reservoirs.");
        ImGui::BeginDisabled(m_GiSampling < GiSampling::Temporal);
        static constexpr uint32_t oneFrame = 1, maxHistory = 200;
        changed |= ImGui::SliderScalar("History###GiHistory", ImGuiDataType_U32, &m_GiMaxHistory, &oneFrame, &maxHistory);
        ImGui::SetItemTooltip("Last frame's GI reservoir weighs at most this many samples.");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(m_GiSampling != GiSampling::Spatiotemporal);
        static constexpr uint32_t oneNeighbour = 1, maxNeighbours = 16;
        changed |= ImGui::SliderScalar("Neighbours###GiNeighbours", ImGuiDataType_U32, &m_GiSpatialCount, &oneNeighbour, &maxNeighbours);
        changed |= ImGui::SliderFloat("Radius (px)###GiRadius", &m_GiSpatialRadius, 1.0f, 100.0f, "%.0f");
        ImGui::EndDisabled();
    }

    // The ToneMapping pass, after the accumulation: changing it doesn't reset it (no `changed`), the curve is
    // applied to the image already gathered. None clips at 1, as without the pass (its Profiler checkbox).
    if (ImGui::CollapsingHeader("Tone mapping", ImGuiTreeNodeFlags_DefaultOpen))
    {
        constexpr std::array curves { "None (clip at 1)", "Reinhard", "ACES (Narkowicz)", "AgX (Blender)" };
        int curve = static_cast<int>(m_ToneMapping.Curve);
        if (ImGui::Combo("Curve", &curve, curves.data(), static_cast<int>(curves.size()))) m_ToneMapping.Curve = static_cast<ToneCurve>(curve);
        ImGui::SliderFloat("Exposure (EV)",    &m_ToneMapping.Exposure,   -6.0f, 6.0f, "%+.1f");
        ImGui::SliderFloat("Contrast (Power)",   &m_ToneMapping.Contrast,    0.5f, 2.0f, "%.2f");
        ImGui::SliderFloat("Saturation (Sat)", &m_ToneMapping.Saturation,  0.0f, 2.0f, "%.2f");
    }

    if (ImGui::CollapsingHeader("Camera", ImGuiTreeNodeFlags_CollapsingHeader | ImGuiTreeNodeFlags_DefaultOpen))
    {
        CameraControls& c = m_CameraControls;
        ImGui::BeginDisabled(m_DlssGuides);
        changed |= ImGui::Checkbox("Depth of Field as Post-Process", &c.PostProcessDoF);
        ImGui::EndDisabled();
        if (m_DlssGuides) ImGui::SetItemTooltip("DLSS RR's chain has no DepthOfField pass: the lens blurs in the ray tracer");
    }

    if (changed) m_SceneChanged = true;
}

// DLSS Ray Reconstruction's inputs (Task 5.8, step 2): in the Debug/Denoiser panel, under RR's header.
void RayTracingScene::DrawDlssInputsUI()
{
    bool guides = m_DlssGuides;
    if (ImGui::Checkbox("RR guides", &guides)) SetDlssGuides(guides);
    ImGui::SetItemTooltip("Diffuse and specular albedo, roughness in the normal's alpha, each frame its own.\nOff: OIDN's guides.");
    ImGui::Checkbox("One jitter per frame", &m_FixedJitter);
    ImGui::SetItemTooltip("Every camera ray of a frame through the same point of its pixel (Halton 2, 3).\nOff: a random point per ray.");
    if (m_FixedJitter) ImGui::TextDisabled("jitter %+.3f, %+.3f px", m_Params.Jitter.x, m_Params.Jitter.y);

    constexpr std::array shown { "Image", "Diffuse albedo", "Specular albedo", "Normal", "Roughness", "Reservoir light", "Reservoir M", "GI radiance", "GI sample", "GI M" };
    int show = static_cast<int>(m_ShowGuide);
    if (ImGui::Combo("Show", &show, shown.data(), static_cast<int>(shown.size())))
    {
        m_ShowGuide    = static_cast<uint32_t>(show);
        m_SceneChanged = true;   // the accumulation starts over on what's shown
    }
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #ifdef GRAM_VULKAN_RENDERER
