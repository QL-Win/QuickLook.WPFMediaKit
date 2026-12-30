// WPF consumes full-range SDR. Keep the processor's precision until this pass.
Texture2D image : register(t0);
Texture2D uvPlane : register(t1);
Texture2D<uint> ranks : register(t2);
SamplerState linearClamp : register(s0);
// ST 2084, in absolute display luminance.
float3 pq(float3 nits)
{
    float3 p = pow(saturate(nits / 10000), 2610.0 / 16384);
    return pow((3424 + 32 * 2413 * p) / (4096 + 32 * 2392 * p), 2523.0 / 32);
}

float3 fromPQ(float3 signal)
{
    float3 p = pow(saturate(signal), 32.0 / 2523);
    return 10000 * pow(max(4096 * p - 3424, 0) / (32 * (2413 - 2392 * p)), 16384.0 / 2610);
}

static const float3 luma2020 = float3(0.2627, 0.6780, 0.0593);
static const float3x3 to709 = {
    1.660491002, -0.587641139, -0.072849863,
   -0.124550475,  1.132899897, -0.008349423,
   -0.018150763, -0.100578898,  1.118729661
};

float3 fromHLG(float3 v)
{
    float3 scene = (v <= 0.5 ? 4 * v * v : exp((v - 0.55991073) / 0.17883277) + 0.28466892) / 12;
    return scene * (1000 * pow(dot(scene, luma2020), 0.2));
}

float maximum(float3 v) { return max(v.x, max(v.y, v.z)); }

// Hermite shoulder in PQ space. Use a unit slope at the knee and a flat
// endpoint at or above 4000 nits. Constrain the signalled peak to SDR white.
static const float white = 125;
float3 shoulder(float3 light)
{
    float limit = pq(white).x;
    float knee = max(0, 1.5 * limit - 0.5);
    float span = pq(max(4000, peakNits)).x - knee;
    float atPeak = (pq(peakNits).x - knee) / span;
    float endpoint = (limit - knee - span * atPeak * (1 - atPeak) * (1 - atPeak))
                   / (atPeak * atPeak * (3 - 2 * atPeak));
    float3 x = pq(light);
    float3 t = saturate((x - knee) / span);
    float3 curve = knee + span * t * (1 - t) * (1 - t) + endpoint * t * t * (3 - 2 * t);
    return x <= knee ? light : fromPQ(min(curve, limit));
}

float3 toSDR(float3 light)
{
    // BT.2100 RGB <-> LMS. Blend luminance-preserving compression with
    // per-cone compression for saturated highlights outside the target gamut.
    const float3x3 cones = float3x3(1688,2146,262, 683,2951,462, 99,309,3688) / 4096;
    const float3x3 inverseCones = float3x3(3.436606694,-2.506452119,0.069845424,
        -0.791329556,1.983600452,-0.192270896, -0.025949900,-0.098913715,1.124863614);
    float y = max(1e-6, dot(light, luma2020));
    float3 code = pq(light);
    float sat = saturate(1 + maximum(-code) / max(1e-6, maximum(code)));
    float level = y * pow(max(1, maximum(light) / y), sat);
    float3 scaled = light * (shoulder(level).x / level);
    float3 compressed = max(0, mul(inverseCones, shoulder(mul(cones, light))));
    float overflow = max(1, maximum(mul(to709, scaled)) / white);
    float3 result = mul(to709, lerp(compressed, scaled, 0.7997 * pow(overflow, -2.73)));
    return result / max(white, maximum(result));
}

float3 dither(float3 rgb, float2 pos)
{
    // Match a 10-bit post-processing target before the final 8-bit pass.
    rgb = round(rgb * 1023) / 1023;
    float threshold = ranks.Load(int3(uint2(pos) & 31, 0)) / 1024.0;
    rgb = floor(255 * rgb + threshold) / 255;
    return rgb;
}
