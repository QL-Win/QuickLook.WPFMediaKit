// DirectShow video sink for WPF. The graph owns timing and seeking, the pin
// accepts LAV system-memory and D3D11 samples, and WPF owns composition.
#define NOMINMAX
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <new>
#include "EVRPresenter.h"
#include "EVRPresenterUuid.h"
#include "D3D11Presenter.h"
#include "VideoSample.h"

using Microsoft::WRL::ComPtr;

MIDL_INTERFACE("80319B4C-D8B4-4306-874B-CDA1E945BE34")
ID3D11RendererSettings : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE Configure(IEVRPresenterCallback*, UINT, const USHORT*) = 0;
};

namespace
{
    using Lock = std::unique_lock<std::mutex>;

    // A renderer has one input pin and lets the decoder propose the media type.
    template<class Interface, class Item>
    class Enumerator final : public Interface
    {
        LONG refs = 1;
        ComPtr<IPin> pin;
        bool done;

        void Fetch(IPin** result) { pin.CopyTo(result); }
        void Fetch(AM_MEDIA_TYPE**) {} // No preferred input types.
    public:
        explicit Enumerator(IPin* value = nullptr, bool end = false) : pin(value), done(end) {}
        STDMETHODIMP QueryInterface(REFIID id, void** result) override
        {
            if (!result) return E_POINTER;
            *result = nullptr;
            if (id != IID_IUnknown && id != __uuidof(Interface)) return E_NOINTERFACE;
            *result = static_cast<Interface*>(this);
            AddRef();
            return S_OK;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
        STDMETHODIMP_(ULONG) Release() override
        {
            ULONG count = InterlockedDecrement(&refs);
            if (!count) delete this;
            return count;
        }
        STDMETHODIMP Next(ULONG count, Item** values, ULONG* fetched) override
        {
            if (!values || (!fetched && count != 1)) return E_POINTER;
            ULONG available = count && pin && !done ? 1 : 0;
            if (available)
            {
                Fetch(values);
                done = true;
            }
            if (fetched) *fetched = available;
            return available == count ? S_OK : S_FALSE;
        }
        STDMETHODIMP Skip(ULONG count) override
        {
            if (!count) return S_OK;
            bool available = pin && !done;
            done = true;
            return available && count == 1 ? S_OK : S_FALSE;
        }
        STDMETHODIMP Reset() override { done = false; return S_OK; }
        STDMETHODIMP Clone(Interface** copy) override
        {
            if (!copy) return E_POINTER;
            *copy = new (std::nothrow) Enumerator(pin.Get(), done);
            return *copy ? S_OK : E_OUTOFMEMORY;
        }
    };

    void FreeType(AM_MEDIA_TYPE& type)
    {
        CoTaskMemFree(type.pbFormat);
        if (type.pUnk) type.pUnk->Release();
        type = {};
    }

    HRESULT CopyType(AM_MEDIA_TYPE& destination, const AM_MEDIA_TYPE& source)
    {
        BYTE* data = static_cast<BYTE*>(CoTaskMemAlloc(source.cbFormat));
        if (!data) return E_OUTOFMEMORY;
        memcpy(data, source.pbFormat, source.cbFormat);
        destination = source;
        destination.pbFormat = data;
        if (destination.pUnk) destination.pUnk->AddRef();
        return S_OK;
    }

    class Renderer final : public IBaseFilter, public IAMFilterMiscFlags, public ID3D11RendererSettings
    {
        class Input final : public IPin, public IMemInputPin, public ID3D11DecoderConfiguration
        {
            Renderer& owner;
        public:
            explicit Input(Renderer& renderer) : owner(renderer) {}
            STDMETHODIMP_(ULONG) AddRef() override { return owner.AddRef(); }
            STDMETHODIMP_(ULONG) Release() override { return owner.Release(); }
            STDMETHODIMP QueryInterface(REFIID id, void** result) override
            {
                static const QITAB interfaces[] = {
                    QITABENT(Input, IPin), QITABENT(Input, IMemInputPin),
                    QITABENT(Input, ID3D11DecoderConfiguration), { nullptr }
                };
                return QISearch(this, interfaces, id, result);
            }

            STDMETHODIMP Connect(IPin*, const AM_MEDIA_TYPE*) override { return E_UNEXPECTED; }
            STDMETHODIMP ReceiveConnection(IPin* output, const AM_MEDIA_TYPE* type) override
            {
                if (!output || !type) return E_POINTER;
                Lock lock(owner.mutex);
                if (owner.upstream && owner.upstream.Get() != output) return VFW_E_ALREADY_CONNECTED;
                HRESULT hr = owner.SetType(*type);
                if (SUCCEEDED(hr)) owner.upstream = output;
                return hr;
            }
            STDMETHODIMP Disconnect() override
            {
                Lock lock(owner.mutex);
                if (owner.state != State_Stopped) return VFW_E_NOT_STOPPED;
                if (!owner.upstream) return S_FALSE;
                owner.upstream.Reset();
                owner.allocator.Reset();
                owner.presenter.reset();
                owner.decoder.Reset();
                FreeType(owner.type);
                return S_OK;
            }
            STDMETHODIMP ConnectedTo(IPin** result) override
            {
                if (!result) return E_POINTER;
                Lock lock(owner.mutex);
                owner.upstream.CopyTo(result);
                return *result ? S_OK : VFW_E_NOT_CONNECTED;
            }
            STDMETHODIMP ConnectionMediaType(AM_MEDIA_TYPE* result) override
            {
                if (!result) return E_POINTER;
                Lock lock(owner.mutex);
                *result = {};
                return owner.upstream ? CopyType(*result, owner.type) : VFW_E_NOT_CONNECTED;
            }
            STDMETHODIMP QueryPinInfo(PIN_INFO* info) override
            {
                if (!info) return E_POINTER;
                info->pFilter = &owner;
                owner.AddRef();
                info->dir = PINDIR_INPUT;
                return StringCchCopyW(info->achName, ARRAYSIZE(info->achName), L"Video");
            }
            STDMETHODIMP QueryDirection(PIN_DIRECTION* direction) override
            {
                if (!direction) return E_POINTER;
                *direction = PINDIR_INPUT;
                return S_OK;
            }
            STDMETHODIMP QueryId(LPWSTR* name) override
            {
                return SHStrDupW(L"Video", name);
            }
            STDMETHODIMP QueryAccept(const AM_MEDIA_TYPE* type) override
            {
                if (!type) return E_POINTER;
                return SUCCEEDED(VideoFormat().Parse(*type)) ? S_OK : S_FALSE;
            }
            STDMETHODIMP EnumMediaTypes(IEnumMediaTypes** types) override
            {
                if (!types) return E_POINTER;
                *types = new (std::nothrow) Enumerator<IEnumMediaTypes, AM_MEDIA_TYPE>();
                return *types ? S_OK : E_OUTOFMEMORY;
            }
            STDMETHODIMP QueryInternalConnections(IPin**, ULONG*) override { return E_NOTIMPL; }
            STDMETHODIMP EndOfStream() override { return owner.EndOfStream(); }
            STDMETHODIMP BeginFlush() override
            {
                Lock lock(owner.mutex);
                owner.flushing = true;
                owner.ResetStream();
                return S_OK;
            }
            STDMETHODIMP EndFlush() override
            {
                Lock lock(owner.mutex);
                owner.flushing = false;
                return S_OK;
            }
            STDMETHODIMP NewSegment(REFERENCE_TIME, REFERENCE_TIME, double) override
            {
                Lock lock(owner.mutex);
                owner.ResetStream();
                return S_OK;
            }

            // LAV supplies its own allocator for hardware surfaces.
            STDMETHODIMP GetAllocator(IMemAllocator** result) override
            {
                if (!result) return E_POINTER;
                Lock lock(owner.mutex);
                *result = nullptr;
                if (owner.decoder) return VFW_E_NO_ALLOCATOR;
                if (!owner.allocator)
                {
                    ComPtr<IMemAllocator> pool;
                    HRESULT hr = CoCreateInstance(CLSID_MemoryAllocator, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&pool));
                    if (FAILED(hr)) return hr;
                    owner.allocator = Microsoft::WRL::Make<VideoSample::Allocator>(pool.Get());
                    if (!owner.allocator) return E_OUTOFMEMORY;
                }
                return owner.allocator.CopyTo(result);
            }
            STDMETHODIMP NotifyAllocator(IMemAllocator* value, BOOL) override
            {
                if (!value) return E_POINTER;
                Lock lock(owner.mutex);
                owner.allocator = value;
                return S_OK;
            }
            STDMETHODIMP GetAllocatorRequirements(ALLOCATOR_PROPERTIES* properties) override
            {
                if (!properties) return E_POINTER;
                *properties = { 1, 1, 1, 0 };
                return S_OK;
            }
            STDMETHODIMP Receive(IMediaSample* sample) override { return owner.Receive(sample); }
            STDMETHODIMP ReceiveMultiple(IMediaSample** samples, long count, long* processed) override
            {
                if (!samples || !processed) return E_POINTER;
                for (*processed = 0; *processed < count; ++*processed)
                {
                    HRESULT hr = Receive(samples[*processed]);
                    if (hr != S_OK) return hr;
                }
                return S_OK;
            }
            STDMETHODIMP ReceiveCanBlock() override { return S_OK; }

            STDMETHODIMP ActivateD3D11Decoding(ID3D11Device* device, ID3D11DeviceContext*, HANDLE, UINT) override
            {
                if (!device) return E_POINTER;
                Lock lock(owner.mutex);
                if (owner.presenter)
                {
                    HRESULT hr = owner.SetDevice(owner.format, device);
                    if (FAILED(hr)) return hr;
                }
                owner.decoder = device;
                return S_OK;
            }
            STDMETHODIMP_(UINT) GetD3D11AdapterIndex() override { return 0; }
        };

        LONG refs = 1;
        Input input;
        ComPtr<IUnknown> seeking;
        ComPtr<IPin> upstream;
        ComPtr<IMemAllocator> allocator;
        ComPtr<IReferenceClock> clock;
        ComPtr<IEVRPresenterCallback> callback;
        D3D11Presenter::DitherMatrix dither = {};
        ComPtr<ID3D11Device> decoder;
        std::unique_ptr<D3D11Presenter> presenter;
        VideoFormat format;
        AM_MEDIA_TYPE type = {};
        FILTER_INFO info = {}; // Filter graph pointer is weak.
        std::mutex mutex;
        std::condition_variable changed;
        FILTER_STATE state = State_Stopped;
        REFERENCE_TIME origin = 0;
        REFERENCE_TIME lastEnd = 0;
        UINT generation = 0;
        bool flushing = false;
        bool ready = false;
        bool eos = false;

        HRESULT SetDevice(const VideoFormat& next, ID3D11Device* device)
        {
            std::unique_ptr<D3D11Presenter> candidate(new (std::nothrow) D3D11Presenter());
            if (!candidate) return E_OUTOFMEMORY;
            HRESULT hr = candidate->Initialize(next, device, presenter.get(), dither);
            if (SUCCEEDED(hr)) presenter = std::move(candidate);
            return hr;
        }

        HRESULT SetType(const AM_MEDIA_TYPE& media)
        {
            VideoFormat next;
            HRESULT hr = next.Parse(media);
            if (FAILED(hr)) return hr;
            if (presenter && type.subtype == media.subtype && type.formattype == media.formattype &&
                type.cbFormat == media.cbFormat && memcmp(type.pbFormat, media.pbFormat, type.cbFormat) == 0)
                return S_OK;

            // LAV may reconnect as soon as the first packet supplies color
            // metadata. Larger system-memory frames need larger buffers too.
            if (allocator && !decoder && next.Size() > format.Size())
            {
                ALLOCATOR_PROPERTIES needed, actual;
                hr = allocator->GetProperties(&needed);
                if (FAILED(hr)) return hr;
                if (needed.cbBuffer < LONG(next.Size()))
                {
                    needed.cbBuffer = next.Size();
                    hr = allocator->Decommit();
                    if (FAILED(hr)) return hr;
                    hr = allocator->SetProperties(&needed, &actual);
                    if (FAILED(hr)) return hr;
                    hr = allocator->Commit();
                    if (FAILED(hr) || actual.cbBuffer < needed.cbBuffer) return E_FAIL;
                }
            }

            AM_MEDIA_TYPE copy = {};
            hr = CopyType(copy, media);
            if (FAILED(hr)) return hr;
            hr = SetDevice(next, decoder.Get());
            if (FAILED(hr))
            {
                FreeType(copy);
                return hr;
            }
            FreeType(type);
            type = copy;
            format = next;
            return S_OK;
        }

        void ResetStream()
        {
            ++generation;
            ready = eos = false;
            lastEnd = 0;
            changed.notify_all();
        }

        void Notify(long code, LONG_PTR value)
        {
            ComPtr<IMediaEventSink> sink;
            if (info.pGraph && SUCCEEDED(info.pGraph->QueryInterface(IID_PPV_ARGS(&sink))))
                sink->Notify(code, value, reinterpret_cast<LONG_PTR>(static_cast<IBaseFilter*>(this)));
        }

        HRESULT EndOfStream()
        {
            Lock lock(mutex);
            if (flushing || state == State_Stopped || eos) return S_FALSE;
            const UINT current = generation;
            while (state == State_Running && current == generation && WaitForTime(lock, lastEnd)) {}
            if (current != generation) return S_FALSE;
            ready = eos = true;
            changed.notify_all();
            if (state == State_Running) Notify(EC_COMPLETE, S_OK);
            return S_OK;
        }

        bool WaitForTime(Lock& lock, REFERENCE_TIME time)
        {
            REFERENCE_TIME now;
            if (!clock || FAILED(clock->GetTime(&now))) return false;
            // Re-evaluate on pause, flush, clock changes and seeks. Never sleep
            // uninterruptibly on the decoder thread.
            const double remaining = double(time) - (double(now) - origin);
            if (remaining <= 0) return false;
            changed.wait_for(lock, std::chrono::microseconds(LONGLONG(std::min(remaining / 10, 100000.0))));
            return true;
        }

        HRESULT Receive(IMediaSample* sample)
        {
            if (!sample) return E_POINTER;
            Lock lock(mutex);
            if (flushing || eos) return S_FALSE;
            if (state == State_Stopped) return VFW_E_WRONG_STATE;
            if (!presenter) return VFW_E_NOT_CONNECTED;
            AM_MEDIA_TYPE* update = nullptr;
            if (sample->GetMediaType(&update) == S_OK && update)
            {
                HRESULT hr = SetType(*update);
                FreeType(*update);
                CoTaskMemFree(update);
                if (FAILED(hr)) return hr;
            }

            REFERENCE_TIME start = 0, end = 0;
            const HRESULT timing = sample->GetTime(&start, &end);
            if (sample->IsPreroll() == S_OK || (SUCCEEDED(timing) && start < 0)) return S_OK;
            const UINT current = generation;
            while (state == State_Running && current == generation && SUCCEEDED(timing) &&
                WaitForTime(lock, start)) {}
            if (current != generation) return S_FALSE;

            HRESULT hr = presenter->Render(sample);
            if (FAILED(hr))
            {
                Notify(EC_ERRORABORT, hr);
                return hr;
            }
            lastEnd = timing == S_OK ? end : start;
            ready = true;
            changed.notify_all();

            // The callback may enter WPF. Keep the surface alive without
            // holding the renderer lock across managed code.
            ComPtr<IEVRPresenterCallback> target = callback;
            ComPtr<IDirect3DSurface9> surface = presenter->Surface();
            lock.unlock();
            if (target) hr = target->PresentSurfaceCB(surface.Get());
            lock.lock();
            // Preroll one image when paused, then hold it until Run or flush.
            while (current == generation && state == State_Paused)
                changed.wait(lock);
            return current == generation ? hr : S_FALSE;
        }

    public:
        Renderer() : input(*this) { DllAddRef(); }
        ~Renderer()
        {
            FreeType(type);
            DllRelease();
        }

        HRESULT Initialize()
        {
            // Use the system pass-through so the graph routes seeks and rate
            // changes to the upstream splitter for video-only files as well.
            HRESULT hr = CoCreateInstance(CLSID_SeekingPassThru, static_cast<IBaseFilter*>(this),
                CLSCTX_INPROC_SERVER, IID_IUnknown, &seeking);
            if (FAILED(hr)) return hr;
            ComPtr<ISeekingPassThru> pass;
            hr = seeking.As(&pass);
            return FAILED(hr) ? hr : pass->Init(TRUE, &input);
        }

        STDMETHODIMP QueryInterface(REFIID id, void** result) override
        {
            if (seeking && (id == IID_IMediaSeeking || id == IID_IMediaPosition))
                return seeking->QueryInterface(id, result);
            static const QITAB interfaces[] = {
                QITABENT(Renderer, IBaseFilter), QITABENT(Renderer, IMediaFilter),
                QITABENT(Renderer, IPersist), QITABENT(Renderer, IAMFilterMiscFlags),
                QITABENT(Renderer, ID3D11RendererSettings), { nullptr }
            };
            return QISearch(this, interfaces, id, result);
        }
        STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&refs); }
        STDMETHODIMP_(ULONG) Release() override
        {
            ULONG count = InterlockedDecrement(&refs);
            if (!count) delete this;
            return count;
        }
        STDMETHODIMP Configure(IEVRPresenterCallback* value, UINT count, const USHORT* ranks) override
        {
            Lock lock(mutex);
            if (count)
            {
                if (!ranks || count != dither.size() || *std::max_element(ranks, ranks + count) >= count)
                    return E_INVALIDARG;
                std::copy_n(ranks, count, dither.begin());
            }
            else if (value)
            {
                for (UINT i = 0; i < dither.size(); ++i)
                {
                    UINT x = i % 32, y = i / 32, rank = 0;
                    for (int bit = 0; bit < 5; ++bit, x >>= 1, y >>= 1)
                        rank = 4 * rank + 2 * ((x ^ y) & 1) + (y & 1);
                    dither[i] = USHORT(rank);
                }
            }
            callback = value;
            return S_OK;
        }
        STDMETHODIMP GetClassID(CLSID* id) override
        {
            if (!id) return E_POINTER;
            *id = CLSID_D3D11Renderer;
            return S_OK;
        }
        STDMETHODIMP_(ULONG) GetMiscFlags() override { return AM_FILTER_MISC_FLAGS_IS_RENDERER; }
        STDMETHODIMP Stop() override
        {
            Lock lock(mutex);
            state = State_Stopped;
            flushing = false;
            ResetStream();
            return S_OK;
        }
        STDMETHODIMP Pause() override
        {
            Lock lock(mutex);
            if (state != State_Paused)
                ready = !upstream || eos;
            state = State_Paused;
            changed.notify_all();
            return ready ? S_OK : S_FALSE;
        }
        STDMETHODIMP Run(REFERENCE_TIME start) override
        {
            Lock lock(mutex);
            origin = start;
            if (state != State_Running && (eos || !upstream)) Notify(EC_COMPLETE, S_OK);
            state = State_Running;
            changed.notify_all();
            return S_OK;
        }
        STDMETHODIMP GetState(DWORD timeout, FILTER_STATE* result) override
        {
            if (!result) return E_POINTER;
            Lock lock(mutex);
            auto settled = [&] { return state != State_Paused || ready || !upstream; };
            bool complete = changed.wait_for(lock, std::chrono::milliseconds(timeout), settled);
            *result = state;
            return complete ? S_OK : VFW_S_STATE_INTERMEDIATE;
        }
        STDMETHODIMP SetSyncSource(IReferenceClock* value) override
        {
            Lock lock(mutex);
            clock = value;
            changed.notify_all();
            return S_OK;
        }
        STDMETHODIMP GetSyncSource(IReferenceClock** result) override
        {
            if (!result) return E_POINTER;
            Lock lock(mutex);
            return clock.CopyTo(result);
        }
        STDMETHODIMP EnumPins(IEnumPins** result) override
        {
            if (!result) return E_POINTER;
            *result = new (std::nothrow) Enumerator<IEnumPins, IPin>(&input);
            return *result ? S_OK : E_OUTOFMEMORY;
        }
        STDMETHODIMP FindPin(LPCWSTR name, IPin** result) override
        {
            if (!result || !name) return E_POINTER;
            *result = nullptr;
            if (wcscmp(name, L"Video")) return VFW_E_NOT_FOUND;
            *result = &input;
            AddRef();
            return S_OK;
        }
        STDMETHODIMP QueryFilterInfo(FILTER_INFO* result) override
        {
            if (!result) return E_POINTER;
            Lock lock(mutex);
            *result = info;
            if (result->pGraph) result->pGraph->AddRef();
            return S_OK;
        }
        STDMETHODIMP JoinFilterGraph(IFilterGraph* graph, LPCWSTR name) override
        {
            Lock lock(mutex);
            info.pGraph = graph;
            return StringCchCopyW(info.achName, ARRAYSIZE(info.achName), name ? name : L"");
        }
        STDMETHODIMP QueryVendorInfo(LPWSTR*) override { return E_NOTIMPL; }
    };
}

HRESULT D3D11Renderer_CreateInstance(REFIID iid, void** result)
{
    if (!result) return E_POINTER;
    *result = nullptr;
    auto renderer = new (std::nothrow) Renderer();
    if (!renderer) return E_OUTOFMEMORY;
    HRESULT hr = renderer->Initialize();
    if (SUCCEEDED(hr)) hr = renderer->QueryInterface(iid, result);
    renderer->Release();
    return hr;
}
