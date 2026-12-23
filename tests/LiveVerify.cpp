// Manual live qualification only. Never register this executable with CTest.
#include "setup/EffectsPolicy.h"
#include "Fidelity.h"
#include <cstdio>
#include <numeric>
using namespace wpf;
using namespace setup;
using namespace qualification;

namespace {
struct Tone {
    ComPtr<IAudioClient> client;
    ComPtr<IAudioRenderClient> render;
    ComPtr<ISimpleAudioVolume> volume;
    ComPtr<IChannelAudioVolume> channels;
    wstring instance;
    UINT32 rate{}, width{}, capacity{};
    size_t cursor{};
    std::atomic<HRESULT> health{S_OK};
    std::jthread worker;

    void fill() {
        UINT32 padded{};
        check(client->GetCurrentPadding(&padded));
        if (padded >= capacity)
            return;
        const auto frames = capacity - padded;
        BYTE* bytes{};
        check(render->GetBuffer(frames, &bytes));
        auto pcm = reinterpret_cast<float*>(bytes);
        for (UINT32 i = 0; i < frames; ++i, ++cursor) {
            *pcm++ = tone(1000, cursor, rate);
            *pcm++ = tone(1500, cursor, rate);
            for (UINT32 c = 2; c < width; ++c)
                *pcm++ = 0;
        }
        check(render->ReleaseBuffer(frames, 0));
    }
    void configure(float level, bool muted, float left, float right) {
        check(volume->SetMasterVolume(level, nullptr));
        check(volume->SetMute(muted, nullptr));
        UINT n{};
        check(channels->GetChannelCount(&n));
        require(n >= 2, "The session does not support stereo channel volume");
        std::vector<float> gains(n, 1.f);
        gains[0] = left;
        gains[1] = right;
        check(channels->SetAllVolumes(n, gains.data(), nullptr));
        float actual{};
        BOOL mute{};
        check(volume->GetMasterVolume(&actual));
        check(volume->GetMute(&mute));
        check(channels->GetAllVolumes(n, gains.data()));
        require(!!mute == muted && std::abs(actual - level) < 1e-5f && std::abs(gains[0] - left) < 1e-5f &&
                    std::abs(gains[1] - right) < 1e-5f,
                "Mixer state readback mismatch");
    }
    void start(const wstring& id) {
        auto device = endpoint(id.c_str());
        check(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client));
        WAVEFORMATEX* raw{};
        check(client->GetMixFormat(&raw));
        std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> format(raw, CoTaskMemFree);
        width = raw->nChannels;
        rate = raw->nSamplesPerSec;
        require(width >= 2 && rate > 3000 && raw->wBitsPerSample == 32 && raw->nBlockAlign == width * 4 &&
                    (raw->wFormatTag == WAVE_FORMAT_IEEE_FLOAT ||
                     (raw->wFormatTag == WAVE_FORMAT_EXTENSIBLE && raw->cbSize >= 22 &&
                      reinterpret_cast<WAVEFORMATEXTENSIBLE*>(raw)->SubFormat ==
                          KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)),
                "A stereo or multichannel float32 default mix format is required");
        GUID group{};
        check(CoCreateGuid(&group));
        check(client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_NOPERSIST, 600000, 0, raw,
                                 &group));
        check(client->GetBufferSize(&capacity));
        check(client->GetService(IID_PPV_ARGS(&render)));
        check(client->GetService(IID_PPV_ARGS(&volume)));
        ComPtr<IAudioSessionControl> session;
        ComPtr<IAudioSessionControl2> control;
        check(client->GetService(IID_PPV_ARGS(&session)));
        check(session.As(&channels));
        check(session.As(&control));
        LPWSTR name{};
        check(control->GetSessionInstanceIdentifier(&name));
        std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> freeName(name, CoTaskMemFree);
        instance = name;
        configure(1, false, 1, 1);
        fill();
        check(client->Start());
        worker = std::jthread([this](std::stop_token stop) {
            auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (FAILED(hr)) {
                health = hr;
                return;
            }
            try {
                while (!stop.stop_requested()) {
                    fill();
                    Sleep(3);
                }
            } catch (...) {
                health = failure();
            }
            CoUninitialize();
        });
    }
    ~Tone() {
        if (worker.joinable()) {
            worker.request_stop();
            worker.join();
        }
        if (client)
            client->Stop();
    }
};

struct Reader {
    WPF_Tap* tap;
    WPF_Packet packet{};
    std::vector<float> pcm = std::vector<float>(4096);
    bool read(DWORD timeout) {
        auto hr = WPF_ReadTap(tap, &packet, pcm.data(), UINT32(pcm.size()), timeout);
        if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) {
            pcm.resize(size_t(packet.frames) * packet.channels);
            hr = WPF_ReadTap(tap, &packet, pcm.data(), UINT32(pcm.size()), 0);
        }
        check(hr);
        return hr == S_OK;
    }
    WPF_TapStats stats() const {
        WPF_TapStats s{};
        check(WPF_GetTapStats(tap, &s));
        return s;
    }
};

struct Mode {
    float level;
    bool mute;
    float left, right;
};
bool measureMode(Tone& source, Reader& reader, const GUID& stream, const Mode& mode, JsonArray& states) {
    source.configure(mode.level, mode.mute, mode.left, mode.right);
    const auto start = GetTickCount64();
    while (GetTickCount64() - start < 180)
        reader.read(10);
    const auto baseline = reader.stats();
    std::vector<float> l, r;
    UINT32 packets{}, silent{}, gaps{};
    UINT64 nextFrame{};
    while (GetTickCount64() - start < 600) {
        check(source.health.load());
        if (!reader.read(20))
            continue;
        const auto& p = reader.packet;
        require(p.streamGuid == stream && p.pid == GetCurrentProcessId() && p.channels == source.width &&
                    p.sampleRate == source.rate,
                "Captured stream or format changed");
        if ((packets && nextFrame != p.framePosition) || (p.flags & WPF_PACKET_DISCONTINUITY))
            ++gaps;
        nextFrame = p.framePosition + p.frames;
        ++packets;
        const bool zero = p.flags & WPF_PACKET_SILENT;
        if (zero)
            ++silent;
        for (UINT32 i = 0; i < p.frames; ++i) {
            const auto index = size_t(i) * p.channels;
            l.push_back(zero ? 0 : reader.pcm[index]);
            r.push_back(zero ? 0 : reader.pcm[index + 1]);
        }
    }
    const auto dropped = reader.stats().packetsDropped - baseline.packetsDropped;
    // Reduce to whole periods for both tones (500 Hz common fundamental).
    const size_t block = source.rate / std::gcd(source.rate, 500u);
    const auto n = l.size() / block * block;
    const auto left = analyze({l.data(), n}, 1000, source.rate);
    const auto right = analyze({r.data(), n}, 1500, source.rate);
    const bool pass = n >= source.rate / 3 && !gaps && !silent && !dropped && left.valid() && right.valid();
    JsonObject row;
    number(row, L"volume", mode.level);
    flag(row, L"mute", mode.mute);
    number(row, L"channelL", mode.left);
    number(row, L"channelR", mode.right);
    number(row, L"rmsL", left.rms);
    number(row, L"rmsR", right.rms);
    number(row, L"peakL", left.peak);
    number(row, L"peakR", right.peak);
    number(row, L"tone1000L", left.magnitude);
    number(row, L"tone1500R", right.magnitude);
    number(row, L"maxAbsDiff", std::max(left.maxAbsDiff, right.maxAbsDiff));
    number(row, L"packets", packets);
    number(row, L"frames", double(l.size()));
    number(row, L"analyzedFrames", double(n));
    number(row, L"droppedPackets", double(dropped));
    number(row, L"silentPackets", silent);
    number(row, L"discontinuities", gaps);
    flag(row, L"pass", pass);
    states.Append(row);
    return pass;
}

void verify(JsonObject& report) {
    put(report, L"stage", L"A");
    const auto id = deviceId(nullptr);
    put(report, L"device", id);
    Tone source;
    source.start(id);
    Sleep(200);
    check(source.health.load());
    require(deviceId(nullptr) == id, "Default render endpoint changed");
    WPF_Router* host{};
    check(WPF_StartRouter(id.c_str(), &host));
    std::unique_ptr<WPF_Router, decltype(&WPF_StopRouter)> router(host, WPF_StopRouter);
    // The bootstrap ping shares our PID. Require the original session instance.
    WPF_TapFilter filter{sizeof(filter), 0, GetCurrentProcessId(), GUID_NULL, source.instance.c_str()};
    WPF_Tap* sub{};
    check(WPF_OpenTap(host, &filter, &sub));
    std::unique_ptr<WPF_Tap, decltype(&WPF_CloseTap)> tap(sub, WPF_CloseTap);
    Reader reader{sub};
    const auto deadline = GetTickCount64() + 4000;
    bool captured = false;
    while (GetTickCount64() < deadline && !captured) {
        check(source.health.load());
        captured =
            reader.read(100) && reader.packet.pid == filter.pid && !(reader.packet.flags & WPF_PACKET_SILENT);
    }
    WPF_Status status{};
    check(WPF_GetStatus(host, &status));
    flag(report, L"apoConnected", !!status.apoConnected);
    flag(report, L"preExistingCaptured", captured);
    require(status.apoConnected && captured, "Test A failed: missing APO connection or pre-existing stream");
    auto stream = reader.packet.streamGuid;
    put(report, L"streamGuid", guid(stream));
    number(report, L"sampleRate", source.rate);
    put(report, L"stage", L"B");
    JsonArray states;
    report.SetNamedValue(L"states", states);
    bool fidelity = true;
    constexpr Mode modes[] = {
        {1, false, 1, 1}, {0.5f, false, 1, 1}, {0, false, 1, 1}, {1, true, 1, 1}, {1, false, 0.2f, 0.8f}};
    for (auto mode : modes) {
        require(deviceId(nullptr) == id, "Default endpoint changed during qualification");
        fidelity &= measureMode(source, reader, stream, mode, states);
    }
    flag(report, L"fidelity", fidelity);

    put(report, L"stage", L"C");
    WPF_Mixer* strip{};
    check(WPF_StartMixer(id.c_str(), L"WinPcmFork qualification", TRUE, &strip));
    std::unique_ptr<WPF_Mixer, decltype(&WPF_StopMixer)> mixer(strip, WPF_StopMixer);
    struct Visit {
        GUID expected;
        bool seen{};
        unsigned count{};
    } visit{stream};
    check(WPF_VisitStreams(
        host,
        [](void* ctx, DWORD, DWORD pid, const GUID* key, LPCWSTR, BOOL) {
            auto& v = *static_cast<Visit*>(ctx);
            ++v.count;
            if (pid == GetCurrentProcessId() && *key == v.expected)
                v.seen = true;
        },
        &visit));
    bool healthy = true, concurrent = false;
    for (int i = 0; i < 4; ++i) {
        float level{};
        BOOL muted{};
        check(WPF_ReadMixer(strip, &level, &muted));
        healthy &= muted && validVolume(level);
        if (reader.read(50) && reader.packet.streamGuid == stream)
            concurrent = true;
        Sleep(50);
    }
    check(source.health.load());
    check(WPF_GetStatus(host, &status));
    flag(report, L"mixerHealthy", healthy);
    flag(report, L"concurrentCapture", concurrent);
    flag(report, L"visitedTestStream", visit.seen);
    number(report, L"streams", visit.count);
    flag(report, L"rebindRequired", !!status.rebindRequired);
    require(healthy && visit.seen && concurrent && !status.rebindRequired && deviceId(nullptr) == id,
            "Test C failed: mixer, enumeration or default endpoint changed");
    if (!fidelity)
        put(report, L"stage", L"B");
    require(fidelity, "Test B failed: one or more states failed pre-mix fidelity");
    put(report, L"stage", L"complete");
}
} // namespace

int main() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        JsonObject report;
        bool success = false;
        try {
            verify(report);
            success = true;
        } catch (...) {
            put(report, L"error", winrt::to_hstring(diagnostic()).c_str());
        }
        flag(report, L"pass", success);
        puts(winrt::to_string(report.Stringify()).c_str());
        return success ? 0 : 1;
    } catch (...) {
        puts("{\"pass\":false,\"error\":\"Unable to initialize live verifier\"}");
        return 1;
    }
}
