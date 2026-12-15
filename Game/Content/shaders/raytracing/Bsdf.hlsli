// How a surface scatters light (the BSDF): GGX's microfacets (D, G, F, sampling a normal), what the whole material
// sends from a light towards the eye and with which density its own rays leave (MaterialEval, MaterialPdf: next event
// estimation and MIS), and Scatter, which picks the next ray of a path (glass, metal or diffuse) and its lobe.
#pragma once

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

// What Scatter chose, for CSMain's bounce limits (Cycles': diffuse 4, glossy 4, transmission 12) and its lights.
static const uint g_LobeDiffuse      = 0;
static const uint g_LobeGlossy       = 1;   // a metal's reflection, or glass's
static const uint g_LobeTransmission = 2;   // through glass

// opaquePart: the direction came from the material's opaque part (diffuse, metal), the part MaterialEval and
// MaterialPdf describe; false for a pass through (transparency) and for glass, which shadow rays don't ask.
bool Scatter(in MaterialData mat, inout Ray ray, in HitRecord hit, out float3 attenuation, out uint lobe, out bool opaquePart, out bool passThrough)
{
    ray.Origin  = hit.Position;
    attenuation = mat.Albedo;
    lobe        = g_LobeDiffuse;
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
    opaquePart    = true;
    return true;
}

