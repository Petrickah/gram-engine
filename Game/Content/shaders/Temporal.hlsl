#include "Temporal.generated.hlsli"

// The temporal accumulation (Task 5.6, step 3, the user's): this frame blended with the history, reprojected through
// the motion vectors and checked against the depth. A history that fails the checks is dropped: the pixel starts over.

[shader("compute")]
[numthreads(8, 8, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint width, height;
    Result.GetDimensions(width, height);
    if (id.x >= width || id.y >= height) return;

    const float3 color  = Color .Load(int3(id.xy, 0)).rgb;
    const float4 motion = Motion.Load(int3(id.xy, 0));
    const float  depth  = Depth .Load(int3(id.xy, 0)).r;

    if (Params.Reset != 0) { Result[id.xy] = float4(color, 1.0f); return; }

    const float2 prevPixel = float2(id.xy) + 0.5f - motion.xy;
    const float2 uv        = prevPixel / float2(width, height);

    const float4 history      = History     .SampleLevel(HistorySampler,      uv, 0);
    const float  historyDepth = HistoryDepth.SampleLevel(HistoryDepthSampler, uv, 0).r;

    const bool wasInCameraFront   = motion.w > 0.5f;
    const bool wasInImageFrame    = all(uv >= 0.0f) && all(uv <= 1.0f);
    const bool wasThisActualPoint = abs(historyDepth - depth) <= Params.DepthTolerance * depth;
    const bool valid = wasInCameraFront && wasInImageFrame && wasThisActualPoint;

    float n = valid ? history.a : 0.0f;                             // Not Moving; n grows to infinity and the mean converges to a finite value.
    if (Params.Moving != 0) n = min(n, float(Params.MaxHistory));   // Something Moves; n is capped at Params.MaxHistory, the history holds a finite number of frames.

    const float weight = 1.0f / (n + 1.0f);
    Result[id.xy] = float4(lerp(history.rgb, color, weight), n + 1.0f);
}
