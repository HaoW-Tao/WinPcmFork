#include <windows.h>
#include <shlobj.h>
#include <initguid.h>
#include <mmdeviceapi.h>
#include "Installer.h"
#include <cstdio>
using namespace setup;

static int run(int argc, wchar_t** argv, bool& json, JsonObject& result) {
    require(
        argc >= 2,
        "Expected endpoint, device, endpoint-json, status, install, migrate, uninstall, probe or recover");
    wstring command = argv[1], selected;
    const bool attach = command == L"install" || command == L"migrate";
    const bool query = command == L"endpoint" || command == L"device" || command == L"endpoint-json";
    Path source = executable().parent_path();
    Names allowed;
    json = json || command == L"endpoint-json";
    for (int i = 2; i < argc; ++i) {
        wstring arg = argv[i];
        if (arg == L"--json")
            continue;
        require(++i < argc && argv[i][0] && !wstring(argv[i]).starts_with(L"--"), "Missing option value");
        if (arg == L"--endpoint" && (attach || query || command == L"status"))
            selected = argv[i];
        else if (arg == L"--source" && attach)
            source = std::filesystem::absolute(argv[i]);
        else if (arg == L"--allow-dependent" && command == L"recover")
            allowed.emplace_back(argv[i]);
        else
            throw std::runtime_error("Unknown or incompatible option");
    }
    if (query) {
        auto target = resolve(selected);
        result = target.json();
        if (!json)
            put(result, L"status", command == L"device" ? target.device : target.id);
    } else if (command == L"status")
        status(resolve(selected), result);
    else if (attach || command == L"uninstall")
        install(!attach, selected, source, result);
    else if (command == L"probe" || command == L"recover")
        return probe(command == L"recover", allowed, result);
    else
        throw std::runtime_error("Unknown setup command");
    return 0;
}
int wmain(int argc, wchar_t** argv) {
    bool json = false;
    for (int i = 1; i < argc; ++i)
        json |= !wcscmp(argv[i], L"--json");
    int code = 5;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        JsonObject result;
        try {
            code = run(argc, argv, json, result);
        } catch (...) {
            put(result, L"status", L"error");
            put(result, L"error", winrt::to_hstring(diagnostic()).c_str());
        }
        if (json)
            puts(winrt::to_string(result.Stringify()).c_str());
        else if (result.HasKey(L"error"))
            fprintf(stderr, "%s\n", winrt::to_string(result.GetNamedString(L"error")).c_str());
        else {
            puts(winrt::to_string(result.GetNamedString(L"status")).c_str());
            if (result.HasKey(L"device") && argc > 1 && !wcscmp(argv[1], L"status"))
                puts(winrt::to_string(result.GetNamedString(L"device")).c_str());
            if (result.HasKey(L"dependents"))
                printf("Dependents: %s\n",
                       winrt::to_string(result.GetNamedArray(L"dependents").Stringify()).c_str());
            if (result.HasKey(L"cleanupPending"))
                fprintf(stderr, "Pending file cleanup: %s\n",
                        winrt::to_string(result.GetNamedArray(L"cleanupPending").Stringify()).c_str());
        }
    } catch (...) {
        puts("{\"status\":\"error\",\"error\":\"setup initialization failed\"}");
        return 5;
    }
    winrt::uninit_apartment();
    return code;
}
