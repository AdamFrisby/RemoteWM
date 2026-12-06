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
#include <system_error>

#include "rws/base/log.h"
#include "rws/host/image.h"

namespace fs = std::filesystem;
using namespace rws::seamless;

namespace rws::host::win {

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

void AppCatalogue::refresh() {
    const std::uint64_t now = nowMs();
    if (scanned_ && now < lastCheck_ + 5000) return;
    lastCheck_ = now;
    std::string sig = signature();
    if (scanned_ && sig == signature_) return;
    signature_ = std::move(sig);
    scan();
    scanned_ = true;
}

void AppCatalogue::scan() {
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
    std::sort(found.begin(), found.end(), [](const LnkApp& a, const LnkApp& b) { return a.entry.name < b.entry.name; });
    // Icons (bounded total size so the catalogue stays a few pages).
    std::size_t budget = 4u << 20;
    for (auto& app : found) {
        auto img = shellIcon(app.lnk);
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
    byTarget_.clear();
    for (const auto& app : found)
        if (!app.targetLower.empty() && !byTarget_.contains(app.targetLower)) byTarget_[app.targetLower] = app.entry.id;
    apps_ = std::move(found);
    log::info("host.apps", "catalogue.scanned", {{"entries", apps_.size()}, {"ms", nowMs() - started}});
}

std::vector<AppEntry> AppCatalogue::entries() const {
    std::vector<AppEntry> out;
    out.reserve(apps_.size());
    for (const auto& a : apps_) out.push_back(a.entry);
    return out;
}

const LnkApp* AppCatalogue::find(std::string_view id) const {
    for (const auto& a : apps_)
        if (a.entry.id == id) return &a;
    return nullptr;
}

std::string AppCatalogue::idForExecutable(const std::wstring& exePath) const {
    if (exePath.empty()) return {};
    auto it = byTarget_.find(lower(exePath));
    return it == byTarget_.end() ? std::string() : it->second;
}

std::string AppCatalogue::launch(std::string_view id) {
    refresh();
    const LnkApp* app = find(id);
    if (!app) return "unknown_app";
    ::AllowSetForegroundWindow(ASFW_ANY);  // let the new program come to the front
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.lpVerb = L"open";
    sei.lpFile = app->lnk.c_str();  // the shortcut this process enumerated; nothing from the request
    sei.nShow = SW_SHOWNORMAL;
    return ::ShellExecuteExW(&sei) ? "" : "exec_failed";
}

}  // namespace rws::host::win
