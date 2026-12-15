// ReSTIR DI (Task 5.11, docs/interlude-5.5-restir.md): a reservoir of light samples, the target it weighs candidates
// by (TargetPdf: the unshadowed light a sample brings here), how a candidate enters it, and RIS at the first hit
// combined with last frame's reservoir. PackNormal/UnpackNormal keep a normal in one float of a reservoir image.
#pragma once

// A unit normal in one float, for the reservoir's spare channel (ReservoirSurface.w): octahedral, 12 bits a side,
// stored as the integer u * 4096 + v, which a float holds exactly (under 2^24). Never through asfloat: an image
// write may flush a denormal's bits to 0. About 0.05 degrees of precision: plenty for "the same surface".
float PackNormal(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 o = n.xy;
    if (n.z < 0.0f) o = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    const uint2 q = uint2(round(saturate(o * 0.5f + 0.5f) * 4095.0f));
    return float(q.x * 4096u + q.y);
}

float3 UnpackNormal(float packed)
{
    const uint  i = uint(packed);
    float2      o = float2(i / 4096u, i % 4096u) / 4095.0f * 2.0f - 1.0f;
    float3      n = float3(o, 1.0f - abs(o.x) - abs(o.y));
    if (n.z < 0.0f) n.xy = (1.0f - abs(n.yx)) * float2(n.x >= 0.0f ? 1.0f : -1.0f, n.y >= 0.0f ? 1.0f : -1.0f);
    return normalize(n);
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
    D = 0.0f;
    L = hit.Normal;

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

// s: this frame's 32 candidates. Into other, two contestants, each standing for all it saw.
void CombineReservoir(inout LightReservoir s, in LightReservoir other, in HitRecord hit, in MaterialData mat, in float3 V)
{
    if (other.M > 0.0f)
    {
        float3 Lh; float Dh;
        const float pHatHere = TargetPdf(hit, mat, V, other.Y, Lh, Dh);   // the old sample, judged from HERE
        const float w        = pHatHere * other.W * other.M;
        s.WSum += w;
        if (RandomFloat(g_Seed) * s.WSum < w) { s.Y = other.Y; s.PHat = pHatHere; }
    }

    s.M = s.M + other.M;
    s.W = s.PHat > 0.0f ? s.WSum / (s.M * s.PHat) : 0.0f;
}

// RIS at the first hit (RestirInitial.hlsli): Params.RestirCandidates lights weighed by TargetPdf, one kept, then
// combined with last frame's reservoir (`history`, M = 0 when there is none).
//
// Initial visibility (Params.RestirVisibility, RTXDI's): the kept candidate's shadow ray, before the history sees it.
// TargetPdf knows no shadows, so on Bistro's street most candidates are lamps behind a wall (the kept one hidden in
// about 70% of pixels): without this, a hidden winner took the history's place and the shading then threw both away
// (W = 0, M = 0.01), so the history never grew. A hidden one now weighs nothing (WSum = 0) but keeps its M: its
// candidates were drawn, they brought no light, and the history's visible sample wins the combination. The shading's
// own shadow ray stays: the history's sample isn't tested here.
LightReservoir ResampleLights(in HitRecord hit, in MaterialData mat, in float3 V, in LightReservoir history)
{
    float3 L; float D;   // TargetPdf's direction and distance: only the shading needs them, for the light it keeps
    LightReservoir r = (LightReservoir)0;
    for (uint i = 0; i < Params.RestirCandidates; i++)
    {
        const LightSample x    = PickLight(g_Seed);
        const float       pHat = TargetPdf(hit, mat, V, x, L, D);
        UpdateReservoir(r, x, pHat, g_Seed);
    }

    if (Params.RestirVisibility != 0 && r.PHat > 0.0f)
    {
        Ray shadowRay;
        shadowRay.Origin = hit.Position;
        float shadowDistance;
        LightIntensity(hit, r.Y, shadowRay.Direction, shadowDistance);
        HitRecord blocker;
        if (HitScene(shadowRay, 0.01f, shadowDistance, true, blocker))
        {
            r.WSum = 0.0f;
            r.PHat = 0.0f;
        }
    }

    CombineReservoir(r, history, hit, mat, V);
    return r;
}

// The shading's light at the first hit (Shade.hlsli, through RayColor): the reservoir's kept sample as a shadow ray
// to trace, and what it brings times its contribution weight W, the way SampleLight's light comes over its pdf.
bool ReservoirLight(in HitRecord hit, in LightReservoir r, out Ray shadowRay, out float shadowDistance, out float3 lightOverPdf)
{
    shadowRay.Origin    = hit.Position;
    shadowRay.Direction = hit.Normal;
    shadowDistance      = 0.0f;
    lightOverPdf        = 0.0f;
    if (r.W == 0) return false;
    lightOverPdf = LightIntensity(hit, r.Y, shadowRay.Direction, shadowDistance) * r.W;
    if (all(lightOverPdf == 0.0f)) return false;
    return true;
}

// A reservoir in two images (Reservoir/ReservoirSurface, their Prev* and Spatial* pairs): the kept sample, the light's
// index as a float value (never its bits through asfloat: a denormal, flushed to 0 on the write) and its point (a
// sun's direction); then W, M, the depth of the pixel it was made for and its packed normal (the neighbours' checks).
// InvPdf isn't kept: W stands for it once a sample is in a reservoir; 1 marks the sample as real (TargetPdf's 0 is none).
LightReservoir LoadReservoir(RWTexture2D<float4> samples, RWTexture2D<float4> surfaces, uint2 pixel)
{
    const float4 sample  = samples [pixel];
    const float4 surface = surfaces[pixel];

    LightReservoir r = (LightReservoir)0;
    r.Y.Light  = uint(sample.x);
    r.Y.Point  = sample.yzw;
    r.Y.InvPdf = 1.0f;
    r.W        = surface.x;
    r.M        = surface.y;
    return r;
}

void StoreReservoir(RWTexture2D<float4> samples, RWTexture2D<float4> surfaces, uint2 pixel, in LightReservoir r, float depth, float3 normal)
{
    samples [pixel] = float4(float(r.Y.Light), r.Y.Point);
    surfaces[pixel] = float4(r.W, r.M, depth, PackNormal(normal));
}

void BoilingFilter(inout LightReservoir r)
{
    if (Params.RestirBoiling <= 0) return;

    float weight = r.PHat * r.W;
    if (!isfinite(weight)) weight = 0;

    const float sum   = WaveActiveSum(weight);                 // every pixel's weight, added up: the same result in all 32
    const uint  count = WaveActiveCountBits(weight > 0.0f);    // how many of the 32 have weight > 0
    if (count == 0) return;

    const float mean       = sum / float(count);
    const float multiplier = 10.0f / clamp(Params.RestirBoiling, 1e-6f, 1.0f) - 9.0f;
    if (weight > mean * multiplier) r = (LightReservoir)0;
}

// A GI reservoir: the kept sample (a point on a surface and the light leaving it) and its weights.
struct GiReservoir
{
    float3 Point;          // x_s
    float  PackedNormal;   // n_s (PackNormal), -1 on the sky
    float3 Radiance;       // L_o
    float  W;              // the contribution weight
    float  M;              // how many candidates it stands for
    float  PHat;           // p̂ of the kept sample, here (while combining)
    float  WSum;           // the weights summed (while combining)
};

GiReservoir LoadGiReservoir(RWTexture2D<float4> samples, RWTexture2D<float4> radiances, RWTexture2D<float4> surfaces, uint2 pixel)
{
    const float4 sample   = samples  [pixel];
    const float4 radiance = radiances[pixel];
    const float4 surface  = surfaces [pixel];

    GiReservoir r = (GiReservoir)0;
    r.Point        = sample.xyz;
    r.PackedNormal = sample.w;
    r.Radiance     = radiance.rgb;
    r.W            = surface.x;
    r.M            = surface.y;
    return r;
}

// depth and normal: the first surface's (this pixel's), for the next frame's history check, as ReservoirSurface's.
void StoreGiReservoir(RWTexture2D<float4> samples, RWTexture2D<float4> radiances, RWTexture2D<float4> surfaces, uint2 pixel,
                      in GiReservoir r, float depth, float packedNormal)
{
    samples  [pixel] = float4(r.Point, r.PackedNormal);
    radiances[pixel] = float4(r.Radiance, 0.0f);
    surfaces [pixel] = float4(r.W, r.M, depth, packedNormal);
}

// The target p̂: how much light the sample brings to this pixel's first surface, BSDF x cos x L_o, as a luminance.
// Ouyang et al. weigh by L_o alone; without the BSDF a glossy surface (Bistro's doorstep, the scooter, the kerb) kept
// samples its lobe hardly reaches, with a huge W, for tens of frames: black in most frames, white in one. Evaluated
// where the reservoir is used (the pixel's own surface), so a sample from another frame or pixel is judged from here.
// Without a surface (the sky) L_o alone: nothing is shaded there anyway.
float GiTargetPdf(in GiReservoir r, bool hasSurface, in HitRecord hit, in MaterialData mat, float3 V)
{
    if (!hasSurface) return Luminance(r.Radiance);
    const float3 L      = normalize(r.Point - hit.Position);
    const float  cosine = saturate(dot(hit.Normal, L));
    return Luminance(MaterialEval(mat, hit.Normal, V, L, true) * cosine * r.Radiance);
}

// `other` streamed into `s` (the user's, as DI's CombineReservoir in Restir.hlsli): its weight p̂ x W x M added to s.WSum,
// its sample kept with probability weight / WSum, its M counted, and s.W = WSum / (M x p̂ of the kept sample). p̂ is
// judged from this pixel's surface (GiTargetPdf); a neighbour's W comes in through the caller's Jacobian.
void CombineGiReservoir(inout GiReservoir s, in GiReservoir other, bool hasSurface, in HitRecord hit, in MaterialData mat, float3 V)
{
    if (other.M > 0.0f)
    {
        const float pHatHere = GiTargetPdf(other, hasSurface, hit, mat, V);
        const float w        = pHatHere * other.W * other.M;
        s.WSum += w;
        
        if (RandomFloat(g_Seed) * s.WSum < w)
        {
            s.Point        = other.Point;
            s.PackedNormal = other.PackedNormal;
            s.Radiance     = other.Radiance;
            s.PHat         = pHatHere;
        }
    }

    s.M += other.M;
    s.W  = s.PHat > 0.0f ? s.WSum / (s.M * s.PHat) : 0.0f;
}

// What the reservoir's sample adds at the first surface: the light L_o leaving x_s, seen from the first surface through
// its BSDF (MaterialEval, without the cosine) and the cosine, times the reservoir's contribution weight W. The
// indirect clamp as the path tracer applies it (ClampIndirect: the bounce's light capped at Params.IndirectClamp).
float3 GiContribution(in HitRecord hit, in MaterialData mat, float3 V, float3 samplePoint, float3 radiance, float W)
{
    const float3 L      = normalize(samplePoint - hit.Position);
    const float  cosine = saturate(dot(hit.Normal, L));
    float3 contribution = MaterialEval(mat, hit.Normal, V, L, true) * cosine * radiance * W;
    if (Params.IndirectClamp > 0.0f && Luminance(contribution) > Params.IndirectClamp)
        contribution *= Params.IndirectClamp / Luminance(contribution);
    return contribution;
}