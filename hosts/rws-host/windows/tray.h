// Notification-area icon of rws-host: the local user always sees whether an RWS controller is connected.
//   - icon: grey-blue while idle, orange with a dot while one or more controllers are connected;
//   - tooltip: "RWS Host - N controller(s) connected: names";
//   - a notification (balloon / toast) whenever a controller connects;
//   - menu: status line, "Show enrolment code..." (creates a one-time code for health + seamless),
//     "Open log folder", "Quit RWS Host".
#pragma once
#include "win_util.h"

#include <functional>
#include <string>
#include <vector>

namespace rws::host::win {

class Tray {
public:
    Tray(std::function<void()> onQuit, std::function<std::string()> onEnrol);
    ~Tray();
    bool create();
    void setControllers(const std::vector<std::string>& names);

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void update(bool notify, const std::string& newcomer);
    void showMenu();
    HICON makeIcon(bool active);

    std::function<void()> onQuit_;
    std::function<std::string()> onEnrol_;
    HWND hwnd_ = nullptr;
    HICON idle_ = nullptr, active_ = nullptr;
    UINT taskbarCreated_ = 0;
    bool added_ = false;
    std::vector<std::string> names_;
};

}  // namespace rws::host::win
