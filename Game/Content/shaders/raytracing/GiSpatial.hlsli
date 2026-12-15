// Stage 6 of the frame (Task 5.11, ReSTIR GI): only with Params.GiSampling, after GiTemporal. With Params.GiSampling == 3,
// the reservoirs of Params.GiSpatialCount neighbours within Params.GiSpatialRadius pixels combined with this pixel's
// (the Jacobian, a visibility ray: the user's to write, step 4); always, the image: Shade's Result (the direct light)
// plus the reservoir's bounce, BSDF x cos x L_o x W. Reads Gi*, writes Result only: the history stays the temporal output.

[shader("raygeneration")]
void GiSpatialRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    // The pixel's camera ray, as PrimaryRays made it; then this stage's own random numbers (the neighbours, step 4).
    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);
    const Ray ray = CalculateRay(Params, pixel, size);
    g_Seed = PcgHash(g_Seed ^ 0x2c1b3c6du);

    const float4 sample   = GiSample  [pixel];
    const float4 radiance = GiRadiance[pixel];
    const float4 surface  = GiSurface [pixel];   // W, M, depth, the first surface's packed normal

    // The debug views (the panel's Show): the reservoir as it is, instead of the image.
    if (Params.ShowGuide == 7) { Result[pixel] = float4(radiance.rgb, 1.0f);                                                  return; }
    if (Params.ShowGuide == 8) { Result[pixel] = float4(surface.y > 0.0f ? frac(sample.xyz) : 0.0f, 1.0f);                    return; }
    if (Params.ShowGuide == 9) { Result[pixel] = float4(HeatRamp(surface.y / float(max(Params.GiMaxHistory, 1u))), 1.0f);      return; }
    if (Params.ShowGuide != 0) return;   // Shade's guides, already in Result
    if (Params.MarkNonFinite != 0 && Result[pixel].a == 0.5f) return;   // marked by Shade

    HitRecord hit;
    const bool hasHit = LoadPrimaryHit(pixel, ray, hit);
    MaterialData mat = (MaterialData)0;
    if (hasHit) mat = MaterialAt(hit);
    const float3 V = -1.0f * ray.Direction;

    GiReservoir s = (GiReservoir)0;
    CombineGiReservoir(s, LoadGiReservoir(GiSample, GiRadiance, GiSurface, pixel), hasHit, hit, mat, V);

    // surface.y, M: 0 where GI doesn't reuse (GiEligible); the path already brought that pixel its bounce.
    if (Params.GiSampling == 3 && hasHit && surface.w >= 0.0f && surface.y > 0.0f)
    {
        const float depth = surface.z;
        const float3 N    = hit.Normal;
        for (uint i = 0; i < Params.GiSpatialCount; i++)
        {
            // 1. A neighbour, at random within the radius
            const float  samplePhi    = 2.0f * g_PI * RandomFloat(g_Seed);
            const float2 sampleOffset = Params.GiSpatialRadius * sqrt(RandomFloat(g_Seed)) * float2(sin(samplePhi), cos(samplePhi));
            const int2   samplePixel  = int2(floor(0.5f + float2(pixel) + sampleOffset));
            if (any(samplePixel < 0) || any(samplePixel >= int2(size)) || all(samplePixel == int2(pixel))) continue;
            const uint2 qPixel = uint2(samplePixel);

            // 2. The same surface as mine? (not the sky, similar depth, same orientation)
            const float4 qSurface = GiSurface[qPixel];
            if (qSurface.w < 0.0f) continue;
            if (qSurface.z < 0.9f * depth || qSurface.z > 1.1f * depth) continue;
            if (dot(UnpackNormal(qSurface.w), N) <= 0.9f) continue;

            // 3. Where the neighbour stands (x_r): its own camera ray, rebuilt from its seed
            const uint saved = g_Seed;
            g_Seed = InitRandom(qPixel, size.x, Params.FrameIndex, 0u);
            const Ray qRay = CalculateRay(Params, qPixel, size);
            g_Seed = saved;
            HitRecord qHit;
            if (!LoadPrimaryHit(qPixel, qRay, qHit)) continue;
            // The same material: a neighbour's W is 1 / its own BSDF's pdf, which the 1/M combination keeps whatever
            // p̂ says. A window's pane (a small opaque share, a tiny pdf, a huge W) reused by the wall around it lit
            // every frame.
            if (qHit.MaterialIndex != hit.MaterialIndex) continue;

            // 4. Its reservoir, its weight corrected for my point (the Jacobian); a sky sample is a direction, no J
            GiReservoir q = LoadGiReservoir(GiSample, GiRadiance, GiSurface, qPixel);
            if (q.PackedNormal >= 0.0f)
            {
                const float3 ns      = UnpackNormal(q.PackedNormal);
                const float3 toHere  =  hit.Position - q.Point;
                const float3 toThere = qHit.Position - q.Point;
                const float  J = (abs(dot(ns, normalize(toHere))) / abs(dot(ns, normalize(toThere))))
                            * (dot(toThere, toThere) / dot(toHere, toHere));
                // A sample right next to one of the two points (a window's frame and its pane) gives a J in the
                // hundreds, and the neighbour wins every draw: rejected outside [1/10, 10], as RTXDI's GI does.
                if (!isfinite(J) || J < 0.1f || J > 10.0f) continue;
                q.W *= J;
            }

            // 5. Into the draw
            CombineGiReservoir(s, q, hasHit, hit, mat, V);
        }

        // Do I actually see the sample I chose? If a wall is in between, its light doesn't reach me.
        const float3 toSample = s.Point - hit.Position;
        const float  dist     = length(toSample);
        Ray shadow;
        shadow.Origin    = hit.Position + N * 1e-3f;
        shadow.Direction = toSample / dist;
        if (s.W > 0.0f && dist > 1e-4f)
        {
            HitRecord blocker;
            if (HitScene(shadow, 1e-4f, dist * 0.999f, true, blocker)) s.W = 0.0f;
        }
    }

    if (!hasHit || s.M <= 0.0f || s.W <= 0.0f) return;
    float4 color = Result[pixel];
    color.rgb += GiContribution(hit, mat, -1.0f * ray.Direction, s.Point, s.Radiance, s.W) * Params.SampleScale;
    Result[pixel] = color;
}
