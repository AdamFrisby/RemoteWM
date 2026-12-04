// Controller-side client for rws-seamless-agent (ADR 0009). Qt-free; owns one worker thread.
// Connects over loopback TCP or a unix socket (the agent is unauthenticated, so non-loopback TCP is refused:
// reach remote agents through the companion channel or an SSH tunnel that terminates on loopback).
#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "rws/base/ids.h"
#include "rws/base/result.h"
#include "rws/seamless/capabilities.h"
#include "rws/seamless/protocol.h"
#include "rws/seamless/tracker.h"
#include "rws/seamless/window_frame_sink.h"

namespace rws::seamless {

struct AgentEndpoint {
    enum class Kind { Tcp, Unix } kind = Kind::Tcp;
    std::string host = "127.0.0.1";  // numeric IPv4 in 127.0.0.0/8 only
    std::uint16_t port = 0;
    std::string path;                // unix socket path
    static AgentEndpoint tcp(std::uint16_t port, std::string host = "127.0.0.1");
    static AgentEndpoint unixSocket(std::string path);
};

struct AgentClientOptions {
    std::uint32_t connectTimeoutMs = 3000;
    std::uint32_t helloTimeoutMs = 5000;     // hello must be the first message
    bool reconnect = true;
    std::uint32_t backoffInitialMs = 250;    // doubles up to backoffMaxMs; reset after a valid hello
    std::uint32_t backoffMaxMs = 5000;
    std::size_t maxQueuedEvents = 8192;      // oldest events are dropped beyond this (droppedEvents() counts)
    std::size_t maxPendingRequests = 256;
    Limits limits{};
    TrackerOptions tracker{};
    // Protocol v2. Per-window capture is only negotiated when a frame sink is set (setFrameSink) and the
    // agent offers it; otherwise, and after any frame-channel protocol error, the client stays RegionCarved.
    bool perWindowCapture = true;
    bool inputInjection = true;   // negotiate pointer/key injection when the agent offers it
    bool preferRawPixels = false; // ask for uncompressed pixels (loopback / same-host agents)
    FrameLimits frameLimits{};
};

// One live per-window pixel stream (thread-safe snapshot, see AgentClient::streams()).
struct WindowStreamInfo {
    RemoteWindowId window = 0;
    std::uint32_t width = 0, height = 0;
    std::uint32_t generation = 0;
    bool premultipliedAlpha = false;
    std::uint64_t frames = 0;       // completed frames delivered to the sink
    std::uint64_t lastFrameMs = 0;  // steady-clock milliseconds of the last completed frame
};

enum class AgentConnectionState { Stopped, Connecting, AwaitingHello, Connected, Backoff };
const char* toString(AgentConnectionState) noexcept;

struct ConnectionChanged { AgentConnectionState state = AgentConnectionState::Stopped; Error error{}; };
struct CapabilitiesChanged { SeamlessCapabilities capabilities; std::int32_t desktopWidth = 0, desktopHeight = 0; };
struct RequestCompleted { RequestResult result; };
using AgentClientEvent = std::variant<ConnectionChanged, CapabilitiesChanged, WindowEvent, RequestCompleted>;

class AgentClient {
public:
    AgentClient(AgentEndpoint endpoint, SessionId session, EndpointId endpointId, AgentClientOptions options = {});
    ~AgentClient();  // stops and joins
    AgentClient(const AgentClient&) = delete;
    AgentClient& operator=(const AgentClient&) = delete;

    // Optional: invoked on the worker thread for every event (in addition to the queue). Set before start().
    void setCallback(std::function<void(const AgentClientEvent&)> callback);

    // Optional: destination of per-window pixel streams. Set before start(); must outlive the client.
    // Without a sink the client never asks for the frame channel and reports RegionCarved.
    void setFrameSink(IWindowFrameSink* sink);

    Status start();  // InvalidArgument for a bad / non-loopback endpoint
    void stop();     // idempotent; all windows are reported Removed

    // Thread-safe event queue.
    std::vector<AgentClientEvent> drainEvents();
    bool waitForEvents(std::uint32_t timeoutMs);  // true when events are queued
    std::uint64_t droppedEvents() const;

    // Thread-safe snapshots.
    AgentConnectionState state() const;
    SeamlessCapabilities capabilities() const;  // mode Unsupported while not connected
    std::vector<TrackedWindow> windows() const;

    // Requests. Return the request id (matched by RequestCompleted). Unavailable when not connected,
    // Unsupported when the capability is absent, ResourceExhausted when too many are queued.
    Result<std::uint64_t> focus(RemoteWindowId id);
    Result<std::uint64_t> raise(RemoteWindowId id);
    Result<std::uint64_t> close(RemoteWindowId id);
    Result<std::uint64_t> minimise(RemoteWindowId id);
    Result<std::uint64_t> moveResize(RemoteWindowId id, const Rect& remoteClientRect);
    Result<std::uint64_t> send(const Request& policyRequest);  // e.g. from GesturePolicy; req id is reassigned

    // --- Protocol v2: per-window streams and input -------------------------------------------------------
    // capabilities().mode becomes PerWindowCapture (provenance Verified) when the first frame of this
    // connection has been decoded, and falls back to RegionCarved / Unsupported when the connection drops.
    // Windows without an entry in streams() must still be shown as a crop of the desktop (RegionCarved).
    std::vector<WindowStreamInfo> streams() const;
    // Update-rate tier of one window's stream. Unsupported unless the frame channel was negotiated.
    // Raising a window to a streaming tier from Paused - or setting a streaming tier for the first time on
    // this connection - also requests a keyframe, so a window that produces no damage (an idle terminal) is
    // repainted in full within one frame interval instead of staying blank. Changing between streaming tiers
    // does not resend the window.
    Result<std::uint64_t> setStreamTier(RemoteWindowId id, StreamTier tier);
    // Asks the agent to resend the whole window (e.g. after the sink lost or replaced its buffer while the
    // tier stayed the same).
    Result<std::uint64_t> requestKeyframe(RemoteWindowId id);
    // Pointer / key input for a window; coordinates are window-local client-area pixels. The agent focuses and
    // raises the window first where needed. Unsupported unless capabilities().inputInjection (the agent gives
    // input to one controller at a time; an observer gets it - and a CapabilitiesChanged - when the owner leaves).
    // Keys: send the keysym the user produced plus, when known, KeyInput::code (physical key) so that the
    // release always finds its press; see KeyInput in protocol.h for the modifier rules.
    // Pointer moves are unacknowledged (returned id 0) and only the latest queued move per window is kept.
    Result<std::uint64_t> sendPointer(RemoteWindowId id, const PointerInput& input);
    Result<std::uint64_t> sendKey(RemoteWindowId id, const KeyInput& input);

private:
    void run();
    bool session(int fd, Error& why);
    int connectOnce(Error& why);
    void emit(AgentClientEvent ev);
    void emitWindowEvents(std::vector<WindowEvent> evs);
    void setState(AgentConnectionState s, Error e = {});
    void dropWindows();
    Result<std::uint64_t> enqueue(Request::Kind kind, SeamlessAction action, RemoteWindowId id, const Rect& rect);
    Result<std::uint64_t> enqueueV2(Request request, bool needInput, bool acknowledged);
    bool handleFrame(const std::string& payload, Error& why);
    void closeStream(RemoteWindowId id);
    void closeAllStreams();
    void publishCapabilities(std::int32_t desktopWidth, std::int32_t desktopHeight);

    struct Stream {
        WindowStreamInfo info;
        WindowBuffer buffer;
        bool frameOpen = false;
    };
    void wake();
    bool sleepInterruptible(std::uint32_t ms);

    AgentEndpoint endpoint_;
    SessionId session_;
    EndpointId endpointId_;
    AgentClientOptions options_;
    std::function<void(const AgentClientEvent&)> callback_;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<AgentClientEvent> events_;
    std::uint64_t dropped_ = 0;
    AgentConnectionState state_ = AgentConnectionState::Stopped;
    SeamlessCapabilities caps_;
    WindowTracker tracker_;
    struct Outgoing { std::string line; RemoteWindowId moveFor = 0; };  // moveFor != 0: coalescible pointer move
    std::deque<Outgoing> outbox_;
    IWindowFrameSink* sink_ = nullptr;
    std::map<RemoteWindowId, Stream> streams_;      // written by the worker under mutex_
    std::map<RemoteWindowId, std::uint64_t> keyframeAsked_;  // worker only: last keyframe request per window (ms)
    Hello hello_;                                   // worker only: last agent hello
    bool framesNegotiated_ = false;                 // under mutex_
    bool inputNegotiated_ = false;                  // under mutex_
    std::map<RemoteWindowId, StreamTier> tierAsked_;  // under mutex_: last tier requested per window on this connection
    std::string inputNote_;                         // worker only: why input injection is not available
    bool cursorNegotiated_ = false;                 // worker only
    bool framesVerified_ = false;                   // worker only: a frame was decoded on this connection
    bool framesDisabled_ = false;                   // worker only: frame channel misbehaved; stay RegionCarved
    std::string framesNote_;                        // worker only: why per-window capture is not in use
    std::uint64_t nextReq_ = 1;
    bool stopping_ = false;
    bool started_ = false;
    int wakeFd_ = -1;
    std::thread thread_;
};

}  // namespace rws::seamless
