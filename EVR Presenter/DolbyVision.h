#pragma once

#include <algorithm>
#include <cmath>
#include "VideoSample.h"

// Constant buffer for DolbyVision.hlsl. Each row occupies one float4.
struct DolbyVisionParameters
{
    float scale[2], origin[2];
    float offset[3], peakNits;
    float yccToRgb[3][4], rgbToLms[3][4];
    struct Curve
    {
        float thresholds[8];
        float coefficients[8][4];
        float terms[8][3][2][4];
    } curves[3];

    static float Peak(const VideoSample::DolbyVision& data)
    {
        for (const auto& ext : data.extensions)
        {
            if (ext.level != 6) continue;
            const auto& light = ext.level6;
            if (light.maxCLL > 10) return float(light.maxCLL);
            if (light.maximum > 10) return float(light.maximum);
        }
        if (!data.maxPQ || data.maxPQ > 4095) return 10000.f;
        const double p = std::pow(data.maxPQ / 4095., 32. / 2523);
        const double ratio = std::max(0., 4096 * p - 3424) / (32 * (2413 - 2392 * p));
        const double nits = 10000 * std::pow(ratio, 16384. / 2610);
        return nits > 10 ? float(nits) : 10000.f;
    }

    bool Set(const VideoSample::DolbyVision& data)
    {
        // Profile 5 uses full-range IPT. Keep HDR10/HLG-compatible base
        // layers on the normal path regardless of their extension metadata.
        if (data.rpuType != 2 || data.profile != 0 || data.fullRange != 1 || data.baseDepth != 10 ||
            data.log2Denom > 32 || !data.disableResidual)
            return false;

        *this = {};
        const float unit = std::ldexp(1.f, -int(data.log2Denom));
        for (int c = 0; c < 3; ++c)
        {
            const auto& src = data.curves[c];
            auto& dst = curves[c];
            if (src.count < 2 || src.count > 9 || src.pivots[src.count - 1] > 1023)
                return false;
            // Only internal pivots select a new piece. Unused thresholds
            // stay above every possible normalized code, including white.
            std::fill_n(dst.thresholds, 8, 2.f);
            for (int i = 0; i < src.count - 1; ++i)
            {
                if (src.pivots[i] >= src.pivots[i + 1]) return false;
                if (i) dst.thresholds[i - 1] = src.pivots[i] / 1023.f;
                auto& coeff = dst.coefficients[i];
                if (src.method[i] == 0)
                {
                    if (src.polyOrder[i] < 1 || src.polyOrder[i] > 2) return false;
                    for (int j = 0; j <= src.polyOrder[i]; ++j)
                        coeff[j] = float(src.polynomial[i][j]) * unit;
                }
                else if (src.method[i] == 1)
                {
                    const int order = src.mmrOrder[i];
                    if (order < 1 || order > 3) return false;
                    coeff[0] = float(src.constant[i]) * unit;
                    coeff[3] = float(order);
                    for (int j = 0; j < order; ++j)
                        for (int k = 0; k < 7; ++k)
                            dst.terms[i][j][k / 4][k % 4] = float(src.mmr[i][j][k]) * unit;
                }
                else return false;
            }
            if (!(data.offset[c] >= 0 && data.offset[c] <= 1)) return false;
            offset[c] = float(data.offset[c]);
            if (!data.yccToRgb[c][0] || !data.rgbToLms[c][c]) return false;
            for (int j = 0; j < 3; ++j)
            {
                if (!(std::abs(data.yccToRgb[c][j]) <= 4 && std::abs(data.rgbToLms[c][j]) <= 2))
                    return false;
                yccToRgb[c][j] = float(data.yccToRgb[c][j]);
                rgbToLms[c][j] = float(data.rgbToLms[c][j]);
            }
        }
        peakNits = std::min(10000.f, std::max(126.f, Peak(data)));
        return true;
    }
};
static_assert(sizeof(DolbyVisionParameters) == 2912, "DolbyVision.hlsl constant buffer layout");
