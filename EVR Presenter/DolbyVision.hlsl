struct Curve
{
    float4 thresholds[2];
    float4 coefficients[8];
    float4 terms[48]; // Two vectors per MMR order, three orders per piece.
};

cbuffer DolbyVisionParameters : register(b0)
{
    float2 scale, origin;
    float3 offset;
    float peakNits;
    row_major float3x3 yccToRgb, rgbToLms;
    Curve curves[3];
};

#include "VideoCommon.hlsli"

float reshape(float3 code, uint channel)
{
    float x = code[channel];
    uint piece = uint(dot(float4(x >= curves[channel].thresholds[0]), 1.0)
                    + dot(float4(x >= curves[channel].thresholds[1]), 1.0));
    float4 k = curves[channel].coefficients[piece];
    if (k.w == 0)
        return (k.z * x + k.y) * x + k.x;

    // Multiple multivariate regression uses powers of the original three
    // signals and their pairwise and triple products.
    float4 a = float4(code, code.x * code.y);
    float3 b = a.xyw * code.z;
    float4 p = a;
    float3 q = b;
    float value = k.x;
    for (uint i = 0; i < uint(k.w); ++i)
    {
        uint index = piece * 6 + i * 2;
        value += dot(p, curves[channel].terms[index]) + dot(q, curves[channel].terms[index + 1].xyz);
        p *= a;
        q *= b;
    }
    return value;
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 location = uv * scale + origin;
    float3 raw = float3(image.Sample(linearClamp, location).r, uvPlane.Sample(linearClamp, location).rg);
    float3 code = saturate(raw * (65535.0 / (1023 * 64)));
    float3 ipt = saturate(float3(reshape(code, 0), reshape(code, 1), reshape(code, 2)));
    float3 components = fromPQ(mul(yccToRgb, ipt - offset));
    // Dolby Vision uses the Hunt-Pointer-Estevez LMS transform without
    // the crosstalk in the BT.2100 ICtCp matrix.
    const float3x3 lmsTo2020 = {
         3.06441879, -2.16597676,  0.10155818,
        -0.65612108,  1.78554118, -0.12943749,
         0.01736321, -0.04725154,  1.03004253
    };
    float3 light = max(0, mul(lmsTo2020, mul(rgbToLms, components)));
    float3 rgb = pow(saturate(toSDR(light)), 1.0 / 2.2);
    return float4(dither(rgb, pos.xy), 1);
}
