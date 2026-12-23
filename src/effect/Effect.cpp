#include "Effect.h"
#include "Graph.h"
#include <new>
namespace wpf {
namespace {
std::atomic<long> objects{};
struct Lifetime {
    std::atomic<ULONG> refs{1};
    Lifetime() { ++objects; }
    ~Lifetime() { --objects; }
};
UINT sampleRate(IAudioMediaType* t) {
    UNCOMPRESSEDAUDIOFORMAT f{};
    return t && SUCCEEDED(t->GetUncompressedAudioFormat(&f)) && f.fFramesPerSecond > 0 &&
                   f.fFramesPerSecond <= AUDIO_MAX_FRAMERATE
               ? UINT(f.fFramesPerSecond)
               : 0;
}
UINT channelCount(IAudioMediaType* t) {
    UNCOMPRESSEDAUDIOFORMAT f{};
    return t && SUCCEEDED(t->GetUncompressedAudioFormat(&f)) &&
                   f.guidFormatType == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT &&
                   f.dwSamplesPerFrame <= maxSpeakers && f.dwBytesPerSampleContainer == 4 &&
                   f.dwValidBitsPerSample == 32 && f.fFramesPerSecond > 0 &&
                   f.fFramesPerSecond <= AUDIO_MAX_FRAMERATE
               ? f.dwSamplesPerFrame
               : 0;
}
class Sfx final : public IAudioProcessingObject,
                  public IAudioProcessingObjectRT,
                  public IAudioProcessingObjectConfiguration,
                  public IAudioSystemEffects2,
                  private Lifetime {
    // AudioDG aggregates stream effects. Only its private IUnknown owns the inner object.
    struct Inner final : IUnknown {
        Sfx& effect;
        explicit Inner(Sfx& s) : effect(s) {}
        STDMETHODIMP QueryInterface(REFIID id, void** out) override { return effect.query(id, out); }
        STDMETHODIMP_(ULONG) AddRef() override { return ++effect.refs; }
        STDMETHODIMP_(ULONG) Release() override {
            auto n = --effect.refs;
            if (!n)
                delete &effect;
            return n;
        }
    } inner{*this};
    IUnknown* const controlling;
    Graph relay;
    bool initialized = false, locked = false;
    UINT limit = 0, width = 0;
    static HRESULT format(IAudioMediaType* other, IAudioMediaType* request, IAudioMediaType** result) {
        if (!result)
            return E_POINTER;
        *result = nullptr;
        // The engine may propose mono input for a stereo mix. Request its
        // own channel conversion before the effect, keeping both sides equal.
        auto count = channelCount(request);
        if (other && channelCount(other) &&
            (channelCount(other) != count || sampleRate(other) != sampleRate(request))) {
            other->AddRef();
            *result = other;
            return S_FALSE;
        }
        if (!count || (other && !channelCount(other)))
            return APOERR_FORMAT_NOT_SUPPORTED;
        request->AddRef();
        *result = request;
        return S_OK;
    }
    HRESULT query(REFIID i, void** p) {
        if (!p)
            return E_POINTER;
        *p = nullptr;
        if (i == IID_IUnknown) {
            *p = static_cast<IUnknown*>(&inner);
            inner.AddRef();
            return S_OK;
        }
        if (i == __uuidof(IAudioProcessingObject))
            *p = static_cast<IAudioProcessingObject*>(this);
        else if (i == __uuidof(IAudioProcessingObjectRT))
            *p = static_cast<IAudioProcessingObjectRT*>(this);
        else if (i == __uuidof(IAudioProcessingObjectConfiguration))
            *p = static_cast<IAudioProcessingObjectConfiguration*>(this);
        else if (i == __uuidof(IAudioSystemEffects) || i == __uuidof(IAudioSystemEffects2))
            *p = static_cast<IAudioSystemEffects2*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }

  public:
    explicit Sfx(IUnknown* outer) : controlling(outer ? outer : &inner) {}
    IUnknown* identity() { return &inner; }
    STDMETHODIMP QueryInterface(REFIID i, void** p) override { return controlling->QueryInterface(i, p); }
    STDMETHODIMP_(ULONG) AddRef() override { return controlling->AddRef(); }
    STDMETHODIMP_(ULONG) Release() override { return controlling->Release(); }
    STDMETHODIMP Initialize(UINT32 bytes, BYTE* data) override {
        if (initialized)
            return APOERR_ALREADY_INITIALIZED;
        if (bytes || data) {
            if (!data || bytes < sizeof(APOInitBaseStruct))
                return E_INVALIDARG;
            const auto* init = reinterpret_cast<const APOInitBaseStruct*>(data);
            if (init->cbSize != bytes || init->clsid != effectClass)
                return E_INVALIDARG;
        }
        relay.initialize();
        initialized = true;
        return S_OK;
    }
    STDMETHODIMP GetRegistrationProperties(APO_REG_PROPERTIES** out) override {
        if (!out)
            return E_POINTER;
        auto p = static_cast<APO_REG_PROPERTIES*>(CoTaskMemAlloc(sizeof(APO_REG_PROPERTIES)));
        *out = p;
        if (!p)
            return E_OUTOFMEMORY;
        *p = {};
        p->clsid = effectClass;
        p->Flags = APO_FLAG(APO_FLAG_INPLACE | APO_FLAG_DEFAULT);
        wcscpy_s(p->szFriendlyName, L"WinPcmFork");
        wcscpy_s(p->szCopyrightInfo, L"HaoW-Tao and WinPcmFork contributors");
        p->u32MajorVersion = 1;
        p->u32MinInputConnections = p->u32MaxInputConnections = 1;
        p->u32MinOutputConnections = p->u32MaxOutputConnections = 1;
        p->u32MaxInstances = UINT32_MAX;
        p->u32NumAPOInterfaces = 1;
        p->iidAPOInterfaceList[0] = __uuidof(IAudioProcessingObject);
        return S_OK;
    }
    STDMETHODIMP IsInputFormatSupported(IAudioMediaType* out, IAudioMediaType* in,
                                        IAudioMediaType** v) override {
        return format(out, in, v);
    }
    STDMETHODIMP IsOutputFormatSupported(IAudioMediaType* in, IAudioMediaType* out,
                                         IAudioMediaType** v) override {
        return format(in, out, v);
    }
    STDMETHODIMP GetInputChannelCount(UINT32* count) override {
        if (!count)
            return E_POINTER;
        *count = width;
        return S_OK;
    }
    STDMETHODIMP GetLatency(HNSTIME* t) override {
        if (!t)
            return E_POINTER;
        *t = 0;
        return S_OK;
    }
    STDMETHODIMP GetEffectsList(GUID** ids, UINT* n, HANDLE) override {
        if (!ids || !n)
            return E_POINTER;
        *ids = nullptr;
        *n = 0;
        return S_OK;
    }
    STDMETHODIMP Reset() override {
        if (locked)
            return APOERR_APO_LOCKED;
        return S_OK;
    }
    STDMETHODIMP LockForProcess(UINT32 ni, APO_CONNECTION_DESCRIPTOR** in, UINT32 no,
                                APO_CONNECTION_DESCRIPTOR** out) override {
        if (!initialized)
            return APOERR_NOT_INITIALIZED;
        if (locked)
            return APOERR_APO_LOCKED;
        if (ni != 1 || no != 1 || !in || !out || !*in || !*out)
            return E_INVALIDARG;
        width = channelCount(in[0]->pFormat);
        if (!width || channelCount(out[0]->pFormat) != width)
            return APOERR_FORMAT_NOT_SUPPORTED;
        limit = in[0]->u32MaxFrameCount;
        if (!limit || out[0]->u32MaxFrameCount < limit)
            return E_INVALIDARG;
        auto rate = sampleRate(in[0]->pFormat);
        if (!rate || rate != sampleRate(out[0]->pFormat))
            return APOERR_FORMAT_NOT_SUPPORTED;
        UNCOMPRESSEDAUDIOFORMAT formatInfo{};
        if (FAILED(in[0]->pFormat->GetUncompressedAudioFormat(&formatInfo)))
            return APOERR_FORMAT_NOT_SUPPORTED;
        if (!relay.lane.attach(relay.id, rate, width, limit, formatInfo.dwChannelMask))
            return E_OUTOFMEMORY;
        relay.gain.initialized = false;
        locked = true;
        return S_OK;
    }
    STDMETHODIMP UnlockForProcess() override {
        if (!locked)
            return APOERR_ALREADY_UNLOCKED;
        relay.lane.detach();
        locked = false;
        return Reset();
    }
    STDMETHODIMP_(UINT32) CalcInputFrames(UINT32 n) override { return n; }
    STDMETHODIMP_(UINT32) CalcOutputFrames(UINT32 n) override { return n; }
    STDMETHODIMP_(void)
    APOProcess(UINT32 ni, APO_CONNECTION_PROPERTY** in, UINT32 no, APO_CONNECTION_PROPERTY** out) override {
        if (no != 1 || !out || !*out)
            return;
        auto& dst = *out[0];
        if (!locked || ni != 1 || !in || !*in || in[0]->u32ValidFrameCount > limit ||
            in[0]->u32BufferFlags == BUFFER_INVALID) {
            dst.u32BufferFlags = BUFFER_INVALID;
            dst.u32ValidFrameCount = 0;
            return;
        }
        const UINT frames = in[0]->u32ValidFrameCount;
        const auto* samples = reinterpret_cast<const float*>(in[0]->pBuffer);
        relay.process(frames, dst, mappings.get(), in[0]->u32BufferFlags == BUFFER_VALID ? samples : nullptr);
    }
};
class Factory final : public IClassFactory, private Lifetime {
  public:
    STDMETHODIMP QueryInterface(REFIID id, void** out) override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (id != IID_IClassFactory && id != IID_IUnknown)
            return E_NOINTERFACE;
        *out = static_cast<IClassFactory*>(this);
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override {
        auto n = --refs;
        if (!n)
            delete this;
        return n;
    }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID id, void** out) override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (outer && id != IID_IUnknown)
            return CLASS_E_NOAGGREGATION;
        auto s = new (std::nothrow) Sfx(outer);
        if (!s)
            return E_OUTOFMEMORY;
        auto inner = s->identity();
        auto hr = inner->QueryInterface(id, out);
        inner->Release();
        return hr;
    }
    STDMETHODIMP LockServer(BOOL locked) override {
        if (locked)
            ++objects;
        else
            --objects;
        return S_OK;
    }
};
} // namespace
} // namespace wpf
STDAPI DllGetClassObject(REFCLSID clsid, REFIID iid, void** p) {
    if (!p)
        return E_POINTER;
    *p = nullptr;
    if (clsid != wpf::effectClass)
        return CLASS_E_CLASSNOTAVAILABLE;
    auto f = new (std::nothrow) wpf::Factory;
    if (!f)
        return E_OUTOFMEMORY;
    auto hr = f->QueryInterface(iid, p);
    f->Release();
    return hr;
}
STDAPI DllCanUnloadNow() {
    return wpf::objects == 0 ? S_OK : S_FALSE;
}
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID) {
    using namespace wpf;
    if (reason == DLL_PROCESS_ATTACH)
        EventRegister(&provider, nullptr, nullptr, &events);
    if (reason == DLL_PROCESS_DETACH && events)
        EventUnregister(events);
    return TRUE;
}
