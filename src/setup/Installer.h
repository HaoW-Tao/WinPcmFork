#pragma once
#include "Endpoint.h"
#include "Registration.h"

namespace setup {
struct Installation {
    Path root = installRoot();
    bool exists = present(root, true);
    OwnedFile dll{root / dllName}, exe{root / exeName}, record{root / L"state.json"};
    std::optional<State> state;
    Installation() {
        if (record.before)
            state = State::parse(*record.before);
    }
    bool hashesMatch() const {
        return state && dll.matches(state->effectHash) && exe.matches(state->setupHash);
    }
    void checkOwner() const {
        auto current = owner();
        require(!current || same(*current, dll.path.native()), "conflict: another path owns InprocServer32");
        require(state || (!openKey(comPath) && !openKey(apoPath) && !dll.before && !exe.before),
                "conflict: unowned WinPcmFork components without state.json");
    }
};
inline void status(const Endpoint& target, JsonObject& result) {
    result = target.json();
    put(result, L"endpoint", target.id);
    flag(result, L"busy", routerBusy());
    Installation files;
    auto fx = readEffects(target.id);
    auto current = owner();
    const bool conflict =
        (current && !same(*current, files.dll.path.native())) ||
        (!files.state && (openKey(comPath) || openKey(apoPath) || files.dll.before || files.exe.before)) ||
        (fx && fx->has() && (!files.state || files.state->endpoint.id != target.id));
    const bool attached = fx && fx->has();
    const bool enabled = fx && fx->disabled != 1ul;
    const bool match = files.state && files.state->endpoint == target;
    const bool hashes = files.hashesMatch(), registration = registered(files.dll.path);
    const bool ready = enabled && attached && match && hashes && registration;
    flag(result, L"installed", files.state.has_value());
    flag(result, L"ready", ready);
    flag(result, L"sameEndpoint", match);
    flag(result, L"enhancementsEnabled", enabled);
    flag(result, L"attached", attached);
    flag(result, L"registered", registration);
    flag(result, L"hashesMatch", hashes);
    if (files.state)
        put(result, L"installedEndpoint", files.state->endpoint.id);
    put(result, L"status",
        conflict      ? L"conflict"
        : ready       ? L"ready"
        : files.state ? L"installed"
                      : L"notInstalled");
}
inline void install(bool uninstall, const wstring& selected, const Path& source, JsonObject& result) {
    Reservation gate;
    Installation files;
    files.checkOwner();
    auto& previous = files.state;
    if (uninstall && !previous) {
        put(result, L"status", L"notInstalled");
        return;
    }
    std::optional<State> next;
    if (!uninstall) {
        next = State{resolve(selected)};
        result = next->endpoint.json();
    }
    auto edits = plan(previous, next, readEffects);
    const bool migrate = previous && next && previous->endpoint.id != next->endpoint.id;
    std::string dll, exe;
    if (next) {
        require(present(source, true), "Source directory not found");
        dll = readFile(source / dllName);
        exe = readFile(source / exeName);
        require(!dll.empty() && !exe.empty(), "Empty setup binary");
        next->effectHash = sha256(dll);
        next->setupHash = sha256(exe);
        if (previous == next && edits.back().before == edits.back().after && registered(files.dll.path) &&
            files.hashesMatch()) {
            put(result, L"status", L"unchanged");
            return;
        }
    }
    RegistryImage com(comPath), apo(apoPath);
    ServiceManager manager;
    auto deps = manager.dependents();
    strings(result, L"dependents", deps);
    auto services = manager.prepare(deps);
    bool created = false, registrationChanged = false;
    auto apply = [&] {
        files.checkOwner();
        require(files.exists == present(files.root, true), "Installation directory changed");
        for (auto& edit : edits)
            require(readEffects(edit.id) == edit.before, "Endpoint changed during setup");
        if (!files.exists) {
            ok(CreateDirectoryW(files.root.c_str(), nullptr));
            created = true;
        }
        registrationChanged = true;
        if (!apo.contents.empty())
            check(UnregisterAPO(wpf::effectClass));
        if (uninstall) {
            eraseTree(comPath);
            files.dll.remove();
            files.exe.remove();
        } else {
            files.dll.replace(dll);
            files.exe.replace(exe);
            registerEffect(files.dll.path);
        }
        for (auto& edit : edits) {
            if (edit.before == edit.after)
                continue;
            edit.changed = true;
            writeEffects(edit.id, edit.after);
        }
    };
    auto verify = [&] {
        if (next) {
            // Allow the endpoint to return after Audiosrv has reported RUNNING.
            bool available = false;
            for (unsigned i = 0; i < 12 && !available; ++i) {
                Sleep(i == 0 ? 1000 : 250);
                try {
                    available = resolve(next->endpoint.device) == next->endpoint;
                } catch (HRESULT) {
                }
            }
            require(available, "Endpoint did not return after restart");
            require(registered(files.dll.path) && sha256(readFile(files.dll.path)) == next->effectHash &&
                        sha256(readFile(files.exe.path)) == next->setupHash,
                    "Registration or hash verification failed");
        } else {
            require(!openKey(comPath) && !openKey(apoPath) && !present(files.dll.path) &&
                        !present(files.exe.path),
                    "Uninstall verification failed");
        }
        for (auto& edit : edits) {
            auto actual = readEffects(edit.id);
            require(actual && actual->single == edit.after.single && actual->chain == edit.after.chain,
                    "Endpoint effect verification failed");
            if (next && next->endpoint.id == edit.id)
                require(actual->disabled != 1ul && actual->has(), "enhancements_disabled");
        }
        if (next) {
            files.record.replace(next->serialize());
            require(State::parse(readFile(files.record.path)) == *next, "State verification failed");
        } else
            files.record.remove();
    };
    auto rollback = [&] {
        std::string errors;
        auto attempt = [&](auto action) {
            try {
                action();
            } catch (...) {
                errors += diagnostic() + " ";
            }
        };
        attempt([&] { files.record.undo(); });
        for (auto it = edits.rbegin(); it != edits.rend(); ++it)
            if (it->changed)
                attempt([&] { writeEffects(it->id, it->before); });
        if (registrationChanged) {
            attempt([&] {
                if (openKey(apoPath))
                    check(UnregisterAPO(wpf::effectClass));
            });
            attempt([&] { files.exe.undo(); });
            attempt([&] { files.dll.undo(); });
            attempt([&] { com.restore(); });
            attempt([&] { apo.restore(); });
        }
        if (created)
            attempt([&] { ok(RemoveDirectoryW(files.root.c_str())); });
        if (!errors.empty())
            throw std::runtime_error(errors);
    };
    {
        StopGuard guard;
        transact(services, apply, verify, rollback);
        Names leftover;
        for (auto file : {&files.dll, &files.exe, &files.record})
            if (!file->discard())
                leftover.push_back(file->moved.native());
        if (!leftover.empty())
            strings(result, L"cleanupPending", leftover);
        else if (uninstall)
            RemoveDirectoryW(files.root.c_str()); // Never recurse into unrelated files.
    }
    put(result, L"status", uninstall ? L"uninstalled" : migrate ? L"migrated" : L"installed");
}
} // namespace setup
