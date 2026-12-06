#include "platform/wayland_capture.h"

#include <wayland-client.h>

#include <cstring>

#include "keyboard-shortcuts-inhibit-unstable-v1-client-protocol.h"
#include "pointer-constraints-unstable-v1-client-protocol.h"
#include "relative-pointer-unstable-v1-client-protocol.h"

namespace remotewm::shell::platform {
namespace {

void registryGlobal(void* data, wl_registry* registry, std::uint32_t name, const char* interface,
                    std::uint32_t version) {
    static_cast<WaylandCapture*>(data)->handleGlobal(registry, name, interface, version);
}
void registryGlobalRemove(void*, wl_registry*, std::uint32_t) {}
const wl_registry_listener kRegistryListener = {registryGlobal, registryGlobalRemove};

void inhibitorActive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
    static_cast<WaylandCapture*>(data)->handleInhibitActive(true);
}
void inhibitorInactive(void* data, zwp_keyboard_shortcuts_inhibitor_v1*) {
    static_cast<WaylandCapture*>(data)->handleInhibitActive(false);
}
const zwp_keyboard_shortcuts_inhibitor_v1_listener kInhibitorListener = {inhibitorActive, inhibitorInactive};

void pointerLocked(void* data, zwp_locked_pointer_v1*) {
    static_cast<WaylandCapture*>(data)->handleLocked(true);
}
void pointerUnlocked(void* data, zwp_locked_pointer_v1*) {
    static_cast<WaylandCapture*>(data)->handleLocked(false);
}
const zwp_locked_pointer_v1_listener kLockedListener = {pointerLocked, pointerUnlocked};

void pointerConfined(void* data, zwp_confined_pointer_v1*) {
    static_cast<WaylandCapture*>(data)->handleLocked(true);
}
void pointerUnconfined(void* data, zwp_confined_pointer_v1*) {
    static_cast<WaylandCapture*>(data)->handleLocked(false);
}
const zwp_confined_pointer_v1_listener kConfinedListener = {pointerConfined, pointerUnconfined};

void relativeMotion(void* data, zwp_relative_pointer_v1*, std::uint32_t utimeHi, std::uint32_t utimeLo, wl_fixed_t dx,
                    wl_fixed_t dy, wl_fixed_t dxRaw, wl_fixed_t dyRaw) {
    static_cast<WaylandCapture*>(data)->handleRelative(wl_fixed_to_double(dx), wl_fixed_to_double(dy),
                                                       wl_fixed_to_double(dxRaw), wl_fixed_to_double(dyRaw),
                                                       (static_cast<std::uint64_t>(utimeHi) << 32) | utimeLo);
}
const zwp_relative_pointer_v1_listener kRelativeListener = {relativeMotion};

}  // namespace

WaylandCapture::WaylandCapture(wl_display* display) : display_(display) {
    if (!display_)
        return;
    // A private queue for the registry: the round trip below must not dispatch (or wait behind) the owner's
    // default queue, which another thread may be reading and the owner dispatches itself.
    queue_ = wl_display_create_queue(display_);
    auto* wrapper = static_cast<wl_display*>(wl_proxy_create_wrapper(display_));
    if (!queue_ || !wrapper) {
        if (wrapper)
            wl_proxy_wrapper_destroy(wrapper);
        return;
    }
    wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(wrapper), queue_);
    registry_ = wl_display_get_registry(wrapper);
    wl_proxy_wrapper_destroy(wrapper);
    if (!registry_)
        return;
    wl_registry_add_listener(registry_, &kRegistryListener, this);
    wl_display_roundtrip_queue(display_, queue_);
    // The managers have no events; the objects created from them must be dispatched with the owner's default
    // queue, so move the managers there before anything is created from them.
    if (inhibitManager_)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(inhibitManager_), nullptr);
    if (constraints_)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(constraints_), nullptr);
    if (relativeManager_)
        wl_proxy_set_queue(reinterpret_cast<wl_proxy*>(relativeManager_), nullptr);
}

WaylandCapture::~WaylandCapture() {
    onStateChanged = nullptr;
    onLockRevoked = nullptr;
    onRelativeMotion = nullptr;
    releaseShortcuts();
    destroyLock();
    if (inhibitManager_)
        zwp_keyboard_shortcuts_inhibit_manager_v1_destroy(inhibitManager_);
    if (constraints_)
        zwp_pointer_constraints_v1_destroy(constraints_);
    if (relativeManager_)
        zwp_relative_pointer_manager_v1_destroy(relativeManager_);
    if (registry_)
        wl_registry_destroy(registry_);
    if (queue_)
        wl_event_queue_destroy(queue_);
    if (display_)
        wl_display_flush(display_);
}

void WaylandCapture::handleGlobal(wl_registry* registry, std::uint32_t name, const char* interface, std::uint32_t) {
    if (!inhibitManager_ && std::strcmp(interface, zwp_keyboard_shortcuts_inhibit_manager_v1_interface.name) == 0)
        inhibitManager_ = static_cast<zwp_keyboard_shortcuts_inhibit_manager_v1*>(
            wl_registry_bind(registry, name, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1));
    else if (!constraints_ && std::strcmp(interface, zwp_pointer_constraints_v1_interface.name) == 0)
        constraints_ = static_cast<zwp_pointer_constraints_v1*>(
            wl_registry_bind(registry, name, &zwp_pointer_constraints_v1_interface, 1));
    else if (!relativeManager_ && std::strcmp(interface, zwp_relative_pointer_manager_v1_interface.name) == 0)
        relativeManager_ = static_cast<zwp_relative_pointer_manager_v1*>(
            wl_registry_bind(registry, name, &zwp_relative_pointer_manager_v1_interface, 1));
}

void WaylandCapture::changed() {
    if (onStateChanged)
        onStateChanged();
}

// ---------------- keyboard shortcuts inhibit ----------------

Status WaylandCapture::inhibitShortcuts(wl_surface* surface, wl_seat* seat) {
    if (!inhibitManager_)
        return fail(ErrorCode::Unsupported,
                    "the compositor does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1");
    if (!surface || !seat)
        return fail(ErrorCode::Unavailable, "no Wayland surface or seat to inhibit shortcuts for");
    if (inhibitor_ && surface == inhibitSurface_ && seat == inhibitSeat_)
        return {};
    releaseShortcuts();  // a second inhibitor for the same surface and seat is a protocol error
    inhibitor_ = zwp_keyboard_shortcuts_inhibit_manager_v1_inhibit_shortcuts(inhibitManager_, surface, seat);
    if (!inhibitor_)
        return fail(ErrorCode::Unavailable, "could not create the shortcuts inhibitor");
    zwp_keyboard_shortcuts_inhibitor_v1_add_listener(inhibitor_, &kInhibitorListener, this);
    inhibitSurface_ = surface;
    inhibitSeat_ = seat;
    inhibitPhase_ = Phase::Requested;
    wl_display_flush(display_);
    changed();
    return {};
}

void WaylandCapture::releaseShortcuts() {
    if (!inhibitor_)
        return;
    zwp_keyboard_shortcuts_inhibitor_v1_destroy(inhibitor_);
    inhibitor_ = nullptr;
    inhibitSurface_ = nullptr;
    inhibitSeat_ = nullptr;
    inhibitPhase_ = Phase::Off;
    wl_display_flush(display_);
    changed();
}

void WaylandCapture::handleInhibitActive(bool active) {
    if (!inhibitor_)
        return;
    const Phase next = active ? Phase::Active : Phase::Requested;
    if (next == inhibitPhase_)
        return;
    inhibitPhase_ = next;
    changed();
}

// ---------------- pointer lock + relative motion ----------------

Status WaylandCapture::lockPointer(wl_surface* surface, wl_pointer* pointer, bool relative) {
    if (!constraints_)
        return fail(ErrorCode::Unsupported, "the compositor does not advertise zwp_pointer_constraints_v1");
    if (relative && !relativeManager_)
        return fail(ErrorCode::Unsupported, "the compositor does not advertise zwp_relative_pointer_manager_v1");
    if (!surface || !pointer)
        return fail(ErrorCode::Unavailable, "no Wayland surface or pointer to lock");
    if ((locked_ || confined_) && surface == lockSurface_ && pointer == lockPointer_ &&
        relative == (locked_ != nullptr))
        return {};
    destroyLock();  // a surface may carry only one constraint per pointer
    if (relative) {
        locked_ = zwp_pointer_constraints_v1_lock_pointer(constraints_, surface, pointer, nullptr,
                                                          ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        if (!locked_)
            return fail(ErrorCode::Unavailable, "could not create the pointer lock");
        zwp_locked_pointer_v1_add_listener(locked_, &kLockedListener, this);
        relative_ = zwp_relative_pointer_manager_v1_get_relative_pointer(relativeManager_, pointer);
        if (!relative_) {
            destroyLock();
            return fail(ErrorCode::Unavailable, "could not create the relative pointer");
        }
        zwp_relative_pointer_v1_add_listener(relative_, &kRelativeListener, this);
    } else {
        confined_ = zwp_pointer_constraints_v1_confine_pointer(constraints_, surface, pointer, nullptr,
                                                               ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_ONESHOT);
        if (!confined_)
            return fail(ErrorCode::Unavailable, "could not create the pointer confinement");
        zwp_confined_pointer_v1_add_listener(confined_, &kConfinedListener, this);
    }
    lockSurface_ = surface;
    lockPointer_ = pointer;
    lockPhase_ = Phase::Requested;
    wl_display_flush(display_);
    changed();
    return {};
}

void WaylandCapture::destroyLock() {
    if (relative_) {
        zwp_relative_pointer_v1_destroy(relative_);
        relative_ = nullptr;
    }
    if (locked_) {
        zwp_locked_pointer_v1_destroy(locked_);
        locked_ = nullptr;
    }
    if (confined_) {
        zwp_confined_pointer_v1_destroy(confined_);
        confined_ = nullptr;
    }
    lockSurface_ = nullptr;
    lockPointer_ = nullptr;
    lockPhase_ = Phase::Off;
    if (display_)
        wl_display_flush(display_);
}

void WaylandCapture::unlockPointer() {
    if (!locked_ && !confined_ && !relative_)
        return;
    destroyLock();
    changed();
}

void WaylandCapture::handleLocked(bool locked) {
    if (!locked_ && !confined_)
        return;
    if (locked) {
        if (lockPhase_ == Phase::Active)
            return;
        lockPhase_ = Phase::Active;
        changed();
        return;
    }
    // One-shot lifetime: after `unlocked` the object is defunct. The lock is over.
    destroyLock();
    changed();
    if (onLockRevoked)
        onLockRevoked();
}

void WaylandCapture::handleRelative(double dx, double dy, double dxRaw, double dyRaw, std::uint64_t timeUs) {
    // Relative motion is only meaningful to the owner while its lock is in effect.
    if (!relative_ || lockPhase_ != Phase::Active)
        return;
    if (onRelativeMotion)
        onRelativeMotion(dx, dy, dxRaw, dyRaw, timeUs);
}

void WaylandCapture::surfaceGone(wl_surface* surface) {
    if (!surface)
        return;
    if (surface == inhibitSurface_)
        releaseShortcuts();
    if (surface == lockSurface_)
        unlockPointer();
}

void WaylandCapture::pointerGone(wl_pointer* pointer) {
    if (pointer && pointer == lockPointer_)
        unlockPointer();
}

}  // namespace remotewm::shell::platform
