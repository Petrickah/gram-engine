// Stage 2 of the frame (Task 5.11, ReSTIR DI steps 3-4): at the first hit, from the visibility buffer, RIS over
// Params.RestirCandidates lights, combined with last frame's reservoir where this pixel's point was. Writes the
// pixel's reservoir (Reservoir, ReservoirSurface); traces nothing. Not traced under NEE (RayTracingPass).

// Last frame's reservoir for this pixel's point: through the motion vector to last frame's pixel, kept only if it saw
// the same surface there (its depth against the one last frame's camera saw this point at). M = 0: no history.
LightReservoir LoadHistory(uint2 pixel, uint2 size)
{
    LightReservoir history = (LightReservoir)0;
    if (Params.LightSampling < 2 || Params.RestirReset != 0) return history;

    const float4 motion = Motion[pixel];
    float2 offset;
    if (Params.FixedJitter != 0) offset = Params.Jitter + 0.5f;
    else                         offset = 0.5f;
    const float2 prevPixel = float2(pixel) + offset - motion.xy;   // where this point was, in last frame's pixels

    const bool valid  = motion.w > 0.0f;
    const bool inside = all(prevPixel >= 0.0f) && all(prevPixel < float2(size));
    if (valid && inside)
    {
        const uint2 prev          = uint2(prevPixel);
        const float expectedDepth = ExpectedDepth(pixel);
        const float prevDepth     = PrevReservoirSurface[prev].z;
        if (abs(prevDepth - expectedDepth) < 0.05 * expectedDepth)
        {
            history   = LoadReservoir(PrevReservoir, PrevReservoirSurface, prev);
            history.M = min(history.M, Params.RestirMaxHistory * Params.RestirCandidates);
        }
    }

    return history;
}

[shader("raygeneration")]
void RestirInitialRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    // The pixel's camera ray, as PrimaryRays made it; then RIS's own random numbers, apart from the path's.
    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);
    const Ray ray = CalculateRay(Params, pixel, size);
    g_Seed = PcgHash(g_Seed ^ 0x5bd1e995u);

    LightReservoir reservoir = (LightReservoir)0;   // M = 0: the sky, or a surface the light goes straight through
    float3         normal    = 0.0f;

    HitRecord hit;
    if (LoadPrimaryHit(pixel, ray, hit))
    {
        const MaterialData mat = MaterialAt(hit);
        normal = hit.Normal;
        if (mat.Transparency < 1.0f)   // RayColor asks the lights only where something is opaque
            reservoir = ResampleLights(hit, mat, -1.0f * ray.Direction, LoadHistory(pixel, size));
    }

    BoilingFilter(reservoir);
    StoreReservoir(Reservoir, ReservoirSurface, pixel, reservoir, Depth[pixel], normal);
}
