// remotewm-host seamless agent engine: protocol v1/v2/v3 (ADR 0009/0010; wire spec of record:
// remotewm/seamless/protocol.h) on top of a HostBackend. Portable; the behaviour matches the X11 reference agent
// (tools/seamless-agent/main.cpp) so a controller cannot tell the platforms apart on the wire:
//
//   - up to EngineOptions::maxControllers controllers at once; one more gets a hello with "error":"busy";
//   - the hello line in v1 form offering max_version 3; v2 hello_ack, frame channel, sync flow control, tiers;
//   - v2 controllers: exclusive input owner (observers are promoted in connection order);
//   - v3 controllers: every one may inject; injection is serialised and attributed (InputArbiter): when the
//     injecting client changes, what the previous one holds is released first, a key-up from a client that is
//     no longer injecting is ignored, a move/wheel while another client holds a button is "pointer_busy";
//   - presence on join/leave, focus_owner / focus_client attribution (a focus change within 3 s of a client's
//     focus / button-down / key-down request on that window is that client's);
//   - window metadata, icons, maximise (native, or emulated at the client's work area size when that is smaller
//     than the endpoint's), restore, resize, app catalogue paging, launch by id, stats subscriptions.
//
// Controllers arrive as already-connected stream sockets (addController): on remotewm-host they are the in-process
// end of an authenticated companion tunnel - the engine itself never listens on anything.
//
// Logging: metadata only (controller numbers, window ids, counts, app ids). Never titles, key symbols, text,
// coordinates or pixels.
#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "remotewm/host/backend.h"

namespace remotewm::host {

struct EngineOptions {
    std::size_t maxControllers = 4;             // seamless::kMaxControllers
    std::uint64_t focusCauseMs = 3000;          // focus attribution window
    std::uint64_t coalesceMs = 30;              // window-list change coalescing
    std::size_t frameBudgetBytes = 4u << 20;    // per controller and loop iteration
    std::size_t maxOutputBytes = 96u << 20;     // a controller that stops reading is dropped beyond this
};

class AgentEngine {
public:
    explicit AgentEngine(HostBackend& backend, EngineOptions options = {});
    ~AgentEngine();
    AgentEngine(const AgentEngine&) = delete;
    AgentEngine& operator=(const AgentEngine&) = delete;

    // Thread-safe. Hands over one end of a connected stream socket; the engine owns (and closes) it from now on.
    // `label` names the controller for the local user's awareness display (e.g. the enrolled controller name).
    void addController(SocketHandle socket, std::string label);
    // Thread-safe: run() returns soon after.
    void stop();
    // Runs the loop on the calling thread until stop() or backend.quitRequested(). Releases held input on exit.
    void run();
    // One loop iteration, waiting at most maxWaitMs for something to happen (tests).
    void runOnce(int maxWaitMs);
    // Thread-safe.
    std::size_t controllerCount() const noexcept { return controllerCount_.load(); }

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::atomic<std::size_t> controllerCount_{0};
};

}  // namespace remotewm::host
