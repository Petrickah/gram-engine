#include "ToneMapping.generated.hlsli"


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

float3 SetSaturation(float3 c, float s)
{
    float luma = dot(c, float3(0.2126f, 0.7152f, 0.0722f));   // Rec.709, the same weights as in AgXLook
    return max(luma + s * (c - luma), 0.0f);
}

float3 Reinhard(float3 c)
{
    return c / (1.0f + c);
}

float3 Aces(float3 c)
{
    return saturate((c * (2.51f * c + 0.03f)) / (c * (2.43f * c + 0.59f) + 0.14f));
}

// MIT License
//
// Copyright (c) 2024 Missing Deadlines (Benjamin Wrensch)
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
// SOFTWARE.

// All values used to derive this implementation are sourced from Troy’s initial AgX implementation/OCIO config file available here:
//   https://github.com/sobotka/AgX

// 0: Default, 1: Golden, 2: Punchy
#define AGX_LOOK 0

// Mean error^2: 3.6705141e-06
float3 AgXDefaultContrastApprox(float3 x)
{
    float3 x2 = x * x;
    float3 x4 = x2 * x2;
    
    return + 15.5     * x4 * x2
           - 40.14    * x4 * x
           + 31.96    * x4
           - 6.868    * x2 * x
           + 0.4298   * x2
           + 0.1191   * x
           - 0.00232;
}

float3 AgXInit(float3 val)
{
    const float3x3 agx_mat = float3x3(
      0.842479062253094, 0.0423282422610123, 0.0423756549057051,
      0.0784335999999992,  0.878468636469772,  0.0784336,
      0.0792237451477643, 0.0791661274605434, 0.879142973793104);

    const float min_ev = -12.47393f;
    const float max_ev = 4.026069f;

    // Input transform (inset)
    val = mul(val, agx_mat);

    // Log2 space encoding
    val = max(val, 1e-10f);
    val = clamp(log2(val), min_ev, max_ev);
    val = (val - min_ev) / (max_ev - min_ev);

    // Apply sigmoid function approximation
    val = AgXDefaultContrastApprox(val);

    return val;
}

float3 AgXEotf(float3 val)
{
    const float3x3 agx_mat_inv = float3x3(
      1.19687900512017, -0.0528968517574562, -0.0529716355144438,
      -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
      -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
      
    // Inverse input transform (outset)
    val = mul(val, agx_mat_inv);
    
    // sRGB IEC 61966-2-1 2.2 Exponent Reference EOTF Display
    // NOTE: We're linearizing the output here. Comment/adjust when
    // *not* using a sRGB render target
    val = max(val, 0.0f);
    val = pow(val, float3(2.2f, 2.2f, 2.2f));

    return val;
}

float3 AgXLook(float3 val)
{  
    // Default
    float3 offset = float3(0.0f, 0.0f, 0.0f);
    float3 slope  = float3(1.0f, 1.0f, 1.0f);
    float3 power  = float3(1.0f, 1.0f, 1.0f);
    float  sat = 1.0f;

#if AGX_LOOK == 1
    // Golden
    slope = float3(1.0f, 0.9f, 0.5f);
    power = float3(0.8f, 0.8f, 0.8f);
    sat = 0.8f;
#elif AGX_LOOK == 2
    // Punchy
    slope = float3(1.0f, 1.0f, 1.0f);
    power = float3(1.35, 1.35, 1.35);
    sat = 1.4f;
#endif

    // ASC CDL
    val = pow(val * slope + offset, power);

    const float3 lw = float3(0.2126f, 0.7152f, 0.0722f);
    float luma = dot(val, lw);
    return luma + sat * (val - luma);
}

float3 AgX(float3 c)
{
    float3 result = AgXInit(c);
    result = AgXLook(result); // Optional
    result = AgXEotf(result);
    return result;
}

[shader("pixel")]
float4 PSMain(in VSOutput input) : SV_TARGET
{
    float3 color = Color.Sample(ColorSampler, input.TexCoord).rgb * exp2(Params.Exposure);
    color = 0.18f * pow(max(color, 1e-10f) / 0.18f, Params.Contrast);

    // if/else on Params.Curve: 0 none (saturate), 1 Reinhard, 2 ACES, 3 AgX — RayTracingScene::ToneCurve's order
    if (Params.Curve == 0) return float4(SetSaturation(saturate(color), Params.Saturation), 1.0f);
    if (Params.Curve == 1) return float4(SetSaturation(Reinhard(color), Params.Saturation), 1.0f);
    if (Params.Curve == 2) return float4(SetSaturation(Aces(color), Params.Saturation), 1.0f);
    if (Params.Curve == 3) return float4(SetSaturation(AgX(color), Params.Saturation), 1.0f);

    return float4(color, 1.0f);   // linear: the sRGB encoding happens on display and in the capture
}