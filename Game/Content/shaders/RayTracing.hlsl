#include "RayTracing.generated.hlsli"
#include "PathTracing.hlsli"
#include "Spheres.hlsli"

// The ray tracing pipeline's shaders (Task 5.5 step 6): raygen with RayColor's loop, a miss for the sky,
// a closest hit filling the payload, HitScene through TraceRay.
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
    bool hitAnything = false;
    hitRecord = (HitRecord)0;

    RayDesc rayDesc;
    rayDesc.Origin    = ray.Origin;
    rayDesc.Direction = ray.Direction;
    rayDesc.TMin      = tmin;
    rayDesc.TMax      = tmax;

    Payload payload;
    const uint flags = anyHit ? RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH : RAY_FLAG_NONE;
    // A shadow ray leaves out the lamps' glowing parts (mask 0x02, RayTracingScene's g_LampMask): their PointLight sits inside.
    uint mask = 0xFF;
    if (anyHit) mask = 0x01;
    TraceRay(Scene, flags, mask, 0, 0, 0, rayDesc, payload);

    if (payload.Distance > 0)
    {
        const InstanceData instance  = Instances [payload .Instance];
        const GeometryData geometry  = Geometries[instance.Geometry];
        const uint   hitMaterial     = instance.Material;
        const uint   hitPrimitive    = geometry.FirstPrimitive + payload.Primitive;
        const float  hitDistance     = payload.Distance;
        const bool   hitFront        = payload.FrontFace;
        const float2 hitBarycentrics = payload.Barycentrics;

        hitRecord = TriangleHit(hitPrimitive, hitMaterial, ray, hitDistance, hitBarycentrics, hitFront);
        hitRecord.Normal = normalize(mul(hitRecord.Normal, (float3x3)instance.WorldToObject));
        hitRecord.Instance = payload.Instance;   // Task 5.6: which instance, for where its point was last frame
        hitAnything = true;
    }

    return hitAnything;
}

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

float2 PrevCameraProjection(float3 d, uint2 size, out bool valid)
{
    float2 ndc = 0.0f;
    float  z = dot(d, Params.PrevForward);
    ndc.x = dot(d, Params.PrevRight) / (z * Params.Aspect * Params.TanHalfFovY);
    ndc.y = dot(d, Params.PrevUp) / (z * Params.TanHalfFovY);
    ndc.y = -1.0f * ndc.y;
    valid = z > 0;
    return (ndc * 0.5f + 0.5f) * float2(size);
}

[shader("raygeneration")]
void RayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex);

    float  depth         = 1e6f;
    float  roughness     = 0.0f;
    float3 color         = 0.0f;
    float3 albedo        = 0.0f;
    float3 normal        = 0.0f;
    float3 specular      = 0.0f;
    float2 motion        = 0.0f;
    float  expectedDepth = 0.0f;
    float2 prevPixel     = float2(pixel);
    bool   valid         = false;
    bool   primaryHits   = false;

    Ray            primary    = (Ray)0;
    HitRecord      primaryHit = (HitRecord)0;
    LightReservoir reservoir  = (LightReservoir)0;
    LightReservoir history    = (LightReservoir)0;
    if (PrimaryHit(Params, pixel, size, primary, primaryHit))
    {
        float3 prevPos = 0.0f;
        if (primaryHit.Sphere != g_NoObject)
        {
            const SphereData sphere = Spheres[primaryHit.Sphere];
            prevPos = primaryHit.Position - sphere.Position + sphere.PrevPosition;
        }
        else
        {
            const InstanceData inst  = Instances[primaryHit.Instance];
            const float3       local = mul(inst.WorldToObject, float4(primaryHit.Position, 1.0f)).xyz;
            prevPos = mul(inst.PrevObjectToWorld, float4(local, 1.0f)).xyz;
        }

        float2 offset;
        if (Params.FixedJitter != 0) offset = Params.Jitter + 0.5f;
        else                         offset = 0.5f;

        motion        = float2(pixel + offset) - PrevCameraProjection(prevPos - Params.PrevPosition, size, valid);
        prevPixel     = float2(pixel + offset) - motion;      // where this point was, in last frame's pixels
        expectedDepth = dot(prevPos - Params.PrevPosition, Params.PrevForward);
        depth         = primaryHit.Distance * dot(primary.Direction, Params.Forward);   // along the camera's axis; 1e6 = sky
        primaryHits   = true;
    }
    else
    {
        float2 offset;
        if (Params.FixedJitter != 0) offset = Params.Jitter + 0.5f;
        else                         offset = 0.5f;

        motion = float2(pixel + offset) - PrevCameraProjection(primary.Direction, size, valid);
    }

    const bool prevPixelInImage  = all(prevPixel >= 0.0f) && all(prevPixel < float2(size));
    const bool useTemporalRestir = Params.LightSampling == 2 && Params.RestirReset == 0;
    if (valid && useTemporalRestir && prevPixelInImage)
    {
        const float prevDepth = PrevReservoirSurface[prevPixel].z;
        const bool  sameDepth = abs(prevDepth - expectedDepth) < 0.05 * expectedDepth;

        if (sameDepth)
        {
            history.Y.Light  = uint(PrevReservoir[prevPixel].x);
            history.Y.Point  = PrevReservoir[prevPixel].yzw;
            history.Y.InvPdf = 1.0f;
            history.W        = PrevReservoirSurface[prevPixel].x;
            history.M        = min(PrevReservoirSurface[prevPixel].y, Params.RestirMaxHistory * Params.RestirCandidates);
        }
    }

    // The paths: for the image. RayColor's one call: one copy of it.
    for (uint sampleCount = 0; sampleCount < Params.Samples; sampleCount++)
    {
        float3 firstAlbedo;
        float3 firstNormal;
        float3 firstSpecular;
        float  firstRoughness;

        Ray ray = CalculateRay(Params, pixel, size);
        LightReservoir firstReservoir = (LightReservoir)0;
        color     += RayColor(ray, history, firstAlbedo, firstNormal, firstSpecular, firstRoughness, firstReservoir) * Params.SampleScale;
        albedo    += firstAlbedo    * Params.SampleScale;
        normal    += firstNormal    * Params.SampleScale;
        specular  += firstSpecular  * Params.SampleScale;
        roughness += firstRoughness * Params.SampleScale;
        if (sampleCount == 0) reservoir = firstReservoir;
    }

    if (Params.AccumulatedFrames > 0 && Params.Guides == 0)
    {
        const float weight = 1.0f / float(Params.AccumulatedFrames + 1);
        albedo   = lerp(        Albedo[pixel].rgb, albedo,   weight);
        normal   = lerp(        Normal[pixel].rgb, normal,   weight);
        specular = lerp(SpecularAlbedo[pixel].rgb, specular, weight);
    }

    if (Params.Guides != 0 && dot(normal, normal) > 0.0f) normal = normalize(normal);

    Depth [pixel]         = depth;
    Albedo[pixel]         = float4(albedo,   1.0f);
    Normal[pixel]         = float4(normal,   Params.Guides != 0 ? roughness : 1.0f); // RR: roughness in alpha (ePacked)
    Motion[pixel]         = float4(motion,   0.0f, valid ? 1.0f : 0.0f);
    SpecularAlbedo[pixel] = float4(specular, 1.0f);

    if (Params.LightSampling >= 1)
    {
        Reservoir[pixel]        = float4(float(reservoir.Y.Light), reservoir.Y.Point);
        ReservoirSurface[pixel] = float4(reservoir.W, reservoir.M, depth, 0);
    }

    // The Ray Tracer panel's Mark non-finite samples (Task 5.1b): a NaN or infinite sample in magenta, kept until the
    // accumulation restarts. Alpha 0.5 marks it, for this shader next frame and for Accumulate, which takes it whole
    // instead of averaging it away (and otherwise drops a non-finite sample).
    if (Params.MarkNonFinite != 0)
    {
        const bool marked = Params.AccumulatedFrames > 0 && Result[pixel].a == 0.5f;
        if (marked || !all(isfinite(color)))
        {
            Result[pixel] = float4(1.0f, 0.0f, 1.0f, 0.5f);
            return;
        }
    }

         if (Params.ShowGuide == 1) { Result[pixel] = float4(albedo, 1.0f);               return; }
    else if (Params.ShowGuide == 2) { Result[pixel] = float4(specular, 1.0f);             return; }
    else if (Params.ShowGuide == 3) { Result[pixel] = float4(normal * 0.5f + 0.5f, 1.0f); return; }
    else if (Params.ShowGuide == 4) { Result[pixel] = float4(roughness.xxx, 1.0f);        return; }
    else if (Params.LightSampling >= 1) {
         if (Params.ShowGuide == 5) { Result[pixel] = reservoir.M > 0 ? float4(frac(float3(0.13, 0.57, 0.91) * float(reservoir.Y.Light + 1) + 0.1), 1.0f) : 0.0f; return; }
    else if (Params.ShowGuide == 6) { Result[pixel] = float4(HeatRamp(reservoir.M / float(Params.RestirCandidates * Params.RestirMaxHistory)), 1.0f);             return; } }
    Result[pixel] = float4(color, 1.0f);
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
