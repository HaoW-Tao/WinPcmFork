// SPDX-License-Identifier: MIT
// Copyright (c) 2026 HaoW-Tao and WinPcmFork contributors
using Microsoft.Win32.SafeHandles;
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

namespace WinPcmFork;

[Flags]
public enum PacketFlags : uint { None = 0, Silent = 1, Discontinuity = 2, QpcEstimated = 4 }

[StructLayout(LayoutKind.Sequential)]
public struct WinPcmForkStatus
{
    public uint Capacity, ConsoleStreams, SecondaryStreams, PendingStreams, TappedStreams;
    public uint Overflows, LostEvents, RelayOverruns, RelayUnderruns, RelayStaleDrops;
    [MarshalAs(UnmanagedType.Bool)] public bool ReceiverReady;
    [MarshalAs(UnmanagedType.Bool)] public bool ApoConnected;
    [MarshalAs(UnmanagedType.Bool)] public bool RebindRequired;
}

[StructLayout(LayoutKind.Sequential)]
public struct WinPcmForkPacket
{
    public Guid StreamGuid;
    public uint SessionId, Pid, Generation, SampleRate, Channels, ChannelMask, Frames;
    public ulong Sequence, FramePosition, QpcTimestamp;
    public PacketFlags Flags;
    public readonly int Samples => (Flags & PacketFlags.Silent) != 0 ? 0 : checked((int)(Frames * Channels));
}

[StructLayout(LayoutKind.Sequential)]
public struct WinPcmForkStats
{
    public ulong PacketsDelivered, FramesDelivered, PacketsDropped, FramesDropped;
    public uint ActiveStreams;
}

public readonly record struct StreamInfo(uint SessionId, uint Pid, Guid StreamGuid, string? SessionInstanceId, bool Mapped);

/// <summary>Start on a COM-initialized MTA thread. Dispose taps and the router when finished.</summary>
public sealed class WinPcmForkRouter : IDisposable
{
    private readonly Native.Router handle;
    private WinPcmForkRouter(Native.Router router) => handle = router;

    public static WinPcmForkRouter Start(string? deviceId = null)
    {
        Marshal.ThrowExceptionForHR(Native.WPF_StartRouter(deviceId, out var router));
        return new(router);
    }

    public void Attach(uint sessionId) => Marshal.ThrowExceptionForHR(Native.WPF_Attach(handle, sessionId));
    public void Detach(uint sessionId) => Marshal.ThrowExceptionForHR(Native.WPF_Detach(handle, sessionId));
    public void SetVolume(uint sessionId, float scalar, bool mute = false) =>
        Marshal.ThrowExceptionForHR(Native.WPF_SetVolume(handle, sessionId, scalar, mute));

    public WinPcmForkStatus GetStatus()
    {
        Marshal.ThrowExceptionForHR(Native.WPF_GetStatus(handle, out var status));
        return status;
    }

    public IReadOnlyList<StreamInfo> Streams()
    {
        List<StreamInfo> streams = [];
        Exception? failure = null;
        void Collect(nint _, uint session, uint pid, in Guid id, nint name, int mapped)
        {
            try { streams.Add(new(session, pid, id, Marshal.PtrToStringUni(name), mapped != 0)); }
            catch (Exception e) { failure = e; }
        }
        Marshal.ThrowExceptionForHR(Native.WPF_VisitStreams(handle, Collect, 0));
        if (failure != null) throw failure;
        return streams;
    }

    public WinPcmForkTap OpenTap(uint pid = 0, uint sessionId = 0, Guid streamGuid = default,
                                 string? sessionInstanceId = null)
    {
        Native.Filter filter = new()
        {
            Size = (uint)Marshal.SizeOf<Native.Filter>(), SessionId = sessionId, Pid = pid,
            StreamGuid = streamGuid, SessionInstanceId = sessionInstanceId
        };
        Marshal.ThrowExceptionForHR(Native.WPF_OpenTap(handle, in filter, out var tap));
        return new(tap);
    }
    public void Dispose() => handle.Dispose();
}

public sealed class WinPcmForkTap : IDisposable
{
    private readonly Native.Tap handle;
    internal WinPcmForkTap(Native.Tap tap) => handle = tap;

    /// <summary>Single reader. Reuses or grows pcm. False means timeout. Silent packets have no PCM payload.</summary>
    public bool Read(ref float[] pcm, out WinPcmForkPacket packet, uint timeoutMs = 1000)
    {
        ArgumentNullException.ThrowIfNull(pcm);
        int hr = Native.WPF_ReadTap(handle, out packet, pcm, (uint)pcm.Length, timeoutMs);
        if (hr == unchecked((int)0x8007007A))
        {
            pcm = new float[packet.Samples];
            hr = Native.WPF_ReadTap(handle, out packet, pcm, (uint)pcm.Length, 0);
        }
        Marshal.ThrowExceptionForHR(hr);
        return hr == 0;
    }

    public WinPcmForkStats GetStats()
    {
        Marshal.ThrowExceptionForHR(Native.WPF_GetTapStats(handle, out var stats));
        return stats;
    }
    public void Dispose() => handle.Dispose();
}

public sealed class WinPcmForkMixer : IDisposable
{
    private readonly Native.Mixer handle;

    public WinPcmForkMixer(string label, bool muted = false, string? deviceId = null) =>
        Marshal.ThrowExceptionForHR(Native.WPF_StartMixer(deviceId, label, muted, out handle));

    public (float Scalar, bool Muted) Read()
    {
        Marshal.ThrowExceptionForHR(Native.WPF_ReadMixer(handle, out var scalar, out var muted));
        return (scalar, muted);
    }
    public void Dispose() => handle.Dispose();
}

internal static class Native
{
    private const string Dll = "WinPcmFork.dll";

    internal sealed class Router() : SafeHandleZeroOrMinusOneIsInvalid(true)
    {
        protected override bool ReleaseHandle() { WPF_StopRouter(handle); return true; }
    }
    internal sealed class Tap() : SafeHandleZeroOrMinusOneIsInvalid(true)
    {
        protected override bool ReleaseHandle() { WPF_CloseTap(handle); return true; }
    }
    internal sealed class Mixer() : SafeHandleZeroOrMinusOneIsInvalid(true)
    {
        protected override bool ReleaseHandle() { WPF_StopMixer(handle); return true; }
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    internal struct Filter
    {
        internal uint Size, SessionId, Pid;
        internal Guid StreamGuid;
        [MarshalAs(UnmanagedType.LPWStr)] internal string? SessionInstanceId;
    }
    internal delegate void Visitor(nint context, uint sessionId, uint pid, in Guid key, nint instance, int mapped);

    [DllImport(Dll, CharSet = CharSet.Unicode, ExactSpelling = true)]
    internal static extern int WPF_StartRouter(string? device, out Router router);
    [DllImport(Dll)] private static extern void WPF_StopRouter(nint router);
    [DllImport(Dll)] internal static extern int WPF_Attach(Router router, uint session);
    [DllImport(Dll)] internal static extern int WPF_Detach(Router router, uint session);
    [DllImport(Dll)] internal static extern int WPF_SetVolume(Router router, uint session, float scalar, bool mute);
    [DllImport(Dll)] internal static extern int WPF_GetStatus(Router router, out WinPcmForkStatus status);
    [DllImport(Dll)] internal static extern int WPF_VisitStreams(Router router, Visitor callback, nint context);
    [DllImport(Dll)] internal static extern int WPF_OpenTap(Router router, in Filter filter, out Tap tap);
    [DllImport(Dll)] internal static extern int WPF_ReadTap(Tap tap, out WinPcmForkPacket packet,
        [Out] float[] pcm, uint capacity, uint timeout);
    [DllImport(Dll)] internal static extern int WPF_GetTapStats(Tap tap, out WinPcmForkStats stats);
    [DllImport(Dll)] private static extern void WPF_CloseTap(nint tap);
    [DllImport(Dll, CharSet = CharSet.Unicode, ExactSpelling = true)]
    internal static extern int WPF_StartMixer(string? device, string label, bool muted, out Mixer mixer);
    [DllImport(Dll)] internal static extern int WPF_ReadMixer(Mixer mixer, out float level, out bool muted);
    [DllImport(Dll)] private static extern void WPF_StopMixer(nint mixer);
}
