cbuffer Parameters : register(b0)
{
    float2 scale, offset;
    float black, lumaScale, neutral, chromaScale;
    float kr, kb, peakNits, depth;
    uint planar, wideGamut, transfer, correctMatrix;
};

#include "VideoCommon.hlsli"

float3 decodeYuv(float y, float2 c, float r, float b)
{
    float red = y + (2 - 2 * r) * c.y;
    float blue = y + (2 - 2 * b) * c.x;
    return float3(red, (y - r * red - b * blue) / (1 - r - b), blue);
}

float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD) : SV_Target
{
    float2 location = uv * scale + offset;
    float3 rgb = image.Sample(linearClamp, location).rgb;
    if (planar)
    {
        float2 c = uvPlane.Sample(linearClamp, location).rg;
        rgb = decodeYuv((rgb.r - black) * lumaScale, (c - neutral) * chromaScale, kr, kb);
    }
    else if (correctMatrix)
    {
        // Some drivers only accept the 709 conversion for a 2020 input.
        const float3x3 encode709 = float3x3(0.2126, 0.7152, 0.0722,
            -0.114572, -0.385428, 0.5, 0.5, -0.454153, -0.045847);
        const float3x3 decode2020 = float3x3(1, 0, 1.4746, 1, -0.164553, -0.571353, 1, 1.8814, 0);
        rgb = mul(mul(decode2020, encode709), rgb);
    }

    rgb = saturate(rgb);
    if (transfer != 0)
    {
        // Bring HLG to the same PQ reference domain before tone mapping.
        if (transfer == 2)
            rgb = pq(fromHLG(rgb));
        rgb = pow(saturate(toSDR(fromPQ(rgb))), 1.0 / 2.2);
    }
    else if (wideGamut)
        rgb = pow(saturate(mul(to709, pow(rgb, 2.2))), 1.0 / 2.2);

    if (depth > 8)
        rgb = dither(rgb, pos.xy);
    return float4(rgb, 1);
}
