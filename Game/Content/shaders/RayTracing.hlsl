#include "RayTracing.generated.hlsli"
#include "PathTracing.hlsli"
#include "Spheres.hlsli"

// The ray tracing pipeline's shaders (Task 5.5 step 6, the user's): raygen with RayColor's loop, a miss for the sky,
// a closest hit filling the payload, HitScene through TraceRay. Until then, placeholders the build compiles: raygen
// paints the output magenta, the others do nothing.

struct Payload
{
    float Distance;
};

[shader("raygeneration")]
void RayGen()
{
    Result[DispatchRaysIndex().xy] = float4(1.0f, 0.0f, 1.0f, 1.0f);
}

[shader("miss")]
void Miss(inout Payload payload)
{
    payload.Distance = -1.0f;
}

[shader("closesthit")]
void ClosestHit(inout Payload payload, in BuiltInTriangleIntersectionAttributes attributes)
{
    payload.Distance = RayTCurrent();
}
