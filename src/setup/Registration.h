#pragma once
#include "Files.h"
#include <map>

namespace setup {
inline const wstring comPath = L"SOFTWARE\\Classes\\CLSID\\" + effect;
inline const wstring apoPath = L"SOFTWARE\\Classes\\AudioEngine\\AudioProcessingObjects\\" + effect;
inline const wstring renderPath = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\MMDevices\\Audio\\Render\\";
inline constexpr wchar_t singleName[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},5";
inline constexpr wchar_t chainName[] = L"{d04e05a6-594b-4fb6-a80d-01af5eed7d1d},13";
using Key = std::unique_ptr<std::remove_pointer_t<HKEY>, decltype(&RegCloseKey)>;
inline void reg(LSTATUS rc) {
    if (rc != ERROR_SUCCESS)
        throw HRESULT_FROM_WIN32(rc);
}
inline Key openKey(const wstring& path, REGSAM rights = KEY_QUERY_VALUE, HKEY parent = HKEY_LOCAL_MACHINE) {
    HKEY key{};
    auto rc = RegOpenKeyExW(parent, path.c_str(), 0, rights, &key);
    if (rc != ERROR_FILE_NOT_FOUND && rc != ERROR_PATH_NOT_FOUND)
        reg(rc);
    return Key(key, RegCloseKey);
}
inline Key createKey(const wstring& path, HKEY parent = HKEY_LOCAL_MACHINE) {
    HKEY key{};
    reg(RegCreateKeyExW(parent, path.c_str(), 0, nullptr, 0, KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key,
                        nullptr));
    return Key(key, RegCloseKey);
}
inline void eraseTree(const wstring& path) {
    auto rc = RegDeleteTreeW(HKEY_LOCAL_MACHINE, path.c_str());
    if (rc != ERROR_FILE_NOT_FOUND && rc != ERROR_PATH_NOT_FOUND)
        reg(rc);
}
struct Value {
    DWORD type{};
    std::vector<BYTE> bytes;
    void write(HKEY key, PCWSTR name) const {
        reg(RegSetValueExW(key, name, 0, type, bytes.data(), DWORD(bytes.size())));
    }
};
inline std::optional<Value> readValue(HKEY key, PCWSTR name) {
    Value v;
    DWORD size{};
    auto rc = RegQueryValueExW(key, name, nullptr, &v.type, nullptr, &size);
    if (rc == ERROR_FILE_NOT_FOUND)
        return {};
    reg(rc);
    v.bytes.resize(size);
    reg(RegQueryValueExW(key, name, nullptr, &v.type, v.bytes.data(), &size));
    v.bytes.resize(size);
    return v;
}
inline wstring textValue(const Value& value, DWORD type = REG_SZ) {
    require(value.type == type && value.bytes.size() % sizeof(wchar_t) == 0,
            "Unexpected registry value type");
    wstring text(value.bytes.size() / sizeof(wchar_t), 0);
    if (!text.empty())
        memcpy(text.data(), value.bytes.data(), value.bytes.size());
    while (!text.empty() && !text.back())
        text.pop_back();
    require(type == REG_MULTI_SZ || text.find(L'\0') == wstring::npos, "Invalid registry string");
    return text;
}
inline void setText(HKEY key, PCWSTR name, const wstring& text, DWORD type = REG_SZ) {
    if (text.empty()) {
        auto rc = RegDeleteValueW(key, name);
        if (rc != ERROR_FILE_NOT_FOUND)
            reg(rc);
    } else {
        reg(RegSetValueExW(key, name, 0, type, reinterpret_cast<const BYTE*>(text.c_str()),
                           DWORD((text.size() + 1) * sizeof(wchar_t))));
    }
}
inline std::optional<Effects> readEffects(const wstring& id) {
    auto parent = openKey(renderPath + id);
    if (!parent)
        return {};
    Effects result;
    auto key = openKey(L"FxProperties", KEY_QUERY_VALUE, parent.get());
    if (!key) {
        result.missing = true;
        return result;
    }
    if (auto v = readValue(key.get(), singleName))
        result.single = textValue(*v);
    if (auto v = readValue(key.get(), chainName)) {
        auto text = textValue(*v, REG_MULTI_SZ);
        for (size_t pos = 0; pos < text.size();) {
            auto end = text.find(L'\0', pos);
            if (end != pos)
                result.chain.push_back(text.substr(pos, end - pos));
            if (end == wstring::npos)
                break;
            pos = end + 1;
        }
    }
    if (auto v = readValue(key.get(), L"{1da5d803-d492-4edd-8c23-e0c0ffee7f0e},5")) {
        require(v->type == REG_DWORD && v->bytes.size() == sizeof(DWORD), "Invalid enhancement flag");
        DWORD disabled{};
        memcpy(&disabled, v->bytes.data(), sizeof(disabled));
        result.disabled = disabled;
    }
    return result;
}
inline void writeEffects(const wstring& id, const Effects& fx) {
    const auto path = renderPath + id;
    auto key = openKey(path + L"\\FxProperties", KEY_SET_VALUE | KEY_QUERY_VALUE);
    if (!key) {
        if (fx.missing)
            return;
        auto parent = openKey(path, KEY_CREATE_SUB_KEY);
        require(bool(parent), "Render endpoint disappeared");
        key = createKey(L"FxProperties", parent.get());
    }
    // The disabled flag belongs to Windows. Never write it, including on rollback.
    wstring multi;
    for (auto& item : fx.chain) {
        multi += item;
        multi.push_back(0);
    }
    setText(key.get(), chainName, multi, REG_MULTI_SZ);
    setText(key.get(), singleName, fx.single);
    if (fx.missing) {
        DWORD children{}, values{};
        reg(RegQueryInfoKeyW(key.get(), nullptr, nullptr, nullptr, &children, nullptr, nullptr, &values,
                             nullptr, nullptr, nullptr, nullptr));
        if (!children && !values) {
            key.reset();
            reg(RegDeleteKeyW(HKEY_LOCAL_MACHINE, (path + L"\\FxProperties").c_str()));
        }
    }
}

// Snapshot only our two private registration trees, retaining exact value types.
struct RegistryImage {
    wstring root;
    std::map<wstring, std::map<wstring, Value>> contents;
    explicit RegistryImage(wstring path) : root(std::move(path)) { capture(root); }
    void capture(const wstring& path) {
        auto key = openKey(path, KEY_READ);
        if (!key)
            return;
        auto& values = contents[path];
        std::vector<wchar_t> name(16384);
        for (DWORD i = 0;; ++i) {
            DWORD len = DWORD(name.size());
            auto rc = RegEnumValueW(key.get(), i, name.data(), &len, nullptr, nullptr, nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS)
                break;
            reg(rc);
            values.emplace(wstring(name.data(), len), readValue(key.get(), name.data()).value());
        }
        for (DWORD i = 0;; ++i) {
            DWORD len = DWORD(name.size());
            auto rc = RegEnumKeyExW(key.get(), i, name.data(), &len, nullptr, nullptr, nullptr, nullptr);
            if (rc == ERROR_NO_MORE_ITEMS)
                break;
            reg(rc);
            capture(path + L"\\" + wstring(name.data(), len));
        }
    }
    void restore() const {
        eraseTree(root);
        for (auto& [path, values] : contents) {
            auto key = createKey(path);
            for (auto& [name, value] : values)
                value.write(key.get(), name.c_str());
        }
    }
};
inline std::optional<wstring> owner() {
    auto server = openKey(comPath + L"\\InprocServer32");
    if (!server)
        return {};
    auto v = readValue(server.get(), L"");
    return v ? textValue(*v) : wstring{};
}
inline bool registered(const Path& dll) {
    auto server = openKey(comPath + L"\\InprocServer32");
    if (!server || !openKey(apoPath))
        return false;
    auto file = readValue(server.get(), L""), model = readValue(server.get(), L"ThreadingModel");
    return file && model && same(textValue(*file), dll.native()) && same(textValue(*model), L"Both");
}
inline void registerEffect(const Path& dll) {
    auto server = createKey(comPath + L"\\InprocServer32");
    setText(server.get(), L"", dll.native());
    setText(server.get(), L"ThreadingModel", L"Both");
    // Load only the installed DLL, and unload it before rollback can replace it.
    auto module =
        LoadLibraryExW(dll.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
    if (!module)
        throw HRESULT_FROM_WIN32(GetLastError());
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> library(module, FreeLibrary);
    auto proc = GetProcAddress(module, "DllGetClassObject");
    require(proc != nullptr, "Missing APO class factory");
    decltype(&DllGetClassObject) get{};
    memcpy(&get, &proc, sizeof(get));
    wpf::ComPtr<IClassFactory> factory;
    wpf::ComPtr<IAudioProcessingObject> apo;
    wpf::check(get(wpf::effectClass, IID_PPV_ARGS(&factory)));
    wpf::check(factory->CreateInstance(nullptr, IID_PPV_ARGS(&apo)));
    APO_REG_PROPERTIES* raw{};
    wpf::check(apo->GetRegistrationProperties(&raw));
    std::unique_ptr<APO_REG_PROPERTIES, decltype(&CoTaskMemFree)> properties(raw, CoTaskMemFree);
    require(raw && raw->clsid == wpf::effectClass, "APO class mismatch");
    wpf::check(RegisterAPO(raw));
}
} // namespace setup
