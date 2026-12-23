# WinPcmFork 验证记录

[English](verification.md) · [首页](../README.zh-CN.md) · [接入指南](integration.zh-CN.md) · [复现实机验证](#复现实机验证)

## 离线检查

在 Windows x64 上准备 MSVC、Windows SDK、CMake 3.21 或更高版本及 .NET 10 SDK，从仓库根目录运行以下命令。

```powershell
.\build.cmd
dotnet build examples/Managed/Managed.csproj -c Release
```

[build.cmd](../build.cmd) 使用 `/W4` 构建 Release 版本，并运行三组 CTest 测试。[Windows CI](../.github/workflows/windows.yml) 还会编译 x64 的 .NET 绑定。预期三组全部通过，编译零警告、零错误。

| 测试套件 | 检查内容 |
|---|---|
| [WinPcmForkTests](../tests/Tests.cpp) | COM 聚合、格式协商、无嵌入清单、只读控制映射、延迟绑定、300 条流、2 ms 写入与 10 ms 读取、环绕声映射、增益渐变、采集保真度、静音、溢出、过期数据和心跳超时 |
| [WinPcmForkRouterTests](../tests/RouterTests.cpp) | 三个登录会话、槽位复用、筛选条件交集、多订阅分发、扩容重试、慢速读取者、独立采集线程、通知、ETW 短时刷新和合成器快照 |
| [WinPcmForkSetupTests](../tests/SetupTests.cpp) | SFX 链保留、状态 JSON、哈希、文件回滚、模拟迁移与服务故障、依赖服务授权、探测分类、浮点 WAV 数据和测试音分析 |

离线测试使用合成样本、本地映射、临时文件和模拟服务，不安装 APO，也不重启音频服务。[WinPcmForkVerify.exe](../tests/LiveVerify.cpp) 在启用 `BUILD_TESTING` 时构建，明确排除在 CTest 之外。手动运行它会播放声音。

## 实机结果

**首次运行全部通过**。测试环境为 Windows 11 x64 内部版本 **26200**，默认播放端点 `{CCFBC2DD-C151-4968-95BB-E81417A99DCD}`，采样率 **48,000 Hz**。本次按应用独立采集，没有使用 Session 0 接收端。以下数据来自该机器，不能据此推断延迟上限、其他端点的表现或跨会话转送效果。

### A. 接入已在播放的流

一条独立的共享模式 `NOPERSIST` 流先于 `WPF_StartRouter` 启动。路由器的静音引导流使受保护的 `audiodg.exe` 内的挂载组件绑定了由系统分页文件支持的共享内存区。它以只读方式映射 `Global\WinPcmFork.Control.v1`，以读写方式映射 `Global\WinPcmFork.Capture.v1`。原流无需重开即可采集。验证程序同时按**自身 PID 和原音频会话实例**筛选，排除了同进程的引导流。

### B. 五种音量合成器状态

源流左声道为 1,000 Hz 正弦波，右声道为 1,500 Hz 正弦波，两者峰值均为 0.05，RMS 均为 0.0353553。测试仅调整自身音频会话的音量和静音设置，最后一行使用 `IChannelAudioVolume` 分别调节左右声道。五种状态下的实测值一致。

| 合成器状态 | 包数 | 帧数 | tone1000L | tone1500R | rmsL | rmsR | maxAbsDiff | 丢包 / 静音包 / 不连续 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 1.0 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 0.5 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 0.0 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 1.0 + 静音 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |
| 1.0, L=0.2, R=0.8 | 42 | 20,160 | 0.0500000 | 0.0500000 | 0.0353553 | 0.0353553 | 1.63e-9 | 0 / 0 / 0 |

最后一列依次对应 `droppedPackets`、`silentPackets` 和 `discontinuities`。每种状态持续约 600 ms，跳过前 180 ms 的过渡期。48 kHz 下的 20,160 帧对应 420 ms。其他运行中的包数可能因调度而变化。

[分析器](../tests/Fidelity.h) 取两种频率均为完整周期的样本，计算 RMS、峰值和目标频率处的 DFT 幅度，只拟合相位。`maxAbsDiff` 是两声道相对固定幅度理想正弦波的最大绝对误差中的较大值。**1.63e-9** 与 float32 的舍入误差量级一致。这项比较不能证明采样结果与应用的原始编码媒体逐字节相同。

[验证程序](../tests/LiveVerify.cpp) 要求每种状态至少分析三分之一秒的帧，丢包、静音包和不连续次数均为零。RMS、目标频率幅度及波形的绝对误差须小于 `1e-5`，峰值绝对误差须小于 `0.001`。

### C. 并发运行

验证程序打开初始静音的 `WPF_Mixer`，在持续采集的同时读取其缓存状态，通过 `WPF_VisitStreams` 找到原测试流，并核对默认端点。下面汇总 A 和 C 两项测试的标志位。

```text
apoConnected         true
preExistingCaptured  true
mixerHealthy         true
concurrentCapture    true
visitedTestStream    true
rebindRequired       false
```

### 安装与还原

复合 SFX 链在安装前包含两项，测试期间包含三项。以下按安装前、安装后、卸载后的顺序列出完整链条，各组内的顺序与实机一致。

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

`C:\Program Files\WinPcmFork` 中只有 `state.json`、`WinPcmForkEffect.dll` 和 `WinPcmForkSetup.exe`（实测验证在同引擎更名前的 `WinAudioTap` 路径下完成，核心逻辑与双 GUID 完全一致）。IPC 无需在磁盘上创建控制文件。卸载后原有两项组件按原序恢复，安装目录已删除。`Audiosrv` 和此前运行的依赖服务 `LightingService` 均已恢复运行，卸载后探测返回 `output`。

## 复现实机验证

**请在获准中断音频的时间段内测试。** 安装和卸载会中断整机播放。验证程序会播放低音量测试音。请保持舒适的监听音量，尊重用户主动静音的选择，并暂停无关播放，避免干扰端点电平测量。不要关闭受保护音频或驱动安全机制。

### 1. 记录初始状态

先构建。在活动控制台会话中打开管理员权限的 64 位 PowerShell，停止其他路由器和客户端。选择已启用音频增强且未部署 WinPcmFork 的默认端点。如果已经安装 WinPcmFork，下列步骤会中止。请保留已有部署，避免将其当作测试产物卸载。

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

在本地保存输出，记录该注册表项是否存在。重点比对单项 `{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5` 和复合链 `{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},13`。同时记录主音量、静音状态和已有安装目录。若初始状态读取失败，请先查明原因。

### 2. 安装、验证与卸载

全程保持默认端点不变。在同一个 PowerShell 窗口中运行以下代码。它只清理本次明确返回安装成功的新部署，即使验证失败也会尝试卸载。如果遇到冲突、归属变化或回滚失败，请先检查实际状态再继续。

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

验证程序输出单个 JSON 对象。通过条件为退出码 0 且 `pass: true`。失败时查看 `stage`、`error` 以及 `states` 中的逐项结果。挂载组件连接成功本身不能证明已交付数据包。单独的探测命令用于检查控制台输出，有独立的退出码。

### 3. 核对还原结果

```powershell
& $setup status --endpoint $target --json
if (Test-Path -LiteralPath $fx) { Get-ItemProperty -LiteralPath $fx | Select-Object -Property $sfx | ConvertTo-Json }
Get-Service Audiosrv
(Get-Service Audiosrv).DependentServices | Select-Object Name, Status
& $setup probe --json
```

逐项比对 SFX 链顺序、增强开关、服务运行状态、主音量设置和安装目录。检查是否有 `cleanupPending`，确认返回 `notInstalled` 且播放正常。若用户主动静音，请尊重 `muted` 状态。若持续无声，请先阅读[权限与恢复](integration.zh-CN.md#权限与恢复)，再决定是否授权再次重启。

### 可选的双登录会话测试

按[跨会话路由](integration.zh-CN.md#跨会话路由)接入宿主提供的服务，在各个已获授权的登录会话中播放不同频率的测试音。除核对流计数外，还要独立测量实际输出。分别检查仅主桌面静音、仅次桌面静音、半增益、应用静音、起始几个缓冲区和接收端失联时的表现。仅注销测试创建的登录会话，并还原初始配置。这类结果应与上面的单桌面实测分开记录。
