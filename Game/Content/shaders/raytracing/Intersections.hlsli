// What a ray can hit, tested in software: a sphere (and a hollow one), a triangle (Möller–Trumbore), a box (the BVH's
// nodes), which of two hits wins, and a triangle's hit record once the closest one is known (TriangleHit: the
// shading normal, the UV, the bump and normal maps). The walks themselves are the shaders' (Spheres.hlsli, RayTracer.hlsl).
#pragma once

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
    rec.TexCoord  = 0.0f;
    return true;
}

// Möller–Trumbore: where the ray crosses the triangle (p0, p1, p2), if it does between tmin and tmax: its distance,
// barycentrics (u along p1 - p0, v along p2 - p0) and side. Nothing else: a BLAS tests many triangles for the one
// it keeps, so the normals are read once, for that one (TriangleHit).
bool IntersectTriangle(float3 p0, float3 p1, float3 p2, in Ray ray, float tmin, float tmax, out float distance, out float2 barycentrics, out bool frontFace)
{
    g_SphereTests++;
    distance     = 0.0f;
    barycentrics = 0.0f;
    frontFace    = false;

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

    distance     = root;
    barycentrics = float2(u, v);
    frontFace    = det > 0.0f;   // dot(direction, cross(edge1, edge2)) < 0: det is the same product, the other sign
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
    rec.Instance = g_NoObject;
    rec.Sphere   = g_NoObject;   // its index is the caller's: HitSpheres and HitBVH set it
    rec.Primitive    = 0;
    rec.Barycentrics = 0.0f;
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

// The record of a hit on primitive `primitive` (Primitives, Vertices; object space), once a BLAS walk has kept it:
// the file's normals blended with the barycentrics into the shading normal (a corner without one, (0, 0, 0), gets
// the face's flat one), turned to the side the ray came from.
HitRecord TriangleHit(uint primitive, uint material, in Ray ray, float distance, float2 barycentrics, bool frontFace)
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
    float3 shading = normalize((1.0f - barycentrics.x - barycentrics.y) * n0 + barycentrics.x * n1 + barycentrics.y * n2);
    if (Materials[material].NormalTexture != 0)    shading = NormalMap(v0, v1, v2, shading, barycentrics, Materials[material]);
    else if (Materials[material].BumpTexture != 0) shading = BumpNormal(v0, v1, v2, shading, barycentrics, Materials[material]);

    HitRecord rec;
    rec.Distance      = distance;
    rec.Position      = RayAt(ray, distance);
    rec.TexCoord      = TexCoordAt(v0, v1, v2, barycentrics);
    rec.FrontFace     = frontFace;                         // the flat normal decides the side: inside or outside
    rec.Normal        = frontFace ? shading : -shading;    // the shading normal is what Scatter bends light around
    rec.MaterialIndex = material;
    rec.Instance      = g_NoObject;   // the instance is the caller's: each walk sets it
    rec.Sphere        = g_NoObject;
    rec.Primitive     = 0;            // InstanceHit sets both: the primitive here is absolute, the visibility buffer keeps its geometry's
    rec.Barycentrics  = barycentrics;
    return rec;
}


// A hit on an instance's triangle, in the world: TriangleHit on its geometry's primitive (`primitive`, within the
// geometry), the normal brought out of object space, the instance noted. What TraceRay's payload gives (RayTracing.hlsl)
// and what the visibility buffer keeps (VisibilityBuffer.hlsli): both rebuild a hit through here, so they agree.
HitRecord InstanceHit(uint instanceIndex, uint primitive, in Ray ray, float distance, float2 barycentrics, bool frontFace)
{
    const InstanceData instance = Instances [instanceIndex];
    const GeometryData geometry = Geometries[instance.Geometry];

    HitRecord hit    = TriangleHit(geometry.FirstPrimitive + primitive, instance.Material, ray, distance, barycentrics, frontFace);
    hit.Normal       = normalize(mul(hit.Normal, (float3x3)instance.WorldToObject));
    hit.Instance     = instanceIndex;   // Task 5.6: which instance, for where its point was last frame
    hit.Primitive    = primitive;
    return hit;
}
