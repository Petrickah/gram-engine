#include "Gram/Common.hpp"
#include "Gram/Scripting/Math/AABB.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>

GRAM_NAMESPACE_BEGIN

MeshStore::MeshStore()
{
    Clear();
}

void MeshStore::Clear()
{
    m_Objects.clear();
    m_Materials.clear();
    m_Textures.clear();
    // Material 0: what an object without "usemtl" gets (Blender's plain grey diffuse).
    m_Materials.push_back({ .Name = "Default" });
}

namespace
{
    constexpr uint32_t NoIndex = UINT32_MAX;   // a corner without a UV or a normal ("5//1", "5")

    // A bump map file holding normals rather than heights, by its name's last suffix: CryEngine's _ddn/_ddna
    // (Bistro), _normal, _nrm, _n.
    bool IsNormalMap(const std::filesystem::path& path)
    {
        std::string stem = path.stem().string();
        std::ranges::transform(stem, stem.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        const size_t underscore = stem.rfind('_');
        if (underscore == std::string::npos) return false;
        const std::string_view suffix = std::string_view(stem).substr(underscore + 1);
        return suffix == "ddn" || suffix == "ddna" || suffix == "normal" || suffix == "nrm" || suffix == "n";
    }

    // One corner of a triangle as the file gives it: indices into its v/vt/vn lists (0-based). Only while reading.
    struct Corner
    {
        uint32_t Position = NoIndex;
        uint32_t UV       = NoIndex;
        uint32_t Normal   = NoIndex;

        bool operator==(const Corner&) const = default;
    };

    struct CornerHash
    {
        size_t operator()(const Corner& c) const
        {
            size_t h = c.Position;
            h = h * 0x9E3779B97F4A7C15ull ^ c.UV;
            h = h * 0x9E3779B97F4A7C15ull ^ c.Normal;
            return h;
        }
    };

    // What the file says, before it becomes objects.
    struct ObjFile
    {
        std::vector<glm::vec3> Positions;
        std::vector<glm::vec3> Normals;
        std::vector<glm::vec2> UVs;
    };

    // One number of a face's corner ("5" of "5/1/1"), 1-based in the file, made 0-based. A negative one counts back
    // from the last element read so far (-1 = the last). Empty ("5//1") or unreadable = NoIndex.
    uint32_t ParseIndex(const std::string& text, size_t count)
    {
        long value = 0;
        const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (text.empty() || error != std::errc() || value == 0) return NoIndex;

        const long index = value > 0 ? value - 1 : static_cast<long>(count) + value;
        return index >= 0 && index < static_cast<long>(count) ? static_cast<uint32_t>(index) : NoIndex;
    }

    // An object's triangle corners (3 per triangle) as a geometry around its bounds' centre, returned in `pivot`:
    // one vertex per distinct corner, shared by the triangles that use it.
    Geometry MakeGeometry(const ObjFile& file, const std::vector<Corner>& corners, glm::vec3& pivot)
    {
        AABBBox fileBounds = AABBBox::EmptyBox();
        for (const Corner& c : corners) fileBounds = fileBounds.Grow(file.Positions[c.Position]);
        pivot = corners.empty() ? glm::vec3(0.0f) : fileBounds.Center();

        Geometry geometry { .Kind = GeometryKind::Triangles };
        geometry.Indices.reserve(corners.size());

        std::unordered_map<Corner, uint32_t, CornerHash> vertexOf;
        for (const Corner& c : corners)
        {
            auto [it, added] = vertexOf.try_emplace(c, static_cast<uint32_t>(geometry.Vertices.size()));
            if (added)
            {
                geometry.Vertices.push_back(Vertex {
                    .Position = file.Positions[c.Position] - pivot,
                    .Normal   = c.Normal == NoIndex ? glm::vec3(0.0f) : file.Normals[c.Normal],
                    .UV       = c.UV     == NoIndex ? glm::vec2(0.0f) : file.UVs[c.UV],
                });
                geometry.Bounds = geometry.Bounds.Grow(geometry.Vertices.back().Position);
            }
            geometry.Indices.push_back(it->second);
        }
        return geometry;
    }
}

bool MeshStore::LoadScene(const std::filesystem::path& folder, const std::filesystem::path& obj)
{
    std::ifstream file(folder / obj);
    if (!file.is_open())
    {
        GramWarning("{}: scene not found", (folder / obj).string());
        return false;
    }

    // This file's objects are appended after an earlier scene's; their corners are kept aside until the end of
    // the file, when every position they point at has been read.
    const size_t firstObject = m_Objects.size();
    std::vector<std::vector<Corner>> corners;   // corners[i]: object firstObject + i's, 3 per triangle

    // The group ("o"/"g") being read, as one object per material it uses: parts[material] = that part's object
    // (relative to firstObject), active = the one the next faces go to (NoPart: none yet, created on demand).
    constexpr size_t NoPart = SIZE_MAX;
    std::string group = "Object";
    std::unordered_map<uint32_t, size_t> parts;
    size_t active = NoPart;
    const auto startPart = [&](std::string name) -> size_t
    {
        m_Objects.push_back({ .Name = std::move(name) });
        corners.emplace_back();
        return active = m_Objects.size() - 1 - firstObject;
    };
    auto current = [&]() -> size_t { return active == NoPart ? startPart(group) : active; };

    ObjFile parsed;
    std::string line;
    while (std::getline(file, line))
    {
        std::istringstream words(line);
        std::string kind;
        words >> kind;

        if (kind == "mtllib")
        {
            std::string mtl;
            words >> mtl;
            LoadMaterials((folder / obj).parent_path() / mtl);   // next to the .obj (Bistro's: in Exterior/)
            continue;
        }

        // "g" too: 3ds Max's exporter (Crytek's Sponza) writes groups, never "o".
        if (kind == "o" || kind == "g")
        {
            words >> group;
            parts.clear();
            startPart(group);
            continue;
        }

        if (kind == "v")
        {
            glm::vec3 p;
            words >> p.x >> p.y >> p.z;
            parsed.Positions.push_back(p);
            continue;
        }

        if (kind == "vn")
        {
            glm::vec3 n;
            words >> n.x >> n.y >> n.z;
            parsed.Normals.push_back(n);
            continue;
        }

        if (kind == "vt")
        {
            glm::vec2 uv;
            words >> uv.x >> uv.y;
            parsed.UVs.push_back(uv);
            continue;
        }

        if (kind == "usemtl")
        {
            std::string name;
            words >> name;

            // An object has one material: a group using several is split into one part per material, "<group>" for
            // the first, "<group>.<material>" for the others (Blender writes one "usemtl" per material of an object;
            // Bistro's exporter switches back and forth between two materials dozens of times in one group, and
            // each switch back continues that material's part).
            const size_t   object   = current();
            const uint32_t material = FindMaterial(name);
            Object&        part     = m_Objects[firstObject + object];
            if (part.Material == material && !corners[object].empty()) continue;

            if (const auto found = parts.find(material); found != parts.end())
            {
                active = found->second;
            }
            else if (corners[object].empty())
            {
                // Nothing drawn yet with the material it had: it takes this one instead.
                if (const auto previous = parts.find(part.Material); previous != parts.end() && previous->second == object) parts.erase(previous);
                part.Material   = material;
                parts[material] = object;
            }
            else
            {
                const size_t next = startPart(std::format("{}.{}", group, name));
                m_Objects[firstObject + next].Material = material;
                parts[material] = next;
            }
            continue;
        }

        if (kind == "f")
        {
            std::vector<Corner> polygon;
            std::string corner;
            while (words >> corner)
            {
                std::istringstream parts(corner);
                std::string position, uv, normal;
                std::getline(parts, position, '/');   // "5"
                std::getline(parts, uv,       '/');   // "1"  (may be empty: "5//1")
                std::getline(parts, normal,   '/');   // "1"  (may be missing: "5", "5/1")

                polygon.push_back({
                    .Position = ParseIndex(position, parsed.Positions.size()),
                    .UV       = ParseIndex(uv,       parsed.UVs.size()),
                    .Normal   = ParseIndex(normal,   parsed.Normals.size()),
                });

                if (polygon.back().Position == NoIndex)
                {
                    GramWarning("{}: face corner '{}' has no valid position, face skipped", obj.string(), corner);
                    polygon.clear();
                    break;
                }
            }

            // A polygon of N corners as a fan of N - 2 triangles: (0, 1, 2), (0, 2, 3)... A triangle is one of them.
            std::vector<Corner>& objectCorners = corners[current()];
            for (size_t i = 2; i < polygon.size(); i++)
            {
                objectCorners.insert(objectCorners.end(), { polygon[0], polygon[i - 1], polygon[i] });
            }
            continue;
        }
        // "#", "s", "g", anything else: ignored.
    }

    // Objects without faces (a group naming nothing) dropped: this file's objects aren't referenced yet.
    size_t vertices = 0, triangles = 0, kept = firstObject;
    for (size_t i = 0; i < corners.size(); i++)
    {
        if (corners[i].empty()) continue;

        if (kept != firstObject + i) m_Objects[kept] = std::move(m_Objects[firstObject + i]);
        Object& object = m_Objects[kept];
        object.Geometry = MakeGeometry(parsed, corners[i], object.Pivot);
        vertices  += object.Geometry.Vertices.size();
        triangles += object.Geometry.PrimitiveCount();
        kept++;
    }
    m_Objects.resize(kept);

    GramInfo("{}: {} objects, {} vertices, {} triangles, {} materials, {} textures", obj.string(), kept - firstObject, vertices, triangles, m_Materials.size() - 1, m_Textures.size());
    return true;
}

bool MeshStore::LoadMaterials(const std::filesystem::path& mtl)
{
    std::ifstream file(mtl);
    if (!file.is_open())
    {
        GramWarning("{}: materials not found", mtl.string());
        return false;
    }

    // Blender writes "Tf" only for a material with transmission, its glass; other exporters (3ds Max: Crytek's Sponza)
    // write "Tf 1 1 1" for every material, the filter colour of a transparency that "illum" then turns on or not.
    bool fromBlender = false;
    // Per material read from this file, what only matters outside Blender: its "illum" (-1: none), and the keywords
    // other exporters write instead of Blender's ("Tr" for "d", "Ns" for "Pr"; negative: not in the file).
    struct Read { int Illum = -1; float Tr = -1.0f; float Ns = -1.0f; bool D = false; bool Pr = false; };
    std::vector<Read> read;

    const size_t firstMaterial = m_Materials.size();
    std::string line;
    while (std::getline(file, line))
    {
        std::istringstream words(line);
        std::string kind;
        words >> kind;

        if (kind == "#" && line.find("Blender") != std::string::npos) fromBlender = true;

        if (kind == "newmtl")
        {
            std::string name;
            words >> name;
            m_Materials.push_back({ .Name = name });
            read.push_back({});
            continue;
        }

        // A texture's path, relative to the .mtl ("textures\sponza_arch_diff.png": 3ds Max's backslashes made
        // forward): the last word is the file. Its options before it are skipped, but for a bump map's "-bm <scale>".
        const auto texture = [&](float* bumpScale = nullptr) -> uint32_t
        {
            std::string word, path;
            while (words >> word)
            {
                if (word == "-bm" && bumpScale && words >> *bumpScale) continue;
                path = word;
            }
            std::ranges::replace(path, '\\', '/');
            return path.empty() ? 0 : AddTexture(mtl.parent_path() / path);
        };

        // Every other line describes the material last named. One before any "newmtl" changes the default.
        Material& material = m_Materials.back();
        if      (kind == "Kd") { words >> material.Albedo.r   >> material.Albedo.g   >> material.Albedo.b;   }
        else if (kind == "Pm") { words >> material.Metallic;                                                 }
        else if (kind == "Ke") { words >> material.Emission.r >> material.Emission.g >> material.Emission.b; }
        else if (kind == "Pr") { words >> material.Roughness; if (!read.empty()) read.back().Pr = true;    }
        else if (kind == "Tf") { words >> material.Transmission.x >> material.Transmission.y >> material.Transmission.z; }
        else if (kind == "Ni") { words >> material.Ior;                                                      }
        else if (kind == "d")  { words >> material.Dissolve;  if (!read.empty()) read.back().D  = true;    }
        else if (kind == "Tr" && !read.empty()) { words >> read.back().Tr;                                  }
        else if (kind == "Ns" && !read.empty()) { words >> read.back().Ns;                                  }
        else if (kind == "illum" && !read.empty()) { words >> read.back().Illum;                           }
        else if (kind == "map_Kd")                     { material.AlbedoTexture = texture(); }
        else if (kind == "map_d")                      { material.AlphaTexture  = texture(); }
        else if (kind == "map_Ks")                     { material.SpecularTexture = texture(); }
        else if (kind == "map_Ke")                     { material.EmissionTexture = texture(); }
        else if (kind == "map_bump" || kind == "bump")
        {
            // The same keyword names a height map (Sponza's _bump) or a tangent-space normal map (Bistro's _ddna,
            // CryEngine's): only the file's name tells them apart.
            const uint32_t map = texture(&material.BumpStrength);
            if (map != 0 && IsNormalMap(m_Textures[map - 1])) material.NormalTexture = map;
            else                                              material.BumpTexture   = map;
        }
        // "#", "Ks", "Ps", "Pc", "Pcr", "aniso", "anisor", "map_Ka": ignored.
    }

    // Outside Blender, the .mtl means what the format says rather than what Blender's exporter puts in it:
    if (!fromBlender)
    {
        for (size_t i = 0; i < read.size(); i++)
        {
            Material& material = m_Materials[firstMaterial + i];
            const int mode     = read[i].Illum;

            // Glass where illum turns refraction on (4, 6, 7, 9), all of it: "Tf" is then the colour it filters the
            // light through (Bistro's wine glasses: 0.03 0.05 0.04, Kd black), not how much passes: its hue, normalized
            // and softened by a square root (the tint applies at every surface crossed: the glasses came out green, the
            // liquor bottles stay amber). Elsewhere "Tf" is a filter nothing turned on: no transmission.
            if (mode == 4 || mode == 6 || mode == 7 || mode == 9)
            {
                const float brightest = std::max({ material.Transmission.r, material.Transmission.g, material.Transmission.b });
                material.Albedo       = brightest > 0.0f ? glm::sqrt(material.Transmission / brightest) : glm::vec3(1.0f);
                material.Transmission = glm::vec3(1.0f);
                material.AlbedoTexture = 0;   // a map_Kd for glass was made for alpha blending (Bistro's street lights: a flat grey 51, alpha 8): refracting, it only darkened it
            }
            else material.Transmission = glm::vec3(0.0f);

            // "Tr", the transparency, where there's no "d" (its complement): Bistro's windows, Tr 0.8.
            if (!read[i].D && read[i].Tr >= 0.0f) material.Dissolve = 1.0f - std::clamp(read[i].Tr, 0.0f, 1.0f);

            // "Ns", the specular exponent (0 to 1000), where there's no "Pr": the roughness Blender's OBJ importer
            // makes of it, 1 - sqrt(Ns / 1000) (Ns 5000, the wine glasses: 0, smooth; Sponza's Ns 10: 0.9).
            if (!read[i].Pr && read[i].Ns >= 0.0f) material.Roughness = std::clamp(1.0f - std::sqrt(read[i].Ns / 1000.0f), 0.0f, 1.0f);
        }
    }
    return true;
}

uint32_t MeshStore::AddTexture(const std::filesystem::path& path)
{
    const std::filesystem::path normal = path.lexically_normal();
    const auto found = std::ranges::find(m_Textures, normal);
    if (found != m_Textures.end()) return static_cast<uint32_t>(found - m_Textures.begin()) + 1;

    m_Textures.push_back(normal);
    return static_cast<uint32_t>(m_Textures.size());
}

uint32_t MeshStore::FindMaterial(const std::string& name) const
{
    for (uint32_t i = 1; i < m_Materials.size(); i++)
    {
        if (m_Materials[i].Name == name) return i;
    }
    GramWarning("material '{}' not found, the default one used", name);
    return 0;
}

MeshStore::Material* MeshStore::EditMaterial(std::string_view name)
{
    for (size_t i = 1; i < m_Materials.size(); i++)
    {
        if (m_Materials[i].Name == name) return &m_Materials[i];
    }
    return nullptr;
}

GRAM_NAMESPACE_END
