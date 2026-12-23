#pragma once
#include "Services.h"
#include <endpointvolume.h>
#include <numbers>
#include <propsys.h>

namespace setup {
using wpf::check;
using wpf::ComPtr;
inline Endpoint describe(IMMDevice* device) {
    ComPtr<IMMEndpoint> endpoint;
    check(device->QueryInterface(IID_PPV_ARGS(&endpoint)));
    EDataFlow flow{};
    check(endpoint->GetDataFlow(&flow));
    require(flow == eRender, "Expected a render endpoint");
    ComPtr<IPropertyStore> store;
    check(device->OpenPropertyStore(STGM_READ, &store));
    PROPVARIANT value{};
    check(store->GetValue(PKEY_AudioEndpoint_GUID, &value));
    struct Clear {
        PROPVARIANT& value;
        ~Clear() { PropVariantClear(&value); }
    } clear{value};
    require(value.vt == VT_LPWSTR && value.pwszVal, "Missing endpoint GUID");
    auto key = parseGuid(value.pwszVal);
    require(key.has_value(), "Invalid endpoint GUID");
    LPWSTR id{};
    check(device->GetId(&id));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> name(id, CoTaskMemFree);
    return {*key, id};
}
inline Endpoint resolve(const wstring& selected = {}) {
    auto key = parseGuid(selected);
    if (!key)
        return describe(wpf::endpoint(selected.empty() ? nullptr : selected.c_str()).Get());
    ComPtr<IMMDeviceEnumerator> devices;
    check(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&devices)));
    ComPtr<IMMDeviceCollection> list;
    check(devices->EnumAudioEndpoints(eRender, DEVICE_STATEMASK_ALL, &list));
    UINT count{};
    check(list->GetCount(&count));
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> item;
        if (FAILED(list->Item(i, &item)))
            continue;
        try {
            auto info = describe(item.Get());
            if (info.id == *key)
                return info;
        } catch (HRESULT) {
        } catch (const std::runtime_error&) {
        }
    }
    throw std::runtime_error("Render endpoint not found");
}
inline void checkConsole() {
    const auto session = wpf::self();
    require(session && session == WTSGetActiveConsoleSessionId(), "Run in the active console session");
}
inline Sample measure(const wstring& expected) {
    checkConsole();
    Sample s;
    auto device = wpf::endpoint(nullptr);
    s.endpoint = describe(device.Get()).device;
    // Never play the second test tone on a newly selected output.
    if (!expected.empty() && s.endpoint != expected)
        return s;
    ComPtr<IAudioEndpointVolume> master;
    check(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &master));
    auto readMaster = [&] {
        BOOL mute{};
        check(master->GetMute(&mute));
        check(master->GetMasterVolumeLevelScalar(&s.volume));
        s.muted = mute || s.volume <= 0;
    };
    readMaster();
    if (s.muted)
        return s;
    ComPtr<IAudioClient> client;
    check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client));
    WAVEFORMATEX* raw{};
    check(client->GetMixFormat(&raw));
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
    const auto hz = raw->nSamplesPerSec;
    const auto width = raw->nChannels;
    bool floating =
        raw->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
        (raw->wFormatTag == WAVE_FORMAT_EXTENSIBLE && raw->cbSize >= 22 &&
         reinterpret_cast<WAVEFORMATEXTENSIBLE*>(raw)->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    require(floating && raw->wBitsPerSample == 32 && hz && width && raw->nBlockAlign == width * sizeof(float),
            "Expected a float32 mix format");
    GUID group{};
    check(CoCreateGuid(&group));
    check(
        client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 6000000, 0, raw, &group));
    ComPtr<ISimpleAudioVolume> appVolume;
    check(client->GetService(IID_PPV_ARGS(&appVolume)));
    auto muted = [&] {
        BOOL mute{};
        float level{};
        check(appVolume->GetMute(&mute));
        check(appVolume->GetMasterVolume(&level));
        return mute || level <= 0;
    };
    if (muted()) {
        s.muted = true;
        return s;
    }
    ComPtr<IAudioSessionControl> session;
    ComPtr<IAudioMeterInformation> app, output;
    check(client->GetService(IID_PPV_ARGS(&session)));
    check(session.As(&app));
    check(device->Activate(__uuidof(IAudioMeterInformation), CLSCTX_ALL, nullptr, &output));
    ComPtr<IAudioRenderClient> render;
    check(client->GetService(IID_PPV_ARGS(&render)));
    UINT32 frames{};
    check(client->GetBufferSize(&frames));
    frames = std::min(frames, UINT32(hz / 2));
    require(frames >= hz / 5, "Probe buffer too short");
    BYTE* data{};
    check(render->GetBuffer(frames, &data));
    auto dst = reinterpret_cast<float*>(data);
    for (UINT32 i = 0; i < frames; ++i) {
        auto fade = std::min(1., 40. * std::min(i, frames - 1 - i) / hz);
        auto tone = float(0.00128 * fade * std::sin(2 * std::numbers::pi * 494 * i / hz));
        for (WORD ch = 0; ch < width; ++ch)
            *dst++ = ch < 2 ? tone : 0.f;
    }
    check(render->ReleaseBuffer(frames, 0));
    check(client->Start());
    const auto until = GetTickCount64() + 600;
    while (GetTickCount64() < until) {
        Sleep(12);
        float a{}, b{};
        check(app->GetPeakValue(&a));
        check(output->GetPeakValue(&b));
        s.appPeak = std::max(s.appPeak, a);
        s.outputPeak = std::max(s.outputPeak, b);
    }
    check(client->Stop());
    readMaster();
    s.muted = s.muted || muted();
    checkConsole();
    require(resolve().device == s.endpoint, "Default output changed during probe");
    return s;
}

inline int probe(bool recover, const Names& allowed, JsonObject& result) {
    Sample sample;
    bool restarted = false, approval = false;
    Names deps;
    auto report = [&] {
        number(result, L"appPeak", sample.appPeak);
        number(result, L"outputPeak", sample.outputPeak);
        number(result, L"volume", sample.volume);
        put(result, L"endpoint", sample.endpoint);
        strings(result, L"dependents", deps);
        flag(result, L"restarted", restarted);
        flag(result, L"approvalRequired", approval);
    };
    Output state = Output::Unknown;
    try {
        auto measureSameDevice = [&] { return measure(sample.endpoint); };
        state = inspect(measureSameDevice, sample);
        ServiceManager manager;
        deps = manager.dependents();
        if (recover && state == Output::Silent) {
            approval = !approved(deps, allowed);
            if (!approval) {
                Reservation reserve;
                auto services = manager.prepare(deps);
                checkConsole();
                const auto original = sample.endpoint;
                require(resolve().device == original, "Default output changed before recovery");
                {
                    StopGuard guard;
                    interrupted(services, [] {});
                }
                restarted = true;
                for (int i = 0;; ++i) {
                    Sleep(500);
                    try {
                        state = inspect(measureSameDevice, sample);
                        if (sample.endpoint != original)
                            state = Output::Unknown;
                        break;
                    } catch (HRESULT) {
                        if (i == 5)
                            throw;
                    }
                }
            }
        }
    } catch (...) {
        report();
        throw;
    }
    report();
    constexpr PCWSTR labels[] = {L"output", L"silent", L"muted", L"unknown"};
    put(result, L"status", approval ? L"approvalRequired" : labels[int(state)]);
    return approval ? 4 : int(state);
}
} // namespace setup
