#include "Device.h"
using namespace wpf;

struct Player {
    Handle wake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    Handle stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle started{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    std::thread worker;
    std::atomic<HRESULT> status{E_PENDING};
    std::wstring id, label;
    GUID group{};
    // Publish volume and mute in one lock-free snapshot.
    static_assert(std::atomic<UINT64>::is_always_lock_free && std::atomic<HRESULT>::is_always_lock_free);
    std::atomic<UINT64> cachedVolumeAndMute{};
    void cache(float volume, BOOL mute) noexcept {
        cachedVolumeAndMute.store(std::bit_cast<UINT32>(volume) | (UINT64(!!mute) << 32));
    }

    void play(bool muted) {
        ComPtr<ISimpleAudioVolume> mixer;
        auto device = endpoint(id.c_str());
        ComPtr<IAudioClient> client;
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client));
        WAVEFORMATEX* p = nullptr;
        check(client->GetMixFormat(&p));
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> fmt(p, CoTaskMemFree);
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_NOPERSIST | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, 0, p,
                                 &group));
        check(client->SetEventHandle(wake));
        UINT size = 0;
        check(client->GetBufferSize(&size));
        ComPtr<IAudioRenderClient> render;
        check(client->GetService(IID_PPV_ARGS(&render)));
        if (!label.empty()) {
            ComPtr<IAudioSessionControl> session;
            check(client->GetService(IID_PPV_ARGS(&session)));
            check(session->SetDisplayName(label.c_str(), nullptr));
            check(client->GetService(IID_PPV_ARGS(&mixer)));
            check(mixer->SetMute(muted, nullptr));
        }
        ULONGLONG nextPoll = 0;
        auto fill = [&] {
            if (mixer && GetTickCount64() >= nextPoll) {
                float volume{};
                BOOL mute{};
                check(mixer->GetMasterVolume(&volume));
                check(mixer->GetMute(&mute));
                cache(volume, mute);
                nextPoll = GetTickCount64() + 50;
            }
            UINT pad = 0;
            check(client->GetCurrentPadding(&pad));
            if (pad >= size)
                return;
            BYTE* data = nullptr;
            check(render->GetBuffer(size - pad, &data));
            memset(data, 0, size_t(size - pad) * p->nBlockAlign);
            check(render->ReleaseBuffer(size - pad, 0));
        };
        fill();
        check(client->Start());
        status = S_OK;
        SetEvent(started);
        HANDLE events[]{stop, wake};
        while (WaitForMultipleObjects(2, events, FALSE, INFINITE) == WAIT_OBJECT_0 + 1)
            fill();
        client->Stop();
    }
    virtual void ended() {}
    HRESULT start(PCWSTR device, PCWSTR name, bool muted, DWORD timeout = INFINITE) {
        if (!wake || !stop || !started)
            return E_OUTOFMEMORY;
        id = deviceId(device);
        if (name)
            label = name;
        check(CoCreateGuid(&group));
        worker = std::thread([this, muted] {
            auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(hr)) {
                try {
                    play(muted);
                } catch (...) {
                    status = failure();
                }
                CoUninitialize();
            } else
                status = hr;
            ended();
            SetEvent(started);
        });
        if (WaitForSingleObject(started, timeout) != WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
        return status.load();
    }
    void join() {
        if (worker.joinable()) {
            SetEvent(stop);
            worker.join();
        }
    }
    virtual ~Player() { join(); }
};

struct WPF_Receiver final : Player {
    Section<ControlPage> view;
    UINT64 generation{};
    DWORD pid = GetCurrentProcessId();
    bool owner = false;
    void ended() override {
        if (owner && view.page->header.routerGeneration.load() == generation &&
            view.page->header.broker.load() == pid) {
            view.page->header.ready.store(0);
            view.page->header.broker.store(0);
        }
        owner = false;
    }
    ~WPF_Receiver() override {
        join();
        ended();
    }
};
struct WPF_Mixer final : Player {
    ~WPF_Mixer() override { join(); }
};

HRESULT WINAPI WPF_StartReceiver(LPCWSTR id, DWORD timeout, WPF_Receiver** result) {
    if (!result)
        return E_POINTER;
    *result = nullptr;
    try {
        if (self() != 0)
            return E_ACCESSDENIED;
        auto r = std::make_unique<WPF_Receiver>();
        if (FAILED(r->view.map(controlName, FILE_MAP_WRITE)))
            return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        auto h = &r->view.page->header;
        r->generation = h->routerGeneration.load();
        if (!h->live(GetTickCount64()))
            return HRESULT_FROM_WIN32(ERROR_NOT_READY);
        DWORD empty = 0;
        if (!h->broker.ref().compare_exchange_strong(empty, r->pid))
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        r->owner = true;
        h->ready.store(0);
        auto start = GetTickCount64();
        check(r->start(id, nullptr, false, timeout));
        while (!h->ready.load()) {
            check(r->status.load());
            if (h->routerGeneration.load() != r->generation || !h->live(GetTickCount64()))
                return HRESULT_FROM_WIN32(ERROR_NOT_READY);
            if (timeout != INFINITE && GetTickCount64() - start >= timeout)
                return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
            Sleep(5);
        }
        *result = r.release();
        return S_OK;
    } catch (...) {
        return failure();
    }
}
void WINAPI WPF_StopReceiver(WPF_Receiver* r) {
    delete r;
}

HRESULT WINAPI WPF_StartMixer(LPCWSTR id, LPCWSTR label, BOOL muted, WPF_Mixer** result) {
    if (!result)
        return E_POINTER;
    *result = nullptr;
    if (!label || !*label)
        return E_INVALIDARG;
    try {
        auto m = std::make_unique<WPF_Mixer>();
        check(m->start(id, label, !!muted));
        *result = m.release();
        return S_OK;
    } catch (...) {
        return failure();
    }
}
HRESULT WINAPI WPF_ReadMixer(WPF_Mixer* m, float* volume, BOOL* mute) {
    if (!m || !volume || !mute)
        return E_POINTER;
    auto hr = m->status.load();
    if (SUCCEEDED(hr)) {
        const auto pair = m->cachedVolumeAndMute.load();
        *volume = std::bit_cast<float>(UINT32(pair));
        *mute = BOOL(pair >> 32);
    }
    return hr;
}
void WINAPI WPF_StopMixer(WPF_Mixer* m) {
    delete m;
}
