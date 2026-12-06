// Windows app catalogue of rws-host (protocol v3 list_apps / launch): the Start menu's shortcuts.
//
// Sources: the per-user and the all-users Start menu "Programs" folders (FOLDERID_Programs,
// FOLDERID_CommonPrograms), recursively (depth <= 4), *.lnk only. Uninstallers, help and readme links are left out.
// Each shortcut is resolved with IShellLinkW (target executable, for matching windows to entries; description)
// and gets a 48 px (or 32 px) shell icon as PNG.
//
// ids: the protocol requires desktop-entry-like ids (seamless::validDesktopId: [printable, no / \ space ", ends in
// ".desktop"]). An id is "<sanitised name>-<8 hex of the shortcut's scope + relative path>.desktop", stable
// while the shortcut stays where it is, opaque to controllers.
//
// SECURITY: launch() is the only code path in rws-host that starts a program. It takes an id, looks it up in the
// catalogue this process enumerated itself, and opens THAT .lnk file with ShellExecuteExW (the shell resolves the
// shortcut exactly as a click in the Start menu would). No path, argument or command string ever comes from the
// wire, and arguments are never logged.
#pragma once
#include <cstdint>
#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "rws/seamless/protocol.h"

namespace rws::host::win {

struct LnkApp {
    seamless::AppEntry entry;
    std::filesystem::path lnk;      // the shortcut file
    std::wstring targetLower;       // resolved target executable, lower case ("" for advertised shortcuts)
};

class AppCatalogue {
public:
    // Rescans when the Start menu folders changed (checked at most every 5 s). Call on the COM (engine) thread.
    void refresh();
    const std::vector<LnkApp>& apps() const noexcept { return apps_; }
    std::vector<seamless::AppEntry> entries() const;
    const LnkApp* find(std::string_view id) const;
    // Catalogue id of the entry whose target is this executable (case-insensitive full path); "" when none.
    std::string idForExecutable(const std::wstring& exePath) const;
    // "" or "unknown_app" / "exec_failed".
    std::string launch(std::string_view id);

private:
    void scan();
    std::string signature() const;
    std::vector<LnkApp> apps_;
    std::map<std::wstring, std::string> byTarget_;
    std::string signature_;
    std::uint64_t lastCheck_ = 0;
    bool scanned_ = false;
};

}  // namespace rws::host::win
