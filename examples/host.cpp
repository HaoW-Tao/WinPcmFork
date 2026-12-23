#include "Device.h"
#include "Wave.h"
#include <cstdio>
#include <cwchar>
static void WINAPI show(void*, DWORD sid, DWORD pid, const GUID* key, LPCWSTR, BOOL mapped) {
    wprintf(L"Session %lu, PID %lu, stream %08lx, %s\n", sid, pid, key->Data1,
            mapped ? L"assigned" : L"pending");
}
static std::atomic<bool> done{};
static BOOL WINAPI stopCapture(DWORD event) {
    if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
        return FALSE;
    done = true;
    return TRUE;
}
static DWORD unsignedValue(PCWSTR value) {
    wchar_t* end{};
    errno = 0;
    auto n = wcstoul(value, &end, 10);
    if (errno || *end || *value < L'0' || *value > L'9')
        throw std::invalid_argument("Expected an unsigned integer");
    return n;
}
static HRESULT tapCommand(int argc, wchar_t** argv) {
    try {
        WPF_TapFilter filter{sizeof(filter)};
        DWORD seconds{};
        PCWSTR path = nullptr, device = nullptr;
        for (int i = 2; i < argc; i += 2) {
            if (i + 1 == argc || !*argv[i + 1])
                return E_INVALIDARG;
            auto value = argv[i + 1];
            if (!wcscmp(argv[i], L"--pid"))
                filter.pid = unsignedValue(value);
            else if (!wcscmp(argv[i], L"--session"))
                filter.sessionId = unsignedValue(value);
            else if (!wcscmp(argv[i], L"--seconds"))
                seconds = unsignedValue(value);
            else if (!wcscmp(argv[i], L"--out"))
                path = value;
            else if (!wcscmp(argv[i], L"--device"))
                device = value;
            else
                return E_INVALIDARG;
        }
        WPF_Router* host{};
        wpf::check(WPF_StartRouter(device, &host));
        std::unique_ptr<WPF_Router, decltype(&WPF_StopRouter)> router(host, WPF_StopRouter);
        WPF_Tap* sub{};
        wpf::check(WPF_OpenTap(host, &filter, &sub));
        std::unique_ptr<WPF_Tap, decltype(&WPF_CloseTap)> tap(sub, WPF_CloseTap);
        if (!SetConsoleCtrlHandler(stopCapture, TRUE))
            return HRESULT_FROM_WIN32(GetLastError());
        struct Cleanup {
            ~Cleanup() { SetConsoleCtrlHandler(stopCapture, FALSE); }
        } cleanup;
        Wave file;
        GUID recording{};
        std::vector<float> pcm(4096);
        const auto start = GetTickCount64();
        ULONGLONG next = start;
        auto report = [&] {
            WPF_TapStats stats{};
            wpf::check(WPF_GetTapStats(sub, &stats));
            wprintf(L"Active %u, packets %llu, frames %llu, dropped %llu packets / %llu frames\n",
                    stats.activeStreams, stats.packetsDelivered, stats.framesDelivered, stats.packetsDropped,
                    stats.framesDropped);
            fflush(stdout);
            return stats.packetsDelivered;
        };
        while (!done && (!seconds || GetTickCount64() - start < 1000ull * seconds)) {
            if (GetTickCount64() >= next) {
                wpf::check(WPF_VisitStreams(host, show, nullptr));
                report();
                next = GetTickCount64() + 1000;
            }
            WPF_Packet packet{};
            auto hr = WPF_ReadTap(sub, &packet, pcm.data(), UINT32(pcm.size()), 100);
            if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) {
                pcm.resize(size_t(packet.frames) * packet.channels);
                continue;
            }
            wpf::check(hr);
            if (hr == S_FALSE || !path)
                continue;
            if (recording == GUID_NULL) {
                recording = packet.streamGuid;
                wchar_t id[40]{};
                StringFromGUID2(recording, id, 40);
                wprintf(L"Recording PID %lu, stream %s, %u Hz, %u channels to %s\n", packet.pid, id,
                        packet.sampleRate, packet.channels, path);
            }
            if (recording == packet.streamGuid)
                file.append(path, packet, pcm.data());
        }
        file.finish();
        return report() ? S_OK : HRESULT_FROM_WIN32(ERROR_NO_DATA);
    } catch (const std::exception& e) {
        fwprintf(stderr, L"%hs\n", e.what());
        return E_FAIL;
    } catch (...) {
        return wpf::failure();
    }
}
int wmain(int argc, wchar_t** argv) {
    if (argc < 2 || (argc > 3 && wcscmp(argv[1], L"tap"))) {
        puts("WinPcmForkCli router|receiver|mixer [endpoint-id]\nWinPcmForkCli tap [--pid N] [--session N] "
             "[--out file.wav] [--seconds N] [--device id]");
        return 2;
    }
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
        return 1;
    LPCWSTR endpoint = argc == 3 ? argv[2] : nullptr;
    HRESULT hr = E_INVALIDARG;
    if (!wcscmp(argv[1], L"tap"))
        hr = tapCommand(argc, argv);
    else if (!wcscmp(argv[1], L"router")) {
        WPF_Router* router = nullptr;
        hr = WPF_StartRouter(endpoint, &router);
        if (SUCCEEDED(hr)) {
            wprintf(L"Commands: attach ID, detach ID, volume ID 0..1 mute(0|1), list, quit\n");
            wchar_t cmd[256];
            while (fgetws(cmd, 256, stdin)) {
                DWORD id = 0;
                float level = 0;
                int mute = 0;
                if (swscanf_s(cmd, L"attach %lu", &id) == 1)
                    hr = WPF_Attach(router, id);
                else if (swscanf_s(cmd, L"detach %lu", &id) == 1)
                    hr = WPF_Detach(router, id);
                else if (swscanf_s(cmd, L"volume %lu %f %d", &id, &level, &mute) == 3)
                    hr = WPF_SetVolume(router, id, level, mute);
                else if (!wcsncmp(cmd, L"quit", 4))
                    break;
                else
                    hr = WPF_VisitStreams(router, show, nullptr);
                WPF_Status status{};
                WPF_GetStatus(router, &status);
                wprintf(
                    L"result=%08lx ready=%d console=%lu secondary=%lu pending=%lu overflow=%lu errors=%lu\n",
                    hr, status.receiverReady, status.consoleStreams, status.secondaryStreams,
                    status.pendingStreams, status.overflows, status.lostEvents);
            }
            WPF_StopRouter(router);
        }
    } else if (!wcscmp(argv[1], L"receiver")) {
        WPF_Receiver* receiver = nullptr;
        hr = WPF_StartReceiver(endpoint, 5000, &receiver);
        if (SUCCEEDED(hr)) {
            getwchar();
            WPF_StopReceiver(receiver);
        }
    } else if (!wcscmp(argv[1], L"mixer")) {
        WPF_Mixer* mixer = nullptr;
        hr = WPF_StartMixer(endpoint, L"Desktop volume", TRUE, &mixer);
        if (SUCCEEDED(hr)) {
            wprintf(L"Adjust the Windows mixer, press Enter to read the level or q to quit.\n");
            wchar_t input[64];
            while (fgetws(input, 64, stdin) && *input != 'q') {
                float level = 0;
                BOOL mute = FALSE;
                hr = WPF_ReadMixer(mixer, &level, &mute);
                if (FAILED(hr))
                    break;
                wprintf(L"volume=%.3f mute=%d\n", level, mute);
            }
            WPF_StopMixer(mixer);
        }
    }
    if (FAILED(hr))
        fwprintf(stderr, L"HRESULT=%08lx\n", hr);
    CoUninitialize();
    return FAILED(hr);
}
