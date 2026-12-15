#include "RayTracing.generated.hlsli"
#include "PathTracing.hlsli"
#include "Spheres.hlsli"

// The ray tracing pipeline's library (Task 5.5 step 6; split in stages in Task 5.11). This file holds what is the
// pipeline's own: the payload, HitScene through TraceRay, and the miss, closest hit and any hit shaders every ray
// uses. The frame's four stages, each a raygen shader, are in the files included at the end, in the order
// RayTracingPass traces them (RayTracing.pass.ron).
struct Payload
{
    float  Distance;
    uint   Instance;
    uint   Primitive;
    float2 Barycentrics;
    uint   FrontFace;
};

bool HitInstancesPipeline(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    hitRecord = (HitRecord)0;

    // An empty interval (a shadow ray to a light nearer than tmin) is no ray: TraceRay with TMax < TMin is undefined,
    // neither miss nor hit may run, and the payload kept whatever its registers held. That made shadow rays blocked
    // at random, varying with how dxc laid the code out (Task 5.11, when RayColor was split into functions).
    if (tmax <= tmin) return false;

    RayDesc rayDesc;
    rayDesc.Origin    = ray.Origin;
    rayDesc.Direction = ray.Direction;
    rayDesc.TMin      = tmin;
    rayDesc.TMax      = tmax;

    Payload payload  = (Payload)0;
    payload.Distance = -1.0f;   // a miss unless a shader says otherwise
    const uint flags = anyHit ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE;
    // A shadow ray leaves out the lamps' glowing parts (mask 0x02, RayTracingScene's g_LampMask): their PointLight sits inside.
    uint mask = 0xFF;
    if (anyHit) mask = 0x01;
    TraceRay(Scene, flags, mask, 0, 0, 0, rayDesc, payload);

    if (payload.Distance <= 0) return false;

    hitRecord = InstanceHit(payload.Instance, payload.Primitive, ray, payload.Distance, payload.Barycentrics, payload.FrontFace != 0);
    return true;
}

// Everything a ray can hit, closest first: the triangles, then the spheres only closer than the triangle found.
// anyHit (a shadow ray, which only asks whether anything is in the way): the first hit found, no closer one sought.
//
// On a GPU every call is inlined, each a copy of both walks, and the registers the hungriest part of a shader needs
// are reserved for every thread, whatever runs: fewer threads fit on a core, and a ray tracer, always waiting on
// memory, has fewer to switch to while it waits. So each stage calls it from as few places as it can: RayColor's one
// loop (its rays and its shadow rays), PrimaryRays' camera rays (docs/wave-3-kernel-performance.md).
bool HitScene(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord)
{
    hitRecord = (HitRecord)0;
    bool hit = HitInstancesPipeline(ray, tmin, tmax, anyHit, hitRecord);

    if (hit && anyHit) return true;   // a shadow ray: blocked already

    HitRecord sphereHit;
    if (HitSpheres(ray, tmin, hit ? hitRecord.Distance : tmax, anyHit, sphereHit))
    {
        hit       = true;
        hitRecord = sphereHit;
    }

    return hit;
}

[shader("miss")]
void Miss(inout Payload payload)
{
    payload.Distance = -1.0f;
}

[shader("closesthit")]
void ClosestHit(inout Payload payload, in BuiltInTriangleIntersectionAttributes attributes)
{
    payload.Distance     = RayTCurrent();
    payload.Instance     = InstanceID();
    payload.Primitive    = PrimitiveIndex();
    payload.Barycentrics = attributes.barycentrics;
    payload.FrontFace    = HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE ? 1 : 0;
}

[shader("anyhit")]
void AnyHit(inout Payload payload, in BuiltInTriangleIntersectionAttributes attributes)
{
    // AnyHit: Looks for the instance a ray hit and reads its material, geometry and primitive associated with the object;
    // It uses them to find if the ray hit something using the alpha texture, if the sampled point is less than 0.5f then it ignores the hit.
    const InstanceData  instance  = Instances [InstanceID()];
    const MaterialData  material  = Materials [instance.Material];
    const GeometryData  geometry  = Geometries[instance.Geometry];
    const PrimitiveData primitive = Primitives[geometry.FirstPrimitive + PrimitiveIndex()];
    const VertexData    v0        = Vertices[primitive.Vertex0];
    const VertexData    v1        = Vertices[primitive.Vertex1];
    const VertexData    v2        = Vertices[primitive.Vertex2];
    const float2        texCoord  = TexCoordAt(v0, v1, v2, attributes.barycentrics);
    if (material.AlphaTexture != 0)
    {
        const float mask = Textures[NonUniformResourceIndex(material.AlphaTexture - 1)].SampleLevel(TexturesSampler, float2(texCoord.x, 1.0f - texCoord.y), 0).r;
        if (mask < 0.5f) IgnoreHit();
    }
}

// The frame's stages (Task 5.11), after HitScene: each file one raygen shader.
#include "VisibilityBuffer.hlsli"
#include "PrimaryRays.hlsli"
#include "RestirInitial.hlsli"
#include "RestirSpatial.hlsli"
#include "Shade.hlsli"
#include "GiTemporal.hlsli"
#include "GiSpatial.hlsli"
