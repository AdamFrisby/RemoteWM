// Windows app catalogue of remotewm-host (protocol v3 list_apps / launch): the Start menu's shortcuts.
//
// Sources: the per-user and the all-users Start menu "Programs" folders (FOLDERID_Programs,
// FOLDERID_CommonPrograms), recursively (depth <= 4), *.lnk only. Uninstallers, help and readme links are left out.
// Packaged (UWP / MSIX) apps, which have no shortcut file (Windows 11 Notepad, Calculator, Paint, ...), come from the
// shell's AppsFolder (FOLDERID_AppsFolder): entries whose parsing name is an AppUserModelID ("Pkg_hash!App").
// Each shortcut is resolved with IShellLinkW (target executable, for matching windows to entries; description)
// and gets a 48 px (or 32 px) shell icon as PNG.
//
// ids: the protocol requires desktop-entry-like ids (seamless::validDesktopId: [printable, no / \ space ", ends in
// ".desktop"]). An id is "<sanitised name>-<8 hex of the shortcut's scope + relative path>.desktop", stable
// while the shortcut stays where it is, opaque to controllers.
//
// SECURITY: launch() is the only code path in remotewm-host that starts a program. It takes an id, looks it up in the
// catalogue this process enumerated itself, and opens THAT .lnk file (or "shell:AppsFolder\<enumerated AUMID>" for a
// packaged app) with ShellExecuteExW (the shell resolves the
// shortcut exactly as a click in the Start menu would). No path, argument or command string ever comes from the
// wire, and arguments are never logged.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/seamless/protocol.h"

namespace remotewm::host::win {

struct LnkApp {
    seamless::AppEntry entry;
    std::filesystem::path lnk;      // the shortcut file (empty for a packaged app)
    std::wstring targetLower;       // resolved target executable, lower case ("" for advertised shortcuts)
    std::wstring aumid;             // packaged (UWP/MSIX) app: its AppUserModelID from the shell's AppsFolder
};

// Scans run on a background thread of their own (the shell icon calls take seconds for ~70 entries and must never
// stall the engine thread that streams frames); the published catalogue is swapped in under a mutex.
class AppCatalogue {
public:
    ~AppCatalogue();
    // Starts a background rescan when the Start menu folders changed (checked at most every 5 s). Never blocks.
    void refresh();
    // The catalogue (waits up to `waitMs` for the very first scan to finish).
    std::vector<seamless::AppEntry> entries(int waitMs = 0);
    // Catalogue id of the entry whose target is this executable path or packaged AppUserModelID; "" when none.
    std::string idForExecutable(const std::wstring& exePath) const;
    // "" or "unknown_app" / "exec_failed".
    std::string launch(std::string_view id);

private:
    static std::vector<LnkApp> scan();
    std::string signature() const;
    bool findTarget(std::string_view id, std::filesystem::path& lnk, std::wstring& aumid);
    mutable std::mutex mutex_;
    std::condition_variable scannedCv_;
    std::vector<LnkApp> apps_;                   // guarded by mutex_
    std::map<std::wstring, std::string> byTarget_;  // guarded by mutex_
    bool scanned_ = false;                       // guarded by mutex_
    std::string signature_;
    std::uint64_t lastCheck_ = 0;
    std::thread worker_;
    std::atomic<bool> busy_{false};
};

}  // namespace remotewm::host::win
