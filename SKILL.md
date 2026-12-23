---
name: winpcmfork
description: Integrate, test or troubleshoot WinPcmFork on Windows x64 for driverless, zero-injection per-app pre-mix PCM capture, plus optional in-engine cross-session relay, desktop gain, endpoint migration and console audio recovery. 支持无驱动、零注入的按应用混音前 PCM 采集，及可选的引擎内跨会话转播、分会话调音、端点迁移与控制台音频恢复。
license: MIT
---

# WinPcmFork

[English](README.md) · [简体中文](README.zh-CN.md) · [`WPF_*` API](include/winpcmfork.h) · [MIT](LICENSE)

## English

Use the [integration guide](docs/integration.md) for host changes and the [verification guide](docs/verification.md) for tests. Keep native binaries and bindings from the same revision.

- **Offline by default.** Run `.\build.cmd` for the three CTest suites and `dotnet build examples/Managed/Managed.csproj -c Release` for .NET 10. `.\build\Release\WinPcmForkSetup.exe status --json` is read-only. Building `WinPcmForkVerify.exe` does not run it.
- **Core: Pre-mix PCM capture.** Use the `WPF_*` C API from an elevated MTA desktop thread. Start one router and open filtered taps. A tap needs no Session 0 receiver. Retry short buffers before advancing, handle silence and gaps, and close taps before the router. Mixer mute leaves captured audio intact. Only capture authorized streams.
- **Optional extension: Cross-session routing.** Use a full device ID across processes. For primary relay confirm `WPF_StartReceiver` in the host's Session 0 service before secondary playback. Attach verified login IDs, preserve per-app levels, and check actual output separately from assignment counters. Recreate handles after an authorized endpoint migration.
- **Live work.** Confirm the scope allows machine-wide interruption before changing setup or restarting services. Record the original default endpoint, ordered SFX chain, installation, master settings and running dependents. Use `WinPcmForkSetup.exe` for changes. `WinPcmForkVerify.exe` plays tones on the default output and creates its own router. Require exit 0 and JSON `pass: true`. Keep offline results separate from live evidence.
- **Restore even on failure.** Stop test clients, sign out only test-created logins and undo only this test's changes. Preserve pre-existing installations. Compare the chain and services to the baseline. Run `probe --json` only when playback is authorized. Respect `muted`. Use `recover` only for confirmed silence with restart permission and explicit approval for each active dependent. Never disable audio protections. Keep raw logs, machine identifiers, recordings and binaries out of commits.

## 简体中文

接入宿主时查阅[接入指南](docs/integration.zh-CN.md)，测试时查阅[验证记录](docs/verification.zh-CN.md)。原生二进制文件与绑定应来自同一版本。

- **默认离线验证。** 用 `.\build.cmd` 运行三组 CTest，用 `dotnet build examples/Managed/Managed.csproj -c Release` 构建 .NET 10 绑定。`.\build\Release\WinPcmForkSetup.exe status --json` 只读。构建 `WinPcmForkVerify.exe` 时不会运行它。
- **核心能力：混音前 PCM 采集。** 在具有管理员权限的桌面进程中，从 MTA 线程调用 `WPF_*` C API。启动一个路由器并按条件订阅，无需 Session 0 接收端。缓冲区不足时扩容重试同一包，处理静音和不连续标志，先关订阅再停路由器。合成器静音后仍可采集到完整原始音频，只采集已获授权的流。
- **可选扩展：跨会话路由。** 各进程使用同一完整设备 ID。若转送主桌面音频，在次桌面播放前确认宿主的 Session 0 服务已成功调用 `WPF_StartReceiver`。附加已核实的登录会话 ID，保留应用音量，分别检查路由计数和实际输出。获准迁移端点后重建句柄。
- **实机操作。** 变更安装或重启服务前，确认授权范围允许中断整机音频。记录原默认端点、SFX 链顺序、安装状态、主音量设置和运行中的依赖服务。使用 `WinPcmForkSetup.exe` 执行变更。`WinPcmForkVerify.exe` 会在默认输出播放测试音，并自行启动路由器。通过条件为退出码 0 且 JSON 中 `pass: true`。分开报告离线结果和实机证据。
- **失败时也要还原。** 停止测试客户端，只注销测试创建的登录会话，只撤销本次测试的变更，保留已有安装。将 SFX 链和服务与初始记录逐项比对。仅在获准播放时运行 `probe --json`。尊重 `muted` 状态。仅在确认持续无声、获准重启且各活动依赖服务均获明确批准后使用 `recover`。不要关闭音频保护机制。不要提交原始日志、机器标识、录音或二进制产物。
