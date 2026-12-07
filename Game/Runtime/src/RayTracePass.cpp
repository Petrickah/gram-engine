#include "Components.generated.hpp"
#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanImage.hpp"
#include "Gram/Renderer/VulkanPipeline.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"
#include "Gram/Scripting/ECS/ObjectID.hpp"
#include "Gram/Scripting/ECS/World.hpp"

#include "RayTracePass.hpp"
#include "Gram/Scripting/Math/AABB.hpp"
#include "Passes.generated.hpp"

#include <algorithm>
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
    CreateBuffer<InstanceData>(device, RayTracerParams::InstancesBinding, m_InstanceCount);

    // The meshes, once: Vertices, Primitives and Geometries (and, in Task 5.4, each geometry's BLAS in m_Forest).
    PackGeometries(device);

    // A binary tree over N primitives has at most 2N - 1 nodes: every tree of the forest, at its largest.
    uint64_t staticPrimitives = 0;
    for (const GeometryData& g : m_Geometries) staticPrimitives += g.PrimitiveCount;
    CreateBuffer<BVHNode>     (device, RayTracerParams::NodesBinding, static_cast<uint32_t>(2 * (m_SphereCount + m_InstanceCount + staticPrimitives)));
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

    const Gram::BVHTree::Stats& stats = forest.GetTrees().back().Stats;
    GramInfo("{}: {} nodes, {} leaves, depth {}, fullest leaf {}", what, stats.Nodes, stats.Leaves, stats.MaxDepth, stats.MaxLeafSize);
    GramInfo("{}: built in {} ms", what, stats.BuildMs);
    if (!stats.Error.empty()) GramWarning("{}: invalid tree: {}", what, stats.Error);
    return root;
}

// Every MeshStore object as a geometry the GPU keeps: its vertices (object space) after the ones before it, its
// triangles as 3 absolute indices into them, and a GeometryData saying where they are. Uploaded once, device-local:
// nothing here moves; an object is placed in the world by its instance (m_Instances, every frame).
void RayTracePass::PackGeometries(Gram::VulkanDevice& device)
{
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
                .Position0 = geometry.Vertices[geometry.Indices[i + 0]].Position, .Vertex0 = firstVertex + geometry.Indices[i + 0],
                .Position1 = geometry.Vertices[geometry.Indices[i + 1]].Position, .Vertex1 = firstVertex + geometry.Indices[i + 1],
                .Position2 = geometry.Vertices[geometry.Indices[i + 2]].Position, .Vertex2 = firstVertex + geometry.Indices[i + 2],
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
    for (uint32_t i = 0; i < m_Geometries.size(); i++)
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

    CreateStaticBuffer<VertexData>   (device, RayTracerParams::VerticesBinding,   vertices);
    // The primitives are also what each geometry's hardware BLAS is built from (Task 5.5): with ray queries, reached by address.
    CreateStaticBuffer<PrimitiveData>(device, RayTracerParams::PrimitivesBinding, primitives, /*buildInput*/ true);
    CreateStaticBuffer<GeometryData> (device, RayTracerParams::GeometriesBinding, m_Geometries);
    GramInfo("RayTracePass: {} geometries, {} vertices, {} primitives, uploaded once", m_Geometries.size(), vertices.size(), primitives.size());

    if (device.HasRayQuery()) BuildBlases(device);
}

// The GPU's copy of the scene, rebuilt from the World every frame: one material per sphere, in the
// same order, so sphere i's material is element i; then one per Mesh entity, which its instance points at.
// Returns whether it differs from the last frame's.
bool RayTracePass::PackScene()
{
    std::vector<SphereData>   spheres;
    std::vector<MaterialData> materials;
    std::vector<InstanceData> instances;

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
        const bool emissive = glm::any(glm::greaterThan(material->Emission, glm::vec3(0.0f)));
        materials.push_back(ToMaterialData(*material));
        materials.back().Sampled = emissive ? 1u : 0u;

        const uint32_t materialIndex = static_cast<uint32_t>(materials.size() - 1);

        glm::mat4 M = glm::identity<glm::mat4>();
        const Gram::Transform* t = m_World.Get<Gram::Transform>(entity);
        if (t) M 
            = glm::translate(M, t->Position)
            * glm::rotate(M, glm::radians(t->Rotation.z), glm::vec3(0.0f, 0.0f, 1.0f))
            * glm::rotate(M, glm::radians(t->Rotation.y), glm::vec3(0.0f, 1.0f, 0.0f))
            * glm::rotate(M, glm::radians(t->Rotation.x), glm::vec3(1.0f, 0.0f, 0.0f))
            * glm::scale(M, t->Scale)
            ;

        // The mesh as an instance of its geometry: the TLAS's leaves. Only a geometry with a BLAS: one without
        // primitives (an "o" with no faces) has nothing to walk into.
        if (m_Geometries[m.Object].Root != BVHTree::NoRoot)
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

    if (full) GramWarning("RayTracePass: the scene has more than {} meshes or {} materials, the rest isn't drawn", m_InstanceCount, m_MaterialCount);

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
    const bool instancesChanged = differs(instances, m_PackedInstances);
    const bool materialsChanged = differs(materials, m_Materials);
    const bool lightsChanged    = differs(lights,    m_Lights);
    const bool rebuild          = std::exchange(m_RebuildTree, false);   // the Build combo: the spheres' tree and the TLAS, read once
    m_PackedSpheres    = spheres;
    m_PackedInstances  = instances;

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

        m_Forest.Truncate(m_TlasStart);
        m_TlasDirty = true;
        m_TlasRoot  = BuildTree("TLAS", m_Forest, std::span(instances), m_TreeStrategy, boxOf, centroidOf);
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

// Before the base binds the images: the outputs follow the scene's size (a resize recreates them, which the
// base sees as a new generation), and the World becomes this frame's spheres, materials and tree.
bool RayTracePass::OnPrepare(Gram::VulkanPass::Context ctx)
{
    GramCheck(m_OutputColor && m_OutputAlbedo && m_OutputNormal && m_OutputDepth && m_Target, "RayTracePass: at least one of the images were nullptr");

    if (PackScene()) m_SceneChanged = true;

    if (m_TlasDirty && ctx.Device.HasRayQuery()) BuildTlas(ctx.Device);

    // The ray query variant only with a TLAS bound: a scene without meshes (book, furnace) stays on the plain one,
    // whose shader doesn't declare `Scene`. A change of path restarts the accumulation (two paths, one image).
    const bool rayQuery = m_UseRayQuery && m_Tlas.IsValid() && HasRayQueryPipeline();
    if (rayQuery != IsUsingRayQuery()) m_SceneChanged = true;
    UseRayQuery(rayQuery);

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

    // One unit = 1 m. The focal length a full-frame camera (a 24 mm tall sensor) needs for this FOV, and
    // the lens's radius at this f-stop: N = focal length / aperture diameter, so radius = f / (2N).
    constexpr float sensorHeight = 0.024f;
    const     float tanHalfFovY  = std::tan(fovy * 0.5f);
    const     float focalLength  = (sensorHeight * 0.5f) / tanHalfFovY;
    // With the post-process depth of field, the ray tracer stays a pinhole: everything sharp, blurred afterwards.
    const     float lensRadius   = m_CameraControls.PostProcessDoF ? 0.0f : focalLength / (2.0f * fstop) * bokeh;

    // The accumulation starts over with a changed scene or new outputs (a resize, a render scale): their old content is gone.
    const bool     restart           = std::exchange(m_SceneChanged, false) || m_OutputGeneration != m_OutputColor->GetGeneration();
    m_OutputGeneration               = m_OutputColor->GetGeneration();
    const uint32_t accumulatedFrames = m_Accumulation ? m_Accumulation(restart) : 0u;

    params = RayTracerParams
    {
        .Position            = position, .TanHalfFovY  = tanHalfFovY,
        .Right               = right,                                                                .Aspect       = static_cast<float>(extent.width) / static_cast<float>(extent.height),
        .Up                  = up,                                                                   .SphereCount  = static_cast<uint32_t>(m_Spheres.size()),
        .Forward             = forward,                                                              .FrameIndex   = m_FrameCounter++,
        .Samples             = m_Quality.Samples,                                                    .SampleScale  = 1.0f / static_cast<float>(m_Quality.Samples),
        .MaxBounces          = m_CameraControls.MaxBounces,                                          .LensRadius   = lensRadius,
        .FocusDistance       = focus,
        .NodeCount           = static_cast<uint32_t>(m_Forest.Size()),   // every tree of the forest
        .UseBvh              = m_UseBvh ? 1u : 0u,
        .LargeCount          = m_LargeSpheresCount,
        .DebugView           = m_DebugView,
        .DebugWholePath      = m_DebugWholePath ? 1u : 0u,
        .BoxThreshold        = m_BoxThreshold,
        .SphereThreshold     = m_SphereThreshold,
        .LightCount          = static_cast<uint32_t>(m_Lights.size()),
        .SkyStrength         = m_SkyStrength,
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
    };
}

// The pipeline and both sets are bound: upload this frame's buffers, then one thread per pixel, 8x8 per group.
bool RayTracePass::OnRecord(vk::CommandBuffer cmd, Gram::VulkanPass::Context ctx)
{
    if(!Upload<SphereData>  (ctx, RayTracerParams::SpheresBinding,   m_Spheres))         return false;
    if(!Upload<MaterialData>(ctx, RayTracerParams::MaterialsBinding, m_Materials))       return false;
    if(!Upload<LightData>   (ctx, RayTracerParams::LightsBinding,    m_Lights))          return false;
    if(!Upload<InstanceData>(ctx, RayTracerParams::InstancesBinding, m_Instances))       return false;
    // The nodes only when the forest changed (this frame in flight's copy is older): the dragon's BLAS is 7 MB.
    if(!Upload<BVHNode>     (ctx, RayTracerParams::NodesBinding,     AsBVHNodes(m_Forest.GetNodes()), m_NodesVersion))     return false;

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

    add("ray_tracing_path",      IsUsingRayQuery() ? "compute, ray query" : "compute");   // the meshes through the TLAS (Task 5.5), or the BVH walked by the shader
    add("ray_tracer_resolution", std::format("{}x{}", extent.width, extent.height));
    add("render_scale",          std::format("{:.0f}%", m_Quality.RenderScale * 100.0f));
    add("fsr",                   UsesFsr() ? std::format("on, sharpening {:.2f}", m_Quality.Sharpening) : "off");
    constexpr std::array curves { "none", "Reinhard", "ACES", "AgX" };
    add("tone_mapping",          std::format("{}, exposure {:+.1f} EV, contrast {:.2f}, saturation {:.2f}", curves[static_cast<uint32_t>(m_ToneMapping.Curve)], m_ToneMapping.Exposure, m_ToneMapping.Contrast, m_ToneMapping.Saturation));
    add("samples_per_frame",     std::to_string(m_Quality.Samples));
    add("max_bounces",           std::format("{} (diffuse {}, glossy {}, transmission {})", m_CameraControls.MaxBounces, m_CameraControls.DiffuseBounces, m_CameraControls.GlossyBounces, m_CameraControls.TransmissionBounces));
    add("caustics",                  m_CameraControls.Caustics ? "on" : "off");
    if (m_MarkNonFinite) add("mark_non_finite", "on");   // magenta pixels in the capture: not an image to compare
    add("depth_of_field",        m_CameraControls.PostProcessDoF ? "post-process" : "lens");
    add("spheres",               std::to_string(m_Spheres.size()));
    uint64_t triangles = 0;   // every instance's: what the rays can hit, a mesh drawn twice counted twice
    for (const InstanceData& instance : m_Instances) triangles += m_Geometries[instance.Geometry].PrimitiveCount;
    add("triangles",             std::to_string(triangles));
    add("lights",                std::to_string(m_Lights.size()));
    add("sky_strength",          std::format("{:.2f}", m_SkyStrength));
    add("sky_sun",               m_SkySun.Found ? (m_UseSkySun ? "on" : "off") : "none");
    add("bvh",                   !m_UseBvh ? "off" : m_TreeStrategy == BVHTree::Strategy::Sah ? "SAH" : "Midpoint");
    const BVHTree::Stats forest = m_Forest.GetStats();
    add("bvh_forest",            std::format("{} trees, {} nodes, depth {}, fullest leaf {}, {}", forest.Trees, forest.Nodes, forest.MaxDepth, forest.MaxLeafSize, forest.Error.empty() ? "valid" : "invalid"));
}

void RayTracePass::BuildBlases(Gram::VulkanDevice &device)
{
    vk::Device logical = static_cast<vk::Device>(device.GetLogicalDevice());

    const vk::detail::DispatchLoaderDynamic &dispatch = device.GetDispatch();
    const vk::DeviceAddress primitives = GetStaticBuffer(RayTracerParams::PrimitivesBinding).GetDeviceAddress();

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
                    .vertexData   = { .deviceAddress = primitives + g.FirstPrimitive * sizeof(PrimitiveData) },
                    .vertexStride = 16,
                    .maxVertex    = 3 * g.PrimitiveCount - 1,
                    .indexType    = vk::IndexType::eNoneKHR
                }
            },
            .flags = vk::GeometryFlagBitsKHR::eOpaque
        };

        vk::AccelerationStructureBuildGeometryInfoKHR asBuildGeometryInfo
        {
            .type          = vk::AccelerationStructureTypeKHR::eBottomLevel,
            .flags         = vk::BuildAccelerationStructureFlagBitsKHR::ePreferFastTrace,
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
            return vk::Result::eSuccess;
        });
        GramCheckVoid(built == vk::Result::eSuccess, "{}: {} triangles, the BLAS build failed ({})", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, vk::to_string(built));

        GramInfo("{}: {} triangles, BLAS {:.1f} MB, scratch {:.1f} MB", m_MeshStore.GetObjects()[index].Name, g.PrimitiveCount, sizes.accelerationStructureSize / 1048576.0, sizes.buildScratchSize / 1048576.0);

        m_Blases.push_back(std::move(blas));
    }
}

void RayTracePass::BuildTlas(Gram::VulkanDevice &device)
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

    std::vector<vk::AccelerationStructureInstanceKHR> instancesVector;
    for (uint32_t index = 0; index < m_Instances.size(); index++)
    {
        // An empty geometry has no BLAS (address 0): its instance is left out. The custom index stays the position
        // in m_Instances, so the ones that remain still find their data.
        if (!m_Blases[m_Instances[index].Geometry].IsValid()) continue;

        instancesVector.push_back({
            .transform                              = mat(m_Instances[index].ObjectToWorld),
            .instanceCustomIndex                    = index,
            .mask                                   = 0xFF,
            .instanceShaderBindingTableRecordOffset = 0,
            .flags                                  = static_cast<VkGeometryInstanceFlagsKHR>(vk::GeometryInstanceFlagBitsKHR::eTriangleFacingCullDisable),
            .accelerationStructureReference         = m_Blases[m_Instances[index].Geometry].GetDeviceAddress()
        });
    }

    // A scene without meshes (book, furnace): no TLAS; the shader must not trace against one (step 3 checks IsValid).
    if (instancesVector.empty())
    {
        m_Tlas          = {};
        m_TlasInstances = {};
        return;
    }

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
    
    // 3. The sizes: the count is the instances actually in the buffer.
    const uint32_t instanceCount = static_cast<uint32_t>(instancesVector.size());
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

    // The shader's `Scene`: every frame's set points at the new TLAS (no frame uses them now, see the wait above).
    SetAccelerationStructure(device, RayTracerParams::SceneBinding, m_Tlas);

    GramInfo("TLAS: {} instances, TLAS {:.1f} KB, scratch {:.1f} KB, at 0x{:x}", instanceCount, sizes.accelerationStructureSize / 1024.0, sizes.buildScratchSize / 1024.0, m_Tlas.GetDeviceAddress());
}

#ifdef GRAM_IMGUI_ENABLED
void RayTracePass::DrawRayTracerUI()
{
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
                    const BVHTree::Stats& t = tree.Stats;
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

        // Off: every ray tests every sphere (the old loop); on: through the tree. The same image either way.
        int strategy = static_cast<int>(m_TreeStrategy);
        if (ImGui::Combo("Build", &strategy, "Midpoint\0SAH\0"))   // rebuilt next frame; the image stays the same
        {
            m_TreeStrategy = static_cast<BVHTree::Strategy>(strategy);
            m_RebuildTree  = true;
        }

        // The meshes through the hardware's TLAS (RayQuery, the shader's GRAM_RAY_QUERY variant) instead of the
        // forest's walk; only where the device has ray queries. OnPrepare restarts the accumulation when it switches.
        ImGui::BeginDisabled(!HasRayQueryPipeline());
        ImGui::Checkbox("Ray queries", &m_UseRayQuery);
        ImGui::EndDisabled();
        if (!HasRayQueryPipeline()) ImGui::SetItemTooltip("This device has no ray queries");
        else if (m_UseRayQuery && !IsUsingRayQuery()) { ImGui::SameLine(); ImGui::TextDisabled("(no meshes: compute)"); }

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
        changed |= ImGui::Checkbox("Depth of Field as Post-Process", &c.PostProcessDoF);
    }

    if (changed) m_SceneChanged = true;
}
#endif // #ifdef GRAM_IMGUI_ENABLED

#endif // #ifdef GRAM_VULKAN_RENDERER
