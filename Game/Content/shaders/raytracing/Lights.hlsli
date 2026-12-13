// The lights: the sky and its suns seen along a ray, the densities MIS weighs (PowerHeuristic, SunPdf, AreaPdf), and
// next event estimation split in three: PickLight (a light and a point on it, with its inverse density),
// LightIntensity (what it sends to a hit, unshadowed) and SampleLight (both, as one shadow ray to trace).
#pragma once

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

