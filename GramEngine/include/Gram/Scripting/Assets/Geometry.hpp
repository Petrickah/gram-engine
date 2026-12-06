#pragma once

#include "Gram/Scripting/Math/AABB.hpp"

#include <cstdint>
#include <vector>

GRAM_NAMESPACE_BEGIN

// One vertex, the same for every kind of geometry: a triangle's corner leaves Radius at 0, a sphere is its centre
// and a radius. No Normal (all 0) = the file gave the corner none: whoever draws it uses the face's flat normal.
struct Vertex
{
    glm::vec3 Position = glm::vec3(0.0f);
    float     Radius   = 0.0f;
    glm::vec3 Normal   = glm::vec3(0.0f);
    glm::vec2 UV       = glm::vec2(0.0f);
};

// What a group of indices is: 3 make a triangle, 1 a sphere. A geometry holds one kind only (as a Vulkan
// acceleration structure's geometry does), so the kind is never asked per primitive.
enum class GeometryKind : uint32_t { Triangles, Spheres };

constexpr uint32_t IndicesPerPrimitive(GeometryKind kind) { return kind == GeometryKind::Triangles ? 3u : 1u; }

// Vertices and the indices into them that make its primitives: a rasterizer's vertex and index buffers, and an
// acceleration structure's input. A BVH over it reorders the primitives (groups of indices), never the vertices.
struct Geometry
{
    GeometryKind          Kind = GeometryKind::Triangles;
    std::vector<Vertex>   Vertices;
    std::vector<uint32_t> Indices;    // IndicesPerPrimitive(Kind) per primitive
    AABBBox               Bounds = AABBBox::EmptyBox();

    size_t PrimitiveCount() const { return Indices.size() / IndicesPerPrimitive(Kind); }
};

GRAM_NAMESPACE_END
