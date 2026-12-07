#include "RayTracer.generated.hlsli"

struct Ray
{
    float3 Origin;
    float3 Direction;
};

struct HitRecord
{
    float3 Position;
    float  Distance;
    float3 Normal;
    bool   FrontFace;
    uint   MaterialIndex;
};

static uint g_Seed        = 0;
static uint g_BoxTests    = 0;   // the heat map's two measures, per ray: box tests (the BVH's nodes)...
static uint g_SphereTests = 0;   // ...and sphere tests (its leaves, the ground, or every sphere without it)

static const float g_PI          = 3.14159265359;
static const float g_Miss        = 3.402823466e+38f;
static const uint  g_StackSize   = 32;
static const uint  g_NoRoot      = 0xFFFFFFFF;   // a root in Params for a tree that isn't there (BVHTree::NoRoot)
static const float g_TieDistance = 1e-4f;   // metres: two hits closer than this are a tie (coplanar faces, objects touching)
static const float g_Epsilon     = 1e-4f;   // a denominator's floor (products of cosines, densities): no unit, unlike g_TieDistance

float Reflectance(float cosine, float refractionIndex)
{
    float r0 = (1.0f - refractionIndex) / (1.0f + refractionIndex);
    return (r0 * r0) + (1.0f - (r0 * r0)) * pow(saturate(1.0f - cosine), 5);
}

// One number for a color's brightness: Rec.709's weights, as the tone mapping's.
float Luminance(float3 c)
{
    return dot(c, float3(0.2126f, 0.7152f, 0.0722f));
}

uint PcgHash(uint input)
{
    uint state = input * 747796405u + 2891336453u;
    uint word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

float RandomFloat(inout uint state)
{
    state = PcgHash(state);
    return float(state >> 8) * (1.0f / 16777216.0f);
}

float RandomFloat(inout uint state, float lo, float hi)
{
    return lo + (hi - lo) * RandomFloat(state);
}

float3 RandomUnitVector(inout uint state)
{
    const float z   = RandomFloat(state, -1.0f, 1.0f);
    const float phi = RandomFloat(state,  0.0f, 6.28318530718f);
    const float r   = sqrt(max(0.0f, 1.0f - z * z));
    return float3(r * cos(phi), r * sin(phi), z);
}

float2 RandomInUnitDisk(inout uint state)
{
    const float r   = sqrt(RandomFloat(state));
    const float phi = RandomFloat(state, 0.0f, 6.28318530718f);
    return r * float2(cos(phi), sin(phi));
}

float3 RandomCone(float3 axis, float cosMax, inout uint state)
{
    const float  cosTheta = 1.0f - RandomFloat(state) * (1.0f - cosMax);
    const float  sinTheta = sqrt(max(0.0f, 1.0f - cosTheta * cosTheta));
    const float  phi      = 2.0f * g_PI * RandomFloat(state);
    const float3 helper   = abs(axis.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);   // ?: on constants: fine
    const float3 t        = normalize(cross(helper, axis));
    const float3 b        = cross(axis, t);

    return normalize(t * (cos(phi) * sinTheta) + b * (sin(phi) * sinTheta) + axis * cosTheta);
}

// A microfacet normal around n, distributed as GGX's D(m) cos(m) for alpha (Blender's roughness squared): most
// facets nearly flat, a long tail of steep ones, so what's seen through or in the surface stays sharp with a halo
// around bright things, rather than evenly blurred. tan(theta) = alpha sqrt(u / (1 - u)).
float3 SampleGgxNormal(float3 n, float alpha, inout uint state)
{
    const float u        = RandomFloat(state);
    const float phi      = 2.0f * g_PI * RandomFloat(state);
    const float tanTheta = alpha * sqrt(u / max(1.0f - u, 1e-6f));
    const float cosTheta = 1.0f / sqrt(1.0f + tanTheta * tanTheta);
    const float sinTheta = tanTheta * cosTheta;

    const float3 helper = abs(n.y) < 0.999f ? float3(0.0f, 1.0f, 0.0f) : float3(1.0f, 0.0f, 0.0f);   // ?: on constants: fine
    const float3 t      = normalize(cross(helper, n));
    const float3 b      = cross(n, t);
    return normalize(t * (cos(phi) * sinTheta) + b * (sin(phi) * sinTheta) + n * cosTheta);
}

float GgxD(float NdotH, float alpha)
{
    float value = alpha * alpha;
    value = NdotH * (value - 1.0f);
    value = NdotH * value + 1.0f;
    value = g_PI  * (value * value);
    value = alpha / value;
    value = alpha * value;
    return value;
}

float SmithG1(float NdotX, float alpha)
{
    float value = NdotX * (1.0f + alpha);
    value = NdotX * (1.0f - alpha) * value;
    value = NdotX + sqrt(alpha * alpha + value);
    value = max(value, 1e-6f);
    value = 2.0f * NdotX / value;
    return value;
}

float3 SchlickF(float3 F0, float VdotH)
{
    float3 value = 1.0f - F0;
    value = value * pow(saturate(1.0f - VdotH), 5);
    value = value + F0;
    return value;
}

float3 EvalGgx(float3 N, float3 V, float3 L, float alpha, float3 F0)
{
    const float3 H = normalize(V + L);
    const float  NdotV = dot(N, V);
    const float  NdotL = dot(N, L);
    const float  NdotH = dot(N, H);
    const float  VdotH = dot(V, H);

    if (NdotV <= 0.0f || NdotL <= 0.0f) return 0.0f;

    const float  safeAlpha = max(alpha, 1e-3f);
    const float  DH        = GgxD(NdotH, safeAlpha);
    const float3 FVdotH    = SchlickF(F0, VdotH);
    const float  GVL       = SmithG1(NdotV, safeAlpha) * SmithG1(NdotL, safeAlpha);
    return DH * GVL * FVdotH / max(4 * NdotV * NdotL, g_Epsilon);
}

float GgxPdf(float3 N, float3 V, float3 L, float alpha)
{
    const float3 H = normalize(V + L);
    const float  NdotH = dot(N, H);
    const float  VdotH = dot(V, H);

    if (NdotH <= 0.0f || VdotH <= 0.0f) return 0.0f;

    const float safeAlpha = max(alpha, 1e-3f);
    const float DH        = GgxD(NdotH, safeAlpha);

    return DH * NdotH / max(4 * VdotH, g_Epsilon);
}

// includeGlossy false: the diffuse part only (Caustics off, after a diffuse hit: light off the metal is a caustic).
float3 MaterialEval(in MaterialData mat, float3 N, float3 V, float3 L, bool includeGlossy)
{
    float3 glossy      = 0.0f;
    float3 reflection  = 0.0f;
    const float opaque = (1.0f - mat.Transmission) * (1.0f - mat.Transparency);
    const float alpha  = mat.Roughness * mat.Roughness;

    if (dot(N, L) <= 0.0f) return 0.0f;
    
    if (includeGlossy)
    {
        float r0   = (1.0f - mat.Ior) / (1.0f + mat.Ior);
        reflection = (1.0f - mat.Transparency) * mat.Transmission * EvalGgx(N, V, L, alpha, r0 * r0);
        glossy     = mat.Metallic * EvalGgx(N, V, L, alpha, mat.Albedo);
    }

    return reflection + opaque * (glossy + (1.0f - mat.Metallic) * mat.Albedo / g_PI);
}

float MaterialPdf(in MaterialData mat, float3 N, float3 V, float3 L)
{
    const float  opaque = (1.0f - mat.Transmission) * (1.0f - mat.Transparency);
    const float  alpha  = mat.Roughness * mat.Roughness;
    const float3 H      = normalize(V + L);
    const float  F      = Reflectance(dot(V, H), mat.Ior);

    if (dot(N, L) <= 0.0f) return 0.0f;

    float  reflection = (1.0f - mat.Transparency) * mat.Transmission * F * GgxPdf(N, V, L, alpha);
    return reflection + opaque * (mat.Metallic * GgxPdf(N, V, L, alpha) + (1.0f - mat.Metallic) * dot(N, L) / g_PI);
}

float PowerHeuristic(float pA, float pB)
{
    if (pA == 0.0f && pB == 0.0f) return 0.0f;
    return (pA * pA) / (pA * pA + pB * pB);
}

float SunPdf(in LightData light)
{
    const uint groups = Params.AreaLightFirst + (Params.AreaLightCount > 0 ? 1 : 0);
    if (groups == 0.0f) return 0.0f;

    return 1.0f / (2.0f * g_PI * max(1.0f - light.CosAngle, 1e-7f)) / groups;
}

float AreaPdf(float3 Le, float d2, float cosLight)
{
    const uint groups = Params.AreaLightFirst + (Params.AreaLightCount > 0 ? 1 : 0);
    if (groups == 0.0f) return 0.0f;
    if (Params.AreaLightPower <= 0.0f) return 0.0f;

    return Luminance(Le) / Params.AreaLightPower * d2 / max(cosLight, 1e-6f) / groups;
}

uint InitRandom(uint2 pixel, uint width, uint frame)
{
    return PcgHash(pixel.y * width + pixel.x) ^ PcgHash(frame);
}


Ray CalculateRay(in RayTracerParams cam, uint2 pixel, uint2 size)
{
    const float2 jitter = float2(RandomFloat(g_Seed), RandomFloat(g_Seed));
    float2  pixelSample = (pixel + jitter) / float2(size) * 2.0f - 1.0f;
    pixelSample.y = -pixelSample.y;

    const float3 pinhole    = cam.Forward
                            + pixelSample.x * cam.Aspect * cam.TanHalfFovY * cam.Right
                            + pixelSample.y *              cam.TanHalfFovY * cam.Up
                            ;
    const float3 focusPoint = cam.Position + cam.FocusDistance * pinhole;
    const float2 lens       = cam.LensRadius * RandomInUnitDisk(g_Seed);

    Ray ray;
    ray.Origin    = cam.Position + lens.x * cam.Right + lens.y * cam.Up;
    ray.Direction = normalize(focusPoint - ray.Origin);
    return ray;
}

float3 RayAt(in Ray ray, float distance)
{
    return ray.Origin + distance * ray.Direction;
}

bool HitSurface(float3 center, float radius, float outwardSign, in Ray ray, float tmin, float tmax, out HitRecord rec)
{
    float3 oc     = center - ray.Origin;
    float  a      = dot(ray.Direction, ray.Direction);
    float  h      = dot(ray.Direction, oc);
    float  c      = dot(oc, oc) - radius * radius;
    float  delta  = h * h - a * c;

    if (delta < 0.0f) return false;

    float root = (h - sqrt(delta)) / a;
    if (root <= tmin || tmax <= root)
    {
        root = (h + sqrt(delta)) / a;
        if (root <= tmin || tmax <= root)
            return false;
    }

    rec.Distance  = root;
    rec.Position  = RayAt(ray, rec.Distance);

    const float3 normal = outwardSign * (rec.Position - center) / radius;   // already unit length: |P - C| = radius
    rec.FrontFace = dot(ray.Direction, normal) < 0.0f;
    rec.Normal    = rec.FrontFace ? normal : -normal;
    return true;
}

// Möller–Trumbore: where the ray crosses the triangle (p0, p1, p2), if it does between tmin and tmax: its distance,
// barycentrics (u along p1 - p0, v along p2 - p0) and side. Nothing else: a BLAS tests many triangles for the one
// it keeps, so the normals are read once, for that one (TriangleHit).
bool IntersectTriangle(float3 p0, float3 p1, float3 p2, in Ray ray, float tmin, float tmax, out float distance, out float2 uv, out bool frontFace)
{
    g_SphereTests++;
    distance  = 0.0f;
    uv        = 0.0f;
    frontFace = false;

    const float3 edge1 = p1 - p0;
    const float3 edge2 = p2 - p0;
    const float3 rayCrossEdge2 = cross(ray.Direction, edge2);
    const float  det = dot(edge1, rayCrossEdge2);

    if (abs(det) < 1e-8f) return false; // ray parallel to triangle

    const float invDet = 1.0f / det;

    const float3 s = ray.Origin - p0;
    const float  u = invDet * dot(s, rayCrossEdge2);

    if (u < 0.0f || u > 1.0f) return false; // u: how far along edge1; outside [0, 1], the ray passes beside the triangle

    const float3 sCrossEdge1 = cross(s, edge1);
    const float  v = invDet * dot(ray.Direction, sCrossEdge1);

    if (v < 0.0f || u + v > 1.0f) return false; // v: how far along edge2; u + v > 1 is past the third edge

    const float root = invDet * dot(edge2, sCrossEdge1); // the distance along the ray to the triangle's plane
    if (root <= tmin || root >= tmax) return false; // behind the ray (or too close), or farther than the closest hit so far

    distance  = root;
    uv        = float2(u, v);
    frontFace = det > 0.0f;   // dot(direction, cross(edge1, edge2)) < 0: det is the same product, the other sign
    return true;
}

// A ray's 1 / direction for HitBox, kept finite: a component near 0 gives a huge number instead of infinity.
// MoltenVK compiles shaders with Metal's fast math, which assumes no infinity or NaN ever appears; with one in
// the slab test (0 x inf when the ray starts on a box's plane, min/max of a NaN) a box could be reported missed.
// Written while hunting the dark spot of Task 3.3b, whose cause turned out to be elsewhere (HLSL 2018's ?:, see
// HitBVH's leaf); kept as a guard.
float3 SafeInverse(float3 direction)
{
    const float  tiny = 1e-20f;
    const float3 size = max(abs(direction), tiny);
    return float3(direction.x < 0.0f ? -1.0f : 1.0f,
                  direction.y < 0.0f ? -1.0f : 1.0f,
                  direction.z < 0.0f ? -1.0f : 1.0f) / size;
}

float HitBox(float3 boxMin, float3 boxMax, float3 origin, float3 invDirection, float tmin, float tmax)
{
    g_BoxTests++;

    const float3 t0 = (boxMin - origin) * invDirection;   // where the ray crosses each axis' min plane
    const float3 t1 = (boxMax - origin) * invDirection;   // ... and each axis' max plane

    const float3 enter = min(t0, t1);   // per axis: the earlier crossing is the entry
    const float3 exit  = max(t0, t1);   // ... the later one the exit

    const float near = max(max(enter.x, enter.y), max(enter.z, tmin));   // the last entry
    // The first exit, widened by a few float roundings (Ize, "Robust BVH Ray Traversal", 2013): rounded the
    // other way, a ray grazing the box would come out with exit just before entry.
    const float far  = min(min(exit.x, exit.y), min(exit.z, tmax)) * (1.0f + 2.0f * 3.0f * 1.19209290e-7f);
    return near <= far ? near : g_Miss;
}

bool HitSphere(in SphereData s, in Ray ray, float tmin, float tmax, out HitRecord rec)
{
    g_SphereTests++;
    bool hit = HitSurface(s.Position, s.Radius, 1.0f, ray, tmin, tmax, rec);

    if (s.InnerRadius > 0.0f)
    {
        HitRecord inner;
        if (HitSurface(s.Position, s.InnerRadius, -1.0f, ray, tmin, hit ? rec.Distance : tmax, inner))
        {
            rec = inner;
            hit = true;
        }
    }

    if (hit) rec.MaterialIndex = s.MaterialIndex;
    return hit;
}

// Whether `candidate` takes the place of `closest`. Clearly nearer wins; a tie (two surfaces at the same distance,
// facing opposite ways: an object resting on another, bottom and top face in one plane) goes to the front face, so
// the winner doesn't depend on which was tested first (the file's order without the tree, the tree's with it).
// Kept as a guard against such z-fighting; it wasn't the dark spot's cause (see HitBVH's leaf).
bool Replaces(in HitRecord candidate, in HitRecord closest)
{
    if (candidate.Distance < closest.Distance - g_TieDistance) return true;
    return candidate.Distance < closest.Distance + g_TieDistance && candidate.FrontFace && !closest.FrontFace;
}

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

// The record of a hit on primitive `primitive` (Primitives, Vertices; object space), once a BLAS walk has kept it:
// the file's normals blended with the barycentrics into the shading normal (a corner without one, (0, 0, 0), gets
// the face's flat one), turned to the side the ray came from.
HitRecord TriangleHit(uint primitive, uint material, in Ray ray, float distance, float2 uv, bool frontFace)
{
    const PrimitiveData p  = Primitives[primitive];
    const VertexData    v0 = Vertices[p.Vertex0];
    const VertexData    v1 = Vertices[p.Vertex1];
    const VertexData    v2 = Vertices[p.Vertex2];
    const float3 flat = normalize(cross(v1.Position - v0.Position, v2.Position - v0.Position));

    // all(), not ==: on a float3 == compares each component, and ?: would then pick x, y and z separately.
    float3 n0 = v0.Normal; if (all(n0 == 0.0f)) n0 = flat;
    float3 n1 = v1.Normal; if (all(n1 == 0.0f)) n1 = flat;
    float3 n2 = v2.Normal; if (all(n2 == 0.0f)) n2 = flat;
    const float3 smooth = normalize((1.0f - uv.x - uv.y) * n0 + uv.x * n1 + uv.y * n2);

    HitRecord rec;
    rec.Distance      = distance;
    rec.Position      = RayAt(ray, distance);
    rec.FrontFace     = frontFace;                         // the flat normal decides the side: inside or outside
    rec.Normal        = frontFace ? smooth : -smooth;      // the smooth one is what Scatter bends light around
    rec.MaterialIndex = material;
    return rec;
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

// What Scatter chose, for CSMain's bounce limits (Cycles': diffuse 4, glossy 4, transmission 12) and its lights.
static const uint g_LobeDiffuse      = 0;
static const uint g_LobeGlossy       = 1;   // a metal's reflection, or glass's
static const uint g_LobeTransmission = 2;   // through glass

// opaquePart: the direction came from the material's opaque part (diffuse, metal), the part MaterialEval and
// MaterialPdf describe; false for a pass through (transparency) and for glass, which shadow rays don't ask.
bool Scatter(in MaterialData mat, inout Ray ray, in HitRecord hit, out float3 attenuation, out uint lobe, out bool opaquePart)
{
    attenuation = mat.Albedo;
    ray.Origin  = hit.Position;
    opaquePart  = false;

    // Blender's Alpha: part of the surface isn't there, the ray goes on as it came, untouched (a transmission
    // bounce: through, not diffuse, so the lights weren't asked here).
    if (RandomFloat(g_Seed) < mat.Transparency)
    {
        attenuation = 1.0f;
        lobe        = g_LobeTransmission;
        return true;
    }

    if (RandomFloat(g_Seed) < mat.Transmission)
    {
        // Frosted glass tilts the surface, not the ray: a GGX microfacet normal m around the smooth one, then Fresnel,
        // reflection and refraction about m. A refraction bends by about (1 - 1/ior) of m's tilt, a third for glass,
        // so a pane of roughness 0.5 keeps what's behind it sharp with a glow, as in Blender; tilting the ray itself
        // by the roughness at each of its two surfaces had turned the Cornell box's pane into fog.
        float3 M = hit.Normal;
        if (mat.Roughness > 0.0f)
        {
            const float3 tilted = SampleGgxNormal(hit.Normal, mat.Roughness * mat.Roughness, g_Seed);
            if (dot(-ray.Direction, tilted) > 0.0f) M = tilted;   // a facet facing away from the ray can't be hit: keep the smooth one
        }

        float ri       = hit.FrontFace ? (1.0f / mat.Ior) : mat.Ior;
        float cosTheta = min(dot(-ray.Direction, M), 1.0f);
        float sinTheta = sqrt(max(0.0f, 1.0f - cosTheta * cosTheta));

        float3 direction;
        if (ri * sinTheta > 1.0f || Reflectance(cosTheta, ri) > RandomFloat(g_Seed))   // both sides run: harmless, they only compute
        {
            direction   = reflect(ray.Direction, M);
            attenuation = 1.0f;                                   // a reflection off glass has the colors around it, not the glass's
            lobe        = g_LobeGlossy;
        }
        else
        {
            direction = refract(ray.Direction, M, ri);            // attenuation stays the albedo: the light that went through
            lobe      = g_LobeTransmission;
        }

        // hit.Normal faces the ray, so a reflection must leave on its side (dot > 0) and a refraction go through
        // (dot < 0). At grazing angles a tilted facet can send it to the wrong one: then the smooth surface decides
        // (ending the path there drew a dark rim around the cone). Right at the critical angle, `ri * sinTheta > 1`
        // can say it refracts while refract() finds total internal reflection and returns (0, 0, 0): NVIDIA's
        // compiler rounds them apart, Apple's didn't. That direction is on neither side (dot = 0, so it passed as a
        // refraction), and normalize() made it NaN, a black pixel for the rest of the accumulation (Task 5.1b).
        bool usedSmooth   = false;
        const bool wanted = lobe == g_LobeGlossy;
        const bool degenerate = dot(direction, direction) < 1e-8f;
        if (degenerate || (dot(direction, hit.Normal) > 0.0f) != wanted)
        {
            usedSmooth = true;
            const float3 refracted = refract(ray.Direction, hit.Normal, ri);   // (0, 0, 0) past the critical angle
            if (lobe == g_LobeGlossy || dot(refracted, refracted) < 1e-8f)
            {
                direction   = reflect(ray.Direction, hit.Normal);
                attenuation = 1.0f;
                lobe        = g_LobeGlossy;
            }
            else
            {
                direction = refracted;
            }
        }

        opaquePart = lobe == g_LobeGlossy;
        
        const float  alpha = mat.Roughness * mat.Roughness;
        const float3 N     = hit.Normal;
        const float3 V     = -1.0f * ray.Direction;
        const float3 L     = normalize(direction);
        const float  NdotL = dot(N, L);
        const float  NdotV = dot(N, V);
        const float  NdotM = dot(N, M);
        const float  VdotM = dot(V, M);

        ray.Direction = L;
        if (!usedSmooth && NdotV > 0.0f) attenuation *= SmithG1(NdotV, alpha) * SmithG1(abs(NdotL), alpha) * abs(VdotM) / max(abs(NdotV) * abs(NdotM), g_Epsilon);
        return true;
    }

    if (RandomFloat(g_Seed) < mat.Metallic)
    {
        opaquePart = true;
        lobe       = g_LobeGlossy;
        const float  alpha = mat.Roughness * mat.Roughness;
        const float3 F0    = mat.Albedo;
        const float3 N     = hit.Normal;
        const float3 V     = -1.0f * ray.Direction;
        const float3 H     = SampleGgxNormal(hit.Normal, alpha, g_Seed);
        const float3 L     = reflect(ray.Direction, H);
        const float  NdotL = dot(N, L);
        const float  NdotV = dot(N, V);
        const float  NdotH = dot(N, H);
        const float  VdotH = dot(V, H);

        if (NdotL <= 0.0f || NdotV <= 0.0f || NdotH <= 0.0f || VdotH <= 0.0f) return false;

        attenuation   = SchlickF(F0, VdotH) * SmithG1(NdotV, alpha) * SmithG1(NdotL, alpha) * VdotH / max(NdotV * NdotH, g_Epsilon);
        ray.Direction = L;    // the reflection about the sampled microfacet
        return true;
    }

    float3 direction = hit.Normal + RandomUnitVector(g_Seed);
    if (dot(direction, direction) < 1e-8f) direction = hit.Normal;
    ray.Direction = normalize(direction);

    lobe       = g_LobeDiffuse;
    opaquePart = true;
    return true;
}

float2 DirToSphericalUV(float3 dir)
{
    float3 d = normalize(dir);
    // Azimuthal angle around Y: [-PI, PI] -> [0, 1]
    float u = atan2(d.z, d.x) / (2.0 * g_PI) + 0.5;
    // Polar angle from +Y pole: [0, PI] -> [0, 1]
    float v = acos(clamp(d.y, -1.0, 1.0)) / g_PI;
    return float2(u, v);
}

// What a sun sends along a ray that reaches its disc (straight from the camera, a reflection, a refraction): its
// irradiance spread over the disc's solid angle 2pi(1 - cos). The sky's own was painted over: it's a light now.
float3 SunsSeenAlong(float3 direction, float lastPdf)
{
    float3 seen = 0.0f;
    for (uint i = 0; i < Params.AreaLightFirst; i++)
    {
        const LightData light = Lights[i];
        if (light.Kind != 0) continue;
        if (dot(direction, -light.Direction) < light.CosAngle) continue;

        // MIS: the shadow rays could have found this direction too; lastPdf 0 (the camera's ray, glass) only this way.
        float weight = 1.0f;
        if (lastPdf > 0.0f) weight = PowerHeuristic(lastPdf, SunPdf(light));
        seen += weight * light.Radiance / (2.0f * g_PI * max(1.0f - light.CosAngle, 1e-7f));
    }
    return seen;
}

// Next event estimation at a diffuse hit, as a shadow ray to trace: one light picked among them all (each sun and
// point, and the emissive triangles as one group, by power within it), a direction to it, how far the shadow ray
// may look, and what the light brings if nothing is in the way, divided by the probability of picking it. One
// shadow ray per hit, whatever the number of lights, traced by CSMain's one traversal.
bool SampleLight(in HitRecord hit, out Ray shadowRay, out float shadowDistance, out float3 lightOverPdf, out float lightPdf)
{
    shadowRay.Origin = hit.Position;
    shadowRay.Direction = hit.Normal;
    shadowDistance = 0.0f;
    lightOverPdf   = 0.0f;
    lightPdf       = 0.0f;

    const uint groups = Params.AreaLightFirst + (Params.AreaLightCount > 0 ? 1 : 0);
    if (groups == 0) return false;
    const uint pick = min(uint(RandomFloat(g_Seed) * float(groups)), groups - 1);

    float3 L, E;
    if (pick < Params.AreaLightFirst)
    {
        const LightData light = Lights[pick];
        if (light.Kind == 0)                 // a sun: a direction in its cone, at infinity
        {
            L = RandomCone(-light.Direction, light.CosAngle, g_Seed);
            E = light.Radiance;
            lightPdf = SunPdf(light);
            shadowDistance = g_Miss;
        }
        else if (light.Kind == 1)            // a point: a point on its sphere, up to it, the inverse square
        {
            const float3 toLight = light.Position + light.Radius * RandomUnitVector(g_Seed) - hit.Position;
            const float  d2      = dot(toLight, toLight);
            if (d2 < g_TieDistance) return false;   // within a centimetre of the light: its inverse square would explode
            const float  d       = sqrt(d2);
            L = toLight / d;
            E = light.Radiance / d2;
            shadowDistance = d - 0.01f;      // up to the light, not past it: what's behind it casts no shadow
        }
        else return false;
    }
    else                                     // the emissive triangles: one by power, a uniform point on it
    {
        const float pickNumber = RandomFloat(g_Seed);
        uint chosen = Params.AreaLightFirst + Params.AreaLightCount - 1;
        for (uint i = Params.AreaLightFirst; i < Params.AreaLightFirst + Params.AreaLightCount; i++)
        {
            if (pickNumber <= Lights[i].Cdf) { chosen = i; break; }
        }
        const LightData light = Lights[chosen];

        float a = RandomFloat(g_Seed);
        float b = RandomFloat(g_Seed);
        if (a + b > 1.0f) { a = 1.0f - a; b = 1.0f - b; }   // the half of the square outside the triangle, folded back in
        const float3 toLight = light.Position + a * light.Edge1 + b * light.Edge2 - hit.Position;
        const float  d2      = dot(toLight, toLight);
        if (d2 < 1e-6f) return false;
        const float  d       = sqrt(d2);
        L = toLight / d;
        // Seen at the angle cosLight from the triangle (both sides glow, as a hit on either adds it), spread over
        // d2, times its area over the probability of picking it (Weight).
        const float cosLight = abs(dot(normalize(cross(light.Edge1, light.Edge2)), L));
        lightPdf = AreaPdf(light.Radiance, d2, cosLight);
        E = light.Radiance * (cosLight * light.Weight / d2);
        shadowDistance = d - 0.01f;
    }

    const float cosSurface = dot(hit.Normal, L);
    if (cosSurface <= 0.0f) return false;    // behind the surface: no light, no shadow ray

    shadowRay.Direction = L;
    lightOverPdf = E * float(groups);   // times the groups: one was picked of them
    return true;
}


// 0 → black, 0.5 → blue, 1 → red, past 1 → white: one measure of the heat map, read at a glance.
float3 HeatRamp(float t)
{
    if (t > 1.0f) return float3(1.0f, 1.0f, 1.0f);
    return t < 0.5f ? lerp(float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), t * 2.0f)
                    : lerp(float3(0.0f, 0.0f, 1.0f), float3(1.0f, 0.0f, 0.0f), t * 2.0f - 1.0f);
}

// One path's light: its rays (the HitScene at the top of the loop) and, at each diffuse hit, one shadow ray to one
// light (SampleLight). Called once in the kernel (see HitScene for why it matters).
float3 RayColor(in Ray ray, out float3 firstAlbedo, out float3 firstNormal)
{
    float3 radiance     = 0.0f;
    float3 attenuation  = 1.0f;
    float  lastPdf      = 0.0f;    // the density the ray was sampled with, for MIS; 0: nothing else could have found it (the camera, glass)
    bool   lastDiffuse  = false;   // the ray left a diffuse hit
    bool   anyDiffuse   = false;   // the path went through a diffuse hit: a light reached after glass or a reflection from here on is a caustic
    uint3  bounces      = 0;       // per lobe (diffuse, glossy, transmission), against Params' limits; MaxBounces caps them all
    bool   auxDone      = false;   // the denoiser's albedo and normal are set: the first surface past smooth glass

    firstAlbedo = 0.0f;            // `out`: never the caller's value; stays 0 when the camera's ray reaches the sky
    firstNormal = 0.0f;

    for (uint bounce = 0; bounce < Params.MaxBounces; bounce++)
    {
        // Caustics off: what reaches a light through glass or a reflection after a diffuse hit (the sun off the gold
        // onto the floor) is left out, found by BSDF rays or by shadow rays alike (Cycles has the same switch).
        const bool caustic = anyDiffuse && !lastDiffuse && Params.Caustics == 0;

        HitRecord hitRecord;
        const bool hits = HitScene(ray, 0.01f, g_Miss, false, hitRecord);
        if (!hits)
        {
            // The sky, and the suns this ray reaches, weighted against the shadow rays that could have found them (MIS).
            float3 sky = Params.SkyStrength * Skybox.SampleLevel(SkyboxSampler, DirToSphericalUV(ray.Direction), 0).rgb;
            if (!caustic) sky += SunsSeenAlong(ray.Direction, lastPdf);
            return radiance + attenuation * sky;
        }

        const MaterialData mat = Materials[hitRecord.MaterialIndex];
        const float3 N = hitRecord.Normal;
        const float3 V = -1.0f * ray.Direction;

        // The denoiser's guides (OIDN's advice): through smooth glass they're the surface behind it, tinted by the
        // glass (attenuation); rough glass blurs what's behind, so it's its own surface, white. Only glass seen
        // against the sky keeps bounce 0's values.
        if (!auxDone)
        {
            const bool smoothGlass = mat.Transmission > 0.0f && mat.Roughness < 0.1f;
            if (!smoothGlass)
            {
                firstAlbedo = saturate(attenuation * (mat.Transmission > 0.0f ? 1.0f : mat.Albedo));
                firstNormal = N;
                auxDone     = true;
            }
            else if (bounce == 0)
            {
                firstAlbedo = 1.0f;
                firstNormal = N;
            }
        }

        // Emission. An emissive mesh's triangles are area lights the shadow rays also find: weighted against them (MIS),
        // per solid angle from here, d² / cosLight. Anything else that glows (a sphere) is only ever found this way.
        if (mat.Sampled != 0)
        {
            if (!caustic)
            {
                float weight = 1.0f;
                if (lastPdf > 0.0f)
                {
                    const float cosLight = abs(dot(N, ray.Direction));
                    weight = PowerHeuristic(lastPdf, AreaPdf(mat.Emission, hitRecord.Distance * hitRecord.Distance, cosLight));
                }
                radiance += attenuation * mat.Emission * weight;
            }
        }
        else
        {
            radiance += attenuation * mat.Emission;
        }

        // Next event estimation, at every hit with something opaque: one light picked, a shadow ray to it, what the
        // whole material (MaterialEval: every reflecting lobe in its share) sends back from it, weighted against the
        // material's own rays (MIS). A point light can't be hit by those: weight 1. Clear glass has nothing to ask.
        const float opaque = 1.0f - mat.Transparency;
        if (opaque > 0.0f)
        {
            Ray    shadowRay;
            float  shadowDistance;
            float3 lightOverPdf;
            float  lightPdf;
            if (SampleLight(hitRecord, shadowRay, shadowDistance, lightOverPdf, lightPdf))
            {
                const float3 L          = shadowRay.Direction;
                const float  cosSurface = dot(N, L);
                float wL = 1.0f;
                if (lightPdf > 0.0f) wL = PowerHeuristic(lightPdf, MaterialPdf(mat, N, V, L));
                const bool   includeGlossy = !(anyDiffuse && Params.Caustics == 0);   // light off the metal, after a diffuse hit: a caustic
                const float3 contribution  = MaterialEval(mat, N, V, L, includeGlossy) * cosSurface * lightOverPdf * wL;

                HitRecord blocker;
                if (!HitScene(shadowRay, 0.01f, shadowDistance, true, blocker)) radiance += attenuation * contribution;
            }
        }

        uint   lobe;
        bool   opaquePart;
        float3 materialAttenuation;
        if (!Scatter(mat, ray, hitRecord, materialAttenuation, lobe, opaquePart)) return radiance;
        const bool diffuse = lobe == g_LobeDiffuse;

        // The density of the direction Scatter chose, as the shadow rays see the material (MaterialPdf), for the light
        // this ray may find next; 0 when it came from glass or a pass through, which the shadow rays don't cover.
        lastPdf = 0.0f;
        if (opaquePart) lastPdf = MaterialPdf(mat, N, V, ray.Direction);

        // The lights were asked at this hit whatever happens next; what's limited is the ray going on from it.
        // Glass needs many (in and out of each surface, more inside a thick cone), a diffuse path few (each one darker).
        bounces[lobe]++;
        if (lobe == g_LobeDiffuse      && bounces.x > Params.DiffuseBounces)      return radiance;
        if (lobe == g_LobeGlossy       && bounces.y > Params.GlossyBounces)       return radiance;
        if (lobe == g_LobeTransmission && bounces.z > Params.TransmissionBounces) return radiance;

        attenuation *= materialAttenuation;
        lastDiffuse  = diffuse;
        if (diffuse) anyDiffuse = true;
    }

    return radiance;
}

bool PrimaryHit(in RayTracerParams cam, uint2 pixel, uint2 size, out Ray ray, out HitRecord hit)
{
    float2 ndc = (pixel + 0.5f) / float2(size) * 2.0f - 1.0f;
    ndc.y = -ndc.y;

    ray.Origin    = cam.Position;
    ray.Direction = normalize(cam.Forward + ndc.x * cam.Aspect * cam.TanHalfFovY * cam.Right
                                          + ndc.y *              cam.TanHalfFovY * cam.Up);
    return HitScene(ray, 0.01f, 3.402823466e+38f, false, hit);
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
