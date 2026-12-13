// The denoiser's guides (OIDN's albedo and normal, DLSS RR's specular albedo and roughness): SurfaceGuides at each
// hit of the path until they're set, and TransparentGuides where the first surface is see-through (Task 5.13).
#pragma once

// The denoiser's guides through see-through surfaces (Transparency): every layer in its share, the same values
// the color's samples average to, but in one frame, without noise (Task 5.13).
void TransparentGuides(in Ray ray, in HitRecord firstHit, out float3 albedo, out float3 normal, out float3 specular, out float roughness)
{
    albedo       = 0.0f;
    normal       = 0.0f;
    specular     = 0.0f;
    roughness    = 0.0f;
    float weight = 1.0f;                       // how much of the ray still goes on
    HitRecord hit = firstHit;                  // a copy written by HitScene: never the caller's (dxc may skip an in parameter's copy)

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


// The guides at one hit of the path, until done (OIDN's advice): through smooth glass they're the surface behind it,
// tinted by the glass (attenuation); rough glass blurs what's behind, so it's its own surface, white. Only glass seen
// against the sky keeps bounce 0's values. Returns true when they're done (a see-through first surface); otherwise the
// caller decides, once the path leaves a surface that isn't smooth glass. Called only while not done.
bool SurfaceGuides(in Ray ray, in HitRecord hit, in MaterialData mat, uint bounce, float3 attenuation,
                   inout float3 albedo, inout float3 normal, inout float3 specular, inout float roughness)
{
    const float3 N           = hit.Normal;
    const float3 V           = -1.0f * ray.Direction;
    const bool   smoothGlass = mat.Transmission > 0.0f && mat.Roughness < 0.1f;

    if (bounce == 0 && mat.Transparency > 0.0f)
    {
        TransparentGuides(ray, hit, albedo, normal, specular, roughness);
        return true;
    }
    else if (!smoothGlass)
    {
        normal = N;
        if (Params.Guides == 1)
        {
            const float3 F0 = lerp(0.04f, mat.Albedo, mat.Metallic);
            albedo          = attenuation * mat.Albedo * (1.0f - mat.Metallic) * (1.0f - mat.Transmission);
            specular        = attenuation * lerp(EnvBRDFApprox2(F0, mat.Roughness * mat.Roughness, dot(N, V)), 1.0f, mat.Transmission);
            roughness       = mat.Roughness;
        }
        else albedo = saturate(attenuation * (mat.Transmission > 0.0f ? 1.0f : mat.Albedo));   // OIDN's, as before
    }
    else if (bounce == 0)
    {
        normal = N;
        albedo = 1.0f;
        if (Params.Guides == 1)
        {
            albedo    = 0.0f;
            specular  = 1.0f;
            roughness = mat.Roughness;
        }
    }
    return false;
}
