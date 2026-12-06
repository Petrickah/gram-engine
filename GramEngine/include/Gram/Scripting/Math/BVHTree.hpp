#pragma once

#include "Gram/Scripting/Math/AABB.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

GRAM_NAMESPACE_BEGIN

// A bounding volume hierarchy over primitives it knows only by their boxes and centres: spheres, triangles,
// instances, whatever the caller makes boxes of. Create reorders the primitives into the tree's order (leaf after
// leaf), so the caller reorders its own array the same way, through each Primitive's Index.
class BVHTree
{
public:
    struct Primitive
    {
        AABBBox   Box;
        glm::vec3 Centroid;
        uint32_t  Index;    // where it is in the caller's array
    };

    // A node: a leaf holds primitives [First, First + Count); an interior node (Count = 0) has its children at
    // First and First + 1. The same 32 bytes as the shaders' BVHNode, so the nodes can be uploaded as they are.
    struct Node
    {
        glm::vec3 Min   = glm::vec3(0.0f);
        uint32_t  First = 0;
        glm::vec3 Max   = glm::vec3(0.0f);
        uint32_t  Count = 0;
    };

    struct Stats
    {
        uint32_t    Nodes = 0, Leaves = 0;
        uint32_t    MaxDepth = 0;          // the root is depth 0
        uint32_t    MaxLeafSize = 0;       // primitives in the fullest leaf
        float       BuildMs = 0.0f;        // set by whoever times Create
        std::string Error;                 // empty = valid; else the first problem found
    };

    // How a node's primitives are cut in two: at the middle of the longest axis, or at the cheapest of 7 cuts
    // per axis by the Surface Area Heuristic (which may also decide a node is cheaper left as a leaf).
    enum class Strategy { Midpoint, Sah };

public:
    BVHTree() = default;
    static BVHTree Create(std::span<Primitive> primitives, Strategy strategy = Strategy::Sah);

    // Walks the whole tree once: checks it against `primitives` (the array Create reordered) and counts it. A
    // tree deeper than `stackSize` - 1 is an error too: the traversal that walks it keeps a stack that big.
    Stats Validate(std::span<const Primitive> primitives, uint32_t stackSize) const;

    const std::vector<Node>& GetNodes() const { return m_Nodes; }
    const Node& operator[](size_t index) const { return m_Nodes[index]; }
          Node& operator[](size_t index)       { return m_Nodes[index]; }

private:
    explicit BVHTree(size_t size);
    AABBBox Cover(std::span<const Primitive> primitives, size_t first, size_t count);

    void Split(std::span<Primitive> primitives, size_t nodeIndex, size_t first, size_t count);

    // Where to cut primitives [first, first + count): an axis (0, 1, 2) and a position on it. False = don't
    // cut, keep the node a leaf.
    static bool MidpointCut(const AABBBox& box, int& axis, float& cut);
    static bool SahCut(std::span<const Primitive> primitives, size_t first, size_t count, const AABBBox& nodeBox, int& outAxis, float& outCut);
    void Visit(std::span<const Primitive> primitives, std::vector<uint32_t>& seen, Stats& stats, uint32_t index, uint32_t depth) const;

private:
    std::vector<Node> m_Nodes;
    Strategy          m_Strategy = Strategy::Sah;
};

GRAM_NAMESPACE_END
