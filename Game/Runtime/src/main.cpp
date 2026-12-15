#include "Gram/EntryPoint.hpp"
#include "Gram/Application/GLFWApplication.hpp"
#include "Gram/Logging/GramLogger.hpp"
#include "Gram/Renderer/VulkanRenderTarget.hpp"
#include "Gram/Renderer/VulkanShader.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"
#include "Gram/Scripting/ECS/ObjectID.hpp"
#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/GameAPI.hpp"
#include "Gram/Editor/Editor.hpp"
#include "Gram/Editor/InspectorPanel.hpp"

#include "Components.generated.hpp"
#include "Passes.generated.hpp"
#include "PostProcessPass.hpp"
#include "RayTracingPass.hpp"
#include "RayTracingScene.hpp"
#include "DenoisePass.hpp"
#include "TemporalPass.hpp"
#include "DlssRRPass.hpp"
// #include "TrianglePass.hpp"

#include <array>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <imgui.h>
#include <memory>
#include <random>
#include <unordered_map>
#include <ranges>
#include <vector>

static Gram::Material ToMaterialComponent(const Gram::MeshStore::Material& material)
{
    return Gram::Material
    {
        .Albedo        = material.Albedo,
        .Metallic      = material.Metallic,
        .Emission      = material.Emission,
        .Roughness     = material.Roughness,
        .Transmission  = material.Transmission.x,
        .Ior           = material.Ior,
        .Transparency  = 1.0f - material.Dissolve,   // the Cornell box's pane: Alpha 0.25, three rays in four pass straight through
        .AlbedoTexture = material.AlbedoTexture,
        .AlphaTexture  = material.AlphaTexture,
        .BumpTexture   = material.BumpTexture,
        .BumpStrength  = material.BumpStrength,
        .NormalTexture    = material.NormalTexture,
        .SpecularTexture  = material.SpecularTexture,
        .EmissionTexture  = material.EmissionTexture,
        .EmissionStrength = material.EmissionStrength,
        .Lamp             = material.Lamp,
    };
}

// The scenes exported from Blender (Content/scenes/<name>/), with what the .obj doesn't carry: the camera (Blender's,
// converted as above CameraControls) and the World. Picked at startup with GRAM_SCENE=<name>, random-objects by default.
struct SceneSetup
{
    std::string_view Name;
    Gram::Transform  Transform;
    Gram::Camera     Camera;
    SkySetup         Sky;
    bool             Caustics = false;               // the sun off a reflection or through glass onto a diffuse surface: fireflies
    bool             FromFile = true;                // Content/scenes/<Name>/<Name>.obj; false: Populate makes it
    std::string_view Folder;                         // the scene's folder under scenes/ when it isn't <Name> (Bistro's two share one)
    std::string_view File;                           // the .obj, relative to it, when it isn't <Name>.obj
    void           (*Populate)(Gram::World&) = nullptr;
    float            Scale        = 1.0f;            // the file's units to metres (Sponza's centimetres: 0.01)
    bool             RandomColors = false;           // every material a plain diffuse of its own colour (untextured Sponza, Task 5.12 step 1)
    float            Exposure     = 0.0f;            // the tone mapping's starting exposure, EV (Sponza's atrium, lit through its roof: +3); the auto exposure's compensation once it exists
    std::vector<std::string_view> LampBulbs;        // materials that glow in the scene but not in the file: a warm bulb's emission and a PointLight (Bistro's street lights)
    std::vector<std::string_view> LampShades;       // materials left out by shadow rays: the glass around a lamp's light
    std::vector<std::string_view> LampSpots;        // like LampBulbs, a SpotLight instead: a spotlight's lens, shining along its normal
    float            LampPower    = 40.0f;           // the lamps' lights' starting power, W (the panel's Lamp power)
    float            LampTemperature = 0.0f;         // their starting colour temperature, K (the panel's Lamp temperature); 0: their own colours
    float            IndirectClamp   = 0.0f;         // the panel's starting Indirect clamp; 0 = off (the test scenes: a clamp would hide what they measure)
    // ReSTIR's starting modes (the panel's Light sampling and Global illumination). The scenes with many lights take
    // DI temporal + GI spatial, the closest to the truth through DLSS RR (docs/interlude-5.5-why-restir.md); the test
    // scenes keep NEE, the path tracer the others are measured against.
    RayTracingScene::LightSampling LightSampling = RayTracingScene::LightSampling::Nee;
    RayTracingScene::GiSampling    GiSampling    = RayTracingScene::GiSampling::Off;
};

// A material's colour while its textures aren't loaded: picked from its name, so one material has one colour wherever
// it's used and from run to run. Mid-range, so neither black nor white hides the lighting.
// GRAM_SCENE_STATS=1 (Task 5.12, Bistro's cost per pixel): what instancing and one BLAS per group would change.
// Parts = the objects as loaded (one BLAS each: a group cut per material); groups = the parts of one "g"/"o" together
// (one BLAS with a geometry per material). Copies: parts with the same vertex count, indices and UVs (unchanged by a
// move or a rotation, so a copy placed elsewhere has the same), an upper bound: the positions aren't checked.
// Overlap: a random line through the scene's box crosses box i with probability area_i / area_scene (Cauchy), so
// the sum of the ratios is how many instance boxes a ray crosses on average, before the BLAS walks start.
static void LogSceneStats(const Gram::MeshStore& store)
{
    const auto& objects   = store.GetObjects();
    const auto& materials = store.GetMaterials();

    const auto hashBytes = [](uint64_t hash, const void* data, size_t size)
    {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < size; i++) hash = (hash ^ bytes[i]) * 0x100000001b3ull;
        return hash;
    };
    const auto shapeKey = [&](const Gram::Geometry& g)
    {
        uint64_t hash = 0xcbf29ce484222325ull;
        const uint64_t counts[2] = { g.Vertices.size(), g.Indices.size() };
        hash = hashBytes(hash, counts, sizeof(counts));
        hash = hashBytes(hash, g.Indices.data(), g.Indices.size() * sizeof(uint32_t));
        for (const Gram::Vertex& v : g.Vertices) hash = hashBytes(hash, &v.UV, sizeof(v.UV));
        return hash;
    };

    struct Group { Gram::AABBBox Box = Gram::AABBBox::EmptyBox(); std::vector<uint64_t> Keys; size_t Triangles = 0; };
    std::unordered_map<std::string, Group>   groups;
    std::unordered_map<uint64_t, size_t>     partShapes;      // key -> copies
    std::unordered_map<uint64_t, size_t>     partShapeTris;   // key -> triangles of one
    Gram::AABBBox scene = Gram::AABBBox::EmptyBox();
    std::vector<std::pair<float, size_t>> partAreas;
    size_t triangles = 0;

    for (size_t i = 0; i < objects.size(); i++)
    {
        const Gram::MeshStore::Object& o = objects[i];
        const Gram::AABBBox box { .Min = o.Geometry.Bounds.Min + o.Pivot, .Max = o.Geometry.Bounds.Max + o.Pivot };
        scene = scene.Grow(box);
        partAreas.emplace_back(Gram::AABBBox::Area(box), i);

        // "<group>.<material>": the loader's name for a group's other parts.
        std::string group = o.Name;
        const std::string suffix = "." + materials[o.Material].Name;
        if (group.size() > suffix.size() && group.ends_with(suffix)) group.resize(group.size() - suffix.size());

        const uint64_t key = shapeKey(o.Geometry);
        Group& g = groups[group];
        g.Box = g.Box.Grow(box);
        g.Keys.push_back(key);
        g.Triangles += o.Geometry.PrimitiveCount();
        partShapes[key]++;
        partShapeTris[key] = o.Geometry.PrimitiveCount();
        triangles += o.Geometry.PrimitiveCount();
    }

    const float sceneArea = Gram::AABBBox::Area(scene);
    float partOverlap = 0.0f;
    for (const auto& [area, i] : partAreas) partOverlap += area / sceneArea;

    float groupOverlap = 0.0f;
    std::unordered_map<uint64_t, size_t> groupShapes;
    size_t uniqueGroupTris = 0;
    for (auto& [name, g] : groups)
    {
        groupOverlap += Gram::AABBBox::Area(g.Box) / sceneArea;
        std::ranges::sort(g.Keys);
        const uint64_t key = hashBytes(0xcbf29ce484222325ull, g.Keys.data(), g.Keys.size() * sizeof(uint64_t));
        if (groupShapes[key]++ == 0) uniqueGroupTris += g.Triangles;
    }
    size_t uniquePartTris = 0;
    for (const auto& [key, tris] : partShapeTris) uniquePartTris += tris;

    GramInfo("scene stats: {} parts in {} groups, {} triangles; the scene's box {:.0f} x {:.0f} x {:.0f}",
             objects.size(), groups.size(), triangles, scene.Max.x - scene.Min.x, scene.Max.y - scene.Min.y, scene.Max.z - scene.Min.z);
    GramInfo("scene stats: instance boxes a ray crosses on average: {:.1f} as parts, {:.1f} as groups", partOverlap, groupOverlap);
    GramInfo("scene stats: unique shapes: {} of {} parts ({} triangles to build, {:.0f}%), {} of {} groups ({} triangles, {:.0f}%)",
             partShapes.size(), objects.size(), uniquePartTris, 100.0 * uniquePartTris / triangles,
             groupShapes.size(), groups.size(), uniqueGroupTris, 100.0 * uniqueGroupTris / triangles);

    std::vector<std::pair<size_t, uint64_t>> mostCopied;
    for (const auto& [key, copies] : partShapes) if (copies > 1) mostCopied.emplace_back(copies, key);
    std::ranges::sort(mostCopied, std::greater{});
    for (size_t k = 0; k < std::min<size_t>(mostCopied.size(), 8); k++)
    {
        for (const Gram::MeshStore::Object& o : objects)
            if (shapeKey(o.Geometry) == mostCopied[k].second)
            {
                GramInfo("scene stats: copied {} times: {} ({} triangles)", mostCopied[k].first, o.Name, o.Geometry.PrimitiveCount());
                break;
            }
    }

    std::ranges::sort(partAreas, std::greater{});
    for (size_t k = 0; k < std::min<size_t>(partAreas.size(), 8); k++)
    {
        const Gram::MeshStore::Object& o = objects[partAreas[k].second];
        GramInfo("scene stats: largest box {:.2f} of the scene's area: {} ({} triangles)", partAreas[k].first / sceneArea, o.Name, o.Geometry.PrimitiveCount());
    }
}

static Gram::Material RandomColorMaterial(const Gram::MeshStore::Material& material)
{
    uint64_t hash = 0xcbf29ce484222325ull;   // FNV-1a
    for (const char c : material.Name) hash = (hash ^ static_cast<uint8_t>(c)) * 0x100000001b3ull;

    std::mt19937 rng(static_cast<uint32_t>(hash ^ (hash >> 32)));
    std::uniform_real_distribution<float> channel(0.15f, 0.85f);
    return Gram::Material { .Albedo = glm::vec3(channel(rng), channel(rng), channel(rng)), .AlphaTexture = material.AlphaTexture };   // the leaves still cut out
}

// The furnace test (3.4i, docs/wave-3-ggx-mis.md): white spheres in a uniform white sky, nothing else. A surface that
// reflects all the light it gets, lit the same from every direction, sends back exactly that light whatever its
// roughness: each sphere should vanish into the sky. Brighter than the sky, darker in its middle, spots or rings:
// a mistake in the BSDF's math. The usual exception, expected: rough metal's rim slightly darker (single-scattering
// GGX loses the light that bounces between microfacets).
static void PopulateFurnace(Gram::World& world)
{
    const auto add = [&](float x, float y, Gram::Material material)
    {
        const Gram::ObjectID entity = world.CreateEntity();
        world.Add<Gram::Sphere>(entity, { .Center = { x, y, 0.0f }, .Radius = 0.8f });
        world.Add<Gram::Material>(entity, material);
    };
    // Top row: diffuse, then metal at roughness 0 to 1. Bottom row: clear glass at roughness 0 to 1 (white, so it
    // absorbs nothing: it should vanish too, but for the light its bounce limits cut and rough GGX's own loss).
    add(-5.0f, 1.0f, Gram::Material { .Albedo = glm::vec3(1.0f) });
    constexpr std::array roughness { 0.0f, 0.25f, 0.5f, 0.75f, 1.0f };
    for (size_t i = 0; i < roughness.size(); i++)
    {
        const float x = -3.0f + 2.0f * static_cast<float>(i);
        add(x,  1.0f, Gram::Material { .Albedo = glm::vec3(1.0f), .Metallic = 1.0f, .Roughness = roughness[i] });
        add(x, -1.0f, Gram::Material { .Albedo = glm::vec3(1.0f), .Roughness = roughness[i], .Transmission = 1.0f, .Ior = 1.5f });
    }
}

// The final scene of Ray Tracing in One Weekend (ch. 14): a ground, a 22x22 grid of small random spheres (diffuse,
// metal or glass), three big ones. A fixed seed: the same scene every time.
static void PopulateBook(Gram::World& world)
{
    std::mt19937 rng(1337);
    auto random      = [&](float lo = 0.0f, float hi = 1.0f) { return std::uniform_real_distribution<float>(lo, hi)(rng); };
    auto randomColor = [&](float lo = 0.0f, float hi = 1.0f) { return glm::vec3(random(lo, hi), random(lo, hi), random(lo, hi)); };

    const auto add = [&](glm::vec3 center, float radius, Gram::Material material)
    {
        const Gram::ObjectID entity = world.CreateEntity();
        world.Add<Gram::Sphere>(entity, { .Center = center, .Radius = radius });
        world.Add<Gram::Material>(entity, material);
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
            else if (choose < 0.95f) add(center, 0.2f, Gram::Material { .Albedo = randomColor(0.5f, 1.0f), .Metallic = 1.0f, .Roughness = std::sqrt(random(0.0f, 0.5f)) });
            else                     add(center, 0.2f, Gram::Material { .Albedo = glm::vec3(1.0f), .Transmission = 1.0f, .Ior = 1.5f });
        }
    }

    add({  0.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = glm::vec3(1.0f), .Transmission = 1.0f, .Ior = 1.5f });
    add({ -4.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = { 0.4f, 0.2f, 0.1f } });
    add({  4.0f, 1.0f, 0.0f }, 1.0f, Gram::Material { .Albedo = { 0.7f, 0.6f, 0.5f }, .Metallic = 1.0f, .Roughness = 0.0f });
}

// The book's camera: from (13, 2, 3) looking at the origin, vfov 20 degrees, focused at 10. Pitch and yaw are the
// inverse of how RayTracingScene::UpdateParams turns them into the forward vector.
static Gram::Camera BookCamera()
{
    return Gram::Camera
    {
        .FovY          = 20.0f,
        .FStop         = 1.8f,    // what CameraControls defaulted to before the Camera component (Task 5.3)
        .FocusDistance = 10.0f,
        .BokehScale    = 1.0f,
    };
}
static Gram::Transform BookTransform()
{
    const glm::vec3 position(13.0f, 2.0f, 3.0f);
    const glm::vec3 forward = glm::normalize(glm::vec3(0.0f) - position);

    return Gram::Transform
    {
        .Position = position,
        .Rotation = glm::vec3(glm::degrees(std::asin(forward.y)), glm::degrees(std::atan2(forward.x, -forward.z)), 0.0f),
        .Scale    = glm::vec3(1.0f)
    };
}

static const std::array<SceneSetup, 9> s_Scenes
{
    // Lit by its HDR sky alone (its three point lights are disabled for rendering in the .blend); its sun becomes a light.
    SceneSetup { .Name      = "random-objects",
                     .Transform = { .Position = { -12.0f, 6.5f, 12.5f }, .Rotation = { -17.5f, 47.5f, 0.0f }, .Scale = glm::vec3(1.0f) },
                     .Camera    = { .FovY = 23.0f, .FStop = 1.8f, .FocusDistance = 12.5f, .BokehScale = 1.0f, },
                     .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false },
    SceneSetup { .Name      = "cubes",
                     .Transform = { .Position = { -12.0f, 6.5f, 12.5f }, .Rotation = { -17.5f, 47.5f, 0.0f }, .Scale = glm::vec3(1.0f) },
                     .Camera    = { .FovY = 23.0f, .FStop = 1.8f, .FocusDistance = 12.5f, .BokehScale = 1.0f },
                     .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false },
    // A closed box lit by the emissive rectangle in its ceiling (an area light), behind a pane of frosted glass at
    // Alpha 0.25; the World a flat 0.05 grey. Blender's camera: (15, 0, 0.5), rotation (90, 0, 90), 50 mm, no depth
    // of field (f/22 here). Caustics on: the light off the metal monkey onto the floor (a fifth of its light), clean
    // here, where the light is a big rectangle and not the sun's half-degree disc.
    SceneSetup { .Name  = "cornell-box-suzanne",
                 .Transform = { .Position = { 15.0f, 0.5f, 0.0f }, .Rotation = { 0.0f, -90.0f, 0.0f }, .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 22.9f, .FStop = 22.0f, .FocusDistance = 15.0f },
                 .Sky       = { .Color = glm::vec3(0.05087609f) }, .Caustics = true },
    SceneSetup { .Name  = "cornell-box-dragon",
                 .Transform = { .Position = { 15.0f, 0.5f, 0.0f }, .Rotation = { 0.0f, -90.0f, 0.0f }, .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 22.9f, .FStop = 22.0f, .FocusDistance = 15.0f },
                 .Sky       = { .Color = glm::vec3(0.05087609f) }, .Caustics = true },
    SceneSetup { .Name  = "furnace",
                 .Transform = { .Position = { 0.0f, 0.0f, 12.0f }, .Rotation = glm::vec3(0.0f), .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 35.0f, .FStop = 22.0f, .FocusDistance = 12.0f },
                 .Sky       = { .Color = glm::vec3(1.0f) }, .Caustics = false, .FromFile = false, .Populate = PopulateFurnace },
    // Spheres only, under random-objects' sky (the book's is a blue-white gradient; the HDR's sun lights it better).
    SceneSetup { .Name  = "book",
                 .Transform = BookTransform(),
                 .Camera    = BookCamera(),
                 .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false, .FromFile  = false, .Populate = PopulateBook },
    // Crytek's Sponza (Task 5.12; downloaded at configure time, Content/scenes/sponza/NOTICE.md), in centimetres in
    // the file: 37 m along X, the floor at y = 0. From the atrium's +X end looking down its length, under
    // random-objects' sky, its sun coming in through the open roof. Untextured for now: a colour per material.
    SceneSetup { .Name  = "sponza",
                 .Transform = { .Position = { 12.0f, 2.0f, -0.4f }, .Rotation = { 5.0f, -90.0f, 0.0f }, .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 55.0f, .FStop = 22.0f, .FocusDistance = 10.0f },
                 .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false, .Scale = 0.01f, .RandomColors = false, .Exposure = 3.0f, .IndirectClamp = 1.0f,
                 .LightSampling = RayTracingScene::LightSampling::Temporal, .GiSampling = RayTracingScene::GiSampling::Spatiotemporal },
    // Amazon Lumberyard's Bistro (Task 5.12; downloaded at configure time, Content/scenes/bistro/NOTICE.md), one folder
    // for both: the .mtl files reach the textures through ..\BuildingTextures\ and the like. In centimetres. The
    // street: 2.84 M triangles over 106 x 27 x 109 m; the bistro's room: 1.02 M over 14 x 4 x 15 m.
    SceneSetup { .Name  = "bistro-exterior",
                 .Transform = { .Position = { -10.5f, 2.75f, -0.75f }, .Rotation = { 0.0f, 95.0f, 0.0f }, .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 55.0f, .FStop = 22.0f, .FocusDistance = 5.0f },
                 .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false,
                 .Folder = "bistro", .File = "Exterior/exterior.obj", .Scale = 0.01f,
                 .LampBulbs = { "Streetlight_Support_Bulb" }, .LampShades = { "Streetlight_Glass", "Spotlight_Glass", "MASTER_Focus_Glass" },
                 .LampSpots = { "Spotlight_Emissive", "MASTER_Light_Bulb" }, .LampPower = 300.0f, .IndirectClamp = 1.0f,
                 .LightSampling = RayTracingScene::LightSampling::Temporal, .GiSampling = RayTracingScene::GiSampling::Spatiotemporal },   // the street lights, the spotlights: no emission in the file; the facade's bulbs: area lights the glass crowded out
    SceneSetup { .Name  = "bistro-interior",
                 .Transform = { .Position = { 1.40f, 1.75f, -1.50f }, .Rotation = { 0.0f, 90.0f, 0.0f }, .Scale = glm::vec3(1.0f) },
                 .Camera    = { .FovY = 55.0f, .FStop = 22.0f, .FocusDistance = 5.0f },
                 .Sky       = { .Hdr = "textures/autumn_field_puresky_4k.hdr" }, .Caustics = false,
                 .Folder = "bistro", .File = "Interior/interior.obj", .Scale = 0.01f, .Exposure = 2.0f, .IndirectClamp = 1.0f,
                 .LightSampling = RayTracingScene::LightSampling::Temporal, .GiSampling = RayTracingScene::GiSampling::Spatiotemporal },
};

// Which scene loads at startup, first found: the command line's (`gram run -- --scene furnace`, set by CreateApplication
// before the application exists); GRAM_SCENE; the last one picked in the panel, remembered in last-scene.txt next to the
// executable; the first. The Display panel switches scenes in the same process afterwards (LoadScene).
static std::string           s_SceneArgument;
static std::filesystem::path s_Workspace;
static constexpr const char* g_LastSceneFile = "last-scene.txt";

static std::string ReadLastScene()
{
    std::ifstream file(s_Workspace / g_LastSceneFile);
    std::string name;
    std::getline(file, name);
    return name;
}

static void WriteLastScene(std::string_view name)
{
    std::ofstream file(s_Workspace / g_LastSceneFile, std::ios::trunc);
    file << name << '\n';
    if (!file) GramWarning("couldn't remember the scene in {}", (s_Workspace / g_LastSceneFile).string());
}

static const SceneSetup& ChooseScene()
{
    std::string name = s_SceneArgument;
    if (name.empty())
    {
        if (const char* variable = std::getenv("GRAM_SCENE")) name = variable;
    }
    if (name.empty()) name = ReadLastScene();
    if (!name.empty())
    {
        for (const SceneSetup& scene : s_Scenes) if (scene.Name == name) return scene;

        std::string known;
        for (const SceneSetup& scene : s_Scenes) known += std::format("{}{}", known.empty() ? "" : ", ", scene.Name);
        GramWarning("no scene named {} (there are {}), loading {}", name, known, s_Scenes[0].Name);
    }
    return s_Scenes[0];
}

class RuntimeApplication : public Gram::GLFWApplication
{
public:
    RuntimeApplication(const Gram::GLFWApplicationSpecification& spec) : GLFWApplication(spec), m_Workspace(spec.m_Workspace)
    {
        GramCheckVoid(RegisterLayer<Gram::World>(m_World), "couldn't instantiate the Game World");
        GramCheckVoid(RegisterLayer<Gram::GameAPILoader>(m_GameAPI, *m_World, spec.m_Workspace, "GameLogic"), "couldn't load the Game API: GameLogic");
        GramCheckVoid(RegisterLayer<Gram::MeshStore>(m_MeshStore), "couldn't instantiate the Mesh Store");

        PopulateWorld();

        // After the World and the loader: the panels keep references to them.
        GramImGuiOnly(RegisterPanels());

        GramVulkanOnly(RegisterPasses(spec));
    }

    // The scene's entities, in the World and the MeshStore (both empty): at startup, and again for every scene picked
    // in the Display panel (LoadScene, which empties them first).
    void PopulateWorld()
    {
        const Gram::Greeting greeting = { .Text = "Hello world!" };

        GramInfo("scene: {}", m_Scene->Name);
        if (m_Scene->Populate) m_Scene->Populate(*m_World);

        // Every scene's camera, whether it comes from a file or from Populate.
        Gram::ObjectID camera = m_World->CreateEntity();
        m_World->Add<Gram::Transform>(camera, m_Scene->Transform);
        m_World->Add<Gram::Camera>(camera, m_Scene->Camera);

        // A downloaded scene has a folder of its own (scenes/sponza/, its textures beside it: gram_download_scene); the
        // repository's are files in scenes/.
        std::filesystem::path sceneFolder = m_Workspace / "scenes" / (m_Scene->Folder.empty() ? m_Scene->Name : m_Scene->Folder);
        if (!std::filesystem::is_directory(sceneFolder)) sceneFolder = m_Workspace / "scenes";

        const std::string sceneFile = m_Scene->File.empty() ? std::string(m_Scene->Name) + ".obj" : std::string(m_Scene->File);
        if (m_Scene->FromFile && m_MeshStore->LoadScene(sceneFolder, sceneFile))
        {
            if (const char* stats = std::getenv("GRAM_SCENE_STATS"); stats && std::string_view(stats) != "0") LogSceneStats(*m_MeshStore);

            // What the scene says the file doesn't: bulbs that glow (a warm emission, no area lights: a PointLight inside), and the glass
            // around them, which shadow rays leave out (RayTracingScene's lamps).
            for (std::string_view name : m_Scene->LampBulbs)
            {
                Gram::MeshStore::Material* bulb = m_MeshStore->EditMaterial(name);
                if (!bulb) { GramWarning("scene {}: no material {} to light", m_Scene->Name, name); continue; }
                bulb->Emission = glm::vec3(1.0f, 0.75f, 0.45f) * 8.0f;   // a warm bulb, seen glowing; its PointLight lights the street
                bulb->Lamp     = 1;
            }
            for (std::string_view name : m_Scene->LampSpots)
            {
                Gram::MeshStore::Material* lens = m_MeshStore->EditMaterial(name);
                if (!lens) { GramWarning("scene {}: no material {} to light as a spotlight", m_Scene->Name, name); continue; }
                lens->Emission = glm::vec3(1.0f, 0.85f, 0.65f) * 8.0f;   // a halogen's lens, seen glowing; its SpotLight lights the wall
                lens->Lamp     = 3;
            }
            for (std::string_view name : m_Scene->LampShades)
            {
                Gram::MeshStore::Material* shade = m_MeshStore->EditMaterial(name);
                if (!shade) { GramWarning("scene {}: no material {} to mark as a lamp's glass", m_Scene->Name, name); continue; }
                shade->Lamp = 2;
            }
            const auto& objects     = m_MeshStore->GetObjects();
            const auto& materials = m_MeshStore->GetMaterials();

            for (uint32_t i = 0; i < objects.size(); i++)
            {
                Gram::Mesh mesh {};
                mesh.Object = i;
                const size_t n = std::min(objects[i].Name.length(), sizeof(mesh.Name) - 1);
                std::memcpy(mesh.Name, objects[i].Name.data(), n);
                mesh.Name[n] = '\0';
                
                Gram::ObjectID entity = m_World->CreateEntity();
                m_World->Add<Gram::Mesh>(entity, mesh);
                const Gram::MeshStore::Material& material = materials[objects[i].Material];
                m_World->Add<Gram::Material>(entity, m_Scene->RandomColors ? RandomColorMaterial(material) : ToMaterialComponent(material));
                m_World->Add<Gram::Transform>(entity, { .Position = objects[i].Pivot * m_Scene->Scale, .Rotation = glm::vec3(0.0f), .Scale = glm::vec3(m_Scene->Scale) });
            }
        }
        
        // No lights of our own: the scenes are lit by their sky (an HDR's sun becomes a light by itself, RayTracingScene,
        // SkySun.hpp) and their emissive meshes (area lights, packed by RayTracingScene).

        m_GreetingEntity = m_World->CreateEntity();
        GramInfo("Greeting Entity: Index {}, Generation {}", m_GreetingEntity.Index, m_GreetingEntity.Generation);
        m_World->AddComponent(m_GreetingEntity, &Gram::GreetingDescriptor, &greeting);
    }

#ifdef GRAM_VULKAN_RENDERER
    // The sky's image next to the executable.
    SkySetup ResolveSky() const
    {
        SkySetup sky = m_Scene->Sky;
        if (!sky.Hdr.empty()) sky.Hdr = m_Workspace / sky.Hdr;
        return sky;
    }

    // What the scene sets in the panels when it loads (SceneSetup): applied again on every switch, the rest kept.
    void ApplySceneSettings(RayTracingScene& scene)
    {
        scene.SetCaustics(m_Scene->Caustics);
        scene.SetLampPower(m_Scene->LampPower);
        if (m_Scene->LampTemperature > 0.0f) scene.SetLampTemperature(m_Scene->LampTemperature);
        scene.SetExposure(m_Scene->Exposure);
        float clamp = m_Scene->IndirectClamp;
        if (const char* variable = std::getenv("GRAM_INDIRECT_CLAMP")) clamp = std::strtof(variable, nullptr);   // 0 = off: a measurement without the clamp's bias
        scene.SetIndirectClamp(clamp);
        scene.SetLightSampling(m_Scene->LightSampling);
        scene.SetGiSampling(m_Scene->GiSampling);
    }

    // The scene picked in the Display panel, at the start of the next frame (RayTracingScene's SetOnFrameStart: the
    // panel is drawn while a frame is recorded, which still uses the old scene's buffers). In this process: the
    // renderer, Streamline, the panels and their settings stay; the World and the MeshStore are emptied and filled
    // with the new scene, and RayTracingScene loads its sky, textures and meshes. The histories start over.
    void LoadScene(RayTracingScene& scene)
    {
        if (!m_PendingScene) return;
        const auto start = std::chrono::steady_clock::now();
        GramInfo("scene: {} -> {}", m_Scene->Name, m_PendingScene->Name);
        m_Scene = std::exchange(m_PendingScene, nullptr);

        std::vector<Gram::ObjectID> entities;
        m_World->ForEachEntity([&](Gram::ObjectID entity) { entities.push_back(entity); });
        for (const Gram::ObjectID& entity : entities) m_World->DestroyEntity(entity);
        m_MeshStore->Clear();

        PopulateWorld();
        scene.Reload(ResolveSky());
        ApplySceneSettings(scene);
        if (m_GameAPI) m_GameAPI->OnWorldReplaced();   // Stop goes back to this scene
        GramEditorOnly(m_Editor->GetInspector().Select(m_GreetingEntity));

        RestartAccumulation();
        m_Temporal.Restart       = true;
        m_Temporal.RestartBefore = true;
        if (m_DlssPass) m_DlssPass->Restart();
        GramInfo("scene {} loaded in {:.0f} ms", m_Scene->Name, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
    }
#endif // #ifdef GRAM_VULKAN_RENDERER

private:
#ifdef GRAM_VULKAN_RENDERER
    // The game's render passes, drawn in the order they're added, before the editor's UI.
    void RegisterPasses(const Gram::GLFWApplicationSpecification& spec)
    {
        GramCheckVoid(m_VulkanRenderer, "couldn't register the render passes: no Vulkan renderer");

        Gram::VulkanDevice& device = m_VulkanRenderer->GetDevice();

        const SkySetup sky = ResolveSky();

        // The scene first: its Record packs the World, builds the TLAS and uploads this frame's buffers, once, for
        // whichever ray tracer then draws it (the panel's Path).
        RayTracingScene& scene = m_VulkanRenderer->AddPass<RayTracingScene>(sky, device, *m_World, *m_MeshStore, m_VulkanRenderer->GetSceneTarget());
        // GRAM_ROULETTE=0|1: Russian roulette (on by default); 0 for captures to compare with the ones made before it.
        const char* roulette = std::getenv("GRAM_ROULETTE");
        scene.SetCameraControls(CameraControls { .RussianRoulette = !roulette || std::string_view(roulette) != "0" });
        ApplySceneSettings(scene);
        scene.SetOnFrameStart([this, &scene] { LoadScene(scene); });
        // GRAM_LIGHT_SAMPLING=nee|ris|temporal|spatial: how the first hit picks its light (ReSTIR DI, Task 5.11; the panel's Light sampling).
        if (const char* sampling = std::getenv("GRAM_LIGHT_SAMPLING"))
        {
            const std::string_view value(sampling);
            if      (value == "nee")      scene.SetLightSampling(RayTracingScene::LightSampling::Nee);
            else if (value == "ris")      scene.SetLightSampling(RayTracingScene::LightSampling::Ris);
            else if (value == "temporal") scene.SetLightSampling(RayTracingScene::LightSampling::Temporal);
            else if (value == "spatial")  scene.SetLightSampling(RayTracingScene::LightSampling::Spatiotemporal);
            else GramWarning("GRAM_LIGHT_SAMPLING={}: not nee, ris, temporal or spatial", value);
        }

        // GRAM_RESTIR_CANDIDATES=<M>: how many lights RIS weighs per pixel (the panel's Candidates; 1 = NEE's estimate).
        if (const char* candidates = std::getenv("GRAM_RESTIR_CANDIDATES"))
            scene.SetRestirCandidates(static_cast<uint32_t>(std::strtoul(candidates, nullptr, 10)));
        // GRAM_RESTIR_VISIBILITY=0|1: initial visibility (the panel's checkbox; on by default).
        if (const char* visibility = std::getenv("GRAM_RESTIR_VISIBILITY"))
            scene.SetRestirVisibility(std::string_view(visibility) != "0");
        // GRAM_GI=off|initial|temporal|spatial: ReSTIR GI (the panel's Global illumination; off by default).
        if (const char* gi = std::getenv("GRAM_GI"))
        {
            const std::string_view value(gi);
            if      (value == "off")      scene.SetGiSampling(RayTracingScene::GiSampling::Off);
            else if (value == "initial")  scene.SetGiSampling(RayTracingScene::GiSampling::Initial);
            else if (value == "temporal") scene.SetGiSampling(RayTracingScene::GiSampling::Temporal);
            else if (value == "spatial")  scene.SetGiSampling(RayTracingScene::GiSampling::Spatiotemporal);
            else GramWarning("GRAM_GI={}: not off, initial, temporal or spatial", value);
        }
        // GRAM_GI_HISTORY=<frames>: last frame's GI M capped at this (the panel's History; 30 by default).
        if (const char* history = std::getenv("GRAM_GI_HISTORY"))
            scene.SetGiMaxHistory(static_cast<uint32_t>(std::strtoul(history, nullptr, 10)));
        // GRAM_RESTIR_BOILING=<0..1>: the boiling filter's strength (the panel's slider; 0 = off, the default).
        if (const char* boiling = std::getenv("GRAM_RESTIR_BOILING"))
            scene.SetRestirBoiling(std::strtof(boiling, nullptr));


        // The ray tracing pipeline, where the device has one: the scene's main path since Task 5.5 step 6.
        if (device.HasRayTracingPipeline())
        {
            Gram::VulkanShader library = Gram::VulkanShader::RayTracing(spec.m_Workspace, RayTracingParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()), RayTracingParams::Entries);
            m_VulkanRenderer->AddPass<RayTracingPass>(device, std::move(library), scene).AddPaths(scene);
        }

        // The pipeline is the only path since the compute ray tracer was archived (Task 5.11, Game/Archive/ComputeRayTracer):
        // a device without one (the Mac) draws no scene until Wave 6's rasterizer.
        if (!scene.SelectPath("pipeline")) GramWarning("no ray tracer for the scene on this device: it has no ray tracing pipeline");

        GramImGuiOnly(scene.RegisterPanels(m_Editor));

        const Gram::VulkanShader accumulate = Gram::VulkanShader::Graphics(spec.m_Workspace, AccumulateParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& accumulatePass = m_VulkanRenderer->AddPass<PostProcessPass<AccumulateParams>>(device, accumulate, std::vector { scene.GetOutputColor() }, vk::Format::eR32G32B32A32Sfloat, [this, &scene](const PostProcessPass<AccumulateParams>::Context& ctx)
        {
            // This frame's place in the average was decided by the ray tracer (below), recorded before this pass. A
            // cleared output (its first frame, a resize) can only start from 0: the same restart, already seen there.
            if (ctx.OutputRecreated && m_AccumulationFrame != 0)
            {
                GramWarning("Accumulate: its output was recreated without the ray tracer restarting the accumulation");
                m_AccumulationFrame  = 0;
                m_AccumulatedSamples = 0;
            }
            m_AccumulatedSamples += scene.GetSamplesPerFrame();   // this frame's, averaged in by this pass
            UpdateCapture();
            return AccumulateParams { .FrameCount = m_AccumulationFrame };
        });

        // The count is decided in the ray tracer's Fill, before either pass records: the shader averages the albedo and
        // normal outputs over the same frames as Accumulate does the color (the denoiser's guides, as clean as it).
        // With the temporal pass, Accumulate is disabled, so the guides are each frame's own: the first hit's albedo
        // and normal are nearly noise-free at one sample, and averaging them would need their own reprojected history.
        scene.SetAccumulation([this, &accumulatePass](bool restart) -> uint32_t
        {
            if (!accumulatePass.IsEnabled() || !accumulatePass.IsActive())   // bypassed, or another chain (DLSS RR's)
            {
                m_Accumulation.Reset = true;   // each frame on its own; enabled again, it starts over from the next one
                return m_AccumulationFrame = 0;
            }
            if (restart || m_Accumulation.Reset)
            {
                m_Accumulation       = {};
                m_AccumulatedSamples = 0;
            }
            return m_AccumulationFrame = m_Accumulation.FrameCount++;
        });
        // For the benchmark: a recording restarts the accumulation and can run until a sample count.
        // Accumulate disabled (the Profiler panel): every image is one frame's samples, no more; a capture waiting on
        // a sample count waits that many frames instead (UpdateCapture's `accumulating`).
        // With the temporal pass (after the denoiser), that one counts; the frame is still copied through, for the denoiser.
        accumulatePass.SetOnBypass([this, &scene]
        {
            if (UsesTemporal()) return;
            m_AccumulatedSamples = scene.GetSamplesPerFrame();
            UpdateCapture(false);
        });
        m_VulkanRenderer->SetAccumulation({ .Restart = [this] { RestartAccumulation(); }, .Samples = [this] { return m_AccumulatedSamples; } });

        // GRAM_CAPTURE="<samples>:<file.png>": a render without the editor's hands, for comparisons. The scene at a
        // fixed 1920x1080 (the Blender render's size), saved once <samples> samples per pixel are accumulated, then
        // the window closes.
        if (const char* capture = std::getenv("GRAM_CAPTURE"))
        {
            const std::string value = capture;
            const size_t      colon = value.find(':');
            if (colon != std::string::npos)
            {
                m_Capture = Capture { .Samples = std::stoull(value.substr(0, colon)), .Path = value.substr(colon + 1), .Quit = true };
                m_VulkanRenderer->GetSceneTarget()->SetFixedExtent(vk::Extent2D { 1920, 1080 });
                GramInfo("GRAM_CAPTURE: {} after {} samples", m_Capture->Path.string(), m_Capture->Samples);
                if (m_GameAPI) m_GameAPI->Pause();   // the World as loaded: Release plays from the start, and bob moves small spheres

                // GRAM_CAPTURE_WARMUP=<frames>: that many frames first, then the accumulation restarts and the capture
                // counts from there. ReSTIR's reservoirs don't restart with it, so a 1-spp capture shows a warm history,
                // as a frame in play has it (Task 5.11 step 6).
                if (const char* warmup = std::getenv("GRAM_CAPTURE_WARMUP"))
                    m_Capture->Warmup = static_cast<uint32_t>(std::stoul(warmup));
            }
        }

        // GRAM_BENCHMARK="<seconds>:<folder>[:<note>]": the Profiler panel's Record without the editor, for comparing
        // builds. The scene at a fixed 1920x1080; after a few frames of warm-up (the first ones build the trees and
        // the pipelines), a recording of <seconds> into benchmarks/<folder>/ next to the executable, then the window
        // closes. The game plays (Release does from the start), so whatever its systems move moves.
        if (const char* benchmark = std::getenv("GRAM_BENCHMARK"))
        {
            const std::string value  = benchmark;
            const size_t      first  = value.find(':');
            const size_t      second = first == std::string::npos ? std::string::npos : value.find(':', first + 1);
            if (first != std::string::npos)
            {
                m_Benchmark = Benchmark {
                    .Seconds = std::stof(value.substr(0, first)),
                    .Folder  = value.substr(first + 1, second == std::string::npos ? std::string::npos : second - first - 1),
                    .Note    = second == std::string::npos ? std::string() : value.substr(second + 1),
                };
                m_VulkanRenderer->GetSceneTarget()->SetFixedExtent(vk::Extent2D { 1920, 1080 });
                // The game at a fixed 60 steps a second (Task 5.6), whatever the frame rate: frame N shows the same
                // scene on every run, so two recordings of the motion can be compared frame by frame.
                if (m_GameAPI) m_GameAPI->SetFixedTimeStep(1.0f / 60.0f);
                GramInfo("GRAM_BENCHMARK: {} s into benchmarks/{}", m_Benchmark->Seconds, m_Benchmark->Folder);
            }
        }
        // GRAM_VSYNC=0|1: the Display panel's V-Sync without the editor (Task 5.8: RR runs faster than the screen refreshes).
        if (const char* vsync = std::getenv("GRAM_VSYNC")) m_VulkanRenderer->SetVSync(std::string_view(vsync) != "0");
        // GRAM_PAUSE=1: the systems held from the start (Release plays at once), for a recording of a still scene.
        if (const char* pause = std::getenv("GRAM_PAUSE"); pause && std::string_view(pause) == "1" && m_GameAPI) m_GameAPI->Pause();

        // A temporal pass before the denoiser (Task 5.13's experiment, GRAM_TEMPORAL_ORDER=before|both): the noisy frame
        // averaged with its reprojected history, written back into Accumulate's output, which the denoiser reads. No
        // latency (the frame is this one), no clamp (a noisy frame's 3x3 range is its noise), the history read from the
        // nearest pixel so its noise stays uncorrelated, which OIDN needs (bilinear reads gave 5.6's satin).
        const Gram::VulkanShader temporal = Gram::VulkanShader::Compute(spec.m_Workspace, TemporalParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& temporalBeforePass = m_VulkanRenderer->AddPass<TemporalPass>(device, temporal, accumulatePass.GetOutput(), scene.GetOutputMotion(), scene.GetOutputDepth(),
            [this, &scene]
            {
                return TemporalParams {
                    .Reset          = std::exchange(m_Temporal.RestartBefore, false) ? 1u : 0u,
                    .Moving         = scene.HasChanged() ? 1u : 0u,
                    .MaxHistory     = m_Temporal.MaxHistoryBefore,   // short: no clamp on a noisy frame, so only a short history keeps its edges from trailing
                    .DepthTolerance = m_Temporal.DepthTolerance,
                    .ClampMargin    = -1.0f,
                    .NearestHistory = m_Temporal.NearestBefore ? 1u : 0u,
                };
            }, TemporalPass::LatencyFunction {}, "TemporalBefore");
        // The count, when it's the only temporal pass (with both, the one after the denoiser counts).
        temporalBeforePass.SetOnFrame([this, &scene](uint64_t frames)
        {
            if (m_TemporalPass && m_TemporalPass->IsEnabled()) return;
            m_AccumulatedSamples = frames * scene.GetSamplesPerFrame();
            UpdateCapture();
        });

        // The accumulated color, denoised where OpenImageDenoise is linked (not with mingw), else as it is.
        std::shared_ptr<Gram::VulkanRenderTarget> clean = accumulatePass.GetOutput();
        TemporalPass::LatencyFunction denoiserLatency;   // none without a denoiser
#ifdef GRAM_OIDN_ENABLED
        DenoisePass& denoisePass = m_VulkanRenderer->AddPass<DenoisePass>(device, std::array { accumulatePass.GetOutput(), scene.GetOutputAlbedo(), scene.GetOutputNormal() }, vk::Format::eR32G32B32A32Sfloat);
        clean = denoisePass.GetOutputColor();
        denoiserLatency = [&denoisePass] { return denoisePass.IsEnabled() ? denoisePass.GetLatency() : 0u; };
        m_DenoisePass = &denoisePass;   // its settings under the Debug/Denoiser panel's OIDN header
        m_VulkanRenderer->SetBenchmarkSettings([this, &scene, &denoisePass](Gram::BenchmarkRecorder::Settings& settings)
        {
            settings.push_back({ "scene", std::string(m_Scene->Name) });
            scene.AppendBenchmarkSettings(settings);
            if (AppendDlssSettings(settings)) return;   // its own chain: no accumulation, no OIDN
            settings.push_back({ "accumulation", DescribeAccumulation() });
            denoisePass.AppendBenchmarkSettings(settings);
        });
#else
        m_VulkanRenderer->SetBenchmarkSettings([this, &scene](Gram::BenchmarkRecorder::Settings& settings)
        {
            settings.push_back({ "scene", std::string(m_Scene->Name) });
            scene.AppendBenchmarkSettings(settings);
            if (AppendDlssSettings(settings)) return;
            settings.push_back({ "accumulation", DescribeAccumulation() });
            settings.push_back({ "denoiser", "none (OpenImageDenoise not linked)" });
        });
#endif // #ifdef GRAM_OIDN_ENABLED

        // The temporal accumulation (Task 5.6, docs/wave-5-temporal-reprojection.md), after the denoiser: OIDN denoises
        // each frame on its own (independent noise, which it removes; a reprojected history's is correlated, which it
        // keeps), and this pass keeps a history of the denoised frames through motion, so they stop flickering. It
        // writes back into the denoised image, so the passes after it read it either way. With it, Accumulate is
        // disabled (one frame through to the denoiser); without it, Accumulate averages before the denoiser, as
        // before. UseTemporal picks one: the Debug/Denoiser panel (OIDN's header) or GRAM_ACCUMULATION=accumulate|temporal; the
        // temporal one by default on the pipeline path, the only one writing motion vectors.
        auto& temporalPass = m_VulkanRenderer->AddPass<TemporalPass>(device, temporal, clean, scene.GetOutputMotion(), scene.GetOutputDepth(),
            [this, &scene]
            {
                return TemporalParams {
                    .Reset          = std::exchange(m_Temporal.Restart, false) ? 1u : 0u,
                    .Moving         = scene.HasChanged() ? 1u : 0u,   // this frame's: the pass delays it as the denoiser does the image
                    .MaxHistory     = m_Temporal.MaxHistory,
                    .DepthTolerance = m_Temporal.DepthTolerance,
                    // Only on a denoised image (a denoiser before it: latency > 0): on a noisy one, this frame's 3x3 range is
                    // its noise, and the clamp would throw the history away.
                    .ClampMargin    = m_TemporalPass && m_TemporalPass->GetLatency() > 0 ? m_Temporal.ClampMargin : -1.0f,
                };
            }, std::move(denoiserLatency));
        // The history's length times the samples per frame: what a capture or a recording waits for (Accumulate,
        // disabled, would count one frame's and a capture would never end).
        temporalPass.SetOnFrame([this, &scene](uint64_t frames)
        {
            m_AccumulatedSamples = frames * scene.GetSamplesPerFrame();
            UpdateCapture();
        });
        m_AccumulatePass     = &accumulatePass;
        m_TemporalPass       = &temporalPass;
        m_TemporalBeforePass = &temporalBeforePass;
        m_RayTracingScene    = &scene;
        // GRAM_TEMPORAL_ORDER=after|before|both: where the temporal pass runs (the Debug/Denoiser panel's Order).
        if (const char* order = std::getenv("GRAM_TEMPORAL_ORDER"))
        {
            const std::string_view value = order;
            if      (value == "after")  m_Temporal.Order = TemporalOrder::After;
            else if (value == "before") m_Temporal.Order = TemporalOrder::Before;
            else if (value == "both")   m_Temporal.Order = TemporalOrder::Both;
            else GramWarning("GRAM_TEMPORAL_ORDER: {} is none of after, before, both", value);
        }
        // GRAM_TEMPORAL_NEAREST=0|1: the pass before the denoiser reads its history from the nearest pixel (1, the default) or 4 blended.
        if (const char* nearest = std::getenv("GRAM_TEMPORAL_NEAREST")) m_Temporal.NearestBefore = std::string_view(nearest) != "0";
        const char* accumulation = std::getenv("GRAM_ACCUMULATION");
        if (accumulation && std::string_view(accumulation) != "temporal" && std::string_view(accumulation) != "accumulate")
            GramWarning("GRAM_ACCUMULATION: {} is neither accumulate nor temporal", accumulation);
        UseTemporal(accumulation ? std::string_view(accumulation) == "temporal" : scene.GetPathKey() == "pipeline");
        // Outside the ImGui fence: what a recording's .json says about the game, and a capture's (GRAM_CAPTURE runs in Final too).

        // After the accumulation (it blurs the clean image), before Resample (at the depth output's resolution).
        // Set 1: binding 0 = the accumulated color, binding 1 = the ray tracer's depth (metres along the camera's axis).
        const Gram::VulkanShader dof = Gram::VulkanShader::Graphics(spec.m_Workspace, DepthOfFieldParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& dofPass = m_VulkanRenderer->AddPass<PostProcessPass<DepthOfFieldParams>>(device, dof, std::vector { clean, scene.GetOutputDepth() }, vk::Format::eR32G32B32A32Sfloat, [&world = m_World, &scene](const PostProcessPass<DepthOfFieldParams>::Context& ctx)
        {
            const CameraControls& c = scene.GetCameraControls();
            const Gram::Camera& cam = scene.GetCamera();

            // The same lens as the ray tracer's (RayTracingScene::UpdateParams): a full-frame sensor, the focal length
            // its FOV needs, the aperture's diameter A = f / N. A point at depth d is focused behind the sensor,
            // so it lands as a disc of diameter A * f * |d - s| / (d * (s - f)) on it (s = focus distance);
            // divided by the sensor's height, times the image's height in pixels, it's in pixels.
            constexpr float sensorHeight = 0.024f;
            const     float focalLength  = (sensorHeight * 0.5f) / std::tan(glm::radians(cam.FovY) * 0.5f);
            const     float aperture     = focalLength / cam.FStop;
            const     float focus        = std::max(cam.FocusDistance, focalLength * 1.01f);   // s > f, or nothing focuses
            const     float cocScale     = aperture * focalLength / (focus - focalLength)
                                         / sensorHeight * static_cast<float>(ctx.InputExtent.height) * cam.BokehScale;

            return DepthOfFieldParams {
                .TexelSize     = 1.0f / glm::vec2(ctx.InputExtent.width, ctx.InputExtent.height),
                .FocusDistance = focus,
                .CocScale      = cocScale,
                .MaxCoc        = 64.0f,   // pixels of the 2x image: bounds the shader's loop
                .Enabled       = scene.UsesPostProcessDoF() ? 1u : 0u,
            };
        });

        // Tone mapping: the HDR image (lights and highlights over 1) brought into [0, 1) along a curve instead of
        // clipped, after the accumulation and the depth of field (they need the real light) and before Resample
        // and Sharpen (FSR 1 expects [0, 1]). Its settings are the Ray Tracer panel's; disabled in the Profiler,
        // it's a copy: the image clipped at 1, as before it existed.
        const Gram::VulkanShader toneMapping = Gram::VulkanShader::Graphics(spec.m_Workspace, ToneMappingParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& toneMap = m_VulkanRenderer->AddPass<PostProcessPass<ToneMappingParams>>(device, toneMapping, std::vector { dofPass.GetOutput() }, vk::Format::eR32G32B32A32Sfloat, [&scene](const PostProcessPass<ToneMappingParams>::Context&)
        {
            const RayTracingScene::ToneMappingControls& t = scene.GetToneMapping();
            return ToneMappingParams {   // RayTracingScene::ToneCurve's numbers
                .Curve      = static_cast<uint32_t>(t.Curve),
                .Exposure   = t.Exposure,
                .Contrast   = t.Contrast,
                .Saturation = t.Saturation
            };
        });

        // Resample: from the ray tracer's resolution to the screen's, into an image of the scene's size. Over
        // 100% it averages (SSAA); under, it magnifies, bilinearly or with FSR 1's EASU.
        const Gram::VulkanShader resample = Gram::VulkanShader::Graphics(spec.m_Workspace, ResampleParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& resamplePass = m_VulkanRenderer->AddPass<PostProcessPass<ResampleParams>>(device, resample, std::vector { toneMap.GetOutput() }, vk::Format::eR32G32B32A32Sfloat, m_VulkanRenderer->GetSceneTarget(), [&scene](const PostProcessPass<ResampleParams>::Context& ctx)
        {
            const glm::vec2 in  = glm::vec2(ctx.InputExtent.width,  ctx.InputExtent.height);
            const glm::vec2 out = glm::vec2(ctx.OutputExtent.width, ctx.OutputExtent.height);

            // FsrEasuCon (ffx_fsr1.h), the input being the whole image: con0 maps a screen pixel to the input's
            // pixel grid; con1..con3 are the offsets, in UV, of the 4 gathers around it (its 12-texel kernel).
            return ResampleParams {
                .TexelSize   = 1.0f / in,
                .ScaleFactor = in.x / out.x,
                .Mode        = scene.UsesFsr() ? 1u : 0u,
                .EasuCon0    = glm::vec4(in.x / out.x, in.y / out.y, 0.5f * in.x / out.x - 0.5f, 0.5f * in.y / out.y - 0.5f),
                .EasuCon1    = glm::vec4( 1.0f / in.x,  1.0f / in.y, 1.0f / in.x, -1.0f / in.y),
                .EasuCon2    = glm::vec4(-1.0f / in.x,  2.0f / in.y, 1.0f / in.x,  2.0f / in.y),
                .EasuCon3    = glm::vec4( 0.0f,         4.0f / in.y, 0.0f,         0.0f),
            };
        });

        // Sharpen: FSR 1's RCAS on the magnified image, into the scene; a plain copy without FSR.
        const Gram::VulkanShader sharpen = Gram::VulkanShader::Graphics(spec.m_Workspace, SharpenParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        auto& sharpenPass = m_VulkanRenderer->AddPass<PostProcessPass<SharpenParams>>(device, sharpen, std::vector { resamplePass.GetOutput() }, m_VulkanRenderer->GetSceneTarget(), [&scene](const PostProcessPass<SharpenParams>::Context&)
        {
            return SharpenParams {
                .Sharpness = std::exp2(-scene.GetSharpening()),   // stops below the strongest → RCAS's linear strength
                .Enabled   = scene.UsesFsr() ? 1u : 0u,
            };
        });

        // DLSS Ray Reconstruction (Task 5.8, docs/interlude-5.5-dlss.md): the other chain. The ray tracer's frame at DLSS's
        // render resolution, with RR's guides and one jitter per frame, denoised and upscaled in one evaluation, then
        // tone mapped into the scene target. Only one chain is active: the Debug/Denoiser panel or GRAM_DENOISER.
        m_OidnChain = { &accumulatePass, &temporalBeforePass, &temporalPass, &dofPass, &toneMap, &resamplePass, &sharpenPass };
#ifdef GRAM_OIDN_ENABLED
        m_OidnChain.push_back(&denoisePass);
#endif // #ifdef GRAM_OIDN_ENABLED
#ifdef GRAM_DLSS_ENABLED
        if (m_VulkanRenderer->GetStreamline().IsSupported())
        {
            DlssRRPass& dlssPass = m_VulkanRenderer->AddPass<DlssRRPass>(device, m_VulkanRenderer->GetStreamline(), scene, m_VulkanRenderer->GetSceneTarget());
            auto& dlssToneMap = m_VulkanRenderer->AddPass<PostProcessPass<ToneMappingParams>>(device, toneMapping, std::vector { dlssPass.GetOutput() }, m_VulkanRenderer->GetSceneTarget(), [&scene](const PostProcessPass<ToneMappingParams>::Context&)
            {
                const RayTracingScene::ToneMappingControls& t = scene.GetToneMapping();
                return ToneMappingParams { .Curve = static_cast<uint32_t>(t.Curve), .Exposure = t.Exposure, .Contrast = t.Contrast, .Saturation = t.Saturation };
            });
            dlssToneMap.SetName("ToneMappingRR");
            // DLSS's history counts like a temporal pass's: what a capture or a recording waits for.
            dlssPass.SetOnFrame([this, &scene](uint64_t frames)
            {
                m_AccumulatedSamples = frames * scene.GetSamplesPerFrame();
                UpdateCapture();
            });
            m_DlssPass  = &dlssPass;
            m_DlssChain = { &dlssPass, &dlssToneMap };

            // GRAM_DLSS_MODE=dlaa|quality|balanced|performance|ultra-performance (Quality by default).
            if (const char* mode = std::getenv("GRAM_DLSS_MODE"))
            {
                const std::optional<DlssRRPass::Mode> parsed = ParseDlssMode(mode);
                if (parsed) dlssPass.SetMode(*parsed);
                else GramWarning("GRAM_DLSS_MODE: {} is none of dlaa, quality, balanced, performance, ultra-performance", mode);
            }
        }
#endif // #ifdef GRAM_DLSS_ENABLED
        // GRAM_DENOISER=oidn|dlss-rr: which chain draws. DLSS RR by default where the GPU supports it, else OIDN + Temporal.
        bool useDlss = m_DlssPass != nullptr;
        if (const char* denoiser = std::getenv("GRAM_DENOISER"))
        {
            const std::string_view value = denoiser;
            if      (value == "dlss-rr") useDlss = true;
            else if (value == "oidn")    useDlss = false;
            else GramWarning("GRAM_DENOISER: {} is neither oidn nor dlss-rr", value);
            if (useDlss && !m_DlssPass) GramWarning("GRAM_DENOISER: DLSS Ray Reconstruction isn't available here, OIDN instead");
        }
        UseDlss(useDlss);

        // GRAM_DISABLE_PASSES="Denoise,DepthOfField": the Profiler panel's checkboxes without the editor, so a
        // GRAM_CAPTURE pair can differ in one pass only. The .json's disabled_passes says which were off.
        // GRAM_ENABLE_PASSES="…": the other way, for a pass off by default. (Accumulate or Temporal: GRAM_ACCUMULATION.)
        for (const auto [variable, enabled] : { std::pair { "GRAM_DISABLE_PASSES", false }, std::pair { "GRAM_ENABLE_PASSES", true } })
        {
            const char* names = std::getenv(variable);
            if (!names) continue;
            for (const auto part : std::views::split(std::string_view(names), ','))
            {
                const std::string_view name(part.begin(), part.end());
                if (name.empty()) continue;
                if (Gram::VulkanPass* pass = m_VulkanRenderer->FindPass(name)) pass->SetEnabled(enabled);
                else GramWarning("{}: no game pass named {}", variable, name);
            }
        }

        // Kept for backwards compatibility: used to test graphics shaders / pipeline and upload data through buffers.
        // const Gram::VulkanShader triangle = Gram::VulkanShader::Graphics(spec.m_Workspace, DefaultParams::Shader, static_cast<vk::Device>(device.GetLogicalDevice()));
        // m_VulkanRenderer->AddPass<TrianglePass>(spec.m_Workspace / "textures" / "texture.jpg", device, triangle, *m_VulkanRenderer->GetSceneTarget());
    }
#endif // #ifdef GRAM_VULKAN_RENDERER

    std::filesystem::path m_Workspace;   // the executable's folder: screenshots go in screenshots/ there
    const SceneSetup*     m_Scene        = &ChooseScene();
    const SceneSetup*     m_PendingScene = nullptr;   // picked in the Display panel, loaded by the next frame's LoadScene
    Gram::ObjectID   m_GreetingEntity    = {};
    AccumulateParams m_Accumulation      = {};   // FrameCount = the next frame's place in the average; Reset = start over at it

    // Where the temporal pass runs (Task 5.13's experiment): after the denoiser (Task 5.6's order), before it, or both.
    enum class TemporalOrder { After, Before, Both };
    static constexpr const char* TemporalOrderNames[] = { "after", "before", "both" };

    // The temporal pass's settings (Task 5.6), under the Debug/Denoiser panel's OIDN header, and its count.
    struct TemporalSettings
    {
        uint32_t      MaxHistory     = 32;      // frames kept while anything moves
        uint32_t      MaxHistoryBefore = 4;     // the same for the pass before the denoiser: no clamp there, so a short one (the user's test: 4 or fewer)
        float         DepthTolerance = 0.05f;   // 5% of the depth: farther, last frame's point is something else
        float         ClampMargin    = 0.15f;   // in motion, the 3x3 colour range widened by 15%: OIDN's blotches inside, a dragged edge out
        TemporalOrder Order          = TemporalOrder::Both;   // the user's live test (Task 5.13): both, nearest, 4 frames before
        bool          NearestBefore  = true;    // the pass before the denoiser reads its history from the nearest pixel
        bool          Restart        = false;   // RestartAccumulation: the next frame starts the history over
        bool          RestartBefore  = false;   // the same, for the pass before the denoiser
    } m_Temporal;

#ifdef GRAM_VULKAN_RENDERER
    // Which pass accumulates (Task 5.6): Accumulate before the denoiser, or the temporal pass(es) where the order puts
    // them; the others are disabled.
    Gram::VulkanPass*      m_AccumulatePass     = nullptr;
    TemporalPass*          m_TemporalPass       = nullptr;   // after the denoiser
    TemporalPass*          m_TemporalBeforePass = nullptr;   // before it
    RayTracingScene*       m_RayTracingScene    = nullptr;
#ifdef GRAM_OIDN_ENABLED
    DenoisePass*           m_DenoisePass        = nullptr;
#endif // #ifdef GRAM_OIDN_ENABLED

    // Which chain draws (Task 5.8): OIDN's (Accumulate or the temporal passes, Denoise, DepthOfField, ToneMapping,
    // Resample, Sharpen) or DLSS Ray Reconstruction's (DlssRR, ToneMappingRR). The other one's passes are inactive.
    std::vector<Gram::VulkanPass*> m_OidnChain;
    std::vector<Gram::VulkanPass*> m_DlssChain;
#ifdef GRAM_DLSS_ENABLED
    DlssRRPass*                    m_DlssPass = nullptr;   // where DLSS RR is supported
#else
    Gram::VulkanPass*              m_DlssPass = nullptr;
#endif // #ifdef GRAM_DLSS_ENABLED
    bool                           m_UseDlss  = false;

    // DLSS RR's chain, or OIDN's: the passes switched, and the ray tracer told what RR needs (its guides, one jitter
    // per frame, its render resolution) or let go of it. Leaving RR frees its resources.
    void UseDlss(bool use)
    {
        use = use && m_DlssPass;
        const bool leaving = m_UseDlss && !use;
        m_UseDlss = use;
        for (Gram::VulkanPass* pass : m_OidnChain) pass->SetActive(!use);
        for (Gram::VulkanPass* pass : m_DlssChain) pass->SetActive(use);
#ifdef GRAM_DLSS_ENABLED
        if (m_RayTracingScene)
        {
            m_RayTracingScene->SetDlssGuides(use);
            m_RayTracingScene->SetFixedJitter(use);
            if (use) m_RayTracingScene->SetRenderExtent([pass = m_DlssPass](vk::Extent2D target) { return pass->GetRenderExtent(target); });
            else     m_RayTracingScene->SetRenderExtent({});
        }
        if (leaving) m_DlssPass->Leave();
#endif // #ifdef GRAM_DLSS_ENABLED
        GramInfo("denoiser: {}", use ? "DLSS Ray Reconstruction" : "OpenImageDenoise + Temporal");
        RestartAccumulation();
    }

    // The benchmark settings `denoiser` and `accumulation` on DLSS RR's chain; false on OIDN's (it has its own say).
    bool AppendDlssSettings(Gram::BenchmarkRecorder::Settings& settings) const
    {
#ifdef GRAM_DLSS_ENABLED
        if (!m_UseDlss) return false;
        settings.push_back({ "accumulation", "none (DLSS Ray Reconstruction's own history)" });
        settings.push_back({ "denoiser", std::format("dlss-rr {}", DlssRRPass::ModeNames[static_cast<uint32_t>(m_DlssPass->GetMode())]) });
        return true;
#else
        return false;
#endif // #ifdef GRAM_DLSS_ENABLED
    }

#ifdef GRAM_DLSS_ENABLED
    static std::optional<DlssRRPass::Mode> ParseDlssMode(std::string_view name)
    {
        static constexpr std::array keys { "dlaa", "quality", "balanced", "performance", "ultra-performance" };
        for (size_t i = 0; i < keys.size(); i++) if (name == keys[i]) return static_cast<DlssRRPass::Mode>(i);
        return std::nullopt;
    }
#endif // #ifdef GRAM_DLSS_ENABLED

    void UseTemporal(bool temporal)
    {
        if (!m_AccumulatePass || !m_TemporalPass || !m_TemporalBeforePass) return;
        m_AccumulatePass    ->SetEnabled(!temporal);
        m_TemporalPass      ->SetEnabled(temporal && m_Temporal.Order != TemporalOrder::Before);
        m_TemporalBeforePass->SetEnabled(temporal && m_Temporal.Order != TemporalOrder::After);
        RestartAccumulation();
    }
    bool UsesTemporal() const { return (m_TemporalPass && m_TemporalPass->IsEnabled()) || (m_TemporalBeforePass && m_TemporalBeforePass->IsEnabled()); }

    // The benchmark setting `accumulation`: what ran (the Profiler panel can still turn both off).
    std::string DescribeAccumulation() const
    {
        if (UsesTemporal())
        {
            std::string description = std::format("temporal {}, max history {}, depth tolerance {:.0f}%", TemporalOrderNames[static_cast<int>(m_Temporal.Order)],
                                                  m_Temporal.MaxHistory, m_Temporal.DepthTolerance * 100.0f);
            if (m_TemporalPass->IsEnabled())
                description += std::format(", clamp margin {}", m_TemporalPass->GetLatency() > 0 ? std::format("{:.0f}%", m_Temporal.ClampMargin * 100.0f) : std::string("off (no denoiser)"));
            if (m_TemporalBeforePass->IsEnabled())
                description += std::format(", history before the denoiser {}, max {}", m_Temporal.NearestBefore ? "nearest" : "bilinear", m_Temporal.MaxHistoryBefore);
            return description;
        }
        if (m_AccumulatePass && m_AccumulatePass->IsEnabled()) return "accumulate";
        return "none";
    }
#endif // #ifdef GRAM_VULKAN_RENDERER
    uint32_t         m_AccumulationFrame = 0;    // this frame's, for Accumulate and the ray tracer's albedo and normal

    // A capture waiting for the accumulation to reach its samples per pixel: Take Picture with a sample count, or
    // GRAM_CAPTURE (which quits after). The renderer saves at the start of the frame after the request, so the
    // capture is forgotten (or the window closed) a frame later. A scene change resets the accumulation, and the wait.
    struct Capture
    {
        uint64_t              Samples   = 0;
        std::filesystem::path Path;
        bool                  Quit      = false;
        uint32_t              QuitIn    = 8;       // frames after the save: DLSS RR's slShutdown crashed on a window closed a frame or two after its feature was made
        bool                  Requested = false;
        uint32_t              Warmup    = 0;       // GRAM_CAPTURE_WARMUP: frames before the accumulation restarts and the count begins
        // How long the accumulation took to get there, from its first frame: restarted with it.
        std::chrono::steady_clock::time_point Start;
        uint64_t                              Frames      = 0;
        uint64_t                              LastSamples = 0;
    };
    std::optional<Capture> m_Capture;

    // GRAM_BENCHMARK's recording: started after WarmUp frames, the window closed a few frames after it ends (its
    // capture is saved at the start of the frame after).
    struct Benchmark
    {
        float       Seconds = 10.0f;
        std::string Folder;
        std::string Note;
        uint32_t    Frames  = 0;
        bool        Started = false;
        uint32_t    Ended   = 0;    // frames since it stopped
    };
    static constexpr uint32_t m_BenchmarkWarmUp = 30;
    std::optional<Benchmark> m_Benchmark;

    void UpdateBenchmark()
    {
        if (!m_Benchmark) return;
        Benchmark& b = *m_Benchmark;
        if (!b.Started)
        {
            if (++b.Frames < m_BenchmarkWarmUp) return;
            b.Started = m_VulkanRenderer->StartRecording(m_Workspace / "benchmarks" / b.Folder, 1.0f, b.Seconds, b.Note);
            if (!b.Started) { GramWarning("GRAM_BENCHMARK: the recording didn't start"); glfwSetWindowShouldClose(GetWindow(), GLFW_TRUE); }
            return;
        }
        if (m_VulkanRenderer->GetRecorder().IsRecording()) return;
        if (++b.Ended >= 3) glfwSetWindowShouldClose(GetWindow(), GLFW_TRUE);
    }
    uint64_t               m_AccumulatedSamples = 0;   // per pixel, since the accumulation last restarted
    uint32_t               m_CaptureSamples     = 1024;   // the Display panel's field: 0 = right away

    // Starts the accumulation over: the next frame is its first. The count drops to 0 now, not at that frame, so
    // nothing reading it in between (a benchmark run until a sample count) sees the old image's.
    void RestartAccumulation()
    {
        m_Accumulation.Reset = true;
        m_Temporal.Restart   = true;
        m_Temporal.RestartBefore = true;
        m_AccumulatedSamples = 0;
#ifdef GRAM_DLSS_ENABLED
        if (m_DlssPass) m_DlssPass->Restart();
#endif // #ifdef GRAM_DLSS_ENABLED
    }

    // From the accumulation's callback (or its bypass), once per frame, after this frame's samples are counted.
    // Without accumulation (`accumulating` false: Accumulate bypassed) every frame holds only its own samples, so the
    // count never grows: the capture waits as many frames' worth of samples as it asked for (the denoiser's latency
    // passes meanwhile) and saves an image of one frame's samples, the count its .json reports.
    void UpdateCapture(bool accumulating = true)
    {
        UpdateBenchmark();
        if (!m_Capture) return;
        if (m_Capture->Requested)
        {
            if (m_Capture->Quit && --m_Capture->QuitIn > 0) return;
            if (m_Capture->Quit) glfwSetWindowShouldClose(GetWindow(), GLFW_TRUE);
            m_Capture.reset();   // saved at the start of this frame
            return;
        }
        // A fixed resolution (GRAM_CAPTURE's 1920x1080) is applied at the start of a frame: until the scene target has
        // it, this frame's samples are of the old size. RR counts its first frame at once, so a capture of a few
        // samples was saved at the window's 1280x720 (and slShutdown then failed).
        if (const std::optional<vk::Extent2D> fixed = m_VulkanRenderer->GetSceneTarget()->GetFixedExtent();
            fixed && m_VulkanRenderer->GetSceneTarget()->GetImage().GetExtent() != *fixed)
        {
            m_Capture->Frames = 0;
            return;
        }
        if (m_Capture->Warmup > 0)
        {
            if (--m_Capture->Warmup == 0) RestartAccumulation();   // the next frame's samples are the first counted
            m_Capture->Frames = 0;
            return;
        }
        const auto now = std::chrono::steady_clock::now();
        if (m_Capture->Frames == 0 || (accumulating && m_AccumulatedSamples <= m_Capture->LastSamples))   // the first frame, or a restart
        {
            m_Capture->Start  = now;
            m_Capture->Frames = 0;
        }
        m_Capture->Frames++;
        m_Capture->LastSamples = m_AccumulatedSamples;

        const uint64_t reached = accumulating ? m_AccumulatedSamples : m_Capture->Frames * m_AccumulatedSamples;
        if (reached >= m_Capture->Samples)
        {
            m_VulkanRenderer->RequestScreenshot(m_Capture->Path);
            m_Capture->Requested = true;
            WriteCaptureSettings(*m_Capture, std::chrono::duration<double>(now - m_Capture->Start).count());
        }
    }

    // <capture>.json next to the image: the same settings as a benchmark recording's, so a capture can be made again
    // from them (Task 5.1c), plus how many samples it waited for and how long the accumulation took. The time runs
    // from the first accumulated frame's end to the last's: Frames - 1 frames.
    void WriteCaptureSettings(const Capture& capture, double seconds)
    {
        Gram::BenchmarkRecorder::Settings settings = m_VulkanRenderer->CollectBenchmarkSettings();
        settings.push_back({ "capture",          std::format("{} samples", capture.Samples) });
        settings.push_back({ "capture_samples",  std::to_string(m_AccumulatedSamples) });
        settings.push_back({ "capture_frames",   std::to_string(capture.Frames) });
        settings.push_back({ "capture_seconds",  std::format("{:.3f}", seconds) });
        if (capture.Frames > 1) settings.push_back({ "capture_frame_ms", std::format("{:.3f}", seconds * 1000.0 / static_cast<double>(capture.Frames - 1)) });

        std::filesystem::path json = capture.Path;
        json.replace_extension(".json");
        std::error_code error;
        if (json.has_parent_path()) std::filesystem::create_directories(json.parent_path(), error);
        Gram::BenchmarkRecorder::WriteSettings(json, settings);
        GramInfo("Capture settings: {}", json.string());
    }
    std::shared_ptr<Gram::GameAPILoader> m_GameAPI;
    std::shared_ptr<Gram::World>         m_World;
    std::shared_ptr<Gram::MeshStore>     m_MeshStore;

#ifdef GRAM_IMGUI_ENABLED
    // The game's own window: what only this game has (the Greet button).
    void DrawGameUI()
    {
        ImGui::BeginDisabled(m_GameAPI->GetGameAPI() == nullptr);
        if (ImGui::Button("Greet")) m_GameAPI->Emit("greet", m_GreetingEntity);
        ImGui::EndDisabled();
    }

    // The scene's resolution (the viewport's own, or a fixed one shown letterboxed) and V-Sync.
    void DrawDisplayUI()
    {
        // Another scene: loaded in place at the start of the next frame (LoadScene), and remembered for the next launch.
        if (ImGui::CollapsingHeader("Scene", ImGuiTreeNodeFlags_DefaultOpen))
        {
            // No label of its own: the header already says it, and the same "Scene" would be the header's ID too.
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##SceneCombo", m_Scene->Name.data()))
            {
                for (const SceneSetup& scene : s_Scenes)
                {
                    const bool current = scene.Name == m_Scene->Name;
                    if (ImGui::Selectable(scene.Name.data(), current) && !current)
                    {
                        m_PendingScene = &scene;   // loaded at the start of the next frame (LoadScene)
                        WriteLastScene(scene.Name);
                    }
                    if (current) ImGui::SetItemDefaultFocus();
                }
                ImGui::EndCombo();
            }
            ImGui::SetItemTooltip("Loads it now, in place (the panels keep their settings, but the scene's own: exposure,\nlamps, indirect clamp), and at the next launch");
        }

        if (ImGui::CollapsingHeader("Viewport Settings", ImGuiTreeNodeFlags_DefaultOpen))
        {
            const std::shared_ptr<Gram::VulkanRenderTarget>& scene = m_VulkanRenderer->GetSceneTarget();
            const vk::Extent2D extent = scene->GetImage().GetExtent();

            ImGui::Text("Scene: %u x %u", extent.width, extent.height);
            
            static constexpr std::array<vk::Extent2D, 4> fixed { vk::Extent2D { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 } };
            static constexpr std::array names { "Fit the viewport", "1280 x 720", "1920 x 1080", "2560 x 1440", "3840 x 2160" };
            int current = 0;   // index into names: 0 = no fixed size
            if (const std::optional<vk::Extent2D> pinned = scene->GetFixedExtent())
            {
                for (size_t i = 0; i < fixed.size(); i++) if (fixed[i] == *pinned) current = static_cast<int>(i) + 1;
            }
            if (ImGui::Combo("Resolution###Viewport", &current, names.data(), static_cast<int>(names.size())))
            {
                scene->SetFixedExtent(current == 0 ? std::nullopt : std::optional(fixed[current - 1]));   // applied next frame
            }

            bool vsync = m_VulkanRenderer->GetVSync();
            if (ImGui::Checkbox("V-Sync", &vsync)) m_VulkanRenderer->SetVSync(vsync);   // the swapchain is recreated next frame
            
            // The scene as it is, without the editor around it, at its own resolution: a PNG named after the time,
            // in screenshots/ next to the executable.
            ImGui::SameLine();
            // With a sample count, it waits until the accumulation has that many per pixel (as Cycles' Samples), the
            // progress below; moving the camera or changing the scene restarts the wait. 0: the image as it is now.
            ImGui::BeginDisabled(m_Capture.has_value());
            if (ImGui::Button("Take Picture"))
            {
                const std::string name = std::format("{:%Y-%m-%d_%H-%M-%S}.png", std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
                m_Capture = Capture { .Samples = m_CaptureSamples, .Path = m_Workspace / "screenshots" / name };
                if (m_CaptureSamples > 0) RestartAccumulation();   // from a clean image: exactly that many samples, none from before
            }
            ImGui::SameLine();
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6.0f);
            ImGui::InputScalar("Samples###CaptureSamples", ImGuiDataType_U32, &m_CaptureSamples);
            ImGui::EndDisabled();

            if (m_Capture && !m_Capture->Quit)
            {
                const float done = m_Capture->Samples == 0 ? 1.0f : std::min(1.0f, static_cast<float>(m_AccumulatedSamples) / static_cast<float>(m_Capture->Samples));
                const std::string progress = std::format("{} / {} samples", std::min(m_AccumulatedSamples, m_Capture->Samples), m_Capture->Samples);
                ImGui::ProgressBar(done, ImVec2(-ImGui::GetFontSize() * 5.0f, 0.0f), progress.c_str());
                ImGui::SameLine();
                if (ImGui::Button("Cancel")) m_Capture.reset();
            }
        }

        if (ImGui::CollapsingHeader("Window Settings", ImGuiTreeNodeFlags_DefaultOpen))
        {
            static constexpr std::array names { "Windowed", "Borderless", "Fullscreen" };
            
            Gram::GLFWApplicationWindowMode windowMode = GetWindowMode();
            int currentWindowMode = static_cast<int>(windowMode);   // index into names: 0 = Windowed

            Gram::GLFWApplicationVideoMode videoMode = GetFullscreenMode();
            if (videoMode.Width == 0) videoMode = GetDesktopMode();   // never fullscreen yet: the monitor's own
            if (ImGui::Combo("Window", &currentWindowMode, names.data(), static_cast<int>(names.size())))
            {
                windowMode = static_cast<Gram::GLFWApplicationWindowMode>(currentWindowMode);
                SetWindowMode(windowMode, videoMode);
            }
            
            ImGui::BeginDisabled(windowMode != Gram::GLFWApplicationWindowMode::Fullscreen);
            auto label = [](const Gram::GLFWApplicationVideoMode& mode)
            {
                return std::format("{} x {} @ {} Hz", mode.Width, mode.Height, mode.RefreshRate);
            };
            
            if (ImGui::BeginCombo("Resolution###WindowSettings", label(videoMode).c_str()))
            {
                for (const Gram::GLFWApplicationVideoMode& mode : GetVideoModes())
                {
                    const bool selected = (mode == videoMode);
                    if (ImGui::Selectable(label(mode).c_str(), selected))
                    {
                        SetWindowMode(windowMode, mode);
                    }
                    if (selected) ImGui::SetItemDefaultFocus();   // the open list scrolls to it
                }
                ImGui::EndCombo();
            }

            ImGui::EndDisabled();
        }
    }

#ifdef GRAM_VULKAN_RENDERER
    // Task 5.6: which pass averages the frames, and the temporal one's settings.
    void DrawAccumulationUI()
    {
        bool temporal = UsesTemporal();
        if (ImGui::RadioButton("Accumulate", !temporal)) UseTemporal(false);
        ImGui::SetItemTooltip("The running average of every frame since the scene last changed: restarts on any motion");
        ImGui::SameLine();
        if (ImGui::RadioButton("Temporal", temporal)) UseTemporal(true);
        ImGui::SetItemTooltip("The history kept through motion: reprojected through the motion vectors, dropped at disocclusions");

        if (m_RayTracingScene && m_RayTracingScene->GetPathKey() != "pipeline")
            ImGui::TextDisabled("Only the pipeline path writes motion vectors:\nhere the temporal pass keeps one frame.");

        ImGui::BeginDisabled(!temporal);
        int order = static_cast<int>(m_Temporal.Order);
        if (ImGui::Combo("Order", &order, "After the denoiser\0Before the denoiser\0Both\0"))
        {
            m_Temporal.Order = static_cast<TemporalOrder>(order);
            UseTemporal(true);
        }
        ImGui::SetItemTooltip("After: the denoised frames averaged (Task 5.6). Before: the noisy frames averaged, then denoised. Both: the first to lower the noise, the second to steady the result.");
        ImGui::BeginDisabled(m_Temporal.Order == TemporalOrder::After);
        if (ImGui::Checkbox("Nearest history before the denoiser", &m_Temporal.NearestBefore)) m_Temporal.RestartBefore = true;
        ImGui::SetItemTooltip("The pass before the denoiser reads its history from the one nearest pixel, not 4 blended: its noise stays uncorrelated, as OIDN expects");
        int maxBefore = static_cast<int>(m_Temporal.MaxHistoryBefore);
        if (ImGui::SliderInt("Max history before", &maxBefore, 1, 64, "%d frames", ImGuiSliderFlags_Logarithmic)) m_Temporal.MaxHistoryBefore = static_cast<uint32_t>(maxBefore);
        ImGui::SetItemTooltip("While anything moves, before the denoiser: no clamp there, so a short history keeps the edges from trailing");
        ImGui::EndDisabled();
        ImGui::BeginDisabled(m_Temporal.Order == TemporalOrder::Before);
        int maxHistory = static_cast<int>(m_Temporal.MaxHistory);
        if (ImGui::SliderInt("Max history", &maxHistory, 1, 256, "%d frames", ImGuiSliderFlags_Logarithmic)) m_Temporal.MaxHistory = static_cast<uint32_t>(maxHistory);
        ImGui::SetItemTooltip("While anything moves, after the denoiser: longer is steadier, shorter leaves shorter trails");
        ImGui::EndDisabled();
        float tolerance = m_Temporal.DepthTolerance * 100.0f;
        if (ImGui::SliderFloat("Depth tolerance", &tolerance, 0.5f, 50.0f, "%.1f%%", ImGuiSliderFlags_Logarithmic)) m_Temporal.DepthTolerance = tolerance / 100.0f;
        ImGui::SetItemTooltip("How far last frame's point may be from this one's, relative to its depth, and still be the same point");
        float margin = m_Temporal.ClampMargin * 100.0f;
        if (ImGui::SliderFloat("Clamp margin", &margin, 0.0f, 100.0f, "%.0f%%")) m_Temporal.ClampMargin = margin / 100.0f;
        ImGui::SetItemTooltip("In motion, the history is kept within the colours around the pixel, widened by this share: lower cuts trails sooner, higher lets the denoiser's blotches settle. Only with a denoiser.");
        const TemporalPass* counting = m_TemporalPass && m_TemporalPass->IsEnabled() ? m_TemporalPass : m_TemporalBeforePass;
        ImGui::Text("History: %llu frames, %llu samples", static_cast<unsigned long long>(counting ? counting->GetHistoryFrames() : 0), static_cast<unsigned long long>(m_AccumulatedSamples));
        if (m_TemporalPass) ImGui::Text("Behind the scene: %u frame(s), as the denoiser", m_TemporalPass->GetLatency());
        ImGui::EndDisabled();
    }

    // The Debug/Denoiser panel (Task 5.8): which chain draws, where DLSS RR is supported, then only that chain's
    // settings. RR keeps its own history: the temporal passes and Accumulate aren't on its chain.
    void DrawDenoiserUI()
    {
#ifdef GRAM_DLSS_ENABLED
        if (m_DlssPass)
        {
            if (ImGui::RadioButton("OIDN + Temporal", !m_UseDlss)) UseDlss(false);
            ImGui::SetItemTooltip("OpenImageDenoise on each frame, the temporal passes around it, FSR 1 for the render scale");
            ImGui::SameLine();
            if (ImGui::RadioButton("DLSS Ray Reconstruction", m_UseDlss)) UseDlss(true);
            ImGui::SetItemTooltip("NVIDIA's denoiser and upscaler in one, from 1 sample per pixel at its render resolution, with its own history");
        }
        if (m_UseDlss)
        {
            if (ImGui::CollapsingHeader("DLSS Ray Reconstruction##header", ImGuiTreeNodeFlags_DefaultOpen)) DrawDlssUI();
            return;
        }
#endif // #ifdef GRAM_DLSS_ENABLED
        if (!ImGui::CollapsingHeader("OIDN + Temporal##header", ImGuiTreeNodeFlags_DefaultOpen)) return;
#ifdef GRAM_OIDN_ENABLED
        if (m_DenoisePass)
        {
            ImGui::SeparatorText("OpenImageDenoise");
            ImGui::PushID("oidn");
            m_DenoisePass->DrawDenoiserUI();
            ImGui::PopID();
        }
#endif // #ifdef GRAM_OIDN_ENABLED
        ImGui::SeparatorText("Accumulation");
        DrawAccumulationUI();
    }

#ifdef GRAM_DLSS_ENABLED
    // DLSS RR's mode (its render resolution for the scene's size), its history, then the scene's inputs to it.
    void DrawDlssUI()
    {
        // Each mode with the resolution RR starts from to reach the scene's (the viewport's, or Display's fixed one).
        const vk::Extent2D output = m_VulkanRenderer->GetSceneTarget()->GetImage().GetExtent();
        const auto modeLabel = [&](DlssRRPass::Mode mode)
        {
            const char* name = DlssRRPass::ModeNames[static_cast<uint32_t>(mode)];
            const std::optional<vk::Extent2D> render = m_DlssPass->PreviewRenderExtent(mode, output);
            return render ? std::format("{} ({} x {})", name, render->width, render->height) : std::string(name);
        };
        const DlssRRPass::Mode current = m_DlssPass->GetMode();
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 16.0f);
        if (ImGui::BeginCombo("Mode", modeLabel(current).c_str()))
        {
            for (uint32_t i = 0; i < std::size(DlssRRPass::ModeNames); ++i)
            {
                const auto mode = static_cast<DlssRRPass::Mode>(i);
                if (ImGui::Selectable(modeLabel(mode).c_str(), mode == current) && mode != current)
                {
                    m_DlssPass->SetMode(mode);
                    RestartAccumulation();
                }
                if (mode == current) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("The ray tracer's resolution: DLAA the scene's own, Quality 2/3 of it on each axis, Balanced 58%%, Performance half, Ultra Performance a third");
        if (const std::optional<vk::Extent2D> render = m_DlssPass->PreviewRenderExtent(current, output))
        {
            ImGui::SameLine();
            ImGui::TextDisabled("%u x %u -> %u x %u", render->width, render->height, output.width, output.height);
        }
        if (m_RayTracingScene)
        {
            const vk::Extent2D render = m_RayTracingScene->GetExtent();
            ImGui::Text("Ray tracer: %u x %u, %llu frames of history", render.width, render.height, static_cast<unsigned long long>(m_AccumulatedSamples / std::max(1u, m_RayTracingScene->GetSamplesPerFrame())));
            ImGui::SeparatorText("Inputs");
            m_RayTracingScene->DrawDlssInputsUI();
        }
    }
#endif // #ifdef GRAM_DLSS_ENABLED
#endif // #ifdef GRAM_VULKAN_RENDERER

    void RegisterPanels()
    {
        // The scene target: the editor's Viewport (Debug only) shows what the passes render into it.
        m_Editor = std::make_unique<Gram::Editor>(m_VulkanRenderer->GetImGuiApplication(), *m_World, *m_GameAPI, m_VulkanRenderer->GetSceneTarget(), &*m_VulkanRenderer);
        // The game's own panels: in Debug next to the engine's, in Release the only ones, to test the game with.
        m_Editor->AddPanel("Debug/Greeting", [this] { DrawGameUI(); });
        m_Editor->AddPanel("Debug/Display",  [this] { DrawDisplayUI(); });
        GramVulkanOnly(m_Editor->AddPanel("Debug/Denoiser", [this] { DrawDenoiserUI(); }));   // OIDN + Temporal, or DLSS RR
        GramEditorOnly(m_Editor->GetInspector().Select(m_GreetingEntity));
    }

    std::unique_ptr<Gram::Editor>  m_Editor    = nullptr;
#endif // #ifdef GRAM_IMGUI_ENABLED
};

std::shared_ptr<Gram::Application> Gram::CreateApplication(int argc, char** argv)
{
    const bool  enableLogging  = true;
    const char* executableFile = argc > 0 ? argv[0] : nullptr;

    s_Workspace = Gram::GetExecutableDirectory(executableFile);   // where last-scene.txt is, read by ChooseScene

    // --scene <name> (or --scene=<name>): which of s_Scenes to load.
    for (int i = 1; i < argc; i++)
    {
        const std::string_view argument = argv[i];
        if (argument == "--scene" && i + 1 < argc) s_SceneArgument = argv[++i];
        else if (argument.starts_with("--scene="))  s_SceneArgument = argument.substr(8);
    }
    
    // Call into the logger entry point before handing off the application
    GramLoggerOnly(Gram::LoggerEntryPoint(enableLogging));
    
    return std::make_shared<RuntimeApplication>(
        Gram::GLFWApplicationSpecification {
            .m_EnableLogging = enableLogging,
            .m_WindowTitle   = "Gram Application with Vulkan",
            .m_Workspace     = Gram::GetExecutableDirectory(executableFile),
#ifdef GRAM_CONFIG_FINAL
            .m_WindowMode    = Gram::GLFWApplicationWindowMode::Borderless,   // the game: the whole screen, at its own mode
#else
            .m_WindowMode    = Gram::GLFWApplicationWindowMode::Windowed,     // the editor, or the game's panels under test
#endif
            .m_WindowSize    = glm::ivec2(1920, 1080),
        }
    );
}
