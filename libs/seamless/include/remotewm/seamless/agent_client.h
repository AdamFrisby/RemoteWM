// Controller-side client for remotewm-seamless-agent (ADR 0009, protocol v3: ADR 0010, protocol v4 file transfers and
// drag and drop: ADR 0012). Qt-free; owns one worker thread (plus one for the transfer connection while in use).
// Connects over loopback TCP or a unix socket (the agent is unauthenticated, so non-loopback TCP is refused:
// reach remote agents through the companion channel or an SSH tunnel that terminates on loopback).
#pragma once
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"
#include "remotewm/seamless/capabilities.h"
#include "remotewm/seamless/desktop_channel.h"
#include "remotewm/seamless/protocol.h"
#include "remotewm/seamless/tracker.h"
#include "remotewm/seamless/window_frame_sink.h"
#include "remotewm/transfer/receiver.h"
#include "remotewm/transfer/sender.h"

namespace remotewm::seamless {

namespace detail {
class TransferLink;
}

struct AgentEndpoint {
    enum class Kind { Tcp, Unix } kind = Kind::Tcp;
    std::string host = "127.0.0.1";  // numeric IPv4 in 127.0.0.0/8 only
    std::uint16_t port = 0;
    std::string path;  // unix socket path
    static AgentEndpoint tcp(std::uint16_t port, std::string host = "127.0.0.1");
    static AgentEndpoint unixSocket(std::string path);
};

struct AgentClientOptions {
    std::uint32_t connectTimeoutMs = 3000;
    std::uint32_t helloTimeoutMs = 5000;  // hello must be the first message
    bool reconnect = true;
    std::uint32_t backoffInitialMs = 250;  // doubles up to backoffMaxMs; reset after a valid hello
    std::uint32_t backoffMaxMs = 5000;
    std::size_t maxQueuedEvents = 8192;  // oldest events are dropped beyond this (droppedEvents() counts)
    std::size_t maxPendingRequests = 256;
    Limits limits{};
    TrackerOptions tracker{};
    // Protocol v2. Per-window capture is only negotiated when a frame sink is set (setFrameSink) and the
    // agent offers it; otherwise, and after any frame-channel protocol error, the client stays RegionCarved.
    bool perWindowCapture = true;
    bool inputInjection = true;    // negotiate pointer/key injection when the agent offers it
    bool preferRawPixels = false;  // ask for uncompressed pixels (loopback / same-host agents)
    FrameLimits frameLimits{};
    // Protocol v3 (ADR 0010). With a valid identity (validClientId / validClientColor) and an agent that offers
    // "max_version" >= 3 the client negotiates v3: multi-client input, presence, focus ownership, window
    // metadata, icons, maximise/resize, app catalogue, host statistics. With an empty id (the default) the
    // client behaves exactly as before (v2). An invalid identity makes start() fail with InvalidArgument.
    ClientIdentity client{};
    // Protocol v4 (ADR 0012): limits applied to every manifest received from the agent, and to offers.
    transfer::Limits transferLimits{};
    // Highest protocol version to negotiate (e.g. 3 to behave exactly like a v3 controller).
    int maxProtocolVersion = kProtocolVersionMax;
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

struct ConnectionChanged {
    AgentConnectionState state = AgentConnectionState::Stopped;
    Error error{};
};
struct CapabilitiesChanged {
    SeamlessCapabilities capabilities;
    std::int32_t desktopWidth = 0, desktopHeight = 0;
};
struct RequestCompleted {
    RequestResult result;
};
// --- Protocol v3 events (only on a connection that negotiated v3) ---
// Who is attached to the agent right now (v3 controllers; `self` marks this client). Empty on disconnect.
struct PresenceChanged {
    std::vector<ClientInfo> clients;
};
// The remote keyboard focus moved or changed hands. window 0 = nothing focused; client "" = the endpoint
// itself / a v1-v2 controller. `self`: client is this AgentClient's own identity.
struct FocusOwnerChanged {
    RemoteWindowId window = 0;
    std::string client;
    bool self = false;
};
// Answer to requestIcon() (a RequestCompleted with the same req follows).
struct WindowIconReceived {
    WindowIcon icon;
};
// Answer to listApps(): the whole catalogue (pages already joined; a RequestCompleted with the same req follows).
struct AppsListed {
    std::uint64_t req = 0;
    std::vector<AppEntry> apps;
};
// Periodic host statistics after subscribeStats().
struct HostStatsUpdated {
    HostStats stats;
};
// --- Protocol v4 events (ADR 0012) ---
// Answer to dragOut(): the remote drag carries these files (a RequestCompleted with the same req follows).
struct DragSourceReady {
    DragSource source;
};
enum class TransferDirection { ToAgent, FromAgent };
// A transfer exists: ToAgent right after offerFiles(); FromAgent when the agent's manifest arrived after
// pullTransfer() (`receiver` is then the live Receiver: lazy reads, per-file status, topLevelPaths()).
struct TransferStarted {
    transfer::TransferId id;
    TransferDirection direction = TransferDirection::ToAgent;
    transfer::Manifest manifest;
    std::shared_ptr<transfer::Receiver> receiver;
};
// Throttled (~10/s). ToAgent: bytesReceived = bytes served to the agent, filesComplete = files verified.
struct TransferProgressed {
    transfer::TransferId id;
    TransferDirection direction = TransferDirection::ToAgent;
    transfer::Progress progress;
};
// Final state. ok = every file staged and verified on the receiving side. FromAgent: stagedPath = local files/.
struct TransferFinished {
    transfer::TransferId id;
    TransferDirection direction = TransferDirection::ToAgent;
    bool ok = false;
    std::string error;  // reason token (remotewm::transfer::reason), "" when ok
    std::string stagedPath;
};
// NOTE: alternatives are only ever appended; consumers should use std::get_if / a visitor with a catch-all.
using AgentClientEvent =
    std::variant<ConnectionChanged, CapabilitiesChanged, WindowEvent, RequestCompleted, PresenceChanged,
                 FocusOwnerChanged, WindowIconReceived, AppsListed, HostStatsUpdated, DragSourceReady, TransferStarted,
                 TransferProgressed, TransferFinished, DesktopPacket>;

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

    bool sendDesktop(const DesktopPacket& packet);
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
    Result<std::uint64_t> setAppVolume(RemoteWindowId id, int percent);
    Result<std::uint64_t> muteApp(RemoteWindowId id, bool mute);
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
    // raises the window first where needed. Unsupported unless capabilities().inputInjection. On a v2
    // connection the agent gives input to one v2 controller at a time (an observer gets it - and a
    // CapabilitiesChanged - when the owner leaves); on a v3 connection every client injects (multiInput).
    // Agent-side refusals arrive as RequestCompleted errors, e.g. "pointer_busy" (another client holds a
    // pointer button), "occluded", "focus_failed", "not_viewable".
    // Keys: send the keysym the user produced plus, when known, KeyInput::code (physical key) so that the
    // release always finds its press; see KeyInput in protocol.h for the modifier rules.
    // Pointer moves are unacknowledged (returned id 0) and only the latest queued move per window is kept.
    Result<std::uint64_t> sendPointer(RemoteWindowId id, const PointerInput& input);
    Result<std::uint64_t> sendKey(RemoteWindowId id, const KeyInput& input);

    // --- Protocol v3 (ADR 0010): desktop mode ---------------------------------------------------------------
    // Everything below returns Unsupported unless this connection negotiated v3 (protocolVersion() == 3, i.e.
    // AgentClientOptions::client is set and the agent offers v3) and Unavailable while not connected.
    // With v3, sendPointer / sendKey work for every client at once (capabilities().multiInput); the agent
    // serialises them and attributes the resulting focus change to the sender (FocusOwnerChanged,
    // RemoteWindow::focusClient).
    int protocolVersion() const;                 // 0 while not connected, else 1, 2 or 3
    std::vector<ClientInfo> presence() const;    // last PresenceChanged
    FocusOwner focusOwner() const;               // last FocusOwnerChanged ({0,""} when unknown)
    std::optional<HostStats> hostStats() const;  // last HostStatsUpdated of this connection
    // Shared window state. The effect arrives as WindowEvent::Changed (geometry / state) for every client.
    // maximise: `workArea` is this client's work area in px ({} = as large as the endpoint allows); the window
    // ends up no larger than it and is reported with state.maximised. restore undoes it.
    Result<std::uint64_t> maximise(RemoteWindowId id, Size workArea = {});
    Result<std::uint64_t> restore(RemoteWindowId id);
    Result<std::uint64_t> setFullscreen(RemoteWindowId id, bool fullscreen);
    // Client-area size only (the remote position is never changed on behalf of a client); the agent applies
    // the window's size hints (see constrainSize / RemoteWindow::hints to predict the result).
    Result<std::uint64_t> resize(RemoteWindowId id, Size size);
    // Fetch the window's icon (RemoteWindow::iconSerial != 0): WindowIconReceived, then RequestCompleted.
    // A window without an icon completes with error "no_icon".
    Result<std::uint64_t> requestIcon(RemoteWindowId id);
    // Desktop-entry catalogue: AppsListed, then RequestCompleted. launchApp starts an entry by its id
    // (AppEntry::id; InvalidArgument for anything that cannot be an id); errors "unknown_app", "exec_failed".
    Result<std::uint64_t> listApps();
    Result<std::uint64_t> launchApp(std::string_view desktopId,
                                    LaunchAppearance appearance = LaunchAppearance::Default);
    // Periodic HostStatsUpdated every `intervalMs` (clamped to [1000, 3600000]); 0 stops. The wish is remembered:
    // it is (re-)established whenever a connection negotiates v3, so it may be called at any time, also before
    // start(). Returns the request id when the request went out now, 0 when it was only remembered (not
    // connected, or the connection is not v3 - see capabilities().stats).
    Result<std::uint64_t> subscribeStats(std::uint32_t intervalMs);

    // --- Protocol v4 (ADR 0012): file transfers, drop injection, drag-out ------------------------------------
    // Available when protocolVersion() >= 4 (client identity set, agent offers v4) and the agent lists the
    // capability (capabilities().transfer / dropInject / dragOut / lazyTree); Unsupported otherwise.
    // Transfer bytes travel on a SEPARATE connection to the agent ("role":"transfer", protocol.h), opened on
    // demand and re-opened (with resume) while transfers are unfinished.
    //
    // Files INTO the remote: offer a manifest whose content `source` serves (FdFileSource: descriptors opened at
    // drag time; nothing else is readable). Returns the new transfer id (TransferStarted / TransferProgressed /
    // TransferFinished follow). speculative = hover before a drop: the agent prefetches small files only until
    // a drop() commits the transfer; cancelTransfer() deletes it.
    Result<transfer::TransferId> offerFiles(transfer::Manifest manifest, std::shared_ptr<transfer::FileSource> source,
                                            bool speculative = false);
    // Injects a native drop of the transfer's top-level items into window `id` at window-local `point`
    // (RequestCompleted; errors listed in protocol.h). With capabilities().lazyTree the drop happens before the
    // transfer is complete; otherwise the agent answers once it is staged.
    Result<std::uint64_t> drop(RemoteWindowId id, Point point, const transfer::TransferId& transfer,
                               std::uint8_t sourceActions = kDropCopy | kDropMove);
    // Files OUT of the remote: the local pointer left window `id` at window-local `point` with `buttons` held
    // (bit0 left, bit1 middle, bit2 right). DragSourceReady + RequestCompleted(ok), or RequestCompleted errors
    // "no_drag" / "not_files" / "busy" / "too_large". Then pullTransfer() the DragSource::transfer, and when the
    // local drop is decided endDragOut() (dropped = the remote source sees a successful copy).
    Result<std::uint64_t> dragOut(RemoteWindowId id, Point point, std::uint32_t buttons);
    Result<std::uint64_t> endDragOut(const transfer::TransferId& transfer, bool dropped);
    // Receives an agent-side transfer (drag-out) into `root` (e.g. $XDG_CACHE_HOME/remotewm/drops). TransferStarted
    // carries the Receiver as soon as the manifest arrived (start the local QDrag then); content hydrates in the
    // background, Receiver::read() serves ranges on demand.
    Status pullTransfer(const transfer::TransferId& transfer, std::shared_ptr<transfer::StagingRoot> root,
                        transfer::ReceiverOptions options = {});
    // Cancels either direction (the receiving side deletes the staged data). NotFound for an unknown id.
    Status cancelTransfer(const transfer::TransferId& transfer);
    std::shared_ptr<transfer::Receiver> transferReceiver(const transfer::TransferId& transfer) const;

private:
    void run();
    bool session(int fd, Error& why);
    int connectOnce(Error& why);
    void emitEvent(AgentClientEvent ev);  // not emit(): Qt #defines that keyword
    void emitWindowEvents(std::vector<WindowEvent> evs);
    void setState(AgentConnectionState s, Error e = {});
    void dropWindows();
    Result<std::uint64_t> enqueue(Request::Kind kind, SeamlessAction action, RemoteWindowId id, const Rect& rect);
    Result<std::uint64_t> enqueueV2(Request request, bool needInput, bool acknowledged);
    Result<std::uint64_t> enqueueV3(Request request);
    Result<std::uint64_t> enqueueV4(Request request, const char* cap);
    detail::TransferLink* transferLink();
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
    struct Outgoing {
        std::string line;
        RemoteWindowId moveFor = 0;
    };  // moveFor != 0: coalescible pointer move
    std::deque<Outgoing> outbox_;
    IWindowFrameSink* sink_ = nullptr;
    std::map<RemoteWindowId, Stream> streams_;               // written by the worker under mutex_
    std::map<RemoteWindowId, std::uint64_t> keyframeAsked_;  // worker only: last keyframe request per window (ms)
    Hello hello_;                                            // worker only: last agent hello
    bool inlineNegotiated_ = false;
    bool framesNegotiated_ = false;                          // under mutex_
    bool inputNegotiated_ = false;                           // under mutex_
    std::map<RemoteWindowId, StreamTier> tierAsked_;  // under mutex_: last tier requested per window on this connection
    std::string inputNote_;                           // worker only: why input injection is not available
    bool cursorNegotiated_ = false;                   // worker only
    bool framesVerified_ = false;                     // worker only: a frame was decoded on this connection
    bool framesDisabled_ = false;                     // worker only: frame channel misbehaved; stay RegionCarved
    std::string framesNote_;                          // worker only: why per-window capture is not in use
    int version_ = 0;                                 // under mutex_: negotiated protocol version of this connection
    std::vector<ClientInfo> presence_;                // under mutex_
    FocusOwner focusOwner_;                           // under mutex_
    std::optional<HostStats> hostStats_;              // under mutex_
    std::uint32_t statsIntervalMs_ = 0;               // under mutex_: wanted subscription (survives reconnects)
    std::uint64_t appsReq_ = 0;                       // worker only: catalogue pages being collected
    std::vector<AppEntry> appsPending_;               // worker only
    std::uint64_t nextReq_ = 1;
    bool stopping_ = false;
    bool started_ = false;
    int wakeFd_ = -1;       // polled; remotewm::posix::WakeFd (eventfd on Linux, a pipe elsewhere)
    int wakeWriteFd_ = -1;  // == wakeFd_ for an eventfd
    std::thread thread_;
    std::unique_ptr<detail::TransferLink> transfers_;  // created on first use (under transferMutex_)
    mutable std::mutex transferMutex_;
};

}  // namespace remotewm::seamless
