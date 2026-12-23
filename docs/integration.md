# Integrating WinPcmFork

[简体中文](integration.zh-CN.md) · [Home](../README.md) · [C API](../include/winpcmfork.h) · [Verification](verification.md)

| Goal | Host components |
|---|---|
| [Capture pre-mix PCM](#standalone-capture) | One elevated desktop router and one or more taps |
| [Adjust a secondary login](#cross-session-routing) | Router and verified Windows session ID, optionally a local mixer strip |
| [Relay primary audio](#cross-session-routing) | Router and a host-provided Session 0 receiver on the same endpoint |

These paths can run together. Capture reads the source before WinPcmFork changes playback. A Windows login ID groups processes on a desktop. An audio session instance groups streams under a mixer control. A PID can own multiple streams.

## Setup

Build with `.\build.cmd`. Run these read-only commands from the repository root in PowerShell.

```powershell
$setup = '.\build\Release\WinPcmForkSetup.exe'
& $setup endpoint
& $setup device
& $setup endpoint-json
& $setup status --json
```

`endpoint` returns the render endpoint GUID from `PKEY_AudioEndpoint_GUID`. `device` returns the full `IMMDevice::GetId()` string. `endpoint-json` returns both as `id` and `device`. The default is `eRender/eConsole`. Setup accepts either identifier with `--endpoint`. **The C API and CLI `--device` take the full device ID.** Passing `NULL` to the API selects the caller's default, which can differ between logins.

`status --json` works without elevation. Check `installed`, `installedEndpoint` when present, `sameEndpoint`, `enhancementsEnabled`, `attached`, `registered`, `hashesMatch`, `ready` and `busy`. Readiness describes installation health. Confirm actual capture with packets.

**Choose one operation at a time** in elevated 64-bit PowerShell. Stop clients first. Changes interrupt machine audio. For migration, set `$deviceId` to the intended output's full ID, or omit `--endpoint $deviceId` to follow the current default.

```powershell
& $setup install --source .\build\Release --json
& $setup migrate --endpoint $deviceId --json
& $setup uninstall --json
```

[Install.ps1](../Install.ps1) wraps these operations. Use no switch to install, `-Status` to inspect, `-Migrate` to move or `-Uninstall` to remove. `-Endpoint`, `-BuildDirectory` and `-Json` select the target, binary directory and output format.

- Setup reserves `Global\WinPcmFork.Installer` and `Global\WinPcmFork.Router`. A running router yields `busy`. Conflicting COM ownership, reparse points on owned paths and disabled enhancements block installation.
- Install and migrate share the same transaction. An unchanged target, registration, chain, state and matching SHA-256 hashes allow a no-op. A move detaches the old endpoint and attaches the new one during one normal stop/start cycle.
- Setup opens active dependent service handles first, stops in SCM order, then stops `Audiosrv`. It restores services in reverse order, verifies the endpoint, registration and hashes, then commits `state.json` by atomic replacement. Failure triggers rollback of affected endpoints, binaries and registration. Failure detected after restart can require a second interruption.
- The APO hook is prepended to the composite SFX chain. Setup promotes an existing single entry into the chain. Removal restores the single value only when the recorded original is the sole remaining match and no other single entry occupies that slot. It preserves other entries and leaves the Windows enhancement flag alone.

## Embedding the library

In an x64 MSVC project, define `MyHost` and place this repository under `WinPcmFork/`. The library publishes the include directory.

```cmake
add_subdirectory(WinPcmFork)
target_link_libraries(MyHost PRIVATE WinPcmFork)
add_custom_command(TARGET MyHost POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:WinPcmFork> $<TARGET_FILE_DIR:MyHost>
  VERBATIM)
```

Ship `WinPcmFork.dll` beside each trusted host, including the receiver. Build the matching `WinPcmForkSetup` and `WinPcmForkEffect` targets for deployment. The top-level build also produces the examples and tests. Initialize COM with `CoInitializeEx(NULL, COINIT_MULTITHREADED)` on the calling thread and balance a successful call with `CoUninitialize()` after cleanup.

## Standalone capture

Start the router in the elevated interactive login. `WPF_StartRouter` creates both mappings, starts ETW and opens a short silent bootstrap stream. Its APO instance publishes the mappings to existing stream instances in the same engine. The controller also reapplies current active session levels to request fresh identity events. No receiver, login attachment or Session 0 process is required.

Pass `NULL` to `WPF_OpenTap` for all identified streams on the endpoint. Otherwise zero-initialize `WPF_TapFilter` and set `size`. All specified fields must match.

| Field | Match | Wildcard |
|---|---|---|
| `sessionId` | Windows login | `0` |
| `pid` | Client process | `0` |
| `streamGuid` | One stream | `GUID_NULL` |
| `sessionInstanceId` | Exact audio session instance string, copied on open | `NULL` |

The following C loop takes a valid stop event and a synchronous consumer. It starts with zero storage, grows on demand and retries the **same packet** before reading again. Pass capacity in float samples (`frames × channels`).

```c
#include <winpcmfork.h>
#include <stdlib.h>

typedef void (*Consumer)(const WPF_Packet *, const float *);

HRESULT capture(LPCWSTR device, DWORD pid, HANDLE stop, Consumer consume) {
    WPF_Router *router = NULL;
    WPF_Tap *tap = NULL;
    WPF_TapFilter filter = {0};
    WPF_Packet packet;
    float *pcm = NULL;
    UINT32 capacity = 0;
    filter.size = sizeof(filter);
    filter.pid = pid;

    HRESULT hr = WPF_StartRouter(device, &router);
    if (FAILED(hr)) return hr;
    hr = WPF_OpenTap(router, &filter, &tap);
    if (SUCCEEDED(hr)) {
        while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
            hr = WPF_ReadTap(tap, &packet, pcm, capacity, 100);
            if (hr == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)) {
                UINT32 needed = packet.frames * packet.channels;
                float *next = realloc(pcm, (size_t)needed * sizeof(float));
                if (!next) { hr = E_OUTOFMEMORY; break; }
                pcm = next;
                capacity = needed;
                hr = WPF_ReadTap(tap, &packet, pcm, capacity, 0);
            }
            if (hr == S_FALSE) continue;
            if (FAILED(hr)) break;
            consume(&packet, (packet.flags & WPF_PACKET_SILENT) ? NULL : pcm);
        }
        WPF_CloseTap(tap);
    }
    free(pcm);
    WPF_StopRouter(router);
    return FAILED(hr) ? hr : S_OK;
}
```

- `S_OK` delivers one interleaved float32 packet. `S_FALSE` means timeout. `HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)` supplies `frames` and `channels` without consuming the packet.
- `WPF_PACKET_SILENT` carries timing and a frame count with no payload. Synthesize zero samples when writing a continuous timeline. Volume Mixer mute alone does not imply this flag.
- `WPF_PACKET_DISCONTINUITY` marks a gap. Check `sequence` and `framePosition` per `(streamGuid, generation)`. Positions start at zero on reassignment and include dropped data.
- `WPF_PACKET_QPC_ESTIMATED` marks a local `QueryPerformanceCounter` timestamp. Otherwise `qpcTimestamp` comes from the V2 APO connection. Check `sampleRate`, `channels` and `channelMask` before combining packets.
- Use one reader per tap. Copy data before reusing the buffer. Serialize destruction with use and close every tap even if the router has stopped. `WPF_GetTapStats` reports active streams, deliveries and losses in packets and frames.

The controller has 1,024 route slots and 64 capture rings of 128 KiB each. Matching subscribers share one ring per stream. A full ring drops the newest packet. Each subscriber has a separate 64-packet queue that evicts the oldest backlog entry. A packet held for resize survives eviction. The [CLI](../examples/host.cpp) writes only the first matching stream to a float32 WAV.

## .NET 10

Reference [Managed.csproj](../examples/Managed/Managed.csproj) or include [WinPcmFork.cs](../examples/Managed/WinPcmFork.cs) in an x64 `net10.0-windows` host. Deploy the native DLL with it. On an MTA thread, replace `1234` with the target PID.

```csharp
using System;
using WinPcmFork;

using var router = WinPcmForkRouter.Start();
using var tap = router.OpenTap(pid: 1234);
float[] pcm = Array.Empty<float>();
if (tap.Read(ref pcm, out var packet, timeoutMs: 1000))
{
    ReadOnlySpan<float> samples = pcm.AsSpan(0, packet.Samples);
    Console.WriteLine($"{packet.StreamGuid} {packet.Frames} frames, {samples.Length} samples");
}
Console.WriteLine(tap.GetStats().PacketsDropped);
```

`Read` grows the array on demand and returns `false` on timeout. `Samples` is zero for a silent packet. `Streams()`, `GetStatus()`, `Attach`, `Detach` and `SetVolume` expose the router controls. Dispose the tap before the router. The host runs the native receiver separately when needed.

## Cross-session routing

1. Start one elevated `WPF_StartRouter` in the primary login. Use the same explicit device ID in every process. The host owns logins, authenticated IPC and service lifetime.
2. For primary relay, call `WPF_StartReceiver(deviceId, 5000, &receiver)` on an MTA worker in a Session 0 service with write access to the control mapping. Keep unrelated playback out of that process during the handshake. Check the HRESULT and `WPF_GetStatus` → `receiverReady` before starting secondary playback.
3. Call `WPF_Attach(router, sid)` for each verified secondary login before launching apps. New attachments start muted. Duplicates return `S_FALSE` and preserve settings. Call `WPF_Refresh(deviceId)` locally in an already-playing participant to request rediscovery.
4. `WPF_SetVolume(router, sid, scalar, mute)` accepts linear gain from 0 to 1. Pass the router’s Windows session ID for the primary group or an attached ID for a secondary group. Mute sets the effective gain to zero, so save the desired unmuted value in the host. Secondary gain precedes Windows per-app controls and survives receiver loss. Primary relay combines desktop gain with session volume, mute and channel levels. The physical master remains shared.
5. For a local control strip call `WPF_StartMixer`, poll the cached `WPF_ReadMixer` pair and forward changes to the router. Authenticate the sender and bind it to its own login. Call `WPF_StopMixer` on exit. The .NET equivalents are `WinPcmForkMixer`, `Read` and `Dispose`.
6. Stop the test apps and mixer strips, sign out only host-created test logins and call `WPF_Detach` promptly because IDs can be reused. Close taps, stop the receiver with `WPF_StopReceiver`, then stop the router. Detaching releases group control. An independent tap can still match that stream.

Relay stays in the same `audiodg.exe` process and requires matching sample rates. Equal channel counts mix directly. Mono and stereo map to front left/right using the receiver mask, falling back to channels 0/1 for an absent mask. Each stream buffers the larger of 50 ms or one maximum callback, with no prefill. Gain ramps take about 3 ms. Receiver loss returns primary playback to Windows. A stale controller heartbeat causes pass-through after about 1.5 seconds.

While any attached secondary has zero gain, a new unidentified stream can be suppressed for up to 100 ms from its first audio callback. Matching ends suppression immediately. Other streams can lose their beginnings and late matches may be audible. Do not rely on this for isolation.

## Monitoring and device changes

`WPF_VisitStreams` invokes the visitor outside the router lock. Copy its GUID and instance string during the callback. `mapped` describes a playback assignment. A tap-only stream can deliver PCM without that assignment.

Check `apoConnected`, `tappedStreams`, `pendingStreams`, `overflows`, `lostEvents`, `relayOverruns`, `relayUnderruns` and `relayStaleDrops` through `WPF_GetStatus`. ETW correlation depends on the Windows build. If `rebindRequired` becomes true, the default console render endpoint changed away from the bound device. To follow it, shut down clients, resolve the new default, migrate the mount and recreate handles and filters. There is no automatic switch.

## Permissions and recovery

The elevated host maps both pagefile-backed sections read/write. The Local Service audio engine maps control read-only and capture read/write. System and Administrators have full access. The exact SDDL is defined in [Control.h](../src/shared/Control.h).

```text
Global\WinPcmFork.Control.v1  D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;LS)
Global\WinPcmFork.Capture.v1  D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)
```

`%ProgramFiles%\WinPcmFork` holds the APO hook DLL, setup executable and state JSON. No control or audio file backs IPC. A client can persist captured PCM, including audio muted in the mixer. Get authorization and protect recordings, process IDs and session identifiers.

After teardown run the probe from the active console login. It uses a quiet 494 Hz `NOPERSIST` stream, checks app and endpoint mute and compares session and endpoint peaks. A silent result requires a second silent check on the same endpoint. Other playback can raise the endpoint meter.

```powershell
& $setup probe --json
```

Exit codes are `0 output`, `1 silent`, `2 muted`, `3 unknown`, `4 approvalRequired` and `5 error`. Inspect `appPeak`, `outputPeak`, `volume`, `endpoint` and `dependents`. Respect intentional mute. Investigate unknown or error results before taking action.

**Recovery can restart Windows Audio.** Use an elevated console only when interruption is authorized. For confirmed silence, the first command can restart immediately if there are no active dependents. With active dependents it returns `approvalRequired` without restarting. Other probe results leave services running. For the second form, replace the example name and repeat `--allow-dependent` for every approved active service.

```powershell
& $setup recover --json
& $setup recover --allow-dependent 'ApprovedServiceName' --json
```

Recovery restores services in reverse order and probes again. Confirm `output` and check each previously running service. See the [live test and restoration procedure](verification.md#reproduce-the-live-test).
