#pragma once

#include <d3d11_1.h>
#include <dxva2api.h>
#include <mfobjects.h>

// Resolve the decoder's VIDEOINFOHEADER2 metadata before choosing the processor.
// Width and height are the visible picture, not the decoder's padded surface.
struct VideoColor
{
    DXVA2_ExtendedFormat info = {};

    VideoColor(DWORD flags, UINT width, UINT height, bool is420)
    {
        if (flags & AMCONTROL_COLORINFO_PRESENT)
            info.value = flags;
        info.SampleFormat = 0;
        if (!is420)
            info.VideoChromaSubsampling = DXVA2_VideoChromaSubsampling_Unknown;
        else if (!info.VideoChromaSubsampling)
            info.VideoChromaSubsampling = DXVA2_VideoChromaSubsampling_MPEG2;
        if (!info.NominalRange)
            info.NominalRange = DXVA2_NominalRange_16_235;
        if (!info.VideoTransferMatrix)
            info.VideoTransferMatrix = width <= 1024 && height <= 576
                ? DXVA2_VideoTransferMatrix_BT601 : DXVA2_VideoTransferMatrix_BT709;
        if (!info.VideoLighting)
            info.VideoLighting = DXVA2_VideoLighting_dim;
        if (!info.VideoPrimaries)
            info.VideoPrimaries = DXVA2_VideoPrimaries_BT709;
        if (!info.VideoTransferFunction)
            info.VideoTransferFunction = DXVA2_VideoTransFunc_709;
    }

    bool Full() const { return info.NominalRange == DXVA2_NominalRange_0_255; }
    bool Is601() const
    {
        // LAV also uses matrix code 6 for FCC.
        return info.VideoTransferMatrix == DXVA2_VideoTransferMatrix_BT601 || info.VideoTransferMatrix == 6;
    }
    bool Is2020() const
    {
        return info.VideoTransferMatrix == MFVideoTransferMatrix_BT2020_10 ||
               info.VideoTransferMatrix == MFVideoTransferMatrix_BT2020_12;
    }
    bool PQ() const { return info.VideoTransferFunction == MFVideoTransFunc_2084; }
    bool HLG() const { return info.VideoTransferFunction == MFVideoTransFunc_HLG; }

    DXGI_COLOR_SPACE_TYPE InputSpace(bool usePQ) const
    {
        if (usePQ)
            return info.VideoChromaSubsampling == DXVA2_VideoChromaSubsampling_Cosited
                ? DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_TOPLEFT_P2020
                : DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020;
        if (Is601())
            return Full() ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P601;
        if (!Full() && info.VideoTransferFunction == DXVA2_VideoTransFunc_sRGB)
            return DXGI_COLOR_SPACE_YCBCR_STUDIO_G24_LEFT_P709;
        return Full() ? DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P709 : DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    }
};
