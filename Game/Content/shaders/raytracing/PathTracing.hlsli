// The path tracer: RayColor, one path's light from the camera ray to its last bounce, and ClampIndirect, the
// indirect light's cap. Everything it uses is in the files below, each one responsibility; this one includes them
// all, so a shader includes only this file.
//
// What the includer provides: first its generated header (the Params uniform, the Spheres, Materials, Lights, Nodes,
// Vertices, Primitives, Geometries and Instances buffers, the Skybox), then, after this file, HitScene's definition:
// the one function that differs between them, declared in Common.hlsli and called by RayColor and PrimaryHit. On a
// GPU every call is inlined, so where HitScene is defined changes nothing in the compiled kernel.
#pragma once

#include "Common.hlsli"
#include "Materials.hlsli"
#include "Intersections.hlsli"
#include "Bsdf.hlsli"
#include "Lights.hlsli"
#include "Camera.hlsli"
#include "Restir.hlsli"
#include "Guides.hlsli"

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
