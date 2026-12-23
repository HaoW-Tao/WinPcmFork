#pragma once
#include <windows.h>
#ifdef WPF_BUILD
#define WPF_API __declspec(dllexport)
#else
#define WPF_API __declspec(dllimport)
#endif
#ifdef __cplusplus
extern "C" {
#endif

typedef struct WPF_Router WPF_Router;
typedef struct WPF_Tap WPF_Tap;
typedef struct WPF_Receiver WPF_Receiver;
typedef struct WPF_Mixer WPF_Mixer;

enum { WPF_PACKET_SILENT = 0x1, WPF_PACKET_DISCONTINUITY = 0x2, WPF_PACKET_QPC_ESTIMATED = 0x4 };

typedef struct WPF_Status {
    DWORD capacity, consoleStreams, secondaryStreams, pendingStreams, tappedStreams;
    DWORD overflows, lostEvents, relayOverruns, relayUnderruns, relayStaleDrops;
    BOOL receiverReady, apoConnected, rebindRequired;
} WPF_Status;

/* Set size to sizeof(WPF_TapFilter). All specified fields must match.
   Zero, GUID_NULL and NULL are wildcards. The instance string is copied. */
typedef struct WPF_TapFilter {
    UINT32 size;
    DWORD sessionId, pid;
    GUID streamGuid;
    LPCWSTR sessionInstanceId;
} WPF_TapFilter;

typedef struct WPF_Packet {
    GUID streamGuid;
    DWORD sessionId, pid;
    UINT32 generation, sampleRate, channels, channelMask, frames;
    /* Zero-based positions include dropped packets and restart on reassignment. */
    UINT64 sequence, framePosition, qpcTimestamp;
    UINT32 flags;
} WPF_Packet;

typedef struct WPF_TapStats {
    UINT64 packetsDelivered, framesDelivered, packetsDropped, framesDropped;
    UINT32 activeStreams;
} WPF_TapStats;

/* Core: Pre-Mix Per-Stream PCM Capture */

/* Initialize COM (MTA) first. NULL selects the current default render endpoint.
   Use the same endpoint ID on both sides. Serialize handle destruction with use. */
WPF_API HRESULT WINAPI WPF_StartRouter(LPCWSTR deviceId, WPF_Router** router);
WPF_API void WINAPI WPF_StopRouter(WPF_Router* router);

/* Pre-mix capture works without a receiver. NULL filter selects the entire endpoint.
   Close each tap even if the router has already stopped. */
WPF_API HRESULT WINAPI WPF_OpenTap(WPF_Router* router, const WPF_TapFilter* filter, WPF_Tap** tap);
/* S_OK delivers one packet of interleaved float32. SILENT has no payload.
   S_FALSE means timeout. ERROR_INSUFFICIENT_BUFFER (as HRESULT) returns metadata
   and keeps the packet for retry with frames * channels samples. */
WPF_API HRESULT WINAPI WPF_ReadTap(WPF_Tap* tap, WPF_Packet* packet, float* pcm, UINT32 capacitySamples,
                                   DWORD timeoutMs);
WPF_API HRESULT WINAPI WPF_GetTapStats(WPF_Tap* tap, WPF_TapStats* stats);
WPF_API void WINAPI WPF_CloseTap(WPF_Tap* tap);

WPF_API HRESULT WINAPI WPF_GetStatus(WPF_Router* router, WPF_Status* status);

/* The visitor's pointers are valid only during the callback. */
typedef void(WINAPI* WPF_Visitor)(void* context, DWORD sessionId, DWORD pid, const GUID* streamGuid,
                                  LPCWSTR sessionInstanceId, BOOL mapped);
WPF_API HRESULT WINAPI WPF_VisitStreams(WPF_Router* router, WPF_Visitor visitor, void* context);
WPF_API HRESULT WINAPI WPF_Refresh(LPCWSTR deviceId);

/* Optional Extension: In-Engine Zero-Latency Relay & Per-Session Gain */

WPF_API HRESULT WINAPI WPF_StartReceiver(LPCWSTR deviceId, DWORD timeoutMs, WPF_Receiver** receiver);
WPF_API void WINAPI WPF_StopReceiver(WPF_Receiver* receiver);

/* Each new secondary attachment starts muted. Volume is in [0, 1]. */
WPF_API HRESULT WINAPI WPF_Attach(WPF_Router* router, DWORD secondarySessionId);
WPF_API HRESULT WINAPI WPF_Detach(WPF_Router* router, DWORD secondarySessionId);
WPF_API HRESULT WINAPI WPF_SetVolume(WPF_Router* router, DWORD sessionId, float scalar, BOOL mute);

/* Optional local mixer strip. Forward cached changes via the host's own IPC. */
WPF_API HRESULT WINAPI WPF_StartMixer(LPCWSTR deviceId, LPCWSTR label, BOOL muted, WPF_Mixer** mixer);
WPF_API HRESULT WINAPI WPF_ReadMixer(WPF_Mixer* mixer, float* scalar, BOOL* muted);
WPF_API void WINAPI WPF_StopMixer(WPF_Mixer* mixer);

#ifdef __cplusplus
}
#endif
