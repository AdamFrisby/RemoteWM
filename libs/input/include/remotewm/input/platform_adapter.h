// Platform input adapter interface (design §12.11, §28.1). Real Qt/Wayland/Win32/macOS wiring lives in the shell.
#pragma once
#include <string>
#include <vector>

#include "remotewm/base/result.h"
#include "remotewm/input/leader.h"

namespace remotewm::input {

enum class ShortcutMode : std::uint8_t { Shell, FullscreenApplication, WindowedApplication };  // §12.11

struct PlatformInputCapabilities {
    ShortcutMode mode = ShortcutMode::WindowedApplication;
    bool globalShortcuts = false;                // can register global shortcuts (XDG GlobalShortcuts portal, hotkeys)
    bool systemShortcutInhibit = false;          // can inhibit compositor/WM shortcuts while focused
    bool keyboardGrab = false;                   // full keyboard ownership (shell mode / Cage)
    bool inputCapture = false;                   // pointer capture / relative motion (Input Capture portal, raw input)
    bool physicalScancodes = false;              // delivers layout-independent scancodes
    bool guaranteedEscapeChord = false;          // <Leader> Esc cannot be intercepted by the host OS
    std::vector<std::string> reservedShortcuts;  // host-reserved combos to disclose (§12.1 application mode)
};

class IInputPlatformAdapter {
public:
    virtual ~IInputPlatformAdapter() = default;
    virtual PlatformInputCapabilities capabilities() const = 0;
    virtual Status registerGlobalShortcut(const std::string& commandId, KeyChord chord) = 0;
    virtual Status unregisterGlobalShortcut(const std::string& commandId) = 0;
    virtual Status setSystemShortcutsInhibited(bool inhibited) = 0;
    virtual Status setPointerCaptured(bool captured, bool relative) = 0;
};

// Reports no capabilities; every request fails with ErrorCode::Unsupported (never fakes success).
class NullInputPlatformAdapter final : public IInputPlatformAdapter {
public:
    PlatformInputCapabilities capabilities() const override;
    Status registerGlobalShortcut(const std::string&, KeyChord) override;
    Status unregisterGlobalShortcut(const std::string&) override;
    Status setSystemShortcutsInhibited(bool) override;
    Status setPointerCaptured(bool, bool) override;
};

}  // namespace remotewm::input
