// Offline only. No service manager, endpoint activation or registry access.
#include "setup/ConsoleRecovery.h"
#include "setup/Files.h"
#include "../examples/Wave.h"
#include "Fidelity.h"
#include <cstdio>
#include <source_location>

using namespace setup;
static void expect(bool pass, std::source_location at = std::source_location::current()) {
    if (!pass)
        throw std::runtime_error("Assertion at line " + std::to_string(at.line()));
}
template <class Fn> static void expectFailure(Fn action, const std::string& reason) {
    try {
        action();
    } catch (...) {
        expect(diagnostic().find(reason) != std::string::npos);
        return;
    }
    throw std::runtime_error("Expected failure: " + reason);
}
static const wstring a = L"{E6A1D862-78F3-41C4-90DC-8653EEE980D3}";
static const wstring b = L"{C9453E73-8C5C-4463-9984-AF8BAB2FF10C}";
static void policy() {
    Effects empty{};
    auto first = empty.attach();
    expect(first.chain == Names{effect} && first.detach({}) == empty);
    Effects single{a};
    auto added = single.attach();
    expect(added.single.empty() && added.chain == Names{effect, a});
    expect(added.detach(a) == single && added.attach() == added);
    added.chain.push_back(b);
    expect(added.detach(a).chain == Names{a, b} && added.detach(a).single.empty());
    Effects chain{L"", {a, b}};
    expect(chain.attach().chain == Names{effect, a, b});
    expect(chain.attach().detach({}) == chain);
    expect(chain.detach(a) == chain);
    Effects both{a, {b}};
    expect(both.attach().chain == Names{effect, b, a});
    Effects disabled{a, {}, 1};
    expectFailure([&] { disabled.attach(); }, "enhancements_disabled");
    auto edited = chain.attach();
    edited.disabled = 1ul;
    edited.single = b;
    expect(edited.detach(a).single == b && edited.detach(a).disabled == 1ul);
    expect(!parseGuid(L"..\\Render") && !parseGuid(L"{broken}"));
    expect(parseGuid(a.substr(1, 36)) == a);
    puts("Single promotion, composite preservation, disabled enhancements and ownership OK");
}

static void filesAndWave() {
    expect(sha256("abc") == L"BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD");
    State state{{a, L"endpoint\\音频\"0"}, b, sha256("effect"), sha256("setup"), true};
    expect(State::parse(state.serialize()) == state);
    auto invalid = state;
    invalid.endpoint.id = L"..\\other";
    expectFailure([&] { State::parse(invalid.serialize()); }, "invalid state");
    const auto tmp = temporary(std::filesystem::current_path() / L"test");
    struct Cleanup {
        Path path;
        ~Cleanup() { DeleteFileW(path.c_str()); }
    } cleanup{tmp};
    publishFile(tmp, state.serialize());
    OwnedFile record(tmp);
    record.replace("new");
    expect(readFile(tmp) == "new");
    record.undo();
    expect(State::parse(readFile(tmp)) == state);
    record.remove();
    expect(!present(tmp));
    record.undo();
    expect(readFile(tmp) == state.serialize());
    Wave wave;
    WPF_Packet packet{};
    packet.channels = 2;
    packet.sampleRate = 48000;
    packet.frames = 1;
    float data[]{0.25f, -0.5f};
    wave.append(tmp.c_str(), packet, data);
    packet.flags = WPF_PACKET_SILENT;
    wave.append(tmp.c_str(), packet, nullptr);
    wave.finish();
    auto wav = readFile(tmp);
    auto word = [&](size_t offset) {
        UINT32 value{};
        memcpy(&value, wav.data() + offset, sizeof(value));
        return value;
    };
    expect(wav.size() == 74 && wav.starts_with("RIFF") && word(4) == 66 && wav.substr(8, 8) == "WAVEfmt ");
    expect(word(20) == 0x00020003 && word(24) == 48000 && word(46) == 2 && word(54) == 16);
    expect(!memcmp(wav.data() + 58, data, sizeof(data)) && !word(66) && !word(70));
    puts("State JSON, SHA-256, atomic file undo and float WAV headers/PCM/silence OK");
}
static void recovery() {
    Sample silent{0.001f, 0, 1, false, L"one"};
    auto sound = silent;
    sound.outputPeak = 0.0001f;
    expect(classify(sound) == Output::Output && classify(silent) == Output::Silent);
    expect(classify({0, 0, 1}) == Output::Unknown);
    expect(classify({1, 1, 1, true}) == Output::Muted && classify({1, 0, 0}) == Output::Muted);
    expect(classify({1, 1e-10f, 1}) == Output::Silent);
    int calls = 0;
    Sample s;
    expect(inspect(
               [&] {
                   ++calls;
                   return sound;
               },
               s) == Output::Output &&
           calls == 1);
    calls = 0;
    expect(inspect(
               [&] {
                   ++calls;
                   return silent;
               },
               s) == Output::Silent &&
           calls == 2);
    calls = 0;
    expect(inspect([&] { return calls++ ? sound : silent; }, s) == Output::Output && calls == 2);
    calls = 0;
    auto other = silent;
    other.endpoint = L"two";
    expect(inspect([&] { return calls++ ? other : silent; }, s) == Output::Unknown);
    expect(approved({}, {}));
    expect(!approved({L"A", L"B"}, {L"A"}));
    expect(approved({L"A", L"B"}, {L"b", L"a", L"C"}));
    puts("Repeated silence on the same endpoint, mute, unknown, approval OK");
}
struct FakeService {
    wstring name;
    Names& log;
    bool failStop{}, failWait{}, failRestore{};
    void stop() {
        log.push_back(L"-" + name);
        require(!failStop, "stop");
    }
    void awaitStop() { require(!failWait, "timeout"); }
    void restore() {
        log.push_back(L"+" + name);
        require(!failRestore, "restore");
    }
};
static void transactions() {
    Names log;
    std::vector<FakeService> services{{L"A", log}, {L"B", log}, {L"audio", log}};
    services[1].failWait = true;
    expectFailure([&] { interrupted(services, [] { throw std::runtime_error("unexpected mutation"); }); },
                  "timeout");
    expect(log == Names{L"-A", L"-B", L"+B", L"+A"});
    log.clear();
    services[1].failWait = false;
    services[1].failStop = true;
    expectFailure([&] { interrupted(services, [] {}); }, "stop");
    expect(log == Names{L"-A", L"-B", L"+A"});
    services[1].failStop = false;
    services[1].failRestore = true;
    log.clear();
    expectFailure([&] { interrupted(services, [] {}); }, "restore failed");
    expect(log.back() == L"+A");
    services[1].failRestore = false;
    const Names cycle{L"-A", L"-B", L"-audio", L"+audio", L"+B", L"+A"};
    const std::optional<State> saved = State{{a, L"first"}, a};
    std::optional<State> destination = State{{b, L"second"}};
    auto conflict = [](auto&) { return std::optional(Effects{}.attach()); };
    expectFailure([&] { plan(saved, destination, conflict); }, "unowned");
    auto missing = [](auto&) { return std::optional(Effects{L"", {}, {}, true}); };
    auto create = plan({}, destination, missing);
    expect(create.size() == 1 && create.front().after.has() && !create.front().after.missing &&
           destination->missing);
    auto disabled = [](auto&) { return std::optional(Effects{L"", {}, 1}); };
    expectFailure([&] { plan({}, destination, disabled); }, "enhancements_disabled");
    auto installed = Effects{a}.attach();
    auto sameTarget = saved;
    auto unchanged = plan(saved, sameTarget, [&](auto&) { return std::optional(installed); });
    expect(unchanged.size() == 1 && unchanged[0].before == unchanged[0].after && sameTarget == saved);
    std::optional<State> remove;
    auto detach = plan(saved, remove, [&](auto&) { return std::optional(installed); });
    expect(detach.size() == 1 && detach[0].after.single == a && detach[0].after.chain.empty());
    for (int failure : {0, 1, 2}) {
        log.clear();
        Effects old = Effects{a}.attach(), target{L"", {a, b}};
        auto before = old;
        auto original = target;
        bool files = false, registered = false;
        auto edits = plan(saved, destination,
                          [&](const wstring& id) { return std::optional(id == a ? old : target); });
        expect(edits.size() == 2 && edits[0].id == a && edits[1].id == b && destination->single.empty());
        auto run = [&] {
            transact(
                services,
                [&] {
                    old = edits[0].after;
                    target = edits[1].after;
                    files = registered = true;
                    require(failure != 1, "write failed");
                },
                [&] { require(failure != 2, "verify failed"); },
                [&] {
                    old = edits[0].before;
                    target = edits[1].before;
                    files = registered = false;
                });
        };
        if (!failure) {
            run();
            expect(log == cycle && files && registered && old.single == a &&
                   target.chain == Names{effect, a, b});
        } else {
            expectFailure(run, "failed");
            expect(old == before && target == original && !files && !registered);
            auto expected = cycle;
            if (failure == 2)
                expected.insert(expected.end(), cycle.begin(), cycle.end());
            expect(log == expected);
        }
    }
    puts("Migration, partial stop, reverse restart, rollback before and after verification OK");
}
static void fidelity() {
    for (unsigned rate : {44100u, 48000u, 96000u}) {
        std::vector<float> pcm(rate / 2);
        for (unsigned hz : {1000u, 1500u}) {
            for (size_t i = 0; i < pcm.size(); ++i)
                pcm[i] = qualification::tone(hz, i + 371, rate);
            expect(qualification::analyze(pcm, hz, rate).valid());
            for (auto& x : pcm)
                x *= 0.5f;
            expect(!qualification::analyze(pcm, hz, rate).valid());
        }
    }
    puts("Phase-aligned tone analysis and gain rejection OK");
}
int main() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        policy();
        filesAndWave();
        recovery();
        transactions();
        fidelity();
        winrt::uninit_apartment();
        return 0;
    } catch (...) {
        fprintf(stderr, "%s\n", diagnostic().c_str());
        return 1;
    }
}
