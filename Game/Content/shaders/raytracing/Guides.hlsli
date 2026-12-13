// The denoiser's guides (OIDN's albedo and normal, DLSS RR's specular albedo and roughness) where the first surface is
// see-through: every layer in its share (Task 5.13). The opaque case is set by RayColor at the first hit.
#pragma once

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

