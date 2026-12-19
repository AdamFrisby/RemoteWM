// What the local user of a Mac running remotewm-host sees (input injection must never be invisible; same rules as the
// Windows tray + banner):
//   - a menu bar status item: "RemoteWM" (idle) / "RemoteWM ●" in orange while controllers are connected; menu with the
//     status, the connected controller names, "Show Enrolment Code…", "Permissions…", "Open Log Folder",
//     "Quit RemoteWM Host";
//   - an always-visible indicator while any controller is connected: a small borderless, click-through panel at
//     the top centre of the main display, on every Space and over full-screen apps ("RemoteWM: laptop is connected and
//     can see and control this Mac"). It is excluded from screen capture (NSWindowSharingNone), so controllers do
//     not see it in their streams;
//   - a notification (UNUserNotificationCenter) whenever a controller connects. Focus modes may silence it; the
//     indicator cannot be silenced;
//   - the permissions window (first run, and whenever Screen Recording or Accessibility is missing): explains
//     both, shows their state live, buttons to request them / open System Settings, and "Restart RemoteWM Host".
// Everything runs on the main (engine) thread.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "host_model.h"

namespace remotewm::host::mac {

class StatusUi {
public:
    struct Callbacks {
        std::function<void()> quit;
        std::function<void()> restart;
        std::function<void()> refresh;
        std::function<bool()> audioAllowed;
        std::function<void(bool)> setAudioAllowed;
        std::function<std::string()> enrolText;  // a fresh one-time code, formatted for display
        std::function<std::string()> logFolder;
    };
    explicit StatusUi(Callbacks cb);
    ~StatusUi();
    void create(Permissions startup);
    void setControllers(const std::vector<std::string>& names);
    void showPermissions();
    // Called periodically with the current TCC state (updates the permissions window and the menu).
    void permissionsChanged(const Permissions& now, const Permissions& atStart);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace remotewm::host::mac
