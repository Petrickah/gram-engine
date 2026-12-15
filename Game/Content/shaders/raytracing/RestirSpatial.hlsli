// Stage 3 of the frame (Task 5.11, ReSTIR DI step 5): spatial reuse. Each pixel's reservoir (Reservoir,
// ReservoirSurface, written by RestirInitialRayGen) combined with Params.RestirSpatialCount neighbours' within
// Params.RestirSpatialRadius pixels, on the same surface (depth and normal: ReservoirSurface.zw), into
// SpatialReservoir/SpatialReservoirSurface, which the shading reads. Traced only with spatial reuse (light_sampling 3).

[shader("raygeneration")]
void RestirSpatialRayGen()
{
    const uint2 size  = DispatchRaysDimensions().xy;
    const uint2 pixel = DispatchRaysIndex().xy;

    // The pixel's camera ray, as PrimaryRays made it; then RIS's own random numbers, apart from the path's.
    g_Seed = InitRandom(pixel, size.x, Params.FrameIndex, 0u);
    const Ray ray = CalculateRay(Params, pixel, size);
    g_Seed = PcgHash(g_Seed ^ 0x68e31da4u);

    HitRecord hit;
    bool hasHit = LoadPrimaryHit(pixel, ray, hit);
    bool reused = false;

    if (hasHit)
    {
        const MaterialData mat = MaterialAt(hit);

        if (mat.Transparency < 1.0f)   // RayColor asks the lights only where something is opaque
        {
            LightReservoir r = LoadReservoir(Reservoir, ReservoirSurface, pixel);
            const float3 V = -1.0f * ray.Direction;
            const float  depth = ReservoirSurface[pixel].z;
            const float3 N = UnpackNormal(ReservoirSurface[pixel].w);

            LightReservoir s = (LightReservoir)0;
            CombineReservoir(s, r, hit, mat, V);
            // Loop over all the good neighbours and combine their reservoirs with s
            for (uint i = 0; i < Params.RestirSpatialCount; i++)
            {
                const float  samplePhi    = 2.0f * g_PI * RandomFloat(g_Seed);
                const float2 sampleOffset = Params.RestirSpatialRadius * sqrt(RandomFloat(g_Seed)) * float2(sin(samplePhi), cos(samplePhi));
                const int2   samplePixel  = int2(floor(0.5f + float2(pixel) + sampleOffset));
                if (all(0 <= samplePixel) && all(samplePixel < int2(size)) && any(samplePixel != int2(pixel)))
                {
                    const float  qDepth  = ReservoirSurface[uint2(samplePixel)].z;
                    const float3 qNormal = UnpackNormal(ReservoirSurface[uint2(samplePixel)].w);
                    if (0.9f * depth < qDepth && qDepth < 1.1f * depth && dot(qNormal, N) > 0.9f)
                    {
                        LightReservoir q = LoadReservoir(Reservoir, ReservoirSurface, uint2(samplePixel));
                        CombineReservoir(s, q, hit, mat, V);
                    }
                }
            }

            // if (s.W > 0.0f || s.PHat > 0.0f)
            // {
            //     Ray shadowRay;
            //     shadowRay.Origin = hit.Position;
            //     float shadowDistance;
            //     LightIntensity(hit, s.Y, shadowRay.Direction, shadowDistance);
            //     HitRecord blocker;
            //     if (HitScene(shadowRay, 0.01f, shadowDistance, true, blocker))
            //     {
            //         s.WSum = 0.0f;
            //         s.PHat = 0.0f;
            //         s.W    = 0.0f;
            //         s.M    = 0.01f;
            //     }
            // }

            StoreReservoir(SpatialReservoir, SpatialReservoirSurface, pixel, s, depth, N);
            reused = true;
        }
    }

    if (!hasHit || !reused)
    {
        SpatialReservoir       [pixel] = Reservoir       [pixel];
        SpatialReservoirSurface[pixel] = ReservoirSurface[pixel];
    }
}
