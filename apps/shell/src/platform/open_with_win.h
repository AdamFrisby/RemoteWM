#pragma once

// Shared with the standalone uninstaller. Never write UserChoice or an extension's default.
#include <windows.h>
// Keep the Windows base declarations before the shell interfaces.
#include <shlobj.h>

#include <string>

namespace remotewm::associations {
inline constexpr wchar_t capabilities[] = L"Software\\RemoteWM\\Capabilities";
inline constexpr wchar_t registered[] = L"Software\\RegisteredApplications";
inline constexpr wchar_t document[] = L"Software\\Classes\\RemoteWM.Document";
inline constexpr wchar_t web[] = L"Software\\Classes\\RemoteWM.WebLink";
inline constexpr const wchar_t* extensions[] = {L".txt", L".md",   L".csv",  L".pdf",  L".png",
                                                L".jpg", L".jpeg", L".docx", L".xlsx", L".pptx"};

inline std::wstring read(const std::wstring& path, const wchar_t* key) {
    wchar_t value[4096]{};
    DWORD size = sizeof(value);
    if (::RegGetValueW(HKEY_CURRENT_USER, path.c_str(), key, RRF_RT_REG_SZ, nullptr, value, &size) != ERROR_SUCCESS)
        return {};
    return value;
}

inline bool write(const std::wstring& path, const wchar_t* key, const std::wstring& value) {
    return ::RegSetKeyValueW(HKEY_CURRENT_USER, path.c_str(), key, REG_SZ, value.c_str(),
                             static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

inline bool enabled(const std::wstring& exe) {
    return read(capabilities, L"Owner") == exe && read(registered, L"RemoteWM") == capabilities;
}

inline bool remove(const std::wstring& exe) {
    if (read(capabilities, L"Owner") != exe)
        return false;
    if (read(registered, L"RemoteWM") == capabilities)
        ::RegDeleteKeyValueW(HKEY_CURRENT_USER, registered, L"RemoteWM");
    for (const auto* ext : extensions) {
        const auto path = std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids";
        ::RegDeleteKeyValueW(HKEY_CURRENT_USER, path.c_str(), L"RemoteWM.Document");
    }
    for (const auto* path : {document, web})
        if (read(path, L"Owner") == exe)
            ::RegDeleteTreeW(HKEY_CURRENT_USER, path);
    const bool removed = ::RegDeleteTreeW(HKEY_CURRENT_USER, capabilities) == ERROR_SUCCESS;
    ::SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return removed;
}

inline bool install(const std::wstring& exe) {
    if (exe.empty() || exe.find(L'"') != exe.npos)
        return false;
    for (const auto* path : {document, web, capabilities}) {
        HKEY existing = nullptr;
        const auto status = ::RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, KEY_QUERY_VALUE, &existing);
        if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND)
            continue;
        if (status != ERROR_SUCCESS)
            return false;
        ::RegCloseKey(existing);
        if (read(path, L"Owner") != exe)
            return false;
    }
    const auto app = read(registered, L"RemoteWM");
    if (!app.empty() && app != capabilities)
        return false;
    if (!write(capabilities, L"Owner", exe))
        return false;
    const std::wstring cmd = L"\"" + exe + L"\" --open \"%1\"";
    const auto populate = [&] {
        for (const auto* path : {document, web}) {
            if (!write(path, L"Owner", exe) || !write(path, nullptr, L"RemoteWM") ||
                !write(std::wstring(path) + L"\\shell\\open\\command", nullptr, cmd))
                return false;
        }
        if (!write(web, L"URL Protocol", L"") || !write(capabilities, L"ApplicationName", L"RemoteWM") ||
            !write(capabilities, L"ApplicationDescription", L"Choose a connected RemoteWM Host"))
            return false;
        for (const auto* ext : extensions) {
            const auto path = std::wstring(L"Software\\Classes\\") + ext + L"\\OpenWithProgids";
            if (!write(path, L"RemoteWM.Document", L"") ||
                !write(std::wstring(capabilities) + L"\\FileAssociations", ext, L"RemoteWM.Document"))
                return false;
        }
        for (const auto* scheme : {L"http", L"https"})
            if (!write(std::wstring(capabilities) + L"\\URLAssociations", scheme, L"RemoteWM.WebLink"))
                return false;
        return write(registered, L"RemoteWM", capabilities);
    };
    if (!populate()) {
        remove(exe);
        return false;
    }
    ::SHChangeNotify(SHCNE_ASSOCCHANGED, SHCNF_IDLIST, nullptr, nullptr);
    return true;
}
}  // namespace remotewm::associations
