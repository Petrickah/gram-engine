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

    // The 4 history pixels around prevPixel, each kept only if it's the same surface (its depth), weighted bilinearly.
    const float2 pos  = prevPixel - 0.5f;      // pixel centres at whole numbers
    const int2   base = int2(floor(pos));
    const float2 f    = pos - float2(base);    // how far towards the right and lower neighbours

    float4 history = 0.0f;
    float  weights = 0.0f;
    if (Params.NearestHistory != 0)
    {
        // One pixel, the nearest to the point's last place: its noise stays its own, not blended with its neighbours'.
        const int2 p = int2(floor(prevPixel));
        if (all(p >= 0) && p.x < int(width) && p.y < int(height))
        {
            const float historyDepth = HistoryDepth.Load(int3(p, 0)).r;
            if (abs(historyDepth - depth) <= Params.DepthTolerance * depth)
            {
                history = History.Load(int3(p, 0));
                weights = 1.0f;
            }
        }
    }
    else
    {
        for (int i = 0; i < 4; i++)
        {
            const int2 offset = int2(i & 1, i >> 1);   // (0,0) (1,0) (0,1) (1,1)
            const int2 p      = base + offset;
            if (any(p < 0) || p.x >= int(width) || p.y >= int(height)) continue;   // outside the image

            const float historyDepth = HistoryDepth.Load(int3(p, 0)).r;
            if (abs(historyDepth - depth) > Params.DepthTolerance * depth) continue;   // another surface

            const float w = (offset.x == 1 ? f.x : 1.0f - f.x) * (offset.y == 1 ? f.y : 1.0f - f.y);
            history += History.Load(int3(p, 0)) * w;
            weights += w;
        }
    }

    const bool valid = motion.w > 0.5f && weights > 0.01f;
    if (valid) history /= weights;   // the kept neighbours' average: their weights summed to less than 1

    // In motion, the history kept within the colours this frame has around the pixel (TAA's neighbourhood clamp): what the
    // history holds and this frame no longer shows (a blurred edge dragged along by another surface's motion) goes at once.
    if (valid && Params.Moving != 0 && Params.ClampMargin >= 0.0f)
    {
        float3 lo = color;
        float3 hi = color;
        for (int y = -1; y <= 1; y++)
        {
            for (int x = -1; x <= 1; x++)
            {
                const int2   q = clamp(int2(id.xy) + int2(x, y), int2(0, 0), int2(width, height) - 1);
                const float3 c = Color.Load(int3(q, 0)).rgb;
                lo = min(lo, c);
                hi = max(hi, c);
            }
        }

        const float3 margin = Params.ClampMargin * hi;   // OIDN's small frame-to-frame blotches stay inside, a dragged edge doesn't
        history.rgb = clamp(history.rgb, lo - margin, hi + margin);
    }

    float n = valid ? history.a : 0.0f;                             // Not Moving; n grows to infinity and the mean converges to a finite value.
    if (Params.Moving != 0) n = min(n, float(Params.MaxHistory));   // Something Moves; n is capped at Params.MaxHistory, the history holds a finite number of frames.

    const float weight = 1.0f / (n + 1.0f);
    Result[id.xy] = float4(lerp(history.rgb, color, weight), n + 1.0f);
}
