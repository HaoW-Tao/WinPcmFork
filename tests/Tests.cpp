#include "StreamHost.h"
#include "Graph.h"
#include <array>
#include <vector>
#include "winpcmfork.h"
#include <cstdio>
#include <source_location>
#include <thread>
using namespace wpf;
static void expect(bool value, std::source_location loc = std::source_location::current()) {
    if (!value) {
        fprintf(stderr, "Failed at %s:%u\n", loc.function_name(), loc.line());
        throw E_FAIL;
    }
}
static void testAggregation(IClassFactory* factory) {
    // Use a distinct controlling unknown, as AudioDG does for system effects.
    ComPtr<IUnknown> outer, inner, identity;
    check(factory->QueryInterface(IID_PPV_ARGS(&outer)));
    ComPtr<IAudioProcessingObject> apo;
    expect(factory->CreateInstance(outer.Get(), IID_PPV_ARGS(&apo)) == CLASS_E_NOAGGREGATION);
    check(factory->CreateInstance(outer.Get(), IID_PPV_ARGS(&inner)));
    check(inner.As(&apo));
    check(apo.As(&identity));
    expect(identity.Get() == outer.Get() && inner.Get() != outer.Get());
}
static void testRelay() {
    using namespace wpf;
    ControlHeader header{};
    CaptureHeader capture{};
    std::vector<Slot> slots(300);
    MappingSnapshot view{&header, slots, &capture, {}};
    header.highWater.store(DWORD(slots.size()));
    header.abi.store(version);
    header.broker.store(12);
    header.ready.store(1);
    header.heartbeat.store(GetTickCount64());
    Graph receiver;
    receiver.id.Data1 = 500;
    expect(receiver.lane.attach(receiver.id, 44100, 2, 8192));
    header.receiver.store(scaled(receiver.id, Action::receive, 1));
    auto render = [&](Graph& graph, float* samples, APO_BUFFER_FLAGS flags = BUFFER_VALID,
                      unsigned frames = 1) {
        APO_CONNECTION_PROPERTY p{reinterpret_cast<UINT_PTR>(samples), frames, flags,
                                  APO_CONNECTION_PROPERTY_SIGNATURE};
        graph.process(frames, p, view);
        return p.u32BufferFlags;
    };
    float out[16]{};
    expect(render(receiver, out, BUFFER_SILENT) == BUFFER_SILENT);
    Graph pending;
    pending.id.Data1 = 501;
    expect(pending.lane.attach(pending.id, 44100, 2, 8));
    Graph existing;
    existing.id.Data1 = 502;
    expect(existing.lane.attach(existing.id, 44100, 2, 8));
    expect(render(existing, out) == BUFFER_VALID);
    header.muteNew.store(1);
    expect(render(existing, out) == BUFFER_VALID); // pre-existing stream
    expect(!pending.pendingUntil);
    expect(render(pending, out) == BUFFER_SILENT);
    header.muteNew.store(0);
    expect(render(pending, out) == BUFFER_VALID);
    header.muteNew.store(1);
    pending.pendingUntil = GetTickCount64();
    expect(render(pending, out) == BUFFER_VALID);
    pending.pendingUntil = GetTickCount64() + 100;
    slots[0].store(scaled(pending.id, Action::scale, 1));
    header.routeGeneration.add();
    expect(render(pending, out) == BUFFER_VALID && !pending.pendingUntil);
    header.muteNew.store(0);
    auto sources = std::make_unique<Graph[]>(slots.size());
    for (unsigned i = 0; i < slots.size(); i++) {
        auto& s = sources[i];
        s.id.Data1 = i + 1;
        expect(s.lane.attach(s.id, 44100, i % 2 ? 1 : 2, 8));
        slots[i].store(scaled(s.id, Action::relay, 0.5f));
    }
    for (int pass = 0; pass < 3; pass++) {
        render(receiver, out, BUFFER_SILENT);
        for (unsigned i = 0; i < slots.size(); i++) {
            float input[2]{0.002f, 0.002f};
            expect(render(sources[i], input) == BUFFER_SILENT);
        }
        expect(render(receiver, out, BUFFER_SILENT) == BUFFER_VALID);
        expect(std::abs(out[0] - 0.3f) < 0.0001f && out[0] == out[1]);
    }
    Graph& main = sources[0];
    Graph& full = sources[1];
    float data[4]{0.5f, 0.25f, 0.75f, 0.5f};
    slots[0].store(scaled(main.id, Action::relay, 1));
    // Let the 3ms gain change settle before the partial-read checks.
    float settling[16]{};
    for (int i = 0; i < 17; ++i) {
        expect(render(main, settling, BUFFER_VALID, 8) == BUFFER_SILENT);
        expect(render(receiver, out, BUFFER_SILENT, 8) == BUFFER_VALID);
    }
    expect(render(main, data, BUFFER_VALID, 2) == BUFFER_SILENT);
    expect(render(receiver, out, BUFFER_SILENT) == BUFFER_VALID && out[1] == 0.25f);
    expect(render(receiver, out, BUFFER_SILENT) == BUFFER_VALID && out[0] == 0.75f);
    slots[1].store(scaled(full.id, Action::scale, 0));
    expect(render(full, data) == BUFFER_SILENT);
    slots[1].store(scaled(full.id, Action::scale, 0.5f));
    for (int i = 0; i < 17; ++i)
        expect(render(full, settling, BUFFER_VALID, 8) == BUFFER_VALID);
    data[0] = 0.5f;
    expect(render(full, data) == BUFFER_VALID && data[0] == 0.25f);
    // Slot reuse and receiver restart must not leak the preceding stream's audio.
    expect(render(main, data) == BUFFER_SILENT);
    slots[0].store({});
    expect(render(receiver, out, BUFFER_SILENT) == BUFFER_SILENT);
    expect(render(main, data) == BUFFER_VALID);
    slots[0].store(scaled(main.id, Action::relay, 1));
    header.routeGeneration.add();
    expect(render(main, data) == BUFFER_SILENT);
    header.broker.store(55);
    expect(render(receiver, out, BUFFER_SILENT) == BUFFER_SILENT);
    expect(capture.relayStaleDrops.load() >= 2);
    header.broker.store(0);
    header.ready.store(0);
    slots[1].store(scaled(full.id, Action::scale, 0));
    for (int i = 0; i < 17; ++i)
        render(full, settling, BUFFER_VALID, 8);
    expect(render(full, data) == BUFFER_SILENT);
    expect(render(main, data) == BUFFER_VALID);
    header.heartbeat.store(GetTickCount64() - 3000);
    expect(render(full, data) == BUFFER_VALID);
    expect(render(main, data) == BUFFER_VALID);
    expect(!validVolume(NAN) && !validVolume(-0.1f) && !validVolume(1.1f));
    expect(WPF_Attach(nullptr, 2) == E_POINTER);
    WPF_Receiver* bad = nullptr;
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    if (sid)
        expect(WPF_StartReceiver(nullptr, 1, &bad) == E_ACCESSDENIED && !bad);
    puts("300 streams, mixed widths, slot reuse, stale routes and independent gain OK");
}

struct Rig {
    ControlHeader h{};
    CaptureHeader c{};
    Slot slot{};
    std::unique_ptr<TapRing> ring = std::make_unique<TapRing>();
    MappingSnapshot view{&h, {&slot, 1}, &c, {ring.get(), 1}};
    Graph src, sink;
    explicit Rig(UINT32 limit = 480, UINT32 channels = 2) {
        h.abi.store(version);
        h.heartbeat.store(GetTickCount64());
        h.highWater.store(1);
        h.routerGeneration.store(9);
        c.routerGeneration.store(9);
        c.ringCount.store(1);
        ring->generation.store(42);
        src.id.Data1 = 101;
        sink.id.Data1 = 102;
        expect(src.lane.attach(src.id, 48000, channels, limit, channels == 2 ? KSAUDIO_SPEAKER_STEREO : 0));
        mappings.inject(&view);
    }
    ~Rig() { mappings.inject(nullptr); }
    void route(Action action, float level, bool tap = false) {
        auto rule = scaled(src.id, action, level);
        if (tap) {
            rule.tapSlot = 0;
            rule.tapGeneration = 42;
        }
        slot.store(rule);
        h.routeGeneration.add();
    }
    APO_BUFFER_FLAGS run(Graph& graph, float* data, UINT32 frames, APO_BUFFER_FLAGS flags = BUFFER_VALID) {
        APO_CONNECTION_PROPERTY out{reinterpret_cast<UINT_PTR>(data), frames, flags,
                                    APO_CONNECTION_PROPERTY_SIGNATURE};
        graph.process(frames, out, mappings.get(), flags == BUFFER_VALID ? data : nullptr);
        return out.u32BufferFlags;
    }
    void connect(UINT32 width = 2, DWORD mask = 0) {
        expect(sink.lane.attach(sink.id, 48000, width, 2400, mask));
        h.broker.store(12);
        h.ready.store(1);
        h.receiver.store(scaled(sink.id, Action::receive, 1));
        float empty[maxSpeakers]{};
        expect(run(sink, empty, 1, BUFFER_SILENT) == BUFFER_SILENT);
    }
    WPF_Packet pop(float* samples, size_t count) {
        TapPacketHeader record{};
        expect(ring->peek(record));
        expect(payloadBytes(record.packet) == count * sizeof(float));
        ring->consume(record, samples);
        return record.packet;
    }
};

static void testPeriods() {
    Rig r(96);
    r.route(Action::relay, 1);
    r.connect();
    expect(r.src.lane->capacityFrames == 2400);
    std::array<float, 960> input{}, output{};
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = float(i) / 1024;
    for (int round = 0; round < 12; ++round) {
        for (int i = 0; i < 5; ++i)
            expect(r.run(r.src, input.data() + i * 192, 96) == BUFFER_SILENT);
        expect(r.run(r.sink, output.data(), 480, BUFFER_SILENT) == BUFFER_VALID);
        expect(input == output);
    }
    expect(!r.c.relayOverruns.load() && !r.c.relayUnderruns.load() && !r.c.relayStaleDrops.load());
    expect(r.run(r.sink, output.data(), 1, BUFFER_SILENT) == BUFFER_SILENT);
    expect(r.c.relayUnderruns.load() == 1);
    // Force both the write and the partial read to straddle the physical end.
    for (int i = 0; i < 30; ++i) {
        expect(r.run(r.src, input.data(), 89) == BUFFER_SILENT);
        expect(r.run(r.sink, output.data(), 31, BUFFER_SILENT) == BUFFER_VALID);
        expect(r.run(r.sink, output.data() + 62, 58, BUFFER_SILENT) == BUFFER_VALID);
        expect(std::equal(input.begin(), input.begin() + 178, output.begin()));
    }
    for (int i = 0; i < 26; ++i)
        expect(r.run(r.src, input.data(), 96) == BUFFER_SILENT);
    expect(r.c.relayOverruns.load() == 1 && r.src.lane->discontinuity);
    for (int i = 0; i < 5; ++i) {
        expect(r.run(r.sink, output.data(), 480, BUFFER_SILENT) == BUFFER_VALID);
        for (int j = 0; j < 5; ++j)
            expect(std::equal(input.begin(), input.begin() + 192, output.begin() + 192 * j));
    }
    expect(r.run(r.src, input.data(), 96) == BUFFER_SILENT);
    r.h.routerGeneration.add();
    r.c.routerGeneration.add();
    expect(r.run(r.sink, output.data(), 96, BUFFER_SILENT) == BUFFER_SILENT);
    expect(r.c.relayStaleDrops.load() == 1);
    puts("2ms to 10ms, wrap, partial reads, overflow, underrun and generation OK");
}
static void testSurround() {
    for (UINT32 width : {6u, 8u}) {
        for (UINT32 channels : {1u, 2u}) {
            for (DWORD mask :
                 {0ul, DWORD(width == 6 ? KSAUDIO_SPEAKER_5POINT1 : KSAUDIO_SPEAKER_7POINT1_SURROUND)}) {
                Rig r(1, channels);
                r.route(Action::relay, 1);
                r.connect(width, mask);
                float in[]{0.5f, -0.25f};
                std::array<float, 8> out;
                out.fill(0.125f);
                expect(r.run(r.src, in, 1) == BUFFER_SILENT);
                expect(r.run(r.sink, out.data(), 1) == BUFFER_VALID);
                expect(out[0] == 0.625f && out[1] == (channels == 1 ? 0.625f : -0.125f));
                for (size_t c = 2; c < width; ++c)
                    expect(out[c] == 0.125f);
            }
        }
    }
    puts("Mono and stereo into 5.1 and 7.1 OK");
}
static void testRamps() {
    for (auto action : {Action::scale, Action::relay}) {
        Rig r;
        if (action == Action::relay)
            r.connect();
        std::array<float, 288> data{};
        auto render = [&] {
            data.fill(1);
            if (action == Action::scale)
                return r.run(r.src, data.data(), 144);
            expect(r.run(r.src, data.data(), 144) == BUFFER_SILENT);
            return r.run(r.sink, data.data(), 144, BUFFER_SILENT);
        };
        r.route(action, 1);
        expect(render() == BUFFER_VALID && data.front() == 1);
        auto rule = scaled(r.src.id, action, 0);
        rule.gains[1] = 0.5f;
        r.slot.store(rule);
        expect(render() == BUFFER_VALID);
        for (size_t i = 0; i < 144; ++i) {
            const float t = float(i + 1) / 144.f;
            expect(std::abs(data[2 * i] - (1 - t)) < 0.00001f);
            expect(std::abs(data[2 * i + 1] - (1 - t / 2)) < 0.00001f);
            if (i)
                expect(data[2 * i] < data[2 * i - 2]);
        }
        expect(data[286] == 0 && data[287] == 0.5f);
    }
    puts("Per-channel 144-frame scale and relay ramps OK");
}
static void testTap() {
    for (float level : {0.f, 0.5f}) {
        Rig r;
        r.route(Action::scale, level, true);
        const std::array<float, 4> input{0.25f, 0.75f, -0.125f, -0.5f};
        auto data = input;
        expect(r.run(r.src, data.data(), 2) == (level ? BUFFER_VALID : BUFFER_SILENT));
        for (size_t i = 0; i < data.size(); ++i)
            expect(data[i] == input[i] * level);
        auto packet = r.pop(data.data(), data.size());
        expect(data == input && packet.streamGuid == r.src.id && packet.generation == 42);
        expect(packet.sampleRate == 48000 && packet.channels == 2 && packet.channelMask == 3 &&
               packet.frames == 2);
        expect(!packet.sequence && !packet.framePosition && packet.qpcTimestamp &&
               packet.flags == WPF_PACKET_QPC_ESTIMATED);
        APO_CONNECTION_PROPERTY_V2 v2{{1, 5, BUFFER_SILENT, APO_CONNECTION_PROPERTY_V2_SIGNATURE}, 123456};
        r.src.process(5, v2.property, r.view); // Invalid sample pointer must not be read.
        packet = r.pop(nullptr, 0);
        expect(packet.flags == WPF_PACKET_SILENT && packet.sequence == 1 && packet.framePosition == 2 &&
               packet.frames == 5 && packet.qpcTimestamp == 123456);
        r.route(Action::relay, 0.5f, true);
        r.connect();
        expect(r.run(r.src, data.data(), 2) == BUFFER_SILENT);
        expect(r.run(r.sink, data.data(), 2, BUFFER_SILENT) == BUFFER_VALID);
        for (size_t i = 0; i < data.size(); ++i)
            expect(data[i] == input[i] * 0.5f);
        packet = r.pop(data.data(), data.size());
        expect(data == input && packet.sequence == 2 && packet.framePosition == 7);
    }

    Rig r;
    r.route(Action::pass, 1, true);
    std::array<float, 960> input{}, pcm{};
    for (size_t i = 0; i < input.size(); ++i)
        input[i] = float(i) / 1024.f;
    constexpr UINT64 fits = tapRingBytes / (sizeof(TapPacketHeader) + sizeof(input));
    for (UINT64 i = 0; i <= fits; ++i)
        expect(r.run(r.src, input.data(), 480) == BUFFER_VALID);
    expect(r.ring->droppedPackets.load() == 1 && r.ring->droppedFrames.load() == 480);
    expect(r.ring->pendingDiscontinuity.load() == 1);
    expect(r.pop(pcm.data(), pcm.size()).sequence == 0 && pcm == input);
    expect(r.run(r.src, input.data(), 480) == BUFFER_VALID);
    for (UINT64 i = 1; i < fits; ++i) {
        auto p = r.pop(pcm.data(), pcm.size());
        expect(p.sequence == i && !(p.flags & WPF_PACKET_DISCONTINUITY) && pcm == input);
    }
    auto after = r.pop(pcm.data(), pcm.size());
    expect(after.sequence == fits + 1 && after.framePosition == (fits + 1) * 480 &&
           (after.flags & WPF_PACKET_DISCONTINUITY) && pcm == input);
    expect(r.ring->writeByte.load() == r.ring->readByte.load());
    puts("Standalone, muted, relay, silence, timestamps, tap wrap, drop and discontinuity OK");
}

static void testPublication() {
    Rig r;
    mappings.inject(nullptr);
    float pcm[2]{0.5f, 0.25f};
    expect(r.run(r.src, pcm, 1) == BUFFER_VALID);
    r.h.muteNew.store(1);
    mappings.inject(&r.view);
    Graph ping;
    ping.initialize();
    expect(r.c.streamAnnouncements.load() == 1);
    expect(r.run(r.src, pcm, 1) == BUFFER_VALID && r.src.missed);
    auto rule = scaled(r.src.id, Action::scale, 0);
    r.slot.store(rule);
    // A miss remains cached until the writer publishes its generation.
    expect(r.run(r.src, pcm, 1) == BUFFER_VALID);
    r.h.routeGeneration.add();
    auto stable = r.slot.revision.load();
    r.slot.revision.store(stable | 1);
    expect(r.run(r.src, pcm, 1) == BUFFER_VALID && !r.src.missed);
    r.slot.revision.store(stable);
    expect(r.run(r.src, pcm, 1) == BUFFER_SILENT && !r.src.pendingUntil);

    // Unlink while traversing. Reclaim on the next edit, after the epoch changes.
    r.connect();
    std::atomic<bool> running{true};
    std::thread receiver([&] {
        float dst[2]{};
        while (running.load())
            r.run(r.sink, dst, 1, BUFFER_SILENT);
    });
    for (DWORD i = 0; i < 1000; ++i) {
        Graph temp;
        expect(temp.lane.attach(GUID{1000 + i}, 48000, 2, 96));
    }
    running = false;
    receiver.join();
    r.src.lane.detach();
    expect(!lanes.retired);
    puts("Lazy publication, negative lookup cache, busy seqlock and lane retirement OK");
}
static void testMappedViews() {
    // No Global privileges or audio endpoint. Use owner-only test objects to
    // exercise real read-only atomic loads and a second writable capture view.
    const auto prefix = L"Local\\WinPcmFork.Test." + std::to_wstring(GetCurrentProcessId());
    const auto control = prefix + L".Control", capture = prefix + L".Capture";
    constexpr auto owner = L"D:P(A;;GA;;;OW)";
    Sections host, effect;
    check(host.control.map(control.c_str(), FILE_MAP_WRITE, owner));
    check(host.capture.map(capture.c_str(), FILE_MAP_WRITE, owner));
    check(effect.control.map(control.c_str(), FILE_MAP_READ));
    check(effect.capture.map(capture.c_str(), FILE_MAP_WRITE));
    MEMORY_BASIC_INFORMATION info{};
    expect(VirtualQuery(effect.control.page, &info, sizeof(info)) && info.Protect == PAGE_READONLY);
    expect(VirtualQuery(effect.capture.page, &info, sizeof(info)) && info.Protect == PAGE_READWRITE);
    auto& h = host.control.page->header;
    auto& c = host.capture.page->header;
    MappingSnapshot view{&effect.control.page->header, effect.control.page->slots,
                         &effect.capture.page->header, effect.capture.page->rings};
    SharedMappings manager;
    h.routerGeneration.store(1);
    h.abi.store(version);
    manager.inject(&view);
    expect(!manager.get()); // Only half of the new generation is ready.
    c.routerGeneration.store(1);
    manager.inject(&view);
    expect(manager.get() && c.apoConnected.load() == 1);
    manager.tryBind();
    expect(c.apoConnected.load() == 1);
    h.routerGeneration.add();
    c.routerGeneration.add();
    c.apoConnected.store(0);
    manager.tryBind();
    expect(c.apoConnected.load() == 1);

    const GUID key{19};
    auto& writable = host.control.page->slots[0];
    writable.store(scaled(key, Action::scale, 0.5f));
    Route rule;
    expect(view.slots[0].load(key, rule) && rule.gains[0] == 0.5f);
    std::atomic<bool> done{};
    std::thread writer([&] {
        for (UINT32 i = 0; i < 20000; ++i)
            writable.store(scaled(key, Action::scale, i & 1 ? 0.5f : 0.25f));
        done = true;
    });
    bool consistent = true;
    do {
        if (view.slots[0].load(key, rule))
            for (float gain : rule.gains)
                consistent &= gain == rule.gains[0];
    } while (!done);
    writer.join();
    expect(consistent && view.slots[0].load(key, rule));
    auto& read = host.capture.page->rings[0];
    read.generation.store(1);
    WPF_Packet packet{};
    packet.generation = 1;
    packet.streamGuid = key;
    packet.channels = 2;
    packet.frames = 1;
    packet.sampleRate = 48000;
    float input[]{1, -0.5f}, output[2]{};
    expect(view.rings[0].push(packet, input));
    TapPacketHeader record{};
    expect(read.peek(record));
    read.consume(record, output);
    expect(output[0] == input[0] && output[1] == input[1]);
    puts("Named pagefile sections, read-only control, concurrent publication and restart OK");
}
static void test() {
    testMappedViews();
    testRelay();
    testPeriods();
    testSurround();
    testRamps();
    testTap();
    testPublication();
    wchar_t exe[MAX_PATH]{};
    expect(GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0);
    std::wstring file(exe);
    file.resize(file.find_last_of(L'\\') + 1);
    Module dll;
    dll.load((file + L"WinPcmForkEffect.dll").c_str());
    bool manifest = false;
    EnumResourceNamesW(
        dll.dll, RT_MANIFEST,
        [](HMODULE, LPCWSTR, LPWSTR, LONG_PTR context) -> BOOL {
            *reinterpret_cast<bool*>(context) = true;
            return FALSE;
        },
        reinterpret_cast<LONG_PTR>(&manifest));
    expect(!manifest && (GetLastError() == ERROR_RESOURCE_TYPE_NOT_FOUND ||
                         GetLastError() == ERROR_RESOURCE_DATA_NOT_FOUND));
    puts("Effect DLL has no embedded manifest");
    testAggregation(dll.factory.Get());
    Stream stream;
    stream.create(dll);
    // Windows proposes mono input and stereo output for a WinMM mono WAV.
    constexpr UINT rate = 44100;
    WAVEFORMATEX one{WAVE_FORMAT_IEEE_FLOAT, 1, rate, rate * 4, 4, 32, 0};
    WAVEFORMATEX two{WAVE_FORMAT_IEEE_FLOAT, 2, rate, rate * 8, 8, 32, 0};
    ComPtr<IAudioMediaType> mono, stereo, suggested;
    check(CreateAudioMediaType(&one, sizeof(one), &mono));
    check(CreateAudioMediaType(&two, sizeof(two), &stereo));
    expect(stream.apo->IsInputFormatSupported(stereo.Get(), mono.Get(), &suggested) == S_FALSE);
    expect(suggested.Get() == stereo.Get());
    ComPtr<IAudioSystemEffects2> fx;
    check(stream.apo.As(&fx));
    APO_REG_PROPERTIES* p = nullptr;
    check(stream.apo->GetRegistrationProperties(&p));
    expect(p && p->clsid == effectClass);
    CoTaskMemFree(p);
    expect(FAILED(stream.config->LockForProcess(0, nullptr, 0, nullptr)));
    stream.start(480);
    std::array<float, 960> in{}, out{};
    for (unsigned i = 0; i < in.size(); i++)
        in[i] = float(i) / 1000;
    expect(stream.process(in.data(), out.data(), 480) == BUFFER_VALID && in == out);
    expect(stream.process(in.data(), in.data(), 480) == BUFFER_VALID && in == out);
    expect(stream.process(nullptr, out.data(), 480, BUFFER_SILENT) == BUFFER_SILENT);
    expect(stream.process(in.data(), out.data(), 481) == BUFFER_INVALID);
    expect(stream.rt->CalcInputFrames(480) == 480 && stream.rt->CalcOutputFrames(480) == 480);
    check(stream.config->UnlockForProcess());
    stream.locked = false;
    check(stream.apo->Reset());
    for (auto hz : {32000U, 44100U, 48000U, 96000U, 192000U}) {
        for (auto width : {1, 2, 6, 8}) {
            stream.start(8192, hz, WORD(width));
            std::vector<float> data(size_t(width) * 8192, 0.25f);
            expect(stream.process(data.data(), data.data(), 8192) == BUFFER_VALID);
            check(stream.config->UnlockForProcess());
            stream.locked = false;
        }
    }
    puts("WinPcmForkEffect COM, format, bypass, in-place, silence, bounds and lifetime OK.");
}
int main() {
    try {
        check(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
        test();
        CoUninitialize();
        return 0;
    } catch (HRESULT hr) {
        printf("SFX test failed: 0x%08lx\n", hr);
        return 1;
    }
}
