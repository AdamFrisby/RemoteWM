#include "win_util.h"

#include <shlobj.h>

#include <fstream>
#include <mutex>
#include <vector>

#include "remotewm/base/log.h"

namespace remotewm::host::win {

std::string toUtf8(std::wstring_view w) {
    if (w.empty()) return {};
    const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<std::size_t>(std::max(0, n)), '\0');
    if (n > 0) ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring toWide(std::string_view s) {
    if (s.empty()) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring out(static_cast<std::size_t>(std::max(0, n)), L'\0');
    if (n > 0) ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

namespace {
std::filesystem::path knownFolder(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    std::filesystem::path out;
    if (SUCCEEDED(::SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p)) && p) out = p;
    if (p) ::CoTaskMemFree(p);
    return out;
}
}  // namespace

std::filesystem::path dataDir() { return knownFolder(FOLDERID_LocalAppData) / L"RemoteWM Host"; }
std::filesystem::path installDir() { return knownFolder(FOLDERID_LocalAppData) / L"Programs" / L"RemoteWM Host"; }
std::filesystem::path legacyDataDir() { return knownFolder(FOLDERID_LocalAppData) / L"RWS Host"; }
std::filesystem::path legacyInstallDir() { return knownFolder(FOLDERID_LocalAppData) / L"Programs" / L"RWS Host"; }

std::filesystem::path machineDataDir() { return knownFolder(FOLDERID_ProgramData) / L"RemoteWM Host"; }
std::filesystem::path machineInstallDir() { return knownFolder(FOLDERID_ProgramFiles) / L"RemoteWM Host"; }

void setupFileLog(const std::filesystem::path& dir, const std::wstring& file, const char* processName) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    static std::mutex m;
    static std::filesystem::path path, rotated;
    path = dir / file;
    rotated = dir / (file + L".1");
    log::setProcessName(processName);
    log::setSink([](log::Level, std::string_view, std::string_view, const std::string& line) {
        std::lock_guard lock(m);
        std::error_code e;
        if (std::filesystem::exists(path, e) && std::filesystem::file_size(path, e) > (5u << 20)) std::filesystem::rename(path, rotated, e);
        std::ofstream f(path, std::ios::app | std::ios::binary);
        f << line << '\n';
    });
}

std::filesystem::path selfPath() {
    std::wstring buf(32768, L'\0');
    const DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
    buf.resize(n);
    return buf;
}

std::string computerName() {
    wchar_t buf[256];
    DWORD n = 256;
    if (::GetComputerNameExW(ComputerNameDnsHostname, buf, &n)) return toUtf8(std::wstring_view(buf, n));
    n = 256;
    if (::GetComputerNameW(buf, &n)) return toUtf8(std::wstring_view(buf, n));
    return "windows";
}

std::uint32_t fnv1a(std::string_view data, std::uint32_t h) {
    for (unsigned char c : data) {
        h ^= c;
        h *= 16777619u;
    }
    return h ? h : 1;
}

std::optional<Image> iconToImage(HICON icon) {
    if (!icon) return std::nullopt;
    ICONINFO ii{};
    if (!::GetIconInfo(icon, &ii)) return std::nullopt;
    struct Cleanup {
        ICONINFO& ii;
        ~Cleanup() {
            if (ii.hbmColor) ::DeleteObject(ii.hbmColor);
            if (ii.hbmMask) ::DeleteObject(ii.hbmMask);
        }
    } cleanup{ii};
    BITMAP bm{};
    HBITMAP src = ii.hbmColor ? ii.hbmColor : ii.hbmMask;
    if (!::GetObjectW(src, sizeof bm, &bm)) return std::nullopt;
    const int w = bm.bmWidth;
    const int h = ii.hbmColor ? bm.bmHeight : bm.bmHeight / 2;  // monochrome: AND mask on top of XOR mask
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) return std::nullopt;
    HDC dc = ::GetDC(nullptr);
    auto read32 = [&](HBITMAP bmp, int rows, std::vector<std::uint8_t>& out) {
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = w;
        bi.bmiHeader.biHeight = -rows;  // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        out.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(rows) * 4, 0);
        return ::GetDIBits(dc, bmp, 0, static_cast<UINT>(rows), out.data(), &bi, DIB_RGB_COLORS) == rows;
    };
    Image img;
    img.width = w;
    img.height = h;
    std::vector<std::uint8_t> mask;
    bool ok = true;
    if (ii.hbmColor) {
        ok = read32(ii.hbmColor, h, img.bgra);
        bool anyAlpha = false;
        for (std::size_t i = 3; i < img.bgra.size(); i += 4) anyAlpha |= img.bgra[i] != 0;
        if (ok && !anyAlpha) {  // no alpha channel: the AND mask says what is transparent
            if (ii.hbmMask && read32(ii.hbmMask, h, mask))
                for (std::size_t i = 0; i + 3 < img.bgra.size(); i += 4) img.bgra[i + 3] = mask[i] ? 0 : 0xff;
            else
                for (std::size_t i = 3; i < img.bgra.size(); i += 4) img.bgra[i] = 0xff;
        }
    } else {
        ok = read32(ii.hbmMask, h * 2, mask);
        img.bgra.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4, 0);
        const std::size_t half = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4;
        for (std::size_t i = 0; ok && i < half; i += 4) {
            const bool andBit = mask[i] != 0, xorBit = mask[half + i] != 0;
            if (andBit && !xorBit) continue;  // transparent
            const std::uint8_t v = !andBit && xorBit ? 0xff : 0x00;  // white / black; inverting pixels drawn black
            img.bgra[i] = img.bgra[i + 1] = img.bgra[i + 2] = v;
            img.bgra[i + 3] = 0xff;
        }
    }
    ::ReleaseDC(nullptr, dc);
    if (!ok) return std::nullopt;
    return img;
}

}  // namespace remotewm::host::win
