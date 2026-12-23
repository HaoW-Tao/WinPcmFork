#pragma once
#include "Device.h"
#include "Effect.h"
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <optional>
#include <stdexcept>

namespace setup {
using namespace winrt::Windows::Data::Json;
using std::wstring;
using Names = std::vector<wstring>;
inline void require(bool ok, const char* reason) {
    if (!ok)
        throw std::runtime_error(reason);
}
inline void ok(BOOL result) {
    if (!result)
        throw HRESULT_FROM_WIN32(GetLastError());
}
inline std::string diagnostic() {
    try {
        throw;
    } catch (HRESULT hr) {
        char code[24]{};
        sprintf_s(code, "HRESULT 0x%08lX", DWORD(hr));
        return code;
    } catch (const winrt::hresult_error& e) {
        return winrt::to_string(e.message());
    } catch (const std::exception& e) {
        return e.what();
    } catch (...) {
        return "unexpected failure";
    }
}
inline bool same(const wstring& a, const wstring& b) {
    return !_wcsicmp(a.c_str(), b.c_str());
}
inline wstring guid(REFGUID id) {
    wchar_t buf[40]{};
    require(StringFromGUID2(id, buf, 40) != 0, "invalid GUID");
    return buf;
}
inline std::optional<wstring> parseGuid(wstring text) {
    if (text.size() == 36)
        text = L"{" + text + L"}";
    GUID value{};
    if (text.size() != 38 || text.front() != L'{' || text.back() != L'}' ||
        FAILED(IIDFromString(text.c_str(), &value)) || value == GUID_NULL)
        return {};
    return guid(value);
}
inline const wstring effect = guid(wpf::effectClass);

struct Effects {
    wstring single;
    Names chain;
    std::optional<DWORD> disabled;
    bool missing{};
    bool operator==(const Effects&) const = default;
    bool has() const {
        return same(single, effect) ||
               std::any_of(chain.begin(), chain.end(), [](auto& s) { return same(s, effect); });
    }
    Effects detach(const wstring& original) const {
        if (!has())
            return *this;
        auto result = *this;
        if (same(result.single, effect))
            result.single.clear();
        std::erase_if(result.chain, [](auto& s) { return same(s, effect); });
        if (result.single.empty() && !original.empty() && result.chain.size() == 1 &&
            same(result.chain.front(), original)) {
            result.single = original;
            result.chain.clear();
        }
        return result;
    }
    Effects attach() const {
        require(disabled != 1ul, "enhancements_disabled");
        auto result = detach({});
        if (!result.single.empty() && std::none_of(result.chain.begin(), result.chain.end(),
                                                   [&](auto& s) { return same(s, result.single); }))
            result.chain.push_back(result.single);
        result.single.clear();
        result.chain.insert(result.chain.begin(), effect);
        result.missing = false;
        return result;
    }
};

inline void put(JsonObject const& obj, PCWSTR key, const wstring& value) {
    obj.SetNamedValue(key, JsonValue::CreateStringValue(value));
}
inline void flag(JsonObject const& obj, PCWSTR key, bool value) {
    obj.SetNamedValue(key, JsonValue::CreateBooleanValue(value));
}
inline void number(JsonObject const& obj, PCWSTR key, double value) {
    obj.SetNamedValue(key, JsonValue::CreateNumberValue(value));
}
inline void strings(JsonObject const& obj, PCWSTR key, const Names& names) {
    JsonArray items;
    for (auto& name : names)
        items.Append(JsonValue::CreateStringValue(name));
    obj.SetNamedValue(key, items);
}
struct Endpoint {
    wstring id, device;
    bool operator==(const Endpoint&) const = default;
    JsonObject json() const {
        JsonObject obj;
        put(obj, L"id", id);
        put(obj, L"device", device);
        return obj;
    }
};
struct State {
    Endpoint endpoint;
    wstring single, effectHash, setupHash;
    bool missing{};
    bool operator==(const State&) const = default;
    std::string serialize() const {
        auto obj = endpoint.json();
        number(obj, L"version", 1);
        put(obj, L"single", single);
        put(obj, L"effectHash", effectHash);
        put(obj, L"setupHash", setupHash);
        flag(obj, L"missingFx", missing);
        return winrt::to_string(obj.Stringify());
    }
    static State parse(const std::string& text) {
        auto obj = JsonObject::Parse(winrt::to_hstring(text));
        auto read = [&](PCWSTR name) {
            auto v = obj.GetNamedString(name);
            require(v.size() == wcslen(v.c_str()), "invalid state string");
            return wstring(v.c_str());
        };
        auto id = parseGuid(read(L"id"));
        require(id && obj.GetNamedNumber(L"version") == 1, "invalid state.json");
        State result{{*id, read(L"device")},
                     read(L"single"),
                     read(L"effectHash"),
                     read(L"setupHash"),
                     obj.GetNamedBoolean(L"missingFx")};
        for (auto hash : {&result.effectHash, &result.setupHash})
            require(hash->size() == 64 && hash->find_first_not_of(L"0123456789abcdefABCDEF") == wstring::npos,
                    "invalid state hash");
        require(!result.endpoint.device.empty() && !same(result.single, effect),
                "invalid installation record");
        return result;
    }
};
struct Edit {
    wstring id;
    Effects before, after;
    bool changed{};
};
// Compute both sides before reserving service handles. Only the recorded
// endpoint can own an existing WinPcmFork entry. Disconnected endpoints
// removed by Windows are never recreated.
template <class Read>
std::vector<Edit> plan(const std::optional<State>& previous, std::optional<State>& next, Read read) {
    std::vector<Edit> edits;
    const bool sameId = previous && next && previous->endpoint.id == next->endpoint.id;
    if (previous && !sameId) {
        const auto& id = previous->endpoint.id;
        if (auto fx = read(id); fx && fx->has()) {
            auto after = fx->detach(previous->single);
            after.missing = previous->missing && after.chain.empty() && after.single.empty();
            edits.push_back({id, *fx, after});
        }
    }
    if (next) {
        const auto& id = next->endpoint.id;
        const auto current = read(id);
        require(bool(current), "Render endpoint not found");
        require(sameId || !current->has(), "conflict: unowned endpoint effect");
        const auto base = sameId ? current->detach(previous->single) : *current;
        next->single = sameId && current->has() ? previous->single : base.single;
        next->missing = sameId ? previous->missing : base.missing;
        edits.push_back({id, *current, base.attach()});
    }
    return edits;
}
} // namespace setup
