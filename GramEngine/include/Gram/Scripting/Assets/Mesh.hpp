#pragma once

#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/Math/AABB.hpp"
#include <cstdint>
#include <filesystem>
#include <glm/fwd.hpp>
#include <string>
#include <vector>

GRAM_NAMESPACE_BEGIN

class GLFWApplication;

// The meshes and materials of the scenes loaded from .obj/.mtl files. The vertices are shared by every object of
// the store (an .obj numbers them across the whole file); an object is a list of triangle corners into them.
// Only added to, never removed from: an object's or a material's index stays valid.
class MeshStore : public Layer<GLFWApplication>
{
public:
    static constexpr uint32_t NoIndex = UINT32_MAX;   // a corner without a UV or a normal ("5//1", "5")

    // One corner of a triangle: indices into GetPositions/GetUVs/GetNormals (0-based), in the file's v/vt/vn order.
    struct Corner
    {
        uint32_t Position = NoIndex;
        uint32_t UV       = NoIndex;
        uint32_t Normal   = NoIndex;
    };

    struct Object
    {
        std::string         Name;
        AABBBox             Bounds   = AABBBox::EmptyBox();
        uint32_t            Material = 0;   // into GetMaterials; 0 = the default one, when the file names none
        std::vector<Corner> Corners;        // 3 per triangle
    };

    struct Material
    {
        std::string Name;
        glm::vec3   Albedo       = glm::vec3(0.8f);    // Kd
        float       Metallic     = 0.0f;    // Pm
        glm::vec3   Emission     = glm::vec3(0.0f);    // Ke
        float       Roughness    = 0.5f;    // Pr
        glm::vec3   Transmission = glm::vec3(0.0f);    // Tf: only glass materials have it; none = opaque
        float       Ior          = 1.5f;    // Ni
        float       Dissolve     = 1.0f;    // d: Blender's Alpha, how much of the surface is there (1 = all of it)
    };

public:
    MeshStore();

    // Reads <folder>/<obj> (and the .mtl files it names, next to it): one Object per "o" line.
    bool LoadScene(const std::filesystem::path& folder, const std::filesystem::path& obj);

    const std::vector<glm::vec3>& GetPositions() const { return m_Positions; }
    const std::vector<glm::vec3>& GetNormals()   const { return m_Normals;   }
    const std::vector<glm::vec2>& GetUVs()       const { return m_UVs;       }
    const std::vector<Object>&    GetObjects()   const { return m_Objects;   }
    const std::vector<Material>&  GetMaterials() const { return m_Materials; }

private:
    bool     LoadMaterials(const std::filesystem::path& mtl);
    uint32_t FindMaterial(const std::string& name) const;   // 0 (the default) when there's none by that name

private:
    std::vector<glm::vec3> m_Positions;
    std::vector<glm::vec3> m_Normals;
    std::vector<glm::vec2> m_UVs;
    std::vector<Object>    m_Objects;
    std::vector<Material>  m_Materials;
};

GRAM_NAMESPACE_END
