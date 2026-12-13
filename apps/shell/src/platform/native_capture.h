// Native capture backend behind QtInputPlatformAdapter (design §12.11, §13.4, §28.1): host-shortcut inhibition and
// pointer lock through the platform's own protocol where Qt offers no API for it. Implementations are optional
// components; the factory returns nullptr when one is not compiled in or does not apply to the running platform.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "remotewm/base/result.h"

class QWindow;

namespace remotewm::shell::platform {

// Off: not requested. Requested: asked for, the compositor has not (or no longer) put it into effect.
// Active: the compositor confirmed it is in effect right now.
enum class CapturePhase : std::uint8_t { Off, Requested, Active };
const char* toString(CapturePhase) noexcept;

struct NativeCaptureState {
    // What the compositor advertises. A false flag always comes with the reason.
    bool shortcutsInhibitAvailable = false;
    bool pointerLockAvailable = false;
    bool relativePointerAvailable = false;
    std::string shortcutsInhibitReason, pointerLockReason, relativePointerReason;
    // What is in effect.
    CapturePhase shortcutsInhibit = CapturePhase::Off;
    CapturePhase pointerLock = CapturePhase::Off;
    bool relativeMotion = false;  // relative motion events are subscribed for the current lock
    bool operator==(const NativeCaptureState&) const = default;
};

class NativeCaptureBackend {
public:
    virtual ~NativeCaptureBackend() = default;
    virtual std::string name() const = 0;
    // Window whose surface owns keyboard and pointer. Requests in effect move with it; nullptr drops them.
    virtual void setWindow(QWindow* window) = 0;
    // Success means the request was made (or withdrawn). Whether the compositor honours it is reported through
    // state() and onStateChanged; it can be granted later, suspended and resumed at any time.
    // Only Windows can exempt Alt+Tab independently of the other system shortcuts.
    virtual void setHostAltTab(bool) {}
    virtual Status setShortcutsInhibited(bool inhibited) = 0;
    virtual Status setPointerLocked(bool locked, bool relative) = 0;
    virtual NativeCaptureState state() const = 0;

    std::function<void()> onStateChanged;
    // The compositor ended an active pointer lock on its own (its escape gesture, focus change, window closed).
    // The lock is gone when this is called; the owner must leave its captured mode.
    std::function<void()> onPointerLockRevoked;
    // Relative motion while locked, in device pixels (unaccelerated when the compositor provides it).
    std::function<void(double dx, double dy)> onRelativeMotion;
};

bool waylandCaptureCompiledIn() noexcept;
// nullptr unless this build has the Wayland component and the application runs on a Wayland platform.
std::unique_ptr<NativeCaptureBackend> createWaylandCaptureBackend();
#ifdef _WIN32
// Low-level keyboard hook + ClipCursor / Raw Input (ADR 0016); nullptr unless Qt runs on its "windows" platform.
std::unique_ptr<NativeCaptureBackend> createWindowsCaptureBackend();
#endif

}  // namespace remotewm::shell::platform
