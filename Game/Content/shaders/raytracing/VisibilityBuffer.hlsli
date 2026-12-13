// The visibility buffer (Task 5.11): what the camera's ray of this frame hit, in two images (HitObject, HitInfo), so
// every stage after PrimaryRays rebuilds the same HitRecord from the same ray without tracing it again. It keeps what
// was hit, not what it looks like: an instance's triangle (index, primitive, barycentrics, side) or a sphere, and how
// far along the ray. Everything else (the position, the shading normal, the UV, the material) is rebuilt by the same
// functions the ray's own hit went through (InstanceHit, HitSphere), so the two agree bit for bit.
//
// The ray itself isn't kept: a stage makes it again with CalculateRay from the pixel's first random numbers
// (InitRandom), the same ones PrimaryRays used.
#pragma once

// Indices are kept as float values, exact up to 2^24 (16.7 million instances, spheres or primitives in a geometry);
// never as their bits through asfloat, which an image write may flush to 0 (a denormal).
void StorePrimaryHit(uint2 pixel, bool hits, in HitRecord hit, float expectedDepth)
{
    float4 object = 0.0f;   // the sky
    if (hits)
    {
        const float side = hit.FrontFace ? 1.0f : -1.0f;
        if (hit.Sphere != g_NoObject) object = float4(side * float(hit.Sphere + 1),   -1.0f,                 0.0f, 0.0f);
        else                          object = float4(side * float(hit.Instance + 1), float(hit.Primitive), hit.Barycentrics);
    }

    HitObject[pixel] = object;
    HitInfo  [pixel] = float4(hits ? hit.Distance : -1.0f, expectedDepth, 0.0f, 0.0f);
}

// The hit PrimaryRays found for this pixel's camera ray `ray` (made again by the caller); false: the sky.
bool LoadPrimaryHit(uint2 pixel, in Ray ray, out HitRecord hit)
{
    hit = (HitRecord)0;

    const float4 object   = HitObject[pixel];
    const float  distance = HitInfo  [pixel].x;
    if (object.x == 0.0f) return false;

    const uint index = uint(abs(object.x)) - 1;
    if (object.y < 0.0f)
    {
        // A sphere: its test again, in a narrow window around the distance found, so it lands on the same root
        // (a hollow sphere's other surface is further than that).
        if (!HitSphere(Spheres[index], ray, distance * 0.999f, distance * 1.001f + 1e-4f, hit)) return false;
        hit.Sphere = index;
        return true;
    }

    hit = InstanceHit(index, uint(object.y), ray, distance, object.zw, object.x > 0.0f);
    return true;
}

// The depth last frame's camera saw this pixel's point at (PrimaryRays' PrimaryHit): what the history's check compares.
float ExpectedDepth(uint2 pixel)
{
    return HitInfo[pixel].y;
}
