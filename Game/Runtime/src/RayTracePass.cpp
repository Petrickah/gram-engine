#include "Components.generated.hpp"
#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanImage.hpp"
#include "Gram/Renderer/VulkanPipeline.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"
#include "Gram/Scripting/ECS/ObjectID.hpp"
#include "Gram/Scripting/ECS/World.hpp"

#include "RayTracePass.hpp"
#include "BVHTree.hpp"
#include "Passes.generated.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <imgui.h>
#include <numbers>
#include <random>
#include <utility>
#include <vector>

#ifdef GRAM_VULKAN_RENDERER

static MaterialData ToMaterialData(const Gram::Material& material)
{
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
    if (sun.Found) GramInfo("RayTracePass: the sky's sun, {} pixels: direction ({:.3f}, {:.3f}, {:.3f}), irradiance ({:.2f}, {:.2f}, {:.2f}) W/m2, {:.2f} degrees wide",
                            sun.Pixels, sun.Direction.x, sun.Direction.y, sun.Direction.z, sun.Irradiance.r, sun.Irradiance.g, sun.Irradiance.b, sun.Angle);
    return Gram::VulkanImage::Upload(device, *hdr);
}

RayTracePass::RayTracePass(const SkySetup& sky, Gram::VulkanDevice& device, const Gram::VulkanShader& shader, Gram::World& world, Gram::MeshStore& store, const std::shared_ptr<Gram::VulkanRenderTarget>& target)
    : VulkanShaderPass(device, shader)
    , m_World(world)
    , m_MeshStore(store)
    , m_Target(target)
    , m_Skybox(LoadSky(device, sky, m_SkySun))
{
    m_OutputColor  = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputAlbedo = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputNormal = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32G32B32A32Sfloat, vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled | vk::ImageUsageFlagBits::eTransferSrc) : nullptr;
    m_OutputDepth  = target ? std::make_shared<Gram::VulkanRenderTarget>(device, target->GetImage().GetExtent(), vk::Format::eR32Sfloat,          vk::ImageUsageFlagBits::eStorage | vk::ImageUsageFlagBits::eSampled) : nullptr;
    GramCheckVoid(m_OutputColor && m_OutputAlbedo && m_OutputNormal && m_OutputDepth, "the output images were not created; no render target recieved");

    // Set 1: the base writes their descriptors in Record, again whenever a target is recreated.
    if (m_Skybox.IsValid()) SetImage(RayTracerParams::SkyboxBinding, m_Skybox);
    SetImage(RayTracerParams::ResultBinding, m_OutputColor);
    SetImage(RayTracerParams::AlbedoBinding, m_OutputAlbedo);
    SetImage(RayTracerParams::NormalBinding, m_OutputNormal);
    SetImage(RayTracerParams::DepthBinding,  m_OutputDepth);

    // Set 0's storage buffers are still this pass's own (the uniform is the base's).
    CreateBuffer<SphereData>  (device, RayTracerParams::SpheresBinding,   m_SphereCount);
    CreateBuffer<MaterialData>(device, RayTracerParams::MaterialsBinding, m_MaterialCount);
    CreateBuffer<LightData>   (device, RayTracerParams::LightsBinding,    m_LightCount);
    CreateBuffer<TriangleData>(device, RayTracerParams::TrianglesBinding, m_TriangleCount);

    // A binary tree over N spheres has at most 2N - 1 nodes.
    CreateBuffer<BVHNode>     (device, RayTracerParams::NodesBinding,     2 * (m_SphereCount + m_TriangleCount)); 
}

// The book's final scene (ch. 14): a ground, a 22×22 grid of small random spheres, three big ones.
void RayTracePass::GenerateBookScene()
{
    // Two passes: destroying inside Each would move the storage being walked.
    std::vector<Gram::ObjectID> old;
    m_World.Each<Gram::Sphere>([&](Gram::ObjectID entity, Gram::Sphere&) { old.push_back(entity); });
    for (const Gram::ObjectID& entity : old) m_World.DestroyEntity(entity);

    std::mt19937 rng(1337);   // fixed seed: the same scene every time
    auto random = [&](float lo = 0.0f, float hi = 1.0f) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
    auto randomColor = [&](float lo = 0.0f, float hi = 1.0f) { return glm::vec3(random(lo, hi), random(lo, hi), random(lo, hi)); };

    auto add = [&](glm::vec3 position, float radius, Gram::Material material)
    {
        Gram::ObjectID entity = m_World.CreateEntity();
        m_World.Add<Gram::Material>(entity, material);
        m_World.Add<Gram::Sphere>(entity, {
            .Center      = position, 
            .Radius      = radius, 
            .InnerRadius = 0.0f
        });
    };

    add({ 0.0f, -1000.0f, 0.0f }, 1000.0f, Gram::Material { .Albedo = glm::vec3(0.5f) });

    for (int a = -11; a < 11; a++)
    {
        for (int b = -11; b < 11; b++)
        {
            const float     choose = random();
            const glm::vec3 center(a + 0.9f * random(), 0.2f, b + 0.9f * random());
            if (glm::length(center - glm::vec3(4.0f, 0.2f, 0.0f)) <= 0.9f) continue;   // room for the big metal one

            if      (choose < 0.80f) add(center, 0.2f, Gram::Material { .Albedo = randomColor() * randomColor() });
            else if (choose < 0.95f) add(center, 0.2f, Gram::Material { .Albedo = randomColor(0.5f, 1.0f), .Metallic = 1, .Roughness = std::sqrt(random(0.0f, 0.5f)) });
            else                     add(center, 0.2f, Gram::Material { .Albedo = glm::vec3(1.0f), .Transmission = 1.0f, .Ior = 1.5f });
        }
    }

    add({  0.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = glm::vec3(1.0f), .Transmission = 1.0f, .Ior = 1.5f });
    add({ -4.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = { 0.4f, 0.2f, 0.1f } });
    add({  4.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = { 0.7f, 0.6f, 0.5f }, .Metallic = 1, .Roughness = 0.0f });

    // The book's camera: from (13, 2, 3) looking at the origin, vfov 20°, focused at 10.
    const glm::vec3 forward = glm::normalize(glm::vec3(0.0f) - glm::vec3(13.0f, 2.0f, 3.0f));
    m_CameraControls.Position      = { 13.0f, 2.0f, 3.0f };
    m_CameraControls.Pitch         = glm::degrees(std::asin(forward.y));              // inversul formulei din Record
    m_CameraControls.Yaw           = glm::degrees(std::atan2(forward.x, -forward.z));
    m_CameraControls.FovY          = 20.0f;
    m_CameraControls.FocusDistance = 10.0f;
}

// The GPU's copy of the scene, rebuilt from the World every frame: one material per sphere, in the
// same order, so sphere i's material is element i; then one per Mesh entity, which its triangles point at.
// Returns whether it differs from the last frame's.
bool RayTracePass::PackScene()
{
    std::vector<SphereData>   spheres;
    std::vector<MaterialData> materials;
    std::vector<TriangleData> triangles;

    m_World.Each<Gram::Sphere>([&](Gram::ObjectID entity, Gram::Sphere& sphere)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || spheres.size() >= m_SphereCount) return;   // no material to rande; the buffer is full

        materials.push_back(ToMaterialData(*material));
        spheres.push_back({
            .Position      = sphere.Center,
            .Radius        = sphere.Radius,
            .InnerRadius   = sphere.InnerRadius,
            .MaterialIndex = static_cast<uint32_t>(materials.size() - 1),
        });
    });

    // Each Mesh entity: its material after the spheres', then its object's triangles, all pointing at it.
    const std::vector<Gram::MeshStore::Object>& objects   = m_MeshStore.GetObjects();
    const std::vector<glm::vec3>&               positions = m_MeshStore.GetPositions();
    const std::vector<glm::vec3>&               normals   = m_MeshStore.GetNormals();
    bool full = false;   // a buffer ran out: what's left of the scene isn't drawn
    std::vector<LightData> areaLights;   // the emissive meshes' triangles (kind 2), appended after the other lights
    m_World.Each<Gram::Mesh>([&](Gram::ObjectID entity, Gram::Mesh& m)
    {
        const Gram::Material* material = m_World.Get<Gram::Material>(entity);
        if (!material || m.Object >= objects.size()) return;   // nothing to render it with, or no such object

        const Gram::MeshStore::Object& object = objects[m.Object];
        const size_t triangleCount = object.Corners.size() / 3;
        if (materials.size() >= m_MaterialCount || triangles.size() + triangleCount > m_TriangleCount)
        {
            full = true;
            return;
        }

        // An emissive mesh is also a light: each of its triangles, sampled at every diffuse hit (the material says so,
        // so a ray that then hits it by chance doesn't add its emission a second time).
        const bool emissive = glm::any(glm::greaterThan(material->Emission, glm::vec3(0.0f)));
        materials.push_back(ToMaterialData(*material));
        materials.back().Sampled = emissive ? 1u : 0u;

        const uint32_t materialIndex = static_cast<uint32_t>(materials.size() - 1);

        
        for (size_t index = 0; index + 2 < object.Corners.size(); index += 3)
        {
            const glm::vec3 v1   = positions[object.Corners[index + 0].Position];
            const glm::vec3 v2   = positions[object.Corners[index + 1].Position];
            const glm::vec3 v3   = positions[object.Corners[index + 2].Position];
            const glm::vec3 flat = glm::normalize(glm::cross(v2 - v1, v3 - v1));
            const auto normalOf = [&](const Gram::MeshStore::Corner& c)
            {
                return c.Normal == Gram::MeshStore::NoIndex ? flat : normals[c.Normal];
            };
            
            const glm::vec3 n1 = normalOf(object.Corners[index + 0]);
            const glm::vec3 n2 = normalOf(object.Corners[index + 1]);
            const glm::vec3 n3 = normalOf(object.Corners[index + 2]);

            triangles.push_back(TriangleData {
                .Vertex1  = v1, .Normal1  = n1,
                .Vertex2  = v2, .Normal2  = n2,
                .Vertex3  = v3, .Normal3  = n3,
                .Material = materialIndex,
            });
            if (emissive) areaLights.push_back(LightData { .Kind = 2, .Radiance = material->Emission, .Position = v1, .Edge1 = v2 - v1, .Edge2 = v3 - v1 });
        }
    });
    if (full) GramWarning("RayTracePass: the scene has more than {} triangles or {} materials, the rest isn't drawn", m_TriangleCount, m_MaterialCount);

    // Each DirectionalLight: kind 0 in the Lights buffer, everything the shader needs already worked out.
    std::vector<LightData> lights;
    m_World.Each<Gram::DirectionalLight>([&](Gram::ObjectID, Gram::DirectionalLight& light)
    {
        if (lights.size() >= m_LightCount || glm::dot(light.Direction, light.Direction) < 1e-12f) return;   // full; no direction to light along
        lights.push_back(LightData {
            .Direction = glm::normalize(light.Direction),
            .Kind      = 0,
            .Radiance  = light.Color * light.Intensity,
            .CosAngle  = std::cos(glm::radians(std::clamp(light.Angle, 0.0f, 180.0f)) * 0.5f),   // the angle is the whole disc's: half of it from the centre
        });
    });
    // The sky's own sun, as strong as the sky it came from.
    if (m_UseSkySun && m_SkySun.Found && lights.size() < m_LightCount)
    {
        lights.push_back(LightData {
            .Direction = m_SkySun.Direction,
            .Kind      = 0,
            .Radiance  = m_SkySun.Irradiance * m_SkyStrength,
            .CosAngle  = std::cos(glm::radians(m_SkySun.Angle) * 0.5f),
        });
    }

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
            GramWarning("RayTracePass: {} emissive triangles, only {} fit as lights", areaLights.size(), m_LightCount - lights.size());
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
    const bool trianglesChanged = differs(triangles, m_PackedTriangles);
    const bool materialsChanged = differs(materials, m_Materials);
    const bool lightsChanged    = differs(lights,    m_Lights);
    const bool rebuild          = std::exchange(m_RebuildTree, false);   // the Build combo: both trees, read once
    m_PackedTriangles  = triangles;
    m_PackedSpheres    = spheres;

    if (spheresChanged || rebuild)
    {
        // Huge spheres (the ground) go first and stay out of the tree: one of them would make every box on its
        // way down as big as itself, and nearly every ray would enter them all. They're tested one by one.
        constexpr float largeRadius = 10.0f;
        auto largeSpheres   = std::partition(spheres.begin(), spheres.end(), [&](const SphereData& s) { return s.Radius > largeRadius; });
        m_LargeSpheresCount = static_cast<uint32_t>(largeSpheres - spheres.begin());
        const std::span<SphereData> treeSpheres = std::span(spheres).subspan(m_LargeSpheresCount);   // the tree's indices start after them

        std::vector<BVHTree::Primitive> treeSpherePrimitives;
        for (uint32_t index = 0; index < treeSpheres.size(); index++)
        {
            const SphereData& sphere = treeSpheres[index];
            treeSpherePrimitives.push_back(BVHTree::Primitive
            {
                .Box = BVHTree::Bounds(sphere),
                .Centroid = sphere.Position,
                .Index = index
            });
        }

        const auto sphereStart = std::chrono::steady_clock::now();
        m_SphereTree = BVHTree::Create(treeSpherePrimitives, m_TreeStrategy);
        const auto sphereEnd   = std::chrono::steady_clock::now();

        // The tree's order: position i holds the sphere primitives[i] came from. A copy, not a swap in place:
        // reading treeSpheres while writing it would read spheres already moved.
        std::vector<SphereData> ordered;
        ordered.reserve(treeSpherePrimitives.size());
        for (const BVHTree::Primitive& p : treeSpherePrimitives) ordered.push_back(treeSpheres[p.Index]);
        std::copy(ordered.begin(), ordered.end(), treeSpheres.begin());   // the large ones stay first, untouched

        m_SphereTreeStats         = m_SphereTree.Validate(treeSpherePrimitives);
        m_SphereTreeStats.BuildMs = std::chrono::duration<float, std::milli>(sphereEnd - sphereStart).count();

        GramInfo("spheres: {} nodes, {} leaves, depth {}, fullest leaf {}", m_SphereTreeStats.Nodes, m_SphereTreeStats.Leaves, m_SphereTreeStats.MaxDepth, m_SphereTreeStats.MaxLeafSize);
        GramInfo("spheres: built in {} ms", m_SphereTreeStats.BuildMs);

        // Only together with the tree: the nodes point at the spheres in the order Create left them in, and
        // this frame's `spheres` is in that order only when the tree was just built from it.
        m_Spheres = std::move(spheres);
    }

    if (trianglesChanged || rebuild)
    {
        std::vector<BVHTree::Primitive> treeTrianglePrimitives;
        for (uint32_t index = 0; index < triangles.size(); index++)
        {
            const TriangleData& t = triangles[index];
            treeTrianglePrimitives.push_back(BVHTree::Primitive
            {
                .Box      = BVHTree::Bounds(t),
                .Centroid = (t.Vertex1 + t.Vertex2 + t.Vertex3) / 3.0f,
                .Index    = index
            });
        }

        const auto triangleStart = std::chrono::steady_clock::now();
        m_TriangleTree = BVHTree::Create(treeTrianglePrimitives, m_TreeStrategy);
        const auto triangleEnd   = std::chrono::steady_clock::now();

        // The tree's order: position i holds the triangle treeTrianglePrimitives[i] came from (a copy, as for the spheres).
        std::vector<TriangleData> ordered;
        ordered.reserve(treeTrianglePrimitives.size());
        for (const BVHTree::Primitive& p : treeTrianglePrimitives) ordered.push_back(triangles[p.Index]);
        std::copy(ordered.begin(), ordered.end(), triangles.begin());

        m_TriangleTreeStats         = m_TriangleTree.Validate(treeTrianglePrimitives);
        m_TriangleTreeStats.BuildMs = std::chrono::duration<float, std::milli>(triangleEnd - triangleStart).count();

        GramInfo("triangles: {} nodes, {} leaves, depth {}, fullest leaf {}", m_TriangleTreeStats.Nodes, m_TriangleTreeStats.Leaves, m_TriangleTreeStats.MaxDepth, m_TriangleTreeStats.MaxLeafSize);
        GramInfo("triangles: built in {} ms", m_TriangleTreeStats.BuildMs);

        // Only together with the tree: the nodes point at the triangles in the order Create left them in, and
        // this frame's `triangles` is in that order only when the tree was just built from it.
        m_Triangles = std::move(triangles);
    }

    if (lightsChanged) m_Lights = std::move(lights);

    if (materialsChanged)   // never reordered: each sphere and triangle carries its material's index
    {
        m_Materials = std::move(materials);
    }

    // Both trees in the one Nodes buffer: the spheres' first, then the triangles' from TriangleRoot. An interior
    // node's First is its left child, which moved by TriangleRoot; a leaf's First points into Triangles, which didn't.
    if (spheresChanged || trianglesChanged || rebuild)
    {
        m_Nodes        = m_SphereTree.GetNodes();
        m_TriangleRoot = static_cast<uint32_t>(m_Nodes.size());
        for (BVHNode node : m_TriangleTree.GetNodes())
        {
            if (node.Count == 0) node.First += m_TriangleRoot;
            m_Nodes.push_back(node);
        }
    }

    return spheresChanged || trianglesChanged || materialsChanged || lightsChanged;
}

// Before the base binds the images: the outputs follow the scene's size (a resize recreates them, which the
// base sees as a new generation), and the World becomes this frame's spheres, materials and tree.
bool RayTracePass::OnPrepare(Gram::VulkanPass::Context ctx)
{
    GramCheck(m_OutputColor && m_OutputAlbedo && m_OutputNormal && m_OutputDepth && m_Target, "RayTracePass: at least one of the images were nullptr");

    if (PackScene()) m_SceneChanged = true;

    m_OutputColor->RequestExtent(m_Target->GetImage().GetExtent(), m_Quality.RenderScale);
    m_OutputColor->ApplyRequestedExtent();
    m_OutputAlbedo->RequestExtent(m_Target->GetImage().GetExtent(), m_Quality.RenderScale);
    m_OutputAlbedo->ApplyRequestedExtent();
    m_OutputNormal->RequestExtent(m_Target->GetImage().GetExtent(), m_Quality.RenderScale);
    m_OutputNormal->ApplyRequestedExtent();
    m_OutputDepth->RequestExtent(m_Target->GetImage().GetExtent(), m_Quality.RenderScale);
    m_OutputDepth->ApplyRequestedExtent();
    return true;
}

// The camera, written by the base into this frame's uniform buffer.
void RayTracePass::Fill(RayTracerParams& params, Gram::VulkanPass::Context ctx)
{
    // The image's own size, not the swapchain's: the ray tracer fills the target, whatever the window.
    const vk::Extent2D extent = m_OutputColor->GetImage().GetExtent();

    const float yaw   = glm::radians(m_CameraControls.Yaw);
    const float pitch = glm::radians(m_CameraControls.Pitch);

    const glm::vec3 forward = glm::normalize(glm::vec3(std::cos(pitch) * std::sin(yaw), std::sin(pitch), -std::cos(pitch) * std::cos(yaw)));
    const glm::vec3 right   = glm::normalize(glm::cross(forward, glm::vec3(0.0f, 1.0f, 0.0f)));   // lumea are Y în sus
    const glm::vec3 up      = glm::cross(right, forward);

    // One unit = 1 m. The focal length a full-frame camera (a 24 mm tall sensor) needs for this FOV, and
    // the lens's radius at this f-stop: N = focal length / aperture diameter, so radius = f / (2N).
    constexpr float sensorHeight = 0.024f;
    const     float tanHalfFovY  = std::tan(glm::radians(m_CameraControls.FovY) * 0.5f);
    const     float focalLength  = (sensorHeight * 0.5f) / tanHalfFovY;
    // With the post-process depth of field, the ray tracer stays a pinhole: everything sharp, blurred afterwards.
    const     float lensRadius   = m_CameraControls.PostProcessDoF ? 0.0f : focalLength / (2.0f * m_CameraControls.FStop) * m_CameraControls.BokehScale;

    params = RayTracerParams {
        .Position            = m_CameraControls.Position,      .TanHalfFovY  = tanHalfFovY,
        .Right               = right,                          .Aspect       = static_cast<float>(extent.width) / static_cast<float>(extent.height),
        .Up                  = up,                             .SphereCount  = static_cast<uint32_t>(m_Spheres.size()),
        .Forward             = forward,                        .FrameIndex   = m_FrameCounter++,
        .Samples             = m_Quality.Samples,              .SampleScale  = 1.0f / static_cast<float>(m_Quality.Samples),
        .MaxBounces          = m_CameraControls.MaxBounces,    .LensRadius   = lensRadius,
        .FocusDistance       = m_CameraControls.FocusDistance,
        .NodeCount           = static_cast<uint32_t>(m_Nodes.size()),   // both trees: the spheres' [0, TriangleRoot), the triangles' after
        .UseBvh              = m_UseBvh ? 1u : 0u,
        .LargeCount          = m_LargeSpheresCount,
        .DebugView           = m_DebugView,
        .DebugWholePath      = m_DebugWholePath ? 1u : 0u,
        .BoxThreshold        = m_BoxThreshold,
        .SphereThreshold     = m_SphereThreshold,
        .TriangleCount       = static_cast<uint32_t>(m_Triangles.size()),
        .TriangleRoot        = m_TriangleRoot,
        .LightCount          = static_cast<uint32_t>(m_Lights.size()),
        .SkyStrength         = m_SkyStrength,
        .DiffuseBounces      = m_CameraControls.DiffuseBounces,
        .GlossyBounces       = m_CameraControls.GlossyBounces,
        .TransmissionBounces = m_CameraControls.TransmissionBounces,
        .Caustics            = m_CameraControls.Caustics ? 1u : 0u,
        .AreaLightFirst      = m_AreaLightFirst,
        .AreaLightCount      = m_AreaLightCount,
        .AreaLightPower      = m_AreaLightPower,
    };
}

// The pipeline and both sets are bound: upload this frame's buffers, then one thread per pixel, 8x8 per group.
bool RayTracePass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    if(!Upload<SphereData>  (ctx, RayTracerParams::SpheresBinding,   m_Spheres))         return false;
    if(!Upload<MaterialData>(ctx, RayTracerParams::MaterialsBinding, m_Materials))       return false;
    if(!Upload<LightData>   (ctx, RayTracerParams::LightsBinding,    m_Lights))          return false;
    if(!Upload<BVHNode>     (ctx, RayTracerParams::NodesBinding,     m_Nodes))           return false;
    if(!Upload<TriangleData>(ctx, RayTracerParams::TrianglesBinding, m_Triangles))       return false;

    const vk::Extent2D extent = m_OutputColor->GetImage().GetExtent();
    cmd.dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);

    // No transition back: whoever reads the outputs next (Accumulate, DepthOfField) brings them into its own layout.
    return true;
}

// What actually ran, not what's ticked: FSR 1 only runs below 100% (UsesFsr), the resolution is the output's own.
void RayTracePass::AppendBenchmarkSettings(Gram::BenchmarkRecorder::Settings& settings) const
{
    auto add = [&settings](std::string key, std::string value) { settings.push_back({ std::move(key), std::move(value) }); };
    const vk::Extent2D extent = m_OutputColor ? m_OutputColor->GetImage().GetExtent() : vk::Extent2D {};

    add("ray_tracer_resolution", std::format("{}x{}", extent.width, extent.height));
    add("render_scale",          std::format("{:.0f}%", m_Quality.RenderScale * 100.0f));
    add("fsr",                   UsesFsr() ? std::format("on, sharpening {:.2f}", m_Quality.Sharpening) : "off");
    constexpr std::array curves { "none", "Reinhard", "ACES", "AgX" };
    add("tone_mapping",          std::format("{}, exposure {:+.1f} EV, contrast {:.2f}, saturation {:.2f}", curves[static_cast<uint32_t>(m_ToneMapping.Curve)], m_ToneMapping.Exposure, m_ToneMapping.Contrast, m_ToneMapping.Saturation));
    add("samples_per_frame",     std::to_string(m_Quality.Samples));
    add("max_bounces",           std::format("{} (diffuse {}, glossy {}, transmission {})", m_CameraControls.MaxBounces, m_CameraControls.DiffuseBounces, m_CameraControls.GlossyBounces, m_CameraControls.TransmissionBounces));
    add("caustics",              m_CameraControls.Caustics ? "on" : "off");
    add("depth_of_field",        m_CameraControls.PostProcessDoF ? "post-process" : "lens");
    add("spheres",               std::to_string(m_Spheres.size()));
    add("triangles",             std::to_string(m_Triangles.size()));
    add("lights",                std::to_string(m_Lights.size()));
    add("sky_strength",          std::format("{:.2f}", m_SkyStrength));
    add("sky_sun",               m_SkySun.Found ? (m_UseSkySun ? "on" : "off") : "none");
    add("bvh",                   !m_UseBvh ? "off" : m_TreeStrategy == BVHTree::Strategy::Sah ? "SAH" : "Midpoint");
    add("bvh_triangle_tree",      std::format("{} nodes, depth {}, fullest leaf {}, {}", m_TriangleTreeStats.Nodes, m_TriangleTreeStats.MaxDepth, m_TriangleTreeStats.MaxLeafSize, m_TriangleTreeStats.Error.empty() ? "valid" : "invalid"));
    add("bvh_sphere_tree",       std::format("{} nodes, depth {}, fullest leaf {}, {}", m_SphereTreeStats.Nodes, m_SphereTreeStats.MaxDepth, m_SphereTreeStats.MaxLeafSize, m_SphereTreeStats.Error.empty() ? "valid" : "invalid"));
}

#ifdef GRAM_IMGUI_ENABLED
void RayTracePass::DrawRayTracerUI()
{
    if (ImGui::CollapsingHeader("BVH", ImGuiTreeNodeFlags_DefaultOpen))
    {
        const BVHTree::Stats& s = m_SphereTreeStats;
        ImGui::Text("spheres: %u nodes, %u leaves, depth %u, fullest leaf %u", s.Nodes, s.Leaves, s.MaxDepth, s.MaxLeafSize);
        ImGui::Text("spheres: built in %.3f ms", s.BuildMs);
        if (s.Error.empty()) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "valid");
        else                 ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "invalid: %s", s.Error.c_str());

        const BVHTree::Stats& t = m_TriangleTreeStats;
        ImGui::Text("triangles: %u nodes, %u leaves, depth %u, fullest leaf %u", t.Nodes, t.Leaves, t.MaxDepth, t.MaxLeafSize);
        ImGui::Text("triangles: built in %.3f ms", t.BuildMs);
        if (s.Error.empty()) ImGui::TextColored(ImVec4(0.4f, 0.9f, 0.4f, 1.0f), "valid");
        else                 ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "invalid: %s", t.Error.c_str());

        // Off: every ray tests every sphere (the old loop); on: through the tree. The same image either way.
        int strategy = static_cast<int>(m_TreeStrategy);
        if (ImGui::Combo("Build", &strategy, "Midpoint\0SAH\0"))   // rebuilt next frame; the image stays the same
        {
            m_TreeStrategy = static_cast<BVHTree::Strategy>(strategy);
            m_RebuildTree  = true;
        }

        if (ImGui::Checkbox("Use BVH", &m_UseBvh)) m_SceneChanged = true;
        ImGui::SameLine();
        // The heat map: what the ray through each pixel tested on its way through the tree, instead of the image.
        // The accumulation would blend new colors in slowly, so every change here restarts it.
        int view = static_cast<int>(m_DebugView);
        if (ImGui::Combo("Show cost", &view, "Off\0Box tests\0Sphere tests\0Both (boxes red, spheres blue)\0"))
        {
            m_DebugView    = static_cast<uint32_t>(view);
            m_SceneChanged = true;
        }

        if (m_DebugView != 0)
        {
            // Off: the camera's ray only, shaded by what it hit. On: every bounce of the path, averaged over frames.
            if (ImGui::Checkbox("Whole path (every bounce)", &m_DebugWholePath)) m_SceneChanged = true;
        }

        // The threshold is the color scale: that many tests = full color (red, or red/blue for Both); past it, white.
        // Logarithmic: a whole path without the BVH reaches thousands (486 spheres per bounce).
        const uint32_t minTests = 1, maxBoxTests = 2000, maxSphereTests = 5000;
        if (m_DebugView == 1 || m_DebugView == 3)
        {
            if (ImGui::SliderScalar("Box threshold", ImGuiDataType_U32, &m_BoxThreshold, &minTests, &maxBoxTests, nullptr, ImGuiSliderFlags_Logarithmic)) m_SceneChanged = true;
        }
        if (m_DebugView == 2 || m_DebugView == 3)
        {
            if (ImGui::SliderScalar("Sphere threshold", ImGuiDataType_U32, &m_SphereThreshold, &minTests, &maxSphereTests, nullptr, ImGuiSliderFlags_Logarithmic)) m_SceneChanged = true;
        }
        ImGui::Text("%u large sphere(s) outside the tree", m_LargeSpheresCount);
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
    ImGui::SameLine();

    if (ImGui::Button("Generate Scene"))
    {
        GenerateBookScene(); changed = true;
    }

    // What makes a frame expensive: pixels (the render scale squared: 50% is a quarter of the screen's pixels,
    // 200% is SSAA 2x, four times as many), rays per pixel
    // per frame (samples), and the length of each ray's path (bounces).
    if (ImGui::CollapsingHeader("Quality", ImGuiTreeNodeFlags_DefaultOpen))
    {
        constexpr std::array scales { 0.5f, 0.67f, 0.75f, 1.0f, 2.0f, 4.0f };
        constexpr std::array names  { "50% (upscaled)", "67% (upscaled)", "75% (upscaled)", "100%", "200% (SSAA 2x)", "400% (SSAA 4x)" };
        int scale = static_cast<int>(std::ranges::find(scales, m_Quality.RenderScale) - scales.begin());
        if (ImGui::Combo("Render scale", &scale, names.data(), static_cast<int>(names.size())))
        {
            m_Quality.RenderScale = scales[scale];   // the images are recreated next frame, which resets the accumulation
        }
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
    }

    // The lights are entities (DirectionalLight, edited in the Inspector); here, what isn't one: the sky's share.
    if (ImGui::CollapsingHeader("Lights", ImGuiTreeNodeFlags_DefaultOpen))
    {
        ImGui::TextDisabled("%zu of %u lights", m_Lights.size(), m_LightCount);
        changed |= ImGui::SliderFloat("Sky strength", &m_SkyStrength, 0.0f, 2.0f, "%.2f");   // 0: the sky lights nothing, only our lights do
        ImGui::BeginDisabled(!m_SkySun.Found);
        changed |= ImGui::Checkbox("Sun from the sky", &m_UseSkySun);   // off: the sky without its sun (its pixels stay painted over)
        ImGui::EndDisabled();
        if (m_SkySun.Found) ImGui::TextDisabled("%.1f W/m2, %.2f degrees wide, %.0f degrees high", (m_SkySun.Irradiance.r + m_SkySun.Irradiance.g + m_SkySun.Irradiance.b) / 3.0f, m_SkySun.Angle, glm::degrees(std::asin(-m_SkySun.Direction.y)));
        else                ImGui::TextDisabled("no sun found in the sky");
    }

    // The ToneMapping pass, after the accumulation: changing it doesn't reset it (no `changed`), the curve is
    // applied to the image already gathered. None clips at 1, as without the pass (its Profiler checkbox).
    if (ImGui::CollapsingHeader("Tone mapping", ImGuiTreeNodeFlags_DefaultOpen))
    {
        constexpr std::array curves { "None (clip at 1)", "Reinhard", "ACES (Narkowicz)", "AgX (Blender)" };
        int curve = static_cast<int>(m_ToneMapping.Curve);
        if (ImGui::Combo("Curve", &curve, curves.data(), static_cast<int>(curves.size()))) m_ToneMapping.Curve = static_cast<ToneCurve>(curve);
        ImGui::SliderFloat("Exposure (EV)",    &m_ToneMapping.Exposure,   -3.0f, 3.0f, "%+.1f");
        ImGui::SliderFloat("Contrast (Power)",   &m_ToneMapping.Contrast,    0.5f, 2.0f, "%.2f");
        ImGui::SliderFloat("Saturation (Sat)", &m_ToneMapping.Saturation,  0.0f, 2.0f, "%.2f");
    }

    if (ImGui::CollapsingHeader("Camera", ImGuiTreeNodeFlags_CollapsingHeader | ImGuiTreeNodeFlags_DefaultOpen))
    {
        CameraControls& c = m_CameraControls;
        changed |= ImGui::DragFloat3  ("Camera Position"       , &c.Position.x   , 0.05f);
        changed |= ImGui::DragFloat   ("Camera Yaw"            , &c.Yaw          , 0.05f);
        changed |= ImGui::DragFloat   ("Camera Pitch"          , &c.Pitch        , 0.05f, -89.0f, 89.0f);   // la ±90, „înainte” devine paralel cu „sus” și produsul vectorial dă zero
        changed |= ImGui::SliderFloat ("Camera FOV"            , &c.FovY         , +10.00f, 120.00f);
        changed |= ImGui::SliderFloat ("Camera F-Stop"         , &c.FStop        , 1.4f, 22.0f, "f/%.1f");
        changed |= ImGui::DragFloat   ("Camera Focus Distance" , &c.FocusDistance, 0.01f, 0.1f, 100.0f, "%.2f m");
        // Logarithmic: 1-2x and 50-100x are equally easy to reach.
        changed |= ImGui::SliderFloat ("Camera Bokeh Scale"    , &c.BokehScale   , 1.0f, 100.0f, "%.1fx", ImGuiSliderFlags_Logarithmic);
        changed |= ImGui::Checkbox    ("Depth of Field as Post-Process", &c.PostProcessDoF);
    }

    if (changed) m_SceneChanged = true;
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #ifdef GRAM_VULKAN_RENDERER
