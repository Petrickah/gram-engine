// Stage 5 of the frame (Task 5.11, ReSTIR GI): only with Params.GiSampling. Shade has written this pixel's candidate into
// GiSample / GiRadiance / GiSurface (the first bounce's hit x_s, its normal, the light L_o leaving it towards the first
// hit, W = 1 / pdf, M = 1; or M = 0, none). Here it is combined with last frame's reservoir where this pixel's point was
// (Params.GiSampling >= 2, unless Params.GiReset), M capped by Params.GiMaxHistory, and written back: the next frame's
// history (copied into PrevGi*).

// normal: this frame's first surface's (LoadPrimaryHit), which last frame's must face the same way.
bool LoadGiHistory(inout GiReservoir history, uint2 pixel, uint2 size, float3 normal)
{
    // Last frame's reservoir for this pixel's point (the user's, as DI's LoadHistory in RestirInitial.hlsli), only with
    // temporal reuse and a valid history: through the motion vector to last frame's pixel, kept if it saw the same
    // surface there (depth and normal, below), its M capped at Params.GiMaxHistory. false: no history.
    if (Params.GiSampling < 2 || Params.GiReset != 0) return false;

    const float4 motion = Motion[pixel];
    float2 offset;
    if (Params.FixedJitter != 0) offset = Params.Jitter + 0.5f;
    else                         offset = 0.5f;
    const float2 prevPixel = float2(pixel) + offset - motion.xy;   // where this point was, in last frame's pixels

    const bool valid  = motion.w > 0.0f;
    const bool inside = all (0.0f <= prevPixel) && all (prevPixel < float2(size));
    if (valid && inside)
    {
        const uint2  prev          = uint2(prevPixel);
        const float4 prevSurface   = PrevGiSurface[prev];
        const float  expectedDepth = ExpectedDepth(pixel);

        // The same surface: at the depth last frame's camera saw this point at, and, where last frame had one
        // (w >= 0; -1 on the sky, which UnpackNormal can't read), facing the same way.
        bool sameSurface = abs(prevSurface.z - expectedDepth) < 0.05f * expectedDepth;
        if (sameSurface && prevSurface.w >= 0.0f)
            sameSurface = dot(UnpackNormal(prevSurface.w), normal) > 0.9f;

        if (sameSurface)
        {
            history   = LoadGiReservoir(PrevGiSample, PrevGiRadiance, PrevGiSurface, prev);
            history.M = min(history.M, float(Params.GiMaxHistory));   // one candidate a frame: M counts frames
            return true;
        }
    }

    return false;
}

[shader("raygeneration")]
void GiTemporalRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    // The pixel's camera ray, as PrimaryRays made it; then this stage's own random numbers.
    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);
    const Ray ray = CalculateRay(Params, pixel, size);
    g_Seed = PcgHash(g_Seed ^ 0x7f4a7c15u);

    // The first surface, for its normal (the history's check, and the next frame's).
    HitRecord hit;
    float packedNormal = -1.0f;
    const bool hasHit = LoadPrimaryHit(pixel, ray, hit);
    MaterialData mat = (MaterialData)0;
    if (hasHit)
    {
        packedNormal = PackNormal(hit.Normal);
        mat          = MaterialAt(hit);
    }
    const float3 V = -1.0f * ray.Direction;
    const float depth = GiSurface[pixel].z;

    // This frame's candidate (Shade's).
    GiReservoir candidate = LoadGiReservoir(GiSample, GiRadiance, GiSurface, pixel);

    // The combination (the user's): this frame's candidate, then the history where there is one, streamed into an empty
    // reservoir; it replaces the candidate, and becomes the next frame's history (CopyReservoirs).
    GiReservoir s       = (GiReservoir)0;
    GiReservoir history = (GiReservoir)0;

    CombineGiReservoir(s, candidate, hasHit, hit, mat, V);
    // Only where Shade's candidate counts (M > 0): a surface GI doesn't reuse (GiEligible) keeps an empty reservoir,
    // with no history in it either.
    if (hasHit && candidate.M > 0.0f && LoadGiHistory(history, pixel, size, hit.Normal))
        CombineGiReservoir(s, history, hasHit, hit, mat, V);
    
    StoreGiReservoir(GiSample, GiRadiance, GiSurface, pixel, s, depth, packedNormal);
}
