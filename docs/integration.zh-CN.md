# WinPcmFork 接入指南

[English](integration.md) · [首页](../README.zh-CN.md) · [C API](../include/winpcmfork.h) · [验证记录](verification.zh-CN.md)

| 目标 | 宿主需要提供的组件 |
|---|---|
| [采集混音前 PCM](#单桌面采集) | 一个以管理员权限运行的桌面路由器和一个或多个采集订阅 |
| [调节次桌面音量](#跨会话路由) | 路由器、已核实的 Windows 会话 ID，可选本地音量合成器控制条 |
| [转送主桌面音频](#跨会话路由) | 路由器和宿主提供的 Session 0 接收端，两者使用同一端点 |

三种功能可以同时使用。采集发生在 WinPcmFork 改动播放信号之前。Windows 登录会话 ID 用于按桌面划分进程，音频会话实例则将多条流归到同一个音量控制项。一个 PID 可以拥有多条流。

## 安装与迁移

先运行 `.\build.cmd`。在仓库根目录用 PowerShell 执行以下只读命令。

```powershell
$setup = '.\build\Release\WinPcmForkSetup.exe'
& $setup endpoint
& $setup device
& $setup endpoint-json
& $setup status --json
```

`endpoint` 从 `PKEY_AudioEndpoint_GUID` 读取播放端点 GUID，`device` 返回完整的 `IMMDevice::GetId()` 字符串。`endpoint-json` 分别用 `id` 和 `device` 返回这两个值。默认选择 `eRender/eConsole` 端点。安装工具的 `--endpoint` 接受任一标识。**C API 和 CLI 的 `--device` 使用完整设备 ID。** 向 API 传入 `NULL` 会选择调用者的默认设备，不同登录会话的默认设备可能不同。

`status --json` 无需管理员权限。重点查看 `installed`、存在时的 `installedEndpoint`，以及 `sameEndpoint`、`enhancementsEnabled`、`attached`、`registered`、`hashesMatch`、`ready` 和 `busy`。就绪状态说明安装配置通过检查，实际采集仍需确认收到数据包。

先停止客户端，再在管理员权限的 64 位 PowerShell 中**按需选择一条命令**。变更会中断整机音频。迁移时将 `$deviceId` 设为目标输出的完整 ID，或省略 `--endpoint $deviceId` 以使用当前默认设备。

```powershell
& $setup install --source .\build\Release --json
& $setup migrate --endpoint $deviceId --json
& $setup uninstall --json
```

[Install.ps1](../Install.ps1) 封装了这些操作。不带开关时安装，`-Status` 查询，`-Migrate` 迁移，`-Uninstall` 卸载。可用 `-Endpoint`、`-BuildDirectory` 和 `-Json` 选择端点、二进制文件目录和输出格式。

- 安装程序会占用 `Global\WinPcmFork.Installer` 和 `Global\WinPcmFork.Router`。路由器正在运行时返回 `busy`。COM 注册路径冲突、自有路径含重解析点或音频增强已禁用都会阻止安装。
- 安装与迁移共用一套事务逻辑。目标、注册信息、SFX 链、状态记录和 SHA-256 哈希均匹配时无需重复操作。正常迁移只需一次服务停启，即可从旧端点卸载挂载组件并绑定至新端点。
- 安装程序先打开所有活动依赖服务的句柄，按服务控制管理器（SCM）返回的顺序停止它们，再停止 `Audiosrv`。随后按相反顺序恢复服务，核验端点、注册信息和哈希，最后原子替换 `state.json`。失败时会回滚涉及的端点、二进制文件和注册信息。若重启后才发现问题，回滚可能需要再次中断音频。
- WinPcmFork 前插至复合 SFX 链首位，已有的单项插件会并入链中。卸载时，仅当剩余项只有记录中的原单项、且单项位置未被其他组件占用，才会将它恢复到原位置。其他链成员保持原序，Windows 的音频增强开关保持原样。

## 嵌入原生库

在 x64 MSVC 项目中先定义 `MyHost` 目标，将本仓库放入 `WinPcmFork/` 子目录。库目标会公开头文件目录。

```cmake
add_subdirectory(WinPcmFork)
target_link_libraries(MyHost PRIVATE WinPcmFork)
add_custom_command(TARGET MyHost POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_FILE:WinPcmFork> $<TARGET_FILE_DIR:MyHost>
  VERBATIM)
```

在每个受信任宿主的程序旁部署 `WinPcmFork.dll`，包括接收端。部署时一并构建配套的 `WinPcmForkSetup` 和 `WinPcmForkEffect` 目标。作为顶层项目构建时还会生成示例和测试。调用线程先用 `CoInitializeEx(NULL, COINIT_MULTITHREADED)` 初始化 COM，成功后在清理完毕时配对调用 `CoUninitialize()`。

## 单桌面采集

在交互式登录会话中以管理员权限启动路由器。`WPF_StartRouter` 创建两个共享内存映射，启动 ETW，再短暂打开一条静音引导流。引导流的挂载实例会将映射发布给同一音频引擎内已有的流实例。控制器还会重新设置活动音频会话的原有音量，以触发新的身份关联事件。整个过程无需接收端、附加登录会话或 Session 0 进程。

向 `WPF_OpenTap` 传入 `NULL` 即可匹配该端点所有已识别的流。若需筛选，将 `WPF_TapFilter` 清零并填写 `size`。所有已指定字段必须同时匹配。

| 字段 | 匹配对象 | 通配值 |
|---|---|---|
| `sessionId` | Windows 登录会话 | `0` |
| `pid` | 客户端进程 | `0` |
| `streamGuid` | 单条流 | `GUID_NULL` |
| `sessionInstanceId` | 音频会话实例字符串，精确匹配，打开时复制 | `NULL` |

以下 C 循环接收一个有效的停止事件和一个同步消费回调。初始缓冲区容量为零，按需扩容后先重试**同一个数据包**，再继续读取。容量单位是 float 样本数（`frames × channels`）。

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

- `S_OK` 表示收到一个交错排列的 float32 数据包。`S_FALSE` 表示超时。`HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER)` 会填入 `frames` 和 `channels`，保留当前包供重试。
- `WPF_PACKET_SILENT` 只有时间信息和帧数，没有 PCM 载荷。写入连续时间线时应补零。仅在音量合成器中静音，并不意味着会收到此标志。
- `WPF_PACKET_DISCONTINUITY` 表示存在缺口。按 `(streamGuid, generation)` 分别核对 `sequence` 和 `framePosition`。重新分配后位置从零开始，丢弃的数据仍计入位置。
- `WPF_PACKET_QPC_ESTIMATED` 表示时间戳取自本地 `QueryPerformanceCounter`。否则 `qpcTimestamp` 来自 V2 APO 连接属性。合并数据包前先核对 `sampleRate`、`channels` 和 `channelMask`。
- 每个订阅使用一个读取者。缓冲区复用前复制需保留的数据。销毁句柄时避免并发调用，即使路由器已经停止也要关闭每个订阅。`WPF_GetTapStats` 返回活动流数、已交付和已丢弃的包数与帧数。

控制器提供 1,024 个路由槽位和 64 个各 128 KiB 的采集环形缓冲区。订阅同一条流的多个读取者共享该流的环形缓冲区。环满时丢弃新包。各订阅另有独立的 64 包队列，积压时淘汰最旧的包，等待扩容重试的包会保留。[CLI](../examples/host.cpp) 仅将第一条匹配流写入 float32 WAV。

## .NET 10

在 x64 `net10.0-windows` 宿主中引用 [Managed.csproj](../examples/Managed/Managed.csproj) 或直接加入 [WinPcmFork.cs](../examples/Managed/WinPcmFork.cs)，并随程序部署原生 DLL。在 MTA 线程中运行以下代码，将 `1234` 换成目标 PID。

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

`Read` 会按需扩容，超时返回 `false`。静音包的 `Samples` 为零。通过 `Streams()`、`GetStatus()`、`Attach`、`Detach` 和 `SetVolume` 管理路由。先释放订阅，再释放路由器。需要转送时，宿主另行运行原生接收端。

## 跨会话路由

1. 在主登录会话中以管理员权限启动一个 `WPF_StartRouter`。各进程显式传入相同的设备 ID。宿主负责登录、已认证的进程间通信和服务生命周期。
2. 如需转送主桌面音频，在能写入控制映射的 Session 0 服务的 MTA 工作线程中调用 `WPF_StartReceiver(deviceId, 5000, &receiver)`。握手期间避免在该进程中播放其他音频。启动次桌面播放前核对 HRESULT 和 `WPF_GetStatus` 返回的 `receiverReady`。
3. 对已核实的次登录会话，在启动应用前调用 `WPF_Attach(router, sid)`。新接入的桌面初始静音，重复接入返回 `S_FALSE` 并保留设置。若参与方在跟踪启动前就已播放，可在该会话本地调用 `WPF_Refresh(deviceId)` 请求重新识别。
4. `WPF_SetVolume(router, sid, scalar, mute)` 接受 0 到 1 的线性增益。控制主桌面时传入路由器所在的 Windows 会话 ID，控制次桌面时传入已附加的 ID。静音将有效增益设为零，宿主应保存取消静音时要恢复的值。次桌面增益在 Windows 各应用音量控制之前生效，接收端离线时仍有效。主桌面转送会综合桌面增益、音频会话音量、静音状态和各声道音量。物理设备主音量仍然共享。
5. 如需本地控制条，调用 `WPF_StartMixer`，定期通过 `WPF_ReadMixer` 读取缓存的音量和静音状态，将变化转发给路由器。验证发送方身份并仅允许控制其自身登录会话。退出时调用 `WPF_StopMixer`。托管端对应接口为 `WinPcmForkMixer`、`Read` 和 `Dispose`。
6. 停止测试应用和控制条，仅注销宿主为测试创建的登录会话，并及时调用 `WPF_Detach`，因为会话 ID 可被复用。关闭采集订阅，用 `WPF_StopReceiver` 停止接收端，最后停止路由器。解除附加会撤销分组控制，独立的采集订阅仍可匹配该流。

转送在同一 `audiodg.exe` 进程内完成，要求采样率一致。声道数相同时直接混合。单声道和立体声根据接收端声道掩码映射至前置左右声道，没有掩码时使用声道 0 和 1。每条流的缓冲容量取 50 ms 与最大单次回调帧数中的较大者，无需预填。增益渐变约 3 ms。接收端失联时主桌面恢复 Windows 原生播放，控制器心跳中断约 1.5 秒后挂载组件自动透明直通。

只要有已接入的次桌面增益为零，新建且归属未明的流从首次音频回调起可能被静音最多 100 ms，匹配成功后立即结束抑制。无关流可能丢失开头，匹配较晚的流仍可能出声。请勿依赖该机制实现隔离。

## 监控与设备切换

`WPF_VisitStreams` 在路由器锁外调用访问回调。需要保留的 GUID 和实例字符串应在回调期间复制。`mapped` 描述播放路由分配状态。只用于采集的流即使没有播放路由也能交付 PCM。

通过 `WPF_GetStatus` 查看 `apoConnected`、`tappedStreams`、`pendingStreams`、`overflows`、`lostEvents`、`relayOverruns`、`relayUnderruns` 和 `relayStaleDrops`。ETW 身份关联依赖 Windows 版本。`rebindRequired` 为真表示控制台默认播放端点已切换至绑定设备以外的输出。若要跟随切换，请关闭客户端、解析新默认设备、迁移绑定并重建句柄和筛选条件。系统不会自动迁移。

## 权限与恢复

管理员宿主对两个由系统分页文件支持的共享内存区均可读写。以 Local Service 身份运行的音频引擎只读控制区，可读写采集区。System 和 Administrators 拥有完全访问权限。以下 SDDL 来自 [Control.h](../src/shared/Control.h)。

```text
Global\WinPcmFork.Control.v1  D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;LS)
Global\WinPcmFork.Capture.v1  D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)
```

`%ProgramFiles%\WinPcmFork` 中存放挂载组件 DLL、安装程序和状态 JSON。IPC 无需在磁盘上创建控制文件或音频文件。客户端可以保存采集到的 PCM，包括合成器中已静音的音频。请事先取得授权，妥善保护录音、进程 ID 和会话标识。

完成清理后，在当前活动的控制台登录会话中运行探测。工具使用低音量的 494 Hz `NOPERSIST` 流，核对应用和端点的静音状态，比较音频会话峰值与端点峰值。必须在同一端点上两次测得静音才会判定为无声。其他播放也可能抬高端点电平。

```powershell
& $setup probe --json
```

退出码分别为 `0 output`、`1 silent`、`2 muted`、`3 unknown`、`4 approvalRequired` 和 `5 error`。查看 `appPeak`、`outputPeak`、`volume`、`endpoint` 和 `dependents`。尊重用户主动静音的选择，遇到未知状态或错误时先排查原因。

**恢复操作可能重启 Windows Audio。** 仅在获准中断整机音频后使用管理员控制台。若确认无声且没有活动依赖服务，第一条命令可立即触发重启。若确认无声但有未获准的活动依赖服务，工具返回 `approvalRequired`，不会重启。其他探测结果也不会触发重启。第二种写法中的示例名称需要替换，每个已获准的活动服务分别传一次 `--allow-dependent`。

```powershell
& $setup recover --json
& $setup recover --allow-dependent 'ApprovedServiceName' --json
```

恢复操作会按相反顺序启动服务并再次探测。确认返回 `output`，并核实此前运行的各项服务均已恢复。参见[实机复现与还原步骤](verification.zh-CN.md#复现实机验证)。
