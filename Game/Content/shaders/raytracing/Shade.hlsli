// Stage 4 of the frame (Task 5.11): the paths. Each pixel's first sample traces PrimaryRays' camera ray again, its
// light at that hit the reservoir's under ReSTIR (Spatial* with spatial reuse, else the pixel's own); further samples
// of the frame (Params.Samples > 1) trace their own camera ray and use NEE throughout. Writes the image, the
// denoiser's guides, and W = 0 into the reservoir whose light turned out hidden (visibility reuse, step 4).

[shader("raygeneration")]
void ShadeRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);

    float  roughness = 0.0f;
    float3 color     = 0.0f;
    float3 albedo    = 0.0f;
    float3 normal    = 0.0f;
    float3 specular  = 0.0f;

    // The reservoir this pixel's first hit takes its light from: after spatial reuse, or the pixel's own.
    const bool     useReservoir = Params.LightSampling >= 1;
    LightReservoir reservoir    = (LightReservoir)0;
    if (Params.LightSampling == 3) reservoir = LoadReservoir(SpatialReservoir, SpatialReservoirSurface, pixel);
    else if (useReservoir)         reservoir = LoadReservoir(Reservoir,        ReservoirSurface,        pixel);
    bool blocked = false;
    GiCandidate gi = (GiCandidate)0;   // ReSTIR GI: the first sample's bounce

    // The paths: for the image. RayColor's one call: one copy of it.
    for (uint sampleCount = 0; sampleCount < Params.Samples; sampleCount++)
    {
        float3 firstAlbedo;
        float3 firstNormal;
        float3 firstSpecular;
        float  firstRoughness;

        // The camera ray: the first sample's is PrimaryRays' (the same random numbers), traced again rather than
        // read back from the visibility buffer: rebuilding the hit here (LoadPrimaryHit) cost 5 ms on Bistro, a coherent
        // primary ray much less (25.4 → 20.1 ms for the pass, NEE, DLSS RR Quality).
        const Ray  ray   = CalculateRay(Params, pixel, size);
        const bool first = sampleCount == 0;

        bool sampleBlocked;
        GiCandidate sampleGi;
        const float3 sampleColor = RayColor(ray, first && useReservoir, reservoir,
                                            firstAlbedo, firstNormal, firstSpecular, firstRoughness, sampleBlocked, sampleGi);
        // ReSTIR GI: the first sample's bounce goes into the GI reservoir, added back by GiSpatial; only its direct
        // light here. Without a candidate (the sky, glass, a path that stopped) the path's whole light, as without GI.
        // gi is kept whatever the candidate: one that isn't Valid still has its Surface (M = 1, W = 0, below).
        if (first && Params.GiSampling != 0) gi = sampleGi;
        if (first && Params.GiSampling != 0 && sampleGi.Valid) color += sampleGi.Direct * Params.SampleScale;
        else                                                    color += sampleColor     * Params.SampleScale;
        albedo    += firstAlbedo    * Params.SampleScale;
        normal    += firstNormal    * Params.SampleScale;
        specular  += firstSpecular  * Params.SampleScale;
        roughness += firstRoughness * Params.SampleScale;
        if (first) blocked = sampleBlocked;
    }

    // ReSTIR GI's reservoir for this pixel: the candidate alone (M = 1). Its target p̂ = the luminance of L_o; drawn with
    // density Pdf, its RIS weight is p̂ / Pdf, so W = weight / (M p̂) = 1 / Pdf. A bounce drawn through the surface's
    // other part (glass, a pass through: its light is in Result, the path's) still counts, M = 1 with W = 0: it brought
    // the opaque part nothing, and without it the history would add that part's light again in those frames (+5% on
    // Bistro). M = 0 only on the sky, where nothing was drawn. GiTemporal combines it with the history, GiSpatial with
    // the neighbours, and adds BSDF x cos x L_o x W to the image.
    if (Params.GiSampling != 0)
    {
        float W = 0.0f;
        float M = 0.0f;
        if (gi.Surface) M = 1.0f;
        if (gi.Valid && gi.Pdf > 0.0f) W = 1.0f / gi.Pdf;
        float packedNormal = -1.0f;   // the sky: no surface (PackNormal can't take a zero normal)
        if (dot(gi.Normal, gi.Normal) > 0.0f) packedNormal = PackNormal(gi.Normal);
        GiSample  [pixel] = float4(gi.Point, packedNormal);
        GiRadiance[pixel] = float4(gi.Radiance, 0.0f);
        GiSurface [pixel] = float4(W, M, Depth[pixel], 0.0f);   // w: the first surface's packed normal, GiTemporal's to fill (LoadPrimaryHit)
    }

    // Visibility reuse: a light hidden from here isn't carried on (its W = 0 in the reservoir the next frame reads).
    if (blocked)
    {
        // A typed image is written whole: the surface read, its W cleared, written back.
        if (Params.LightSampling == 3) { float4 s = SpatialReservoirSurface[pixel]; s.x = 0.0f; s.y = 0.01f; SpatialReservoirSurface[pixel] = s; }
        else                           { float4 s = ReservoirSurface       [pixel]; s.x = 0.0f; s.y = 0.01f; ReservoirSurface       [pixel] = s; }
        reservoir.W = 0.0f;
    }

    if (Params.AccumulatedFrames > 0 && Params.Guides == 0)
    {
        const float weight = 1.0f / float(Params.AccumulatedFrames + 1);
        albedo   = lerp(        Albedo[pixel].rgb, albedo,   weight);
        normal   = lerp(        Normal[pixel].rgb, normal,   weight);
        specular = lerp(SpecularAlbedo[pixel].rgb, specular, weight);
    }

    if (Params.Guides != 0 && dot(normal, normal) > 0.0f) normal = normalize(normal);

    Albedo[pixel]         = float4(albedo,   1.0f);
    Normal[pixel]         = float4(normal,   Params.Guides != 0 ? roughness : 1.0f); // RR: roughness in alpha (ePacked)
    SpecularAlbedo[pixel] = float4(specular, 1.0f);

    // The Ray Tracer panel's Mark non-finite samples (Task 5.1b): a NaN or infinite sample in magenta, kept until the
    // accumulation restarts. Alpha 0.5 marks it, for this shader next frame and for Accumulate, which takes it whole
    // instead of averaging it away (and otherwise drops a non-finite sample).
    if (Params.MarkNonFinite != 0)
    {
        const bool marked = Params.AccumulatedFrames > 0 && Result[pixel].a == 0.5f;
        if (marked || !all(isfinite(color)))
        {
            Result[pixel] = float4(1.0f, 0.0f, 1.0f, 0.5f);
            return;
        }
    }

         if (Params.ShowGuide == 1) { Result[pixel] = float4(albedo, 1.0f);               return; }
    else if (Params.ShowGuide == 2) { Result[pixel] = float4(specular, 1.0f);             return; }
    else if (Params.ShowGuide == 3) { Result[pixel] = float4(normal * 0.5f + 0.5f, 1.0f); return; }
    else if (Params.ShowGuide == 4) { Result[pixel] = float4(roughness.xxx, 1.0f);        return; }
    else if (Params.LightSampling >= 1) {
         if (Params.ShowGuide == 5) { Result[pixel] = reservoir.M > 0 ? float4(frac(float3(0.13, 0.57, 0.91) * float(reservoir.Y.Light + 1) + 0.1), 1.0f) : 0.0f; return; }
    else if (Params.ShowGuide == 6) { Result[pixel] = float4(HeatRamp(reservoir.M / float(Params.RestirCandidates * Params.RestirMaxHistory)), 1.0f);             return; } }
    Result[pixel] = float4(color, 1.0f);
}
