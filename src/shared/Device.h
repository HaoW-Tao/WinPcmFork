#pragma once
#include "winpcmfork.h"
#include "Control.h"
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <audioclient.h>
#include <wrl/client.h>
#include <memory>
#include <vector>
#include <algorithm>
#include <thread>
#include <atomic>

namespace wpf {
using Microsoft::WRL::ComPtr;
inline void check(HRESULT hr) {
    if (FAILED(hr))
        throw hr;
}
inline HRESULT failure() {
    try {
        throw;
    } catch (HRESULT hr) {
        return hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}
inline DWORD self() {
    DWORD sid = MAXDWORD;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &sid))
        throw HRESULT_FROM_WIN32(GetLastError());
    return sid;
}
inline ComPtr<IMMDevice> endpoint(PCWSTR id) {
    ComPtr<IMMDeviceEnumerator> e;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e)));
    ComPtr<IMMDevice> device;
    check(id ? e->GetDevice(id, &device) : e->GetDefaultAudioEndpoint(eRender, eConsole, &device));
    return device;
}
inline std::wstring deviceId(PCWSTR id) {
    LPWSTR p = nullptr;
    check(endpoint(id)->GetId(&p));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(p, CoTaskMemFree);
    return p;
}
struct Handle {
    HANDLE h = nullptr;
    explicit Handle(HANDLE value = nullptr) : h(value) {}
    Handle(const Handle&) = delete;
    ~Handle() {
        if (h)
            CloseHandle(h);
    }
    operator HANDLE() const { return h; }
};
} // namespace wpf
