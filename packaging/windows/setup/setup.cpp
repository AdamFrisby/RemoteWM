// remotewm-setup.exe: per-user installer / uninstaller of the Windows controller (ADR 0016 decision 5).
//
//   remotewm-setup.exe [--quiet] [--no-start]   install into %LOCALAPPDATA%\Programs\RemoteWM (no administrator rights)
//   remotewm-setup.exe --uninstall [--purge] [--quiet]
//
// The installer is this small program with the controller's deploy tree appended as a plain zip archive and a 16-byte
// footer ("RWMSETUP" + little-endian u64 offset of the archive), written by `scripts/winsdk.sh installer`. Installing:
// stop RemoteWM programs running from the install folder, unpack into <folder>.new (CRC-checked, paths confined),
// swap it in, copy this program (without the archive) as the uninstaller, register the Apps entry
// (HKCU\...\Uninstall\RemoteWM), the per-user autostart of remotewm-core (HKCU\...\Run) and a Start-menu shortcut, then
// start core and the shell. Uninstalling removes all of that; user data (%LOCALAPPDATA%\RemoteWM: database, vault,
// settings) is kept unless --purge.
#include <windows.h>
// after windows.h
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <tlhelp32.h>
#include <zlib.h>

#include "../../../apps/shell/src/platform/open_with_win.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kProduct[] = L"RemoteWM";
constexpr wchar_t kVersion[] = L"" REMOTEWM_SETUP_VERSION;
constexpr wchar_t kRunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunValue[] = L"RemoteWM Core";
constexpr wchar_t kUninstallKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\RemoteWM";
constexpr char kFooterMagic[8] = {'R', 'W', 'M', 'S', 'E', 'T', 'U', 'P'};

bool g_quiet = false;
std::wstring g_log;

void note(const std::wstring& line) {
    g_log += line + L"\r\n";
}
int finish(int code, const std::wstring& message) {
    note(message);
    if (!g_quiet)
        ::MessageBoxW(nullptr, g_log.c_str(), L"RemoteWM Setup", code == 0 ? MB_ICONINFORMATION : MB_ICONERROR);
    return code;
}

fs::path knownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)))
        out = p;
    ::CoTaskMemFree(p);
    return out;
}
fs::path installDir() {
    return knownFolder(FOLDERID_UserProgramFiles) / kProduct;  // %LOCALAPPDATA%\Programs\RemoteWM
}
fs::path dataDir() {
    return knownFolder(FOLDERID_LocalAppData) / kProduct;
}
fs::path shortcutPath() {
    return knownFolder(FOLDERID_Programs) / L"RemoteWM.lnk";
}
fs::path selfPath() {
    std::wstring buf(32768, L'\0');
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

bool regSetString(HKEY key, const wchar_t* name, const std::wstring& value) {
    return ::RegSetValueExW(key, name, 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                            static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}
bool regSetDword(HKEY key, const wchar_t* name, DWORD value) {
    return ::RegSetValueExW(key, name, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&value), sizeof value) ==
           ERROR_SUCCESS;
}

// Terminates RemoteWM programs whose image lives in `dir` (core, shell, workers, CLI).
void stopPrograms(const fs::path& dir) {
    HANDLE snap = ::CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE)
        return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    const std::wstring prefix = (dir.lexically_normal().wstring() + L"\\");
    for (BOOL ok = ::Process32FirstW(snap, &pe); ok; ok = ::Process32NextW(snap, &pe)) {
        if (_wcsnicmp(pe.szExeFile, L"remotewm", 8) != 0 || pe.th32ProcessID == ::GetCurrentProcessId())
            continue;
        HANDLE p =
            ::OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pe.th32ProcessID);
        if (!p)
            continue;
        wchar_t image[32768];
        DWORD len = 32768;
        if (::QueryFullProcessImageNameW(p, 0, image, &len) && _wcsnicmp(image, prefix.c_str(), prefix.size()) == 0) {
            ::TerminateProcess(p, 0);
            ::WaitForSingleObject(p, 5000);
            note(L"Stopped " + std::wstring(pe.szExeFile));
        }
        ::CloseHandle(p);
    }
    ::CloseHandle(snap);
}

bool startDetached(const fs::path& exe, const std::wstring& args = {}) {
    std::wstring cmd = L"\"" + exe.wstring() + L"\"" + (args.empty() ? L"" : L" " + args);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (!::CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP,
                          nullptr, exe.parent_path().c_str(), &si, &pi))
        return false;
    ::CloseHandle(pi.hThread);
    ::CloseHandle(pi.hProcess);
    return true;
}

// Removes `dir` after this process has exited (it may be the running uninstaller's own folder).
void removeLater(const fs::path& dir) {
    wchar_t sys[MAX_PATH];
    ::GetSystemDirectoryW(sys, MAX_PATH);
    const fs::path cmdExe = fs::path(sys) / L"cmd.exe";
    std::wstring cmd =
        L"\"" + cmdExe.wstring() + L"\" /c ping -n 3 127.0.0.1 >nul & rmdir /s /q \"" + dir.wstring() + L"\"";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(cmdExe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si,
                         &pi)) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

bool createShortcut(const fs::path& link, const fs::path& target, const std::wstring& description) {
    IShellLinkW* sl = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW,
                                  reinterpret_cast<void**>(&sl))))
        return false;
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(target.parent_path().c_str());
    sl->SetDescription(description.c_str());
    sl->SetIconLocation(target.c_str(), 0);
    IPersistFile* pf = nullptr;
    bool ok = false;
    if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&pf)))) {
        ok = SUCCEEDED(pf->Save(link.c_str(), TRUE));
        pf->Release();
    }
    sl->Release();
    return ok;
}

// ---- the appended zip archive ----
std::uint32_t le32(const unsigned char* p) {
    return std::uint32_t{p[0]} | (std::uint32_t{p[1]} << 8) | (std::uint32_t{p[2]} << 16) | (std::uint32_t{p[3]} << 24);
}
std::uint16_t le16(const unsigned char* p) {
    return static_cast<std::uint16_t>(p[0] | (p[1] << 8));
}

struct Payload {
    std::vector<unsigned char> zip;
    std::uint64_t stubBytes = 0;
};

bool readPayload(const fs::path& self, Payload& out, std::wstring& why) {
    std::ifstream f(self, std::ios::binary | std::ios::ate);
    if (!f) {
        why = L"cannot read the installer file";
        return false;
    }
    const std::uint64_t size = static_cast<std::uint64_t>(f.tellg());
    if (size < 16) {
        why = L"installer file truncated";
        return false;
    }
    unsigned char footer[16];
    f.seekg(static_cast<std::streamoff>(size - 16));
    f.read(reinterpret_cast<char*>(footer), 16);
    if (std::memcmp(footer, kFooterMagic, 8) != 0) {
        why = L"this program carries no RemoteWM archive (only --uninstall works)";
        return false;
    }
    std::uint64_t offset = 0;
    for (int i = 7; i >= 0; --i)
        offset = (offset << 8) | footer[8 + i];
    if (offset >= size - 16) {
        why = L"installer archive offset invalid";
        return false;
    }
    out.stubBytes = offset;
    out.zip.resize(static_cast<std::size_t>(size - 16 - offset));
    f.seekg(static_cast<std::streamoff>(offset));
    f.read(reinterpret_cast<char*>(out.zip.data()), static_cast<std::streamsize>(out.zip.size()));
    return static_cast<bool>(f);
}

// A member name is unpacked only when it is relative, uses '/' separators and has no empty, "." or ".." parts and no
// drive or stream syntax. The first part (the archive's top folder "RemoteWM/") is dropped.
bool safeRelative(const std::string& name, fs::path& rel) {
    if (name.empty() || name.front() == '/' || name.find('\\') != std::string::npos ||
        name.find(':') != std::string::npos)
        return false;
    std::size_t start = 0;
    bool first = true;
    rel.clear();
    while (start <= name.size()) {
        const std::size_t slash = name.find('/', start);
        const std::string part = name.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        if (slash == std::string::npos && part.empty())
            break;  // trailing slash: a directory entry
        if (part.empty() || part == "." || part == "..")
            return false;
        if (!first) {
            const int n = ::MultiByteToWideChar(CP_UTF8, 0, part.data(), static_cast<int>(part.size()), nullptr, 0);
            std::wstring w(static_cast<std::size_t>(n), L'\0');
            ::MultiByteToWideChar(CP_UTF8, 0, part.data(), static_cast<int>(part.size()), w.data(), n);
            rel /= w;
        }
        first = false;
        if (slash == std::string::npos)
            break;
        start = slash + 1;
    }
    return true;
}

bool unpack(const std::vector<unsigned char>& zip, const fs::path& dest, std::uint64_t& total, std::wstring& why) {
    const std::size_t n = zip.size();
    if (n < 22) {
        why = L"archive too small";
        return false;
    }
    std::size_t eocd = std::string::npos;
    for (std::size_t i = n - 22;; --i) {
        if (le32(&zip[i]) == 0x06054b50u) {
            eocd = i;
            break;
        }
        if (i == 0 || n - i > 65557)
            break;
    }
    if (eocd == std::string::npos) {
        why = L"archive directory not found";
        return false;
    }
    const std::uint16_t count = le16(&zip[eocd + 10]);
    std::size_t cd = le32(&zip[eocd + 16]);
    for (std::uint16_t e = 0; e < count; ++e) {
        if (cd + 46 > n || le32(&zip[cd]) != 0x02014b50u) {
            why = L"archive directory damaged";
            return false;
        }
        const std::uint16_t method = le16(&zip[cd + 10]);
        const std::uint32_t crc = le32(&zip[cd + 16]);
        const std::uint32_t csize = le32(&zip[cd + 20]), usize = le32(&zip[cd + 24]);
        const std::uint16_t nlen = le16(&zip[cd + 28]), xlen = le16(&zip[cd + 30]), clen = le16(&zip[cd + 32]);
        const std::uint32_t local = le32(&zip[cd + 42]);
        if (cd + 46 + nlen > n) {
            why = L"archive directory damaged";
            return false;
        }
        const std::string name(reinterpret_cast<const char*>(&zip[cd + 46]), nlen);
        cd += 46u + nlen + xlen + clen;
        fs::path rel;
        if (!safeRelative(name, rel)) {
            why = L"archive member with an unsafe path refused";
            return false;
        }
        if (rel.empty())
            continue;
        std::error_code ec;
        if (name.back() == '/') {
            fs::create_directories(dest / rel, ec);
            continue;
        }
        if (local + 30u > n || le32(&zip[local]) != 0x04034b50u) {
            why = L"archive entry damaged";
            return false;
        }
        const std::size_t data = local + 30u + le16(&zip[local + 26]) + le16(&zip[local + 28]);
        if (data + csize > n) {
            why = L"archive entry truncated";
            return false;
        }
        std::vector<unsigned char> out(usize);
        if (method == 0 && csize == usize) {
            std::memcpy(out.data(), &zip[data], usize);
        } else if (method == 8) {
            z_stream z{};
            if (inflateInit2(&z, -MAX_WBITS) != Z_OK) {
                why = L"zlib init failed";
                return false;
            }
            z.next_in = const_cast<Bytef*>(&zip[data]);
            z.avail_in = csize;
            z.next_out = out.data();
            z.avail_out = usize;
            const int r = inflate(&z, Z_FINISH);
            inflateEnd(&z);
            if (r != Z_STREAM_END || z.total_out != usize) {
                why = L"archive entry corrupt: " + rel.wstring();
                return false;
            }
        } else {
            why = L"unsupported compression in the archive";
            return false;
        }
        if (crc32(0L, out.data(), usize) != crc) {
            why = L"checksum mismatch: " + rel.wstring();
            return false;
        }
        fs::create_directories((dest / rel).parent_path(), ec);
        std::ofstream f(dest / rel, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
        if (!f) {
            why = L"cannot write " + (dest / rel).wstring();
            return false;
        }
        total += usize;
    }
    return true;
}

int install(bool start) {
    const fs::path self = selfPath(), dir = installDir(), staging = fs::path(dir.wstring() + L".new"),
                   old = fs::path(dir.wstring() + L".old");
    if (dir.empty())
        return finish(1, L"cannot find %LOCALAPPDATA%\\Programs");
    Payload payload;
    std::wstring why;
    if (!readPayload(self, payload, why))
        return finish(1, L"Installation failed: " + why);
    std::error_code ec;
    fs::remove_all(staging, ec);
    fs::create_directories(staging, ec);
    std::uint64_t bytes = 0;
    if (!unpack(payload.zip, staging, bytes, why)) {
        fs::remove_all(staging, ec);
        return finish(1, L"Installation failed: " + why);
    }
    // The uninstaller: this program without the archive.
    {
        std::ifstream in(self, std::ios::binary);
        std::vector<char> stub(static_cast<std::size_t>(payload.stubBytes));
        in.read(stub.data(), static_cast<std::streamsize>(stub.size()));
        std::ofstream out(staging / L"remotewm-setup.exe", std::ios::binary | std::ios::trunc);
        out.write(stub.data(), static_cast<std::streamsize>(stub.size()));
    }
    stopPrograms(dir);
    fs::remove_all(old, ec);
    if (fs::exists(dir, ec) && !::MoveFileExW(dir.c_str(), old.c_str(), MOVEFILE_WRITE_THROUGH))
        return finish(1, L"Installation failed: the program folder is in use (" + dir.wstring() + L")");
    if (!::MoveFileExW(staging.c_str(), dir.c_str(), MOVEFILE_WRITE_THROUGH)) {
        ::MoveFileExW(old.c_str(), dir.c_str(), MOVEFILE_WRITE_THROUGH);
        return finish(1, L"Installation failed: cannot move the new files into place");
    }
    fs::remove_all(old, ec);
    if (ec)
        removeLater(old);
    note(L"Installed RemoteWM " + std::wstring(kVersion) + L" to " + dir.wstring());

    const fs::path core = dir / L"remotewm-core.exe", shell = dir / L"remotewm-shell.exe",
                   uninstaller = dir / L"remotewm-setup.exe";
    HKEY run = nullptr;
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &run, nullptr) ==
        ERROR_SUCCESS) {
        regSetString(run, kRunValue, L"\"" + core.wstring() + L"\"");
        ::RegCloseKey(run);
        note(L"Autostart: remotewm-core starts at sign-in (HKCU\\...\\Run\\RemoteWM Core)");
    }
    HKEY un = nullptr;
    if (::RegCreateKeyExW(HKEY_CURRENT_USER, kUninstallKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &un, nullptr) ==
        ERROR_SUCCESS) {
        regSetString(un, L"DisplayName", L"RemoteWM");
        regSetString(un, L"DisplayVersion", kVersion);
        regSetString(un, L"Publisher", L"RemoteWM");
        regSetString(un, L"InstallLocation", dir.wstring());
        regSetString(un, L"DisplayIcon", shell.wstring());
        regSetString(un, L"UninstallString", L"\"" + uninstaller.wstring() + L"\" --uninstall");
        regSetString(un, L"QuietUninstallString", L"\"" + uninstaller.wstring() + L"\" --uninstall --quiet");
        SYSTEMTIME st;
        ::GetLocalTime(&st);
        wchar_t date[16];
        swprintf(date, 16, L"%04u%02u%02u", st.wYear, st.wMonth, st.wDay);
        regSetString(un, L"InstallDate", date);
        regSetDword(un, L"NoModify", 1);
        regSetDword(un, L"NoRepair", 1);
        regSetDword(un, L"EstimatedSize", static_cast<DWORD>(bytes / 1024));
        ::RegCloseKey(un);
        note(L"Apps entry: Settings > Apps > Installed apps > RemoteWM");
    }
    if (createShortcut(shortcutPath(), shell, L"RemoteWM: your remote computers side by side"))
        note(L"Start menu: RemoteWM");
    if (start) {
        const bool ok = startDetached(core) && startDetached(shell);
        note(ok ? L"Started RemoteWM." : L"Could not start RemoteWM now; it starts at the next sign-in.");
    }
    return finish(0, L"Done.");
}

int uninstall(bool purge) {
    const fs::path dir = installDir();
    stopPrograms(dir);
    HKEY run = nullptr;
    if (::RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &run) == ERROR_SUCCESS) {
        ::RegDeleteValueW(run, kRunValue);
        ::RegDeleteValueW(run, L"RemoteWM Shell");
        ::RegCloseKey(run);
    }
    remotewm::associations::remove((dir / L"remotewm-shell.exe").wstring());
    ::RegDeleteTreeW(HKEY_CURRENT_USER, kUninstallKey);
    std::error_code ec;
    fs::remove(shortcutPath(), ec);
    if (purge)
        fs::remove_all(dataDir(), ec);
    if (selfPath().parent_path().lexically_normal() == dir.lexically_normal())
        removeLater(dir);
    else
        fs::remove_all(dir, ec);
    note(L"RemoteWM was removed (program folder, autostart, Apps entry and Start menu shortcut).");
    note(purge ? L"Your RemoteWM data was removed too."
               : L"Your endpoints, saved credentials and settings were kept in " + dataDir().wstring() +
                     L" (uninstall with --purge to remove them).");
    return finish(0, L"");
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    bool doUninstall = false, purge = false, start = true;
    for (int i = 1; i < argc; ++i) {
        const std::wstring a = argv[i];
        if (a == L"--uninstall")
            doUninstall = true;
        else if (a == L"--purge")
            purge = true;
        else if (a == L"--quiet")
            g_quiet = true;
        else if (a == L"--no-start")
            start = false;
    }
    ::LocalFree(argv);
    ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const int rc = doUninstall ? uninstall(purge) : install(start);
    ::CoUninitialize();
    return rc;
}
