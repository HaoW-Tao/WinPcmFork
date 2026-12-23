#pragma once
#include "Device.h"
#include <map>
#include <mutex>
#include <set>

namespace wpf {
using Gains = decltype(Route::gains);
using Levels = std::map<std::wstring, Gains>;

// Callbacks own their signal and never access a dying router or call back into
// the audio manager. The MTA thread performs all registration and reconciliation.
class Notifications final : public IMMNotificationClient,
                            public IAudioSessionNotification,
                            public IAudioSessionEvents {
    std::atomic<ULONG> refs{1};
    HRESULT changed() noexcept {
        SetEvent(wake);
        return S_OK;
    }

  public:
    Handle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    std::wstring id;
    std::atomic<bool> rebind{};
    std::mutex lock;
    std::vector<ComPtr<IAudioSessionControl>> created;
    STDMETHODIMP_(ULONG) AddRef() override { return ++refs; }
    STDMETHODIMP_(ULONG) Release() override {
        const auto n = --refs;
        if (!n)
            delete this;
        return n;
    }
    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out)
            return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == __uuidof(IMMNotificationClient))
            *out = static_cast<IMMNotificationClient*>(this);
        else if (iid == __uuidof(IAudioSessionNotification))
            *out = static_cast<IAudioSessionNotification*>(this);
        else if (iid == __uuidof(IAudioSessionEvents))
            *out = static_cast<IAudioSessionEvents*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR next) override {
        if (flow == eRender && role == eConsole && (!next || _wcsicmp(id.c_str(), next)))
            rebind = true;
        return S_OK;
    }
    STDMETHODIMP OnSessionCreated(IAudioSessionControl* session) override {
        try {
            // A newly created session can precede its enumerator entry.
            std::lock_guard guard(lock);
            if (session)
                created.emplace_back(session);
        } catch (...) {
            changed();
            return failure();
        }
        return changed();
    }
    STDMETHODIMP OnDisplayNameChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    STDMETHODIMP OnIconPathChanged(LPCWSTR, LPCGUID) override { return S_OK; }
    STDMETHODIMP OnGroupingParamChanged(LPCGUID, LPCGUID) override { return S_OK; }
    STDMETHODIMP OnSimpleVolumeChanged(float, BOOL, LPCGUID) override { return changed(); }
    STDMETHODIMP OnChannelVolumeChanged(DWORD, float*, DWORD, LPCGUID) override { return changed(); }
    STDMETHODIMP OnStateChanged(AudioSessionState) override { return changed(); }
    STDMETHODIMP OnSessionDisconnected(AudioSessionDisconnectReason) override { return changed(); }
};

struct Sessions {
    ComPtr<IMMDeviceEnumerator> devices;
    ComPtr<IAudioSessionManager2> manager;
    ComPtr<Notifications> notify;
    std::map<std::wstring, ComPtr<IAudioSessionControl>> watched;
    bool deviceRegistered{}, managerRegistered{};

    void open(LPCWSTR id, Notifications* callbacks) {
        auto device = endpoint(id);
        check(device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, &manager));
        if (!callbacks)
            return;
        notify = callbacks;
        check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)));
        check(devices->RegisterEndpointNotificationCallback(notify.Get()));
        deviceRegistered = true;
        check(manager->RegisterSessionNotification(notify.Get()));
        managerRegistered = true;
    }
    ~Sessions() {
        if (deviceRegistered)
            devices->UnregisterEndpointNotificationCallback(notify.Get());
        if (managerRegistered)
            manager->UnregisterSessionNotification(notify.Get());
        for (auto& [id, raw] : watched)
            raw->UnregisterAudioSessionNotification(notify.Get());
    }
    Levels read(bool refresh) {
        Levels levels;
        ComPtr<IAudioSessionEnumerator> list;
        check(manager->GetSessionEnumerator(&list));
        int count = 0;
        check(list->GetCount(&count)); // Arms notifications after RegisterSessionNotification.
        std::vector<ComPtr<IAudioSessionControl>> sessions;
        if (notify) {
            std::lock_guard guard(notify->lock);
            sessions.swap(notify->created);
        }
        for (int i = 0; i < count; ++i) {
            ComPtr<IAudioSessionControl> raw;
            if (SUCCEEDED(list->GetSession(i, &raw)))
                sessions.push_back(std::move(raw));
        }
        std::set<std::wstring> seen;
        for (auto& raw : sessions) {
            ComPtr<IAudioSessionControl2> control;
            ComPtr<ISimpleAudioVolume> volume;
            if (FAILED(raw.As(&control)) || FAILED(raw.As(&volume)))
                continue;
            LPWSTR instance = nullptr;
            if (FAILED(control->GetSessionInstanceIdentifier(&instance)) || !instance)
                continue;
            std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(instance, CoTaskMemFree);
            AudioSessionState state{};
            if (FAILED(control->GetState(&state)) || state == AudioSessionStateExpired ||
                !seen.emplace(instance).second)
                continue;
            if (notify) {
                auto [it, inserted] = watched.try_emplace(instance, raw);
                if (inserted && FAILED(raw->RegisterAudioSessionNotification(notify.Get())))
                    watched.erase(it);
            }
            float level = 0;
            BOOL muted = TRUE;
            if (FAILED(volume->GetMasterVolume(&level)) || FAILED(volume->GetMute(&muted)))
                continue;
            // Rediscover streams that predate our AudioSrv trace.
            if (refresh && state == AudioSessionStateActive)
                volume->SetMasterVolume(level, nullptr);
            Gains g;
            g.fill(1);
            ComPtr<IChannelAudioVolume> channels;
            UINT n = 0;
            if (SUCCEEDED(raw.As(&channels)) && SUCCEEDED(channels->GetChannelCount(&n)) && n &&
                n <= g.size()) {
                if (FAILED(channels->GetAllVolumes(n, g.data())))
                    continue;
                if (n == 1)
                    g.fill(g[0]);
            }
            for (auto& v : g)
                v = muted || !validVolume(level) || !validVolume(v) ? 0.f : v * level;
            levels.emplace(instance, g);
        }
        for (auto it = watched.begin(); it != watched.end();) {
            if (!seen.contains(it->first)) {
                it->second->UnregisterAudioSessionNotification(notify.Get());
                it = watched.erase(it);
            } else
                ++it;
        }
        return levels;
    }
};

// Open one silent stream after the trace is live. Its SFX initialization can
// publish the mappings to effects already running in the same audio engine.
inline void bootstrap(LPCWSTR id, CaptureHeader& capture) {
    auto device = endpoint(id);
    ComPtr<IAudioClient> client;
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client));
    WAVEFORMATEX* raw{};
    check(client->GetMixFormat(&raw));
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
    GUID group{};
    check(CoCreateGuid(&group));
    const auto before = capture.apoConnected.load();
    check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 0, 0, raw, &group));
    ComPtr<IAudioRenderClient> render;
    check(client->GetService(IID_PPV_ARGS(&render)));
    UINT32 frames{};
    check(client->GetBufferSize(&frames));
    BYTE* data{};
    check(render->GetBuffer(frames, &data));
    check(render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT));
    check(client->Start());
    const auto end = GetTickCount64() + 150;
    while (!before && !capture.apoConnected.load() && GetTickCount64() < end)
        Sleep(2);
    client->Stop();
}
} // namespace wpf
