# WinPcmFork

[简体中文](README.zh-CN.md) · [Integration](docs/integration.md) · [Verification](docs/verification.md) · [C API](include/winpcmfork.h) · [MIT](LICENSE)

WinPcmFork is a Windows x64 library for capturing pre-mix, per-application float32 PCM from shared-mode playback streams.

It requires no virtual audio driver and does not inject DLLs into target processes.

By registering a pass-through component at the front of the per-stream processing chain inside `audiodg.exe`, WinPcmFork reads interleaved float32 samples upstream of per-app volume attenuation, mute controls, and endpoint mixing. Streams can be filtered by PID, audio session instance, stream GUID, or Windows session ID. Streams that started playing before the capture router launched are picked up without restarting the application, and streams muted in Windows Volume Mixer still yield their original pre-mix samples.

## Architecture

The Windows audio engine (`audiodg.exe`) runs a per-stream processing chain (`SFX APO`) for each shared-mode render stream. WinPcmFork places `WinPcmForkEffect.dll` at the beginning of that chain on the configured playback endpoint. The component does not alter audio samples; during normal pass-through, it copies subscribed streams into named shared-memory ring buffers.

```text
Application (WASAPI shared-mode playback, unmodified)
  │
  ▼  float32 PCM
audiodg.exe (Windows Audio Engine)
  │
  ├─ 1. Stream format alignment
  │
  ├─ 2. WinPcmForkEffect.dll (SFX chain front, pass-through)
  │      ├─ Pre-mix tap  ──► Capture.v1 shared rings ──► WPF_ReadTap()
  │      └─ Optional mix ──► Session 0 receiver (WPF_StartReceiver)
  │
  ├─ 3. Existing third-party SFX components (preserved in order)
  │
  ├─ 4. Per-app Volume Mixer (gain / mute) and session policy gain
  │
  └─ 5. Endpoint mixer ──► audio driver / speakers or headphones

Stream identity correlation (host process WinPcmFork.dll)
  AudioSrv ETW (StreamGUID ↔ PID / Session) ──► Control.v1 (engine RO)
```

Three components coordinate at runtime:

- **Endpoint registration and rollback**: `WinPcmForkSetup.exe` prepends `WinPcmForkEffect.dll` to the target endpoint's composite SFX chain while keeping existing vendor plugins in order. Uninstalling restores the recorded registry state and chain order.
- **Stream identity correlation**: When `audiodg.exe` initializes an APO instance for a stream, the thread's ETW `ActivityId` matches the `StreamGUID` emitted in `AudioSrv` `StreamVolumeChange` events. `WinPcmFork.dll` subscribes to those ETW events, maps each `StreamGUID` to its `PID`, audio session instance, and Windows session ID, and publishes routing state in `Global\WinPcmFork.Control.v1` (mapped read-only by `audiodg.exe`). To bind streams that were already active before `WPF_StartRouter`, the router briefly opens a 10 ms silent bootstrap stream and reapplies current session volume levels to trigger fresh ETW events.
- **Shared-memory transport**: Inside `APOProcess`, the hook reads control slots through a SeqLock and writes PCM packets into per-stream SPSC ring buffers in `Global\WinPcmFork.Capture.v1`, with no locks, heap allocations, or disk writes. Both sections are pagefile-backed and restricted via SDDL. If the controller exits or stops updating its heartbeat (~1.5 s), the hook reverts to direct pass-through.

## Build and Setup

Requirements:

- Windows 10 / 11 x64
- Visual Studio 2022 (Desktop development with C++)
- Windows SDK with APO headers and libraries (tested with 10.0.26100)
- CMake 3.21+ (.NET 10 SDK optional, for the managed wrapper)

Build Release binaries and run the offline test suites from the repository root (makes no changes to system audio settings):

```powershell
.\build.cmd
.\Install.ps1 -Status
```

Installation, migration, removal, and live capture must run from an elevated 64-bit PowerShell. Installing, migrating, or uninstalling restarts `Audiosrv` and its active dependent services in SCM dependency order, briefly interrupting machine audio.

```powershell
# Bind to the current default render endpoint
.\Install.ps1

# Capture pre-mix PCM for a PID to IEEE float32 WAV (omit --seconds to run until Ctrl+C)
.\build\Release\WinPcmForkCli.exe tap --pid 1234 --out app.wav --seconds 10

# Move the binding after switching output devices, or uninstall and restore the endpoint
.\Install.ps1 -Migrate
.\Install.ps1 -Uninstall
```

For setup flags, JSON status fields, and endpoint ID resolution, see [Integrating WinPcmFork — Setup](docs/integration.md#setup).

## C and .NET API

Standalone capture requires only a router and one or more taps; no background service or secondary login session is needed. Initialize COM with `COINIT_MULTITHREADED` on the calling thread, link against `WinPcmFork.lib`, and deploy `WinPcmFork.dll` beside the executable:

```c
#include <winpcmfork.h>

HRESULT read_once(DWORD pid, WPF_Packet *packet, float *pcm, UINT32 capacity) {
    WPF_Router *router = NULL;
    WPF_Tap *tap = NULL;
    WPF_TapFilter filter = {0};
    filter.size = sizeof(filter);
    filter.pid = pid;

    HRESULT hr = WPF_StartRouter(NULL, &router);
    if (FAILED(hr)) return hr;

    hr = WPF_OpenTap(router, &filter, &tap);
    if (SUCCEEDED(hr)) {
        hr = WPF_ReadTap(tap, packet, pcm, capacity, 1000);
        WPF_CloseTap(tap);
    }
    WPF_StopRouter(router);
    return hr;
}
```

- `WPF_ReadTap` returns `S_OK` with one interleaved float32 packet, `S_FALSE` on timeout, or `HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)` with `packet->frames` and `packet->channels` populated while retaining the packet for retry with a larger buffer.
- For a continuous capture loop, CMake integration, and buffer sizing details, see [Integrating WinPcmFork — Standalone capture](docs/integration.md#standalone-capture).
- For .NET 10 hosts, see [examples/Managed/WinPcmFork.cs](examples/Managed/WinPcmFork.cs).

## Cross-Session Relay and Session Gain (Optional)

In addition to per-stream capture, [include/winpcmfork.h](include/winpcmfork.h) exposes an optional set of functions for cross-session routing and session-level gain control:

- **In-engine same-clock relay**: `WPF_StartReceiver` opens a render stream on the same endpoint inside a Session 0 service, allowing `audiodg.exe` to mix source-session streams directly into that stream through per-stream 50 ms float32 SPSC rings (~3 ms linear gain ramp, 5.1/7.1 channel-mask mapping) without routing audio out to user space and back. Multi-session desktop hosts (for example, [AlongDesk](https://github.com/HaoW-Tao/AlongDesk)) can use this when concurrent Windows sessions alter console playback policy.
- **Per-session gain and endpoint recovery**: `WPF_Attach`, `WPF_Detach`, and `WPF_SetVolume` adjust group gain and mute per Windows login session while preserving per-app Windows Volume Mixer settings. `WinPcmForkSetup.exe probe` and `recover` check console render output levels and restart audio services when authorized.

See [Integrating WinPcmFork — Cross-session routing](docs/integration.md#cross-session-routing) and [Permissions and recovery](docs/integration.md#permissions-and-recovery).

## Verification

`.\build.cmd` runs three offline CTest suites ([WinPcmForkTests](tests/Tests.cpp), [WinPcmForkRouterTests](tests/RouterTests.cpp), and [WinPcmForkSetupTests](tests/SetupTests.cpp)) covering format negotiation, lazy binding, 300-stream slot management, filter fan-out, SFX chain backup/rollback, and simulated service failures.

In live standalone verification on Windows 11 x64 (build 26200, 48 kHz default render endpoint), a dual-tone sine stream (1,000 Hz left / 1,500 Hz right, peak `0.05`) was started prior to `WPF_StartRouter` and captured across five Windows Volume Mixer states:

| Volume Mixer state | Frames analyzed | 1,000 Hz (L) / 1,500 Hz (R) | Max abs error (`maxAbsDiff`) | Drops / silent / gaps |
|---|---:|---:|---:|---:|
| Volume `1.0` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| Volume `0.5` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| Volume `0.0` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| Volume `1.0` + Muted | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| Channel volume L `0.2` / R `0.8` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |

For test methodology, pre/post-install SFX chain records, and reproduction steps, see [Verifying WinPcmFork](docs/verification.md#live-results).

## Limitations

- Supports one bound render endpoint and one elevated `WPF_Router` instance per machine at a time. When the console default playback device changes, `WPF_Status.rebindRequired` is set; migration must be triggered explicitly.
- Covers only shared-mode streams passing through the endpoint SFX chain with audio enhancements enabled. RAW streams, WASAPI exclusive mode, hardware-offloaded streams, and protected (DRM) audio bypass this path. If an application stops rendering or outputs silence itself, no audio can be recovered.
- Stream correlation relies on `AudioSrv` ETW event payloads, which may change across future Windows builds.
- Because streams muted in Windows Volume Mixer remain capturable, use only with appropriate authorization and handle captured PCM and process metadata accordingly.

## License

Released under the [MIT License](LICENSE). See also [COPYRIGHT](COPYRIGHT).
