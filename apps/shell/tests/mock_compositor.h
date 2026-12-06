// Minimal in-process Wayland compositor for tests (libwayland-server): wl_compositor, wl_seat with a pointer, and
// the three capture protocols, each optional. It runs on its own thread; the test drives it with synchronous calls.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

struct wl_client;
struct wl_display;
struct wl_event_source;
struct wl_resource;

namespace remotewm::shell::test {

class MockCompositor {
public:
    struct Options {
        bool shortcutsInhibit = true;
        bool pointerConstraints = true;
        bool relativePointer = true;
    };
    struct Counters {
        int inhibitorsCreated = 0, inhibitorsAlive = 0;
        int locksCreated = 0, locksAlive = 0;
        int confinesCreated = 0, confinesAlive = 0;
        int relativeCreated = 0, relativeAlive = 0;
        int protocolErrors = 0;          // errors this compositor posted to the client
        std::uint32_t lastLifetime = 0;  // lifetime argument of the last lock/confine request
    };

    MockCompositor();
    explicit MockCompositor(Options options);
    ~MockCompositor();
    MockCompositor(const MockCompositor&) = delete;
    MockCompositor& operator=(const MockCompositor&) = delete;

    int clientFd() const { return clientFd_; }  // pass to wl_display_connect_to_fd (which takes ownership)

    Counters counters();
    void setInhibitorActive(bool active);   // active / inactive on every live inhibitor
    void setConstraintActive(bool active);  // locked/unlocked or confined/unconfined on live constraints
    void sendRelativeMotion(double dx, double dy, double dxRaw, double dyRaw);

    // Internal: state shared with the C request handlers (server thread only).
    struct State {
        Options options;
        Counters counters;
        std::vector<wl_resource*> inhibitors, locks, confines, relatives;
        std::vector<std::pair<wl_resource*, wl_resource*>> inhibited;    // inhibitor -> surface
        std::vector<std::pair<wl_resource*, wl_resource*>> constrained;  // constraint -> surface
    };

private:
    void run(std::function<void()> task);  // executes on the server thread and waits for it
    void loop();

    State state_;
    wl_display* display_ = nullptr;
    wl_client* client_ = nullptr;
    wl_event_source* wake_ = nullptr;
    int clientFd_ = -1, wakeFd_ = -1;
    std::mutex mutex_;
    std::vector<std::function<void()>> tasks_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

}  // namespace remotewm::shell::test
