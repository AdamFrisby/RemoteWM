#include "mock_compositor.h"

#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>
#include <wayland-server.h>

#include <algorithm>
#include <future>
#include <stdexcept>

#include "keyboard-shortcuts-inhibit-unstable-v1-server-protocol.h"
#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "relative-pointer-unstable-v1-server-protocol.h"

namespace remotewm::shell::test {
namespace {

using State = MockCompositor::State;

State* stateOf(wl_resource* r) {
    return static_cast<State*>(wl_resource_get_user_data(r));
}
void destroyResource(wl_client*, wl_resource* r) {
    wl_resource_destroy(r);
}
template <typename T>
void eraseValue(std::vector<T>& v, const T& x) {
    v.erase(std::remove(v.begin(), v.end(), x), v.end());
}
template <typename V>
void eraseFirst(V& v, wl_resource* key) {
    v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& p) { return p.first == key; }), v.end());
}
template <typename V>
bool hasSecond(const V& v, wl_resource* value) {
    return std::any_of(v.begin(), v.end(), [&](const auto& p) { return p.second == value; });
}

// ---- wl_compositor / wl_surface ----
const struct wl_surface_interface kSurfaceImpl = {destroyResource, nullptr, nullptr, nullptr, nullptr, nullptr,
                                                  nullptr,         nullptr, nullptr, nullptr, nullptr};
void createSurface(wl_client* client, wl_resource* resource, std::uint32_t id) {
    wl_resource* s = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(resource), id);
    wl_resource_set_implementation(s, &kSurfaceImpl, wl_resource_get_user_data(resource), nullptr);
}
const struct wl_compositor_interface kCompositorImpl = {createSurface, nullptr};
void bindCompositor(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_compositor_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(r, &kCompositorImpl, data, nullptr);
}

// ---- wl_seat / wl_pointer ----
const struct wl_pointer_interface kPointerImpl = {nullptr, destroyResource};
void seatGetPointer(wl_client* client, wl_resource* resource, std::uint32_t id) {
    wl_resource* p = wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), id);
    wl_resource_set_implementation(p, &kPointerImpl, wl_resource_get_user_data(resource), nullptr);
}
const struct wl_seat_interface kSeatImpl = {seatGetPointer, nullptr, nullptr, destroyResource};
void bindSeat(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
    wl_resource* r = wl_resource_create(client, &wl_seat_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(r, &kSeatImpl, data, nullptr);
    wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);
}

// ---- keyboard shortcuts inhibit ----
const struct zwp_keyboard_shortcuts_inhibitor_v1_interface kInhibitorImpl = {destroyResource};
void inhibitorDestroyed(wl_resource* r) {
    State* s = stateOf(r);
    eraseValue(s->inhibitors, r);
    eraseFirst(s->inhibited, r);
    --s->counters.inhibitorsAlive;
}
void inhibitShortcuts(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surface, wl_resource*) {
    State* s = stateOf(resource);
    if (hasSecond(s->inhibited, surface)) {
        ++s->counters.protocolErrors;
        wl_resource_post_error(resource, ZWP_KEYBOARD_SHORTCUTS_INHIBIT_MANAGER_V1_ERROR_ALREADY_INHIBITED,
                               "shortcuts already inhibited for this surface");
        return;
    }
    wl_resource* r = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibitor_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kInhibitorImpl, s, inhibitorDestroyed);
    s->inhibitors.push_back(r);
    s->inhibited.emplace_back(r, surface);
    ++s->counters.inhibitorsCreated;
    ++s->counters.inhibitorsAlive;
}
const struct zwp_keyboard_shortcuts_inhibit_manager_v1_interface kInhibitManagerImpl = {destroyResource,
                                                                                        inhibitShortcuts};
void bindInhibitManager(wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
    wl_resource* r = wl_resource_create(client, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kInhibitManagerImpl, data, nullptr);
}

// ---- pointer constraints ----
void noSetCursorPositionHint(wl_client*, wl_resource*, wl_fixed_t, wl_fixed_t) {}
void noSetRegion(wl_client*, wl_resource*, wl_resource*) {}
const struct zwp_locked_pointer_v1_interface kLockedImpl = {destroyResource, noSetCursorPositionHint, noSetRegion};
const struct zwp_confined_pointer_v1_interface kConfinedImpl = {destroyResource, noSetRegion};
void lockDestroyed(wl_resource* r) {
    State* s = stateOf(r);
    eraseValue(s->locks, r);
    eraseFirst(s->constrained, r);
    --s->counters.locksAlive;
}
void confineDestroyed(wl_resource* r) {
    State* s = stateOf(r);
    eraseValue(s->confines, r);
    eraseFirst(s->constrained, r);
    --s->counters.confinesAlive;
}
bool refuseSecondConstraint(State* s, wl_resource* resource, wl_resource* surface) {
    if (!hasSecond(s->constrained, surface))
        return false;
    ++s->counters.protocolErrors;
    wl_resource_post_error(resource, ZWP_POINTER_CONSTRAINTS_V1_ERROR_ALREADY_CONSTRAINED,
                           "the surface already has a pointer constraint");
    return true;
}
void lockPointer(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surface, wl_resource*,
                 wl_resource*, std::uint32_t lifetime) {
    State* s = stateOf(resource);
    if (refuseSecondConstraint(s, resource, surface))
        return;
    wl_resource* r = wl_resource_create(client, &zwp_locked_pointer_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kLockedImpl, s, lockDestroyed);
    s->locks.push_back(r);
    s->constrained.emplace_back(r, surface);
    s->counters.lastLifetime = lifetime;
    ++s->counters.locksCreated;
    ++s->counters.locksAlive;
}
void confinePointer(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource* surface, wl_resource*,
                    wl_resource*, std::uint32_t lifetime) {
    State* s = stateOf(resource);
    if (refuseSecondConstraint(s, resource, surface))
        return;
    wl_resource* r = wl_resource_create(client, &zwp_confined_pointer_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kConfinedImpl, s, confineDestroyed);
    s->confines.push_back(r);
    s->constrained.emplace_back(r, surface);
    s->counters.lastLifetime = lifetime;
    ++s->counters.confinesCreated;
    ++s->counters.confinesAlive;
}
const struct zwp_pointer_constraints_v1_interface kConstraintsImpl = {destroyResource, lockPointer, confinePointer};
void bindConstraints(wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
    wl_resource* r = wl_resource_create(client, &zwp_pointer_constraints_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kConstraintsImpl, data, nullptr);
}

// ---- relative pointer ----
const struct zwp_relative_pointer_v1_interface kRelativeImpl = {destroyResource};
void relativeDestroyed(wl_resource* r) {
    State* s = stateOf(r);
    eraseValue(s->relatives, r);
    --s->counters.relativeAlive;
}
void getRelativePointer(wl_client* client, wl_resource* resource, std::uint32_t id, wl_resource*) {
    State* s = stateOf(resource);
    wl_resource* r = wl_resource_create(client, &zwp_relative_pointer_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kRelativeImpl, s, relativeDestroyed);
    s->relatives.push_back(r);
    ++s->counters.relativeCreated;
    ++s->counters.relativeAlive;
}
const struct zwp_relative_pointer_manager_v1_interface kRelativeManagerImpl = {destroyResource, getRelativePointer};
void bindRelativeManager(wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
    wl_resource* r = wl_resource_create(client, &zwp_relative_pointer_manager_v1_interface, 1, id);
    wl_resource_set_implementation(r, &kRelativeManagerImpl, data, nullptr);
}

int onWake(int fd, std::uint32_t, void*) {
    std::uint64_t n = 0;
    (void)!read(fd, &n, sizeof n);
    return 0;
}

}  // namespace

MockCompositor::MockCompositor() : MockCompositor(Options{}) {}

MockCompositor::MockCompositor(Options options) {
    state_.options = options;
    display_ = wl_display_create();
    if (!display_)
        throw std::runtime_error("wl_display_create failed");
    wl_global_create(display_, &wl_compositor_interface, 4, &state_, bindCompositor);
    wl_global_create(display_, &wl_seat_interface, 5, &state_, bindSeat);
    if (options.shortcutsInhibit)
        wl_global_create(display_, &zwp_keyboard_shortcuts_inhibit_manager_v1_interface, 1, &state_,
                         bindInhibitManager);
    if (options.pointerConstraints)
        wl_global_create(display_, &zwp_pointer_constraints_v1_interface, 1, &state_, bindConstraints);
    if (options.relativePointer)
        wl_global_create(display_, &zwp_relative_pointer_manager_v1_interface, 1, &state_, bindRelativeManager);
    int fds[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0)
        throw std::runtime_error("socketpair failed");
    client_ = wl_client_create(display_, fds[0]);
    clientFd_ = fds[1];
    wakeFd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    wake_ = wl_event_loop_add_fd(wl_display_get_event_loop(display_), wakeFd_, WL_EVENT_READABLE, onWake, nullptr);
    thread_ = std::thread([this] { loop(); });
}

MockCompositor::~MockCompositor() {
    stop_ = true;
    const std::uint64_t one = 1;
    (void)!write(wakeFd_, &one, sizeof one);
    thread_.join();
    wl_event_source_remove(wake_);
    wl_display_destroy_clients(display_);
    wl_display_destroy(display_);
    close(wakeFd_);
}

void MockCompositor::loop() {
    wl_event_loop* loop = wl_display_get_event_loop(display_);
    while (!stop_) {
        wl_event_loop_dispatch(loop, 100);
        std::vector<std::function<void()>> tasks;
        {
            std::lock_guard lock(mutex_);
            tasks.swap(tasks_);
        }
        for (auto& t : tasks)
            t();
        wl_display_flush_clients(display_);
    }
}

void MockCompositor::run(std::function<void()> task) {
    std::promise<void> done;
    {
        std::lock_guard lock(mutex_);
        tasks_.push_back([&] {
            task();
            done.set_value();
        });
    }
    const std::uint64_t one = 1;
    (void)!write(wakeFd_, &one, sizeof one);
    done.get_future().wait();
}

MockCompositor::Counters MockCompositor::counters() {
    Counters c;
    run([&] { c = state_.counters; });
    return c;
}

void MockCompositor::setInhibitorActive(bool active) {
    run([&] {
        for (wl_resource* r : state_.inhibitors) {
            if (active)
                zwp_keyboard_shortcuts_inhibitor_v1_send_active(r);
            else
                zwp_keyboard_shortcuts_inhibitor_v1_send_inactive(r);
        }
    });
}

void MockCompositor::setConstraintActive(bool active) {
    run([&] {
        for (wl_resource* r : state_.locks) {
            if (active)
                zwp_locked_pointer_v1_send_locked(r);
            else
                zwp_locked_pointer_v1_send_unlocked(r);
        }
        for (wl_resource* r : state_.confines) {
            if (active)
                zwp_confined_pointer_v1_send_confined(r);
            else
                zwp_confined_pointer_v1_send_unconfined(r);
        }
    });
}

void MockCompositor::sendRelativeMotion(double dx, double dy, double dxRaw, double dyRaw) {
    run([&] {
        for (wl_resource* r : state_.relatives)
            zwp_relative_pointer_v1_send_relative_motion(r, 0, 1000, wl_fixed_from_double(dx), wl_fixed_from_double(dy),
                                                         wl_fixed_from_double(dxRaw), wl_fixed_from_double(dyRaw));
    });
}

}  // namespace remotewm::shell::test
