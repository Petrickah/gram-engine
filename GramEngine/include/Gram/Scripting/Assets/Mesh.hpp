#pragma once

#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/Assets/Geometry.hpp"
#include <cstdint>
#include <filesystem>
#include <glm/fwd.hpp>
#include <string>
#include <vector>

GRAM_NAMESPACE_BEGIN

class GLFWApplication;

// The meshes and materials of the scenes loaded from .obj/.mtl files. Each object is a geometry of its own, its
// vertices in object space: around its bounds' centre (the Pivot, where the file had it), which is where a
// Transform turns and scales it. Only added to, never removed from: an object's or a material's index stays valid.
class MeshStore : public Layer<GLFWApplication>
{
public:
    struct Object
    {
        std::string    Name;
        uint32_t       Material = 0;                  // into GetMaterials; 0 = the default one, when the file names none
        glm::vec3      Pivot    = glm::vec3(0.0f);    // its bounds' centre in the file: subtracted from its vertices
        Gram::Geometry Geometry;                      // triangles, in object space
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

    // Reads <folder>/<obj> (and the .mtl files it names, next to it): one Object per "o" line, its corners made
    // into vertices (one per distinct v/vt/vn combination) and indices, 3 per triangle.
    bool LoadScene(const std::filesystem::path& folder, const std::filesystem::path& obj);

    const std::vector<Object>&    GetObjects()   const { return m_Objects;   }
    const std::vector<Material>&  GetMaterials() const { return m_Materials; }

private:
    bool     LoadMaterials(const std::filesystem::path& mtl);
    uint32_t FindMaterial(const std::string& name) const;   // 0 (the default) when there's none by that name

private:
    std::vector<Object>    m_Objects;
    std::vector<Material>  m_Materials;
};

GRAM_NAMESPACE_END
