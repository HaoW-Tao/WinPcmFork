# WinPcmFork

[English](README.md) · [接入指南](docs/integration.zh-CN.md) · [实测记录](docs/verification.zh-CN.md) · [C API](include/winpcmfork.h) · [MIT](LICENSE)

**WinPcmFork** 是一个**无需虚拟声卡驱动、零 DLL 注入**的 Windows 混音前逐应用 PCM 采集引擎。

它可以在 **Windows 音量合成器生效之前**，按进程（PID）、音频会话实例、流 GUID 或 Windows 登录会话，实时分叉读取任意共享模式应用的原始交错 float32 PCM——**即使你在系统音量合成器里把该应用调成 0% 或静音，依然能无损采到完整的原始声音**，且无需修改目标播放器。

## 为什么选择 WinPcmFork

- **混音前无损采集**：在系统音量条、静音开关与混音器之前读取原始 float32 PCM，不会混入其他应用声音，也不受应用静音影响。
- **零注入、零虚拟声卡**：不向目标进程注入 DLL（避免反作弊冲突与崩溃），不安装内核虚拟声卡，也不改变用户的默认输出设备。
- **单桌面开箱即用**：核心采集能力仅需 `WPF_StartRouter → WPF_OpenTap → WPF_ReadTap`，完全不依赖后台服务或第二桌面。
- **自动接管存量流**：即使目标应用（如浏览器、视频或游戏）在采集启动前就已经在播放，也能无感自动关联并开始捕获。
- **零磁盘写入共享内存**：控制表与采集环均使用页文件支持的命名共享内存，无持续磁盘刷写；主控退出或超时 1.5 秒后自动透明直通，不影响系统声音。

## 工作原理：生效在 Windows 音频流程的哪个环节？

Windows 音频引擎（`audiodg.exe`）为每条共享模式播放流提供原生的 **SFX APO（流处理对象）** 扩展挂载点。WinPcmFork 将 `WinPcmForkEffect.dll` 透明挂载在该链最前端——**不对音质施加任何音效处理**，仅在音频进入音量衰减与系统混音之前原地分叉一份原始 PCM。

```text
应用播放 (任意程序 / 无需修改 / 无需注入 DLL)
  │  float32 共享模式 PCM
  ▼
┌─────────────────── audiodg.exe (Windows 音频引擎) ───────────────────┐
│                                                                      │
│  [1] 格式对齐                                                        │
│       │                                                              │
│       ▼                                                              │
│  [2] ★ WinPcmForkEffect.dll (透明挂载于 SFX 链最前端) ★              │
│       │  • 不加任何音效，初始化时经 ETW ActivityId 关联 StreamGUID   │
│       │                                                              │
│       ├──► ① 混音前无损分叉 ──► Capture.v1 共享内存环                │
│       │                        └──► 宿主 WPF_ReadTap() (单桌面直用)  │
│       │                                                              │
│       └──► ② 可选扩展：引擎内同源时钟转播 / 分会话增益               │
│       │                                                              │
│       ▼                                                              │
│  [3] 原有第三方声卡插件 (完整保留)                                   │
│       │                                                              │
│       ▼                                                              │
│  [4] Windows 音量合成器 (应用音量 / 静音) & 系统策略增益             │
│       │  ▲ 因为 [2] 在 [4] 之前：应用即使被静音，采到的仍是原声！    │
│       ▼                                                              │
│  [5] Windows 系统混音器 → 端点输出 → 物理音箱 / 耳机                 │
└──────────────────────────────────────────────────────────────────────┘

控制与身份关联 (WinPcmFork.dll · 宿主进程，零磁盘写入)
  AudioSrv ETW (StreamGUID ↔ PID ↔ 登录会话) ──► Control.v1 (只读映射)
```

三个核心机制协同生效：

1. **透明挂载**：`WinPcmForkSetup.exe` 将组件注册并前插到默认播放设备的 SFX 链首位，完整保留原有第三方声卡插件；卸载时原样还原。
2. **身份关联**：`audiodg.exe` 在初始化每条流的挂载实例时，线程携带的 **ETW ActivityId** 与 `AudioSrv` 广播的 `StreamVolumeChange` 事件中的 `StreamGUID` 完全一致；宿主 `WinPcmFork.dll` 订阅该事件即可将每条 PCM 流精确映射到 `PID`、音频会话实例和 Windows 登录会话，并写入 `Global\WinPcmFork.Control.v1`。
3. **零阻塞分叉**：实时音频回调内仅做无锁 SeqLock 查询与 SPSC 环形拷贝，绝不加锁、不分配内存、不阻塞播放；每条被订阅的流独立写入 `Global\WinPcmFork.Capture.v1`，再由宿主线程分发给任意数量的订阅者。

> 注：RAW 流、WASAPI 独占模式、硬件卸载与受保护内容会绕过 `[2]` 环节，无法由本组件捕获。

## 混音前保真度实测

在 **Windows 11 x64（26200）** 上，让 48 kHz 确定性双音测试流（左 1,000 Hz / 右 1,500 Hz，幅值 `0.05`）**先于控制器（`WPF_StartRouter`）开始播放**，随后在音量合成器 5 种状态下独立采集（单桌面，未启用 Session 0）：

| 音量合成器状态 | 采集帧数 | 1,000 Hz (L) / 1,500 Hz (R) | 最大绝对误差 (`maxAbsDiff`) | 丢包 / 断层 |
|---|---:|---:|---:|---:|
| 音量 `1.0` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| 音量 `0.5` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| 音量 `0.0` | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| 音量 `1.0` + **静音 (Muted)** | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |
| 声道音量 **左 `0.2` / 右 `0.8`** | 20,160 | `0.0500000` / `0.0500000` | **`1.63e-9`** | 0 / 0 |

五种状态下采集到的 float32 样本在机器精度内完全一致。详见 [完整实测记录与端点还原验证](docs/verification.zh-CN.md#实机结果)。

## 快速开始

环境要求：Windows x64、Visual Studio 2022（使用 C++ 的桌面开发）、含 APO 头文件与库的 Windows SDK（实测 10.0.26100）、CMake 3.21+。

```powershell
# 1. 编译并运行 3 组离线测试（不改动系统配置）
.\build.cmd

# 2. 只读查看当前默认播放设备状态
.\Install.ps1 -Status
```

以下安装与采集命令需在**管理员权限的 64 位 PowerShell** 中执行。安装、迁移和卸载会短暂重启 Windows Audio 及其运行中的依赖服务。

```powershell
# 3. 绑定到当前默认播放设备
.\Install.ps1

# 4. 按 PID 采集混音前 PCM 并保存为 IEEE float32 WAV（将 1234 换成目标进程 PID；省略 --seconds 则持续采集至 Ctrl+C）
.\build\Release\WinPcmForkCli.exe tap --pid 1234 --out app.wav --seconds 10
```

停止所有客户端后，可随时切换默认设备或彻底卸载并还原原有配置：

```powershell
.\Install.ps1 -Migrate     # 切换音箱/耳机后一步迁移绑定
.\Install.ps1 -Uninstall   # 卸载并无损还原原有组件链
```

## 极简 C 接入示例

在已初始化 COM（MTA）的线程上调用，链接 `WinPcmFork.lib` 并将 `WinPcmFork.dll` 放在程序同目录：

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

- `S_OK` 表示成功读到一包交错 float32 PCM，`S_FALSE` 表示超时；连续采集与缓冲区扩容重试详见 [接入指南](docs/integration.zh-CN.md#单桌面采集)。
- .NET 10 项目可直接使用 [WinPcmFork.cs](examples/Managed/WinPcmFork.cs)。

## 进阶扩展：引擎内同源时钟转播与分会话音量

除单桌面 PCM 采集外，同一引擎还提供一组**完全可选的扩展接口**（位于 [winpcmfork.h](include/winpcmfork.h) 下半区，适用于需要跨会话音频路由的宿主程序）：

- **引擎内零延迟同源时钟转播**：在 `audiodg.exe` 内部通过 50 ms 连续浮点 SPSC 采样环（0 预填充、3 ms 线性增益平滑、支持 5.1/7.1 声道掩码），将源会话的音频直接混入可选的 Session 0 承载流（`WPF_StartReceiver`），全程不出音频引擎、无时钟漂移。例如在多会话或无头桌面宿主（如 [AlongDesk](https://github.com/HaoW-Tao/AlongDesk)）中，可用于在并发登录会话触发系统策略静音时继续保持主桌面发声。
- **分会话独立音量与静音**：通过 `WPF_Attach / WPF_Detach / WPF_SetVolume` 按 Windows 登录会话分组控音，同时保留各桌面原生 Windows 音量合成器；另内置 `WinPcmForkSetup.exe probe / recover` 供宿主检测并按需恢复控制台原生输出。

完整多会话接入流程见 [接入指南 · 跨会话路由](docs/integration.zh-CN.md#跨会话路由)。

## 边界与注意事项

- 每台机器配置一个播放端点与一个管理员权限控制器。
- 仅覆盖经过共享模式 SFX 链的流；RAW、独占模式、硬件卸载和受保护内容可能绕过。应用自身停止渲染或输出全零时无法还原声音。
- 流身份关联依赖具体 Windows 版本的 `AudioSrv` ETW 事件格式。
- 由于静音状态下仍可采到原声，请仅在获授权场景下使用并妥善保护 PCM 与进程元数据。

[MIT 许可证](LICENSE) · [版权声明](COPYRIGHT)
