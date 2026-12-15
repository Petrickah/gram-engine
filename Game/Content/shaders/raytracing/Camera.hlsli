// The camera: a camera ray through a pixel (CalculateRay: jittered, through the thin lens), the pinhole ray through
// its centre (PrimaryHit: the depth output, the motion vectors, past see-through surfaces) and where last frame's
// camera saw a point (PrevCameraProjection).
#pragma once

Ray CalculateRay(in PassParams cam, uint2 pixel, uint2 size)
{
    float2 jitter;
    if (cam.FixedJitter != 0) jitter = cam.Jitter + 0.5f;
    else                      jitter = float2(RandomFloat(g_Seed), RandomFloat(g_Seed));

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

bool PrimaryHit(in PassParams cam, uint2 pixel, uint2 size, out Ray ray, out HitRecord hit)
{
    hit = (HitRecord)0;

    float2 offset;
    if (cam.FixedJitter != 0) offset = cam.Jitter + 0.5f;
    else                      offset = 0.5f;

    float2 ndc = (pixel + offset) / float2(size) * 2.0f - 1.0f;
    ndc.y = -ndc.y;

    ray.Origin    = cam.Position;
    ray.Direction = normalize(cam.Forward + ndc.x * cam.Aspect * cam.TanHalfFovY * cam.Right
                                          + ndc.y *              cam.TanHalfFovY * cam.Up);
    
    float tmin = 0.01f;
    for (uint layer = 0; layer < 4; layer++)   // a pane has two faces; 4 is plenty
    {
        if (!HitScene(ray, tmin, 3.402823466e+38f, false, hit)) return false;   // the sky behind it

        const MaterialData mat = Materials[hit.MaterialIndex];
        const bool seeThrough = (mat.Transmission > 0.0f && mat.Roughness < 0.1f) || mat.Transparency > 0.5f;
        if (!seeThrough) return true;

        tmin = hit.Distance + 1e-3f;   // the same ray, past this surface
    }
    
    return true;
}

// Where last frame's camera saw direction `d` (from its own position, Params.Prev*), in pixels of an image of `size`:
// the motion vectors' other end (Task 5.6). valid: the point was in front of it.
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
