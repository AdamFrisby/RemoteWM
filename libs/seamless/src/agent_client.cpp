#include "remotewm/seamless/agent_client.h"

#ifndef _WIN32
#include <sys/un.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <span>

#include "agent_transfer.h"
#include "remotewm/base/net.h"
#include "remotewm/base/posix.h"

namespace remotewm::seamless {

namespace {
std::uint64_t nowMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
            .count());
}
bool loopbackV4(const std::string& host, in_addr& out) {
    if (inet_pton(AF_INET, host.c_str(), &out) != 1)
        return false;
    return (ntohl(out.s_addr) >> 24) == 127;
}
}  // namespace

const char* toString(AgentConnectionState s) noexcept {
    switch (s) {
        case AgentConnectionState::Stopped:
            return "stopped";
        case AgentConnectionState::Connecting:
            return "connecting";
        case AgentConnectionState::AwaitingHello:
            return "awaiting_hello";
        case AgentConnectionState::Connected:
            return "connected";
        case AgentConnectionState::Backoff:
            return "backoff";
    }
    return "?";
}

AgentEndpoint AgentEndpoint::tcp(std::uint16_t port, std::string host) {
    AgentEndpoint e;
    e.kind = Kind::Tcp;
    e.port = port;
    e.host = std::move(host);
    return e;
}
AgentEndpoint AgentEndpoint::unixSocket(std::string path) {
    AgentEndpoint e;
    e.kind = Kind::Unix;
    e.path = std::move(path);
    return e;
}

AgentClient::AgentClient(AgentEndpoint endpoint, SessionId session, EndpointId endpointId, AgentClientOptions options)
    : endpoint_(std::move(endpoint)),
      session_(session),
      endpointId_(endpointId),
      options_(options),
      caps_(SeamlessCapabilities::unsupported("Seamless agent not connected.")),
      tracker_(session, endpointId, options.tracker) {}

AgentClient::~AgentClient() {
    stop();
}

void AgentClient::setCallback(std::function<void(const AgentClientEvent&)> callback) {
    callback_ = std::move(callback);
}

Status AgentClient::start() {
    std::lock_guard lock(mutex_);
    if (started_)
        return fail(ErrorCode::AlreadyExists, "agent client already started");
    if (endpoint_.kind == AgentEndpoint::Kind::Tcp) {
        in_addr a{};
        if (endpoint_.port == 0 || !loopbackV4(endpoint_.host, a))
            return fail(ErrorCode::InvalidArgument,
                        "seamless agent TCP endpoint must be a loopback address (the agent is unauthenticated)");
    } else {
#ifdef _WIN32
        // The controller reaches agents through the companion tunnel (loopback TCP); no unix sockets here.
        return fail(ErrorCode::Unsupported, "unix socket agent endpoints are not supported on Windows");
#else
        if (endpoint_.path.empty() || endpoint_.path.size() >= sizeof(sockaddr_un{}.sun_path))
            return fail(ErrorCode::InvalidArgument, "invalid unix socket path");
#endif
    }
    if (!options_.client.id.empty() &&
        (!validClientId(options_.client.id, options_.limits) || !validClientColor(options_.client.color) ||
         options_.client.name.size() > options_.limits.maxClientNameBytes))
        return fail(ErrorCode::InvalidArgument, "invalid client identity (id: [A-Za-z0-9._-]{1,64}, color: #rrggbb)");
    posix::WakeFd w;
    if (!posix::openWake(w))
        return fail(ErrorCode::IoError, "wake fd failed");
    wakeFd_ = w.readFd;
    wakeWriteFd_ = w.writeFd;
    stopping_ = false;
    started_ = true;
    thread_ = std::thread([this] { run(); });
    return {};
}

void AgentClient::stop() {
    {
        std::lock_guard lock(transferMutex_);
        if (transfers_)
            transfers_->stop();
    }
    {
        std::lock_guard lock(mutex_);
        if (!started_)
            return;
        stopping_ = true;
    }
    wake();
    if (thread_.joinable())
        thread_.join();
    std::lock_guard lock(mutex_);
    posix::WakeFd w{wakeFd_, wakeWriteFd_};
    posix::closeWake(w);
    wakeFd_ = wakeWriteFd_ = -1;
    started_ = false;
}

void AgentClient::wake() {
    if (wakeWriteFd_ >= 0)
        posix::signalWake({wakeFd_, wakeWriteFd_});
}

void AgentClient::emitEvent(AgentClientEvent ev) {
    if (callback_)
        callback_(ev);
    {
        std::lock_guard lock(mutex_);
        if (events_.size() >= options_.maxQueuedEvents) {
            events_.pop_front();
            ++dropped_;
        }
        events_.push_back(std::move(ev));
    }
    cv_.notify_all();
}

void AgentClient::emitWindowEvents(std::vector<WindowEvent> evs) {
    for (auto& e : evs)
        emitEvent(AgentClientEvent{std::move(e)});
}

void AgentClient::setState(AgentConnectionState s, Error e) {
    {
        std::lock_guard lock(mutex_);
        if (state_ == s)
            return;
        state_ = s;
    }
    emitEvent(AgentClientEvent{ConnectionChanged{s, std::move(e)}});
}

void AgentClient::dropWindows() {
    std::vector<WindowEvent> evs;
    bool capsChanged = false, presenceChanged = false;
    closeAllStreams();
    appsReq_ = 0;
    appsPending_.clear();
    framesVerified_ = false;
    cursorNegotiated_ = false;
    {
        std::lock_guard lock(mutex_);
        evs = tracker_.reset();
        outbox_.clear();
        tierAsked_.clear();
        framesNegotiated_ = inputNegotiated_ = false;
        version_ = 0;
        presenceChanged = !presence_.empty();
        presence_.clear();
        focusOwner_ = {};
        hostStats_.reset();
        capsChanged = caps_.mode != SeamlessMode::Unsupported;
        caps_ = SeamlessCapabilities::unsupported("Seamless agent not connected.");
    }
    emitWindowEvents(std::move(evs));
    if (presenceChanged)
        emitEvent(AgentClientEvent{PresenceChanged{}});
    if (capsChanged)
        emitEvent(AgentClientEvent{CapabilitiesChanged{capabilities(), 0, 0}});
}

std::vector<AgentClientEvent> AgentClient::drainEvents() {
    std::lock_guard lock(mutex_);
    std::vector<AgentClientEvent> out(std::make_move_iterator(events_.begin()), std::make_move_iterator(events_.end()));
    events_.clear();
    return out;
}

bool AgentClient::waitForEvents(std::uint32_t timeoutMs) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return !events_.empty(); });
}

std::uint64_t AgentClient::droppedEvents() const {
    std::lock_guard lock(mutex_);
    return dropped_;
}
AgentConnectionState AgentClient::state() const {
    std::lock_guard lock(mutex_);
    return state_;
}
SeamlessCapabilities AgentClient::capabilities() const {
    std::lock_guard lock(mutex_);
    return caps_;
}

std::vector<TrackedWindow> AgentClient::windows() const {
    std::lock_guard lock(mutex_);
    std::vector<TrackedWindow> out;
    for (const auto& [_, t] : tracker_.windows())
        out.push_back(t);
    return out;
}

bool AgentClient::sendDesktop(const DesktopPacket& packet) {
    {
        std::lock_guard lock(mutex_);
        if (!packet.valid(false) || state_ != AgentConnectionState::Connected || !caps_.desktopChannel ||
            outbox_.size() >= options_.maxPendingRequests)
            return false;
        if (packet.kind == DesktopPacket::Microphone && outbox_.size() >= 3)
            return false;
        outbox_.push_back(Outgoing{packet.encode(), 0});
    }
    wake();
    return true;
}

Result<std::uint64_t> AgentClient::enqueue(Request::Kind kind, SeamlessAction action, RemoteWindowId id,
                                           const Rect& rect) {
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        if (state_ != AgentConnectionState::Connected)
            return fail(ErrorCode::Unavailable, "seamless agent not connected");
        if (auto st = caps_.require(action); !st)
            return std::unexpected(st.error());
        if (id == 0 || (kind == Request::Kind::MoveResize && rect.empty()))
            return fail(ErrorCode::InvalidArgument, "invalid seamless request");
        if (outbox_.size() >= options_.maxPendingRequests)
            return fail(ErrorCode::ResourceExhausted, "too many pending requests");
        Request r;
        r.kind = kind;
        r.req = req = nextReq_++;
        r.window = id;
        r.rect = rect;
        outbox_.push_back(Outgoing{encode(r), 0});
    }
    wake();
    return req;
}

Result<std::uint64_t> AgentClient::enqueueV2(Request r, bool needInput, bool acknowledged) {
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        if (state_ != AgentConnectionState::Connected)
            return fail(ErrorCode::Unavailable, "seamless agent not connected");
        if (needInput ? !inputNegotiated_ : !framesNegotiated_)
            return fail(ErrorCode::Unsupported, needInput ? "agent does not inject input for seamless windows"
                                                          : "per-window streams are not active");
        if (r.window == 0)
            return fail(ErrorCode::InvalidArgument, "invalid seamless request");
        const bool move = r.kind == Request::Kind::Pointer && r.pointer.action == PointerInput::Action::Move;
        r.req = req = acknowledged ? nextReq_++ : 0;
        if (move && !outbox_.empty() && outbox_.back().moveFor == r.window) {
            outbox_.back().line = encode(r);  // latest position wins; never queue a trail of stale moves
        } else {
            if (outbox_.size() >= options_.maxPendingRequests)
                return fail(ErrorCode::ResourceExhausted, "too many pending requests");
            outbox_.push_back(Outgoing{encode(r), move ? r.window : 0});
        }
    }
    wake();
    return req;
}

Result<std::uint64_t> AgentClient::enqueueV3(Request r) {
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        if (state_ != AgentConnectionState::Connected)
            return fail(ErrorCode::Unavailable, "seamless agent not connected");
        if (version_ < 3)
            return fail(ErrorCode::Unsupported, "seamless agent connection does not speak protocol v3");
        if (r.kind == Request::Kind::SetAppVolume && !caps_.appAudio)
            return fail(ErrorCode::Unsupported, "agent does not support application volume");
        if (outbox_.size() >= options_.maxPendingRequests)
            return fail(ErrorCode::ResourceExhausted, "too many pending requests");
        r.req = req = nextReq_++;
        outbox_.push_back(Outgoing{encode(r), 0});
    }
    wake();
    return req;
}

Result<std::uint64_t> AgentClient::enqueueV4(Request r, const char* cap) {
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        if (state_ != AgentConnectionState::Connected)
            return fail(ErrorCode::Unavailable, "seamless agent not connected");
        if (version_ < 4)
            return fail(ErrorCode::Unsupported, "seamless agent connection does not speak protocol v4");
        const bool offered = std::string_view(cap) == "drop_inject" ? caps_.dropInject : caps_.dragOut;
        if (!offered)
            return fail(ErrorCode::Unsupported, std::string("seamless agent does not offer ") + cap);
        if (outbox_.size() >= options_.maxPendingRequests)
            return fail(ErrorCode::ResourceExhausted, "too many pending requests");
        r.req = req = nextReq_++;
        outbox_.push_back(Outgoing{encode(r), 0});
    }
    wake();
    return req;
}

Result<std::uint64_t> AgentClient::drop(RemoteWindowId id, Point point, const transfer::TransferId& transfer,
                                        std::uint8_t sourceActions) {
    if (id == 0 || transfer.isNull())
        return fail(ErrorCode::InvalidArgument, "invalid window or transfer");
    Request r;
    r.kind = Request::Kind::Drop;
    r.window = id;
    r.point = point;
    r.transfer = transfer.str();
    r.dropActions = sourceActions;
    return enqueueV4(std::move(r), "drop_inject");
}

Result<std::uint64_t> AgentClient::dragOut(RemoteWindowId id, Point point, std::uint32_t buttons) {
    if (id == 0)
        return fail(ErrorCode::InvalidArgument, "invalid window");
    Request r;
    r.kind = Request::Kind::DragOut;
    r.window = id;
    r.point = point;
    r.buttons = buttons & 7u;
    return enqueueV4(std::move(r), "drag_out");
}

Result<std::uint64_t> AgentClient::endDragOut(const transfer::TransferId& transfer, bool dropped) {
    if (transfer.isNull())
        return fail(ErrorCode::InvalidArgument, "invalid transfer");
    Request r;
    r.kind = Request::Kind::DragOutEnd;
    r.transfer = transfer.str();
    r.dropped = dropped;
    return enqueueV4(std::move(r), "drag_out");
}

detail::TransferLink* AgentClient::transferLink() {
    {
        std::lock_guard lock(mutex_);
        if (!started_)
            return nullptr;
        if (version_ < 4 || !caps_.transfer)
            return nullptr;
    }
    std::lock_guard lock(transferMutex_);
    if (!transfers_)
        transfers_ = std::make_unique<detail::TransferLink>(endpoint_, options_,
                                                            [this](AgentClientEvent ev) { emitEvent(std::move(ev)); });
    return transfers_.get();
}

Result<transfer::TransferId> AgentClient::offerFiles(transfer::Manifest manifest,
                                                     std::shared_ptr<transfer::FileSource> source, bool speculative) {
    if (!source)
        return fail(ErrorCode::InvalidArgument, "no file source");
    if (auto s = transfer::validateManifest(manifest, options_.transferLimits); !s)
        return std::unexpected(s.error());
    auto* link = transferLink();
    if (!link)
        return fail(ErrorCode::Unsupported, "seamless agent does not offer protocol v4 transfers");
    auto result = link->offer(std::move(manifest), std::move(source), speculative);
    wake();
    return result;
}

Status AgentClient::pullTransfer(const transfer::TransferId& id, std::shared_ptr<transfer::StagingRoot> root,
                                 transfer::ReceiverOptions options) {
    if (id.isNull() || !root)
        return fail(ErrorCode::InvalidArgument, "invalid transfer or staging root");
    auto* link = transferLink();
    if (!link)
        return fail(ErrorCode::Unsupported, "seamless agent does not offer protocol v4 transfers");
    options.limits = options_.transferLimits;
    auto result = link->pull(id, std::move(root), std::move(options));
    wake();
    return result;
}

Status AgentClient::cancelTransfer(const transfer::TransferId& id) {
    std::lock_guard lock(transferMutex_);
    if (!transfers_)
        return fail(ErrorCode::NotFound, "unknown transfer");
    return transfers_->cancel(id, transfer::reason::kUser);
}

std::shared_ptr<transfer::Receiver> AgentClient::transferReceiver(const transfer::TransferId& id) const {
    std::lock_guard lock(transferMutex_);
    return transfers_ ? transfers_->receiver(id) : nullptr;
}

int AgentClient::protocolVersion() const {
    std::lock_guard lock(mutex_);
    return version_;
}
std::vector<ClientInfo> AgentClient::presence() const {
    std::lock_guard lock(mutex_);
    return presence_;
}
FocusOwner AgentClient::focusOwner() const {
    std::lock_guard lock(mutex_);
    return focusOwner_;
}
std::optional<HostStats> AgentClient::hostStats() const {
    std::lock_guard lock(mutex_);
    return hostStats_;
}

namespace {
Result<Request> windowRequest(Request::Kind kind, RemoteWindowId id, Size size = {}) {
    if (id == 0)
        return fail(ErrorCode::InvalidArgument, "invalid seamless request");
    Request r;
    r.kind = kind;
    r.window = id;
    r.rect = Rect{0, 0, size.w, size.h};
    return r;
}
}  // namespace

Result<std::uint64_t> AgentClient::maximise(RemoteWindowId id, Size workArea) {
    const std::int32_t maxDim = options_.limits.maxDimension;
    if (workArea.w < 0 || workArea.h < 0 || (workArea.w == 0) != (workArea.h == 0))
        return fail(ErrorCode::InvalidArgument, "invalid work area");
    auto r =
        windowRequest(Request::Kind::Maximise, id, Size{std::min(workArea.w, maxDim), std::min(workArea.h, maxDim)});
    if (!r)
        return std::unexpected(r.error());
    return enqueueV3(std::move(*r));
}
Result<std::uint64_t> AgentClient::restore(RemoteWindowId id) {
    auto r = windowRequest(Request::Kind::Restore, id);
    if (!r)
        return std::unexpected(r.error());
    return enqueueV3(std::move(*r));
}
Result<std::uint64_t> AgentClient::setFullscreen(RemoteWindowId id, bool fullscreen) {
    auto r = windowRequest(fullscreen ? Request::Kind::Fullscreen : Request::Kind::Unfullscreen, id);
    if (!r)
        return std::unexpected(r.error());
    return enqueueV3(std::move(*r));
}
Result<std::uint64_t> AgentClient::resize(RemoteWindowId id, Size size) {
    if (size.w < 1 || size.h < 1 || size.w > options_.limits.maxDimension || size.h > options_.limits.maxDimension)
        return fail(ErrorCode::InvalidArgument, "invalid window size");
    auto r = windowRequest(Request::Kind::Resize, id, size);
    if (!r)
        return std::unexpected(r.error());
    return enqueueV3(std::move(*r));
}
Result<std::uint64_t> AgentClient::requestIcon(RemoteWindowId id) {
    auto r = windowRequest(Request::Kind::GetIcon, id);
    if (!r)
        return std::unexpected(r.error());
    return enqueueV3(std::move(*r));
}
Result<std::uint64_t> AgentClient::listApps() {
    Request r;
    r.kind = Request::Kind::ListApps;
    return enqueueV3(std::move(r));
}
Result<std::uint64_t> AgentClient::launchApp(std::string_view desktopId, LaunchAppearance appearance) {
    if (!validDesktopId(desktopId, options_.limits))
        return fail(ErrorCode::InvalidArgument, "not a desktop entry id");
    Request r;
    r.kind = Request::Kind::Launch;
    r.app = std::string(desktopId);
    r.appearance = appearance;
    return enqueueV3(std::move(r));
}
Result<std::uint64_t> AgentClient::subscribeStats(std::uint32_t intervalMs) {
    if (intervalMs != 0)
        intervalMs = std::clamp(intervalMs, kMinStatsIntervalMs, kMaxStatsIntervalMs);
    std::uint64_t req = 0;
    {
        std::lock_guard lock(mutex_);
        statsIntervalMs_ = intervalMs;
        if (state_ != AgentConnectionState::Connected || version_ < 3)
            return std::uint64_t{0};  // remembered
        if (outbox_.size() >= options_.maxPendingRequests)
            return fail(ErrorCode::ResourceExhausted, "too many pending requests");
        Request r;
        r.kind = Request::Kind::SubscribeStats;
        r.intervalMs = intervalMs;
        r.req = req = nextReq_++;
        outbox_.push_back(Outgoing{encode(r), 0});
    }
    wake();
    return req;
}

void AgentClient::setFrameSink(IWindowFrameSink* sink) {
    sink_ = sink;
}

std::vector<WindowStreamInfo> AgentClient::streams() const {
    std::lock_guard lock(mutex_);
    std::vector<WindowStreamInfo> out;
    out.reserve(streams_.size());
    for (const auto& [_, s] : streams_)
        out.push_back(s.info);
    return out;
}

Result<std::uint64_t> AgentClient::setStreamTier(RemoteWindowId id, StreamTier tier) {
    Request r;
    r.kind = Request::Kind::SetTier;
    r.window = id;
    r.tier = tier;
    auto req = enqueueV2(std::move(r), false, true);
    if (!req)
        return req;
    bool keyframe = false;
    {
        std::lock_guard lock(mutex_);
        auto it = tierAsked_.find(id);
        // From "no updates" (or from nothing we asked for on this connection) to a streaming tier: the window
        // must be delivered in full even if it never changes again.
        keyframe = tier != StreamTier::Paused && (it == tierAsked_.end() || it->second == StreamTier::Paused);
        if (it != tierAsked_.end())
            it->second = tier;
        else if (tierAsked_.size() < options_.limits.maxWindows * 2)
            tierAsked_.emplace(id, tier);
    }
    if (keyframe)
        (void)requestKeyframe(id);  // queued right behind the set_tier; best effort (the agent does it too)
    return req;
}
Result<std::uint64_t> AgentClient::requestKeyframe(RemoteWindowId id) {
    Request r;
    r.kind = Request::Kind::Refresh;
    r.window = id;
    return enqueueV2(std::move(r), false, false);
}
Result<std::uint64_t> AgentClient::sendPointer(RemoteWindowId id, const PointerInput& input) {
    if (input.action != PointerInput::Action::Move && input.action != PointerInput::Action::Wheel &&
        (input.button == 0 || input.button > 9 || (input.button >= 4 && input.button <= 7)))
        return fail(ErrorCode::InvalidArgument, "invalid pointer button");
    Request r;
    r.kind = Request::Kind::Pointer;
    r.window = id;
    r.pointer = input;
    return enqueueV2(std::move(r), true, input.action != PointerInput::Action::Move);
}
Result<std::uint64_t> AgentClient::sendKey(RemoteWindowId id, const KeyInput& input) {
    if (input.keysym == 0 || input.keysym > 0x1fffffff || input.modifiers > 15)
        return fail(ErrorCode::InvalidArgument, "invalid key input");
    Request r;
    r.kind = Request::Kind::Key;
    r.window = id;
    r.key = input;
    return enqueueV2(std::move(r), true, true);
}

Result<std::uint64_t> AgentClient::focus(RemoteWindowId id) {
    return enqueue(Request::Kind::Focus, SeamlessAction::Focus, id, {});
}
Result<std::uint64_t> AgentClient::raise(RemoteWindowId id) {
    return enqueue(Request::Kind::Raise, SeamlessAction::Raise, id, {});
}
Result<std::uint64_t> AgentClient::setAppVolume(RemoteWindowId id, int percent) {
    if (id == 0 || percent < 0 || percent > 100)
        return fail(ErrorCode::InvalidArgument, "invalid volume request");
    Request r;
    r.kind = Request::Kind::SetAppVolume;
    r.window = id;
    r.volumePercent = percent;
    return enqueueV3(r);
}

Result<std::uint64_t> AgentClient::muteApp(RemoteWindowId id, bool mute) {
    return enqueue(mute ? Request::Kind::MuteApp : Request::Kind::UnmuteApp, SeamlessAction::AppAudio, id, {});
}

Result<std::uint64_t> AgentClient::close(RemoteWindowId id) {
    return enqueue(Request::Kind::Close, SeamlessAction::Close, id, {});
}
Result<std::uint64_t> AgentClient::minimise(RemoteWindowId id) {
    return enqueue(Request::Kind::Minimise, SeamlessAction::Minimise, id, {});
}
Result<std::uint64_t> AgentClient::moveResize(RemoteWindowId id, const Rect& r) {
    return enqueue(Request::Kind::MoveResize, SeamlessAction::MoveResize, id, r);
}
Result<std::uint64_t> AgentClient::send(const Request& r) {
    switch (r.kind) {
        case Request::Kind::Focus:
            return focus(r.window);
        case Request::Kind::Raise:
            return raise(r.window);
        case Request::Kind::Close:
            return close(r.window);
        case Request::Kind::SetAppVolume:
            return setAppVolume(r.window, r.volumePercent);
        case Request::Kind::MuteApp:
        case Request::Kind::UnmuteApp:
            return muteApp(r.window, r.kind == Request::Kind::MuteApp);
        case Request::Kind::Minimise:
            return minimise(r.window);
        case Request::Kind::MoveResize:
            return moveResize(r.window, r.rect);
        case Request::Kind::SetTier:
            return setStreamTier(r.window, r.tier);
        case Request::Kind::Refresh:
            return requestKeyframe(r.window);
        case Request::Kind::Pointer:
            return sendPointer(r.window, r.pointer);
        case Request::Kind::Key:
            return sendKey(r.window, r.key);
        case Request::Kind::Maximise:
            return maximise(r.window, Size{r.rect.w, r.rect.h});
        case Request::Kind::Restore:
            return restore(r.window);
        case Request::Kind::Fullscreen:
            return setFullscreen(r.window, true);
        case Request::Kind::Unfullscreen:
            return setFullscreen(r.window, false);
        case Request::Kind::Resize:
            return resize(r.window, Size{r.rect.w, r.rect.h});
        case Request::Kind::GetIcon:
            return requestIcon(r.window);
        case Request::Kind::ListApps:
            return listApps();
        case Request::Kind::Launch:
            return launchApp(r.app, r.appearance);
        case Request::Kind::SubscribeStats:
            return subscribeStats(r.intervalMs);
        case Request::Kind::Drop: {
            auto id = transfer::TransferId::parse(r.transfer);
            if (!id)
                return fail(ErrorCode::InvalidArgument, "invalid transfer id");
            return drop(r.window, r.point, *id, r.dropActions);
        }
        case Request::Kind::DragOut:
            return dragOut(r.window, r.point, r.buttons);
        case Request::Kind::DragOutEnd: {
            auto id = transfer::TransferId::parse(r.transfer);
            if (!id)
                return fail(ErrorCode::InvalidArgument, "invalid transfer id");
            return endDragOut(*id, r.dropped);
        }
        case Request::Kind::Snapshot:
        case Request::Kind::Hello:
        case Request::Kind::SyncAck:
            break;
    }
    return fail(ErrorCode::InvalidArgument, "not a window request");
}

bool AgentClient::sleepInterruptible(std::uint32_t ms) {  // false when stopping
    net::PollFd p = net::pollFd(wakeFd_, POLLIN);
    const std::uint64_t until = nowMs() + ms;
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_)
                return false;
        }
        const std::uint64_t now = nowMs();
        if (now >= until)
            return true;
        if (net::poll(&p, 1, static_cast<int>(until - now)) > 0)
            posix::drainWake({wakeFd_, wakeWriteFd_});
    }
}

int AgentClient::connectOnce(Error& why) {
    const bool tcp = endpoint_.kind == AgentEndpoint::Kind::Tcp;
    const int fd = posix::socket(tcp ? AF_INET : AF_UNIX, SOCK_STREAM, 0, posix::kNonblock);
    if (fd < 0) {
        why = {ErrorCode::IoError, "socket failed"};
        return -1;
    }
    int rc;
    if (tcp) {
        // Latency: small input requests and sync acks must not wait for Nagle / delayed ACK (40 ms stalls,
        // docs/performance/latency.md).
        const int one = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(endpoint_.port);
        loopbackV4(endpoint_.host, sa.sin_addr);
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    } else {
#ifdef _WIN32
        rc = -1;  // refused in start()
#else
        sockaddr_un sa{};
        sa.sun_family = AF_UNIX;
        std::memcpy(sa.sun_path, endpoint_.path.c_str(), endpoint_.path.size());
        rc = ::connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
#endif
    }
    const int connectErr = rc != 0 ? net::lastError() : 0;
    if (rc != 0 && connectErr != EINPROGRESS && !net::wouldBlock(connectErr)) {
        why = {ErrorCode::Unavailable, std::string("connect failed: ") + net::errorText(connectErr)};
        net::closeSocket(fd);
        return -1;
    }
    if (rc != 0) {
        net::PollFd p[2] = {net::pollFd(fd, POLLOUT), net::pollFd(wakeFd_, POLLIN)};
        const std::uint64_t until = nowMs() + options_.connectTimeoutMs;
        for (;;) {
            {
                std::lock_guard lock(mutex_);
                if (stopping_) {
                    net::closeSocket(fd);
                    why = {ErrorCode::Cancelled, "stopped"};
                    return -1;
                }
            }
            const std::uint64_t now = nowMs();
            if (now >= until) {
                net::closeSocket(fd);
                why = {ErrorCode::Timeout, "connect timed out"};
                return -1;
            }
            if (net::poll(p, 2, static_cast<int>(until - now)) < 0 && net::lastError() != EINTR)
                break;
            if (p[1].revents)
                posix::drainWake({wakeFd_, wakeWriteFd_});
            if (p[0].revents)
                break;
        }
        int err = 0;
        net::SockLen len = sizeof err;
        if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &len) != 0 || err != 0) {
            why = {ErrorCode::Unavailable, std::string("connect failed: ") +
                                               net::errorText(err ? net::fromNativeError(err) : net::lastError())};
            net::closeSocket(fd);
            return -1;
        }
    }
    return fd;
}

void AgentClient::publishCapabilities(std::int32_t desktopWidth, std::int32_t desktopHeight) {
    std::vector<std::string> capNames = hello_.caps;
    SeamlessCapabilities caps = SeamlessCapabilities::fromAgent(
        framesVerified_ ? SeamlessMode::PerWindowCapture : hello_.mode, capNames, hello_.agent, framesVerified_);
    if (framesVerified_ && caps.mode == SeamlessMode::PerWindowCapture)
        caps.provenance = Provenance::Verified;
    if (!framesNote_.empty() && caps.mode != SeamlessMode::PerWindowCapture)
        caps.limits.push_back(framesNote_);
    {
        std::lock_guard lock(mutex_);
        if (!inputNegotiated_ && !inputNote_.empty())
            caps.limits.push_back(inputNote_);
        caps.inputInjection = inputNegotiated_;
        // v3 features are reported once the agent acknowledged version 3, never on the offer alone.
        caps.protocolVersion = version_;
        const bool v3 = version_ >= 3;
        caps.multiInput = caps.multiInput && v3 && inputNegotiated_;
        caps.presence = caps.presence && v3;
        caps.windowMeta = caps.windowMeta && v3;
        caps.icons = caps.icons && v3;
        caps.apps = caps.apps && v3;
        caps.appAudio = caps.appAudio && v3;
        caps.stats = caps.stats && v3;
        caps.windowStates = v3 && caps.mode != SeamlessMode::Unsupported;
        const bool v4 = version_ >= 4;
        const bool inlineFiles =
            std::find(hello_.caps.begin(), hello_.caps.end(), "transfer_inline") != hello_.caps.end();
        const bool standalone =
            std::find(hello_.caps.begin(), hello_.caps.end(), "desktop_independent") != hello_.caps.end();
        caps.desktopChannel = v4 && (inlineNegotiated_ || standalone) && framesNegotiated_ && inputNegotiated_ &&
                              std::find(hello_.caps.begin(), hello_.caps.end(), "desktop_io") != hello_.caps.end();
        caps.webLinks =
            caps.desktopChannel && std::find(hello_.caps.begin(), hello_.caps.end(), "web_links") != hello_.caps.end();
        caps.microphoneSink = caps.desktopChannel &&
                              std::find(hello_.caps.begin(), hello_.caps.end(), "microphone_sink") != hello_.caps.end();
        caps.processPlayback = caps.desktopChannel && std::find(hello_.caps.begin(), hello_.caps.end(),
                                                                "process_playback") != hello_.caps.end();
        caps.processPlaybackOnly = caps.processPlayback && std::find(hello_.caps.begin(), hello_.caps.end(),
                                                                     "process_playback_only") != hello_.caps.end();
        caps.transfer = caps.transfer && v4 && (!inlineFiles || inlineNegotiated_);
        caps.dropInject = caps.dropInject && caps.transfer;
        caps.dragOut = caps.dragOut && caps.transfer;
        caps.lazyTree = caps.lazyTree && v4 && caps.transfer;
        caps.cursorShape = cursorNegotiated_ && framesNegotiated_;
        caps.perWindowNegotiated = framesNegotiated_ && framesNote_.empty();
        caps_ = caps;
    }
    emitEvent(AgentClientEvent{CapabilitiesChanged{std::move(caps), desktopWidth, desktopHeight}});
}

void AgentClient::closeStream(RemoteWindowId id) {
    {
        std::lock_guard lock(mutex_);
        if (streams_.erase(id) == 0)
            return;
    }
    if (sink_)
        sink_->windowClosed(id);
}

void AgentClient::closeAllStreams() {
    std::vector<RemoteWindowId> ids;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [id, _] : streams_)
            ids.push_back(id);
        streams_.clear();
    }
    if (sink_)
        for (auto id : ids)
            sink_->windowClosed(id);
    keyframeAsked_.clear();
}

// One WindowFrame message. Returns false (with `why`) on a protocol violation: the caller drops the connection.
bool AgentClient::handleFrame(const std::string& payload, Error& why) {
    auto parsed = parseWindowFrame(std::as_bytes(std::span(payload.data(), payload.size())), options_.frameLimits);
    if (!parsed) {
        why = parsed.error();
        return false;
    }
    const WindowFrameView& f = *parsed;
    Stream* st = nullptr;
    bool tracked = false;
    {
        std::lock_guard lock(mutex_);
        tracked = tracker_.find(f.window) != nullptr;
        if (auto it = streams_.find(f.window); it != streams_.end())
            st = &it->second;  // only this thread erases
    }
    if (!tracked) {  // not shown locally (ignored role, or a removal raced with the frame): no memory is spent on it
        if (st)
            closeStream(f.window);
        return true;
    }
    auto validBuffer = [&](const WindowBuffer& b) {
        const std::uint64_t need =
            static_cast<std::uint64_t>(b.stride) * (f.height - 1) + static_cast<std::uint64_t>(f.width) * 4;
        return b.data != nullptr && b.stride >= static_cast<std::size_t>(f.width) * 4 && b.sizeBytes >= need;
    };
    if (st && f.generation < st->info.generation) {
        why = {ErrorCode::ProtocolError, "frame generation went backwards"};
        return false;
    }
    if (!st || f.generation != st->info.generation) {
        if (!f.keyframe()) {
            // A delta for storage we never saw in full (e.g. the window only just became tracked): ask for a
            // keyframe instead of showing garbage. Rate-limited so a misbehaving agent cannot make us spam.
            if (st)
                closeStream(f.window);
            const std::uint64_t now = nowMs();
            auto& asked = keyframeAsked_[f.window];
            if (asked == 0 || now - asked > 1000) {
                asked = now;
                (void)requestKeyframe(f.window);
            }
            if (keyframeAsked_.size() > options_.limits.maxWindows * 2)
                keyframeAsked_.clear();
            return true;
        }
        Stream fresh;
        fresh.info.window = f.window;
        fresh.info.width = f.width;
        fresh.info.height = f.height;
        fresh.info.generation = f.generation;
        fresh.info.premultipliedAlpha = f.premultipliedAlpha();
        if (st)
            fresh.info.frames = st->info.frames;
        const WindowBuffer b =
            sink_->resize(f.window, f.width, f.height, f.generation, WindowFrameFormat{f.premultipliedAlpha()});
        fresh.buffer = validBuffer(b) ? b : WindowBuffer{};
        fresh.frameOpen = true;
        std::lock_guard lock(mutex_);
        st = &(streams_[f.window] = fresh);
    } else {
        if (f.width != st->info.width || f.height != st->info.height) {
            why = {ErrorCode::ProtocolError, "frame size changed without a new generation"};
            return false;
        }
        if (!st->frameOpen) {
            const WindowBuffer b = sink_->beginFrame(f.window);
            if (b.data != nullptr)
                st->buffer = validBuffer(b) ? b : WindowBuffer{};
            st->frameOpen = true;
        }
    }
    for (const FrameRectView& r : f.rects) {
        if (st->buffer.data == nullptr)
            continue;  // sink does not want this window: skip without inflating
        std::byte* dst = st->buffer.data + static_cast<std::size_t>(r.rect.y) * st->buffer.stride +
                         static_cast<std::size_t>(r.rect.x) * 4;
        if (auto d = decodeRect(r, dst, st->buffer.stride); !d) {
            why = d.error();
            return false;
        }
        sink_->damage(f.window, r.rect);
    }
    if (f.end()) {
        {
            std::lock_guard lock(mutex_);
            st->frameOpen = false;
            ++st->info.frames;
            st->info.lastFrameMs = nowMs();
        }
        sink_->frameComplete(f.window);
        if (!framesVerified_) {  // the agent really streams: only now is PerWindowCapture reported
            framesVerified_ = true;
            publishCapabilities(hello_.desktopWidth, hello_.desktopHeight);
        }
    }
    return true;
}

// Runs one connection. Returns true when a valid hello was received (resets backoff).
bool AgentClient::session(int fd, Error& why) {
    StreamFramer framer(options_.limits.maxMessageBytes, options_.frameLimits.maxBinaryMessageBytes);
    bool gotHello = false, gotAck = false;
    std::uint64_t helloReq = 0;
    bool askedFrames = false, askedInput = false, askedV3 = false;
    const std::uint64_t helloDeadline = nowMs() + options_.helloTimeoutMs;
    std::string writing;
    std::size_t written = 0;
    detail::TransferLink* inBand = nullptr;
    bool askedInBand = false;
    // The frame channel cannot be trusted: reconnect without it (automatic RegionCarved fallback).
    auto distrustFrames = [&] {
        framesDisabled_ = true;
        framesNote_ = "Per-window capture was switched off after a frame-channel error (" + why.message +
                      "); using region carving.";
    };
    auto hasCap = [&](std::string_view n) {
        return std::find(hello_.caps.begin(), hello_.caps.end(), n) != hello_.caps.end();
    };
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_) {
                why = {ErrorCode::Cancelled, "stopped"};
                return gotHello;
            }
            if (writing.empty() && !outbox_.empty()) {
                writing = std::move(outbox_.front().line);
                outbox_.pop_front();
                written = 0;
            }
        }
        // Control messages have priority over another bounded batch of file data.
        const bool idle = writing.empty();
        const bool transferring = inBand && inBand->pump(writing);
        if (idle && !writing.empty())
            written = 0;
        net::PollFd p[2] = {net::pollFd(fd, static_cast<short>(POLLIN | (writing.empty() ? 0 : POLLOUT))),
                            net::pollFd(wakeFd_, POLLIN)};
        int timeout = transferring ? 25 : -1;
        if (!gotHello) {
            const std::uint64_t now = nowMs();
            if (now >= helloDeadline) {
                why = {ErrorCode::Timeout, "agent did not send hello"};
                return false;
            }
            timeout = static_cast<int>(helloDeadline - now);
        }
        if (net::poll(p, 2, timeout) < 0 && net::lastError() != EINTR) {
            why = {ErrorCode::IoError, "poll failed"};
            return gotHello;
        }
        if (p[1].revents)
            posix::drainWake({wakeFd_, wakeWriteFd_});
        if (!writing.empty() && (p[0].revents & POLLOUT)) {
            const long n = net::sendSome(fd, writing.data() + written, writing.size() - written);
            const int sendErr = n < 0 ? net::lastError() : 0;
            if (n < 0 && !net::wouldBlock(sendErr) && sendErr != EINTR) {
                why = {ErrorCode::Unavailable, "agent connection lost"};
                return gotHello;
            }
            if (n > 0)
                written += static_cast<std::size_t>(n);
            if (written >= writing.size())
                writing.clear();
        }
        if (!(p[0].revents & (POLLIN | POLLHUP | POLLERR)))
            continue;
        char buf[65536];
        const long n = net::recvSome(fd, buf, sizeof buf);
        const int recvErr = n < 0 ? net::lastError() : 0;
        if (n < 0 && (net::wouldBlock(recvErr) || recvErr == EINTR))
            continue;
        if (n <= 0) {
            why = {ErrorCode::Unavailable, "agent connection closed"};
            return gotHello;
        }
        if (auto st = framer.feed(std::string_view(buf, static_cast<std::size_t>(n))); !st) {
            why = st.error();
            return gotHello;
        }
        while (auto item = framer.next()) {
            if (auto* bin = std::get_if<BinaryMessage>(&*item)) {
                // Only reachable after a hello_ack with frames:true (the framer treats 0xF5 as text before that).
                bool ok = true;
                if (bin->type == static_cast<std::uint8_t>(BinaryType::Transfer) && inBand) {
                    if (!inBand->receive(bin->payload)) {
                        why = {ErrorCode::ProtocolError, "invalid in-band transfer"};
                        return gotHello;
                    }
                } else if (bin->type == static_cast<std::uint8_t>(BinaryType::Desktop) &&
                           capabilities().desktopChannel) {
                    auto packet = DesktopPacket::parse(bin->payload, true);
                    if (!packet) {
                        why = {ErrorCode::ProtocolError, "invalid desktop packet"};
                        return gotHello;
                    }
                    emitEvent(std::move(*packet));
                } else if (bin->type == static_cast<std::uint8_t>(BinaryType::WindowFrame)) {
                    ok = handleFrame(bin->payload, why);
                } else if (bin->type == static_cast<std::uint8_t>(BinaryType::Cursor)) {
                    auto c = parseCursor(std::as_bytes(std::span(bin->payload.data(), bin->payload.size())),
                                         options_.frameLimits);
                    if (c)
                        sink_->cursorChanged(*c);
                    else {
                        why = c.error();
                        ok = false;
                    }
                }  // unknown binary types are skipped (bounded by the framer)
                if (!ok) {
                    distrustFrames();
                    return gotHello;
                }
                continue;
            }
            const std::string& line = std::get<std::string>(*item);
            auto msg = parseAgentMessage(line, options_.limits);
            if (!msg) {
                // Unknown message types after hello are skipped (forward compatibility); anything else is fatal.
                if (gotHello && msg.error().code == ErrorCode::Unsupported)
                    continue;
                why = msg.error();
                return gotHello;
            }
            if (auto* h = std::get_if<Hello>(&*msg)) {
                if (gotHello) {
                    why = {ErrorCode::ProtocolError, "duplicate hello"};
                    return true;
                }
                if (!h->error.empty()) {
                    // Explicit refusal (e.g. every controller slot of the agent is taken): report why and
                    // back off; the connection was never usable, so the backoff is not reset.
                    why = {ErrorCode::Unavailable, "seamless agent refused the connection (" + h->error + ")" +
                                                       (h->reason.empty() ? std::string() : ": " + h->reason)};
                    return false;
                }
                gotHello = true;
                hello_ = *h;
                inputNote_.clear();
                if (!framesDisabled_)
                    framesNote_.clear();
                askedFrames =
                    sink_ != nullptr && options_.perWindowCapture && !framesDisabled_ && hasCap("per_window_pixels");
                askedInput = options_.inputInjection && hasCap("input");
                askedV3 = h->maxVersion >= 3 && options_.maxProtocolVersion >= 3 && !options_.client.id.empty();
                {
                    std::lock_guard lock(mutex_);
                    version_ = 1;
                }
                if (h->maxVersion >= 2 && (askedFrames || askedInput || askedV3)) {
                    Request r;
                    r.kind = Request::Kind::Hello;
                    r.hello.version =
                        askedV3
                            ? std::max(3, std::min({h->maxVersion, kProtocolVersionMax, options_.maxProtocolVersion}))
                            : 2;
                    if (askedV3)
                        r.hello.client = options_.client;
                    askedInBand = r.hello.version >= 4 && askedFrames && askedInput && hasCap("transfer_inline");
                    r.hello.transfer = askedInBand;
                    r.hello.frames = askedFrames;
                    r.hello.input = askedInput;
                    r.hello.encodings = options_.preferRawPixels ? std::vector{PixelEncoding::Raw, PixelEncoding::Zlib}
                                                                 : std::vector{PixelEncoding::Zlib, PixelEncoding::Raw};
                    std::lock_guard lock(mutex_);
                    r.req = helloReq = nextReq_++;
                    outbox_.push_front(Outgoing{encode(r), 0});
                } else {
                    askedFrames = askedInput = askedV3 = false;
                }
                setState(AgentConnectionState::Connected);
                publishCapabilities(h->desktopWidth, h->desktopHeight);
                continue;
            }
            if (!gotHello) {
                why = {ErrorCode::ProtocolError, "agent message before hello"};
                return false;
            }
            if (auto* ack = std::get_if<HelloAck>(&*msg)) {
                if (helloReq == 0 || gotAck || ack->req != helloReq) {
                    why = {ErrorCode::ProtocolError, "unexpected hello_ack"};
                    return true;
                }
                if (ack->frames && !askedFrames) {
                    why = {ErrorCode::ProtocolError, "agent enabled frames that were not requested"};
                    return true;
                }
                gotAck = true;
                if (askedInBand && ack->version >= 4 && ack->transfer && ack->frames && ack->input) {
                    std::lock_guard lock(transferMutex_);
                    if (!transfers_)
                        transfers_ = std::make_unique<detail::TransferLink>(
                            endpoint_, options_, [this](AgentClientEvent ev) { emitEvent(std::move(ev)); }, true);
                    inBand = transfers_.get();
                }
                if (ack->frames)
                    framer.enableBinary();
                else if (askedFrames)
                    framesNote_ = "Agent could not start per-window capture" +
                                  (ack->reason.empty() ? std::string() : " (" + ack->reason + ")") +
                                  "; using region carving.";
                {
                    std::lock_guard lock(mutex_);
                    inlineNegotiated_ = inBand != nullptr;
                    framesNegotiated_ = ack->frames;
                    inputNegotiated_ = ack->input && askedInput;
                    version_ = askedV3 && ack->version >= 3
                                   ? std::max(3, std::min({ack->version, hello_.maxVersion, kProtocolVersionMax,
                                                           options_.maxProtocolVersion}))
                                   : 2;
                    if (version_ >= 3 && statsIntervalMs_ != 0) {  // re-establish the remembered subscription
                        Request sub;
                        sub.kind = Request::Kind::SubscribeStats;
                        sub.intervalMs = statsIntervalMs_;
                        sub.req = nextReq_++;
                        outbox_.push_back(Outgoing{encode(sub), 0});
                    }
                }
                cursorNegotiated_ = ack->cursor;
                if (askedInput && !ack->input)
                    inputNote_ = "Input injection is not available on this agent connection" +
                                 (ack->reason.empty() ? std::string() : " (" + ack->reason + ")") + ".";
                publishCapabilities(hello_.desktopWidth, hello_.desktopHeight);
                continue;
            }
            if (auto* owner = std::get_if<InputOwner>(&*msg)) {
                // The agent passed input ownership to (or took it from) this connection. Only meaningful after
                // we asked for input; a grant nobody asked for is ignored.
                if (!gotAck || !askedInput)
                    continue;
                {
                    std::lock_guard lock(mutex_);
                    inputNegotiated_ = owner->input;
                }
                inputNote_ = owner->input
                                 ? std::string()
                                 : "Input injection was withdrawn by the agent" +
                                       (owner->reason.empty() ? std::string() : " (" + owner->reason + ")") + ".";
                publishCapabilities(hello_.desktopWidth, hello_.desktopHeight);
                continue;
            }
            // v3 messages are only meaningful on a connection that negotiated v3; anything else is ignored.
            if (auto* pres = std::get_if<Presence>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 3)
                        continue;
                    presence_ = pres->clients;
                }
                emitEvent(AgentClientEvent{PresenceChanged{std::move(pres->clients)}});
                continue;
            }
            if (auto* f = std::get_if<FocusOwner>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 3)
                        continue;
                    focusOwner_ = *f;
                }
                emitEvent(AgentClientEvent{
                    FocusOwnerChanged{f->id, f->client, !f->client.empty() && f->client == options_.client.id}});
                continue;
            }
            if (auto* icon = std::get_if<WindowIcon>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 3)
                        continue;
                }
                emitEvent(AgentClientEvent{WindowIconReceived{std::move(*icon)}});
                continue;
            }
            if (auto* ds = std::get_if<DragSource>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 4)
                        continue;
                }
                emitEvent(AgentClientEvent{DragSourceReady{*ds}});
                continue;
            }
            if (auto* apps = std::get_if<AppList>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 3)
                        continue;
                }
                if (apps->req != appsReq_) {
                    appsReq_ = apps->req;
                    appsPending_.clear();
                }
                if (appsPending_.size() + apps->apps.size() > options_.limits.maxApps) {
                    why = {ErrorCode::ResourceExhausted, "agent sent too many apps"};
                    return true;
                }
                for (auto& a : apps->apps)
                    appsPending_.push_back(std::move(a));
                if (!apps->more) {
                    emitEvent(AgentClientEvent{AppsListed{appsReq_, std::move(appsPending_)}});
                    appsPending_.clear();
                    appsReq_ = 0;
                }
                continue;
            }
            if (auto* stats = std::get_if<HostStats>(&*msg)) {
                {
                    std::lock_guard lock(mutex_);
                    if (version_ < 3)
                        continue;
                    hostStats_ = *stats;
                }
                emitEvent(AgentClientEvent{HostStatsUpdated{std::move(*stats)}});
                continue;
            }
            if (auto* sync = std::get_if<Sync>(&*msg)) {
                // Everything the agent sent before this marker has been decoded into the sink: let it send more.
                Request ack;
                ack.kind = Request::Kind::SyncAck;
                ack.req = sync->seq;
                std::lock_guard lock(mutex_);
                outbox_.push_front(Outgoing{encode(ack), 0});
                continue;
            }
            std::vector<WindowEvent> evs;
            if (auto* s = std::get_if<DesktopSnapshot>(&*msg)) {
                std::lock_guard lock(mutex_);
                evs = tracker_.applySnapshot(*s);
            } else if (auto* a = std::get_if<WindowAdded>(&*msg)) {
                std::lock_guard lock(mutex_);
                evs = tracker_.upsert(a->window);
            } else if (auto* c = std::get_if<WindowChanged>(&*msg)) {
                std::lock_guard lock(mutex_);
                evs = tracker_.upsert(c->window);
            } else if (auto* r = std::get_if<WindowRemoved>(&*msg)) {
                std::lock_guard lock(mutex_);
                evs = tracker_.remove(r->id);
            } else if (auto* res = std::get_if<RequestResult>(&*msg)) {
                if (res->req == 0)
                    continue;  // unsolicited / unacknowledged request: nothing to report
                emitEvent(AgentClientEvent{RequestCompleted{*res}});
                continue;
            }
            for (const auto& e : evs)
                if (e.kind == WindowEvent::Kind::Removed) {
                    closeStream(e.tracked.window.id);
                    std::lock_guard lock(mutex_);
                    tierAsked_.erase(e.tracked.window.id);
                }
            emitWindowEvents(std::move(evs));
        }
        if (framer.failed()) {
            why = framer.error();
            if (framer.binaryEnabled())
                distrustFrames();
            return gotHello;
        }
    }
}

void AgentClient::run() {
    std::uint32_t backoff = options_.backoffInitialMs;
    for (;;) {
        {
            std::lock_guard lock(mutex_);
            if (stopping_)
                break;
        }
        setState(AgentConnectionState::Connecting);
        Error why;
        const int fd = connectOnce(why);
        bool hadHello = false;
        if (fd >= 0) {
            setState(AgentConnectionState::AwaitingHello);
            hadHello = session(fd, why);
            net::closeSocket(fd);
            dropWindows();
        }
        {
            std::lock_guard lock(mutex_);
            if (stopping_)
                break;
        }
        if (!options_.reconnect) {
            setState(AgentConnectionState::Stopped, why);
            return;
        }
        if (hadHello)
            backoff = options_.backoffInitialMs;
        setState(AgentConnectionState::Backoff, why);
        if (!sleepInterruptible(backoff))
            break;
        backoff = std::min<std::uint32_t>(options_.backoffMaxMs, std::max<std::uint32_t>(1, backoff) * 2);
    }
    dropWindows();
    setState(AgentConnectionState::Stopped);
}

}  // namespace remotewm::seamless
