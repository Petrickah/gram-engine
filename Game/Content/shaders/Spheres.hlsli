// The spheres' walk, shared by every way of finding what a ray hits: the compute kernel (RayTracer.hlsl) and the ray
// tracing pipeline (RayTracing.hlsl), which has no spheres in its acceleration structure (the meshes only, through
// TraceRay) and tests them here, in software. Included after PathTracing.hlsli: it needs Ray, HitRecord, the tests
// and the generated buffers (Spheres, Nodes) and Params.
#pragma once

// Walks the spheres' tree of the Nodes buffer, from `root` (Params.SphereRoot). The meshes have their own walk, two
// levels deep (HitInstances): kept apart, each copy of a walk holds one kind of test only (docs/wave-3-kernel-performance.md).
bool HitBVH(uint root, in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    hitRecord = (HitRecord)0;
    const float3 invDirection = SafeInverse(ray.Direction);
    bool  hitAnything = false;
    float hitClosest  = tmax;

    uint top = 0;
    uint stack[g_StackSize];
    stack[top++] = root;   // the forest in Nodes: one tree per root
    while (top > 0)
    {
        const BVHNode node = Nodes[stack[--top]];

        // hitClosest, not tmax: a box entirely behind the closest hit so far can't hold a closer one. Plus the tie
        // distance: a box starting right at the closest hit may hold a front face tied with it.
        const float reach = hitAnything ? hitClosest + g_TieDistance : hitClosest;
        if (HitBox(node.Min, node.Max, ray.Origin, invDirection, tmin, reach) == g_Miss) continue;

        if (node.Count > 0)    // a leaf: test its spheres, like HitSpheres does
        {
            for (uint index = node.First; index < node.First + node.Count; index++)
            {
                // (Until Task 5.4 this walk also held the triangles' tree, the test picked with if/else, not ?:.
                // HLSL 2018 evaluates both sides of a ternary: both tests ran and a miss's unwritten record was
                // kept, the dark spot of Task 3.3b.)
                HitRecord temp;
                const bool hit = HitSphere(Spheres[Params.LargeCount + index], ray, tmin, reach, temp);
                temp.Sphere = Params.LargeCount + index;

                if (hit && (!hitAnything || Replaces(temp, hitRecord)))
                {
                    hitAnything = true;
                    hitClosest  = temp.Distance;
                    hitRecord   = temp;
                    if (anyHit) return true;   // a shadow ray: anything in the way is enough
                }
            }
        }
        // An interior node: its children are at node.First and node.First + 1, absolute indices in Nodes (the
        // forest's: BVHTree::Add makes them so).
        else if (top + 2 <= g_StackSize)   // an interior node: walk both children (guarded: the stack is fixed)
        {
            const BVHNode left    = Nodes[node.First];
            const BVHNode right   = Nodes[node.First + 1];
            const float   toLeft  = HitBox(left.Min,  left.Max,  ray.Origin, invDirection, tmin, reach);
            const float   toRight = HitBox(right.Min, right.Max, ray.Origin, invDirection, tmin, reach);

            // The farther one pushed first: the nearer is popped next, and a hit in it may make the farther one skippable.
            const bool  leftIsNearer = toLeft <= toRight;
            const float nearDist = leftIsNearer ? toLeft  : toRight;
            const float farDist  = leftIsNearer ? toRight : toLeft;
            const uint  nearNode = leftIsNearer ? node.First : node.First + 1;
            const uint  farNode  = leftIsNearer ? node.First + 1 : node.First;

            // Only boxes the ray hits: room for both is checked above. (Until 2026-12-02 this read
            // `farDist != g_Miss || top < g_StackSize`, always true there, so missed children were pushed too,
            // and each was popped, read and tested again for nothing.)
            if (farDist  != g_Miss) stack[top++] = farNode;
            if (nearDist != g_Miss) stack[top++] = nearNode;
        }
    }

    return hitAnything;
}

bool HitSpheres(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    HitRecord temp;
    bool hitAnything = false;
    float hitClosest = tmax;

    // Without the tree: every sphere. With it, only the large ones (Spheres[0, LargeCount): the ground, outside
    // the tree) one by one, then the tree, which starts with tmax already shortened by them.
    const uint linearCount = Params.UseBvh != 0 ? Params.LargeCount : Params.SphereCount;
    for (uint index = 0; index < linearCount; index++)
    {
        if (HitSphere(Spheres[index], ray, tmin, hitClosest, temp))
        {
            temp.Sphere = index;
            hitAnything = true;
            hitClosest  = temp.Distance;
            hitRecord   = temp;
            if (anyHit) return true;
        }
    }

    // Nested ifs, not &&: HLSL 2018 (-HV 2018) evaluates both sides of && and ||, so HitBVH ran even with no sphere
    // tree, from whatever node the root named, reading its triangle leaves as Spheres, past their end.
    if (Params.UseBvh != 0 && Params.SphereRoot != g_NoRoot)
    {
        if (HitBVH(Params.SphereRoot, ray, tmin, hitClosest, anyHit, temp))
        {
            hitAnything = true;
            hitRecord   = temp;
        }
    }

    return hitAnything;
}
