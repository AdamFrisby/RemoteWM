// Wayland capture core (no Qt): keyboard-shortcuts-inhibit-unstable-v1, pointer-constraints-unstable-v1 (lock, confine)
// and relative-pointer-unstable-v1 on caller-owned wl_display / wl_surface / wl_seat / wl_pointer handles. All calls
// and all callbacks happen on the thread that dispatches the display's default queue.
#pragma once
#include <cstdint>
#include <functional>
#include <string>

#include "remotewm/base/result.h"

struct wl_display;
struct wl_event_queue;
struct wl_pointer;
struct wl_registry;
struct wl_seat;
struct wl_surface;
struct zwp_confined_pointer_v1;
struct zwp_keyboard_shortcuts_inhibit_manager_v1;
struct zwp_keyboard_shortcuts_inhibitor_v1;
struct zwp_locked_pointer_v1;
struct zwp_pointer_constraints_v1;
struct zwp_relative_pointer_manager_v1;
struct zwp_relative_pointer_v1;

namespace remotewm::shell::platform {

class WaylandCapture {
public:
    enum class Phase : std::uint8_t { Off, Requested, Active };

    // Binds the three globals the compositor advertises. Blocks for one round trip on a private event queue, so
    // it is safe while another thread reads the connection (Qt's Wayland event thread).
    explicit WaylandCapture(wl_display* display);
    ~WaylandCapture();
    WaylandCapture(const WaylandCapture&) = delete;
    WaylandCapture& operator=(const WaylandCapture&) = delete;

    wl_display* display() const { return display_; }
    bool hasShortcutsInhibit() const { return inhibitManager_ != nullptr; }
    bool hasPointerConstraints() const { return constraints_ != nullptr; }
    bool hasRelativePointer() const { return relativeManager_ != nullptr; }

    // One inhibitor per surface and seat (the protocol forbids a second). Idempotent for the same pair; a
    // different surface replaces the previous inhibitor. Requested until the compositor sends `active`.
    Status inhibitShortcuts(wl_surface* surface, wl_seat* seat);
    void releaseShortcuts();
    Phase shortcutsPhase() const { return inhibitPhase_; }
    wl_surface* inhibitedSurface() const { return inhibitSurface_; }

    // Pointer capture, one-shot lifetime: when the compositor ends it (its own escape, focus loss) the capture is
    // over and onLockRevoked fires; it is never silently re-established.
    //  - relative = true: lock_pointer (the pointer stops moving) + relative motion events. Fails with Unsupported
    //    if relative-pointer is missing; nothing is locked then.
    //  - relative = false: confine_pointer to the surface; absolute motion continues as usual.
    Status lockPointer(wl_surface* surface, wl_pointer* pointer, bool relative);
    void unlockPointer();
    Phase lockPhase() const { return lockPhase_; }
    bool relativeMotion() const { return relative_ != nullptr; }
    bool confined() const { return confined_ != nullptr; }
    wl_surface* lockedSurface() const { return lockSurface_; }

    // The surface is about to be destroyed by its owner: drop everything attached to it (no revoke callback).
    void surfaceGone(wl_surface* surface);
    // The pointer object is about to be released by its owner.
    void pointerGone(wl_pointer* pointer);

    std::function<void()> onStateChanged;
    std::function<void()> onLockRevoked;
    // dx/dy: accelerated; dxRaw/dyRaw: unaccelerated device deltas; time in microseconds.
    std::function<void(double dx, double dy, double dxRaw, double dyRaw, std::uint64_t timeUs)> onRelativeMotion;

    // Listener entry points (public only for the C listener tables).
    void handleInhibitActive(bool active);
    void handleLocked(bool locked);
    void handleRelative(double dx, double dy, double dxRaw, double dyRaw, std::uint64_t timeUs);
    void handleGlobal(wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t version);

private:
    void destroyLock();
    void changed();

    wl_display* display_ = nullptr;
    wl_event_queue* queue_ = nullptr;
    wl_registry* registry_ = nullptr;
    zwp_keyboard_shortcuts_inhibit_manager_v1* inhibitManager_ = nullptr;
    zwp_pointer_constraints_v1* constraints_ = nullptr;
    zwp_relative_pointer_manager_v1* relativeManager_ = nullptr;

    zwp_keyboard_shortcuts_inhibitor_v1* inhibitor_ = nullptr;
    wl_surface* inhibitSurface_ = nullptr;
    wl_seat* inhibitSeat_ = nullptr;
    Phase inhibitPhase_ = Phase::Off;

    zwp_locked_pointer_v1* locked_ = nullptr;
    zwp_confined_pointer_v1* confined_ = nullptr;
    zwp_relative_pointer_v1* relative_ = nullptr;
    wl_surface* lockSurface_ = nullptr;
    wl_pointer* lockPointer_ = nullptr;
    Phase lockPhase_ = Phase::Off;
};

}  // namespace remotewm::shell::platform
