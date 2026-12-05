#include "Accumulate.generated.hlsli"


struct VSInput
{
    [[vk::location(0)]] float2 Position : POSITION0;
    [[vk::location(1)]] float3 Color    : COLOR0;
    [[vk::location(2)]] float2 TexCoord : TEXCOORD0;
};

struct VSOutput
{
    [[vk::location(0)]] float4 Position : SV_POSITION;
    [[vk::location(1)]] float3 Color    : COLOR0;
    [[vk::location(2)]] float2 TexCoord : TEXCOORD0;
};

[shader("vertex")]
VSOutput VSMain(in VSInput input)
{
    VSOutput output = (VSOutput)0;
    output.Position = float4(input.Position.xy, 0.0f, 1.0f);
    output.Color    = input.Color;
    output.TexCoord = input.TexCoord;
    return output;
}

[shader("pixel")]
float4 PSMain(in VSOutput input) : SV_TARGET
{
    const float4 colorSample = Color.Sample(ColorSampler, input.TexCoord);

    // The ray tracer's Mark non-finite samples: a marked pixel replaces what was there, so it stays magenta.
    if (colorSample.a == 0.5f) return float4(colorSample.rgb, 1.0f);

    // A NaN or infinite sample would stay in the average to the end (a black pixel): dropped instead, the pixel keeping
    // what it had (blend weight 0); on the first frame there's nothing to keep, so black.
    if (!all(isfinite(colorSample.rgb))) return float4(0.0f, 0.0f, 0.0f, Params.FrameCount == 0 ? 1.0f : 0.0f);

    return float4(colorSample.rgb, 1.0f / float(Params.FrameCount + 1));
}