#pragma once
#include "Effect.h"
#include "Control.h"
#include <evntprov.h>
#include <memory>

namespace wpf {
inline REGHANDLE events{};

// Retain both handles and views until DLL unload. A restarted host therefore
// reopens the same pages, invalidates the old routes and advances the generation.
// Only Initialize takes this lock. APOProcess only loads the published pointer.
class SharedMappings {
    SRWLOCK edits = SRWLOCK_INIT;
    std::unique_ptr<Sections> pages;
    MappingSnapshot snapshot;
    std::atomic<const MappingSnapshot*> published{};
    UINT64 announced{};
    void publish(const MappingSnapshot& view) noexcept {
        if (!view.header || view.header->abi.load() != version)
            return;
        const auto generation = view.header->routerGeneration.load();
        if (!generation || !view.capture || view.capture->routerGeneration.load() != generation)
            return;
        if (generation != announced) {
            view.capture->apoConnected.add();
            announced = generation;
        }
        published.store(&view, std::memory_order_release);
    }

  public:
    const MappingSnapshot* get() const noexcept { return published.load(std::memory_order_acquire); }
    void tryBind() noexcept {
        AcquireSRWLockExclusive(&edits);
        if (!pages && !get()) {
            std::unique_ptr<Sections> candidate(new (std::nothrow) Sections);
            if (candidate && SUCCEEDED(candidate->map(false, snapshot)))
                pages = std::move(candidate);
        }
        if (const auto current = get())
            publish(*current);
        else
            publish(snapshot);
        ReleaseSRWLockExclusive(&edits);
    }
#ifdef WPF_OFFLINE
    // The fixture owns both pages until every test graph is idle.
    void inject(const MappingSnapshot* view) noexcept {
        if (view)
            publish(*view);
        else {
            published.store(nullptr, std::memory_order_release);
            announced = 0;
        }
    }
#endif
};
inline SharedMappings mappings;

struct GainRamp {
    std::array<float, maxSpeakers> current{}, target{}, step{};
    std::array<UINT32, maxSpeakers> remaining{};
    bool initialized{};
    void set(const Route& rule, UINT32 rate, UINT32 channels) noexcept {
        const auto duration = std::max(1u, rate * 3 / 1000);
        for (UINT32 c = 0; c < channels; ++c) {
            const float gain = rule.gains[c];
            if (!initialized) {
                current[c] = target[c] = gain;
                remaining[c] = 0;
            } else if (target[c] != gain) {
                target[c] = gain;
                step[c] = (gain - current[c]) / float(duration);
                remaining[c] = duration;
            }
        }
        initialized = true;
    }
    float next(UINT32 c) noexcept {
        if (remaining[c])
            current[c] = --remaining[c] ? current[c] + step[c] : target[c];
        return current[c];
    }
};

struct Format {
    UINT32 rate{}, channels{}, mask{};
    UINT32 index(DWORD speaker) const noexcept {
        if (!mask)
            return speaker == SPEAKER_FRONT_LEFT ? 0 : 1;
        if (!(mask & speaker))
            return UINT32_MAX;
        return UINT32(std::popcount(mask & (speaker - 1)));
    }
    bool accepts(const Format& src) const noexcept {
        return rate == src.rate &&
               (channels == src.channels || (src.channels <= 2 && index(SPEAKER_FRONT_LEFT) < channels &&
                                             index(SPEAKER_FRONT_RIGHT) < channels));
    }
};

// The receiver is the only consumer. A callback never waits for a second
// receiver (e.g. during graph replacement). Odd epochs identify a live traversal.
struct Lane;
struct Lanes {
    std::atomic<Lane*> first{};
    std::atomic<UINT64> epoch{};
    SRWLOCK edits = SRWLOCK_INIT;
    Lane* retired{};
    void reclaim() noexcept;
    ~Lanes();
};
inline Lanes lanes;
struct ReceiverState {
    std::atomic<UINT64> tick{}, generation{};
    std::atomic<DWORD> broker{}, revision{};
    std::atomic<UINT32> rate{}, channels{}, mask{};
};
inline ReceiverState receiverState;
static_assert(std::atomic<Lane*>::is_always_lock_free && std::atomic<UINT64>::is_always_lock_free &&
              std::atomic<UINT32>::is_always_lock_free &&
              std::atomic<const MappingSnapshot*>::is_always_lock_free);

struct Lane {
    std::atomic<Lane*> next{};
    Lane* retiredNext{};
    UINT64 retiredAt{};
    GUID key{};
    Format format{};
    UINT32 capacityFrames{}, maxCallbackFrames{};
    // A descriptor lives only at the first frame of each write. Copy it to the
    // consumer before releasing even one frame of a partially consumed block.
    struct Block {
        UINT64 tick, generation;
        UINT32 frames, slot;
        DWORD broker, revision;
    };
    std::unique_ptr<Block[]> blocks;
    std::unique_ptr<float[]> samples;
    std::atomic<UINT64> writeFrame{}, readFrame{};
    Block current{};
    GainRamp gain;
    bool active{};
    bool discontinuity{};
    UINT64 gainGeneration{};
    DWORD gainRevision{};

    bool push(const float* src, const Block& block, CaptureHeader& stats) noexcept {
        const auto w = writeFrame.load(std::memory_order_relaxed);
        const auto r = readFrame.load(std::memory_order_acquire);
        if (w - r + block.frames > capacityFrames) {
            stats.relayOverruns.add();
            discontinuity = true;
            return false;
        }
        const auto offset = UINT32(w % capacityFrames);
        blocks[offset] = block;
        const auto n = std::min(block.frames, capacityFrames - offset);
        const size_t stride = size_t(format.channels) * sizeof(float);
        auto dst = samples.get() + size_t(offset) * format.channels;
        if (src) {
            memcpy(dst, src, n * stride);
            if (n < block.frames)
                memcpy(samples.get(), src + size_t(n) * format.channels, (block.frames - n) * stride);
        } else {
            memset(dst, 0, n * stride);
            if (n < block.frames)
                memset(samples.get(), 0, (block.frames - n) * stride);
        }
        writeFrame.store(w + block.frames, std::memory_order_release);
        return true;
    }
    void add(float* dst, const float* src, UINT32 frames, const Format& output) noexcept {
        const bool exact = output.channels == format.channels;
        const UINT32 left = output.index(SPEAKER_FRONT_LEFT), right = output.index(SPEAKER_FRONT_RIGHT);
        for (UINT32 i = 0; i < frames; ++i, dst += output.channels, src += format.channels) {
            if (exact) {
                for (UINT32 c = 0; c < format.channels; ++c)
                    dst[c] += src[c] * gain.next(c);
            } else {
                dst[left] += src[0] * gain.next(left);
                dst[right] += src[format.channels - 1] * gain.next(right);
            }
        }
    }
    bool mix(const MappingSnapshot& view, float* dst, UINT32 frames, const Format& output, UINT64 tick,
             UINT64 generation, DWORD broker, DWORD revision) noexcept {
        auto r = readFrame.load(std::memory_order_relaxed);
        const auto end = writeFrame.load(std::memory_order_acquire);
        if (r == end && !active)
            return false;
        UINT32 written = 0;
        Route rule;
        if (r == end) {
            active = current.generation == generation && current.broker == broker &&
                     current.revision == revision && tick <= current.tick + 100 &&
                     current.slot < view.slots.size() && view.slots[current.slot].load(key, rule) &&
                     rule.action == Action::relay;
            if (!active)
                gain.initialized = false;
        }
        while (r < end && written < frames) {
            const auto offset = UINT32(r % capacityFrames);
            if (!current.frames)
                current = blocks[offset];
            if (current.generation != generation || current.broker != broker ||
                current.revision != revision || tick > current.tick + 100 || !output.accepts(format) ||
                current.slot >= view.slots.size() || !view.slots[current.slot].load(key, rule) ||
                rule.action != Action::relay) {
                view.capture->relayStaleDrops.add();
                r += current.frames;
                current.frames = 0;
                active = gain.initialized = false;
                continue;
            }
            if (gainGeneration != generation || gainRevision != revision) {
                gain.initialized = false;
                gainGeneration = generation;
                gainRevision = revision;
            }
            gain.set(rule, output.rate, output.channels);
            const auto n = std::min({frames - written, current.frames, capacityFrames - offset});
            add(dst + size_t(written) * output.channels, samples.get() + size_t(offset) * format.channels, n,
                output);
            r += n;
            written += n;
            current.frames -= n;
            active = true;
        }
        readFrame.store(r, std::memory_order_release);
        if (active && written < frames)
            view.capture->relayUnderruns.add();
        return written != 0;
    }
};

inline void Lanes::reclaim() noexcept {
    // Called under edits, or at unload. A later pass cannot see an unlinked
    // node. Sequentially consistent link/epoch operations order entry vs unlink.
    const auto pass = epoch.load();
    auto p = &retired;
    while (*p) {
        auto node = *p;
        if ((pass & 1) && node->retiredAt == pass) {
            p = &node->retiredNext;
        } else {
            *p = node->retiredNext;
            delete node;
        }
    }
}
inline Lanes::~Lanes() {
    reclaim();
}

class LaneOwner {
    Lane* node{};

  public:
    LaneOwner() = default;
    LaneOwner(const LaneOwner&) = delete;
    Lane* operator->() const noexcept { return node; }
    explicit operator bool() const noexcept { return node != nullptr; }
    bool attach(GUID key, UINT32 rate, UINT32 channels, UINT32 limit, UINT32 mask = 0) noexcept {
        if (node || !limit || !channels || channels > maxSpeakers || !rate)
            return false;
        auto capacity = std::max(limit, UINT32(std::ceil(rate * 0.050)));
        std::unique_ptr<Lane> p(new (std::nothrow) Lane);
        if (!p)
            return false;
        p->blocks.reset(new (std::nothrow) Lane::Block[capacity]());
        p->samples.reset(new (std::nothrow) float[size_t(capacity) * channels]());
        if (!p->blocks || !p->samples)
            return false;
        p->key = key;
        p->format = {rate, channels, mask};
        p->capacityFrames = capacity;
        p->maxCallbackFrames = limit;
        node = p.release();
        AcquireSRWLockExclusive(&lanes.edits);
        lanes.reclaim();
        node->next.store(lanes.first.load());
        lanes.first.store(node);
        ReleaseSRWLockExclusive(&lanes.edits);
        return true;
    }
    void detach() noexcept {
        if (!node)
            return;
        AcquireSRWLockExclusive(&lanes.edits);
        auto p = &lanes.first;
        while (p->load() != node)
            p = &p->load()->next;
        p->store(node->next.load());
        node->retiredAt = lanes.epoch.load();
        node->retiredNext = lanes.retired;
        lanes.retired = node;
        node = nullptr;
        lanes.reclaim();
        ReleaseSRWLockExclusive(&lanes.edits);
    }
    ~LaneOwner() { detach(); }
};

struct Graph {
    GUID id{};
    LaneOwner lane;
    GainRamp gain;
    size_t slot = SIZE_MAX;
    UINT64 pendingUntil{}, lastGeneration{}, missedAt{}, sequence{}, position{};
    UINT32 tapGeneration{};
    bool firstCallback = true, missed = false;

    void initialize() noexcept {
        mappings.tryBind();
        const auto view = mappings.get();
        if (view)
            view->capture->streamAnnouncements.add();
        if (EventActivityIdControl(EVENT_ACTIVITY_CTRL_GET_ID, &id) || id == GUID_NULL)
            return;
        if (events && view && view->header->broker.load() && !view->header->ready.load())
            EventWriteString(events, 4, 0, L"Stream");
    }
    bool lookup(const MappingSnapshot& view, Route& rule) noexcept {
        const auto generation = view.header->routeGeneration.load();
        if (missed && missedAt == generation)
            return false;
        bool unstable = false;
        if (slot < view.slots.size()) {
            if (view.slots[slot].load(id, rule, &unstable))
                return true;
            if (unstable)
                return false;
        }
        const auto end = std::min(view.slots.size(), size_t(view.header->highWater.load()));
        for (slot = 0; slot < end; ++slot) {
            if (view.slots[slot].load(id, rule, &unstable)) {
                missed = false;
                return true;
            }
        }
        slot = SIZE_MAX;
        missed = !unstable;
        missedAt = generation;
        return false;
    }
    void tap(const MappingSnapshot& view, const Route& rule, const APO_CONNECTION_PROPERTY& out,
             const float* input, UINT32 frames) noexcept {
        if (rule.tapSlot >= view.rings.size() || rule.tapSlot >= view.capture->ringCount.load())
            return;
        if (rule.tapGeneration != tapGeneration) {
            tapGeneration = rule.tapGeneration;
            sequence = position = 0;
        }
        const auto& f = lane->format;
        WPF_Packet packet{};
        packet.streamGuid = id;
        packet.generation = tapGeneration;
        packet.sampleRate = f.rate;
        packet.channels = f.channels;
        packet.channelMask = f.mask;
        packet.frames = frames;
        packet.sequence = sequence++;
        packet.framePosition = position;
        position += frames;
        if (!input)
            packet.flags |= WPF_PACKET_SILENT;
        if (lane->discontinuity)
            packet.flags |= WPF_PACKET_DISCONTINUITY;
        if (out.u32Signature == APO_CONNECTION_PROPERTY_V2_SIGNATURE) {
            packet.qpcTimestamp = reinterpret_cast<const APO_CONNECTION_PROPERTY_V2*>(&out)->u64QPCTime;
        } else {
            LARGE_INTEGER now{};
            QueryPerformanceCounter(&now);
            packet.qpcTimestamp = UINT64(now.QuadPart);
            packet.flags |= WPF_PACKET_QPC_ESTIMATED;
        }
        if (view.rings[rule.tapSlot].push(packet, input))
            lane->discontinuity = false;
    }
    void receive(const MappingSnapshot& view, APO_CONNECTION_PROPERTY& out, UINT32 frames, UINT64 tick,
                 UINT64 generation, DWORD broker, DWORD revision) noexcept {
        auto epoch = lanes.epoch.load();
        if ((epoch & 1) || !lanes.epoch.compare_exchange_strong(epoch, epoch + 1))
            return;
        const auto& output = lane->format;
        receiverState.rate = output.rate;
        receiverState.channels = output.channels;
        receiverState.mask = output.mask;
        receiverState.generation = generation;
        receiverState.broker = broker;
        receiverState.revision = revision;
        receiverState.tick = tick;
        auto dst = reinterpret_cast<float*>(out.pBuffer);
        const size_t count = size_t(frames) * output.channels;
        if (out.u32BufferFlags != BUFFER_VALID)
            memset(dst, 0, count * sizeof(float));
        bool any = false;
        for (auto p = lanes.first.load(); p; p = p->next.load())
            any |= p->mix(view, dst, frames, output, tick, generation, broker, revision);
        lanes.epoch.store(epoch + 2);
        if (any) {
            for (size_t k = 0; k < count; ++k)
                dst[k] = std::clamp(dst[k], -1.f, 1.f);
            out.u32BufferFlags = BUFFER_VALID;
        }
    }
    void process(UINT32 frames, APO_CONNECTION_PROPERTY& out, const MappingSnapshot* view,
                 const float* input) noexcept {
        const auto tick = GetTickCount64();
        const auto h = view ? view->header : nullptr;
        const bool live = h && view->capture && h->live(tick);
        if (firstCallback) {
            firstCallback = false;
            if (live && h->muteNew.load())
                pendingUntil = tick + 100;
        }
        const auto generation = live ? h->routerGeneration.load() : 0;
        const auto broker = live ? h->broker.load() : 0;
        const auto revision = live ? h->receiver.revision.load() : 0;
        const bool ready = broker && h->ready.load();
        const bool bound = live && lane && frames && frames <= lane->maxCallbackFrames &&
                           generation == view->capture->routerGeneration.load() && id != GUID_NULL;
        Route rule;
        bool found = false, sink = false;
        if (bound) {
            if (lastGeneration != generation) {
                lastGeneration = generation;
                slot = SIZE_MAX;
                missed = gain.initialized = false;
                tapGeneration = 0;
            }
            sink = ready && h->receiver.load(id, rule) && rule.action == Action::receive;
            found = sink || lookup(*view, rule);
            if (found) {
                pendingUntil = 0;
                tap(*view, rule, out, input, frames);
            }
        }
        // Only now may the output aliasing the original input be modified.
        auto dst = reinterpret_cast<float*>(out.pBuffer);
        out.u32ValidFrameCount = frames;
        out.u32BufferFlags = input && dst ? BUFFER_VALID : BUFFER_SILENT;
        if (!lane || frames > lane->maxCallbackFrames)
            return;
        const auto& f = lane->format;
        if (input && dst && input != dst)
            memcpy(dst, input, size_t(frames) * f.channels * sizeof(float));
        if (!bound || !dst)
            return;
        if (!found) {
            if (missed)
                gain.initialized = false;
            if (h->muteNew.load() && tick < pendingUntil)
                out.u32BufferFlags = BUFFER_SILENT;
            return;
        }
        if (rule.action != Action::scale)
            gain.initialized = false;
        if (sink) {
            receive(*view, out, frames, tick, generation, broker, revision);
        } else if (rule.action == Action::scale) {
            gain.set(rule, f.rate, f.channels);
            bool audible = false;
            for (UINT32 i = 0; i < frames; ++i) {
                for (UINT32 c = 0; c < f.channels; ++c) {
                    const auto level = gain.next(c);
                    audible |= level != 0;
                    if (input)
                        dst[size_t(i) * f.channels + c] *= level;
                }
            }
            if (!audible)
                out.u32BufferFlags = BUFFER_SILENT;
        } else if (rule.action == Action::relay && ready && tick <= receiverState.tick.load() + 100 &&
                   receiverState.generation == generation && receiverState.broker == broker &&
                   receiverState.revision == revision) {
            const Format target{receiverState.rate.load(), receiverState.channels.load(),
                                receiverState.mask.load()};
            if (target.accepts(f)) {
                lane->push(input, {tick, generation, frames, UINT32(slot), broker, revision}, *view->capture);
                out.u32BufferFlags = BUFFER_SILENT;
            }
        }
    }
    void process(UINT32 frames, APO_CONNECTION_PROPERTY& out, const MappingSnapshot& view) noexcept {
        process(frames, out, &view,
                out.u32BufferFlags == BUFFER_VALID ? reinterpret_cast<const float*>(out.pBuffer) : nullptr);
    }
};
} // namespace wpf
