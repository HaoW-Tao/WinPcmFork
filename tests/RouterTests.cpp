// Exercise the actual routing table without activating a device or requiring admin.
#include "controller/Router.cpp"
#include "receiver/Player.cpp"
#include "Graph.h"
#include <cstdio>
#include <cstdlib>
#define EXPECT(x)                                                                                            \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "Failed at %d: %s\n", __LINE__, #x);                                             \
            std::exit(1);                                                                                    \
        }                                                                                                    \
    } while (false)

static void WINAPI visit(void* context, DWORD, DWORD, const GUID*, LPCWSTR, BOOL) {
    auto* r = static_cast<WPF_Router*>(context);
    WPF_Status status{};
    EXPECT(WPF_GetStatus(r, &status) == S_OK); // visitor is called outside the lock
}

struct OfflineRouter {
    std::unique_ptr<ControlPage> control = std::make_unique<ControlPage>();
    std::unique_ptr<CapturePage> capture = std::make_unique<CapturePage>();
    WPF_Router r;
    OfflineRouter() {
        r.view = {&control->header, control->slots, &capture->header, capture->rings};
        r.initializePages();
    }
    WPF_Tap* open(const WPF_TapFilter* f = nullptr) {
        WPF_Tap* tap{};
        EXPECT(WPF_OpenTap(&r, f, &tap) == S_OK && tap);
        return tap;
    }
    WPF_Status status() {
        WPF_Status s{};
        EXPECT(WPF_GetStatus(&r, &s) == S_OK);
        return s;
    }
    Route route(REFGUID key) {
        auto index = r.streams.at(key).slot;
        Route rule;
        EXPECT(index < routeCapacity && control->slots[index].load(key, rule));
        return rule;
    }
};

static WPF_TapStats stats(WPF_Tap* tap) {
    WPF_TapStats s{};
    EXPECT(WPF_GetTapStats(tap, &s) == S_OK);
    return s;
}

static void testFanout() {
    OfflineRouter f;
    auto& r = f.r;
    EXPECT(f.status().capacity == 1024 && !f.status().receiverReady);
    const DWORD sid = r.console + 1;
    const GUID key{10};
    r.track(key, sid, 41, L"music");
    r.track(GUID{11}, sid, 42, L"music");
    r.track(GUID{12}, sid + 1, 41, L"video");
    r.track(GUID{13}, r.console, 43, L"waiting");
    auto all = f.open();
    WPF_TapFilter filter{sizeof(filter)};
    auto wildcard = f.open(&filter);
    filter.sessionId = sid;
    auto login = f.open(&filter);
    filter = {sizeof(filter), 0, 41};
    auto process = f.open(&filter);
    filter = {sizeof(filter), 0, 0, key};
    auto stream = f.open(&filter);
    wchar_t name[] = L"music";
    filter = {sizeof(filter), 0, 0, GUID_NULL, name};
    auto session = f.open(&filter);
    filter = {sizeof(filter), sid, 41, key, name};
    auto exact = f.open(&filter);
    filter.pid = 42;
    auto noMatch = f.open(&filter);
    name[0] = L'x'; // Opening a tap must copy the caller's string.
    EXPECT(stats(all).activeStreams == 4 && stats(wildcard).activeStreams == 4);
    EXPECT(stats(login).activeStreams == 2 && stats(process).activeStreams == 2);
    EXPECT(stats(stream).activeStreams == 1 && stats(session).activeStreams == 2);
    EXPECT(stats(exact).activeStreams == 1 && stats(noMatch).activeStreams == 0);
    EXPECT(f.status().tappedStreams == 4 && f.status().secondaryStreams == 0);
    EXPECT(f.route(GUID{13}).action == Action::pass && f.route(GUID{13}).tapSlot < tapCapacity);
    auto assignment = f.route(key);
    EXPECT(assignment.action == Action::pass && assignment.tapSlot < tapCapacity);
    WPF_Packet packet{};
    std::array<float, 4> original{0.5f, -0.75f, 1, 0.125f}, pcm{};
    EXPECT(WPF_ReadTap(all, &packet, nullptr, 0, 0) == S_FALSE);
    Graph graph;
    graph.id = key;
    EXPECT(graph.lane.attach(key, 48000, 2, 2));
    auto send = [&](APO_BUFFER_FLAGS flags) {
        auto input = original;
        APO_CONNECTION_PROPERTY out{reinterpret_cast<UINT_PTR>(input.data()), 2, flags,
                                    APO_CONNECTION_PROPERTY_SIGNATURE};
        graph.process(2, out, r.view);
        return out.u32BufferFlags;
    };
    EXPECT(send(BUFFER_VALID) == BUFFER_VALID);
    r.drainOnce();
    EXPECT(WPF_ReadTap(noMatch, &packet, nullptr, 0, 1) == S_FALSE);
    EXPECT(WPF_ReadTap(exact, &packet, pcm.data(), 3, 0) == HRESULT_FROM_WIN32(ERROR_INSUFFICIENT_BUFFER));
    EXPECT(packet.frames == 2 && packet.channels == 2 && stats(exact).packetsDelivered == 0);
    for (auto t : {all, wildcard, login, process, stream, session}) {
        pcm.fill(0);
        EXPECT(WPF_ReadTap(t, &packet, pcm.data(), 4, 0) == S_OK && pcm == original);
        EXPECT(packet.sessionId == sid && packet.pid == 41 && packet.streamGuid == key &&
               packet.generation == assignment.tapGeneration && !packet.sequence);
    }
    EXPECT(WPF_Attach(&r, sid) == S_OK && f.route(key).action == Action::scale);
    EXPECT(send(BUFFER_VALID) == BUFFER_SILENT);
    r.drainOnce();
    EXPECT(WPF_ReadTap(all, &packet, pcm.data(), 4, 0) == S_OK && pcm == original);
    EXPECT(WPF_Detach(&r, sid) == S_OK && f.route(key).action == Action::pass);
    EXPECT(f.route(key).tapGeneration == assignment.tapGeneration);
    EXPECT(send(BUFFER_SILENT) == BUFFER_SILENT);
    r.drainOnce();
    EXPECT(WPF_ReadTap(all, &packet, nullptr, 0, 0) == S_OK && (packet.flags & WPF_PACKET_SILENT));
    EXPECT(stats(all).framesDelivered == 6);

    // One slow reader has a pending resize. Its retry survives queue eviction.
    for (size_t i = 0; i < Subscription::limit + 3; ++i) {
        EXPECT(send(BUFFER_VALID) == BUFFER_VALID);
        r.drainOnce();
        EXPECT(WPF_ReadTap(all, &packet, pcm.data(), 4, 0) == S_OK && pcm == original);
    }
    EXPECT(stats(all).packetsDropped == 0 && stats(exact).packetsDropped == 5);
    EXPECT(stats(exact).framesDropped == 10 && stats(exact).packetsDelivered == 0);
    EXPECT(WPF_ReadTap(exact, &packet, pcm.data(), 4, 0) == S_OK && !packet.sequence && pcm == original);
    EXPECT(WPF_ReadTap(exact, &packet, pcm.data(), 4, 0) == S_OK && packet.sequence == 6 &&
           (packet.flags & WPF_PACKET_DISCONTINUITY));
    for (auto t : {wildcard, login, process, stream, session, exact, noMatch})
        WPF_CloseTap(t);
    EXPECT(f.status().tappedStreams == 4);
    r.remove(key);
    r.track(GUID{20}, sid, 51, L"new");
    const auto reused = f.route(GUID{20});
    EXPECT(reused.tapSlot == assignment.tapSlot && reused.tapGeneration != assignment.tapGeneration);
    auto& ring = f.capture->rings[reused.tapSlot];
    packet.generation = assignment.tapGeneration;
    EXPECT(!ring.push(packet, pcm.data()));
    packet.generation = reused.tapGeneration;
    EXPECT(ring.push(packet, pcm.data())); // Deliberately wrong stream GUID.
    r.drainOnce();
    EXPECT(WPF_ReadTap(all, &packet, pcm.data(), 4, 0) == S_FALSE);
    WPF_CloseTap(all);
    EXPECT(!f.status().tappedStreams);
    puts("Independent capture, filter intersections, fan-out, timeout, resize, eviction and reuse OK");
}

static void testDrainWorker() {
    WPF_Tap* tap{};
    WPF_Packet packet{};
    {
        OfflineRouter f;
        auto& r = f.r;
        r.buses.clear();
        r.drain = std::thread([&r] { r.drainLoop(); });
        tap = f.open();
        const GUID key{100};
        r.track(key, r.console, 234, L"desktop");
        EXPECT(f.status().tappedStreams == 1 && stats(tap).activeStreams == 1);
        Graph graph;
        graph.id = key;
        EXPECT(graph.lane.attach(key, 48000, 2, 2));
        float samples[]{0.125f, -0.5f};
        APO_CONNECTION_PROPERTY out{reinterpret_cast<UINT_PTR>(samples), 1, BUFFER_VALID,
                                    APO_CONNECTION_PROPERTY_SIGNATURE};
        graph.process(1, out, r.view);
        float pcm[2]{};
        EXPECT(WPF_ReadTap(tap, &packet, pcm, 2, 1000) == S_OK);
        EXPECT(packet.streamGuid == key && pcm[0] == samples[0] && pcm[1] == samples[1]);
    }
    EXPECT(WPF_ReadTap(tap, &packet, nullptr, 0, INFINITE) == HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED));
    EXPECT(stats(tap).activeStreams == 0);
    WPF_CloseTap(tap);
    puts("Threaded drain with no buses, no receiver and router teardown OK");
}
static void testCapacityAndEvents() {
    OfflineRouter f;
    auto& r = f.r;
    auto& h = f.control->header;
    auto generation = h.routerGeneration.load();
    r.initializePages();
    EXPECT(h.routerGeneration.load() > generation);
    EXPECT(f.capture->header.routerGeneration.load() == h.routerGeneration.load());
    auto tap = f.open();
    for (DWORD i = 1; i <= 65; ++i)
        r.track(GUID{i}, r.console + 1, 100 + i, L"capacity");
    EXPECT(f.status().tappedStreams == 64 && f.status().overflows == 1 && f.status().pendingStreams == 1);
    EXPECT(f.route(GUID{65}).tapSlot == UINT32_MAX);
    r.remove(GUID{1});
    EXPECT(f.status().tappedStreams == 64 && !f.status().pendingStreams && f.route(GUID{65}).tapSlot == 0);
    WPF_CloseTap(tap);

    r.notify->id = L"speakers";
    r.notify->OnDefaultDeviceChanged(eCapture, eConsole, L"mic");
    r.notify->OnDefaultDeviceChanged(eRender, eMultimedia, L"headphones");
    r.notify->OnDefaultDeviceChanged(eRender, eConsole, L"speakers");
    EXPECT(!f.status().rebindRequired);
    r.notify->OnDefaultDeviceChanged(eRender, eConsole, L"headphones");
    EXPECT(f.status().rebindRequired);
    r.notify->OnSimpleVolumeChanged(1, FALSE, nullptr);
    EXPECT(WaitForSingleObject(r.notify->wake, 0) == WAIT_OBJECT_0);
    r.notify->OnChannelVolumeChanged(0, nullptr, 0, nullptr);
    EXPECT(WaitForSingleObject(r.notify->wake, 0) == WAIT_OBJECT_0);
    r.notify->OnStateChanged(AudioSessionStateInactive);
    EXPECT(WaitForSingleObject(r.notify->wake, 0) == WAIT_OBJECT_0);
    r.notify->OnSessionDisconnected(DisconnectReasonDeviceRemoval);
    EXPECT(WaitForSingleObject(r.notify->wake, 0) == WAIT_OBJECT_0);

    FlushWindow burst;
    EXPECT(!burst.due(100, 0, 0, 0));
    EXPECT(burst.due(110, 1, 0, 0) && !burst.due(120, 1, 0, 0));
    EXPECT(burst.due(125, 1, 0, 0) && !burst.due(510, 1, 0, 0));
    EXPECT(burst.due(530, 1, 1, 0) && !burst.due(950, 1, 1, 0));
    EXPECT(burst.due(970, 1, 1, 35) && !burst.due(1500, 1, 1, 35));
    puts("Ring capacity, endpoint notifications, session wakeups and bounded ETW flushing OK");
}

static void testMixerSnapshot() {
    WPF_Mixer mixer;
    float level{};
    BOOL muted{};
    EXPECT(WPF_ReadMixer(&mixer, &level, &muted) == E_PENDING);
    mixer.cache(0.25f, FALSE);
    mixer.status = S_OK;
    std::atomic<bool> done{};
    std::thread worker([&] {
        for (unsigned i = 0; i < 50000; ++i)
            mixer.cache(i & 1 ? 0.75f : 0.25f, i & 1);
        done = true;
    });
    do {
        EXPECT(WPF_ReadMixer(&mixer, &level, &muted) == S_OK);
        EXPECT(level == (muted ? 0.75f : 0.25f));
    } while (!done);
    worker.join();
    mixer.status = AUDCLNT_E_DEVICE_INVALIDATED;
    EXPECT(WPF_ReadMixer(&mixer, &level, &muted) == AUDCLNT_E_DEVICE_INVALIDATED);
    puts("Atomic mixer snapshots without a COM object OK");
}

int main() {
    testMixerSnapshot();
    testFanout();
    testDrainWorker();
    testCapacityAndEvents();
    ControlHeader header{};
    std::vector<Slot> slots(300);
    WPF_Router r;
    r.view.header = &header;
    r.view.slots = slots;
    auto console = r.console;
    DWORD other = console + 1, third = console + 2;
    EXPECT(WPF_Attach(&r, 0) == E_INVALIDARG && WPF_Attach(&r, console) == E_INVALIDARG);
    EXPECT(FAILED(WPF_SetVolume(&r, third, 1, FALSE)));
    EXPECT(WPF_SetVolume(&r, console, NAN, FALSE) == E_INVALIDARG);
    EXPECT(WPF_SetVolume(&r, console, -1, FALSE) == E_INVALIDARG);
    auto status = [&]() {
        WPF_Status s{};
        EXPECT(WPF_GetStatus(&r, &s) == S_OK);
        return s;
    };
    auto gain = [&](unsigned n) {
        GUID k{n};
        Route rule;
        auto& stream = r.streams.at(k);
        EXPECT(stream.slot < slots.size() && slots[stream.slot].load(k, rule));
        return rule;
    };
    // Two processes share one mixer instance. One process owns multiple streams.
    r.levels[L"shared"].fill(0.5f);
    r.levels[L"system"].fill(0.7f);
    r.track(GUID{1}, console, 100, L"shared");
    r.track(GUID{2}, console, 200, L"shared");
    r.track(GUID{3}, console, 100, L"system");
    r.track(GUID{4}, console, 300, L"waiting");
    EXPECT(status().consoleStreams == 3 && status().pendingStreams == 1);
    EXPECT(gain(1).gains[0] == 0.5f && gain(2).gains[0] == 0.5f && gain(3).gains[0] == 0.7f);
    r.levels[L"waiting"].fill(1);
    EXPECT(WPF_SetVolume(&r, console, 0.5f, FALSE) == S_OK);
    EXPECT(gain(1).gains[0] == 0.25f && gain(4).gains[0] == 0.5f);
    r.track(GUID{5}, other, 400, L"shared");
    EXPECT(status().secondaryStreams == 0);
    EXPECT(WPF_Attach(&r, other) == S_OK && gain(5).gains[0] == 0);
    EXPECT(header.muteNew.load());
    EXPECT(WPF_SetVolume(&r, other, 0.8f, FALSE) == S_OK);
    EXPECT(!header.muteNew.load());
    EXPECT(WPF_Attach(&r, other) == S_FALSE);
    for (unsigned i = 6; i <= 299; ++i)
        r.track(GUID{i}, other, 400 + i, L"new");
    EXPECT(status().secondaryStreams == 295);
    EXPECT(gain(299).action == Action::scale && gain(299).gains[0] == 0.8f);
    EXPECT(WPF_Attach(&r, third) == S_OK);
    r.track(GUID{300}, third, 600, L"system");
    r.track(GUID{301}, third, 700, L"late");
    EXPECT(status().overflows == 1 && status().pendingStreams == 1);
    EXPECT(WPF_VisitStreams(&r, visit, &r) == S_OK);
    EXPECT(WPF_Detach(&r, other) == S_OK);
    EXPECT(WPF_SetVolume(&r, third, 0.7f, FALSE) == S_OK && gain(301).gains[0] == 0.7f);
    EXPECT(!header.muteNew.load());
    EXPECT(status().pendingStreams == 0);
    EXPECT(WPF_Attach(&r, other) == S_OK && gain(5).gains[0] == 0);
    r.view.header = nullptr;
    puts("Shared sessions, late matches, 3 logins, volume, capacity and slot reuse OK");
}
