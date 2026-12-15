#pragma once

#include "Gram/Scripting/ECS/World.hpp"
#include "Gram/Scripting/Assets/Geometry.hpp"
#include <cstdint>
#include <filesystem>
#include <glm/fwd.hpp>
#include <string>
#include <string_view>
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
        uint32_t    AlbedoTexture = 0;      // map_Kd: into GetTextures, plus one; 0 = none
        uint32_t    AlphaTexture  = 0;      // map_d: a grey mask, its red channel cuts the surface out (leaves, chains); 0 = none
        uint32_t    BumpTexture   = 0;      // map_bump / bump: a height map; 0 = none
        uint32_t    NormalTexture = 0;      // map_bump / bump naming a tangent-space normal map (_ddn, _ddna, _normal, _nrm); 0 = none
        float       BumpStrength  = 1.0f;   // map_bump's -bm option: how strongly the height map tilts the normal
        uint32_t    SpecularTexture  = 0;      // map_Ks: a grey specular/gloss value, read from its red (the loader moves an alpha-only map there); 0 = none
        uint32_t    EmissionTexture  = 0;      // map_Ke: an emission colour (sRGB); 0 = none
        float       EmissionStrength = 1.0f;   // what map_Ke is multiplied by: Bistro gives no strength (Ke 0 0 0)
        uint32_t    Lamp             = 0;      // not from the file, the scene's (SceneSetup): 1 a bulb, 2 the glass around one, 3 a spotlight's lens
    };

public:
    MeshStore();

    // Reads <folder>/<obj> (and the .mtl files it names, next to it): one Object per "o" line, its corners made
    // into vertices (one per distinct v/vt/vn combination) and indices, 3 per triangle.
    bool LoadScene(const std::filesystem::path& folder, const std::filesystem::path& obj);
    // Empty again, as constructed (only the default material): another scene loads next (the editor's scene switch).
    void Clear();

    const std::vector<Object>&    GetObjects()   const { return m_Objects;   }
    Material* EditMaterial(std::string_view name);   // by its .mtl name, to change after loading; nullptr when there's none
    const std::vector<Material>&  GetMaterials() const { return m_Materials; }
    // Every texture the materials name, once each, as paths next to the executable (the .mtl's folder + its path).
    const std::vector<std::filesystem::path>& GetTextures() const { return m_Textures; }

private:
    bool     LoadMaterials(const std::filesystem::path& mtl);
    uint32_t FindMaterial(const std::string& name) const;   // 0 (the default) when there's none by that name
    uint32_t AddTexture(const std::filesystem::path& path);      // its index plus one, the same path once

private:
    std::vector<Object>    m_Objects;
    std::vector<Material>  m_Materials;
    std::vector<std::filesystem::path> m_Textures;
};

GRAM_NAMESPACE_END
