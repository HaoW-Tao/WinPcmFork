# Verifying WinPcmFork

[简体中文](verification.zh-CN.md) · [Home](../README.md) · [Integration](integration.md) · [Reproduce the live test](#reproduce-the-live-test)

## Offline checks

Run from the repository root on Windows x64 with MSVC, the Windows SDK, CMake 3.21+ and the .NET 10 SDK.

```powershell
.\build.cmd
dotnet build examples/Managed/Managed.csproj -c Release
```

[build.cmd](../build.cmd) builds Release with `/W4` and runs exactly three CTest suites. [Windows CI](../.github/workflows/windows.yml) also compiles the x64 .NET bindings. Expect three passes and zero compiler warnings or errors.

| Suite | What it checks |
|---|---|
| [WinPcmForkTests](../tests/Tests.cpp) | COM aggregation, format negotiation, manifest absence, read-only control mapping, lazy binding, 300 streams, 2 ms to 10 ms callbacks, surround mapping, ramps, tap fidelity, silence, overflow, stale data and heartbeat expiry |
| [WinPcmForkRouterTests](../tests/RouterTests.cpp) | Three logins, slot reuse, filter intersections, fan-out, retry after resize, slow readers, standalone drain, notifications, ETW bursts and mixer snapshots |
| [WinPcmForkSetupTests](../tests/SetupTests.cpp) | Chain preservation, state JSON, hashes, file undo, simulated migration and service failures, approval checks, probe classification, float WAV data and tone analysis |

The offline tests use synthetic samples, local mappings, temporary files and simulated services. They do not install an APO or restart audio. [WinPcmForkVerify.exe](../tests/LiveVerify.cpp) is built under `BUILD_TESTING` and deliberately excluded from CTest. It plays audio when run.

## Live results

**First run passed** on Windows 11 x64 build **26200**. The default render endpoint was `{CCFBC2DD-C151-4968-95BB-E81417A99DCD}` at **48,000 Hz**. This was standalone per-app capture with no Session 0 receiver. The measurements below come from that machine. They do not establish a latency bound or qualify other endpoints or cross-session routing.

### A. An already playing stream

A private shared-mode `NOPERSIST` stream started before `WPF_StartRouter`. The router's silent bootstrap caused the APO hook in protected `audiodg.exe` to bind the pagefile-backed sections. It mapped `Global\WinPcmFork.Control.v1` read-only and `Global\WinPcmFork.Capture.v1` read/write. The original stream was captured without reopening. Filtering by the verifier's PID **and original session instance** excluded its own bootstrap stream.

### B. Five mixer states

The source generated a 1,000 Hz sine on the left and 1,500 Hz on the right, each with peak 0.05 and RMS 0.0353553. Only the test session's controls changed. The last row used `IChannelAudioVolume`. All five states produced the same measured values.

| Mixer state | Packets | Frames | tone1000L | tone1500R | rmsL | rmsR | maxAbsDiff | Drops / silent / gaps |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1.0 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 0.5 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 0.0 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 1.0 + muted | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 1.0, L=0.2, R=0.8 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |

The last column gives `droppedPackets`, `silentPackets` and `discontinuities` in that order. Each window lasted about 600 ms with the first 180 ms discarded for settling. The reported 20,160 frames at 48 kHz span 420 ms. Scheduling can change packet counts on another run.

[The analyzer](../tests/Fidelity.h) takes whole cycles of both tones, computes RMS, peak and DFT magnitude at the exact frequencies, and fits only phase. `maxAbsDiff` is the larger channel error against a fixed-amplitude ideal sine. **1.63e-9** is consistent with float32 rounding. This comparison does not assert byte equality with an application's original encoded media.

The [verifier](../tests/LiveVerify.cpp) requires at least one third of a second of analyzed frames per state, no drops, silent packets or gaps, and absolute errors below `1e-5` for RMS, tone magnitude and waveform, and below `0.001` for peak.

### C. Concurrent operation

The verifier opened a muted `WPF_Mixer`, read its cached state while continuing to capture, found the original stream through `WPF_VisitStreams` and checked the default endpoint. The following flags cover tests A and C.

```text
apoConnected         true
preExistingCaptured  true
mixerHealthy         true
concurrentCapture    true
visitedTestStream    true
rebindRequired       false
```

### Installation and restoration

The composite SFX chain had two entries before installation and three during the test. The following lists show the exact order.

```text
Before
  {E6A1D862-78F3-41C4-90DC-8653EEE980D3}
  {C9453E73-8C5C-4463-9984-AF8BAB2F5447}

Installed
  {7C8A4B31-9F1E-4D62-A53B-1D8E4F7C2B90}
  {E6A1D862-78F3-41C4-90DC-8653EEE980D3}
  {C9453E73-8C5C-4463-9984-AF8BAB2F5447}

After uninstall
  {E6A1D862-78F3-41C4-90DC-8653EEE980D3}
  {C9453E73-8C5C-4463-9984-AF8BAB2F5447}
```

`C:\Program Files\WinPcmFork` contains only `state.json`, `WinPcmForkEffect.dll` and `WinPcmForkSetup.exe` (live run performed immediately prior to the final rename from `WinAudioTap` with identical engine logic and GUIDs). IPC required no disk-backed control file. Uninstall restored the exact two-entry chain and removed the directory. `Audiosrv` and its active dependent `LightingService` were running again. The post-uninstall probe returned `output`.

## Reproduce the live test

**Use an authorized test window.** Installation and removal interrupt machine-wide playback. The verifier plays low-level tones. Use a comfortable listening level, preserve intentional mute and pause unrelated playback for meaningful endpoint meters. Do not disable protected audio or driver security.

### 1. Record the baseline

Build first. In elevated 64-bit PowerShell on the active console, stop other routers and clients. Use a clean, unowned default endpoint with enhancements enabled. This procedure aborts if WinPcmFork is already installed. Preserve any existing deployment instead of uninstalling it as test cleanup.

```powershell
$setup = '.\build\Release\WinPcmForkSetup.exe'
$target = $null
$before = & $setup status --json | ConvertFrom-Json
if ($LASTEXITCODE -ne 0 -or $before.status -ne 'notInstalled' -or
    $before.busy -or !$before.enhancementsEnabled) { throw 'Check baseline' }
$before
$target = $before.id
$sfx = '{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5', '{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},13'
$fx = "HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\MMDevices\Audio\Render\$target\FxProperties"
if (Test-Path -LiteralPath $fx) { Get-ItemProperty -LiteralPath $fx | Select-Object -Property $sfx | ConvertTo-Json }
Get-Service Audiosrv
(Get-Service Audiosrv).DependentServices | Select-Object Name, Status
```

Save the output locally, including whether the key existed. Compare the single and composite values `{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5` and `{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},13`. Record the master level, mute state and any existing installation directory. If baseline inspection fails, resolve it before proceeding.

### 2. Install, verify and remove

Keep the same default endpoint throughout. Run this block in the same shell. It removes only a fresh installation reported by this run, including when verification fails. If setup reports a conflict, change of ownership or rollback failure, inspect the state before taking further action.

```powershell
& {
    $check = & $setup status --json | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0 -or !$target -or $check.id -ne $target -or
        $check.status -ne 'notInstalled' -or $check.busy -or !$check.enhancementsEnabled) {
        throw 'Recheck baseline before installing'
    }
    $change = & $setup install --endpoint $target --json | ConvertFrom-Json
    if ($LASTEXITCODE -ne 0 -or $change.status -ne 'installed') { throw 'Inspect setup result' }
    try {
        $current = & $setup status --json | ConvertFrom-Json
        if ($LASTEXITCODE -ne 0 -or !$current.ready -or $current.id -ne $target) {
            throw 'Check endpoint and registration'
        }
        Get-ItemProperty -LiteralPath $fx | Select-Object -Property $sfx | ConvertTo-Json
        $report = & .\build\Release\WinPcmForkVerify.exe | ConvertFrom-Json
        $verifyExit = $LASTEXITCODE
        $report | ConvertTo-Json -Depth 6
        if ($verifyExit -ne 0 -or !$report.pass) { throw 'Live verification failed' }
        & $setup probe --json
    } finally {
        $owned = & $setup status --endpoint $target --json | ConvertFrom-Json
        if ($LASTEXITCODE -ne 0 -or $owned.installedEndpoint -ne $target -or
            $owned.status -eq 'conflict') { throw 'Inspect ownership before cleanup' }
        & $setup uninstall --json
        if ($LASTEXITCODE -ne 0) { throw 'Check uninstall and restore services' }
    }
}
```

The verifier emits one JSON object. Require exit code 0 and `pass: true`. On failure inspect `stage`, `error` and the individual `states`. A connected effect alone cannot prove delivery. The separate probe checks console output and has its own exit codes.

### 3. Check restoration

```powershell
& $setup status --endpoint $target --json
if (Test-Path -LiteralPath $fx) { Get-ItemProperty -LiteralPath $fx | Select-Object -Property $sfx | ConvertTo-Json }
Get-Service Audiosrv
(Get-Service Audiosrv).DependentServices | Select-Object Name, Status
& $setup probe --json
```

Compare the exact chain order, enhancement flag, service states, master settings and installation directory with the baseline. Check for `cleanupPending`. Confirm `notInstalled` and normal playback. For intentional mute, respect `muted`. For persistent silence, follow [permissions and recovery](integration.md#permissions-and-recovery) before authorizing any further restart.

### Optional two-login check

Follow [cross-session routing](integration.md#cross-session-routing) with a host-provided service and distinct tones in each authorized login. Measure actual output independently of stream counts. Check primary-only mute, secondary-only mute, half gain, per-app mute, the first few buffers and receiver loss. Sign out only test-created logins and restore the baseline. Keep these results separate from the standalone measurements above.
