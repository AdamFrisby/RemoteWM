// Per-window input injection for rws-seamless-agent (ADR 0009) via the XTEST extension.
// XTEST events go wherever the X server would send real input, so before a click or a key press the target
// window is raised / focused through the window manager and the result is verified; a key press is NOT
// injected when focus could not be confirmed (it would be typed into another window).
// Nothing in here logs key contents.
#pragma once
#include <functional>
#include <map>
#include <string>
#include <vector>

#include "rws/seamless/protocol.h"
#include "x11.h"

namespace rws::agent {

class Input {
public:
    explicit Input(X& x);
    bool available() const noexcept { return available_; }

    // Both return an error token ("" = injected). Coordinates are window-local client-area pixels.
    std::string pointer(const seamless::RemoteWindow& w, const seamless::PointerInput& in, int desktopW, int desktopH);
    std::string key(const seamless::RemoteWindow& w, const seamless::KeyInput& in);

    void mappingChanged() noexcept { mapStale_ = true; }
    // Releases every key and button this agent still holds down and removes its temporary key mapping.
    void releaseAll();

private:
    struct KeyRef { xcb_keycode_t code = 0; bool shift = false; };
    void loadMapping();
    bool lookup(std::uint32_t keysym, KeyRef& out);
    bool mapSpare(std::uint32_t keysym, KeyRef& out);
    xcb_keycode_t modifierKeycode(std::uint32_t modBit);
    bool modifierHeld(std::uint32_t modBit) const;
    void fake(std::uint8_t type, std::uint8_t detail, std::int16_t x = 0, std::int16_t y = 0);
    bool waitUntil(int timeoutMs, const std::function<bool()>& pred);

    X& x_;
    bool available_ = false, mapStale_ = true;
    xcb_keycode_t minCode_ = 8, maxCode_ = 255;
    std::uint8_t perCode_ = 0;
    std::vector<xcb_keysym_t> syms_;
    xcb_keycode_t spare_ = 0;
    bool spareMapped_ = false;
    std::map<std::uint32_t, xcb_keycode_t> pressedKeys_;  // keysym -> keycode we pressed for it
    std::uint32_t pressedButtons_ = 0;                    // bit n = button n is down
};

}  // namespace rws::agent
