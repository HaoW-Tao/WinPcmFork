#pragma once
#include "Device.h"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>

namespace wpf {
struct RouterLink {
    std::mutex lock;
    WPF_Router* router{};
};
struct Captured {
    WPF_Packet packet{};
    std::vector<float> pcm;
};

struct Subscription {
    DWORD session{}, pid{};
    GUID key{};
    std::wstring instance;
    bool filterInstance{};
    explicit Subscription(const WPF_TapFilter* f) {
        if (f) {
            session = f->sessionId;
            pid = f->pid;
            key = f->streamGuid;
            if (f->sessionInstanceId) {
                instance = f->sessionInstanceId;
                filterInstance = true;
            }
        }
    }
    bool matches(DWORD login, DWORD process, REFGUID stream, const std::wstring& name) const noexcept {
        return (!session || session == login) && (!pid || pid == process) &&
               (key == GUID_NULL || key == stream) && (!filterInstance || instance == name);
    }

    // Each subscriber has its own backlog. PCM is immutable and shared.
    static constexpr size_t limit = 64;
    std::mutex lock;
    std::condition_variable ready;
    std::deque<std::shared_ptr<const Captured>> queue;
    std::shared_ptr<const Captured> retry;
    bool gap{}, retryGap{}, stopped{};
    WPF_TapStats stats{};
    void stop() {
        std::lock_guard guard(lock);
        stopped = true;
        ready.notify_all();
    }
    void noteDrops(UINT64 packets, UINT64 frames) {
        std::lock_guard guard(lock);
        stats.packetsDropped += packets;
        stats.framesDropped += frames;
    }
    void enqueue(const std::shared_ptr<const Captured>& data) {
        std::lock_guard guard(lock);
        queue.push_back(data);
        if (queue.size() > limit) {
            ++stats.packetsDropped;
            stats.framesDropped += queue.front()->packet.frames;
            queue.pop_front();
            gap = true;
        }
        ready.notify_one();
    }
    HRESULT read(WPF_Packet& packet, float* pcm, UINT32 capacity, DWORD timeout) {
        std::unique_lock guard(lock);
        auto available = [&] { return retry || !queue.empty() || stopped; };
        if (timeout == INFINITE)
            ready.wait(guard, available);
        else if (!ready.wait_for(guard, std::chrono::milliseconds(timeout), available))
            return S_FALSE;
        if (stopped)
            return HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED);
        if (!retry) {
            retry = std::move(queue.front());
            queue.pop_front();
            retryGap = gap;
            gap = false;
        }
        packet = retry->packet;
        if (retryGap)
            packet.flags |= WPF_PACKET_DISCONTINUITY;
        if (capacity < retry->pcm.size())
            return HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER);
        if (!retry->pcm.empty()) {
            if (!pcm)
                return E_POINTER;
            memcpy(pcm, retry->pcm.data(), retry->pcm.size() * sizeof(float));
        }
        ++stats.packetsDelivered;
        stats.framesDelivered += packet.frames;
        retry.reset();
        return S_OK;
    }
};
} // namespace wpf

struct WPF_Tap {
    std::shared_ptr<wpf::RouterLink> link;
    std::shared_ptr<wpf::Subscription> subscription;
};
