#define NOMINMAX
#include <algorithm>
#include "EVRPresenter.h"
#include "D3D11Presenter.h"
#include "VideoSample.h"
#include "DolbyVision.h"
#include "VideoVertex.inc"
#include "VideoPixel.inc"
#include "DolbyVision.inc"

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

#define TRY_HR(call) do { const HRESULT status = (call); if (FAILED(status)) return status; } while (false)

HRESULT VideoFormat::Parse(const AM_MEDIA_TYPE& type)
{
    if (type.majortype != MEDIATYPE_Video || !type.pbFormat)
        return VFW_E_TYPE_NOT_ACCEPTED;

    if (type.subtype == MEDIASUBTYPE_NV12)
        format = DXGI_FORMAT_NV12;
    else if (type.subtype == MEDIASUBTYPE_P010)
        format = DXGI_FORMAT_P010;
    else if (type.subtype == MEDIASUBTYPE_P016)
        format = DXGI_FORMAT_P016;
    else if (type.subtype == MEDIASUBTYPE_YUY2)
        format = DXGI_FORMAT_YUY2;
    else if (type.subtype == MEDIASUBTYPE_RGB32 || type.subtype == MEDIASUBTYPE_ARGB32)
        format = DXGI_FORMAT_B8G8R8A8_UNORM;
    else
        return VFW_E_TYPE_NOT_ACCEPTED;

    const BITMAPINFOHEADER* bitmap;
    DWORD aspectX = 0, aspectY = 0;
    if (type.formattype == FORMAT_VideoInfo2 && type.cbFormat >= sizeof(VIDEOINFOHEADER2))
    {
        const auto& header = *reinterpret_cast<const VIDEOINFOHEADER2*>(type.pbFormat);
        bitmap = &header.bmiHeader;
        flags = header.dwControlFlags;
        source = header.rcSource;
        aspectX = header.dwPictAspectRatioX;
        aspectY = header.dwPictAspectRatioY;
        if (header.dwInterlaceFlags & AMINTERLACE_IsInterlaced)
            scan = (header.dwInterlaceFlags & AMINTERLACE_Field1First)
                ? D3D11_VIDEO_FRAME_FORMAT_INTERLACED_TOP_FIELD_FIRST
                : D3D11_VIDEO_FRAME_FORMAT_INTERLACED_BOTTOM_FIELD_FIRST;
    }
    else if (type.formattype == FORMAT_VideoInfo && type.cbFormat >= sizeof(VIDEOINFOHEADER))
    {
        const auto& header = *reinterpret_cast<const VIDEOINFOHEADER*>(type.pbFormat);
        bitmap = &header.bmiHeader;
        source = header.rcSource;
    }
    else
        return VFW_E_TYPE_NOT_ACCEPTED;

    const int maximum = D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION;
    if (bitmap->biWidth <= 0 || bitmap->biWidth > maximum || !bitmap->biHeight ||
        bitmap->biHeight < -maximum || bitmap->biHeight > maximum ||
        (!IsRGB() && (bitmap->biWidth & 1)) || (Is420() && (bitmap->biHeight & 1)))
        return VFW_E_TYPE_NOT_ACCEPTED;

    width = bitmap->biWidth;
    height = abs(bitmap->biHeight);
    bottomUp = IsRGB() && bitmap->biHeight > 0;
    if (IsRectEmpty(&source))
        SetRect(&source, 0, 0, width, height);
    if (source.left < 0 || source.top < 0 || source.right > (LONG)width || source.bottom > (LONG)height)
        return VFW_E_TYPE_NOT_ACCEPTED;

    displayWidth = source.right - source.left;
    displayHeight = source.bottom - source.top;
    if (aspectX && aspectY)
    {
        const double ratio = double(aspectX) / aspectY;
        const double w = displayHeight * ratio;
        const double h = displayWidth / ratio;
        if (w > maximum || h > maximum)
            return VFW_E_TYPE_NOT_ACCEPTED;
        displayWidth = std::max(displayWidth, UINT(w + 0.5));
        displayHeight = std::max(displayHeight, UINT(h + 0.5));
    }
    return S_OK;
}

HRESULT D3D11Presenter::Initialize(const VideoFormat& format, ID3D11Device* decoder,
    const D3D11Presenter* previous, const DitherMatrix& ranks)
{
    video = format;
    if (!decoder && previous)
        decoder = previous->device.Get();
    if (decoder)
    {
        device = decoder;
        device->GetImmediateContext(&context);
    }
    else
    {
        TRY_HR(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
            D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
            nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context));
    }

    TRY_HR(device.As(&dxgi));
    frameReady.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!frameReady.IsValid()) return HRESULT_FROM_WIN32(GetLastError());

    if (previous && previous->device.Get() == device.Get() &&
        previous->video.displayWidth == video.displayWidth && previous->video.displayHeight == video.displayHeight)
    {
        shared = previous->shared;
        texture9 = previous->texture9;
        surface = previous->surface;
    }
    else
    {
        TRY_HR(CreateSurface());
    }
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = video.width;
    desc.Height = video.height;
    desc.Format = video.format;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    const VideoColor color(video.IsRGB() ? 0 : video.flags, video.source.right - video.source.left,
        video.source.bottom - video.source.top, video.Is420());
    if (video.IsRGB())
    {
        // Native RGB already has display levels. Avoid a round trip through YUV.
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        TRY_HR(device->CreateTexture2D(&desc, nullptr, &standard.input));
        TRY_HR(device->CreateShaderResourceView(standard.input.Get(), nullptr, &standard.picture));
        return CreateShaders(color, ranks);
    }

    const bool deep = video.format == DXGI_FORMAT_P010 || video.format == DXGI_FORMAT_P016;
    const bool canSamplePlanes = video.Is420() && video.scan == D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    // The processor's BT.709 intermediate can tint neutral HLG pixels before
    // matrix correction. Decode the original YUV planes directly when possible.
    const bool sampleHLG = color.HLG() && canSamplePlanes;
    HRESULT hr = E_FAIL;
    if (!sampleHLG && SUCCEEDED(device.As(&videoDevice)) && SUCCEEDED(context.As(&videoContext)))
    {
        // A shader-resource-only texture cannot be a video processor input.
        TRY_HR(device->CreateTexture2D(&desc, nullptr, &standard.input));
        if (deep)
            hr = CreateProcessor(color, DXGI_FORMAT_R10G10B10A2_UNORM);
        if (FAILED(hr))
            hr = CreateProcessor(color, DXGI_FORMAT_B8G8R8A8_UNORM);
    }
    if (FAILED(hr))
    {
        processor.Reset();
        if (!canSamplePlanes)
            return hr;

        TRY_HR(CreatePlanes(standard));
        highPrecision = deep;
    }

    // Dolby Vision is signalled on individual samples, after format negotiation.
    return (standard.picture || video.format == DXGI_FORMAT_P010) ? CreateShaders(color, ranks) : S_OK;
}

HRESULT D3D11Presenter::CreatePlanes(RenderPath& path)
{
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = video.width;
    desc.Height = video.height;
    desc.Format = video.format;
    desc.ArraySize = desc.MipLevels = desc.SampleDesc.Count = 1;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    TRY_HR(device->CreateTexture2D(&desc, nullptr, path.input.ReleaseAndGetAddressOf()));
    D3D11_SHADER_RESOURCE_VIEW_DESC plane = {};
    plane.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    plane.Texture2D.MipLevels = 1;
    const bool deep = video.format != DXGI_FORMAT_NV12;
    plane.Format = deep ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    TRY_HR(device->CreateShaderResourceView(path.input.Get(), &plane, path.picture.ReleaseAndGetAddressOf()));
    plane.Format = deep ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    return device->CreateShaderResourceView(path.input.Get(), &plane, path.chroma.ReleaseAndGetAddressOf());
}

HRESULT D3D11Presenter::CreateSurface()
{
    // The WPF surface and the decoder may be on a hybrid GPU system. Match
    // adapters by LUID instead of assuming that the two APIs enumerate alike.
    Ptr<IDXGIAdapter> adapter;
    DXGI_ADAPTER_DESC desc;
    TRY_HR(dxgi->GetAdapter(&adapter));
    TRY_HR(adapter->GetDesc(&desc));

    Ptr<IDirect3D9Ex> d3d;
    TRY_HR(Direct3DCreate9Ex(D3D_SDK_VERSION, &d3d));
    UINT index = 0;
    for (;; ++index)
    {
        if (index == d3d->GetAdapterCount())
            return D3DERR_NOTAVAILABLE;
        LUID id;
        if (SUCCEEDED(d3d->GetAdapterLUID(index, &id)) &&
            id.HighPart == desc.AdapterLuid.HighPart && id.LowPart == desc.AdapterLuid.LowPart)
            break;
    }

    D3DPRESENT_PARAMETERS pp = {};
    pp.BackBufferWidth = pp.BackBufferHeight = 1;
    pp.hDeviceWindow = GetDesktopWindow();
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.Windowed = TRUE;
    Ptr<IDirect3DDevice9Ex> bridge;
    TRY_HR(d3d->CreateDeviceEx(index, D3DDEVTYPE_HAL, pp.hDeviceWindow,
        D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_MULTITHREADED |
        D3DCREATE_FPU_PRESERVE | D3DCREATE_NOWINDOWCHANGES, &pp, nullptr, &bridge));

    HANDLE handle = nullptr;
    TRY_HR(bridge->CreateTexture(video.displayWidth, video.displayHeight, 1,
        D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &texture9, &handle));
    TRY_HR(texture9->GetSurfaceLevel(0, &surface));
    return device->OpenSharedResource(handle, IID_PPV_ARGS(&shared));
}

HRESULT D3D11Presenter::CreateProcessor(const VideoColor& color, DXGI_FORMAT output)
{
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc = {};
    desc.InputFrameFormat = video.scan;
    desc.InputWidth = video.width;
    desc.InputHeight = video.height;
    desc.OutputWidth = video.displayWidth;
    desc.OutputHeight = video.displayHeight;
    desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    TRY_HR(videoDevice->CreateVideoProcessorEnumerator(&desc, capabilities.ReleaseAndGetAddressOf()));

    UINT flags = 0;
    TRY_HR(capabilities->CheckVideoProcessorFormat(video.format, &flags));
    if (!(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT))
        return E_FAIL;
    TRY_HR(capabilities->CheckVideoProcessorFormat(output, &flags));
    if (!(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
        return E_FAIL;

    Ptr<ID3D11VideoProcessorEnumerator1> formats;
    Ptr<ID3D11VideoContext1> spaces;
    const bool modern = SUCCEEDED(capabilities.As(&formats)) && SUCCEEDED(videoContext.As(&spaces));
    pqConversion = false;
    auto supported = [&](bool pq)
    {
        BOOL available = FALSE;
        return SUCCEEDED(formats->CheckVideoProcessorFormatConversion(video.format, color.InputSpace(pq),
            output, pq ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709,
            &available)) && available;
    };
    if (modern)
    {
        pqConversion = color.PQ() && color.Is2020() && !color.Full() && supported(true);
        if (!pqConversion && !supported(false))
            return E_FAIL;
    }

    TRY_HR(videoDevice->CreateVideoProcessor(capabilities.Get(), 0, processor.ReleaseAndGetAddressOf()));
    auto vp = processor.Get();
    videoContext->VideoProcessorSetStreamOutputRate(vp, 0, D3D11_VIDEO_PROCESSOR_OUTPUT_RATE_NORMAL, TRUE, nullptr);
    videoContext->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
    const D3D11_VIDEO_COLOR black = { 0, 0, 0, 1 };
    videoContext->VideoProcessorSetOutputBackgroundColor(vp, FALSE, &black);
    if (modern)
    {
        spaces->VideoProcessorSetStreamColorSpace1(vp, 0, color.InputSpace(pqConversion));
        spaces->VideoProcessorSetOutputColorSpace1(vp,
            pqConversion ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    }
    else
    {
        D3D11_VIDEO_PROCESSOR_COLOR_SPACE cs = {};
        cs.YCbCr_Matrix = !color.Is601();
        cs.Nominal_Range = color.Full() ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                      : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        videoContext->VideoProcessorSetStreamColorSpace(vp, 0, &cs);
        videoContext->VideoProcessorSetOutputColorSpace(vp, &cs);
    }

    videoContext->VideoProcessorSetOutputTargetRect(vp, FALSE, nullptr);
    videoContext->VideoProcessorSetStreamRotation(vp, 0, FALSE, D3D11_VIDEO_PROCESSOR_ROTATION_IDENTITY);
    videoContext->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &video.source);
    RECT destination = { 0, 0, LONG(video.displayWidth), LONG(video.displayHeight) };
    videoContext->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &destination);
    videoContext->VideoProcessorSetStreamFrameFormat(vp, 0, video.scan);

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC in = {};
    in.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    TRY_HR(videoDevice->CreateVideoProcessorInputView(standard.input.Get(), capabilities.Get(), &in,
        inputView.ReleaseAndGetAddressOf()));

    highPrecision = output == DXGI_FORMAT_R10G10B10A2_UNORM;
    Ptr<ID3D11Texture2D> result = shared;
    standard.picture.Reset();
    if (highPrecision || color.PQ() || color.HLG() || color.info.VideoPrimaries == MFVideoPrimaries_BT2020)
    {
        D3D11_TEXTURE2D_DESC texture = {};
        texture.Width = video.displayWidth;
        texture.Height = video.displayHeight;
        texture.ArraySize = texture.MipLevels = texture.SampleDesc.Count = 1;
        texture.Format = output;
        texture.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        TRY_HR(device->CreateTexture2D(&texture, nullptr, result.ReleaseAndGetAddressOf()));
        TRY_HR(device->CreateShaderResourceView(result.Get(), nullptr, &standard.picture));
    }

    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out = {};
    out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    return videoDevice->CreateVideoProcessorOutputView(result.Get(), capabilities.Get(), &out, &outputView);
}

HRESULT D3D11Presenter::CreateShaders(const VideoColor& color, const DitherMatrix& ranks)
{
    TRY_HR(device->CreateRenderTargetView(shared.Get(), nullptr, &target));
    TRY_HR(device->CreateVertexShader(g_videoVertex, sizeof(g_videoVertex), nullptr, &vertex));
    TRY_HR(device->CreatePixelShader(g_videoPixel, sizeof(g_videoPixel), nullptr, &standard.pixel));

    if (highPrecision || video.format == DXGI_FORMAT_P010)
    {
        D3D11_TEXTURE2D_DESC tile = {};
        tile.Width = tile.Height = 32;
        tile.ArraySize = tile.MipLevels = tile.SampleDesc.Count = 1;
        tile.Format = DXGI_FORMAT_R16_UINT;
        tile.Usage = D3D11_USAGE_IMMUTABLE;
        tile.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA data = { ranks.data(), 32 * sizeof(USHORT) };
        Ptr<ID3D11Texture2D> matrix;
        TRY_HR(device->CreateTexture2D(&tile, &data, &matrix));
        TRY_HR(device->CreateShaderResourceView(matrix.Get(), nullptr, &dither));
    }

    D3D11_SAMPLER_DESC sampling = {};
    sampling.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampling.AddressU = sampling.AddressV = sampling.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampling.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampling.MaxLOD = D3D11_FLOAT32_MAX;
    TRY_HR(device->CreateSamplerState(&sampling, &sampler));

    constants.uvScale[0] = constants.uvScale[1] = 1;
    if (!processor)
    {
        constants.planar = video.Is420();
        constants.uvScale[0] = float(video.source.right - video.source.left) / video.width;
        constants.uvScale[1] = float(video.source.bottom - video.source.top) / video.height;
        constants.uvOffset[0] = float(video.source.left) / video.width;
        constants.uvOffset[1] = float(video.source.top) / video.height;
        if (video.bottomUp)
        {
            constants.uvScale[1] = -constants.uvScale[1];
            constants.uvOffset[1] = 1 - constants.uvOffset[1];
        }

        // P010 stores the ten significant bits at the top of each 16-bit word.
        const float unit = video.format == DXGI_FORMAT_NV12 ? 1.f / 255 : 256.f / 65535;
        constants.yOffset = color.Full() ? 0.f : 16 * unit;
        constants.yScale = color.Full() ? 1.f : 1.f / (219 * unit);
        constants.cOffset = 128 * unit;
        constants.cScale = color.Full() ? 1.f : 1.f / (224 * unit);
        constants.kr = color.Is2020() ? 0.2627f : color.Is601() ? 0.299f : 0.2126f;
        constants.kb = color.Is2020() ? 0.0593f : color.Is601() ? 0.114f : 0.0722f;
    }
    constants.transfer = color.PQ() ? 1 : color.HLG() ? 2 : 0;
    constants.wide = color.info.VideoPrimaries == MFVideoPrimaries_BT2020;
    constants.correctMatrix = processor && !pqConversion && (constants.wide || constants.transfer);
    // Until MaxCLL or mastering metadata arrives, keep the full PQ range.
    // The HLG shader uses a 1000-nit reference display.
    constants.peak = color.PQ() ? 10000.f : 1000.f;
    constants.bits = highPrecision ? 10.f : 8.f;

    D3D11_BUFFER_DESC desc = {};
    desc.ByteWidth = sizeof(constants);
    desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA data = { &constants };
    return device->CreateBuffer(&desc, &data, &standard.parameters);
}

void D3D11Presenter::UpdatePeak(IMediaSample* sample)
{
    Ptr<IMediaSideData> metadata;
    if (FAILED(sample->QueryInterface(IID_PPV_ARGS(&metadata))))
        return;

    const BYTE* bytes = nullptr;
    size_t length = 0;
    UINT maxCLL = 0;
    double peak = 0;
    if (SUCCEEDED(metadata->GetSideData(__uuidof(VideoSample::LightLevel), &bytes, &length)) &&
        bytes && length >= sizeof(VideoSample::LightLevel))
        memcpy(&maxCLL, bytes, sizeof(UINT));
    if (maxCLL > 10)
        peak = maxCLL;
    else if (SUCCEEDED(metadata->GetSideData(__uuidof(VideoSample::MasteringDisplay), &bytes, &length)) &&
             bytes && length >= sizeof(VideoSample::MasteringDisplay))
        memcpy(&peak, bytes + offsetof(VideoSample::MasteringDisplay, maximum), sizeof(double));
    if (peak > 10)
    {
        const float bounded = float(std::min(10000.0, std::max(126.0, peak)));
        if (constants.peak != bounded)
        {
            constants.peak = bounded;
            context->UpdateSubresource(standard.parameters.Get(), 0, nullptr, &constants, 0, 0);
        }
    }
}

HRESULT D3D11Presenter::PrepareDolbyVision(IMediaSample* sample)
{
    Ptr<IMediaSideData> metadata;
    const BYTE* bytes = nullptr;
    size_t size = 0;
    if (FAILED(sample->QueryInterface(IID_PPV_ARGS(&metadata))) ||
        FAILED(metadata->GetSideData(__uuidof(VideoSample::DolbyVision), &bytes, &size)) ||
        !bytes || size < sizeof(VideoSample::DolbyVision))
        return S_FALSE;

    DolbyVisionParameters data;
    if (!data.Set(*reinterpret_cast<const VideoSample::DolbyVision*>(bytes)))
        return S_FALSE;
    data.scale[0] = float(video.source.right - video.source.left) / video.width;
    data.scale[1] = float(video.source.bottom - video.source.top) / video.height;
    data.origin[0] = float(video.source.left) / video.width;
    data.origin[1] = float(video.source.top) / video.height;

    // A processor blit interprets IPT as YCbCr and clips the result. Keep the
    // original planes for this sample without changing the normal video path.
    if (!dv.parameters)
    {
        if (processor)
            TRY_HR(CreatePlanes(dv));
        else
        {
            dv.input = standard.input;
            dv.picture = standard.picture;
            dv.chroma = standard.chroma;
        }
        TRY_HR(device->CreatePixelShader(g_dolbyVision, sizeof(g_dolbyVision), nullptr, dv.pixel.ReleaseAndGetAddressOf()));
        D3D11_BUFFER_DESC desc = {};
        desc.ByteWidth = sizeof(data);
        desc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        TRY_HR(device->CreateBuffer(&desc, nullptr, &dv.parameters));
    }
    context->UpdateSubresource(dv.parameters.Get(), 0, nullptr, &data, 0, 0);
    return S_OK;
}

HRESULT D3D11Presenter::Upload(IMediaSample* sample, ID3D11Texture2D* destination,
    ID3D11VideoProcessorInputView*& view)
{
    Ptr<IMediaSampleD3D11> native;
    if (SUCCEEDED(sample->QueryInterface(IID_PPV_ARGS(&native))))
    {
        Ptr<ID3D11Texture2D> decoded;
        UINT slice = 0;
        TRY_HR(native->GetD3D11Texture(0, &decoded, &slice));
        D3D11_TEXTURE2D_DESC desc;
        decoded->GetDesc(&desc);
        if (desc.Format != video.format || slice >= desc.ArraySize ||
            desc.Width < video.width || desc.Height < video.height)
            return VFW_E_INVALIDMEDIATYPE;

        // LAV owns an array of decoder surfaces. Keep the sample alive until
        // the blit has been submitted, caching one input view per array slice.
        if (view)
        {
            if (decoderTexture.Get() != decoded.Get())
            {
                decoderTexture = decoded;
                decoderViews.clear();
                decoderViews.resize(desc.ArraySize);
            }
            auto& cached = decoderViews[slice];
            if (!cached)
            {
                D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC vp = {};
                vp.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
                vp.Texture2D.ArraySlice = slice;
                TRY_HR(videoDevice->CreateVideoProcessorInputView(decoded.Get(), capabilities.Get(), &vp, &cached));
            }
            view = cached.Get();
            return S_OK;
        }

        // The planar shader path only samples the visible part of the array.
        D3D11_BOX region = { 0, 0, 0, video.width, video.height, 1 };
        context->CopySubresourceRegion(destination, 0, 0, 0, 0, decoded.Get(),
            D3D11CalcSubresource(0, slice, desc.MipLevels), &region);
        return S_OK;
    }

    BYTE* bytes = nullptr;
    TRY_HR(sample->GetPointer(&bytes));
    if (!bytes || sample->GetActualDataLength() < LONG(video.Size()) || sample->GetSize() < LONG(video.Size()))
        return VFW_E_BUFFER_UNDERFLOW;
    // Map a separate dynamic upload texture: VP input textures cannot be CPU
    // writable, and the GPU pitch need not match the DirectShow scan line.
    if (!upload)
    {
        D3D11_TEXTURE2D_DESC desc;
        destination->GetDesc(&desc);
        desc.Usage = D3D11_USAGE_DYNAMIC;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        TRY_HR(device->CreateTexture2D(&desc, nullptr, &upload));
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    TRY_HR(context->Map(upload.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
    const UINT pitch = video.Pitch();
    const UINT rows = video.Size() / pitch;
    if (pitch == mapped.RowPitch)
        memcpy(mapped.pData, bytes, video.Size());
    else
        for (UINT y = 0; y < rows; ++y)
            memcpy(static_cast<BYTE*>(mapped.pData) + y * mapped.RowPitch, bytes + y * pitch, pitch);
    context->Unmap(upload.Get(), 0);
    context->CopyResource(destination, upload.Get());
    return S_OK;
}

HRESULT D3D11Presenter::Render(IMediaSample* sample)
{
    bool dolby = false;
    if (video.format == DXGI_FORMAT_P010 && video.scan == D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE)
    {
        const HRESULT hr = PrepareDolbyVision(sample);
        if (FAILED(hr)) return hr;
        dolby = hr == S_OK;
    }
    auto view = processor && !dolby ? inputView.Get() : nullptr;
    const auto& path = dolby ? dv : standard;
    TRY_HR(Upload(sample, path.input.Get(), view));
    if (view)
    {
        D3D11_VIDEO_PROCESSOR_STREAM stream = {};
        stream.Enable = TRUE;
        stream.pInputSurface = view;
        stream.InputFrameOrField = frame;
        TRY_HR(videoContext->VideoProcessorBlt(processor.Get(), outputView.Get(), frame, 1, &stream));
        ++frame;
    }
    if (path.picture)
    {
        if (!dolby && constants.transfer)
            UpdatePeak(sample);
        D3D11_VIEWPORT viewport = { 0, 0, float(video.displayWidth), float(video.displayHeight), 0, 1 };
        context->RSSetViewports(1, &viewport);
        context->OMSetRenderTargets(1, target.GetAddressOf(), nullptr);
        context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context->VSSetShader(vertex.Get(), nullptr, 0);
        context->PSSetShader(path.pixel.Get(), nullptr, 0);
        context->PSSetConstantBuffers(0, 1, path.parameters.GetAddressOf());
        context->PSSetSamplers(0, 1, sampler.GetAddressOf());
        ID3D11ShaderResourceView* views[] = { path.picture.Get(), path.chroma.Get(), dither.Get() };
        context->PSSetShaderResources(0, ARRAYSIZE(views), views);
        context->Draw(3, 0);
        views[0] = views[1] = views[2] = nullptr;
        context->PSSetShaderResources(0, ARRAYSIZE(views), views);
        context->OMSetRenderTargets(0, nullptr, nullptr);
    }
    // Flush alone only submits the commands. D3D9 can otherwise read the
    // shared target before the D3D11 queue has finished writing the frame.
    TRY_HR(dxgi->EnqueueSetEvent(frameReady.Get()));
    if (WaitForSingleObject(frameReady.Get(), 2000) != WAIT_OBJECT_0)
        return DXGI_ERROR_WAIT_TIMEOUT;
    return device->GetDeviceRemovedReason();
}
