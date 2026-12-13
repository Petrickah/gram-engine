#include "Gram/Common.hpp"
#include "Gram/Scripting/Math/BVHTree.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <format>
#include <limits>

GRAM_NAMESPACE_BEGIN

static bool Inside(glm::vec3 innerMin, glm::vec3 innerMax, const BVHTree::Node& outer)
{
    return glm::all(glm::lessThanEqual(outer.Min, innerMin)) && glm::all(glm::lessThanEqual(innerMax, outer.Max));
}

uint32_t BVHTree::Add(std::span<Primitive> primitives, Strategy strategy, std::string name)
{
    if (primitives.empty()) return NoRoot;

    const auto start = std::chrono::steady_clock::now();
    m_Strategy = strategy;
    m_Nodes.reserve(m_Nodes.size() + 2 * primitives.size());   // a binary tree over N primitives has at most 2N - 1 nodes

    const uint32_t root = static_cast<uint32_t>(m_Nodes.size());
    m_Nodes.emplace_back();
    Split(primitives, root, 0, primitives.size());
    const auto end = std::chrono::steady_clock::now();

    Tree tree { .Name = std::move(name), .Root = root, .TreeStats = Validate(root, primitives) };
    tree.TreeStats.BuildMs = std::chrono::duration<float, std::milli>(end - start).count();
    m_Trees.push_back(std::move(tree));
    return root;
}

void BVHTree::Truncate(size_t nodeCount)
{
    if (nodeCount >= m_Nodes.size()) return;
    m_Nodes.resize(nodeCount);
    std::erase_if(m_Trees, [&](const Tree& tree) { return tree.Root >= nodeCount; });
}

BVHTree::Stats BVHTree::GetStats() const
{
    Stats forest;
    for (const Tree& tree : m_Trees)
    {
        const Stats& s = tree.TreeStats;
        forest.Trees       += 1;
        forest.Primitives  += s.Primitives;
        forest.Nodes       += s.Nodes;
        forest.Leaves      += s.Leaves;
        forest.MaxDepth     = std::max(forest.MaxDepth,    s.MaxDepth);
        forest.MaxLeafSize  = std::max(forest.MaxLeafSize, s.MaxLeafSize);
        forest.BuildMs     += s.BuildMs;
        if (forest.Error.empty() && !s.Error.empty()) forest.Error = std::format("{}: {}", tree.Name, s.Error);
    }

    // Every node in exactly one tree: the trees' own counts add up to the array.
    if (forest.Error.empty() && forest.Nodes != m_Nodes.size())
    {
        forest.Error = std::format("the trees hold {} nodes, the forest {}", forest.Nodes, m_Nodes.size());
    }
    return forest;
}

// Visits node `index` (at `depth`) and everything under it: counts into `stats`, marks each primitive a leaf
// holds in `seen`, and stops at the first problem (written to stats.Error).
void BVHTree::Visit(std::span<const Primitive> primitives, std::vector<uint32_t>& seen, BVHTree::Stats& stats, uint32_t index, uint32_t depth) const
{
    if (!stats.Error.empty()) return;   // a problem was already found elsewhere: stop walking

    const Node& node = m_Nodes[index]; stats.Nodes++;

    if (node.Count > 0)    // a leaf: stop here
    {
        stats.Leaves++;
        stats.MaxDepth    = std::max(stats.MaxDepth,    depth);
        stats.MaxLeafSize = std::max(stats.MaxLeafSize, node.Count);

        // Its primitives are [First, First + Count): that range must exist...
        if (node.First + node.Count > primitives.size())
        {
            stats.Error = std::format("leaf {} points past the last primitive", index);
            return;
        }

        for (uint32_t primitive = node.First; primitive < node.First + node.Count; primitive++)
        {
            // ...each primitive must fit in the leaf's box...
            const AABBBox box = primitives[primitive].Box;
            if (!Inside(box.Min, box.Max, node))
            {
                stats.Error = std::format("primitive {} is not inside leaf {}", primitive, index);
                return;
            }

            // ...and is counted, to find the ones in no leaf or in two (checked in Validate).
            seen[primitive]++;
        }

        return;
    }

    // An interior node: both children must exist, and fit in its box.
    if (node.First + 1 >= m_Nodes.size()) { stats.Error = std::format("node {}: a child index past the end", index); return; }

    for (uint32_t child = node.First; child <= node.First + 1; child++)
    {
        if (!Inside(m_Nodes[child].Min, m_Nodes[child].Max, node))
        {
            stats.Error = std::format("node {} is not inside its parent {}", child, index);
            return;
        }
    }

    Visit(primitives, seen, stats, node.First + 0, depth + 1);
    Visit(primitives, seen, stats, node.First + 1, depth + 1);
}

BVHTree::Stats BVHTree::Validate(uint32_t root, std::span<const Primitive> primitives) const
{
    BVHTree::Stats stats { .Trees = 1, .Primitives = static_cast<uint32_t>(primitives.size()) };
    const uint32_t stackSize = m_StackSize;
    std::vector<uint32_t> seen(primitives.size(), 0);   // seen[i] = how many leaves hold primitive i
    if (root < m_Nodes.size()) Visit(primitives, seen, stats, root, 0);

    // Every primitive in exactly one leaf: 0 = lost from the tree, 2 = in two leaves.
    for (size_t primitive = 0; primitive < seen.size() && stats.Error.empty(); primitive++)
    {
        if (seen[primitive] != 1) stats.Error = std::format("primitive {} is in {} leaves", primitive, seen[primitive]);
    }

    if (stats.Error.empty() && stats.MaxDepth + 1 > stackSize)
    {
        stats.Error = std::format("depth {} needs a stack of {}, the traversal has {}", stats.MaxDepth, stats.MaxDepth + 1, stackSize);
    }

    return stats;
}

// Fills node `nodeIndex`, which covers primitives [first, first + count): a leaf, or two children appended.
void BVHTree::Split(std::span<Primitive> primitives, size_t nodeIndex, size_t first, size_t count)
{
    const AABBBox bbox = Cover(primitives, first, count);
    m_Nodes[nodeIndex].Min = bbox.Min;
    m_Nodes[nodeIndex].Max = bbox.Max;

    if (count <= 2)    // a leaf: its primitives are [first, first + count)
    {
        m_Nodes[nodeIndex].First = static_cast<uint32_t>(first);
        m_Nodes[nodeIndex].Count = static_cast<uint32_t>(count);
        return;
    }

    int   axis = 0;
    float cut  = 0.0f;
    const bool split = (m_Strategy == Strategy::Sah) ? SahCut(primitives, first, count, bbox, axis, cut)
                                                     : MidpointCut(bbox, axis, cut);
    if (!split)   // cheaper as a leaf (SAH only): all its primitives, tested one by one
    {
        m_Nodes[nodeIndex].First = static_cast<uint32_t>(first);
        m_Nodes[nodeIndex].Count = static_cast<uint32_t>(count);
        return;
    }

    // 3. centers below the cut first, the rest after (std::partition: quicksort's partition step)
    auto begin  = primitives.begin() + first;
    auto middle = std::partition(begin, begin + count, [&](const Primitive& p) -> bool { return p.Centroid[axis] < cut; });
    uint32_t leftCount = static_cast<uint32_t>(middle - begin);
    if (leftCount == 0 || leftCount == count) leftCount = count / 2;   // all centers on one side: cut by index

    // 4. two children, next to each other, then fill them
    const uint32_t left = static_cast<uint32_t>(m_Nodes.size());
    m_Nodes.emplace_back();
    m_Nodes.emplace_back();
    m_Nodes[nodeIndex].First = left;   // interior: First = the left child, the right one is First + 1
    m_Nodes[nodeIndex].Count = 0;

    Split(primitives, left + 0, first + 0,         leftCount + 0);
    Split(primitives, left + 1, first + leftCount, count - leftCount);
}

// The middle of the box's longest axis: always cuts (a node whose centers all land on one side is cut by
// index in Split).
bool BVHTree::MidpointCut(const AABBBox& box, int& axis, float& cut)
{
    const glm::vec3 extent = box.Max - box.Min;
    axis = 0;
    if (extent.y > extent[axis]) axis = 1;
    if (extent.z > extent[axis]) axis = 2;
    cut = 0.5f * (box.Min[axis] + box.Max[axis]);
    return true;
}

bool BVHTree::SahCut(std::span<const Primitive> primitives, size_t first, size_t count, const AABBBox& nodeBox, int& outAxis, float& outCut)
{
    // Every primitive goes into one of 8 equal slices ("bins") of the centers' range, per axis; each of the 7
    // planes between slices is a candidate cut, priced by SAH: a child's cost = its surface area (how likely
    // a ray enters it) x its primitive count (what it then tests), relative to this node's area.
    constexpr int bins = 8;
    float bestCost = static_cast<float>(count);   // making this node a leaf: test all its primitives
    int   bestAxis = -1;
    float bestCut  = 0.0f;

    for (int axis = 0; axis < 3; axis++)
    {
        float lo = std::numeric_limits<float>::max(), hi = -lo;   // the range of the centers on this axis
        for (size_t i = first; i < first + count; i++) { lo = std::min(lo, primitives[i].Centroid[axis]); hi = std::max(hi, primitives[i].Centroid[axis]); }
        if (hi - lo < 1e-6f) continue;                            // every center in one place: no cut on this axis

        std::array<AABBBox, bins> box;   box.fill(AABBBox::EmptyBox());
        std::array<uint32_t, bins> n {};
        for (size_t i = first; i < first + count; i++)
        {
            const int b = std::min(bins - 1, static_cast<int>((primitives[i].Centroid[axis] - lo) / (hi - lo) * bins));
            box[b] = box[b].Grow(primitives[i].Box);
            n[b]++;
        }

        for (int cut = 1; cut < bins; cut++)   // the plane between slice cut - 1 and slice cut
        {
            AABBBox left = AABBBox::EmptyBox(), right = AABBBox::EmptyBox();
            uint32_t nl = 0, nr = 0;
            for (int b = 0;   b < cut;  b++) { if (n[b]) { left  = left.Grow(box[b]);  nl += n[b]; } }
            for (int b = cut; b < bins; b++) { if (n[b]) { right = right.Grow(box[b]); nr += n[b]; } }
            if (nl == 0 || nr == 0) continue;

            const float cost = 1.0f + (AABBBox::Area(left) * nl + AABBBox::Area(right) * nr) / AABBBox::Area(nodeBox);   // 1 = the cost of visiting the node
            if (cost < bestCost) { bestCost = cost; bestAxis = axis; bestCut = lo + (hi - lo) * cut / bins; }
        }
    }

    outAxis = bestAxis;
    outCut  = bestCut;
    return bestAxis >= 0;   // no cut cheaper than testing everything: keep it a leaf
}

AABBBox BVHTree::Cover(std::span<const Primitive> primitives, size_t first, size_t count)
{
    AABBBox aabb = primitives[first].Box;

    for (size_t it = first; it < first + count - 1; ++it)
    {
        aabb = aabb.Grow(primitives[it + 1].Box);
    }

    return aabb;
}

GRAM_NAMESPACE_END
