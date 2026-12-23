# WinPcmFork

[简体中文](README.zh-CN.md) · [Integration](docs/integration.md) · [Measured results](docs/verification.md) · [C API](include/winpcmfork.h) · [MIT](LICENSE)

**WinPcmFork** is a **driverless, zero-injection** Windows pre-mix per-application PCM capture engine.

It forks raw interleaved float32 PCM from any shared-mode playback stream **before Windows Volume Mixer gain, mute, or system mixing takes effect** — filtered by PID, audio session instance, stream GUID, or Windows login session. **Even when an app is set to 0% or muted in Windows Volume Mixer, WinPcmFork captures its unaltered original PCM**, with no player modifications and no virtual audio cable.

## Why WinPcmFork

- **Lossless pre-mix capture**: Reads raw float32 samples before per-app volume, mute, and system mixing — isolated per stream with no bleed from other apps.
- **Zero DLL injection, zero virtual drivers**: Never injects into target processes (safe around anti-cheat and protected apps), installs no kernel driver, and leaves the user's default speaker untouched.
- **Standalone single-desktop capture**: Core capture needs only `WPF_StartRouter -> WPF_OpenTap -> WPF_ReadTap` — no Session 0 service or secondary login required.
- **Automatic pickup of already-playing apps**: Streams started before the router launches are automatically bound and captured without reopening the app.
- **Zero-disk-write shared memory**: Control and capture rings live in pagefile-backed named sections (`Global\WinPcmFork.*`) with strict SDDL permissions; if the controller stops or times out after 1.5 s, streams revert to transparent pass-through.

## How It Works: Where WinPcmFork Hooks into Windows Audio

The Windows audio engine (`audiodg.exe`) exposes a native **SFX APO (Stream Effect Audio Processing Object)** hook point for every shared-mode playback stream. WinPcmFork mounts `WinPcmForkEffect.dll` transparently at the front of that chain — **applying no audio effects whatsoever** — purely to fork pristine PCM before volume attenuation and mixing.

```text
Playing apps (unmodified, no DLL injection, no virtual audio cable)
  |  shared-mode float32 PCM
  v
+------------------- audiodg.exe (Windows Audio Engine) -----------------+
|                                                                        |
|  [1] Format alignment                                                  |
|       |                                                                |
|       v                                                                |
|  [2] * WinPcmForkEffect.dll (transparent hook at front of SFX chain) * |
|       |  No audio effects applied; maps ETW ActivityId -> StreamGUID   |
|       |                                                                |
|       +--> (1) Pre-mix PCM fork --> Capture.v1 shared ring             |
|       |                             `--> Host WPF_ReadTap()            |
|       |                                                                |
|       +--> (2) Optional: in-engine same-clock relay / per-session gain |
|       |                                                                |
|       v                                                                |
|  [3] Existing third-party SFX plugins (preserved intact)               |
|       |                                                                |
|       v                                                                |
|  [4] Windows Volume Mixer (per-app volume / mute) & policy gain        |
|       |  ^ Because [2] runs BEFORE [4], muted apps still yield raw PCM |
|       v                                                                |
|  [5] Windows system mixer -> endpoint -> speakers / headphones         |
+------------------------------------------------------------------------+

Control & identity correlation (WinPcmFork.dll, zero disk writes)
  AudioSrv ETW (StreamGUID <-> PID <-> Session) --> Control.v1 (RO)
```

Three mechanisms work together:

1. **Transparent mount**: `WinPcmForkSetup.exe` registers and prepends `WinPcmForkEffect.dll` to the default render endpoint's SFX chain while preserving any existing third-party audio plugins; uninstalling restores the original chain intact.
2. **Stream identity correlation**: During per-stream initialization inside `audiodg.exe`, the thread's **ETW ActivityId** matches the `StreamGUID` emitted by `AudioSrv` (`StreamVolumeChange`). `WinPcmFork.dll` subscribes to that ETW event to correlate every stream with its `PID`, audio session instance, and Windows session ID, publishing rules into `Global\WinPcmFork.Control.v1`.
3. **Lock-free real-time fork**: Inside `APOProcess`, the engine performs only a bounded lock-free SeqLock lookup and a non-blocking SPSC ring copy — zero locks, zero allocations, zero stalls. Each tapped stream writes into its own ring in `Global\WinPcmFork.Capture.v1`, which the host drains and fans out to subscribers.

> Note: RAW streams, WASAPI exclusive mode, hardware offload, and protected content bypass stage `[2]` and cannot be captured by this component.

## Measured Pre-Mix Fidelity

On **Windows 11 x64 (build 26200)**, a deterministic 48 kHz dual-tone stream (1,000 Hz left / 1,500 Hz right, amplitude `0.05`) started **before** `WPF_StartRouter` and was captured standalone (no Session 0) across five Windows Volume Mixer states:

| Volume Mixer state | Frames analyzed | 1,000 Hz (L) / 1,500 Hz (R) | Max abs error (`maxAbsDiff`) | Drops / Gaps |
|---|---:|---:|---:|---:|
| Volume `1.0` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| Volume `0.5` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| Volume `0.0` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| Volume `1.0` + **Muted** | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| Channel volume **L `0.2` / R `0.8`** | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |

Captured float32 samples remained identical to machine precision across all five states. See [full live measurements and endpoint restoration records](docs/verification.md#live-results).

## Quick Start

Requirements: Windows x64, Visual Studio 2022 (Desktop development with C++), Windows SDK with APO headers and libraries (tested with 10.0.26100), and CMake 3.21+.

```powershell
# 1. Build Release and run the 3 offline CTest suites (makes no system changes)
.\build.cmd

# 2. Inspect current default render endpoint status (read-only)
.\Install.ps1 -Status
```

Run installation and capture from an **elevated 64-bit PowerShell**. Installing, migrating, or uninstalling briefly restarts Windows Audio and its active dependent services.

```powershell
# 3. Bind to the current default playback endpoint
.\Install.ps1

# 4. Capture pre-mix PCM for a specific PID to IEEE float32 WAV (replace 1234; omit --seconds to run until Ctrl+C)
.\build\Release\WinPcmForkCli.exe tap --pid 1234 --out app.wav --seconds 10
```

After stopping all clients, migrate to a new default device or uninstall cleanly at any time:

```powershell
.\Install.ps1 -Migrate     # Single-interruption migration after switching speakers/headset
.\Install.ps1 -Uninstall   # Cleanly remove and restore the original endpoint chain
```

## Minimal C Example

Call from a COM-initialized (MTA) thread. Link `WinPcmFork.lib` and place `WinPcmFork.dll` beside your executable:

```c
#include <winpcmfork.h>

HRESULT read_one(DWORD pid, WPF_Packet *packet, float *pcm, UINT32 capacity) {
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

- `S_OK` delivers one interleaved float32 packet; `S_FALSE` indicates timeout. See [standalone capture & buffer-retry pattern](docs/integration.md#standalone-capture) for continuous capture.
- For .NET 10, use [WinPcmFork.cs](examples/Managed/WinPcmFork.cs).

## Advanced Extension: In-Engine Same-Clock Relay & Per-Session Gain

Beyond single-desktop PCM capture, the same engine includes an **optional extension API** (grouped at the bottom of [winpcmfork.h](include/winpcmfork.h), for hosts that route audio across Windows login sessions):

- **Zero-drift in-engine relay**: Mixes source-session streams directly into an optional Session 0 render stream (`WPF_StartReceiver`) inside `audiodg.exe` on the same device clock via per-stream 50 ms continuous SPSC float32 rings (zero prefill, ~3 ms linear gain ramp, 5.1/7.1 channel-mask mapping). For example, multi-session or headless-desktop hosts (such as [AlongDesk](https://github.com/HaoW-Tao/AlongDesk)) can use this to keep primary-desktop audio audible when concurrent logins trigger Windows policy mute.
- **Per-session group gain & console recovery**: Groups streams by Windows login session (`WPF_Attach / WPF_Detach / WPF_SetVolume`) while keeping native per-app Volume Mixer controls intact, and ships host-agnostic `WinPcmForkSetup.exe probe / recover` for console audio diagnostics and recovery.

See [Integration Guide — Cross-Session Routing](docs/integration.md#cross-session-routing).

## Scope & Limitations

- One configured render endpoint and one elevated controller per machine.
- Only shared-mode streams passing through the SFX chain are visible; RAW, exclusive, hardware-offloaded, and protected paths may bypass it. Apps that stop rendering or emit silence cannot yield missing audio.
- Stream identity correlation depends on Windows-build-specific `AudioSrv` ETW events.
- Because muted apps remain capturable, capture only authorized audio and treat PCM and stream metadata as sensitive.

[MIT license](LICENSE) · [Copyright](COPYRIGHT)
