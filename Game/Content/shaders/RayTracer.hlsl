#include "RayTracer.generated.hlsli"
#include "PathTracing.hlsli"

// The compute kernel: what's its own is how a ray finds what it hits (HitScene: the spheres' and the meshes' trees
// walked in software, or the meshes through the TLAS with RayQuery in the GRAM_RAY_QUERY variant) and the entry
// point. Everything else, the path tracer itself, is PathTracing.hlsli's.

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

// Walks one geometry's BLAS from `root`, in object space: `ray` already moved there by its instance (its direction
// not normalized, so a distance along it is the world ray's too). A leaf's First is relative to the geometry's
// primitives, Primitives[firstPrimitive + First...]. The record comes back in object space.
bool HitBlas(uint root, uint firstPrimitive, uint material, in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    hitRecord = (HitRecord)0;
    const float3 invDirection = SafeInverse(ray.Direction);

    // The closest hit so far, as little as names it: the record is made once, at the end (TriangleHit).
    bool   hitAnything  = false;
    float  hitClosest   = tmax;
    uint   hitPrimitive = 0;
    float2 hitUV        = 0.0f;
    bool   hitFront     = false;

    uint top = 0;
    uint stack[g_StackSize];
    stack[top++] = root;
    while (top > 0)
    {
        const BVHNode node = Nodes[stack[--top]];

        const float reach = hitAnything ? hitClosest + g_TieDistance : hitClosest;   // as in HitBVH
        if (HitBox(node.Min, node.Max, ray.Origin, invDirection, tmin, reach) == g_Miss) continue;

        if (node.Count > 0)    // a leaf: its triangles
        {
            for (uint index = node.First; index < node.First + node.Count; index++)
            {
                const uint          primitive = firstPrimitive + index;
                const PrimitiveData p         = Primitives[primitive];

                float  distance;
                float2 uv;
                bool   front;
                if (IntersectTriangle(p.Position0, p.Position1, p.Position2, ray, tmin, reach, distance, uv, front))
                {
                    // Replaces' rule, on what's kept: clearly nearer wins; a tie goes to the front face.
                    bool replaces = !hitAnything || distance < hitClosest - g_TieDistance;
                    if (!replaces && distance < hitClosest + g_TieDistance && front && !hitFront) replaces = true;

                    if (replaces)
                    {
                        hitAnything  = true;
                        hitClosest   = distance;
                        hitPrimitive = primitive;
                        hitUV        = uv;
                        hitFront     = front;
                        if (anyHit) break;   // a shadow ray: anything in the way is enough
                    }
                }
            }
            if (anyHit && hitAnything) break;
        }
        else if (top + 2 <= g_StackSize)   // an interior node: both children, the nearer one popped first
        {
            const BVHNode left    = Nodes[node.First];
            const BVHNode right   = Nodes[node.First + 1];
            const float   toLeft  = HitBox(left.Min,  left.Max,  ray.Origin, invDirection, tmin, reach);
            const float   toRight = HitBox(right.Min, right.Max, ray.Origin, invDirection, tmin, reach);

            const bool  leftIsNearer = toLeft <= toRight;
            const float nearDist = leftIsNearer ? toLeft  : toRight;
            const float farDist  = leftIsNearer ? toRight : toLeft;
            const uint  nearNode = leftIsNearer ? node.First : node.First + 1;
            const uint  farNode  = leftIsNearer ? node.First + 1 : node.First;

            if (farDist  != g_Miss) stack[top++] = farNode;
            if (nearDist != g_Miss) stack[top++] = nearNode;
        }
    }

    if (hitAnything) hitRecord = TriangleHit(hitPrimitive, material, ray, hitClosest, hitUV, hitFront);
    return hitAnything;
}

// Every mesh: the TLAS walked in the world, from Params.TlasRoot; at each of its leaves, each instance's BLAS walked
// with the ray moved into the instance's object space (HitBlas), the hit brought back to the world. Always through
// the trees: the panel's Use BVH off only sends the spheres through the old loop over all of them.
bool HitInstances(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    hitRecord = (HitRecord)0;
    if (Params.TlasRoot == g_NoRoot) return false;   // no meshes (a separate if: see HitSpheres)

    const float3 invDirection = SafeInverse(ray.Direction);
    bool  hitAnything = false;
    float hitClosest  = tmax;

    uint top = 0;
    uint stack[g_StackSize];
    stack[top++] = Params.TlasRoot;
    while (top > 0)
    {
        const BVHNode node = Nodes[stack[--top]];

        const float reach = hitAnything ? hitClosest + g_TieDistance : hitClosest;   // as in HitBVH
        if (HitBox(node.Min, node.Max, ray.Origin, invDirection, tmin, reach) == g_Miss) continue;

        if (node.Count > 0)    // a leaf: its instances
        {
            for (uint index = node.First; index < node.First + node.Count; index++)
            {
                const InstanceData instance = Instances[index];
                const GeometryData geometry = Geometries[instance.Geometry];

                // Into object space. Not normalized: t along it is t along the world ray, so tmin, reach and the
                // hit's Distance need no conversion.
                Ray local;
                local.Origin    = mul(instance.WorldToObject, float4(ray.Origin,    1.0f)).xyz;
                local.Direction = mul(instance.WorldToObject, float4(ray.Direction, 0.0f)).xyz;

                HitRecord temp;
                if (HitBlas(geometry.Root, geometry.FirstPrimitive, instance.Material, local, tmin, reach, anyHit, temp))
                {
                    // Back to the world: the position along the world ray; the normal by the inverse's transpose (a
                    // row vector times WorldToObject). FrontFace and MaterialIndex stay as TriangleHit set them.
                    temp.Position = RayAt(ray, temp.Distance);
                    temp.Normal   = normalize(mul(temp.Normal, (float3x3)instance.WorldToObject));

                    if (!hitAnything || Replaces(temp, hitRecord))
                    {
                        hitAnything = true;
                        hitClosest  = temp.Distance;
                        hitRecord   = temp;
                        if (anyHit) return true;   // a shadow ray: anything in the way is enough
                    }
                }
            }
        }
        else if (top + 2 <= g_StackSize)   // an interior node: both children, the nearer one popped first
        {
            const BVHNode left    = Nodes[node.First];
            const BVHNode right   = Nodes[node.First + 1];
            const float   toLeft  = HitBox(left.Min,  left.Max,  ray.Origin, invDirection, tmin, reach);
            const float   toRight = HitBox(right.Min, right.Max, ray.Origin, invDirection, tmin, reach);

            const bool  leftIsNearer = toLeft <= toRight;
            const float nearDist = leftIsNearer ? toLeft  : toRight;
            const float farDist  = leftIsNearer ? toRight : toLeft;
            const uint  nearNode = leftIsNearer ? node.First : node.First + 1;
            const uint  farNode  = leftIsNearer ? node.First + 1 : node.First;

            if (farDist  != g_Miss) stack[top++] = farNode;
            if (nearDist != g_Miss) stack[top++] = nearNode;
        }
    }

    return hitAnything;
}

#ifdef GRAM_RAY_QUERY
bool HitInstancesInline(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    bool hitAnything = false;
    hitRecord = (HitRecord)0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;

    RayDesc rayDesc;
    rayDesc.Origin    = ray.Origin;
    rayDesc.Direction = ray.Direction;
    rayDesc.TMin      = tmin;
    rayDesc.TMax      = tmax;

    const uint flags = anyHit ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE;
    q.TraceRayInline(Scene, flags, 0xFF, rayDesc);
    while (q.Proceed()) { /* Nothing to decide; using Opaque Geometry */ };     // In Scene traversal

    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
    {
        const InstanceData instance = Instances [q.CommittedInstanceID()];
        const GeometryData geometry = Geometries[instance.Geometry];
        const uint   hitMaterial    = instance.Material;
        const uint   hitPrimitive   = geometry.FirstPrimitive + q.CommittedPrimitiveIndex();
        const float  hitDistance    = q.CommittedRayT();
        const bool   hitFront       = q.CommittedTriangleFrontFace();
        const float2 hitUV          = q.CommittedTriangleBarycentrics();

        hitRecord = TriangleHit(hitPrimitive, hitMaterial, ray, hitDistance, hitUV, hitFront);
        hitRecord.Normal = normalize(mul(hitRecord.Normal, (float3x3)instance.WorldToObject));
        hitAnything = true;
    }

    return hitAnything;
}
#endif

// Everything a ray can hit, closest first: the triangles, then the spheres only closer than the triangle found.
// anyHit (a shadow ray, which only asks whether anything is in the way): the first hit found, no closer one sought.
// RayColor's rays, its shadow rays and PrimaryHit's pinhole ray (the depth output, the heat map) go through it.
//
// On a GPU every call is inlined, each a copy of both trees' walks, and the registers the hungriest part of the
// kernel needs are reserved for every thread, whatever runs: fewer threads fit on a core, and a ray tracer, always
// waiting on memory, has fewer to switch to while it waits. The kernel had seven copies (two RayColor calls, each
// with two shadow rays) and ran at 120 ms at 1920x1080; with RayColor called once and one shadow ray per diffuse
// hit, 63 ms (3.4j). Measured, not guessed: a single-walk state machine and one walk for both trees were both
// slower (the compiler's choices aren't predictable from the source), and keeping the first hit alive through the
// path cost more than PrimaryHit's own ray.
bool HitScene(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
#ifdef GRAM_RAY_QUERY
    bool hit = HitInstancesInline(ray, tmin, tmax, anyHit, hitRecord);
#else
    bool hit = HitInstances(ray, tmin, tmax, anyHit, hitRecord);
#endif

    if (hit && anyHit) return true;   // a shadow ray: blocked already

    HitRecord sphereHit;
    if (HitSpheres(ray, tmin, hit ? hitRecord.Distance : tmax, anyHit, sphereHit))
    {
        hit       = true;
        hitRecord = sphereHit;
    }

    return hit;
}



[shader("compute")]
[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    Result.GetDimensions(width, height);

    if (id.x >= width || id.y >= height) return;

    g_Seed = InitRandom(id.xy, width, Params.FrameIndex);

    float  depth  = 1e6f;
    float3 color  = 0.0f;
    float3 albedo = 0.0f;
    float3 normal = 0.0f;
    bool   primaryHits = false;

    Ray       primary;
    HitRecord primaryHit;
    if (PrimaryHit(Params, id.xy, uint2(width, height), primary, primaryHit))
    {
        depth  = primaryHit.Distance * dot(primary.Direction, Params.Forward);   // along the camera's axis; 1e6 = sky
        primaryHits = true;
    }

    // The paths: for the image, or for the heat map's Whole path (the counts of every bounce of this frame's paths,
    // per sample: noisy frame to frame, the accumulation averages them). RayColor's one call: one copy of it.
    const bool heatMap   = Params.DebugView != 0;
    const bool wholePath = heatMap && Params.DebugWholePath != 0;
    if (wholePath)
    {
        g_BoxTests    = 0;
        g_SphereTests = 0;
    }
    const uint paths = (!heatMap || wholePath) ? Params.Samples : 0u;
    for (uint sampleCount = 0; sampleCount < paths; sampleCount++)
    {
        float3 firstAlbedo, firstNormal;
        color  += RayColor(CalculateRay(Params, id.xy, uint2(width, height)), firstAlbedo, firstNormal) * Params.SampleScale;
        albedo += firstAlbedo * Params.SampleScale;
        normal += firstNormal * Params.SampleScale;
    }

    if (heatMap)
    {
        if (wholePath)
        {
            g_BoxTests    /= max(Params.Samples, 1u);
            g_SphereTests /= max(Params.Samples, 1u);
        }

        // The cost against the thresholds: 1 = full color, past 1 = white. One measure (box or sphere tests) as a
        // ramp black → blue → red, or both at once, boxes in red and spheres in blue.
        const float boxes   = float(g_BoxTests)    / float(max(Params.BoxThreshold,    1u));
        const float spheres = float(g_SphereTests) / float(max(Params.SphereThreshold, 1u));

        float3 heat;
        if (Params.DebugView == 3) heat = (boxes > 1.0f || spheres > 1.0f) ? float3(1.0f, 1.0f, 1.0f) : float3(boxes, 0.0f, spheres);
        else                       heat = HeatRamp(Params.DebugView == 1 ? boxes : spheres);

        // The camera's ray only: shaded by the surface it hit (a light from above), so the shapes show even where
        // every pixel costs the same; the sky stays unshaded.
        const float shade = (primaryHits && !wholePath) ? 0.3f + 0.7f * saturate(dot(primaryHit.Normal, normalize(float3(0.4f, 1.0f, 0.3f)))) : 1.0f;
        Result[id.xy] = float4(heat * shade, 1.0f);
        return;
    }

    if (Params.AccumulatedFrames > 0)
    {
        const float weight = 1.0f / float(Params.AccumulatedFrames + 1);
        albedo = lerp(Albedo[id.xy].rgb, albedo, weight);
        normal = lerp(Normal[id.xy].rgb, normal, weight);
    }

    Depth[id.xy]  = depth;
    Albedo[id.xy] = float4(albedo, 1.0f);
    Normal[id.xy] = float4(normal, 1.0f);

    // The Ray Tracer panel's Mark non-finite samples (Task 5.1b): a NaN or infinite sample in magenta, kept until the
    // accumulation restarts. Alpha 0.5 marks it, for this shader next frame and for Accumulate, which takes it whole
    // instead of averaging it away (and otherwise drops a non-finite sample).
    if (Params.MarkNonFinite != 0)
    {
        const bool marked = Params.AccumulatedFrames > 0 && Result[id.xy].a == 0.5f;
        if (marked || !all(isfinite(color)))
        {
            Result[id.xy] = float4(1.0f, 0.0f, 1.0f, 0.5f);
            return;
        }
    }
    Result[id.xy] = float4(color,  1.0f);
}
