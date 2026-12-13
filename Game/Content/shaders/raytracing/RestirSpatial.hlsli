// Stage 3 of the frame (Task 5.11, ReSTIR DI step 5): spatial reuse. Each pixel's reservoir (Reservoir,
// ReservoirSurface, written by RestirInitialRayGen) combined with Params.RestirSpatialCount neighbours' within
// Params.RestirSpatialRadius pixels, on the same surface (depth and normal: ReservoirSurface.zw), into
// SpatialReservoir/SpatialReservoirSurface, which the shading reads. Traced only with spatial reuse (light_sampling 3).
//
// To be written (the user's). Until then the pixel's own reservoir is passed through, so the mode works.

[shader("raygeneration")]
void RestirSpatialRayGen()
{
    const uint2 pixel = DispatchRaysIndex().xy;

    SpatialReservoir       [pixel] = Reservoir       [pixel];
    SpatialReservoirSurface[pixel] = ReservoirSurface[pixel];
}
