# WinPcmFork

[English](README.md) · [接入指南](docs/integration.zh-CN.md) · [验证记录](docs/verification.zh-CN.md) · [C API](include/winpcmfork.h) · [MIT](LICENSE)

WinPcmFork 是一个面向 Windows x64 的混音前逐应用 PCM 音频采集库。

本项目无需虚拟声卡驱动，也不会向目标进程注入 DLL。

通过在 `audiodg.exe` 的流处理阶段前置一个直通采样组件，WinPcmFork 可以在应用音量衰减、静音控制与系统混音之前，按进程（PID）、音频会话实例、流 GUID 或 Windows 登录会话独立读取共享模式播放流的交错 float32 PCM。在采集启动前已在播放的应用无需重启即可识别，在系统音量合成器中被调低音量或静音的应用仍可输出原始样本。

## 架构与原理

Windows 音频引擎（`audiodg.exe`）为每条共享模式播放流维护独立的流处理链（`SFX APO`）。WinPcmFork 将 `WinPcmForkEffect.dll` 注册在目标播放端点 SFX 链的最前端；该组件不对音频做任何信号处理，仅在原样直通的同时将匹配的流复制到共享内存环形缓冲区。

```text
应用程序 (WASAPI 共享模式播放，无需修改或注入)
  │
  ▼  float32 PCM
audiodg.exe (Windows 音频引擎)
  │
  ├─ 1. 流格式对齐
  │
  ├─ 2. WinPcmForkEffect.dll (端点 SFX 链首位，原样直通)
  │      ├─ 混音前采样 ──► Capture.v1 共享内存环 ──► WPF_ReadTap()
  │      └─ 可选转播   ──► Session 0 接收流 (WPF_StartReceiver)
  │
  ├─ 3. 原有第三方 SFX 组件 (按原序保留)
  │
  ├─ 4. 应用音量合成器 (音量 / 静音) 与会话策略增益
  │
  └─ 5. 端点混音器 ──► 音频驱动 / 扬声器或耳机

流身份关联 (宿主进程 WinPcmFork.dll)
  AudioSrv ETW (StreamGUID ↔ PID / 会话) ──► Control.v1 (引擎只读)
```

整个流程由三部分组成：

- **端点挂载与还原**：`WinPcmForkSetup.exe` 将 `WinPcmForkEffect.dll` 前插至指定播放端点的复合 SFX 链首位，保留原有的第三方声卡组件顺序；卸载时恢复原有注册表项与组件链。
- **流身份关联**：`audiodg.exe` 初始化每条流的 APO 实例时，当前线程的 ETW `ActivityId` 与 `AudioSrv` 发出的 `StreamVolumeChange` 事件中的 `StreamGUID` 一致。宿主侧 `WinPcmFork.dll` 订阅该 ETW 事件，将 `StreamGUID` 关联到对应的 `PID`、音频会话实例和 Windows 登录会话，并写入页文件支持的命名共享内存 `Global\WinPcmFork.Control.v1`（音频引擎只读）。对于先于路由器启动的存量播放流，路由器启动时会短暂打开一条 10 ms 静音引导流并重发当前会话音量，以完成映射绑定和重新识别。
- **共享内存传输**：实时音频回调内仅通过 SeqLock 读取控制槽位，并将 PCM 写入 `Global\WinPcmFork.Capture.v1` 中每条流独立的 SPSC 环形缓冲区，不加锁、不分配内存、不落盘。若宿主退出或心跳停止更新超过约 1.5 秒，挂载组件自动退回纯直通状态。

## 编译与安装

环境要求：

- Windows 10 / 11 x64
- Visual Studio 2022（使用 C++ 的桌面开发）
- 含 APO 头文件与库的 Windows SDK（实测版本 10.0.26100）
- CMake 3.21+（如需编译托管封装则另需 .NET 10 SDK）

在仓库根目录编译并运行离线测试（不会修改系统音频配置）：

```powershell
.\build.cmd
.\Install.ps1 -Status
```

安装、迁移、卸载与实际采集需在管理员权限的 64 位 PowerShell 中运行。安装、迁移和卸载会按依赖顺序重启 `Audiosrv` 及其活动依赖服务，期间整机音频会短暂中断。

```powershell
# 绑定到当前默认播放端点
.\Install.ps1

# 按 PID 采集混音前 PCM 并写为 IEEE float32 WAV（省略 --seconds 则持续至 Ctrl+C）
.\build\Release\WinPcmForkCli.exe tap --pid 1234 --out app.wav --seconds 10

# 切换默认播放设备后迁移绑定，或卸载并还原端点配置
.\Install.ps1 -Migrate
.\Install.ps1 -Uninstall
```

详细参数、JSON 状态输出及端点探测命令见 [接入指南 · 安装与迁移](docs/integration.zh-CN.md#安装与迁移)。

## C 与 .NET 接口

核心采集仅需启动路由器并打开订阅，不依赖后台服务或附加登录会话。调用线程需先以 `COINIT_MULTITHREADED` 初始化 COM，链接 `WinPcmFork.lib` 并将 `WinPcmFork.dll` 部署在可执行文件同目录：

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

- `WPF_ReadTap` 返回 `S_OK` 时交付一包交错 float32 样本；`S_FALSE` 表示超时；`HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)` 会填写当前包的 `frames` 与 `channels` 并保留该包供扩容后重试。
- 完整的持续采集循环、CMake 嵌入方式与缓冲区说明见 [接入指南 · 单桌面采集](docs/integration.zh-CN.md#单桌面采集)。
- .NET 10 项目可直接引用 [examples/Managed/WinPcmFork.cs](examples/Managed/WinPcmFork.cs)。

## 跨会话转播与分组控音（可选）

除单桌面 PCM 采集外，[include/winpcmfork.h](include/winpcmfork.h) 还提供一组可选的跨会话路由与会话级增益接口：

- **引擎内同源时钟转播**：通过 `WPF_StartReceiver` 在 Session 0 中打开一条同端点的承载流，`audiodg.exe` 内部经每流 50 ms 浮点 SPSC 环（约 3 ms 线性增益过渡，支持 5.1/7.1 声道掩码映射）将源会话音频直接混入承载流，无需跨进程回传后再二次播放。例如多会话桌面宿主（如 [AlongDesk](https://github.com/HaoW-Tao/AlongDesk)）可在并发会话影响控制台输出策略时借此维持主桌面发声。
- **按登录会话分组控音与探测恢复**：通过 `WPF_Attach`、`WPF_Detach`、`WPF_SetVolume` 按 Windows 登录会话调整分组增益与静音，同时保留各应用自身的音量合成器设置；配套 `WinPcmForkSetup.exe probe` 与 `recover` 用于检测控制台输出电平并按需恢复服务。

接入步骤与会话生命周期要求见 [接入指南 · 跨会话路由](docs/integration.zh-CN.md#跨会话路由) 与 [权限与恢复](docs/integration.zh-CN.md#权限与恢复)。

## 验证与实测数据

`.\build.cmd` 默认执行三组离线 CTest 测试（[WinPcmForkTests](tests/Tests.cpp)、[WinPcmForkRouterTests](tests/RouterTests.cpp)、[WinPcmForkSetupTests](tests/SetupTests.cpp)），覆盖格式协商、延迟绑定、高并发流槽位、筛选分发、SFX 链备份回滚及故障注入。

在 Windows 11 x64（内部版本 26200，48 kHz 默认播放端点）上的单桌面实机测试中，双音正弦波流（左 1,000 Hz / 右 1,500 Hz，峰值 `0.05`）先于 `WPF_StartRouter` 启动，并在该应用处于以下 5 种音量合成器状态时分别采集：

| 音量合成器状态 | 分析帧数 | 1,000 Hz (L) / 1,500 Hz (R) | 最大绝对误差 (`maxAbsDiff`) | 丢包 / 静音包 / 断层 |
|---|---:|---:|---:|---:|
| 音量 `1.0` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| 音量 `0.5` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| 音量 `0.0` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| 音量 `1.0` + 静音 | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |
| 声道音量 L `0.2` / R `0.8` | 20,160 | `0.0500000` / `0.0500000` | `1.63e-9` | 0 / 0 / 0 |

完整测试方法、SFX 链前后对比及复现脚本见 [验证记录](docs/verification.zh-CN.md#实机结果)。

## 限制与说明

- 同一台机器同时仅支持绑定一个播放端点并运行一个管理员权限的 `WPF_Router` 实例；默认播放设备变化时，`WPF_Status.rebindRequired` 会置位，需由宿主或用户执行迁移。
- 仅捕获经过共享模式 SFX 链且启用了音频增强的流；RAW 模式、WASAPI 独占模式、硬件卸载（Offload）与受保护内容（DRM）不经过该路径。若目标应用自身暂停解码或输出静音帧，采集结果同样静音。
- 流身份关联依赖 `AudioSrv` 的 ETW 事件结构，随 Windows 版本演进可能需要适配。
- 由于应用在系统音量合成器中静音后仍可被采集到原始音频，请仅在取得明确授权的场景下使用，并妥善保护采集数据与进程元数据。

## 许可证

基于 [MIT 许可证](LICENSE) 发布，另见 [版权声明](COPYRIGHT)。
