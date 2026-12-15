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

// One path's state between its bounces.
struct PathState
{
    float3 Radiance;      // the light gathered so far
    float3 Direct;        // Radiance at the first scatter: ClampIndirect leaves it alone
    float3 Attenuation;   // what reaches the camera of the light found from here on
    bool   PastFirst;     // the path left its first surface (not a pass through)
    float  LastPdf;       // the density the ray was sampled with, for MIS; 0: nothing else could have found it (the camera, glass)
    bool   LastDiffuse;   // the ray left a diffuse hit
    bool   AnyDiffuse;    // the path went through a diffuse hit: a light reached after glass or a reflection from here on is a caustic
    uint3  Bounces;       // per lobe (diffuse, glossy, transmission), against Params' limits; MaxBounces caps them all
    bool   GuidesDone;    // the denoiser's guides are set: the first surface past smooth glass
    bool   SkipLights;    // the last hit's light came from a reservoir, which already weighed this ray's: not counted again
    bool   UsedRis;       // this hit's light came from the reservoir
};

PathState StartPath()
{
    PathState s;
    s.Radiance    = 0.0f;
    s.Direct      = 0.0f;
    s.Attenuation = 1.0f;
    s.PastFirst   = false;
    s.LastPdf     = 0.0f;
    s.LastDiffuse = false;
    s.AnyDiffuse  = false;
    s.Bounces     = 0;
    s.GuidesDone  = false;
    s.SkipLights  = false;
    s.UsedRis     = false;
    return s;
}

// The path's light, its indirect part capped.
float3 PathResult(in PathState s)
{
    return ClampIndirect(s.Radiance, s.Direct, s.PastFirst);
}

// A ray that hit nothing: the sky, and the suns it reaches, weighted against the shadow rays that could have found them (MIS).
void AddSky(inout PathState s, in Ray ray, bool caustic)
{
    float3 sky = Params.SkyStrength * Skybox.SampleLevel(SkyboxSampler, DirToSphericalUV(SkyDirection(ray.Direction)), 0).rgb;
    if (!caustic && !s.SkipLights) sky += SunsSeenAlong(ray.Direction, s.LastPdf);
    s.Radiance += s.Attenuation * sky;
}

// Emission. An emissive mesh's triangles are area lights the shadow rays also find: weighted against them (MIS),
// per solid angle from here, d² / cosLight. Anything else that glows (a sphere) is only ever found this way.
void AddEmission(inout PathState s, in Ray ray, in HitRecord hit, in MaterialData mat, bool caustic)
{
    if (mat.Sampled != 0)
    {
        if (!caustic && !s.SkipLights)
        {
            float weight = 1.0f;
            if (s.LastPdf > 0.0f)
            {
                const float cosLight = abs(dot(hit.Normal, ray.Direction));
                weight = PowerHeuristic(s.LastPdf, AreaPdf(mat.Emission, hit.Distance * hit.Distance, cosLight));
            }

            s.Radiance += s.Attenuation * mat.Emission * weight;
        }
    }
    else if (!s.AnyDiffuse || mat.Lamp == 0)
    {
        s.Radiance += s.Attenuation * mat.Emission;
    }
}

// Next event estimation, at a hit with something opaque: one light (the reservoir's when given, else SampleLight's),
// a shadow ray to it, what the whole material (MaterialEval: every reflecting lobe in its share) sends back from it,
// weighted against the material's own rays (MIS). A point light can't be hit by those: weight 1. Returns the light
// reaching the camera (attenuation included); blocked: the light was behind something.
// The state comes in, not inout: a struct passed inout across the shadow ray's TraceRay came back wrong (dark glass
// and lamps in Bistro, a different image at each run), so what changes is returned and the caller adds it.
float3 DirectLight(in PathState s, in Ray ray, in HitRecord hit, in MaterialData mat, bool useReservoir,
                   in LightReservoir reservoir, out bool blocked)
{
    const float3 N = hit.Normal;
    const float3 V = -1.0f * ray.Direction;

    blocked = false;

    Ray    shadowRay;
    float  shadowDistance;
    float3 lightOverPdf;
    float  lightPdf;
    bool   found;

    if (useReservoir)
    {
        found    = ReservoirLight(hit, reservoir, shadowRay, shadowDistance, lightOverPdf);   // wL = 1
        lightPdf = 0;
    }
    else
    {
        found = SampleLight(hit, shadowRay, shadowDistance, lightOverPdf, lightPdf);
    }

    if (!found) return 0.0f;

    const float3 L          = shadowRay.Direction;
    const float  cosSurface = dot(N, L);
    float wL = 1.0f;
    if (lightPdf > 0.0f) wL = PowerHeuristic(lightPdf, MaterialPdf(mat, N, V, L));
    const bool   includeGlossy = !(s.AnyDiffuse && Params.Caustics == 0);   // light off the metal, after a diffuse hit: a caustic
    const float3 contribution  = MaterialEval(mat, N, V, L, includeGlossy) * cosSurface * lightOverPdf * wL;

    HitRecord blocker;
    blocked = HitScene(shadowRay, 0.01f, shadowDistance, true, blocker);
    if (blocked) return 0.0f;
    return s.Attenuation * contribution;
}

// The ray on from this hit: Scatter's direction, the lobe's bounce limit, then Russian roulette. False: the path ends.
bool ContinuePath(inout PathState s, inout Ray ray, in HitRecord hit, in MaterialData mat, uint bounce)
{
    const float3 N           = hit.Normal;
    const float3 V           = -1.0f * ray.Direction;
    const bool   smoothGlass = mat.Transmission > 0.0f && mat.Roughness < 0.1f;

    uint   lobe;
    bool   opaquePart;
    bool   passThrough;
    float3 materialAttenuation;
    if (!Scatter(mat, ray, hit, materialAttenuation, lobe, opaquePart, passThrough)) return false;

    if (!s.GuidesDone && !smoothGlass && !passThrough) s.GuidesDone = true;
    if (!s.PastFirst  && !passThrough) { s.Direct = s.Radiance; s.PastFirst = true; }

    const bool diffuse = lobe == g_LobeDiffuse;

    // The density of the direction Scatter chose, as the shadow rays see the material (MaterialPdf), for the light
    // this ray may find next; 0 when it came from glass or a pass through, which the shadow rays don't cover.
    s.LastPdf = 0.0f;
    if (opaquePart) s.LastPdf = MaterialPdf(mat, N, V, ray.Direction);

    // The lights were asked at this hit whatever happens next; what's limited is the ray going on from it.
    // Glass needs many (in and out of each surface, more inside a thick cone), a diffuse path few (each one darker).
    // Not s.Bounces[lobe]++: a vector indexed by a variable inside an inout struct (dxc, SPIR-V).
    if      (lobe == g_LobeDiffuse) s.Bounces.x++;
    else if (lobe == g_LobeGlossy)  s.Bounces.y++;
    else                            s.Bounces.z++;
    if (lobe == g_LobeDiffuse      && s.Bounces.x > Params.DiffuseBounces)      return false;
    if (lobe == g_LobeGlossy       && s.Bounces.y > Params.GlossyBounces)       return false;
    if (lobe == g_LobeTransmission && s.Bounces.z > Params.TransmissionBounces) return false;

    s.Attenuation *= materialAttenuation;

    // Russian roulette: survival by the brightest channel, at most 0.95 so a white surface still ends its path;
    // a surviving path's energy raised by as much, which keeps it unbiased.
    if (Params.Roulette == 1 && bounce >= Params.RouletteStart)
    {
        const float survivalProb = clamp(max(s.Attenuation.r, max(s.Attenuation.g, s.Attenuation.b)), 0.05f, 0.95f);
        if (RandomFloat(g_Seed) >= survivalProb) return false;
        s.Attenuation /= survivalProb;
    }

    s.LastDiffuse = diffuse;
    if (diffuse) s.AnyDiffuse = true;

    s.SkipLights = s.UsedRis && opaquePart;
    s.UsedRis    = false;
    return true;
}

// ReSTIR GI's candidate (Task 5.11): the first surface's bounce, split from the path. Everything the path gathers after
// bounce 0's ContinuePath arrives through that bounce, weighted by its throughput T1 (BSDF x cos / pdf), so the light
// leaving the second surface x_s towards the first is L_o = (radiance at the end - radiance before) / T1.
struct GiCandidate
{
    bool   Surface;    // the camera's ray hit a surface GI reuses (GiEligible): a bounce was drawn there, whatever it became (M = 1)
    bool   Valid;      // the first surface scattered from its opaque part (not glass, not a pass through) and the path went on
    float3 Direct;     // the path's light up to that bounce: the first surface's emission and its direct light
    float3 Point;      // x_s, the bounce's hit; on the sky, a point far along the direction
    float3 Normal;     // n_s, its normal; 0 on the sky
    float3 Radiance;   // L_o, the light leaving x_s towards the first surface (unclamped)
    float  Pdf;        // the density the bounce's direction was drawn with, as MaterialPdf gives it
};

// The surfaces ReSTIR GI reuses: rough and opaque. Elsewhere the path tracer's own bounce stays, and the reservoir is
// empty (M = 0): a neighbour reusing it gains nothing, and GiSpatial adds nothing to the image.
// - Smooth (roughness under g_GiMinRoughness): a narrow lobe. A sample taken one pixel away, under another sub-pixel
//   jitter, falls outside it here, and the bounce's light was lost: Bistro's doorstep riser, 60.1 -> 49.2 with temporal
//   reuse, 43.5 with spatial.
// - Glass or partly transparent: the candidate exists only in the frames where the opaque part was drawn; the panes of
//   Bistro's far building came out 4-8% brighter.
// Both measured with M = 1 on these surfaces, which was the other half of the bug: a neighbour reusing their history
// counted up to 30 empty frames (its own sample diluted: Cornell's edges darker), and GiSpatial added a neighbour's
// bounce to a pixel whose path had already brought its own (Task 5.11 step 10).
static const float g_GiMinRoughness = 0.3f;

bool GiEligible(in MaterialData mat)
{
    return mat.Roughness >= g_GiMinRoughness && mat.Transparency == 0.0f && mat.Transmission == 0.0f;
}

// One path's light: its rays (the HitScene at the top of the loop) and, at each opaque hit, one shadow ray to one
// light (at the first hit the reservoir's, with ReSTIR). Called once per shader (see HitScene for why).
// reservoirBlocked: the reservoir's light was behind something, so the caller stores it with W = 0 (not reused).
float3 RayColor(in Ray ray, bool useReservoir, in LightReservoir reservoir,
                out float3 firstAlbedo, out float3 firstNormal, out float3 firstSpecular, out float firstRoughness, out bool reservoirBlocked,
                out GiCandidate gi)
{
    PathState s = StartPath();

    // ReSTIR GI: set at bounce 0 (Direct, Pdf, the throughput) and bounce 1 (Point, Normal), Radiance after the loop.
    gi = (GiCandidate)0;
    bool   giCapture = false;   // bounce 0 scattered from its opaque part: the bounce is the candidate
    float3 giThroughput = 0.0f; // T1

    firstAlbedo      = 0.0f;       // `out`: never the caller's value; stays 0 when the camera's ray reaches the sky
    firstNormal      = 0.0f;
    firstSpecular    = 0.0f;
    firstRoughness   = 0.0f;
    reservoirBlocked = false;

    for (uint bounce = 0; bounce < Params.MaxBounces; bounce++)
    {
        // Caustics off: what reaches a light through glass or a reflection after a diffuse hit (the sun off the gold
        // onto the floor) is left out, found by BSDF rays or by shadow rays alike (Cycles has the same switch).
        const bool caustic = s.AnyDiffuse && !s.LastDiffuse && Params.Caustics == 0;

        HitRecord hit;
        const bool found = HitScene(ray, 0.01f, g_Miss, false, hit);
        // ReSTIR GI: the bounce's end, x_s (ray is the bounce, from the first surface).
        if (bounce == 1 && giCapture)
        {
            if (found) { gi.Point = hit.Position;                      gi.Normal = hit.Normal; }
            else       { gi.Point = ray.Origin + ray.Direction * 1e4f; gi.Normal = 0.0f;       }
        }

        if (!found)
        {
            AddSky(s, ray, caustic);
            break;
        }

        const MaterialData mat = MaterialAt(hit);
        if (bounce == 0) gi.Surface = GiEligible(mat);

        AddEmission(s, ray, hit, mat, caustic);
        if (mat.Transparency < 1.0f)   // clear glass has nothing to ask
        {
            const bool ris = bounce == 0 && useReservoir;
            bool blocked;
            s.Radiance += DirectLight(s, ray, hit, mat, ris, reservoir, blocked);
            if (ris)
            {
                s.UsedRis = true;
                // An occluded sample isn't worth reusing. Assigned, never `if (blocked) reservoirBlocked = true;`: that
                // form came back true in 88% of Bistro's pixels, where the reservoir's W was 0 and no shadow ray was
                // even traced (62% is right: the same test made apart, Task 5.11 step 7). Shade then emptied nearly
                // every reservoir, and the temporal history never grew. The cause wasn't found in the source; the
                // compiled code around the TraceRays that follow is the suspect, like the guides' order below.
                reservoirBlocked = blocked;
            }
        }
        // The guides last: before AddEmission (where they were), TransparentGuides' rays lost the emission seen through
        // Bistro's windows, and no cause was found in the source (Task 5.11 stage 2b; measured, not understood).
        if (!s.GuidesDone)   // not &&: HLSL 2018 would call SurfaceGuides either way
        {
            if (SurfaceGuides(ray, hit, mat, bounce, s.Attenuation, firstAlbedo, firstNormal, firstSpecular, firstRoughness))
                s.GuidesDone = true;
        }
        if (!ContinuePath(s, ray, hit, mat, bounce)) break;

        // ReSTIR GI: after the first surface's bounce was drawn. LastPdf > 0 only when it came from the opaque part
        // (ContinuePath: MaterialPdf of the direction), which is what the candidate's reuse can evaluate again.
        if (bounce == 0 && s.LastPdf > 0.0f && gi.Surface)
        {
            giCapture    = true;
            gi.Direct    = s.Radiance;
            gi.Pdf       = s.LastPdf;
            giThroughput = s.Attenuation;
        }
    }

    // ReSTIR GI: what came back through the bounce, divided by the bounce's throughput (per channel; 0 where it's 0).
    // Clamped first as ClampIndirect clamps the path's indirect light: unclamped, the reservoirs picked exactly the
    // fireflies the clamp is there for (p̂ grows with them), kept them for tens of frames and only clamped them when
    // shading: dark surfaces with white specks (Bistro's doorstep, the scooter, the kerb).
    if (giCapture)
    {
        float3 through = s.Radiance - gi.Direct;
        if (Params.IndirectClamp > 0.0f && Luminance(through) > Params.IndirectClamp)
            through *= Params.IndirectClamp / Luminance(through);
        gi.Radiance = float3(giThroughput.r > 0.0f ? through.r / giThroughput.r : 0.0f,
                             giThroughput.g > 0.0f ? through.g / giThroughput.g : 0.0f,
                             giThroughput.b > 0.0f ? through.b / giThroughput.b : 0.0f);
        gi.Valid    = any(giThroughput > 0.0f);
    }

    return PathResult(s);
}
