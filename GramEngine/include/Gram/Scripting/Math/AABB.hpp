#pragma once

#include <glm/glm.hpp>
#include <limits>

GRAM_NAMESPACE_BEGIN

struct AABBBox
{
    glm::vec3 Min = glm::vec3(0.0f, 0.0f, 0.0f);
    glm::vec3 Max = glm::vec3(0.0f, 0.0f, 0.0f);

    glm::vec3 Center()                        const { return (Min + Max) / 2.0f; }
    AABBBox Grow(const AABBBox& other)        const { return AABBBox { .Min = glm::min(Min, other.Min), .Max = glm::max(Max, other.Max) }; }
    AABBBox Grow(const glm::vec3& point)      const { return AABBBox { .Min = glm::min(Min, point), .Max = glm::max(Max, point) }; }

    static Gram::AABBBox EmptyBox()           { return { .Min = glm::vec3( std::numeric_limits<float>::max()), .Max = glm::vec3(-std::numeric_limits<float>::max()) }; }
    static float Area(const Gram::AABBBox& b) { const glm::vec3 e = b.Max - b.Min; return 2.0f * (e.x * e.y + e.y * e.z + e.z * e.x); }
};

GRAM_NAMESPACE_END