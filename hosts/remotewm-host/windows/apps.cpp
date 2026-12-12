#include "apps.h"

#include "win_util.h"

#include <commctrl.h>
#include <commoncontrols.h>
#include <objbase.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <algorithm>
#include <cwctype>
#include <chrono>
#include <system_error>

#include "remotewm/base/log.h"
#include "remotewm/host/image.h"

namespace fs = std::filesystem;
using namespace remotewm::seamless;

namespace remotewm::host::win {

namespace {

std::uint64_t nowMs() { return ::GetTickCount64(); }

// IID_IImageList (commoncontrols.h declares it; no mingw import library defines it).
const IID kIidImageList = {0x46EB5926, 0x582E, 0x4017, {0x9F, 0xDF, 0xE8, 0x99, 0x8D, 0xAA, 0x09, 0x50}};

std::wstring lower(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::vector<std::pair<std::string, fs::path>> roots() {
    std::vector<std::pair<std::string, fs::path>> out;
    for (auto [scope, id] : {std::pair{"user", &FOLDERID_Programs}, std::pair{"common", &FOLDERID_CommonPrograms}}) {
        PWSTR p = nullptr;
        if (SUCCEEDED(::SHGetKnownFolderPath(*id, 0, nullptr, &p)) && p) out.emplace_back(scope, fs::path(p));
        if (p) ::CoTaskMemFree(p);
    }
    return out;
}

bool skipName(const std::wstring& stemLower) {
    for (const wchar_t* bad : {L"uninstall", L"readme", L"read me", L"help", L"license", L"release notes", L"website"})
        if (stemLower.find(bad) != std::wstring::npos) return true;
    return false;
}

std::string sanitiseId(const std::string& name) {
    std::string out;
    for (char c : name) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_';
        if (ok) out.push_back(c);
        else if (!out.empty() && out.back() != '-') out.push_back('-');
        if (out.size() >= 60) break;
    }
    while (!out.empty() && (out.back() == '-' || out.back() == '.')) out.pop_back();
    while (!out.empty() && (out.front() == '.' || out.front() == '-')) out.erase(0, 1);
    return out.empty() ? "app" : out;
}

// The shell's icon for a file: 48 px from the system image list, else the 32 px large icon.
std::optional<Image> shellIcon(const fs::path& file) {
    SHFILEINFOW sfi{};
    if (::SHGetFileInfoW(file.c_str(), 0, &sfi, sizeof sfi, SHGFI_SYSICONINDEX)) {
        IImageList* list = nullptr;
        if (SUCCEEDED(::SHGetImageList(SHIL_EXTRALARGE, kIidImageList, reinterpret_cast<void**>(&list))) && list) {
            HICON icon = nullptr;
            list->GetIcon(sfi.iIcon, ILD_TRANSPARENT, &icon);
            list->Release();
            if (icon) {
                auto img = iconToImage(icon);
                ::DestroyIcon(icon);
                if (img && !allTransparent(*img)) return img;
            }
        }
    }
    if (::SHGetFileInfoW(file.c_str(), 0, &sfi, sizeof sfi, SHGFI_ICON | SHGFI_LARGEICON) && sfi.hIcon) {
        auto img = iconToImage(sfi.hIcon);
        ::DestroyIcon(sfi.hIcon);
        return img;
    }
    return std::nullopt;
}

// A packaged app's 48 px tile icon (IShellItemImageFactory gives a 32 bpp premultiplied bitmap).
std::optional<Image> appxIcon(const std::wstring& aumid) {
    const std::wstring path = L"shell:AppsFolder\\" + aumid;
    IShellItemImageFactory* factory = nullptr;
    if (FAILED(::SHCreateItemFromParsingName(path.c_str(), nullptr, IID_IShellItemImageFactory, reinterpret_cast<void**>(&factory))) || !factory)
        return std::nullopt;
    HBITMAP bmp = nullptr;
    const HRESULT hr = factory->GetImage(SIZE{48, 48}, SIIGBF_ICONONLY | SIIGBF_BIGGERSIZEOK, &bmp);
    factory->Release();
    if (FAILED(hr) || !bmp) return std::nullopt;
    BITMAP bm{};
    ::GetObjectW(bmp, sizeof bm, &bm);
    std::optional<Image> out;
    if (bm.bmWidth > 0 && bm.bmHeight > 0 && bm.bmWidth <= 256 && bm.bmHeight <= 256) {
        Image img;
        img.width = bm.bmWidth;
        img.height = bm.bmHeight;
        img.bgra.resize(static_cast<std::size_t>(img.width) * static_cast<std::size_t>(img.height) * 4);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = img.width;
        bi.bmiHeader.biHeight = -img.height;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        HDC dc = ::GetDC(nullptr);
        if (::GetDIBits(dc, bmp, 0, static_cast<UINT>(img.height), img.bgra.data(), &bi, DIB_RGB_COLORS) == img.height) {
            for (std::size_t i = 0; i + 3 < img.bgra.size(); i += 4)  // un-premultiply
                if (const unsigned a = img.bgra[i + 3]; a > 0 && a < 255)
                    for (int c = 0; c < 3; ++c) img.bgra[i + static_cast<std::size_t>(c)] = static_cast<std::uint8_t>(std::min(255u, img.bgra[i + static_cast<std::size_t>(c)] * 255u / a));
            out = std::move(img);
        }
        ::ReleaseDC(nullptr, dc);
    }
    ::DeleteObject(bmp);
    return out;
}

// Crops fully transparent margins (the 48 px image list pads 32 px icons) and scales to <= 48 px.
Image tidyIcon(const Image& in) {
    std::int32_t x0 = in.width, y0 = in.height, x1 = -1, y1 = -1;
    for (std::int32_t y = 0; y < in.height; ++y)
        for (std::int32_t x = 0; x < in.width; ++x)
            if (in.bgra[(static_cast<std::size_t>(y) * static_cast<std::size_t>(in.width) + static_cast<std::size_t>(x)) * 4 + 3]) {
                x0 = std::min(x0, x); y0 = std::min(y0, y); x1 = std::max(x1, x); y1 = std::max(y1, y);
            }
    if (x1 < 0) return in;
    // Keep it square around the content.
    const std::int32_t side = std::max(x1 - x0 + 1, y1 - y0 + 1);
    const std::int32_t cx = (x0 + x1 + 1) / 2, cy = (y0 + y1 + 1) / 2;
    std::int32_t sx = std::clamp(cx - side / 2, 0, std::max(0, in.width - side)), sy = std::clamp(cy - side / 2, 0, std::max(0, in.height - side));
    const std::int32_t sw = std::min(side, in.width), sh = std::min(side, in.height);
    Image out;
    out.width = sw;
    out.height = sh;
    out.bgra.resize(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh) * 4);
    for (std::int32_t y = 0; y < sh; ++y)
        std::copy_n(in.bgra.data() + ((static_cast<std::size_t>(sy + y) * static_cast<std::size_t>(in.width)) + static_cast<std::size_t>(sx)) * 4,
                    static_cast<std::size_t>(sw) * 4, out.bgra.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) * 4);
    return fitWithin(out, 48);
}

}  // namespace

std::string AppCatalogue::signature() const {
    std::string sig;
    std::error_code ec;
    for (const auto& [scope, root] : roots()) {
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
            if (it.depth() > 4) { it.disable_recursion_pending(); continue; }
            if (!it->is_directory(ec)) continue;
            const auto t = fs::last_write_time(it->path(), ec);
            sig += toUtf8(it->path().wstring()) + ":" + std::to_string(t.time_since_epoch().count()) + ";";
        }
        sig += scope + std::to_string(fs::last_write_time(root, ec).time_since_epoch().count()) + "|";
    }
    return sig;
}

AppCatalogue::~AppCatalogue() {
    if (worker_.joinable()) worker_.join();
}

void AppCatalogue::refresh() {
    const std::uint64_t now = nowMs();
    if (busy_ || (lastCheck_ != 0 && now < lastCheck_ + 5000)) return;
    lastCheck_ = now;
    std::string sig = signature();
    if (sig == signature_) return;
    signature_ = std::move(sig);
    if (worker_.joinable()) worker_.join();
    busy_ = true;
    worker_ = std::thread([this] {
        ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto found = scan();
        ::CoUninitialize();
        std::map<std::wstring, std::string> byTarget;
        for (const auto& app : found) {
            if (!app.targetLower.empty()) byTarget.try_emplace(app.targetLower, app.entry.id);
            if (!app.aumid.empty()) byTarget.try_emplace(lower(app.aumid), app.entry.id);
        }
        {
            std::lock_guard lock(mutex_);
            apps_ = std::move(found);
            byTarget_ = std::move(byTarget);
            scanned_ = true;
        }
        scannedCv_.notify_all();
        busy_ = false;
    });
}

std::vector<LnkApp> AppCatalogue::scan() {
    const std::uint64_t started = nowMs();
    std::vector<LnkApp> found;
    std::map<std::string, std::size_t> byName;  // the same app is often linked per-user AND for all users
    IShellLinkW* link = nullptr;
    IPersistFile* file = nullptr;
    if (SUCCEEDED(::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void**>(&link))))
        link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file));
    std::error_code ec;
    for (const auto& [scope, root] : roots()) {
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, ec);
             !ec && it != fs::recursive_directory_iterator() && found.size() < Limits{}.maxApps; it.increment(ec)) {
            if (it.depth() > 4) { it.disable_recursion_pending(); continue; }
            if (!it->is_regular_file(ec) || lower(it->path().extension().wstring()) != L".lnk") continue;
            const std::wstring stem = it->path().stem().wstring();
            if (skipName(lower(stem))) continue;
            LnkApp app;
            app.lnk = it->path();
            app.entry.name = toUtf8(stem).substr(0, Limits{}.maxAppNameBytes);
            const fs::path rel = fs::relative(it->path(), root, ec);
            const std::string relKey = scope + ":" + toUtf8(lower(rel.wstring()));
            char hex[9];
            std::snprintf(hex, sizeof hex, "%08x", fnv1a(relKey));
            app.entry.id = sanitiseId(app.entry.name) + "-" + hex + ".desktop";
            if (rel.has_parent_path() && !rel.parent_path().empty()) {
                std::string cat = toUtf8(rel.parent_path().begin()->wstring()).substr(0, Limits{}.maxAppCategoryBytes);
                if (!cat.empty()) app.entry.categories.push_back(cat);
            }
            if (link && file && SUCCEEDED(file->Load(app.lnk.c_str(), STGM_READ))) {
                wchar_t buf[MAX_PATH * 2] = {};
                if (SUCCEEDED(link->GetPath(buf, static_cast<int>(std::size(buf)), nullptr, SLGP_UNCPRIORITY)) && buf[0]) app.targetLower = lower(buf);
                wchar_t desc[512] = {};
                if (SUCCEEDED(link->GetDescription(desc, static_cast<int>(std::size(desc)))) && desc[0])
                    app.entry.comment = toUtf8(desc).substr(0, Limits{}.maxAppCommentBytes);
            }
            if (!validDesktopId(app.entry.id)) continue;
            // One entry per name+target: prefer the per-user shortcut (scanned first).
            const std::string dedupe = app.entry.name + "|" + toUtf8(app.targetLower);
            if (byName.contains(dedupe)) continue;
            byName[dedupe] = found.size();
            found.push_back(std::move(app));
        }
        ec.clear();
    }
    if (file) file->Release();
    if (link) link->Release();
    // Packaged apps from the AppsFolder (desktop apps there are the shortcuts above).
    IShellItem* appsFolder = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_IShellItem, reinterpret_cast<void**>(&appsFolder))) && appsFolder) {
        IEnumShellItems* items = nullptr;
        if (SUCCEEDED(appsFolder->BindToHandler(nullptr, BHID_EnumItems, IID_IEnumShellItems, reinterpret_cast<void**>(&items))) && items) {
            IShellItem* item = nullptr;
            while (found.size() < Limits{}.maxApps && items->Next(1, &item, nullptr) == S_OK && item) {
                PWSTR parsing = nullptr, display = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &parsing)) && parsing && std::wcschr(parsing, L'!') &&
                    !std::wcschr(parsing, L'\\') && std::wcslen(parsing) < 256 && SUCCEEDED(item->GetDisplayName(SIGDN_NORMALDISPLAY, &display)) && display) {
                    LnkApp app;
                    app.aumid = parsing;
                    app.entry.name = toUtf8(display).substr(0, Limits{}.maxAppNameBytes);
                    char hex[9];
                    std::snprintf(hex, sizeof hex, "%08x", fnv1a("appx:" + toUtf8(lower(app.aumid))));
                    app.entry.id = sanitiseId(app.entry.name) + "-" + hex + ".desktop";
                    app.entry.categories.push_back("Apps");
                    const std::string dedupe = app.entry.name + "|appx";
                    if (validDesktopId(app.entry.id) && !skipName(lower(display)) && !byName.contains(dedupe)) {
                        byName[dedupe] = found.size();
                        found.push_back(std::move(app));
                    }
                }
                if (parsing) ::CoTaskMemFree(parsing);
                if (display) ::CoTaskMemFree(display);
                item->Release();
                item = nullptr;
            }
            items->Release();
        }
        appsFolder->Release();
    }
    std::sort(found.begin(), found.end(), [](const LnkApp& a, const LnkApp& b) { return a.entry.name < b.entry.name; });
    // Icons (bounded total size so the catalogue stays a few pages).
    std::size_t budget = 4u << 20;
    for (auto& app : found) {
        auto img = app.aumid.empty() ? shellIcon(app.lnk) : appxIcon(app.aumid);
        if (!img) continue;
        const Image icon = tidyIcon(*img);
        auto png = encodePng(icon, true);
        if (png.empty() || png.size() > Limits{}.maxPngIconBytes || png.size() > budget) continue;
        budget -= png.size();
        app.entry.iconFormat = IconFormat::Png;
        app.entry.iconWidth = icon.width;
        app.entry.iconHeight = icon.height;
        app.entry.icon = std::move(png);
    }
    log::info("host.apps", "catalogue.scanned", {{"entries", found.size()}, {"ms", nowMs() - started}});
    return found;
}

std::vector<AppEntry> AppCatalogue::entries(int waitMs) {
    refresh();
    std::unique_lock lock(mutex_);
    if (!scanned_ && waitMs > 0) scannedCv_.wait_for(lock, std::chrono::milliseconds(waitMs), [this] { return scanned_; });
    std::vector<AppEntry> out;
    out.reserve(apps_.size());
    for (const auto& a : apps_) out.push_back(a.entry);
    return out;
}

bool AppCatalogue::findTarget(std::string_view id, fs::path& lnk, std::wstring& aumid) {
    std::lock_guard lock(mutex_);
    for (const auto& a : apps_)
        if (a.entry.id == id) {
            lnk = a.lnk;
            aumid = a.aumid;
            return true;
        }
    return false;
}

std::string AppCatalogue::idForExecutable(const std::wstring& exePath) const {
    if (exePath.empty()) return {};
    std::lock_guard lock(mutex_);
    auto it = byTarget_.find(lower(exePath));
    return it == byTarget_.end() ? std::string() : it->second;
}

std::string AppCatalogue::launch(std::string_view id) {
    refresh();
    fs::path lnk;
    std::wstring aumid;
    if (!findTarget(id, lnk, aumid)) return "unknown_app";
    ::AllowSetForegroundWindow(ASFW_ANY);  // let the new program come to the front
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    // The shortcut / AppUserModelID this process enumerated itself; nothing from the request reaches the shell.
    const std::wstring target = aumid.empty() ? lnk.wstring() : L"shell:AppsFolder\\" + aumid;
    sei.lpFile = target.c_str();
    sei.nShow = SW_SHOWNORMAL;
    return ::ShellExecuteExW(&sei) ? "" : "exec_failed";
}

}  // namespace remotewm::host::win
