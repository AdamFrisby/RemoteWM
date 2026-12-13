// Desktop-entry catalogue and launcher of remotewm-seamless-agent (protocol v3: list_apps / launch, ADR 0010).
//
// The catalogue is built from the XDG application directories ($XDG_DATA_HOME/applications, then each
// $XDG_DATA_DIRS entry + /applications; earlier directories win). Entries that a menu would not show are left
// out: Type other than Application, NoDisplay, Hidden, OnlyShowIn/NotShowIn not matching XDG_CURRENT_DESKTOP,
// a TryExec or Exec program that is not installed, Terminal=true without a terminal emulator.
//
// SECURITY: launch() is the only code path in the agent that starts a program. It takes a desktop entry ID and
// looks it up in the catalogue - the id is never used to build a path and no part of the request reaches the
// command line. The entry's Exec value is split into arguments per the Desktop Entry specification and exec'd
// directly: there is no shell, so nothing in it is interpreted. Arguments are never logged.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/seamless/protocol.h"

namespace remotewm::agent {

struct DesktopApp {
    seamless::AppEntry entry;  // id, name, generic name, comment, categories; icon once resolved
    std::string path;          // the .desktop file
    std::string exec, tryExec, iconName, startupWmClass, workDir;
    bool terminal = false;
    bool iconResolved = false;
};

// Splits an Exec value into argv per the Desktop Entry spec (quoting, backslash escapes inside quotes) and
// handles the field codes: %f %F %u %U %d %D %n %N %v %m and %i are dropped (an argument that consisted only of
// such a code disappears), %c becomes the entry's name, %k its file path, %% a literal '%'. Empty result = the
// value is malformed (unterminated quote, no program). Exposed for tests.
std::vector<std::string> parseExec(std::string_view exec, std::string_view name, std::string_view desktopFilePath);

// Value of a desktop-entry string key with the spec's escapes (\s \n \t \r \\) resolved. Exposed for tests.
std::string unescapeDesktopValue(std::string_view raw);

class AppCatalogue {
public:
    // Rescans when the application directories changed since the last scan (checked at most once a second).
    void refresh();
    const std::vector<DesktopApp>& apps() const noexcept { return apps_; }
    const DesktopApp* find(std::string_view id) const;
    // The catalogue as `apps` pages (icons resolved on first use, bounded in total), every page a line well
    // below the protocol's message size cap. Always at least one page.
    const std::vector<seamless::AppList>& pages();
    // Best-effort desktop entry id for a window's WM_CLASS; "" when nothing matches.
    std::string desktopFileFor(const std::string& wmClass, const std::string& wmInstance);
    // Starts the entry without waiting for the program: returns an error token ("unknown_app", "exec_failed")
    // or "" with *reportFd set to a non-blocking descriptor the caller owns. That descriptor reaches end of file
    // once the program was exec'd and delivers an errno (an int) when the exec failed; see launchOutcome().
    std::string launch(std::string_view id, int* reportFd,
                       seamless::LaunchAppearance appearance = seamless::LaunchAppearance::Default);
    // Outcome of a started launch: 1 = the program runs, 0 = the exec failed, -1 = not known yet.
    static int launchOutcome(int reportFd);

private:
    void scan();
    void resolveIcon(DesktopApp& app, std::size_t& budget);
    std::string signature() const;

    std::vector<DesktopApp> apps_;
    std::vector<seamless::AppList> pages_;
    bool pagesBuilt_ = false, scanned_ = false;
    std::string signature_;
    std::uint64_t lastCheck_ = 0;
    std::map<std::pair<std::string, std::string>, std::string> classCache_;
};

}  // namespace remotewm::agent
