// What every part of the path tracer shares: the ray and hit types, the constants, the random numbers, a colour's
// luminance, and HitScene's declaration (the one function each shader defines itself: TraceRay in the pipeline's,
// the BVH walks or RayQuery in the compute kernel's). Included through PathTracing.hlsli, after the pass's generated
// header (Params and the buffers).
#pragma once

struct Ray
{
    float3 Origin;
    float3 Direction;
};

struct HitRecord
{
    float3 Position;
    float3 Normal;
    float2 TexCoord;        // the texture coordinate at the hit (Task 5.12); (0, 0) on a sphere
    float  Distance;
    bool   FrontFace;
    uint   MaterialIndex;
    uint   Instance;        // what was hit (Task 5.6, where it was last frame): Instances[Instance], or g_NoObject
    uint   Sphere;          // ... or Spheres[Sphere], or g_NoObject; at most one of the two is set
    uint   Primitive;       // a triangle: which one in its geometry (the visibility buffer keeps it, Task 5.11); 0 on a sphere
    float2 Barycentrics;    // ... and where on it
};

static uint g_Seed        = 0;
static uint g_BoxTests    = 0;   // the heat map's two measures, per ray: box tests (the BVH's nodes)...
static uint g_SphereTests = 0;   // ...and sphere tests (its leaves, the ground, or every sphere without it)

static const float g_PI          = 3.14159265359;
static const float g_Miss        = 3.402823466e+38f;
static const uint  g_StackSize   = 32;
static const uint  g_NoRoot      = 0xFFFFFFFF;   // a root in Params for a tree that isn't there (BVHTree::NoRoot)
static const uint  g_NoObject    = 0xFFFFFFFF;   // HitRecord's Instance or Sphere when it isn't that kind of hit
static const float g_TieDistance = 1e-4f;   // metres: two hits closer than this are a tie (coplanar faces, objects touching)
static const float g_Epsilon     = 1e-4f;   // a denominator's floor (products of cosines, densities): no unit, unlike g_TieDistance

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

uint InitRandom(uint2 pixel, uint width, uint frame, uint pass)
{
    uint seed = PcgHash(pixel.y * width + pixel.x);
    seed = PcgHash(seed ^ frame);
    return PcgHash(seed ^ pass);
}


float3 RayAt(in Ray ray, float distance)
{
    return ray.Origin + distance * ray.Direction;
}

// Everything a ray can hit, closest first; anyHit (a shadow ray): the first hit found, no closer one sought. Defined
// by the includer (RayTracer.hlsl: the software walks or RayQuery), after this file.
bool HitScene(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord);

// 0 → black, 0.5 → blue, 1 → red, past 1 → white: one measure of the heat map, read at a glance.
float3 HeatRamp(float t)
{
    if (t > 1.0f) return float3(1.0f, 1.0f, 1.0f);
    return t < 0.5f ? lerp(float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), t * 2.0f)
                    : lerp(float3(0.0f, 0.0f, 1.0f), float3(1.0f, 0.0f, 0.0f), t * 2.0f - 1.0f);
}

