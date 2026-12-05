#include "Gram/Common.hpp"
#include "Gram/Scripting/Math/AABB.hpp"
#include "Gram/Scripting/Assets/Mesh.hpp"

#include <charconv>
#include <cstddef>
#include <fstream>
#include <sstream>
#include <string>

GRAM_NAMESPACE_BEGIN

MeshStore::MeshStore()
{
    // Material 0: what an object without "usemtl" gets (Blender's plain grey diffuse).
    m_Materials.push_back({ .Name = "Default" });
}

// One number of a face's corner ("5" of "5/1/1"), 1-based in the file, made 0-based. A negative one counts back
// from the last element read so far (-1 = the last). Empty ("5//1") or unreadable = NoIndex.
static uint32_t ParseIndex(const std::string& text, size_t count)
{
    long value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (text.empty() || error != std::errc() || value == 0) return MeshStore::NoIndex;

    const long index = value > 0 ? value - 1 : static_cast<long>(count) + value;
    return index >= 0 && index < static_cast<long>(count) ? static_cast<uint32_t>(index) : MeshStore::NoIndex;
}

bool MeshStore::LoadScene(const std::filesystem::path& folder, const std::filesystem::path& obj)
{
    std::ifstream file(folder / obj);
    if (!file.is_open())
    {
        GramWarning("{}: scene not found", (folder / obj).string());
        return false;
    }

    // The object the next faces and "usemtl" belong to: created on demand when the file has none yet.
    auto current = [this]() -> Object&
    {
        if (m_Objects.empty()) m_Objects.push_back({ .Name = "Object" });
        return m_Objects.back();
    };

    // The file numbers its vertices from 1, the store from what's already in it (an earlier scene).
    const size_t firstPosition = m_Positions.size();
    const size_t firstUV       = m_UVs.size();
    const size_t firstNormal   = m_Normals.size();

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
            LoadMaterials(folder / mtl);   // next to the .obj
            continue;
        }

        if (kind == "o")
        {
            std::string name;
            words >> name;
            m_Objects.push_back({ .Name = name });
            continue;
        }

        if (kind == "v")
        {
            glm::vec3 p;
            words >> p.x >> p.y >> p.z;
            m_Positions.push_back(p);
            continue;
        }

        if (kind == "vn")
        {
            glm::vec3 n;
            words >> n.x >> n.y >> n.z;
            m_Normals.push_back(n);
            continue;
        }

        if (kind == "vt")
        {
            glm::vec2 uv;
            words >> uv.x >> uv.y;
            m_UVs.push_back(uv);
            continue;
        }

        if (kind == "usemtl")
        {
            std::string name;
            words >> name;
            current().Material = FindMaterial(name);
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

                // Indices relative to this file, then offset into the store.
                const auto offset = [](uint32_t index, size_t first) { return index == NoIndex ? NoIndex : static_cast<uint32_t>(first + index); };
                polygon.push_back({
                    .Position = offset(ParseIndex(position, m_Positions.size() - firstPosition), firstPosition),
                    .UV       = offset(ParseIndex(uv,       m_UVs.size()       - firstUV),       firstUV),
                    .Normal   = offset(ParseIndex(normal,   m_Normals.size()   - firstNormal),   firstNormal),
                });

                if (polygon.back().Position == NoIndex)
                {
                    GramWarning("{}: face corner '{}' has no valid position, face skipped", obj.string(), corner);
                    polygon.clear();
                    break;
                }
            }

            // A polygon of N corners as a fan of N - 2 triangles: (0, 1, 2), (0, 2, 3)... A triangle is one of them.
            Object& object = current();
            for (size_t i = 2; i < polygon.size(); i++)
            {
                object.Corners.insert(object.Corners.end(), { polygon[0], polygon[i - 1], polygon[i] });
                object.Bounds = object.Bounds.Grow(m_Positions[polygon[0].Position]);
                object.Bounds = object.Bounds.Grow(m_Positions[polygon[i].Position]);
                object.Bounds = object.Bounds.Grow(m_Positions[polygon[i - 1].Position]);
            }
            continue;
        }
        // "#", "s", "g", anything else: ignored.
    }

    GramInfo("{}: {} objects, {} positions, {} materials", obj.string(), m_Objects.size(), m_Positions.size(), m_Materials.size() - 1);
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

    std::string line;
    while (std::getline(file, line))
    {
        std::istringstream words(line);
        std::string kind;
        words >> kind;

        if (kind == "newmtl")
        {
            std::string name;
            words >> name;
            m_Materials.push_back({ .Name = name });
            continue;
        }

        // Every other line describes the material last named. One before any "newmtl" changes the default.
        Material& material = m_Materials.back();
        if      (kind == "Kd") { words >> material.Albedo.r   >> material.Albedo.g   >> material.Albedo.b;   }
        else if (kind == "Pm") { words >> material.Metallic;                                                 }
        else if (kind == "Ke") { words >> material.Emission.r >> material.Emission.g >> material.Emission.b; }
        else if (kind == "Pr") { words >> material.Roughness;                                                }
        else if (kind == "Tf") { words >> material.Transmission.x >> material.Transmission.y >> material.Transmission.z; }
        else if (kind == "Ni") { words >> material.Ior;                                                      }
        else if (kind == "d")  { words >> material.Dissolve;                                                 }
        // "#", "Ks", "illum", "Ps", "Pc", "Pcr", "aniso", "anisor": ignored.
    }
    return true;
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

GRAM_NAMESPACE_END
