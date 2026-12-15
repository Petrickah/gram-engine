// Stage 1 of the frame (Task 5.11): the camera's rays. Two per pixel:
// - the pinhole ray through the pixel's centre (PrimaryHit, past see-through surfaces): the depth output, the motion
//   vectors (Task 5.6) and the depth last frame's camera saw the point at, for ReSTIR's history;
// - the camera ray the paths start from (CalculateRay: jittered, through the lens), into the visibility buffer.
// Nothing is shaded here.

[shader("raygeneration")]
void PrimaryRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);

    float  depth         = 1e6f;   // along the camera's axis; 1e6 = sky
    float2 motion        = 0.0f;
    float  expectedDepth = 0.0f;
    bool   valid         = false;

    float2 offset;
    if (Params.FixedJitter != 0) offset = Params.Jitter + 0.5f;
    else                         offset = 0.5f;

    Ray       primary;
    HitRecord primaryHit;
    if (PrimaryHit(Params, pixel, size, primary, primaryHit))
    {
        // Where the point was last frame: an instance's by its previous matrix, a sphere's by its previous centre.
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

        motion        = float2(pixel + offset) - PrevCameraProjection(prevPos - Params.PrevPosition, size, valid);
        expectedDepth = dot(prevPos - Params.PrevPosition, Params.PrevForward);
        depth         = primaryHit.Distance * dot(primary.Direction, Params.Forward);
    }
    else
    {
        motion = float2(pixel + offset) - PrevCameraProjection(primary.Direction, size, valid);
    }

    // The camera ray the paths start from: the pixel's first random numbers, as every later stage makes it again.
    const Ray ray = CalculateRay(Params, pixel, size);
    HitRecord hit;
    const bool hits = HitScene(ray, 0.01f, g_Miss, false, hit);
    StorePrimaryHit(pixel, hits, hit, expectedDepth);

    Depth [pixel] = depth;
    Motion[pixel] = float4(motion, 0.0f, valid ? 1.0f : 0.0f);
}
