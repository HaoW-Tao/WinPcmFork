#pragma once
#include "Effect.h"
#include <wrl/client.h>
#include <string>
namespace wpf {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT value) {
    if (FAILED(value))
        throw value;
}
struct Module {
    HMODULE dll = nullptr;
    ComPtr<IClassFactory> factory;
    Module() = default;
    Module(const Module&) = delete;
    Module& operator=(const Module&) = delete;
    void load(const wchar_t* absolutePath) {
        if (dll)
            throw E_UNEXPECTED;
        dll = LoadLibraryExW(absolutePath, nullptr,
                             LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
        if (!dll)
            throw HRESULT_FROM_WIN32(GetLastError());
        auto p = GetProcAddress(dll, "DllGetClassObject");
        if (!p)
            throw CLASS_E_CLASSNOTAVAILABLE;
        decltype(&DllGetClassObject) get;
        static_assert(sizeof(get) == sizeof(p));
        memcpy(&get, &p, sizeof(p));
        check(get(effectClass, IID_PPV_ARGS(&factory)));
    }
    ~Module() {
        factory.Reset();
        if (dll)
            FreeLibrary(dll);
    }
};
// One host per stream. The host owns the module for the full lifetime of all its streams.
struct Stream {
    ComPtr<IAudioProcessingObject> apo;
    ComPtr<IAudioProcessingObjectConfiguration> config;
    ComPtr<IAudioProcessingObjectRT> rt;
    bool locked = false;
    Stream() = default;
    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;
    void create(Module& module) {
        check(module.factory->CreateInstance(nullptr, IID_PPV_ARGS(&apo)));
        check(apo.As(&config));
        check(apo.As(&rt));
        APOInitBaseStruct init{sizeof(init), effectClass};
        check(apo->Initialize(sizeof(init), reinterpret_cast<BYTE*>(&init)));
    }
    void start(UINT n, UINT rate = 48000, WORD channels = 2) {
        WAVEFORMATEX f{WAVE_FORMAT_IEEE_FLOAT, channels, rate, rate * channels * 4,
                       WORD(channels * 4),     32,       0};
        ComPtr<IAudioMediaType> media;
        check(CreateAudioMediaType(&f, sizeof(f), &media));
        APO_CONNECTION_DESCRIPTOR a{APO_CONNECTION_BUFFER_TYPE_EXTERNAL, 0, n, media.Get(),
                                    APO_CONNECTION_DESCRIPTOR_SIGNATURE};
        auto b = a;
        auto* i = &a;
        auto* o = &b;
        check(config->LockForProcess(1, &i, 1, &o));
        locked = true;
    }
    APO_BUFFER_FLAGS process(const float* input, float* local, UINT n,
                             APO_BUFFER_FLAGS flags = BUFFER_VALID) {
        APO_CONNECTION_PROPERTY in{reinterpret_cast<UINT_PTR>(input), n, flags,
                                   APO_CONNECTION_PROPERTY_SIGNATURE};
        APO_CONNECTION_PROPERTY out{reinterpret_cast<UINT_PTR>(local), 0, BUFFER_INVALID,
                                    APO_CONNECTION_PROPERTY_SIGNATURE};
        auto* i = &in;
        auto* o = &out;
        rt->APOProcess(1, &i, 1, &o);
        return out.u32BufferFlags;
    }
    ~Stream() {
        if (locked)
            config->UnlockForProcess();
    }
};
} // namespace wpf
