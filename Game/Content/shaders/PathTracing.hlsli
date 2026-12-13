// The path tracer itself, shared by every way of finding what a ray hits: the compute kernel's (RayTracer.hlsl: the
// software BVH walks, or RayQuery in its GRAM_RAY_QUERY variant) and, later, the ray tracing pipeline's shaders
// (Task 5.5, steps 4-6). Here: the ray and hit types, sampling, the materials (GGX, MIS), the primitives' own tests
// (a sphere, a triangle, a box), a triangle's hit record, Scatter, the lights, RayColor's path and PrimaryHit.
//
// What the includer provides: first its generated header (the Params uniform, the Spheres, Materials, Lights, Nodes,
// Vertices, Primitives, Geometries and Instances buffers, the Skybox), then, after this file, HitScene's definition:
// the one function that differs between them, declared below and called by RayColor and PrimaryHit. On a GPU every
// call is inlined, so where HitScene is defined changes nothing in the compiled kernel.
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

// Nvidia DLSS Ray Reconstruction BRDF
float3 EnvBRDFApprox2(float3 SpecularColor, float alpha, float NoV) 
{ 
    NoV = abs(NoV); 
    // [Ray Tracing Gems, Chapter 32]
    float4 X; 
    X.x = 1.f; 
    X.y = NoV; 
    X.z = NoV * NoV; 
    X.w = NoV * X.z; 
    float4 Y; 
    Y.x = 1.f; 
    Y.y = alpha; 
    Y.z = alpha * alpha; 
    Y.w = alpha * Y.z; 
    float2x2 M1 = float2x2(0.99044f, -1.28514f, 1.29678f, -0.755907f); 
    float3x3 M2 = float3x3(1.f, 2.92338f, 59.4188f, 20.3225f, -27.0302f, 222.592f, 121.563f, 626.13f, 316.627f); 
    float2x2 M3 = float2x2(0.0365463f, 3.32707, 9.0632f, -9.04756); 
    float3x3 M4 = float3x3(1.f, 3.59685f, -1.36772f, 9.04401f, -16.3174f, 9.22949f, 5.56589f, 19.7886f, -20.2123f); 
    float bias = dot(mul(M1, X.xy), Y.xy) * rcp(dot(mul(M2, X.xyw), Y.xyw)); 
    float scale = dot(mul(M3, X.xy), Y.xy) * rcp(dot(mul(M4, X.xzw), Y.xyw)); 
    // This is a hack for specular reflectance of 0
    bias *= saturate(SpecularColor.g * 50); 
    return mad(SpecularColor, max(0, scale), max(0, bias));
}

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

float2 TexCoordAt(in VertexData v0, in VertexData v1, in VertexData v2, float2 barycentrics)
{
    return (1.0f - barycentrics.x - barycentrics.y) * v0.Uv + barycentrics.x * v1.Uv + barycentrics.y * v2.Uv;
}

float4 SampleTexture(uint texture, float2 texCoord)     // texture: TextureIndex - 1
{
    return Textures[NonUniformResourceIndex(texture)].SampleLevel(TexturesSampler, float2(texCoord.x, 1.0f - texCoord.y), 0);
}

float3 BumpNormal(in VertexData v0, in VertexData v1, in VertexData v2, in float3 N, in float2 barycentrics, in MaterialData material)
{
    const float3 e1   = v1.Position - v0.Position, e2 = v2.Position - v0.Position;
    const float2 d1   = v1.Uv - v0.Uv,             d2 = v2.Uv - v0.Uv;
    const float  r    = 1.0f / (d1.x * d2.y - d2.x * d1.y);   // degenerated UVs: when r is infinity, use the smooth normal
    if (material.BumpTexture == 0 || !isfinite(r)) return N;  // if no texture or UVs are degenerated, use the smooth normal

    float2 texSize  = 0.0f;
    float2 texCoord = TexCoordAt(v0, v1, v2, barycentrics);
    Textures[NonUniformResourceIndex(material.BumpTexture - 1)].GetDimensions(texSize.x, texSize.y);

    const float3 dPdu = (e1 * d2.y - e2 * d1.y) * r;
    const float3 dPdv = (e2 * d1.x - e1 * d2.x) * r;
    const float  h0   =  SampleTexture(material.BumpTexture - 1, texCoord).r;
    const float  dhdu = (SampleTexture(material.BumpTexture - 1, texCoord + float2(1.0f / texSize.x, 0)).r - h0) * texSize.x;   // height per unit of u
    const float  dhdv = (SampleTexture(material.BumpTexture - 1, texCoord + float2(0, 1.0f / texSize.y)).r - h0) * texSize.y;   // height per unit of v

    const float  s      = material.BumpStrength;
    const float  A      = length(cross(dPdu, dPdv));
    const float  sgn    = dot(cross(dPdu, dPdv), N) < 0.0f ? -1.0f : 1.0f;   // mirroring UVs: the base is flipped against the normal
    const float3 bumped = normalize(N * A + sgn * s * (dhdu * cross(N, dPdv) + dhdv * cross(dPdu, N)));

    if (dot(bumped, N) <= 0) return N; // if bumped normal points under the surface, use the smooth normal
    else return bumped;
}

float3 NormalMap(in VertexData v0, in VertexData v1, in VertexData v2, in float3 N, in float2 barycentrics, in MaterialData material)
{
    const float3 e1   = v1.Position - v0.Position, e2 = v2.Position - v0.Position;
    const float2 d1   = v1.Uv - v0.Uv,             d2 = v2.Uv - v0.Uv;
    const float  r    = 1.0f / (d1.x * d2.y - d2.x * d1.y);     // degenerated UVs: when r is infinity, use the smooth normal
    if (material.NormalTexture == 0 || !isfinite(r)) return N;  // if no texture or UVs are degenerated, use the smooth normal
    
    const float3 dPdu = (e1 * d2.y - e2 * d1.y) * r;
    const float3 dPdv = (e2 * d1.x - e1 * d2.x) * r;
    const float  sgn  = dot(cross(dPdu, dPdv), N) < 0.0f ? -1.0f : 1.0f;   // mirroring UVs: the base is flipped against the normal

    const float2 texCoord  = TexCoordAt(v0, v1, v2, barycentrics);
    const float3 texSample = 2.0f * SampleTexture(material.NormalTexture - 1, texCoord).rgb - 1.0f;

    const float3 T = normalize(dPdu - N * dot(N, dPdu));
    const float3 B = sgn * cross(N, T);
    const float3 n = normalize(texSample.x * T + texSample.y * B + texSample.z * N);
    if (dot(n, N) <= 0) return N;
    else return n;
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
    return rec;
}

// The hit's material with its textures at the hit's UV (Task 5.12): the albedo times map_Kd; a spec/gloss map
// (map_Ks: rgb the specular colour F0, alpha a glossiness) sets the roughness and, where F0 is a metal's (over
// 0.04, fully metal from 0.5), the metallic share and the metal's colour.
MaterialData MaterialAt(in HitRecord hit)
{
    MaterialData mat = Materials[hit.MaterialIndex];
    if (mat.AlbedoTexture   != 0) mat.Albedo   *= SampleTexture(mat.AlbedoTexture   - 1, hit.TexCoord).rgb;
    if (mat.EmissionTexture != 0) mat.Emission += SampleTexture(mat.EmissionTexture - 1, hit.TexCoord).rgb * mat.EmissionStrength;
    if (mat.SpecularTexture != 0) {
        const float4 spec = SampleTexture(mat.SpecularTexture - 1, hit.TexCoord);
        const float  f0   = max(spec.r, max(spec.g, spec.b));           // 1. f0 is the maximum channel value of the specular value
        if (mat.SpecularGloss == 1)                                     // 2. Roughness; using specular gloss
            mat.Roughness = 1.0f - spec.a;                              // the roughness is the complement of the gloss (specular alpha channel)
        if (f0 > 0.04f) {                                               // 3. Metallic; f0 is the maximum specular channel over 0.04f
            mat.Metallic = saturate((f0 - 0.04f) / (0.5f - 0.04f));     // the metallic value is linearly saturated by f0
            mat.Albedo   = lerp(mat.Albedo, spec.rgb, mat.Metallic);    // the albedo color is linearly interpolated between
                                                                        // the original and specular color by the metallic value
        }
    }
    return mat;
}

// Everything a ray can hit, closest first; anyHit (a shadow ray): the first hit found, no closer one sought. Defined
// by the includer (RayTracer.hlsl: the software walks or RayQuery), after this file.
bool HitScene(in Ray ray, float tmin, float tmax, bool anyHit, out HitRecord hitRecord);

// What Scatter chose, for CSMain's bounce limits (Cycles': diffuse 4, glossy 4, transmission 12) and its lights.
static const uint g_LobeDiffuse      = 0;
static const uint g_LobeGlossy       = 1;   // a metal's reflection, or glass's
static const uint g_LobeTransmission = 2;   // through glass

// opaquePart: the direction came from the material's opaque part (diffuse, metal), the part MaterialEval and
// MaterialPdf describe; false for a pass through (transparency) and for glass, which shadow rays don't ask.
bool Scatter(in MaterialData mat, inout Ray ray, in HitRecord hit, out float3 attenuation, out uint lobe, out bool opaquePart, out bool passThrough)
{
    attenuation = mat.Albedo;
    ray.Origin  = hit.Position;
    opaquePart  = false;
    passThrough = false;

    // Blender's Alpha: part of the surface isn't there, the ray goes on as it came, untouched (a transmission
    // bounce: through, not diffuse, so the lights weren't asked here).
    if (RandomFloat(g_Seed) < mat.Transparency)
    {
        attenuation = 1.0f;
        lobe        = g_LobeTransmission;
        passThrough = true;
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

// Where to look in the sky image: the direction turned back by the sky's rotation (Params.SkyRotation, its sun
// entity's azimuth moved from the HDR's), around +Y, in DirToSphericalUV's atan2(z, x).
float3 SkyDirection(float3 d)
{
    const float c = cos(-Params.SkyRotation), s = sin(-Params.SkyRotation);
    return float3(d.x * c - d.z * s, d.y, d.x * s + d.z * c);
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

struct LightSample
{
    uint   Light;   // index in Lights array; for area lights group it represents the triangle chosen via binary search
    float3 Point;   // a point on the light sphere or triangle; the sun is the cone direction
    float  InvPdf;  // the inverse of the PDF of the source (1/p)
};

LightSample PickLight(inout uint seed)
{
    const uint groups = Params.AreaLightFirst + (Params.AreaLightCount > 0 ? 1 : 0);

    LightSample lightSample = (LightSample)0;
    if (groups == 0) return lightSample;

    lightSample.Light = min(uint(RandomFloat(seed) * float(groups)), groups - 1);
    if (lightSample.Light < Params.AreaLightFirst)
    {
        const LightData light = Lights[lightSample.Light];
        if (light.Kind == 0)                 // a sun: a direction in its cone, at infinity
        {
            lightSample.Point  = RandomCone(-light.Direction, light.CosAngle, seed);
            lightSample.InvPdf = float(groups) * (2 * g_PI * max(1.0f - light.CosAngle, 1e-7f));
        }
        else if (light.Kind == 1)            // a point: a point on its sphere, up to it, the inverse square
        {
            lightSample.Point  = light.Position + light.Radius * RandomUnitVector(seed);
            lightSample.InvPdf = float(groups);
        }
        else if (light.Kind == 3)           // a spot: a point light (a point on its sphere, the inverse square) masked by its cone, softened at the edge
        {
            lightSample.Point  = light.Position + light.Radius * RandomUnitVector(seed);
            lightSample.InvPdf = float(groups);
        }
    }
    else                                   // the emissive triangles: one by power, a uniform point on it
    {
        const float pickNumber = RandomFloat(seed);

        uint lo = Params.AreaLightFirst;
        uint hi = Params.AreaLightFirst + Params.AreaLightCount - 1;
        while (lo < hi)
        {
            const uint mid = (lo + hi) / 2;
            if (pickNumber <= Lights[mid].Cdf) hi = mid;
            else                               lo = mid + 1;
        }

        const LightData light = Lights[lo];

        float a = RandomFloat(seed);
        float b = RandomFloat(seed);
        if (a + b > 1.0f) { a = 1.0f - a; b = 1.0f - b; }   // the half of the square outside the triangle, folded back in
        
        lightSample.Light  = lo;
        lightSample.Point  = light.Position + a * light.Edge1 + b * light.Edge2;
        lightSample.InvPdf = float(groups) * light.Weight;
    }

    return lightSample;
}

float3 LightIntensity(in HitRecord hit, in LightSample lightSample, out float3 L, out float D)
{
    D = 0.0f;
    L = hit.Normal;

    const LightData light   = Lights[lightSample.Light];
    const float3    toLight = lightSample.Point - hit.Position;

    if (light.Kind == 0)                         // a sun: a direction in its cone, at infinity
    {
        L = lightSample.Point;
        D = g_Miss;
        const float cosSurface = dot(hit.Normal, L);
        if (cosSurface <= 0.0f) return 0.0f;    // behind the surface: no light, no shadow ray
        else                    return light.Radiance / (2 * g_PI * max(1.0f - light.CosAngle, 1e-7f));
    }
    else if (light.Kind == 1)                   // a point: a point on its sphere, up to it, the inverse square
    {
        const float d2 = dot(toLight, toLight);
        if (d2 < g_TieDistance) return 0.0f;    // within a centimetre of the light: its inverse square would explode
        L = toLight / sqrt(d2);
        D = sqrt(d2) - 0.01f;                   // up to the light, not past it: what's behind it casts no shadow
        
        const float cosSurface = dot(hit.Normal, L);
        if (cosSurface <= 0.0f) return 0.0f;    // behind the surface: no light, no shadow ray
        else                    return light.Radiance / d2;
    }
    else if (light.Kind == 2)                   // the emissive triangles: one by power, a uniform point on it
    {
        const float d2 = dot(toLight, toLight);
        if (d2 < g_TieDistance) return 0.0f;    // within a centimetre of the light: its inverse square would explode
        L = toLight / sqrt(d2);
        D = sqrt(d2) - 0.01f;
        // Seen at the angle cosLight from the triangle (both sides glow, as a hit on either adds it), spread over d2.
        const float cosLight = abs(dot(normalize(cross(light.Edge1, light.Edge2)), L));
        const float cosSurface = dot(hit.Normal, L);
        if (cosSurface <= 0.0f) return 0.0f;    // behind the surface: no light, no shadow ray
        else                    return light.Radiance * cosLight / d2;
    }
    else if (light.Kind == 3)                   // a spot: a point light (a point on its sphere, the inverse square) masked by its cone, softened at the edge
    {
        const float d2 = dot(toLight, toLight);
        if (d2 < g_TieDistance) return 0.0f;    // within a centimetre of the light: its inverse square would explode
        L = toLight / sqrt(d2);
        D = sqrt(d2) - 0.01f;                   // up to the light, not past it: what's behind it casts no shadow
        const float cosTheta = dot(-L, light.Direction);
        const float cosSurface = dot(hit.Normal, L);
        if (cosSurface <= 0.0f)             return 0.0f;        // behind the surface: no light, no shadow ray
        else if (cosTheta < light.CosAngle) return 0.0f;
        else if (light.SpotSmooth > 0)      return (light.Radiance / d2) * smoothstep(0.0f, light.SpotSmooth, cosTheta - light.CosAngle);
        else                                return (light.Radiance / d2);
    }

    return 0.0f;
}

// Next event estimation at a diffuse hit, as a shadow ray to trace: one light picked among them all (each sun and
// point, and the emissive triangles as one group, by power within it), a direction to it, how far the shadow ray
// may look, and what the light brings if nothing is in the way, divided by the probability of picking it. One
// shadow ray per hit, whatever the number of lights, traced by CSMain's one traversal.
bool SampleLight(in HitRecord hit, out Ray shadowRay, out float shadowDistance, out float3 lightOverPdf, out float lightPdf)
{
    shadowRay.Origin    = hit.Position;
    shadowRay.Direction = 0.0f;
    shadowDistance      = 0.0f;
    lightOverPdf        = 0.0f;
    lightPdf            = 0.0f;

    const LightSample lightSample = PickLight(g_Seed);
    if (lightSample.InvPdf == 0.0f) return false;
    
    const LightData   light       = Lights[lightSample.Light];
    const float3      toLight     = lightSample.Point - hit.Position;
    const float       d2          = dot(toLight, toLight);

    lightOverPdf = LightIntensity(hit, lightSample, shadowRay.Direction, shadowDistance) * lightSample.InvPdf;
    if (all(lightOverPdf == 0.0f)) return false;

    // Seen at the angle cosLight from the triangle (both sides glow, as a hit on either adds it), spread over d2.
    const float cosLight = abs(dot(normalize(cross(light.Edge1, light.Edge2)), shadowRay.Direction));

    // light.Kind == 0; a sun: its lightPdf is the Sun PDF
    // light.Kind == 2; the emissive triangles: its lightPdf the Area PDF
    // light.Kind == 1 && light.Kind == 3; a point and a spot: their lightPdf is 0
    if (light.Kind == 0) lightPdf = SunPdf(light);
    if (light.Kind == 2) lightPdf = AreaPdf(light.Radiance, d2, cosLight);

    return true;
}

struct LightReservoir
{
    LightSample Y;     // the kept candidate
    float       PHat;  // p̂(Y): kept along with it, so it isn't computed twice
    float       WSum;  // the candidates' weights summed
    float       M;     // how many candidates were seen (a float: step 4 adds histories)
    float       W;     // the contribution weight, wSum / (M p̂(Y))
};

float TargetPdf(in HitRecord hit, in MaterialData mat, in float3 V, in LightSample lightSample, out float3 L, out float D)
{
    if (lightSample.InvPdf == 0.0f)
    {
        L = hit.Normal;
        D = 0.0f;
        return 0.0f;
    }
    
    const float3 N = hit.Normal;
    const float3 intensity = LightIntensity(hit, lightSample, L, D);
    return Luminance(MaterialEval(mat, N, V, L, true) * dot(N, L) * intensity);
}

void UpdateReservoir(inout LightReservoir r, in LightSample x, float pHat, inout uint seed)
{
    float w = pHat * x.InvPdf;
    r.WSum += w;
    r.M    += 1;

    if (RandomFloat(seed) * r.WSum < w)
    {
        r.Y    = x;
        r.PHat = pHat;
    }
}

bool SampleLightRis(in HitRecord hit, in MaterialData mat, in LightReservoir history, in float3 V, out Ray shadowRay, out float shadowDistance, out float3 lightOverPdf, out LightReservoir r)
{
    shadowRay.Origin = hit.Position;
    lightOverPdf     = 0.0f;
    r = (LightReservoir)0;
    for (uint i = 0; i < Params.RestirCandidates; i++)
    {
        const LightSample x    = PickLight(g_Seed);
        const float       pHat = TargetPdf(hit, mat, V, x, shadowRay.Direction, shadowDistance);
        UpdateReservoir(r, x, pHat, g_Seed);
    }

    // r: this frame's 32 candidates. Into s, two contestants, each standing for all it saw.
    LightReservoir s = (LightReservoir)0;

    s.WSum = r.WSum;                         // r's winner: weight p̂ W M = wSum
    s.Y    = r.Y;
    s.PHat = r.PHat;

    if (history.M > 0.0f)
    {
        float3 Lh; float Dh;
        const float pHatHere = TargetPdf(hit, mat, V, history.Y, Lh, Dh);   // the old sample, judged from HERE
        const float w        = pHatHere * history.W * history.M;
        s.WSum += w;
        if (RandomFloat(g_Seed) * s.WSum < w) { s.Y = history.Y; s.PHat = pHatHere; }
    }

    s.M = r.M + history.M;
    s.W = s.PHat > 0.0f ? s.WSum / (s.M * s.PHat) : 0.0f;
    r   = s;
    if (r.W == 0) return false;
    lightOverPdf = LightIntensity(hit, r.Y, shadowRay.Direction, shadowDistance) * r.W;
    return true;
}

// 0 → black, 0.5 → blue, 1 → red, past 1 → white: one measure of the heat map, read at a glance.
float3 HeatRamp(float t)
{
    if (t > 1.0f) return float3(1.0f, 1.0f, 1.0f);
    return t < 0.5f ? lerp(float3(0.0f, 0.0f, 0.0f), float3(0.0f, 0.0f, 1.0f), t * 2.0f)
                    : lerp(float3(0.0f, 0.0f, 1.0f), float3(1.0f, 0.0f, 0.0f), t * 2.0f - 1.0f);
}

// The denoiser's guides through see-through surfaces (Transparency): every layer in its share, the same values
// the color's samples average to, but in one frame, without noise (Task 5.13).
void TransparentGuides(in Ray ray, in HitRecord hit, out float3 albedo, out float3 normal, out float3 specular, out float roughness)
{
    albedo       = 0.0f;
    normal       = 0.0f;
    specular     = 0.0f;
    roughness    = 0.0f;
    float weight = 1.0f;                       // how much of the ray still goes on

    for (uint layer = 0; layer < 4; layer++)
    {
        const MaterialData mat = MaterialAt(hit);
        const float3 V         = -1.0f * ray.Direction;
        const float3 N         = hit.Normal;
        const float3 F0        = lerp(0.04f, mat.Albedo, mat.Metallic);
        const float  share     = weight * (1.0f - mat.Transparency);
        if (Params.Guides == 1)
        {
            albedo    += share * mat.Albedo * (1.0f - mat.Metallic) * (1.0f - mat.Transmission);
            specular  += share * lerp(EnvBRDFApprox2(F0, mat.Roughness * mat.Roughness, dot(N, V)), 1.0f, mat.Transmission);
            roughness += share * mat.Roughness;
        }
        else albedo += share * (mat.Transmission > 0.0f ? 1.0f : mat.Albedo);   // OIDN's: rough glass white
        normal += share * hit.Normal;
        weight *= mat.Transparency;

        if (weight < 0.01f) return;

        const float tmin = hit.Distance + 1e-3f;                     // the same ray, past this surface (PrimaryHit's way)
        if (!HitScene(ray, tmin, g_Miss, false, hit)) return;        // the sky behind: 0, as RayColor's
    }
}

// Clamps indirect illumination via the luminance degree of the light over a threshold after the first bounce.
float3 ClampIndirect(float3 total, float3 direct, bool pastFirst)
{
    if (!pastFirst || Params.IndirectClamp <= 0) return total;
    else
    {
        float3 indirect = total - direct;
        if (Luminance(indirect) > Params.IndirectClamp)
            indirect *= Params.IndirectClamp / Luminance(indirect);
        return direct + indirect;
    }
}

// One path's light: its rays (the HitScene at the top of the loop) and, at each diffuse hit, one shadow ray to one
// light (SampleLight). Called once in the kernel (see HitScene for why it matters).
float3 RayColor(in Ray ray, in LightReservoir history, out float3 firstAlbedo, out float3 firstNormal, out float3 firstSpecular, out float firstRoughness, out LightReservoir firstReservoir)
{
    float3 radiance     = 0.0f;
    float3 direct       = 0.0f;
    float3 attenuation  = 1.0f;
    bool   pastFirst    = false;
    float  lastPdf      = 0.0f;    // the density the ray was sampled with, for MIS; 0: nothing else could have found it (the camera, glass)
    bool   lastDiffuse  = false;   // the ray left a diffuse hit
    bool   anyDiffuse   = false;   // the path went through a diffuse hit: a light reached after glass or a reflection from here on is a caustic
    uint3  bounces      = 0;       // per lobe (diffuse, glossy, transmission), against Params' limits; MaxBounces caps them all
    bool   auxDone      = false;   // the denoiser's albedo and normal are set: the first surface past smooth glass
    bool   skipLights   = false;
    bool   usedRis      = false;

    firstAlbedo    = 0.0f;         // `out`: never the caller's value; stays 0 when the camera's ray reaches the sky
    firstNormal    = 0.0f;
    firstSpecular  = 0.0f;
    firstRoughness = 0.0f;
    firstReservoir = (LightReservoir)0;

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
            float3 sky = Params.SkyStrength * Skybox.SampleLevel(SkyboxSampler, DirToSphericalUV(SkyDirection(ray.Direction)), 0).rgb;
            if (!caustic && !skipLights) sky += SunsSeenAlong(ray.Direction, lastPdf);
            return ClampIndirect(radiance + attenuation * sky, direct, pastFirst);
        }

        const MaterialData mat = MaterialAt(hitRecord);
        const float3 N         = hitRecord.Normal;
        const float3 V         = -1.0f * ray.Direction;
        const bool smoothGlass = mat.Transmission > 0.0f && mat.Roughness < 0.1f;

        // The denoiser's guides (OIDN's advice): through smooth glass they're the surface behind it, tinted by the
        // glass (attenuation); rough glass blurs what's behind, so it's its own surface, white. Only glass seen
        // against the sky keeps bounce 0's values.
        if (!auxDone)
        {
            if (bounce == 0 && mat.Transparency > 0.0f)
            {
                TransparentGuides(ray, hitRecord, firstAlbedo, firstNormal, firstSpecular, firstRoughness);
                auxDone = true;
            }
            else if (!smoothGlass)
            {
                firstNormal = N;
                if (Params.Guides == 1)
                {
                    const float3 F0 = lerp(0.04f, mat.Albedo, mat.Metallic);
                    firstAlbedo     = attenuation * mat.Albedo * (1.0f - mat.Metallic) * (1.0f - mat.Transmission);
                    firstSpecular   = attenuation * lerp(EnvBRDFApprox2(F0, mat.Roughness * mat.Roughness, dot(N, V)), 1.0f, mat.Transmission);
                    firstRoughness  = mat.Roughness;
                }
                else firstAlbedo = saturate(attenuation * (mat.Transmission > 0.0f ? 1.0f : mat.Albedo));   // OIDN's, as before
            }
            else if (bounce == 0)
            {
                firstNormal = N;
                firstAlbedo = 1.0f;
                if (Params.Guides == 1)
                {
                    firstAlbedo    = 0.0f;
                    firstSpecular  = 1.0f;
                    firstRoughness = mat.Roughness;
                }
            }
        }

        // Emission. An emissive mesh's triangles are area lights the shadow rays also find: weighted against them (MIS),
        // per solid angle from here, d² / cosLight. Anything else that glows (a sphere) is only ever found this way.
        if (mat.Sampled != 0)
        {
            if (!caustic && !skipLights)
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
        else if (!anyDiffuse || mat.Lamp == 0)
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
            bool   found;

            if (bounce == 0 && Params.LightSampling >= 1)
            {
                found    = SampleLightRis(hitRecord, mat, history, V, shadowRay, shadowDistance, lightOverPdf, firstReservoir);   // wL = 1
                lightPdf = 0;
                usedRis  = true;
            }
            else
            {
                found = SampleLight(hitRecord, shadowRay, shadowDistance, lightOverPdf, lightPdf);
            }

            if (found)
            {
                const float3 L          = shadowRay.Direction;
                const float  cosSurface = dot(N, L);
                float wL = 1.0f;
                if (lightPdf > 0.0f) wL = PowerHeuristic(lightPdf, MaterialPdf(mat, N, V, L));
                const bool   includeGlossy = !(anyDiffuse && Params.Caustics == 0);   // light off the metal, after a diffuse hit: a caustic
                const float3 contribution  = MaterialEval(mat, N, V, L, includeGlossy) * cosSurface * lightOverPdf * wL;

                HitRecord blocker;
                const bool blocked = HitScene(shadowRay, 0.01f, shadowDistance, true, blocker);
                if (!blocked)     radiance += attenuation * contribution;
                else if (usedRis) firstReservoir.W = 0.0f;   // an occluded sample isn't worth reusing
            }
        }

        uint   lobe;
        bool   opaquePart;
        bool   passThrough;
        float3 materialAttenuation;
        if (!Scatter(mat, ray, hitRecord, materialAttenuation, lobe, opaquePart, passThrough))
        {
            return ClampIndirect(radiance, direct, pastFirst);
        }

        if (!auxDone   && !smoothGlass && !passThrough) auxDone = true;
        if (!pastFirst && !passThrough) { direct = radiance; pastFirst = true; }

        const bool diffuse = lobe == g_LobeDiffuse;

        // The density of the direction Scatter chose, as the shadow rays see the material (MaterialPdf), for the light
        // this ray may find next; 0 when it came from glass or a pass through, which the shadow rays don't cover.
        lastPdf = 0.0f;
        if (opaquePart) lastPdf = MaterialPdf(mat, N, V, ray.Direction);

        // The lights were asked at this hit whatever happens next; what's limited is the ray going on from it.
        // Glass needs many (in and out of each surface, more inside a thick cone), a diffuse path few (each one darker).
        bounces[lobe]++;
        if (lobe == g_LobeDiffuse && bounces.x > Params.DiffuseBounces)
            return ClampIndirect(radiance, direct, pastFirst);
        if (lobe == g_LobeGlossy && bounces.y > Params.GlossyBounces)
            return ClampIndirect(radiance, direct, pastFirst);
        if (lobe == g_LobeTransmission && bounces.z > Params.TransmissionBounces)
            return ClampIndirect(radiance, direct, pastFirst);

        attenuation *= materialAttenuation;

        if (Params.Roulette == 1)
        {
            if (bounce >= Params.RouletteStart)
            {
                // Base survival probability on the brightest channel or luminance
                // Clamping at 0.95 prevents near-infinite loops on pure white surfaces
                const float survivalProb = clamp(max(attenuation.r, max(attenuation.g, attenuation.b)), 0.05f, 0.95f);

                // Generate random float in [0, 1)
                if (RandomFloat(g_Seed) >= survivalProb)
                {
                    return ClampIndirect(radiance, direct, pastFirst); // Terminate path
                }

                // Boost energy of surviving path to remain unbiased
                attenuation /= survivalProb;
            }
        }

        lastDiffuse = diffuse;
        if (diffuse) anyDiffuse = true;

        skipLights = usedRis && opaquePart;
        usedRis    = false;
    }

    return ClampIndirect(radiance, direct, pastFirst);
}

bool PrimaryHit(in PassParams cam, uint2 pixel, uint2 size, out Ray ray, out HitRecord hit)
{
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