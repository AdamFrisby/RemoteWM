// Notification-area icon of remotewm-host: the local user always sees whether a RemoteWM controller is connected.
//   - icon: grey-blue while idle, orange with a dot while one or more controllers are connected;
//   - tooltip: "RemoteWM Host - N controller(s) connected: names";
//   - a notification (balloon / toast) whenever a controller connects;
//   - menu: status line, "Show enrolment code..." (creates a one-time code for health + seamless),
//     "Open log folder", "Quit RemoteWM Host";
//   - an on-screen indicator while controllers are connected: a small always-on-top, click-through banner at the
//     top of the primary monitor ("RemoteWM: laptop is connected and can see and control this desktop"). Notifications
//     can be silenced (Do not disturb, new tray icons are hidden in the overflow); the banner cannot.
#pragma once
#include "win_util.h"

#include <functional>
#include <memory>
#include <string_view>
#include <string>
#include <vector>

namespace remotewm::host::win {

class MicrophoneSink;

class Tray {
public:
    Tray(std::function<void()> onQuit, std::function<std::string()> onEnrol);
    ~Tray();
    bool create();
    HWND clipboardOwner() const { return hwnd_; }
    std::uint8_t sharing() const { return sharing_; }
    void receiveMicrophone(std::string_view samples);
    void setDiscoveryPort(std::uint16_t port) { discoveryPort_ = port; }
    void setControllers(const std::vector<std::string>& names);

private:
    static LRESULT CALLBACK wndProc(HWND, UINT, WPARAM, LPARAM);
    static LRESULT CALLBACK bannerProc(HWND, UINT, WPARAM, LPARAM);
    void updateBanner();
    LRESULT handle(UINT msg, WPARAM wp, LPARAM lp);
    void update(bool notify, const std::string& newcomer);
    void showMenu();
    HICON makeIcon(bool active);

    std::function<void()> onQuit_;
    std::function<std::string()> onEnrol_;
    std::unique_ptr<MicrophoneSink> microphone_;
    std::uint16_t discoveryPort_ = 0;
    ULONGLONG advertiseUntil_ = 0;
    std::uint8_t sharing_ = 0;
    HWND hwnd_ = nullptr;
    HWND banner_ = nullptr;
    std::wstring bannerText_;
    HICON idle_ = nullptr, active_ = nullptr;
    UINT taskbarCreated_ = 0;
    bool added_ = false;
    std::vector<std::string> names_;
};

}  // namespace remotewm::host::win
