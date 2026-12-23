#pragma once
#include "winpcmfork.h"
#include <sddl.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>

namespace wpf {
inline constexpr GUID provider{0xb4e29c67, 0x3a18, 0x4e51, {0x91, 0xf4, 0x6c, 0x2d, 0x8e, 0x0a, 0x5b, 0x73}};
inline constexpr wchar_t controlName[] = L"Global\\WinPcmFork.Control.v1";
inline constexpr wchar_t captureName[] = L"Global\\WinPcmFork.Capture.v1";
inline constexpr wchar_t controlAcl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;LS)";
inline constexpr wchar_t captureAcl[] = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;LS)";
inline constexpr DWORD version = 0x57504601;
inline constexpr unsigned maxSpeakers = 32;
inline constexpr UINT32 routeCapacity = 1024, tapCapacity = 64, tapRingBytes = 128 * 1024;

// The wire layout contains only fixed-size, naturally aligned data. In particular,
// a load from the read-only control mapping must never perform a write.
template <class T> struct Cell {
    static_assert(std::atomic_ref<T>::is_always_lock_free);
    alignas(std::atomic_ref<T>::required_alignment) mutable T value{};
    auto ref() const noexcept { return std::atomic_ref<T>(value); }
    T load(std::memory_order order = std::memory_order_acquire) const noexcept { return ref().load(order); }
    void store(T v, std::memory_order order = std::memory_order_release) noexcept { ref().store(v, order); }
    T add(T n = 1) noexcept { return ref().fetch_add(n, std::memory_order_release); }
};
static_assert(alignof(Cell<DWORD>) >= std::atomic_ref<DWORD>::required_alignment);
static_assert(alignof(Cell<UINT32>) >= std::atomic_ref<UINT32>::required_alignment);
static_assert(alignof(Cell<UINT64>) >= std::atomic_ref<UINT64>::required_alignment);

enum class Action : DWORD { pass, relay, scale, receive };
struct Route {
    GUID key{};
    Action action{};
    UINT32 tapSlot = UINT32_MAX, tapGeneration = 0;
    std::array<float, maxSpeakers> gains{};
};
static_assert(sizeof(Route) == sizeof(DWORD) * (7 + maxSpeakers));
struct Slot {
    Cell<DWORD> revision;
    using Words = std::array<DWORD, sizeof(Route) / sizeof(DWORD)>;
    Cell<DWORD> words[sizeof(Route) / sizeof(DWORD)];

    // One writer. Recover even if an earlier host died during publication.
    void store(const Route& r) noexcept {
        const DWORD odd = revision.load() | 1;
        revision.store(odd);
        std::atomic_thread_fence(std::memory_order_release);
        const auto data = std::bit_cast<Words>(r);
        for (size_t i = 0; i < data.size(); ++i)
            words[i].store(data[i], std::memory_order_relaxed);
        revision.store(odd == MAXDWORD ? 2 : odd + 1);
    }
    // One attempt, including when a slot is being reassigned. An unstable miss
    // must never be remembered by a negative lookup cache.
    bool load(REFGUID key, Route& r, bool* unstable = nullptr) const noexcept {
        const auto before = revision.load();
        Words data;
        bool match = before && !(before & 1) && words[0].load(std::memory_order_relaxed) == key.Data1;
        if (match) {
            for (size_t i = 0; i < data.size(); ++i)
                data[i] = words[i].load(std::memory_order_relaxed);
        }
        std::atomic_thread_fence(std::memory_order_acquire);
        if ((before & 1) || before != revision.load(std::memory_order_relaxed)) {
            if (unstable)
                *unstable = true;
            return false;
        }
        if (!match)
            return false;
        r = std::bit_cast<Route>(data);
        return r.key == key && key != GUID_NULL;
    }
};
struct ControlHeader {
    Cell<UINT64> heartbeat, routerGeneration, routeGeneration;
    Cell<DWORD> abi, broker, ready, muteNew, highWater, nextTapGeneration;
    Slot receiver;
    bool live(ULONGLONG now) const noexcept {
        if (abi.load() != version)
            return false;
        const auto beat = heartbeat.load();
        // The pump can publish a slightly newer tick between the two reads.
        return beat && (now >= beat ? now - beat : beat - now) <= 1500;
    }
};
struct CaptureHeader {
    Cell<UINT64> routerGeneration;
    Cell<DWORD> ringCount, apoConnected, streamAnnouncements, relayOverruns, relayUnderruns, relayStaleDrops;
};

struct TapPacketHeader {
    WPF_Packet packet;
};
inline size_t payloadBytes(const WPF_Packet& p) noexcept {
    return (p.flags & WPF_PACKET_SILENT) ? 0 : size_t(p.frames) * p.channels * sizeof(float);
}
struct TapRing {
    Cell<UINT64> writeByte, readByte, droppedPackets, droppedFrames;
    Cell<UINT32> generation, pendingDiscontinuity, writing;
    std::array<BYTE, tapRingBytes> bytes;

    void put(UINT64 cursor, const void* data, size_t length) noexcept {
        const auto offset = size_t(cursor % tapRingBytes);
        const auto n = std::min(length, tapRingBytes - offset);
        memcpy(bytes.data() + offset, data, n);
        if (n < length)
            memcpy(bytes.data(), static_cast<const BYTE*>(data) + n, length - n);
    }
    void get(UINT64 cursor, void* data, size_t length) const noexcept {
        const auto offset = size_t(cursor % tapRingBytes);
        const auto n = std::min(length, tapRingBytes - offset);
        memcpy(data, bytes.data() + offset, n);
        if (n < length)
            memcpy(static_cast<BYTE*>(data) + n, bytes.data(), length - n);
    }
    // The host only advances readByte. Never rewind the writer while an old
    // callback might still be publishing. Readers also validate key + generation.
    void resetConsumer() noexcept {
        generation.store(0);
        readByte.store(writeByte.load());
        pendingDiscontinuity.store(0);
    }
    void drop(UINT32 frames) noexcept {
        droppedFrames.add(frames);
        droppedPackets.add();
        pendingDiscontinuity.store(1);
    }
    bool push(WPF_Packet p, const float* pcm) noexcept {
        if (!p.generation || generation.load() != p.generation)
            return false;
        // Only needed at slot handoff, when the previous producer may still
        // be in flight. A contender always drops immediately.
        if (writing.ref().exchange(1, std::memory_order_acquire)) {
            drop(p.frames);
            return false;
        }
        const auto w = writeByte.load(std::memory_order_relaxed);
        const auto used = w - readByte.load();
        const auto size = payloadBytes(p);
        const auto total = sizeof(TapPacketHeader) + size;
        bool ok = generation.load() == p.generation;
        if (ok && (total > tapRingBytes || used > tapRingBytes - total || (size && !pcm))) {
            drop(p.frames);
            ok = false;
        }
        if (ok) {
            if (pendingDiscontinuity.ref().exchange(0))
                p.flags |= WPF_PACKET_DISCONTINUITY;
            const TapPacketHeader h{p};
            put(w, &h, sizeof(h));
            if (size)
                put(w + sizeof(h), pcm, size);
            writeByte.store(w + total);
        }
        writing.store(0);
        return ok;
    }
    // Validate all lengths from the writable section before copying or allocating.
    bool peek(TapPacketHeader& h) noexcept {
        const auto r = readByte.load(std::memory_order_relaxed);
        const auto w = writeByte.load();
        if (r == w)
            return false;
        if (w - r >= sizeof(h) && w - r <= tapRingBytes) {
            get(r, &h, sizeof(h));
            const auto& p = h.packet;
            if (p.channels && p.channels <= maxSpeakers && p.frames && p.sampleRate &&
                payloadBytes(p) <= w - r - sizeof(h))
                return true;
        }
        readByte.store(w);
        pendingDiscontinuity.store(1);
        return false;
    }
    void consume(const TapPacketHeader& h, float* dst) noexcept {
        const auto r = readByte.load(std::memory_order_relaxed);
        const auto n = payloadBytes(h.packet);
        if (dst && n)
            get(r + sizeof(h), dst, n);
        readByte.store(r + sizeof(h) + n);
    }
};

struct ControlPage {
    ControlHeader header;
    Slot slots[routeCapacity];
};
struct CapturePage {
    CaptureHeader header;
    TapRing rings[tapCapacity];
};
static_assert(std::is_trivially_copyable_v<ControlPage> && std::is_trivially_copyable_v<CapturePage>);
static_assert(offsetof(ControlPage, slots) == sizeof(ControlHeader));
static_assert(sizeof(WPF_Packet) == 80 && sizeof(TapPacketHeader) == sizeof(WPF_Packet));
struct MappingSnapshot {
    ControlHeader* header{};
    std::span<Slot> slots;
    CaptureHeader* capture{};
    std::span<TapRing> rings;
};

template <class Page> struct Section {
    HANDLE handle{};
    Page* page{};
    Section() = default;
    Section(const Section&) = delete;
    ~Section() {
        if (page)
            UnmapViewOfFile(page);
        if (handle)
            CloseHandle(handle);
    }
    HRESULT map(PCWSTR name, DWORD access, PCWSTR acl = nullptr) noexcept {
        if (acl) {
            PSECURITY_DESCRIPTOR sd{};
            if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl, SDDL_REVISION_1, &sd, nullptr))
                return HRESULT_FROM_WIN32(GetLastError());
            SECURITY_ATTRIBUTES attr{sizeof(attr), sd, FALSE};
            handle = CreateFileMappingW(INVALID_HANDLE_VALUE, &attr, PAGE_READWRITE, 0, sizeof(Page), name);
            const auto error = GetLastError();
            LocalFree(sd);
            if (!handle)
                return HRESULT_FROM_WIN32(error);
        } else {
            handle = OpenFileMappingW(access, FALSE, name);
            if (!handle)
                return HRESULT_FROM_WIN32(GetLastError());
        }
        page = static_cast<Page*>(MapViewOfFile(handle, access, 0, 0, sizeof(Page)));
        return page ? S_OK : HRESULT_FROM_WIN32(GetLastError());
    }
};
struct Sections {
    Section<ControlPage> control;
    Section<CapturePage> capture;
    HRESULT map(bool host, MappingSnapshot& view) noexcept {
        auto hr =
            control.map(controlName, host ? FILE_MAP_WRITE : FILE_MAP_READ, host ? controlAcl : nullptr);
        if (FAILED(hr))
            return hr;
        hr = capture.map(captureName, FILE_MAP_WRITE, host ? captureAcl : nullptr);
        if (SUCCEEDED(hr))
            view = {&control.page->header, control.page->slots, &capture.page->header, capture.page->rings};
        return hr;
    }
};

inline bool validVolume(float v) noexcept {
    return std::isfinite(v) && v >= 0 && v <= 1;
}
inline Route scaled(REFGUID key, Action action, float level) noexcept {
    Route r{key, action};
    r.gains.fill(validVolume(level) ? level : 0);
    return r;
}
} // namespace wpf
