// Per-window input injection for remotewm-seamless-agent (ADR 0009) via the XTEST extension.
// XTEST events go wherever the X server would send real input, so before a click or a key press the target
// window is raised / focused through the window manager and the result is verified; a key press is NOT
// injected when focus could not be confirmed (it would be typed into another window).
//
// Keys. The controller sends keysyms ("the user produced this character / pressed this key"). For every
// key-down the agent finds a keycode + shift level (levels 1-4: plain, Shift, AltGr, AltGr+Shift) in the
// server's CURRENT keymap and makes the modifier state fit around the press:
//   - Shift / AltGr that the level needs and that is not down is pressed for the duration of the key;
//   - Shift / AltGr that is down (the controller forwarded the user's modifier key) but would produce another
//     character is released for the duration of the key and pressed again afterwards (layout differences);
//   - Caps Lock / Num Lock state of the server is taken into account;
//   - a keysym the keymap does not have is bound to a spare keycode, which is restored once it has been idle.
// A key whose modifiers had to be synthesized is tapped (press + release at once) so that server-side
// auto-repeat can never repeat it with the wrong modifiers. Modifier keys the controller sends explicitly are
// plain key presses and stay down until their release, a focus change, or the controller's disconnect.
//
// Several clients (protocol v3: every input-capable v3 controller, plus the v2 input owner) inject through
// this one object into the one X session, strictly one request at a time. `client` identifies the sender:
//   - keys held down belong to the client that pressed them. When another client presses a key or a button,
//     everything the previous client still holds is released first (ordinary keys, then modifiers), so one
//     client's Shift/Ctrl can never modify another client's input; the previous client's later key-ups are
//     ignored;
//   - while a client holds a pointer button, other clients' moves and wheel steps are refused ("pointer_busy");
//     another client's button-down releases the held buttons and takes the pointer over.
// Nothing in here logs key contents.
#pragma once
#include <functional>
#include <string>
#include <vector>

#include "remotewm/seamless/protocol.h"
#include "x11.h"

namespace remotewm::agent {

class Input {
public:
    explicit Input(X& x);
    bool available() const noexcept { return available_; }

    // Both return an error token ("" = injected). Coordinates are window-local client-area pixels.
    std::string pointer(int client, const seamless::RemoteWindow& w, const seamless::PointerInput& in, int desktopW,
                        int desktopH);
    std::string key(int client, const seamless::RemoteWindow& w, const seamless::KeyInput& in);
    // A client disconnected: whatever it still holds down is released.
    void clientGone(int client);

    void mappingChanged() noexcept { mapStale_ = true; }
    // Releases every key and button this agent still holds down; with `restoreMapping` also removes the
    // temporary key mappings (controller gone / agent exiting).
    void releaseAll(bool restoreMapping = true);
    // Releases the pointer buttons the agent holds down (protocol v4 drag-out: ends the remote drag over the
    // agent's drop window), whoever pressed them.
    void releaseHeldButtons();
    // The window the held keys were typed into is no longer the active window: release them (never leave a
    // modifier stuck in whatever got the focus).
    void focusCheck();
    // Housekeeping from the main loop: restores spare keycodes that have been idle. timeoutMs: -1 = nothing due.
    void idle(std::uint64_t now);
    int timeoutMs(std::uint64_t now) const;

private:
    struct KeyRef {
        xcb_keycode_t code = 0;
        bool shift = false, level3 = false;  // modifiers the symbol's level needs
        bool shiftMatters = false;           // the other shift level carries a different symbol
        bool alpha = false;                  // lower/upper letter pair: Caps Lock inverts Shift
        bool keypad = false;                 // keypad key: Num Lock inverts Shift
        bool spare = false;                  // one of our temporary keycodes (same symbol on every level)
    };
    struct Press {
        std::uint32_t keysym = 0, id = 0;
        xcb_keycode_t code = 0;
    };  // code 0: tapped, nothing held
    struct Spare {
        xcb_keycode_t code = 0;
        std::uint32_t keysym = 0;
        std::uint64_t lastUsed = 0;
    };

    void loadMapping();
    xcb_keysym_t symAt(std::size_t codeIndex, std::size_t column) const;
    bool lookup(std::uint32_t keysym, KeyRef& out);
    bool mapSpare(std::uint32_t keysym, KeyRef& out);
    Spare* spareFor(xcb_keycode_t code);
    void restoreSpares();
    xcb_keycode_t plainKeycode(std::uint32_t keysym);
    bool codeDown(xcb_keycode_t code) const;
    bool keysymDown(std::uint32_t a, std::uint32_t b) const;
    void releaseCode(xcb_keycode_t code);
    void releaseKeys();
    void keyUp(const seamless::KeyInput& in);
    void takeKeyboard(int client);
    void releaseButtons();
    std::uint16_t serverModifiers();
    void sync();
    void fake(std::uint8_t type, std::uint8_t detail, std::int16_t x = 0, std::int16_t y = 0);
    bool waitUntil(int timeoutMs, const std::function<bool()>& pred);

    X& x_;
    bool available_ = false, mapStale_ = true;
    xcb_keycode_t minCode_ = 8, maxCode_ = 255;
    std::uint8_t perCode_ = 0;
    std::vector<xcb_keysym_t> syms_;
    xcb_keycode_t level3Code_ = 0;  // keycode of ISO_Level3_Shift when it is bound to a modifier
    std::uint16_t numLockMask_ = 0;
    bool lockIsCaps_ = false;
    std::vector<Spare> spares_;
    std::vector<Press> pressed_;
    xcb_window_t keyTarget_ = 0;  // window the held keys belong to
    bool keyTargetManaged_ = false;
    std::uint32_t pressedButtons_ = 0;  // bit n = button n is down
    int keyClient_ = 0;                 // client the held keys belong to
    int buttonClient_ = 0;              // client the held buttons belong to
};

}  // namespace remotewm::agent
