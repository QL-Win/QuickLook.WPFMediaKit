#pragma once

#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <array>
#include <vector>
#include "VideoColor.h"

// Decoder/renderer contracts published by LAV Filters (ID3DVideoMemoryConfiguration.h).
MIDL_INTERFACE("2BB66002-46B7-4F13-9036-7053328742BE")
ID3D11DecoderConfiguration : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE ActivateD3D11Decoding(ID3D11Device*, ID3D11DeviceContext*, HANDLE, UINT) = 0;
    virtual UINT STDMETHODCALLTYPE GetD3D11AdapterIndex() = 0;
};

MIDL_INTERFACE("BC8753F5-0AC8-4806-8E5F-A12B2AFE153E")
IMediaSampleD3D11 : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE GetD3D11Texture(int, ID3D11Texture2D**, UINT*) = 0;
};

struct VideoFormat
{
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    UINT width = 0, height = 0;
    RECT source = {};
    UINT displayWidth = 0, displayHeight = 0;
    DWORD flags = 0;
    D3D11_VIDEO_FRAME_FORMAT scan = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    bool bottomUp = false;

    HRESULT Parse(const AM_MEDIA_TYPE& type);
    bool IsRGB() const { return format == DXGI_FORMAT_B8G8R8A8_UNORM; }
    bool Is420() const { return !IsRGB() && format != DXGI_FORMAT_YUY2; }
    UINT Pitch() const { return width * (IsRGB() ? 4 : format == DXGI_FORMAT_NV12 ? 1 : 2); }
    UINT Size() const { return Pitch() * (Is420() ? height + height / 2 : height); }
};

// One device pair per graph. The shared BGRA texture is the only D3D9 boundary.
class D3D11Presenter
{
public:
    using DitherMatrix = std::array<USHORT, 32 * 32>;
    HRESULT Initialize(const VideoFormat& format, ID3D11Device* decoder, const D3D11Presenter* previous,
        const DitherMatrix& ranks);
    HRESULT Render(IMediaSample* sample);
    IDirect3DSurface9* Surface() const { return surface.Get(); }

private:
    template<class T> using Ptr = Microsoft::WRL::ComPtr<T>;
    struct RenderPath
    {
        Ptr<ID3D11Texture2D> input;
        Ptr<ID3D11ShaderResourceView> picture, chroma;
        Ptr<ID3D11PixelShader> pixel;
        Ptr<ID3D11Buffer> parameters;
    };
    HRESULT CreateSurface();
    HRESULT CreateProcessor(const VideoColor& color, DXGI_FORMAT output);
    HRESULT CreatePlanes(RenderPath& path);
    HRESULT CreateShaders(const VideoColor& color, const DitherMatrix& ranks);
    HRESULT Upload(IMediaSample* sample, ID3D11Texture2D* destination, ID3D11VideoProcessorInputView*& view);
    HRESULT PrepareDolbyVision(IMediaSample* sample);
    void UpdatePeak(IMediaSample* sample);

    VideoFormat video;
    Ptr<ID3D11Device> device;
    Ptr<IDXGIDevice2> dxgi;
    Microsoft::WRL::Wrappers::Event frameReady;
    Ptr<ID3D11DeviceContext> context;
    Ptr<ID3D11VideoDevice> videoDevice;
    Ptr<ID3D11VideoContext> videoContext;
    Ptr<ID3D11VideoProcessorEnumerator> capabilities;
    Ptr<ID3D11VideoProcessor> processor;
    Ptr<ID3D11Texture2D> upload;
    Ptr<ID3D11Texture2D> decoderTexture;
    std::vector<Ptr<ID3D11VideoProcessorInputView>> decoderViews;
    Ptr<ID3D11VideoProcessorInputView> inputView;
    Ptr<ID3D11VideoProcessorOutputView> outputView;
    Ptr<ID3D11Texture2D> shared;
    Ptr<IDirect3DTexture9> texture9;
    Ptr<IDirect3DSurface9> surface;

    RenderPath standard, dv;
    Ptr<ID3D11ShaderResourceView> dither;
    Ptr<ID3D11RenderTargetView> target;
    Ptr<ID3D11VertexShader> vertex;
    Ptr<ID3D11SamplerState> sampler;
    bool pqConversion = false;
    bool highPrecision = false;
    UINT frame = 0;
    struct Constants
    {
        float uvScale[2], uvOffset[2];
        float yOffset, yScale, cOffset, cScale;
        float kr, kb, peak, bits;
        UINT planar, wide, transfer, correctMatrix;
    } constants = {};
};
