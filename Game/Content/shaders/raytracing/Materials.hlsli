// A surface's material at a hit: the textures (albedo, alpha, bump, normal, spec/gloss, emission; bindless, Task 5.12)
// read at the hit's UV and folded into MaterialData by MaterialAt, plus the reflectance formulas the guides and glass
// use (EnvBRDFApprox2, Schlick's Reflectance).
#pragma once

// Nvidia DLSS Ray Reconstruction BRDF
float3 EnvBRDFApprox2(float3 SpecularColor, float alpha, float NoV) 
{ 
    NoV = abs(NoV); 
    // [Ray Tracing Gems, Chapter 32]
    float4 X; 
    X.x = 1.f; 
    X.y = NoV; 
    X.z = NoV * NoV; 
    X.w = NoV * X.z; 
    float4 Y; 
    Y.x = 1.f; 
    Y.y = alpha; 
    Y.z = alpha * alpha; 
    Y.w = alpha * Y.z; 
    float2x2 M1 = float2x2(0.99044f, -1.28514f, 1.29678f, -0.755907f); 
    float3x3 M2 = float3x3(1.f, 2.92338f, 59.4188f, 20.3225f, -27.0302f, 222.592f, 121.563f, 626.13f, 316.627f); 
    float2x2 M3 = float2x2(0.0365463f, 3.32707, 9.0632f, -9.04756); 
    float3x3 M4 = float3x3(1.f, 3.59685f, -1.36772f, 9.04401f, -16.3174f, 9.22949f, 5.56589f, 19.7886f, -20.2123f); 
    float bias = dot(mul(M1, X.xy), Y.xy) * rcp(dot(mul(M2, X.xyw), Y.xyw)); 
    float scale = dot(mul(M3, X.xy), Y.xy) * rcp(dot(mul(M4, X.xzw), Y.xyw)); 
    // This is a hack for specular reflectance of 0
    bias *= saturate(SpecularColor.g * 50); 
    return mad(SpecularColor, max(0, scale), max(0, bias));
}

float Reflectance(float cosine, float refractionIndex)
{
    float r0 = (1.0f - refractionIndex) / (1.0f + refractionIndex);
    return (r0 * r0) + (1.0f - (r0 * r0)) * pow(saturate(1.0f - cosine), 5);
}

float2 TexCoordAt(in VertexData v0, in VertexData v1, in VertexData v2, float2 barycentrics)
{
    return (1.0f - barycentrics.x - barycentrics.y) * v0.Uv + barycentrics.x * v1.Uv + barycentrics.y * v2.Uv;
}

float4 SampleTexture(uint texture, float2 texCoord)     // texture: TextureIndex - 1
{
    return Textures[NonUniformResourceIndex(texture)].SampleLevel(TexturesSampler, float2(texCoord.x, 1.0f - texCoord.y), 0);
}

float3 BumpNormal(in VertexData v0, in VertexData v1, in VertexData v2, in float3 N, in float2 barycentrics, in MaterialData material)
{
    const float3 e1   = v1.Position - v0.Position, e2 = v2.Position - v0.Position;
    const float2 d1   = v1.Uv - v0.Uv,             d2 = v2.Uv - v0.Uv;
    const float  r    = 1.0f / (d1.x * d2.y - d2.x * d1.y);   // degenerated UVs: when r is infinity, use the smooth normal
    if (material.BumpTexture == 0 || !isfinite(r)) return N;  // if no texture or UVs are degenerated, use the smooth normal

    float2 texSize  = 0.0f;
    float2 texCoord = TexCoordAt(v0, v1, v2, barycentrics);
    Textures[NonUniformResourceIndex(material.BumpTexture - 1)].GetDimensions(texSize.x, texSize.y);

    const float3 dPdu = (e1 * d2.y - e2 * d1.y) * r;
    const float3 dPdv = (e2 * d1.x - e1 * d2.x) * r;
    const float  h0   =  SampleTexture(material.BumpTexture - 1, texCoord).r;
    const float  dhdu = (SampleTexture(material.BumpTexture - 1, texCoord + float2(1.0f / texSize.x, 0)).r - h0) * texSize.x;   // height per unit of u
    const float  dhdv = (SampleTexture(material.BumpTexture - 1, texCoord + float2(0, 1.0f / texSize.y)).r - h0) * texSize.y;   // height per unit of v

    const float  s      = material.BumpStrength;
    const float  A      = length(cross(dPdu, dPdv));
    const float  sgn    = dot(cross(dPdu, dPdv), N) < 0.0f ? -1.0f : 1.0f;   // mirroring UVs: the base is flipped against the normal
    const float3 bumped = normalize(N * A + sgn * s * (dhdu * cross(N, dPdv) + dhdv * cross(dPdu, N)));

    if (dot(bumped, N) <= 0) return N; // if bumped normal points under the surface, use the smooth normal
    else return bumped;
}

float3 NormalMap(in VertexData v0, in VertexData v1, in VertexData v2, in float3 N, in float2 barycentrics, in MaterialData material)
{
    const float3 e1   = v1.Position - v0.Position, e2 = v2.Position - v0.Position;
    const float2 d1   = v1.Uv - v0.Uv,             d2 = v2.Uv - v0.Uv;
    const float  r    = 1.0f / (d1.x * d2.y - d2.x * d1.y);     // degenerated UVs: when r is infinity, use the smooth normal
    if (material.NormalTexture == 0 || !isfinite(r)) return N;  // if no texture or UVs are degenerated, use the smooth normal
    
    const float3 dPdu = (e1 * d2.y - e2 * d1.y) * r;
    const float3 dPdv = (e2 * d1.x - e1 * d2.x) * r;
    const float  sgn  = dot(cross(dPdu, dPdv), N) < 0.0f ? -1.0f : 1.0f;   // mirroring UVs: the base is flipped against the normal

    const float2 texCoord  = TexCoordAt(v0, v1, v2, barycentrics);
    const float3 texSample = 2.0f * SampleTexture(material.NormalTexture - 1, texCoord).rgb - 1.0f;

    const float3 T = normalize(dPdu - N * dot(N, dPdu));
    const float3 B = sgn * cross(N, T);
    const float3 n = normalize(texSample.x * T + texSample.y * B + texSample.z * N);
    if (dot(n, N) <= 0) return N;
    else return n;
}

// The hit's material with its textures at the hit's UV (Task 5.12): the albedo times map_Kd; a spec/gloss map
// (map_Ks: rgb the specular colour F0, alpha a glossiness) sets the roughness and, where F0 is a metal's (over
// 0.04, fully metal from 0.5), the metallic share and the metal's colour.
MaterialData MaterialAt(in HitRecord hit)
{
    MaterialData mat = Materials[hit.MaterialIndex];
    if (mat.AlbedoTexture   != 0) mat.Albedo   *= SampleTexture(mat.AlbedoTexture   - 1, hit.TexCoord).rgb;
    if (mat.EmissionTexture != 0) mat.Emission += SampleTexture(mat.EmissionTexture - 1, hit.TexCoord).rgb * mat.EmissionStrength;
    if (mat.SpecularTexture != 0) {
        const float4 spec = SampleTexture(mat.SpecularTexture - 1, hit.TexCoord);
        const float  f0   = max(spec.r, max(spec.g, spec.b));           // 1. f0 is the maximum channel value of the specular value
        if (mat.SpecularGloss == 1)                                     // 2. Roughness; using specular gloss
            mat.Roughness = 1.0f - spec.a;                              // the roughness is the complement of the gloss (specular alpha channel)
        if (f0 > 0.04f) {                                               // 3. Metallic; f0 is the maximum specular channel over 0.04f
            mat.Metallic = saturate((f0 - 0.04f) / (0.5f - 0.04f));     // the metallic value is linearly saturated by f0
            mat.Albedo   = lerp(mat.Albedo, spec.rgb, mat.Metallic);    // the albedo color is linearly interpolated between
                                                                        // the original and specular color by the metallic value
        }
    }
    return mat;
}

