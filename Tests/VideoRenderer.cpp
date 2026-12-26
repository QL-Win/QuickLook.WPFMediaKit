// Run in a VS x64 Native Tools prompt from the repository root after a Release build:
// cl /nologo /EHsc /MT /std:c++14 Tests\VideoRenderer.cpp "EVR Presenter\Release\x64\D3D11Presenter.obj" /link ole32.lib strmiids.lib d3d9.lib user32.lib
// VideoRenderer.exe           (metadata and allocator tests)
// VideoRenderer.exe --gpu     (also check NV12 and P010 levels on a D3D11 adapter)
#define NOMINMAX
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include "../EVR Presenter/EVRPresenter.h"
#include "../EVR Presenter/D3D11Presenter.h"
#include "../EVR Presenter/VideoSample.h"

using Microsoft::WRL::ComPtr;

static void Require(bool value, int line)
{
    if (!value)
    {
        fprintf(stderr, "VideoRenderer.cpp:%d failed\n", line);
        exit(1);
    }
}
#define EXPECT(value) Require((value), __LINE__)

static void Check(HRESULT hr)
{
    if (FAILED(hr))
    {
        fprintf(stderr, "HRESULT 0x%08lX\n", hr);
        exit(1);
    }
}

static DWORD ColorFlags(UINT range, UINT matrix, UINT transfer = DXVA2_VideoTransFunc_709)
{
    DXVA2_ExtendedFormat signal = {};
    signal.SampleFormat = AMCONTROL_USED | AMCONTROL_COLORINFO_PRESENT;
    signal.NominalRange = range;
    signal.VideoTransferMatrix = matrix;
    signal.VideoTransferFunction = transfer;
    return signal.value;
}

static void TestMetadata()
{
    const VideoColor sd(0, 1024, 576, true);
    EXPECT(sd.Is601() && !sd.Full());
    EXPECT(sd.info.VideoChromaSubsampling == DXVA2_VideoChromaSubsampling_MPEG2);
    EXPECT(!VideoColor(0, 1025, 576, true).Is601());
    EXPECT(!VideoColor(0, 720, 577, true).Is601());

    const VideoColor full(ColorFlags(DXVA2_NominalRange_0_255, DXVA2_VideoTransferMatrix_BT601), 1920, 1080, false);
    EXPECT(full.InputSpace(false) == DXGI_COLOR_SPACE_YCBCR_FULL_G22_LEFT_P601);
    EXPECT(!full.info.VideoChromaSubsampling);
    const VideoColor pq(ColorFlags(2, MFVideoTransferMatrix_BT2020_10, MFVideoTransFunc_2084), 3840, 2160, true);
    EXPECT(pq.Is2020() && pq.PQ() && !pq.HLG());
    EXPECT(pq.InputSpace(true) == DXGI_COLOR_SPACE_YCBCR_STUDIO_G2084_LEFT_P2020);
    EXPECT(VideoColor(ColorFlags(2, 4, MFVideoTransFunc_HLG), 1920, 1080, true).HLG());

    VIDEOINFOHEADER2 header = {};
    header.bmiHeader.biWidth = 1920;
    header.bmiHeader.biHeight = 1088;
    header.rcSource = { 0, 0, 1920, 1080 };
    AM_MEDIA_TYPE mt = {};
    mt.majortype = MEDIATYPE_Video;
    mt.subtype = MEDIASUBTYPE_P010;
    mt.formattype = FORMAT_VideoInfo2;
    mt.pbFormat = reinterpret_cast<BYTE*>(&header);
    mt.cbFormat = sizeof(header);
    VideoFormat format;
    Check(format.Parse(mt));
    EXPECT(format.Pitch() == 3840 && format.Size() == 1920 * 1088 * 3);
    EXPECT(format.displayWidth == 1920 && format.displayHeight == 1080);
    header.rcSource.right++;
    EXPECT(FAILED(format.Parse(mt)));
    mt.cbFormat--;
    EXPECT(FAILED(format.Parse(mt)));
}

static ComPtr<IMemAllocator> MakeAllocator(LONG bytes)
{
    ComPtr<IMemAllocator> pool;
    Check(CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pool)));
    auto allocator = Microsoft::WRL::Make<VideoSample::Allocator>(pool.Get());
    ALLOCATOR_PROPERTIES requested = { 1, bytes, 1, 0 }, actual;
    Check(allocator->SetProperties(&requested, &actual));
    Check(allocator->Commit());
    return allocator;
}

static void TestSideData()
{
    auto allocator = MakeAllocator(512);
    const GUID id = __uuidof(VideoSample::LightLevel);
    for (int i = 0; i < 2; ++i)
    {
        ComPtr<IMediaSample> sample;
        Check(allocator->GetBuffer(&sample, nullptr, nullptr, AM_GBF_NOWAIT));
        ComPtr<IMediaSideData> metadata;
        Check(sample.As(&metadata));
        const BYTE* bytes;
        size_t size;
        EXPECT(FAILED(metadata->GetSideData(id, &bytes, &size)));
        VideoSample::LightLevel value = { 1600, 450 };
        Check(metadata->SetSideData(id, reinterpret_cast<BYTE*>(&value), sizeof(value)));
        value.maxCLL = 0;
        Check(metadata->GetSideData(id, &bytes, &size));
        EXPECT(size == sizeof(value) && reinterpret_cast<const VideoSample::LightLevel*>(bytes)->maxCLL == 1600);
    }
    Check(allocator->Decommit());
}

static void TestLevels(bool deep, bool full, UINT transfer = DXVA2_VideoTransFunc_709, UINT maxCLL = 0)
{
    VideoFormat video;
    video.format = deep ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
    video.width = video.displayWidth = 640;
    video.height = video.displayHeight = 360;
    video.source = { 0, 0, 640, 360 };
    video.flags = ColorFlags(full ? DXVA2_NominalRange_0_255 : DXVA2_NominalRange_16_235, DXVA2_VideoTransferMatrix_BT709);
    const bool pq = transfer == MFVideoTransFunc_2084;
    const bool hlg = transfer == MFVideoTransFunc_HLG;
    if (pq || hlg)
        video.flags = ColorFlags(DXVA2_NominalRange_16_235, MFVideoTransferMatrix_BT2020_10, transfer);
    D3D11Presenter presenter;
    D3D11Presenter::DitherMatrix ranks;
    for (UINT i = 0; i < ranks.size(); ++i) ranks[i] = USHORT(i);
    Check(presenter.Initialize(video, nullptr, nullptr, ranks));
    auto allocator = MakeAllocator(video.Size());
    ComPtr<IMediaSample> sample;
    Check(allocator->GetBuffer(&sample, nullptr, nullptr, 0));
    BYTE* p;
    Check(sample->GetPointer(&p));
    if (maxCLL)
    {
        ComPtr<IMediaSideData> metadata;
        Check(sample.As(&metadata));
        VideoSample::LightLevel level = { maxCLL, 250 };
        Check(metadata->SetSideData(__uuidof(VideoSample::LightLevel),
            reinterpret_cast<const BYTE*>(&level), sizeof(level)));
    }
    // Limited-range PQ codes for 1000, 2000, 4000 and 10000 nits.
    const UINT highlights[] = { 723, 789, 855, 940 };
    for (UINT i = 0; i < video.width * video.height * 3 / 2; ++i)
    {
        const UINT x = i % video.width;
        UINT code = pq ? highlights[x / 160] : (x < 320 ? 64 : 940);
        if (i >= video.width * video.height) code = 512;
        if (deep) *p++ = BYTE(code << 6);
        *p++ = BYTE(code >> 2);
    }
    Check(sample->SetActualDataLength(video.Size() - 1));
    EXPECT(FAILED(presenter.Render(sample.Get())));
    Check(sample->SetActualDataLength(video.Size()));
    Check(presenter.Render(sample.Get()));

    ComPtr<IDirect3DDevice9> device;
    ComPtr<IDirect3DSurface9> readback;
    Check(presenter.Surface()->GetDevice(&device));
    Check(device->CreateOffscreenPlainSurface(640, 360, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &readback, nullptr));
    Check(device->GetRenderTargetData(presenter.Surface(), readback.Get()));
    D3DLOCKED_RECT rect;
    Check(readback->LockRect(&rect, nullptr, D3DLOCK_READONLY));
    const BYTE* row = static_cast<const BYTE*>(rect.pBits) + rect.Pitch * 120;
    printf("%s %s transfer=%u MaxCLL=%u: BGR (%u,%u,%u) (%u,%u,%u)\n",
        deep ? "P010" : "NV12", full ? "full" : "limited", transfer, maxCLL,
        row[400], row[401], row[402], row[2000], row[2001], row[2002]);
    for (int channel = 0; channel < 3; ++channel)
    {
        if (pq)
        {
            // Average one dither tile. Individual 8-bit samples near white
            // can be identical even when the steps have different means.
            auto sum = [&](int x)
            {
                int value = 0;
                for (int y = 0; y < 32; ++y)
                    for (int i = 0; i < 32; ++i)
                        value += row[y * rect.Pitch + 4 * (x + i) + channel];
                return value;
            };
            if (!channel)
                printf("PQ means: %.2f %.2f %.2f %.2f\n", sum(80) / 1024., sum(240) / 1024.,
                    sum(400) / 1024., sum(560) / 1024.);
            if (maxCLL == 1000)
                EXPECT(sum(80) >= 253 * 1024);
            else
            {
                EXPECT(sum(80) < sum(240));
                EXPECT(sum(240) < sum(400));
                EXPECT(sum(400) < sum(560));
            }
            continue;
        }
        if (hlg)
            EXPECT(abs(int(row[4 * 500 + channel]) - row[4 * 500 + 1]) <= 1);
        EXPECT(abs(int(row[4 * 100 + channel]) - (full ? 16 : 0)) <= 3);
        EXPECT(abs(int(row[4 * 500 + channel]) - (full ? 235 : 255)) <= 3);
    }
    Check(readback->UnlockRect());
    sample.Reset();
    Check(allocator->Decommit());
}

int main(int argc, char** argv)
{
    Check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    TestMetadata();
    TestSideData();
    if (argc == 2 && !strcmp(argv[1], "--gpu"))
    {
        TestLevels(true, false, MFVideoTransFunc_2084);
        TestLevels(true, false, MFVideoTransFunc_2084, 1000);
        TestLevels(true, false, MFVideoTransFunc_HLG);
        for (bool deep : {false, true})
            for (bool full : {false, true})
                TestLevels(deep, full);
    }
    CoUninitialize();
    puts("Video renderer checks passed");
}
