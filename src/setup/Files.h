#pragma once
#include "EffectsPolicy.h"
#include <shlobj.h>
#include <bcrypt.h>
#include <filesystem>

namespace setup {
using Path = std::filesystem::path;
inline constexpr wchar_t dllName[] = L"WinPcmForkEffect.dll", exeName[] = L"WinPcmForkSetup.exe";
inline Path installRoot() {
    PWSTR value{};
    wpf::check(SHGetKnownFolderPath(FOLDERID_ProgramFiles, KF_FLAG_DONT_VERIFY, nullptr, &value));
    std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> dir(value, CoTaskMemFree);
    return Path(value) / L"WinPcmFork";
}
inline Path executable() {
    wchar_t name[32768]{};
    auto n = GetModuleFileNameW(nullptr, name, DWORD(std::size(name)));
    require(n && n < std::size(name), "Cannot locate setup executable");
    return name;
}
inline bool present(const Path& path, bool directory = false) {
    auto attr = GetFileAttributesW(path.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES) {
        auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND)
            return false;
        throw HRESULT_FROM_WIN32(code);
    }
    require(!(attr & FILE_ATTRIBUTE_REPARSE_POINT), "conflict: reparse point in installation or source");
    require(bool(attr & FILE_ATTRIBUTE_DIRECTORY) == directory, "conflict: unexpected file type");
    return true;
}
inline std::string readFile(const Path& path) {
    require(present(path), "Missing required file");
    auto raw = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE)
        throw HRESULT_FROM_WIN32(GetLastError());
    wpf::Handle file(raw);
    BY_HANDLE_FILE_INFORMATION info{};
    ok(GetFileInformationByHandle(file, &info));
    require(!(info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && !info.nFileSizeHigh,
            "Invalid installation file");
    std::string data(info.nFileSizeLow, '\0');
    DWORD bytes{};
    ok(ReadFile(file, data.data(), DWORD(data.size()), &bytes, nullptr));
    require(bytes == data.size(), "Incomplete file read");
    return data;
}
inline wstring sha256(const std::string& data) {
    BYTE digest[32]{};
    const auto status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                                   reinterpret_cast<PUCHAR>(const_cast<char*>(data.data())),
                                   ULONG(data.size()), digest, sizeof(digest));
    require(status >= 0, "SHA-256 failed");
    constexpr wchar_t digits[] = L"0123456789ABCDEF";
    wstring hash;
    for (auto byte : digest) {
        hash += digits[byte >> 4];
        hash += digits[byte & 15];
    }
    return hash;
}
inline Path temporary(const Path& path) {
    GUID id{};
    wpf::check(CoCreateGuid(&id));
    return path.parent_path() / (L".wpf-" + guid(id) + L".tmp");
}
inline void publishFile(const Path& path, const std::string& data) {
    present(path.parent_path(), true);
    present(path);
    auto tmp = temporary(path);
    auto raw =
        CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (raw == INVALID_HANDLE_VALUE)
        throw HRESULT_FROM_WIN32(GetLastError());
    try {
        {
            wpf::Handle file(raw);
            DWORD bytes{};
            ok(WriteFile(file, data.data(), DWORD(data.size()), &bytes, nullptr));
            require(bytes == data.size(), "Incomplete file write");
            ok(FlushFileBuffers(file));
        }
        ok(MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH));
    } catch (...) {
        DeleteFileW(tmp.c_str());
        throw;
    }
}
struct OwnedFile {
    Path path;
    std::optional<std::string> before;
    bool changed{};
    Path moved;
    explicit OwnedFile(Path name) : path(std::move(name)) {
        if (present(path))
            before = readFile(path);
    }
    bool matches(const wstring& hash) const { return before && same(sha256(*before), hash); }
    void replace(const std::string& bytes) {
        if (before && *before == bytes)
            return;
        // Windows can rename a running image but cannot replace it in place.
        // Keep the old name available for rollback until verification succeeds.
        if (before && same(path.native(), executable().native()))
            remove();
        publishFile(path, bytes);
        changed = true;
    }
    void remove() {
        if (!before)
            return;
        present(path);
        auto tmp = temporary(path);
        ok(MoveFileExW(path.c_str(), tmp.c_str(), MOVEFILE_WRITE_THROUGH));
        moved = std::move(tmp);
        changed = true;
    }
    void undo() {
        if (!changed)
            return;
        if (!moved.empty()) {
            ok(MoveFileExW(moved.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
            moved.clear();
        } else if (before)
            publishFile(path, *before);
        else if (present(path))
            ok(DeleteFileW(path.c_str()));
        changed = false;
    }
    bool discard() const {
        if (moved.empty() || DeleteFileW(moved.c_str()))
            return true;
        // The installed EXE can be uninstalling itself. Unlink the renamed
        // image on Windows 10+ even while this process retains its image section.
        auto raw = CreateFileW(moved.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (raw == INVALID_HANDLE_VALUE)
            return false;
        wpf::Handle file(raw);
        FILE_DISPOSITION_INFO_EX disposition{FILE_DISPOSITION_FLAG_DELETE |
                                             FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
        return !!SetFileInformationByHandle(file, FileDispositionInfoEx, &disposition, sizeof(disposition));
    }
};
} // namespace setup
