// Small Win32 helpers shared by the remotewm-host Windows backend and program.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "remotewm/host/image.h"

namespace remotewm::host::win {

std::string toUtf8(std::wstring_view w);
std::wstring toWide(std::string_view s);

// %LOCALAPPDATA%\RemoteWM Host (config.json, state\, logs\) and %LOCALAPPDATA%\Programs\RemoteWM Host (remotewm-host.exe).
std::filesystem::path dataDir();
std::filesystem::path installDir();
std::filesystem::path legacyDataDir();     // %LOCALAPPDATA%\RWS Host (before the RemoteWM rename)
std::filesystem::path legacyInstallDir();  // %LOCALAPPDATA%\Programs\RWS Host
std::filesystem::path selfPath();
// ADR 0014, the optional RemoteWM Host Service: %ProgramData%\RemoteWM Host (config.json, state\, logs\; SYSTEM +
// Administrators only) and %ProgramFiles%\RemoteWM Host (the service's copy of remotewm-host.exe).
std::filesystem::path machineDataDir();
std::filesystem::path machineInstallDir();
// JSON-lines log in dir\file, rotated at 5 MiB (metadata only, like every remotewm-host log).
void setupFileLog(const std::filesystem::path& dir, const std::wstring& file, const char* processName);
std::string computerName();

// An HICON as non-premultiplied B,G,R,A pixels (handles alpha, mask-only and monochrome icons).
std::optional<Image> iconToImage(HICON icon);

// 32-bit FNV-1a, never 0 (serials / ids).
std::uint32_t fnv1a(std::string_view data, std::uint32_t seed = 2166136261u);

}  // namespace remotewm::host::win
