#pragma once
#include "ConsoleRecovery.h"
#include <winsvc.h>

namespace setup {
inline constexpr wchar_t routerMutex[] = L"Global\\WinPcmFork.Router";
inline bool routerBusy() {
    wpf::Handle handle(OpenMutexW(SYNCHRONIZE, FALSE, routerMutex));
    return handle || GetLastError() != ERROR_FILE_NOT_FOUND;
}
struct Reservation {
    wpf::Handle installer, router;
    Reservation() {
        auto reserve = [](wpf::Handle& lock, PCWSTR name, const char* reason) {
            lock.h = CreateMutexW(nullptr, FALSE, name);
            const auto code = GetLastError();
            require(code != ERROR_ALREADY_EXISTS && (lock || code != ERROR_ACCESS_DENIED), reason);
            if (!lock)
                throw HRESULT_FROM_WIN32(code);
        };
        reserve(installer, L"Global\\WinPcmFork.Installer", "busy: another installer is running");
        // Reserve the router name too, closing the race with WPF_StartRouter.
        reserve(router, routerMutex, "busy: close the running WinPcmFork router");
    }
};
// A console interrupt between stop and restore would leave services down.
// Keep Ctrl+C and Ctrl+Break from terminating just this critical section.
struct StopGuard {
    static BOOL WINAPI handle(DWORD kind) { return kind == CTRL_C_EVENT || kind == CTRL_BREAK_EVENT; }
    BOOL active = SetConsoleCtrlHandler(handle, TRUE);
    ~StopGuard() {
        if (active)
            SetConsoleCtrlHandler(handle, FALSE);
    }
};
using ScHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, decltype(&CloseServiceHandle)>;
inline ScHandle sc(SC_HANDLE h) {
    if (!h)
        throw HRESULT_FROM_WIN32(GetLastError());
    return ScHandle(h, CloseServiceHandle);
}
struct Service {
    wstring name;
    ScHandle handle;
    SERVICE_STATUS status() const {
        SERVICE_STATUS s{};
        ok(QueryServiceStatus(handle.get(), &s));
        return s;
    }
    Service(SC_HANDLE manager, const wstring& id)
        : name(id),
          handle(
              sc(OpenServiceW(manager, id.c_str(),
                              SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS | SERVICE_STOP | SERVICE_START))) {
        DWORD size{};
        QueryServiceConfigW(handle.get(), nullptr, 0, &size);
        if (!size)
            throw HRESULT_FROM_WIN32(GetLastError());
        std::vector<BYTE> buffer(size);
        auto config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
        ok(QueryServiceConfigW(handle.get(), config, size, &size));
        auto s = status();
        if (config->dwStartType == SERVICE_DISABLED || s.dwCurrentState != SERVICE_RUNNING ||
            !(s.dwControlsAccepted & SERVICE_ACCEPT_STOP))
            throw std::runtime_error("Service cannot be cycled: " + winrt::to_string(id));
    }
    void wait(DWORD target, DWORD pending) {
        const auto deadline = GetTickCount64() + 30000;
        for (;;) {
            auto state = status().dwCurrentState;
            if (state == target)
                return;
            require(state == pending && GetTickCount64() < deadline,
                    "Service transition failed or timed out");
            Sleep(100);
        }
    }
    void stop() {
        // A failed first restore may have left this member stopped.
        if (status().dwCurrentState == SERVICE_STOPPED)
            return;
        SERVICE_STATUS s{};
        ok(ControlService(handle.get(), SERVICE_CONTROL_STOP, &s));
    }
    void awaitStop() { wait(SERVICE_STOPPED, SERVICE_STOP_PENDING); }
    void restore() {
        if (status().dwCurrentState == SERVICE_STOP_PENDING)
            awaitStop();
        if (status().dwCurrentState == SERVICE_STOPPED && !StartServiceW(handle.get(), 0, nullptr)) {
            auto error = GetLastError();
            if (error != ERROR_SERVICE_ALREADY_RUNNING)
                throw HRESULT_FROM_WIN32(error);
        }
        wait(SERVICE_RUNNING, SERVICE_START_PENDING);
    }
};
struct ServiceManager {
    ScHandle manager = sc(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    Names dependents() const {
        auto audio = sc(OpenServiceW(manager.get(), L"Audiosrv", SERVICE_ENUMERATE_DEPENDENTS));
        std::vector<BYTE> buffer;
        DWORD needed{}, count{};
        for (;;) {
            auto list = reinterpret_cast<ENUM_SERVICE_STATUSW*>(buffer.data());
            if (EnumDependentServicesW(audio.get(), SERVICE_ACTIVE, list, DWORD(buffer.size()), &needed,
                                       &count)) {
                Names names;
                for (DWORD i = 0; i < count; ++i)
                    names.emplace_back(list[i].lpServiceName);
                return names;
            }
            auto code = GetLastError();
            if (code != ERROR_MORE_DATA)
                throw HRESULT_FROM_WIN32(code);
            buffer.resize(needed);
        }
    }
    std::vector<Service> prepare(const Names& names) const {
        std::vector<Service> services;
        for (auto& name : names)
            services.emplace_back(manager.get(), name);
        services.emplace_back(manager.get(), L"Audiosrv");
        require(dependents() == names, "Active dependents changed, retry");
        return services;
    }
};
} // namespace setup
