#pragma once

#include <wrl/implements.h>

// LAV's IMediaSideData ABI. A standard DirectShow memory sample does not
// expose this interface, so LAV would silently omit HDR metadata on CPU frames.
MIDL_INTERFACE("F940AE7F-48EB-4377-806C-8FC48CAB2292")
IMediaSideData : IUnknown
{
    virtual HRESULT STDMETHODCALLTYPE SetSideData(GUID, const BYTE*, size_t) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSideData(GUID, const BYTE**, size_t*) = 0;
};

namespace VideoSample
{
    using namespace Microsoft::WRL;

    // Layouts from LAV's IMediaSideData.h, in nits.
    struct __declspec(uuid("ED6AE576-7CBE-41A6-9DC3-07C35DC13EF9")) LightLevel
    {
        UINT maxCLL, maxFALL;
    };
    struct __declspec(uuid("53820DBC-A7B8-49C4-B17B-E511591A790C")) MasteringDisplay
    {
        double chromaticity[8], maximum, minimum;
    };

    // The wrapped sample retains its original storage, timestamps and flags.
    // The metadata belongs only to this delivery, never to a recycled buffer.
    class Sample final : public RuntimeClass<RuntimeClassFlags<ClassicCom>,
        ChainInterfaces<IMediaSample2, IMediaSample>, IMediaSideData>
    {
        ComPtr<IMediaSample2> sample;
        LightLevel light = {};
        MasteringDisplay mastering = {};
        bool hasLight = false, hasMastering = false;

    public:
        explicit Sample(IMediaSample2* inner) : sample(inner) {}

        STDMETHODIMP SetSideData(GUID id, const BYTE* data, size_t size) override
        {
            if (!data) return E_POINTER;
            if (id == __uuidof(LightLevel) && size == sizeof(light))
            {
                memcpy(&light, data, size);
                hasLight = true;
            }
            else if (id == __uuidof(MasteringDisplay) && size == sizeof(mastering))
            {
                memcpy(&mastering, data, size);
                hasMastering = true;
            }
            else return E_INVALIDARG;
            return S_OK;
        }

        STDMETHODIMP GetSideData(GUID id, const BYTE** data, size_t* size) override
        {
            if (!data || !size) return E_POINTER;
            if (id == __uuidof(LightLevel) && hasLight)
            {
                *data = reinterpret_cast<const BYTE*>(&light);
                *size = sizeof(light);
            }
            else if (id == __uuidof(MasteringDisplay) && hasMastering)
            {
                *data = reinterpret_cast<const BYTE*>(&mastering);
                *size = sizeof(mastering);
            }
            else return E_INVALIDARG;
            return S_OK;
        }

        STDMETHODIMP GetPointer(BYTE** p) override { return sample->GetPointer(p); }
        STDMETHODIMP_(long) GetSize() override { return sample->GetSize(); }
        STDMETHODIMP GetTime(REFERENCE_TIME* a, REFERENCE_TIME* b) override { return sample->GetTime(a, b); }
        STDMETHODIMP SetTime(REFERENCE_TIME* a, REFERENCE_TIME* b) override { return sample->SetTime(a, b); }
        STDMETHODIMP IsSyncPoint() override { return sample->IsSyncPoint(); }
        STDMETHODIMP SetSyncPoint(BOOL v) override { return sample->SetSyncPoint(v); }
        STDMETHODIMP IsPreroll() override { return sample->IsPreroll(); }
        STDMETHODIMP SetPreroll(BOOL v) override { return sample->SetPreroll(v); }
        STDMETHODIMP_(long) GetActualDataLength() override { return sample->GetActualDataLength(); }
        STDMETHODIMP SetActualDataLength(long v) override { return sample->SetActualDataLength(v); }
        STDMETHODIMP GetMediaType(AM_MEDIA_TYPE** t) override { return sample->GetMediaType(t); }
        STDMETHODIMP SetMediaType(AM_MEDIA_TYPE* t) override { return sample->SetMediaType(t); }
        STDMETHODIMP IsDiscontinuity() override { return sample->IsDiscontinuity(); }
        STDMETHODIMP SetDiscontinuity(BOOL v) override { return sample->SetDiscontinuity(v); }
        STDMETHODIMP GetMediaTime(LONGLONG* a, LONGLONG* b) override { return sample->GetMediaTime(a, b); }
        STDMETHODIMP SetMediaTime(LONGLONG* a, LONGLONG* b) override { return sample->SetMediaTime(a, b); }
        STDMETHODIMP GetProperties(DWORD n, BYTE* p) override { return sample->GetProperties(n, p); }
        STDMETHODIMP SetProperties(DWORD n, const BYTE* p) override { return sample->SetProperties(n, p); }
    };

    class Allocator final : public RuntimeClass<RuntimeClassFlags<ClassicCom>, IMemAllocator>
    {
        ComPtr<IMemAllocator> pool;
    public:
        explicit Allocator(IMemAllocator* inner) : pool(inner) {}
        STDMETHODIMP SetProperties(ALLOCATOR_PROPERTIES* request, ALLOCATOR_PROPERTIES* actual) override
        {
            return pool->SetProperties(request, actual);
        }
        STDMETHODIMP GetProperties(ALLOCATOR_PROPERTIES* props) override { return pool->GetProperties(props); }
        STDMETHODIMP Commit() override { return pool->Commit(); }
        STDMETHODIMP Decommit() override { return pool->Decommit(); }
        STDMETHODIMP GetBuffer(IMediaSample** out, REFERENCE_TIME* start, REFERENCE_TIME* end, DWORD flags) override
        {
            if (!out) return E_POINTER;
            *out = nullptr;
            ComPtr<IMediaSample> storage;
            HRESULT hr = pool->GetBuffer(&storage, start, end, flags);
            if (FAILED(hr)) return hr;

            ComPtr<IMediaSample2> inner;
            if (FAILED(storage.As(&inner))) return storage.CopyTo(out);
            *out = Make<Sample>(inner.Get()).Detach();
            return *out ? S_OK : E_OUTOFMEMORY;
        }

        // Releasing the last Sample reference returns its storage to the system pool.
        STDMETHODIMP ReleaseBuffer(IMediaSample*) override { return E_NOTIMPL; }
    };
}
