#include "Sessions.h"
#include "Taps.h"
#include <evntrace.h>
#include <tdh.h>
#include <mutex>
#include <map>
#include <set>
using namespace wpf;
namespace {
constexpr GUID service{0x3d2b6366, 0x47a4, 0x5e10, {0x69, 0x74, 0xe5, 0xf7, 0xde, 0x0d, 0x3f, 0x28}};
constexpr wchar_t logger[] = L"WinPcmFork";

// AudioSrv reports the same stream GUID as the activity in the stream APO's
// Initialize call. A session instance can own several streams.
struct Event {
    EVENT_RECORD* record;
    template <class T> bool read(PCWSTR name, T& dest) const {
        PROPERTY_DATA_DESCRIPTOR prop{reinterpret_cast<ULONGLONG>(name), ULONG_MAX, 0};
        return !TdhGetProperty(record, 0, nullptr, 1, &prop, sizeof(dest), reinterpret_cast<PBYTE>(&dest));
    }
    std::wstring instance() const {
        PROPERTY_DATA_DESCRIPTOR prop{reinterpret_cast<ULONGLONG>(L"sessionInstanceId"), ULONG_MAX, 0};
        ULONG n = 0;
        if (TdhGetPropertySize(record, 0, nullptr, 1, &prop, &n) || !n || n % sizeof(wchar_t))
            return {};
        std::wstring value(n / 2 + 1, 0);
        if (TdhGetProperty(record, 0, nullptr, 1, &prop, n, reinterpret_cast<PBYTE>(value.data())))
            return {};
        value.resize(wcslen(value.c_str()));
        return value;
    }
};

struct Stream {
    GUID key;
    DWORD login, pid;
    std::wstring instance;
    size_t slot = SIZE_MAX;
    bool mapped = false;
    bool overflow = false, pending = false;
    UINT32 tapSlot = UINT32_MAX, tapGeneration{};
    UINT64 drops{}, droppedFrames{};
    bool matches(const Subscription& sub) const noexcept { return sub.matches(login, pid, key, instance); }
};
struct GuidLess {
    bool operator()(const GUID& a, const GUID& b) const { return memcmp(&a, &b, sizeof(a)) < 0; }
};

// Edge-trigger a finite burst. An unresolved session or abandoned receiver
// must not hold the ETW logger in continuous flush mode.
struct FlushWindow {
    UINT64 until{}, next{};
    DWORD seen{}, pending{}, handshake{};
    bool due(UINT64 now, DWORD announced, DWORD waiting, DWORD broker) noexcept {
        if (announced != seen || waiting > pending || (broker && handshake != broker))
            until = now + 400;
        seen = announced;
        pending = waiting;
        handshake = broker;
        if (now >= until || now < next)
            return false;
        next = now + 15;
        return true;
    }
};
} // namespace

struct WPF_Router {
    Handle single, stop{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    Handle started{CreateEventW(nullptr, TRUE, FALSE, nullptr)},
        tapWake{CreateEventW(nullptr, FALSE, FALSE, nullptr)};
    Sections pages;
    MappingSnapshot view;
    TRACEHANDLE trace{}, reader = INVALID_PROCESSTRACE_HANDLE;
    struct Properties {
        EVENT_TRACE_PROPERTIES p{};
        WCHAR name[128]{};
    } props;
    std::thread consumer, pump, core, drain;
    std::wstring id;
    DWORD console = self();
    std::mutex lock;
    std::map<DWORD, float> buses{{console, 1.f}};
    std::map<GUID, Stream, GuidLess> streams;
    std::set<GUID, GuidLess> effects;
    std::vector<BYTE> metadata;
    std::vector<size_t> free;
    GUID sink{};
    size_t next = 0;
    DWORD overflows = 0;
    std::atomic<DWORD> lost{}, eventsLost{}, pendingStreams{};
    bool owns = false;
    Levels levels;
    ComPtr<Notifications> notify;
    std::atomic<HRESULT> startup{E_PENDING};
    std::shared_ptr<RouterLink> link = std::make_shared<RouterLink>();
    std::vector<std::shared_ptr<Subscription>> taps;
    std::array<Stream*, tapCapacity> active{};

    WPF_Router() {
        link->router = this;
        free.reserve(routeCapacity);
        notify.Attach(new Notifications);
    }
    void updateMute() {
        view.header->muteNew.store(std::any_of(buses.begin(), buses.end(), [this](const auto& item) {
            return item.first != console && item.second == 0;
        }));
    }
    void pending(Stream& s, bool waiting) {
        if (waiting != s.pending) {
            s.pending = waiting;
            if (waiting)
                ++pendingStreams;
            else
                --pendingStreams;
        }
    }
    void untap(Stream& s) {
        if (s.tapSlot == UINT32_MAX)
            return;
        view.rings[s.tapSlot].resetConsumer();
        active[s.tapSlot] = nullptr;
        s.tapSlot = UINT32_MAX;
        s.tapGeneration = 0;
    }
    void release(Stream& s) {
        if (s.slot != SIZE_MAX) {
            view.slots[s.slot].store({});
            view.header->routeGeneration.add();
            free.push_back(s.slot);
            s.slot = SIZE_MAX;
        }
        untap(s);
        pending(s, false);
        s.mapped = s.overflow = false;
    }
    bool assignTap(Stream& s) {
        if (s.tapSlot != UINT32_MAX)
            return true;
        for (UINT32 i = 0; i < active.size() && i < view.rings.size(); ++i) {
            if (active[i])
                continue;
            auto& ring = view.rings[i];
            ring.resetConsumer();
            s.tapSlot = i;
            s.tapGeneration = view.header->nextTapGeneration.add() + 1;
            if (!s.tapGeneration)
                s.tapGeneration = view.header->nextTapGeneration.add() + 1;
            s.drops = ring.droppedPackets.load();
            s.droppedFrames = ring.droppedFrames.load();
            active[i] = &s;
            ring.generation.store(s.tapGeneration);
            return true;
        }
        return false;
    }
    // Routing policy and capture are independent. A tap-only stream receives
    // an explicit pass route even if its mixer session has not appeared yet.
    void apply(Stream& s) {
        auto bus = buses.find(s.login);
        const bool wanted =
            std::any_of(taps.begin(), taps.end(), [&](const auto& t) { return s.matches(*t); });
        auto route = scaled(s.key, Action::pass, 1);
        if (bus != buses.end()) {
            if (s.login != console)
                route = scaled(s.key, Action::scale, bus->second);
            else if (auto it = levels.find(s.instance); it != levels.end()) {
                route = scaled(s.key, Action::relay, bus->second);
                for (unsigned c = 0; c < maxSpeakers; ++c)
                    route.gains[c] *= it->second[c];
            }
        }
        const bool missing = bus != buses.end() && route.action == Action::pass;
        if (!wanted && route.action == Action::pass) {
            release(s);
            pending(s, missing);
            return;
        }
        if (s.slot == SIZE_MAX) {
            if (!free.empty()) {
                s.slot = free.back();
                free.pop_back();
            } else if (next < view.slots.size()) {
                s.slot = next++;
                view.header->highWater.store(DWORD(next));
            } else {
                if (!s.overflow)
                    ++overflows;
                s.overflow = true;
                pending(s, true);
                return;
            }
        }
        if (!wanted)
            untap(s);
        const bool full = wanted && !assignTap(s);
        if (full && !s.overflow)
            ++overflows;
        s.overflow = full;
        route.tapSlot = s.tapSlot;
        route.tapGeneration = s.tapGeneration;
        Route previous;
        auto& slot = view.slots[s.slot];
        if (!slot.load(s.key, previous) || previous.action != route.action || previous.gains != route.gains ||
            previous.tapSlot != route.tapSlot || previous.tapGeneration != route.tapGeneration) {
            slot.store(route);
            view.header->routeGeneration.add();
        }
        s.mapped = route.action != Action::pass;
        pending(s, missing || full);
    }
    void retryOverflow() {
        if (pendingStreams.load())
            for (auto& [key, s] : streams)
                if (s.overflow)
                    apply(s);
    }
    void reconcile() {
        for (auto& [key, s] : streams)
            apply(s);
        retryOverflow();
    }
    void track(const GUID& key, DWORD login, DWORD pid, std::wstring instance) {
        std::lock_guard guard(lock);
        auto [it, inserted] = streams.try_emplace(key, Stream{key, login, pid, std::move(instance)});
        auto& s = it->second;
        if (inserted || s.pending) {
            apply(s);
            if (s.login == console && !s.mapped)
                SetEvent(notify->wake);
        }
    }
    void remove(REFGUID key) {
        std::lock_guard guard(lock);
        auto it = streams.find(key);
        if (it != streams.end()) {
            release(it->second);
            streams.erase(it);
            retryOverflow();
        }
    }
    void drainOnce() {
        std::lock_guard guard(lock);
        for (auto s : active) {
            if (!s)
                continue;
            auto& ring = view.rings[s->tapSlot];
            const auto drops = ring.droppedPackets.load();
            if (drops != s->drops) {
                const auto frames = ring.droppedFrames.load();
                for (auto& sub : taps)
                    if (s->matches(*sub))
                        sub->noteDrops(drops - s->drops, frames - s->droppedFrames);
                s->drops = drops;
                s->droppedFrames = frames;
            }
            TapPacketHeader h{};
            // Bound work under the policy lock even for a producer of silence.
            for (unsigned n = 0; n < 64 && ring.peek(h); ++n) {
                if (h.packet.generation != s->tapGeneration || h.packet.streamGuid != s->key) {
                    ring.consume(h, nullptr);
                    continue;
                }
                auto data = std::make_shared<Captured>();
                data->packet = h.packet;
                data->packet.pid = s->pid;
                data->packet.sessionId = s->login;
                data->pcm.resize(payloadBytes(h.packet) / sizeof(float));
                ring.consume(h, data->pcm.data());
                for (auto& sub : taps)
                    if (s->matches(*sub))
                        sub->enqueue(data);
            }
        }
    }
    void drainLoop() {
        Handle timer{CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                            TIMER_MODIFY_STATE | SYNCHRONIZE)};
        HANDLE handles[]{stop, tapWake, timer};
        while (true) {
            bool busy;
            {
                std::lock_guard guard(lock);
                busy = !taps.empty();
            }
            LARGE_INTEGER due{};
            due.QuadPart = -30000; // Relative 3 ms, without changing global timer resolution.
            const bool timed = busy && timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
            auto rc = WaitForMultipleObjects(timed ? 3 : 2, handles, FALSE, busy && !timed ? 3 : INFINITE);
            if (rc == WAIT_OBJECT_0 || rc == WAIT_FAILED)
                return;
            try {
                drainOnce();
            } catch (...) {
                ++lost;
            }
        }
    }

    void initializePages() {
        auto& h = *view.header;
        h.abi.store(0);
        h.broker.store(0);
        h.ready.store(0);
        h.muteNew.store(0);
        h.highWater.store(0);
        h.receiver.store({});
        for (auto& s : view.slots)
            s.store({});
        const auto generation = h.routerGeneration.add() + 1;
        h.routeGeneration.add();
        auto& c = *view.capture;
        c.routerGeneration.store(generation);
        c.ringCount.store(DWORD(view.rings.size()));
        c.apoConnected.store(0);
        c.streamAnnouncements.store(0);
        c.relayOverruns.store(0);
        c.relayUnderruns.store(0);
        c.relayStaleDrops.store(0);
        for (auto& ring : view.rings)
            ring.resetConsumer();
        h.heartbeat.store(GetTickCount64());
        h.abi.store(version);
    }
    void flushLoop() {
        FlushWindow burst;
        burst.until = GetTickCount64() + 400; // Include pre-existing sessions on startup.
        UINT64 heartbeat = 0;
        auto& h = *view.header;
        do {
            auto tick = GetTickCount64();
            if (tick >= heartbeat) {
                h.heartbeat.store(tick);
                heartbeat = tick + 250;
            }
            if (burst.due(tick, view.capture->streamAnnouncements.load(), pendingStreams.load(),
                          h.ready.load() ? 0 : h.broker.load())) {
                if (ControlTraceW(trace, nullptr, &props.p, EVENT_TRACE_CONTROL_FLUSH))
                    ++lost;
                eventsLost = props.p.EventsLost;
            }
        } while (WaitForSingleObject(stop, 15) == WAIT_TIMEOUT);
    }
    void monitor() {
        Sessions sessions;
        sessions.open(id.c_str(), notify.Get());
        auto refresh = [&](bool nudge) {
            auto snapshot = sessions.read(nudge);
            std::lock_guard guard(lock);
            levels.swap(snapshot);
            reconcile();
        };
        refresh(true);
        // Capture is optional. A failed ping must not disable routing or prevent
        // a later Initialize from binding on the next real stream.
        try {
            bootstrap(id.c_str(), *view.capture);
        } catch (...) {
            ++lost;
        }
        startup = S_OK;
        SetEvent(started);
        HANDLE signals[]{stop, notify->wake};
        for (;;) {
            const auto rc = WaitForMultipleObjects(2, signals, FALSE, 5000);
            if (rc == WAIT_OBJECT_0 || rc == WAIT_FAILED)
                return;
            try {
                refresh(false);
            } catch (...) {
                ++lost;
            }
        }
    }
    void runCore() {
        auto hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            try {
                monitor();
            } catch (...) {
                startup = failure();
            }
            CoUninitialize();
        } else
            startup = hr;
        SetEvent(started);
    }
    void event(Event ev) {
        auto& h = ev.record->EventHeader;
        auto map = view.header;
        if (h.ProviderId == provider) {
            if (!map->broker.load() || map->ready.load() || h.ActivityId == GUID_NULL)
                return;
            effects.insert(h.ActivityId);
        } else {
            ULONG bytes = ULONG(metadata.size());
            auto info = [&] { return reinterpret_cast<TRACE_EVENT_INFO*>(metadata.data()); };
            ULONG rc = TdhGetEventInformation(ev.record, 0, nullptr, info(), &bytes);
            if (rc == ERROR_INSUFFICIENT_BUFFER) {
                metadata.resize(bytes);
                rc = TdhGetEventInformation(ev.record, 0, nullptr, info(), &bytes);
            }
            if (rc || !info()->EventNameOffset)
                return;
            auto name = reinterpret_cast<PCWSTR>(metadata.data() + info()->EventNameOffset);
            if (!wcscmp(name, L"StreamDestroy")) {
                effects.erase(h.ActivityId);
                if (sink == h.ActivityId) {
                    sink = {};
                    map->ready.store(0);
                    map->receiver.store({});
                }
                remove(h.ActivityId);
                return;
            }
            if (wcscmp(name, L"StreamVolumeChange"))
                return;
            DWORD pid = 0, login = 0;
            GUID key{};
            if (!ev.read(L"processId", pid) || !pid || !ev.read(L"StreamGUID", key) || key == GUID_NULL)
                return;
            auto instance = ev.instance();
            if (!instance.starts_with(id))
                return;
            if (pid == map->broker.load()) {
                if (map->ready.load())
                    return;
                sink = key;
            } else {
                if (!ProcessIdToSessionId(pid, &login))
                    return;
                track(key, login, pid, std::move(instance));
                return;
            }
        }
        if (!map->ready.load() && sink != GUID_NULL && effects.contains(sink)) {
            map->receiver.store(scaled(sink, Action::receive, 1));
            map->ready.store(1);
            effects.clear();
        }
    }

    HRESULT start(PCWSTR device) {
        if (!console || !stop || !started || !tapWake || !notify->wake)
            return E_ACCESSDENIED;
        id = deviceId(device);
        single.h = CreateMutexW(nullptr, FALSE, L"Global\\WinPcmFork.Router");
        if (!single.h)
            return HRESULT_FROM_WIN32(GetLastError());
        if (GetLastError() == ERROR_ALREADY_EXISTS)
            return HRESULT_FROM_WIN32(ERROR_BUSY);
        check(pages.map(true, view));
        owns = true;
        initializePages();
        notify->id = id;
        auto& p = props.p;
        p.Wnode.BufferSize = sizeof(props);
        p.Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p.Wnode.ClientContext = 1;
        p.LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p.LoggerNameOffset = offsetof(Properties, name);
        auto rc = StartTraceW(&trace, logger, &p);
        if (rc == ERROR_ALREADY_EXISTS) {
            Properties old = props;
            ControlTraceW(0, logger, &old.p, EVENT_TRACE_CONTROL_STOP);
            rc = StartTraceW(&trace, logger, &p);
        }
        if (rc) {
            trace = 0;
            return HRESULT_FROM_WIN32(rc);
        }
        EVENT_TRACE_LOGFILEW file{};
        file.LoggerName = const_cast<LPWSTR>(logger);
        file.Context = this;
        file.ProcessTraceMode = PROCESS_TRACE_MODE_EVENT_RECORD | PROCESS_TRACE_MODE_REAL_TIME;
        file.EventRecordCallback = [](EVENT_RECORD* item) {
            auto owner = static_cast<WPF_Router*>(item->UserContext);
            try {
                owner->event({item});
            } catch (...) {
                ++owner->lost;
            }
        };
        reader = OpenTraceW(&file);
        if (reader == INVALID_PROCESSTRACE_HANDLE)
            return HRESULT_FROM_WIN32(GetLastError());
        for (auto guid : {service, provider}) {
            rc = EnableTraceEx2(trace, &guid, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, ~0ULL,
                                0, 0, nullptr);
            if (rc)
                return HRESULT_FROM_WIN32(rc);
        }
        consumer = std::thread([this] { ProcessTrace(&reader, 1, nullptr, nullptr); });
        pump = std::thread([this] { flushLoop(); });
        drain = std::thread([this] { drainLoop(); });
        core = std::thread([this] { runCore(); });
        if (WaitForSingleObject(started, INFINITE) != WAIT_OBJECT_0)
            return HRESULT_FROM_WIN32(GetLastError());
        return startup.load();
    }
    ~WPF_Router() {
        if (stop)
            SetEvent(stop);
        {
            std::lock_guard guard(link->lock);
            link->router = nullptr;
            for (auto& sub : taps)
                sub->stop();
        }
        if (core.joinable())
            core.join();
        if (drain.joinable())
            drain.join();
        if (pump.joinable())
            pump.join();
        if (reader != INVALID_PROCESSTRACE_HANDLE)
            CloseTrace(reader);
        if (trace)
            ControlTraceW(trace, nullptr, &props.p, EVENT_TRACE_CONTROL_STOP);
        if (consumer.joinable())
            consumer.join();
        if (owns) {
            view.header->abi.store(0);
            view.header->broker.store(0);
            view.header->ready.store(0);
            view.header->muteNew.store(0);
            view.header->heartbeat.store(0);
            view.header->highWater.store(0);
            view.header->receiver.store({});
            for (auto& slot : view.slots)
                slot.store({});
            for (auto& ring : view.rings)
                ring.resetConsumer();
        }
    }
};
HRESULT WINAPI WPF_Refresh(LPCWSTR id) {
    try {
        Sessions sessions;
        sessions.open(deviceId(id).c_str(), nullptr);
        sessions.read(true);
        return S_OK;
    } catch (...) {
        return failure();
    }
}
HRESULT WINAPI WPF_StartRouter(LPCWSTR id, WPF_Router** result) {
    if (!result)
        return E_POINTER;
    *result = nullptr;
    try {
        auto r = std::make_unique<WPF_Router>();
        check(r->start(id));
        *result = r.release();
        return S_OK;
    } catch (...) {
        return failure();
    }
}
void WINAPI WPF_StopRouter(WPF_Router* r) {
    delete r;
}

HRESULT WINAPI WPF_Attach(WPF_Router* r, DWORD sid) {
    if (!r)
        return E_POINTER;
    if (!sid || sid == MAXDWORD || sid == r->console)
        return E_INVALIDARG;
    try {
        std::lock_guard guard(r->lock);
        if (!r->buses.emplace(sid, 0.f).second)
            return S_FALSE;
        r->updateMute();
        for (auto& [k, s] : r->streams)
            if (s.login == sid)
                r->apply(s);
        return S_OK;
    } catch (...) {
        return failure();
    }
}
HRESULT WINAPI WPF_Detach(WPF_Router* r, DWORD sid) {
    if (!r)
        return E_POINTER;
    if (sid == r->console)
        return E_INVALIDARG;
    std::lock_guard guard(r->lock);
    if (!r->buses.erase(sid))
        return S_FALSE;
    r->updateMute();
    for (auto& [k, s] : r->streams)
        if (s.login == sid)
            r->apply(s);
    r->retryOverflow();
    return S_OK;
}
HRESULT WINAPI WPF_SetVolume(WPF_Router* r, DWORD sid, float level, BOOL mute) {
    if (!r)
        return E_POINTER;
    if (!validVolume(level))
        return E_INVALIDARG;
    std::lock_guard guard(r->lock);
    auto it = r->buses.find(sid);
    if (it == r->buses.end())
        return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    it->second = mute ? 0.f : level;
    r->updateMute();
    for (auto& [k, s] : r->streams)
        if (s.login == sid)
            r->apply(s);
    return S_OK;
}
HRESULT WINAPI WPF_GetStatus(WPF_Router* r, WPF_Status* status) {
    if (!r || !status)
        return E_POINTER;
    std::lock_guard guard(r->lock);
    *status = {};
    status->capacity = DWORD(r->view.slots.size());
    status->overflows = r->overflows;
    status->lostEvents = r->lost.load() + r->eventsLost.load();
    status->receiverReady = r->view.header->ready.load() != 0;
    status->rebindRequired = r->notify->rebind.load();
    status->pendingStreams = r->pendingStreams.load();
    if (auto capture = r->view.capture) {
        status->apoConnected = capture->apoConnected.load() != 0;
        status->relayOverruns = capture->relayOverruns.load();
        status->relayUnderruns = capture->relayUnderruns.load();
        status->relayStaleDrops = capture->relayStaleDrops.load();
    }
    for (auto& [k, s] : r->streams) {
        if (s.tapSlot != UINT32_MAX)
            ++status->tappedStreams;
        if (s.mapped) {
            if (s.login == r->console)
                ++status->consoleStreams;
            else
                ++status->secondaryStreams;
        }
    }
    return S_OK;
}
HRESULT WINAPI WPF_VisitStreams(WPF_Router* r, WPF_Visitor visit, void* context) {
    if (!r || !visit)
        return E_POINTER;
    try {
        std::vector<Stream> copy;
        {
            std::lock_guard guard(r->lock);
            for (auto& [k, s] : r->streams)
                copy.push_back(s);
        }
        for (auto& s : copy)
            visit(context, s.login, s.pid, &s.key, s.instance.c_str(), s.mapped);
        return S_OK;
    } catch (...) {
        return failure();
    }
}

HRESULT WINAPI WPF_OpenTap(WPF_Router* r, const WPF_TapFilter* filter, WPF_Tap** result) {
    if (!result)
        return E_POINTER;
    *result = nullptr;
    if (!r)
        return E_POINTER;
    if (filter && filter->size < sizeof(WPF_TapFilter))
        return E_INVALIDARG;
    try {
        auto tap = std::make_unique<WPF_Tap>();
        tap->link = r->link;
        tap->subscription = std::make_shared<Subscription>(filter);
        {
            std::lock_guard guard(r->lock);
            r->taps.push_back(tap->subscription);
            r->reconcile();
        }
        SetEvent(r->tapWake);
        *result = tap.release();
        return S_OK;
    } catch (...) {
        return failure();
    }
}
HRESULT WINAPI WPF_ReadTap(WPF_Tap* tap, WPF_Packet* packet, float* pcm, UINT32 capacity, DWORD timeout) {
    if (!tap || !packet)
        return E_POINTER;
    try {
        auto sub = tap->subscription;
        return sub->read(*packet, pcm, capacity, timeout);
    } catch (...) {
        return failure();
    }
}
HRESULT WINAPI WPF_GetTapStats(WPF_Tap* tap, WPF_TapStats* stats) {
    if (!tap || !stats)
        return E_POINTER;
    auto& sub = *tap->subscription;
    std::lock_guard lifetime(tap->link->lock);
    {
        std::lock_guard guard(sub.lock);
        *stats = sub.stats;
    }
    if (auto r = tap->link->router) {
        std::lock_guard guard(r->lock);
        for (auto s : r->active)
            if (s && s->matches(sub))
                ++stats->activeStreams;
    }
    return S_OK;
}
void WINAPI WPF_CloseTap(WPF_Tap* tap) {
    if (!tap)
        return;
    std::unique_ptr<WPF_Tap> owner(tap);
    std::lock_guard lifetime(tap->link->lock);
    if (auto r = tap->link->router) {
        std::lock_guard guard(r->lock);
        std::erase(r->taps, tap->subscription);
        r->reconcile();
        SetEvent(r->tapWake);
    }
    tap->subscription->stop();
}
