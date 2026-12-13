#pragma once

#include "Gram/Scripting/Math/AABB.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

GRAM_NAMESPACE_BEGIN

// A forest of bounding volume hierarchies in one array of nodes, each tree over primitives it knows only by their
// boxes and centres: spheres, triangles, instances, whatever the caller makes boxes of. Each tree is one block of
// the array, its root first; every index in a node is absolute (into this array), so the whole array is uploaded
// as it is and a tree is walked from its root. Add reorders the primitives into the tree's order (leaf after leaf),
// so the caller reorders its own array the same way, through each Primitive's Index; a leaf's First and Count are
// positions in that reordered array (the caller's, not this one's). Trees that change often go last: Truncate
// drops every tree from a node on, to add them again.
class BVHTree
{
public:
    struct Primitive
    {
        AABBBox   Box;
        glm::vec3 Centroid;
        uint32_t  Index;    // where it is in the caller's array
    };

    // A node: a leaf holds primitives [First, First + Count) of its tree; an interior node (Count = 0) has its
    // children at First and First + 1 of the forest. The same 32 bytes as the shaders' BVHNode, uploaded as they are.
    struct Node
    {
        glm::vec3 Min   = glm::vec3(0.0f);
        uint32_t  First = 0;
        glm::vec3 Max   = glm::vec3(0.0f);
        uint32_t  Count = 0;
    };

    // One tree's, or the whole forest's (GetStats: summed, or the largest, or the first error).
    struct Stats
    {
        uint32_t    Trees = 0;             // 1 for one tree
        uint32_t    Primitives = 0;
        uint32_t    Nodes = 0, Leaves = 0;
        uint32_t    MaxDepth = 0;          // the root is depth 0
        uint32_t    MaxLeafSize = 0;       // primitives in the fullest leaf
        float       BuildMs = 0.0f;        // how long Add took (validating not counted)
        std::string Error;                 // empty = valid; else the first problem found
    };

    // A tree of the forest, as Add left it: checked right after it was built, while its primitives were at hand.
    struct Tree
    {
        std::string Name;                  // what the caller called it: "triangles", "BLAS Suzanne", "TLAS"
        uint32_t    Root = 0;              // its nodes are [Root, the next tree's Root)
        Stats       TreeStats;
    };

    // How a node's primitives are cut in two: at the middle of the longest axis, or at the cheapest of 7 cuts
    // per axis by the Surface Area Heuristic (which may also decide a node is cheaper left as a leaf).
    enum class Strategy { Midpoint, Sah };

    static constexpr uint32_t NoRoot = UINT32_MAX;   // what Add returns for no primitives: a tree with no node

public:
    // stackSize: what the traversal walking these trees keeps (the shader's g_StackSize); a tree deeper than
    // stackSize - 1 is reported invalid.
    explicit BVHTree(uint32_t stackSize = 32) : m_StackSize(stackSize) {}

    // Builds a tree over `primitives` after the ones already here, times and validates it (GetTrees().back()), and
    // returns its root (NoRoot when empty: no tree is added).
    uint32_t Add(std::span<Primitive> primitives, Strategy strategy = Strategy::Sah, std::string name = {});

    // Drops every node from `nodeCount` on (the trees added after that point): a size Size() returned earlier.
    void Truncate(size_t nodeCount);
    void Clear() { m_Nodes.clear(); m_Trees.clear(); }
    size_t Size() const { return m_Nodes.size(); }

    const std::vector<Tree>& GetTrees() const { return m_Trees; }
    Stats GetStats() const;   // the whole forest: every tree's counts together

    // Walks the tree at `root` once: checks it against `primitives` (the array Add reordered) and counts it.
    Stats Validate(uint32_t root, std::span<const Primitive> primitives) const;

    const std::vector<Node>& GetNodes() const { return m_Nodes; }
    const Node& operator[](size_t index) const { return m_Nodes[index]; }
          Node& operator[](size_t index)       { return m_Nodes[index]; }

private:
    AABBBox Cover(std::span<const Primitive> primitives, size_t first, size_t count);

    void Split(std::span<Primitive> primitives, size_t nodeIndex, size_t first, size_t count);

    // Where to cut primitives [first, first + count): an axis (0, 1, 2) and a position on it. False = don't
    // cut, keep the node a leaf.
    static bool MidpointCut(const AABBBox& box, int& axis, float& cut);
    static bool SahCut(std::span<const Primitive> primitives, size_t first, size_t count, const AABBBox& nodeBox, int& outAxis, float& outCut);
    void Visit(std::span<const Primitive> primitives, std::vector<uint32_t>& seen, Stats& stats, uint32_t index, uint32_t depth) const;

private:
    std::vector<Node> m_Nodes;
    std::vector<Tree> m_Trees;   // in the order of their nodes
    Strategy          m_Strategy  = Strategy::Sah;
    uint32_t          m_StackSize = 32;
};

GRAM_NAMESPACE_END
